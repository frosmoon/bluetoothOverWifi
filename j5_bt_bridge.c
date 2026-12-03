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
#include <stdatomic.h>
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
static atomic_int g_stop = 0;
static int g_sock = -1;
static int g_fd_cmd = -1;
static int g_fd_acl_out = -1;

#define H4_MAX_FRAME (1u + 4u + 0xFFFFu)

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
        ssize_t n = send(fd, buf + off, len - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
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

static int recv_exact(int fd, uint8_t* buf, size_t len) {
    size_t off = 0;
    while (off < len && !g_stop) {
        ssize_t n = recv(fd, buf + off, len - off, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        off += (size_t)n;
    }
    return off == len ? 0 : -1;
}

static int write_smd_packet(int fd, const uint8_t* packet, size_t len, const char* channel) {
    ssize_t n;
    do {
        n = write(fd, packet, len);
    } while (n < 0 && errno == EINTR && !g_stop);
    if (n < 0 || (size_t)n != len) {
        fprintf(stderr, "SMD %s packet write failed: wrote %ld/%zu bytes (%s)\n",
                channel, (long)n, len, n < 0 ? strerror(errno) : "short message write");
        return -1;
    }
    return 0;
}

static void* tcp_to_smd(void* unused) {
    (void)unused;
    uint8_t* frame = malloc(H4_MAX_FRAME);
    if (!frame) {
        perror("malloc H4 frame");
        g_stop = 1;
        return NULL;
    }

    while (!g_stop) {
        uint8_t type;
        size_t frame_len;
        if (recv_exact(g_sock, &type, 1) < 0) {
            if (!g_stop) fprintf(stderr, "TCP->SMD socket closed while reading H4 type\n");
            break;
        }
        frame[0] = type;
        if (type == 0x01) {
            if (recv_exact(g_sock, frame + 1, 3) < 0) {
                fprintf(stderr, "Truncated HCI command header from Windows\n");
                break;
            }
            frame_len = 4u + frame[3];
            if (recv_exact(g_sock, frame + 4, frame[3]) < 0) {
                fprintf(stderr, "Truncated HCI command payload from Windows\n");
                break;
            }
            if (write_smd_packet(g_fd_cmd, frame + 1, frame_len - 1, "command") < 0) break;
        } else if (type == 0x02) {
            if (recv_exact(g_sock, frame + 1, 4) < 0) {
                fprintf(stderr, "Truncated ACL header from Windows\n");
                break;
            }
            uint16_t data_len = (uint16_t)(frame[3] | ((uint16_t)frame[4] << 8));
            frame_len = 5u + data_len;
            if (frame_len > H4_MAX_FRAME || recv_exact(g_sock, frame + 5, data_len) < 0) {
                fprintf(stderr, "Truncated/oversized ACL payload from Windows (%u bytes)\n", data_len);
                break;
            }
            if (write_smd_packet(g_fd_acl_out, frame + 1, frame_len - 1, "ACL-out") < 0) break;
        } else {
            fprintf(stderr, "Unsupported H4 packet from Windows: 0x%02x\n", type);
            break;
        }
    }

    g_stop = 1;
    shutdown(g_sock, SHUT_RDWR);
    free(frame);
    return NULL;
}

static int send_h4_frame(int sock, const uint8_t* frame, size_t len) {
    return write_all(sock, frame, len);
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
    if (sock < 0) {
        perror("socket");
        return 1;
    }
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
    g_sock = sock;
    g_fd_cmd = fd_cmd;
    g_fd_acl_out = fd_acl_out;
    g_stop = 0;
    pthread_t tx_thread;
    if (pthread_create(&tx_thread, NULL, tcp_to_smd, NULL) != 0) {
        perror("pthread_create tcp_to_smd");
        close(sock);
        return 1;
    }

    struct pollfd pfds[2] = {
        { .fd = fd_evt,    .events = POLLIN },
        { .fd = fd_acl_in, .events = POLLIN },
    };
    uint8_t* pkt = malloc(H4_MAX_FRAME);
    if (!pkt) {
        perror("malloc SMD frame");
        g_stop = 1;
    }
    while (!g_stop && pkt != NULL) {
        int ready = poll(pfds, 2, 100);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0) {
            perror("poll SMD");
            break;
        }
        if (ready == 0) continue;

        for (int i = 0; i < 2; ++i) {
            if (pfds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                fprintf(stderr, "SMD input channel %d disconnected (revents=0x%x)\n",
                        i, pfds[i].revents);
                g_stop = 1;
                break;
            }
            if (!(pfds[i].revents & POLLIN)) continue;

            ssize_t n = read(pfds[i].fd, pkt + 1, H4_MAX_FRAME - 1);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                fprintf(stderr, "SMD input channel %d read failed: %s\n",
                        i, n == 0 ? "empty packet" : strerror(errno));
                g_stop = 1;
                break;
            }
            uint8_t type = i == 0 ? 0x04 : 0x02;
            size_t expected;
            if (type == 0x04) {
                if (n < 2) expected = 0;
                else expected = 2u + pkt[2];
            } else {
                if (n < 4) expected = 0;
                else expected = 4u + (size_t)pkt[3] + ((size_t)pkt[4] << 8);
            }
            if (expected == 0 || (size_t)n != expected) {
                fprintf(stderr, "Malformed SMD %s packet: got %ld bytes, expected %zu\n",
                        type == 0x04 ? "event" : "ACL", (long)n, expected);
                g_stop = 1;
                break;
            }
            pkt[0] = type;
            if (send_h4_frame(sock, pkt, (size_t)n + 1) < 0) {
                perror("send H4 packet");
                g_stop = 1;
                break;
            }
        }
    }

    free(pkt);
    g_stop = 1;
    shutdown(sock, SHUT_RDWR);
    pthread_join(tx_thread, NULL);
    close(sock);
    vnd->op(BT_VND_OP_USERIAL_CLOSE, NULL);
    pwr = BT_VND_PWR_OFF;
    vnd->op(BT_VND_OP_POWER_CTRL, &pwr);
    vnd->cleanup();
    return 0;
}
