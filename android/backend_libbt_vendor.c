#include "bt_backend.h"
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* AOSP bt_vendor_lib.h ABI */
enum {
    BT_VND_OP_POWER_CTRL = 0,
    BT_VND_OP_FW_CFG,
    BT_VND_OP_SCO_CFG,
    BT_VND_OP_USERIAL_OPEN,
    BT_VND_OP_USERIAL_CLOSE,
    BT_VND_OP_GET_LPM_IDLE_TIMEOUT,
    BT_VND_OP_LPM_SET_MODE,
    BT_VND_OP_LPM_WAKE_SET_STATE,
    BT_VND_OP_EPILOG,
};

typedef struct {
    size_t size;
    void (*fwcfg_cb)(int result);
    void (*scocfg_cb)(int result);
    void (*lpm_cb)(int result);
    void *(*alloc)(int size);
    void (*dealloc)(void *p_buf);
    uint8_t (*xmit_cb)(uint16_t opcode, void *p_buf, void (*p_cback)(void *));
    void (*epilog_cb)(int result);
    void (*a2dp_offload_cb)(int result, int opcode, uint8_t *p_hw_res);
} bt_vendor_callbacks_t;

typedef struct {
    size_t size;
    int (*init)(const bt_vendor_callbacks_t *p_cb, unsigned char *local_bdaddr);
    int (*op)(int opcode, void *param);
    void (*cleanup)(void);
} bt_vendor_interface_t;

static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static int g_fw_done = 0;

static void on_fwcfg(int res) {
    (void)res;
    pthread_mutex_lock(&g_mtx);
    g_fw_done = 1;
    pthread_cond_signal(&g_cv);
    pthread_mutex_unlock(&g_mtx);
}
static void noop_cb(int res) { (void)res; }
static void noop_a2dp(int r, int o, uint8_t *p) { (void)r; (void)o; (void)p; }
static void *vnd_alloc(int sz) { return calloc(1, (size_t)sz); }
static void vnd_dealloc(void *p) { free(p); }
static uint8_t vnd_xmit(uint16_t op, void *buf, void (*cb)(void *)) {
    (void)op; (void)buf; (void)cb;
    return 0;
}

typedef struct {
    void *so;
    const bt_vendor_interface_t *iface;
    int fds[4];
    int nfds;
} vnd_ctx_t;

static vnd_ctx_t g_vnd;

static int vnd_open(void *ctx, int *fds, int max_fds) {
    vnd_ctx_t *v = ctx;
    const char *paths[] = {
        "/vendor/lib64/hw/libbt-vendor.so",
        "/vendor/lib/hw/libbt-vendor.so",
        NULL
    };
    for (int i = 0; paths[i] && !v->so; i++) v->so = dlopen(paths[i], RTLD_NOW);
    if (!v->so) {
        fprintf(stderr, "[vendor] dlopen failed: %s\n", dlerror());
        return -1;
    }

    v->iface = dlsym(v->so, "BLUETOOTH_VENDOR_LIB_INTERFACE");
    if (!v->iface) return -1;

    static bt_vendor_callbacks_t cbs = {
        .size = sizeof(bt_vendor_callbacks_t),
        .fwcfg_cb = on_fwcfg,
        .scocfg_cb = noop_cb,
        .lpm_cb = noop_cb,
        .alloc = vnd_alloc,
        .dealloc = vnd_dealloc,
        .xmit_cb = vnd_xmit,
        .epilog_cb = noop_cb,
        .a2dp_offload_cb = noop_a2dp,
    };

    uint8_t bdaddr[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    if (v->iface->init(&cbs, bdaddr) != 0) return -1;

    int pwr_off = 0, pwr_on = 1;
    v->iface->op(BT_VND_OP_POWER_CTRL, &pwr_off);
    usleep(50000);
    v->iface->op(BT_VND_OP_POWER_CTRL, &pwr_on);

    int raw_fds[4] = {-1, -1, -1, -1};
    int n = v->iface->op(BT_VND_OP_USERIAL_OPEN, raw_fds);
    if (n <= 0) return -1;

    g_fw_done = 0;
    v->iface->op(BT_VND_OP_FW_CFG, NULL);
    pthread_mutex_lock(&g_mtx);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 3;
    while (!g_fw_done) {
        if (pthread_cond_timedwait(&g_cv, &g_mtx, &ts) != 0) break;
    }
    pthread_mutex_unlock(&g_mtx);

    v->nfds = (n > max_fds) ? max_fds : n;
    for (int i = 0; i < v->nfds; i++) {
        v->fds[i] = raw_fds[i];
        fds[i] = raw_fds[i];
    }
    return v->nfds;
}

static int vnd_write_h4(void *ctx, const uint8_t *buf, size_t len) {
    vnd_ctx_t *v = ctx;
    /* Route ACL to fd[1] when HAL splits CMD/ACL channels; otherwise single-fd H4 on fd[0] */
    int fd = (v->nfds > 1 && buf[0] == 0x02) ? v->fds[1] : v->fds[0];
    return (int)write(fd, buf, len);
}

static int vnd_read_h4(void *ctx, int fd_idx, uint8_t *buf, size_t max_len) {
    vnd_ctx_t *v = ctx;
    return (int)read(v->fds[fd_idx], buf, max_len);
}

static void vnd_close(void *ctx) {
    vnd_ctx_t *v = ctx;
    if (v->iface) {
        int pwr_off = 0;
        v->iface->op(BT_VND_OP_USERIAL_CLOSE, NULL);
        v->iface->op(BT_VND_OP_POWER_CTRL, &pwr_off);
        v->iface->cleanup();
    }
    if (v->so) dlclose(v->so);
}

bt_backend_t backend_libbt_vendor = {
    .name = "libbt-vendor",
    .open = vnd_open,
    .write_h4 = vnd_write_h4,
    .read_h4 = vnd_read_h4,
    .close = vnd_close,
    .ctx = &g_vnd,
};

/* --- Direct char-device backend (e.g., /dev/stpbt on MediaTek) --- */
static int g_chardev_fd = -1;

static int cd_open(void *ctx, int *fds, int max_fds) {
    (void)ctx; (void)max_fds;
    const char *devs[] = {"/dev/stpbt", "/dev/hci_smd", "/dev/ttyBT0", NULL};
    for (int i = 0; devs[i] && g_chardev_fd < 0; i++) {
        g_chardev_fd = open(devs[i], O_RDWR | O_NOCTTY);
    }
    if (g_chardev_fd < 0) return -1;
    fds[0] = g_chardev_fd;
    return 1;
}
static int cd_write(void *ctx, const uint8_t *b, size_t l) { (void)ctx; return (int)write(g_chardev_fd, b, l); }
static int cd_read(void *ctx, int idx, uint8_t *b, size_t m) { (void)ctx; (void)idx; return (int)read(g_chardev_fd, b, m); }
static void cd_close(void *ctx) { (void)ctx; if (g_chardev_fd >= 0) close(g_chardev_fd); }

bt_backend_t backend_chardev = {
    .name = "chardev",
    .open = cd_open,
    .write_h4 = cd_write,
    .read_h4 = cd_read,
    .close = cd_close,
    .ctx = NULL,
};
