#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

typedef enum {
    BT_VND_OP_POWER_CTRL,
    BT_VND_OP_FW_CFG,
    BT_VND_OP_SCO_CFG,
    BT_VND_OP_USERIAL_OPEN,
    BT_VND_OP_USERIAL_CLOSE,
    BT_VND_OP_GET_LPM_IDLE_TIMEOUT,
    BT_VND_OP_SET_LPM_MODE,
    BT_VND_OP_LPM_WAKE_SET_STATE,
    BT_VND_OP_EPILOG
} bt_vendor_opcode_t;

typedef enum {
    BT_VND_PWR_OFF,
    BT_VND_PWR_ON,
} bt_vendor_power_state_t;

typedef enum {
    BT_VND_OP_RESULT_SUCCESS,
    BT_VND_OP_RESULT_FAIL,
} bt_vendor_op_result_t;

typedef enum {
    CH_CMD,
    CH_EVT,
    CH_ACL_OUT,
    CH_ACL_IN,
    CH_MAX
} hdler_ch_t;

typedef void (*cfg_result_cb)(bt_vendor_op_result_t result);
typedef void* (*malloc_cb)(int size);
typedef void (*dealloc_cb)(void* p_buf);
typedef uint8_t (*cmd_xmit_cb)(uint16_t opcode, void* p_buf, void (*p_cback)(void*));

typedef struct {
    size_t size;
    cfg_result_cb fwcfg_cb;
    cfg_result_cb scocfg_cb;
    cfg_result_cb lpm_cb;
    cfg_result_cb audio_state_cb;
    malloc_cb alloc;
    dealloc_cb dealloc;
    cmd_xmit_cb xmit_cb;
    cfg_result_cb epilog_cb;
} bt_vendor_callbacks_t;

typedef struct {
    size_t size;
    int (*init)(const bt_vendor_callbacks_t* p_cb, unsigned char* local_bdaddr);
    int (*op)(bt_vendor_opcode_t opcode, void* param);
    void (*cleanup)(void);
} bt_vendor_interface_t;

static pthread_mutex_t g_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
static int g_fw_done = 0;
static bt_vendor_op_result_t g_fw_res = BT_VND_OP_RESULT_FAIL;

static void on_fwcfg(bt_vendor_op_result_t res) {
    pthread_mutex_lock(&g_mtx);
    g_fw_res = res;
    g_fw_done = 1;
    pthread_cond_signal(&g_cond);
    pthread_mutex_unlock(&g_mtx);
}
static void on_noop_res(bt_vendor_op_result_t res) { (void)res; }
static void* on_alloc(int size) { return malloc((size_t)size); }
static void on_dealloc(void* p) { free(p); }
static uint8_t on_xmit(uint16_t op, void* buf, void (*cb)(void*)) {
    (void)op; (void)buf; (void)cb;
    return 0;
}

static void read_bdaddr(uint8_t addr[6]) {
    uint8_t def[6] = {0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
    memcpy(addr, def, 6);
    FILE* f = fopen("/efs/bluetooth/bt_addr", "r");
    if (!f) return;
    unsigned int b[6];
    if (fscanf(f, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6) {
        for (int i = 0; i < 6; i++) addr[i] = (uint8_t)b[i];
    }
    fclose(f);
}

static int write_all(int fd, const uint8_t* buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

static int read_exact(int fd, uint8_t* buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = read(fd, buf + off, len - off);
        if (n <= 0) {
            if (n < 0 && errno == EINTR) continue;
            return -1;
        }
        off += (size_t)n;
    }
    return 0;
}

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <win_ip> <port>\n", argv[0]);
        return 1;
    }
    const char* host = argv[1];
    int port = atoi(argv[2]);

    void* lib = dlopen("/system/lib/libbt-vendor.so", RTLD_NOW);
    if (!lib) {
        fprintf(stderr, "dlopen failed: %s\n", dlerror());
        return 1;
    }
    bt_vendor_interface_t* vnd = (bt_vendor_interface_t*)dlsym(lib, "BLUETOOTH_VENDOR_LIB_INTERFACE");
    if (!vnd) {
        fprintf(stderr, "dlsym BLUETOOTH_VENDOR_LIB_INTERFACE failed\n");
        return 1;
    }

    uint8_t bdaddr[6];
    read_bdaddr(bdaddr);
    printf("BD_ADDR: %02x:%02x:%02x:%02x:%02x:%02x\n",
           bdaddr[0], bdaddr[1], bdaddr[2], bdaddr[3], bdaddr[4], bdaddr[5]);

    bt_vendor_callbacks_t cbs = {
        .size = sizeof(bt_vendor_callbacks_t),
        .fwcfg_cb = on_fwcfg,
        .scocfg_cb = on_noop_res,
        .lpm_cb = on_noop_res,
        .audio_state_cb = on_noop_res,
        .alloc = on_alloc,
        .dealloc = on_dealloc,
        .xmit_cb = on_xmit,
        .epilog_cb = on_noop_res,
    };

    if (vnd->init(&cbs, bdaddr) != 0) {
        fprintf(stderr, "vnd->init failed\n");
        return 1;
    }

    int pwr = BT_VND_PWR_OFF;
    vnd->op(BT_VND_OP_POWER_CTRL, &pwr);
    usleep(100000);
    pwr = BT_VND_PWR_ON;
    if (vnd->op(BT_VND_OP_POWER_CTRL, &pwr) < 0) {
        fprintf(stderr, "BT_VND_OP_POWER_CTRL ON failed\n");
        return 1;
    }

    vnd->op(BT_VND_OP_FW_CFG, NULL);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 5;
    pthread_mutex_lock(&g_mtx);
    while (!g_fw_done) {
        if (pthread_cond_timedwait(&g_mtx, &g_mtx, &ts) == ETIMEDOUT) break;
    }
    pthread_mutex_unlock(&g_mtx);
    printf("FW_CFG done=%d res=%d\n", g_fw_done, g_fw_res);

    int fds[CH_MAX] = {-1, -1, -1, -1};
    int n_fds = vnd->op(BT_VND_OP_USERIAL_OPEN, fds);
    printf("USERIAL_OPEN ret=%d fds=[%d, %d, %d, %d]\n", n_fds, fds[0], fds[1], fds[2], fds[3]);

    int fd_cmd     = fds[CH_CMD];
    int fd_evt     = (fds[CH_EVT] >= 0) ? fds[CH_EVT] : fds[CH_CMD];
    int fd_acl_out = (fds[CH_ACL_OUT] >= 0) ? fds[CH_ACL_OUT] : fds[CH_ACL_IN];
    int fd_acl_in  = (fds[CH_ACL_IN] >= 0) ? fds[CH_ACL_IN] : fds[CH_ACL_OUT];

    if (fd_cmd < 0 || fd_evt < 0 || fd_acl_out < 0 || fd_acl_in < 0) {
        fprintf(stderr, "Failed to open SMD channels (turn Android Bluetooth OFF first)\n");
        return 1;
    }

    int sock = socket(AF_INET, SOCK_STREAM, 0);
    int one = 1;
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, host, &sa.sin_addr);

    if (connect(sock, (struct sockaddr*)&sa, sizeof(sa)) < 0) {
        perror("connect");
        return 1;
    }
    printf("Connected to %s:%d\n", host, port);

    struct pollfd pfds[3] = {
        { .fd = sock,      .events = POLLIN },
        { .fd = fd_evt,    .events = POLLIN },
        { .fd = fd_acl_in, .events = POLLIN },
    };

    uint8_t pkt[4096];
    while (poll(pfds, 3, -1) > 0) {
        // Windows -> Phone (strip 1-byte H4 header for SMD channels)
        if (pfds[0].revents & POLLIN) {
            uint8_t ptype = 0;
            if (read_exact(sock, &ptype, 1) < 0) break;
            if (ptype == 0x01) {
                if (read_exact(sock, pkt, 3) < 0) break;
                uint8_t plen = pkt[2];
                if (plen > 0 && read_exact(sock, pkt + 3, plen) < 0) break;
                if (write(fd_cmd, pkt, 3 + plen) < 0) perror("write smd3");
            } else if (ptype == 0x02) {
                if (read_exact(sock, pkt, 4) < 0) break;
                uint16_t plen = (uint16_t)(pkt[2] | (pkt[3] << 8));
                if (plen + 4 > sizeof(pkt)) break;
                if (plen > 0 && read_exact(sock, pkt + 4, plen) < 0) break;
                if (write(fd_acl_out, pkt, 4 + plen) < 0) perror("write smd2");
            } else {
                fprintf(stderr, "Unknown H4 type from PC: 0x%02x\n", ptype);
                break;
            }
        }
        if (pfds[0].revents & (POLLERR | POLLHUP)) break;

        // /dev/smd3 -> Windows (prepend 0x04 HCI Event)
        if (pfds[1].revents & POLLIN) {
            pkt[0] = 0x04;
            ssize_t n = read(fd_evt, pkt + 1, sizeof(pkt) - 1);
            if (n > 0 && write_all(sock, pkt, (size_t)n + 1) < 0) break;
        }

        // /dev/smd2 -> Windows (prepend 0x02 HCI ACL)
        if (pfds[2].revents & POLLIN) {
            pkt[0] = 0x02;
            ssize_t n = read(fd_acl_in, pkt + 1, sizeof(pkt) - 1);
            if (n > 0 && write_all(sock, pkt, (size_t)n + 1) < 0) break;
        }
    }

    close(sock);
    vnd->op(BT_VND_OP_USERIAL_CLOSE, NULL);
    pwr = BT_VND_PWR_OFF;
    vnd->op(BT_VND_OP_POWER_CTRL, &pwr);
    vnd->cleanup();
    return 0;
}