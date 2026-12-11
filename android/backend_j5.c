/*
 * Samsung Galaxy J5 (MSM8916, 32-bit armv7a) Qualcomm SMD backend plugin.
 *
 * Maps AOSP bt_vendor_hci_channels_t across Qualcomm SMD channels:
 *   CH_CMD     (0) -> /dev/smd3 : Host->Controller HCI Commands (strip 0x01)
 *   CH_EVT     (1) -> /dev/smd3 : Controller->Host HCI Events   (prepend 0x04)
 *   CH_ACL_OUT (2) -> /dev/smd2 : Host->Controller HCI ACL      (strip 0x02)
 *   CH_ACL_IN  (3) -> /dev/smd2 : Controller->Host HCI ACL      (prepend 0x02)
 */

#include "bt_backend.h"
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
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

enum {
    BT_VND_PWR_OFF = 0,
    BT_VND_PWR_ON,
};

enum {
    BT_VND_LPM_DISABLE = 0,
    BT_VND_LPM_ENABLE,
};

typedef enum {
    CH_CMD = 0,
    CH_EVT = 1,
    CH_ACL_OUT = 2,
    CH_ACL_IN = 3,
    CH_MAX = 4,
} bt_vendor_hci_channels_t;

typedef struct {
    uint16_t event;
    uint16_t len;
    uint16_t offset;
    uint16_t layer_specific;
    uint8_t  data[];
} bt_hdr_t;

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
    void (*ssr_cleanup_cb)(void);
} bt_vendor_callbacks_t;

typedef struct {
    size_t size;
    int (*init)(const bt_vendor_callbacks_t *p_cb, unsigned char *local_bdaddr);
    int (*op)(int opcode, void *param);
    void (*cleanup)(void);
} bt_vendor_interface_t;

static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  g_cv  = PTHREAD_COND_INITIALIZER;
static int g_fw_done = 0;

static void *g_dl = NULL;
static bt_vendor_interface_t *g_vnd = NULL;
static int g_vnd_initialized = 0;
static int g_userial_opened = 0;

static int g_cmd_out_fd = -1;
static int g_evt_in_fd  = -1;
static int g_acl_out_fd = -1;
static int g_acl_in_fd  = -1;
static int g_unified_h4 = 0;

static void on_fwcfg_cb(int result) {
    pthread_mutex_lock(&g_mtx);
    g_fw_done = (result == 0) ? 1 : -1;
    pthread_cond_broadcast(&g_cv);
    pthread_mutex_unlock(&g_mtx);
}

static void on_noop_cb(int result) {
    (void)result;
}

static void on_ssr_cleanup_cb(void) {
}

static void *on_alloc(int size) {
    if (size <= 0) return NULL;
    return calloc(1, (size_t)size);
}

static void on_dealloc(void *p_buf) {
    free(p_buf);
}

static int write_all_fd(int fd, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    while (sent < len) {
        ssize_t n = write(fd, buf + sent, len - sent);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        sent += (size_t)n;
    }
    return 0;
}

/* Returns 1 on full read, 0 on clean EOF at byte 0, -1 on error/short read */
static int read_all_fd(int fd, uint8_t *buf, size_t len) {
    size_t got = 0;
    while (got < len) {
        ssize_t n = read(fd, buf + got, len - got);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) {
            return (got == 0) ? 0 : -1;
        }
        got += (size_t)n;
    }
    return 1;
}

static uint8_t on_xmit_cb(uint16_t opcode, void *p_buf, void (*p_cback)(void *)) {
    (void)opcode;
    bt_hdr_t *cmd = (bt_hdr_t *)p_buf;
    if (!cmd) return 0;

    int tx_fd = g_cmd_out_fd;
    int rx_fd = g_evt_in_fd;
    if (tx_fd < 0 || rx_fd < 0) {
        free(cmd);
        return 0;
    }

    uint8_t *payload = cmd->data + cmd->offset;
    size_t len = cmd->len;

    if (g_unified_h4) {
        uint8_t tmp[512];
        if (len + 1 > sizeof(tmp)) {
            free(cmd);
            return 0;
        }
        tmp[0] = 0x01;
        memcpy(tmp + 1, payload, len);
        if (write_all_fd(tx_fd, tmp, len + 1) < 0) {
            free(cmd);
            return 0;
        }
    } else {
        if (write_all_fd(tx_fd, payload, len) < 0) {
            free(cmd);
            return 0;
        }
    }
    free(cmd);

    if (!p_cback) return 1;

    struct pollfd pfd = { .fd = rx_fd, .events = POLLIN };
    if (poll(&pfd, 1, 2000) <= 0) return 0;

    uint8_t rx[512];
    if (g_unified_h4) {
        uint8_t h4_type = 0;
        if (read_all_fd(rx_fd, &h4_type, 1) != 1 || h4_type != 0x04) return 0;
    }
    if (read_all_fd(rx_fd, rx, 2) != 1) return 0;
    size_t plen = rx[1];
    if (2 + plen > sizeof(rx)) return 0;
    if (read_all_fd(rx_fd, rx + 2, plen) != 1) return 0;

    size_t evt_len = 2 + plen;
    bt_hdr_t *evt = (bt_hdr_t *)calloc(1, sizeof(bt_hdr_t) + evt_len);
    if (!evt) return 0;

    evt->event = 0x1000; /* BT_EVT_TO_BTU_HCI_EVT */
    evt->len = (uint16_t)evt_len;
    evt->offset = 0;
    memcpy(evt->data, rx, evt_len);

    p_cback(evt);
    return 1;
}

static const bt_vendor_callbacks_t g_cbs = {
    .size            = sizeof(bt_vendor_callbacks_t),
    .fwcfg_cb        = on_fwcfg_cb,
    .scocfg_cb       = on_noop_cb,
    .lpm_cb          = on_noop_cb,
    .alloc           = on_alloc,
    .dealloc         = on_dealloc,
    .xmit_cb         = on_xmit_cb,
    .epilog_cb       = on_noop_cb,
    .a2dp_offload_cb = NULL,
    .ssr_cleanup_cb  = on_ssr_cleanup_cb,
};

static int bdaddr_is_valid(const unsigned char b[6]) {
    int all_zero = 1, all_ff = 1;
    for (int i = 0; i < 6; i++) {
        if (b[i] != 0x00) all_zero = 0;
        if (b[i] != 0xFF) all_ff = 0;
    }
    return !all_zero && !all_ff;
}

static void load_bdaddr(unsigned char bdaddr[6]) {
    int fd = open("/efs/bluetooth/bt_addr", O_RDONLY);
    if (fd >= 0) {
        char buf[32] = {0};
        ssize_t n = read(fd, buf, sizeof(buf) - 1);
        close(fd);
        if (n >= 17 &&
            sscanf(buf, "%2hhx:%2hhx:%2hhx:%2hhx:%2hhx:%2hhx",
                   &bdaddr[0], &bdaddr[1], &bdaddr[2],
                   &bdaddr[3], &bdaddr[4], &bdaddr[5]) == 6 &&
            bdaddr_is_valid(bdaddr)) {
            return;
        }
        if (n == 6 && bdaddr_is_valid((const unsigned char *)buf)) {
            memcpy(bdaddr, buf, 6);
            return;
        }
    }

    if (syscall(SYS_getrandom, bdaddr, 6, 0) != 6) {
        int ufd = open("/dev/urandom", O_RDONLY);
        if (ufd >= 0) {
            (void)read_all_fd(ufd, bdaddr, 6);
            close(ufd);
        }
    }
    /* Locally administered unicast MAC */
    bdaddr[0] = (unsigned char)((bdaddr[0] & 0xFE) | 0x02);
}

static void drain_fd(int fd) {
    if (fd < 0) return;
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return;
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
    uint8_t junk[512];
    while (read(fd, junk, sizeof(junk)) > 0) {}
    fcntl(fd, F_SETFL, flags);
}

static void close_raw_fds(void) {
    int raw[4] = { g_cmd_out_fd, g_evt_in_fd, g_acl_out_fd, g_acl_in_fd };
    for (int i = 0; i < 4; i++) {
        if (raw[i] < 0) continue;
        int already_closed = 0;
        for (int j = 0; j < i; j++) {
            if (raw[j] == raw[i]) {
                already_closed = 1;
                break;
            }
        }
        if (!already_closed) close(raw[i]);
    }
    g_cmd_out_fd = g_evt_in_fd = g_acl_out_fd = g_acl_in_fd = -1;
}

static void j5_close(void *ctx) {
    (void)ctx;
    if (g_vnd) {
        if (g_userial_opened) {
            g_vnd->op(BT_VND_OP_USERIAL_CLOSE, NULL);
            g_userial_opened = 0;
        }
        if (g_vnd_initialized) {
            int pwr_off = BT_VND_PWR_OFF;
            g_vnd->op(BT_VND_OP_POWER_CTRL, &pwr_off);
            g_vnd->cleanup();
            g_vnd_initialized = 0;
        }
        g_vnd = NULL;
        g_cmd_out_fd = g_evt_in_fd = g_acl_out_fd = g_acl_in_fd = -1;
    } else {
        close_raw_fds();
    }
    g_unified_h4 = 0;
    if (g_dl) {
        dlclose(g_dl);
        g_dl = NULL;
    }
}

static int j5_open(void *ctx, int *fds, int max_fds) {
    (void)ctx;
    if (!fds || max_fds < 2) return -1;

    const char *so_paths[] = {
        "/vendor/lib/libbt-vendor.so",
        "/system/vendor/lib/libbt-vendor.so",
        "/system/lib/libbt-vendor.so",
        "/vendor/lib64/libbt-vendor.so",
        "/system/vendor/lib64/libbt-vendor.so",
        "/system/lib64/libbt-vendor.so",
        NULL
    };

    for (int i = 0; so_paths[i] && !g_dl; i++) {
        g_dl = dlopen(so_paths[i], RTLD_NOW);
    }

    if (g_dl) {
        g_vnd = (bt_vendor_interface_t *)dlsym(g_dl, "BLUETOOTH_VENDOR_LIB_INTERFACE");
        if (!g_vnd) {
            fprintf(stderr, "[j5] dlsym BLUETOOTH_VENDOR_LIB_INTERFACE failed: %s\n", dlerror());
            j5_close(NULL);
            return -1;
        }
        if (g_vnd->size != 0 && g_vnd->size < sizeof(bt_vendor_interface_t)) {
            fprintf(stderr, "[j5] bt_vendor_interface_t size mismatch: got %zu, expected >= %zu\n",
                    g_vnd->size, sizeof(bt_vendor_interface_t));
            g_vnd = NULL;
            j5_close(NULL);
            return -1;
        }
    }

    if (g_vnd) {
        unsigned char bdaddr[6] = {0};
        load_bdaddr(bdaddr);

        if (g_vnd->init(&g_cbs, bdaddr) != 0) {
            fprintf(stderr, "[j5] vendor init() failed\n");
            g_vnd = NULL;
            j5_close(NULL);
            return -1;
        }
        g_vnd_initialized = 1;

        int pwr_off = BT_VND_PWR_OFF;
        int pwr_on  = BT_VND_PWR_ON;
        g_vnd->op(BT_VND_OP_POWER_CTRL, &pwr_off);
        usleep(100000);
        if (g_vnd->op(BT_VND_OP_POWER_CTRL, &pwr_on) < 0) {
            fprintf(stderr, "[j5] BT_VND_PWR_ON failed\n");
            j5_close(NULL);
            return -1;
        }
        usleep(200000);

        int fd_arr[CH_MAX] = {-1, -1, -1, -1};
        int n = g_vnd->op(BT_VND_OP_USERIAL_OPEN, fd_arr);
        if (n <= 0 || fd_arr[0] < 0) {
            fprintf(stderr, "[j5] USERIAL_OPEN failed (ret=%d)\n", n);
            j5_close(NULL);
            return -1;
        }
        g_userial_opened = 1;

        if (n == 1) {
            g_unified_h4 = 1;
            g_cmd_out_fd = g_evt_in_fd = fd_arr[0];
        } else if (n == 2 && fd_arr[1] >= 0) {
            g_unified_h4 = 0;
            g_cmd_out_fd = g_evt_in_fd = fd_arr[0];
            g_acl_out_fd = g_acl_in_fd = fd_arr[1];
        } else if (n >= 4 && fd_arr[CH_CMD] >= 0 && fd_arr[CH_EVT] >= 0 &&
                   fd_arr[CH_ACL_OUT] >= 0 && fd_arr[CH_ACL_IN] >= 0) {
            g_unified_h4 = 0;
            g_cmd_out_fd = fd_arr[CH_CMD];
            g_evt_in_fd  = fd_arr[CH_EVT];
            g_acl_out_fd = fd_arr[CH_ACL_OUT];
            g_acl_in_fd  = fd_arr[CH_ACL_IN];
        } else {
            fprintf(stderr, "[j5] unexpected USERIAL_OPEN channel count: %d\n", n);
            j5_close(NULL);
            return -1;
        }

        drain_fd(g_evt_in_fd);
        drain_fd(g_acl_in_fd);

        pthread_mutex_lock(&g_mtx);
        g_fw_done = 0;
        pthread_mutex_unlock(&g_mtx);

        g_vnd->op(BT_VND_OP_FW_CFG, NULL);

        struct timespec ts;
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_sec += 5;

        pthread_mutex_lock(&g_mtx);
        while (g_fw_done == 0) {
            if (pthread_cond_timedwait(&g_cv, &g_mtx, &ts) == ETIMEDOUT) break;
        }
        int fw_res = g_fw_done;
        pthread_mutex_unlock(&g_mtx);

        if (fw_res <= 0) {
            fprintf(stderr, "[j5] BT_VND_OP_FW_CFG %s\n",
                    (fw_res == 0) ? "timed out" : "failed");
            j5_close(NULL);
            return -1;
        }

        int lpm = BT_VND_LPM_DISABLE;
        g_vnd->op(BT_VND_OP_LPM_SET_MODE, &lpm);
    } else {
        int smd3 = open("/dev/smd3", O_RDWR | O_NOCTTY);
        int smd2 = open("/dev/smd2", O_RDWR | O_NOCTTY);
        if (smd3 < 0 || smd2 < 0) {
            perror("[j5] open /dev/smd3 or /dev/smd2");
            if (smd3 >= 0) close(smd3);
            if (smd2 >= 0) close(smd2);
            return -1;
        }
        g_unified_h4 = 0;
        g_cmd_out_fd = g_evt_in_fd = smd3;
        g_acl_out_fd = g_acl_in_fd = smd2;
        drain_fd(g_evt_in_fd);
        drain_fd(g_acl_in_fd);
    }

    fds[0] = g_evt_in_fd;
    if (g_unified_h4) return 1;

    fds[1] = g_acl_in_fd;
    return 2;
}

static int j5_write_h4(void *ctx, const uint8_t *buf, size_t len) {
    (void)ctx;
    if (!buf || len < 2) return -1;

    if (g_unified_h4) {
        return (write_all_fd(g_cmd_out_fd, buf, len) < 0) ? -1 : (int)len;
    }

    uint8_t pkt_type = buf[0];
    const uint8_t *payload = buf + 1;
    size_t payload_len = len - 1;

    if (pkt_type == 0x01) {
        return (write_all_fd(g_cmd_out_fd, payload, payload_len) < 0) ? -1 : (int)len;
    }
    if (pkt_type == 0x02) {
        return (write_all_fd(g_acl_out_fd, payload, payload_len) < 0) ? -1 : (int)len;
    }
    if (pkt_type == 0x03) {
        return (int)len;
    }
    return -1;
}

static int j5_read_h4(void *ctx, int fd_idx, uint8_t *buf, size_t max_len) {
    (void)ctx;
    if (!buf || max_len < 6) return -1;

    if (g_unified_h4) {
        int r = read_all_fd(g_evt_in_fd, buf, 1);
        if (r <= 0) return r;

        size_t hdr_len = 0, payload_len = 0;
        if (buf[0] == 0x04) {
            hdr_len = 2;
        } else if (buf[0] == 0x02) {
            hdr_len = 4;
        } else if (buf[0] == 0x01) {
            hdr_len = 3;
        } else {
            return -1;
        }

        if (read_all_fd(g_evt_in_fd, buf + 1, hdr_len) != 1) return -1;

        if (buf[0] == 0x04) {
            payload_len = buf[2];
        } else if (buf[0] == 0x02) {
            payload_len = (size_t)buf[3] | ((size_t)buf[4] << 8);
        } else {
            payload_len = buf[3];
        }

        size_t total = 1 + hdr_len + payload_len;
        if (total > max_len) return -1;
        if (read_all_fd(g_evt_in_fd, buf + 1 + hdr_len, payload_len) != 1) return -1;
        return (int)total;
    }

    if (fd_idx == 0) {
        /* HCI Event (0x04): 1B event_code + 1B param_len + params */
        buf[0] = 0x04;
        int r = read_all_fd(g_evt_in_fd, buf + 1, 2);
        if (r <= 0) return r;

        size_t plen = buf[2];
        size_t total = 3 + plen;
        if (total > max_len) return -1;
        if (read_all_fd(g_evt_in_fd, buf + 3, plen) != 1) return -1;
        return (int)total;
    }

    if (fd_idx == 1) {
        /* HCI ACL (0x02): 2B handle_flags + 2B data_len + data */
        buf[0] = 0x02;
        int r = read_all_fd(g_acl_in_fd, buf + 1, 4);
        if (r <= 0) return r;

        size_t dlen = (size_t)buf[3] | ((size_t)buf[4] << 8);
        size_t total = 5 + dlen;
        if (total > max_len) return -1;
        if (read_all_fd(g_acl_in_fd, buf + 5, dlen) != 1) return -1;
        return (int)total;
    }

    return -1;
}

static bt_backend_t backend_j5 = {
    .abi_version = BT_BACKEND_ABI_VERSION,
    .name        = "j5-smd",
    .open        = j5_open,
    .write_h4    = j5_write_h4,
    .read_h4     = j5_read_h4,
    .close       = j5_close,
    .ctx         = NULL,
};

BT_EXPORT bt_backend_t *bt_backend_entry(void) {
    return &backend_j5;
}