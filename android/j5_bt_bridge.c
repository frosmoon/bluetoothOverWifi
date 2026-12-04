#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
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

typedef enum { BT_VND_PWR_OFF, BT_VND_PWR_ON } bt_vendor_power_state_t;
typedef enum { BT_VND_OP_RESULT_SUCCESS, BT_VND_OP_RESULT_FAIL } bt_vendor_op_result_t;
typedef enum { CH_CMD, CH_EVT, CH_ACL_OUT, CH_ACL_IN, CH_MAX } hdler_ch_t;

typedef struct {
    uint16_t event;
    uint16_t len;
    uint16_t offset;
    uint16_t layer_specific;
    uint8_t data[];
} HC_BT_HDR;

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

static volatile sig_atomic_t g_quit = 0;
static atomic_int g_stop = 0;
static atomic_int g_sock = -1;
static int g_fd_cmd = -1;
static int g_fd_evt = -1;
static int g_fd_acl_out = -1;
static uint8_t g_bdaddr[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};

#define H4_MAX_FRAME (1u + 4u + 0xFFFFu)

static void on_sig(int sig) {
    (void)sig;
    g_quit = 1;
    g_stop = 1;
    int s = atomic_load(&g_sock);
    if (s >= 0) shutdown(s, SHUT_RDWR);
}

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

static int write_smd_packet(int fd, const uint8_t* packet, size_t len, const char* channel) {
    ssize_t n;
    do {
        n = write(fd, packet, len);
    } while (n < 0 && errno == EINTR && !g_stop);
    if (n < 0 || (size_t)n != len) {
        fprintf(stderr, "SMD %s write failed: %ld/%zu (%s)\n",
                channel, (long)n, len, n < 0 ? strerror(errno) : "short write");
        return -1;
    }
    return 0;
}

static uint8_t on_xmit(uint16_t opcode, void* p_buf, void (*p_cback)(void*)) {
    (void)opcode;
    if (!p_buf || g_fd_cmd < 0 || g_fd_evt < 0) return 0;

    HC_BT_HDR* hdr = (HC_BT_HDR*)p_buf;
    if (write_smd_packet(g_fd_cmd, hdr->data + hdr->offset, hdr->len, "fw-cmd") < 0) return 0;

    while (1) {
        struct pollfd pfd = { .fd = g_fd_evt, .events = POLLIN };
        if (poll(&pfd, 1, 2000) <= 0 || !(pfd.revents & POLLIN)) {
            fprintf(stderr, "FW_CFG xmit timeout waiting for event\n");
            return 0;
        }

        uint8_t evt_buf[512];
        ssize_t n = read(g_fd_evt, evt_buf, sizeof(evt_buf));
        if (n < 2) return 0;

        // Skip Qualcomm 0xFF vendor debug events so FW_CFG receives the real Command Complete
        if (evt_buf[0] == 0xFF) continue;

        if (p_cback) {
            HC_BT_HDR* evt = (HC_BT_HDR*)on_alloc((int)(sizeof(HC_BT_HDR) + (size_t)n));
            if (evt) {
                evt->event = 0x1000;
                evt->len = (uint16_t)n;
                evt->offset = 0;
                evt->layer_specific = 0;
                memcpy(evt->data, evt_buf, (size_t)n);
                p_cback(evt);
            }
        }
        return 1;
    }
}

static bool parse_mac(FILE* f, uint8_t addr[6]) {
    if (!f) return false;
    unsigned int b[6];
    bool ok = (fscanf(f, " %x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) == 6);
    if (ok) {
        for (int i = 0; i < 6; i++) addr[i] = (uint8_t)b[i];
    }
    return ok;
}

static void read_bdaddr(uint8_t addr[6]) {
    uint8_t def[6] = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    memcpy(addr, def, 6);

    FILE* f = fopen("/efs/bluetooth/bt_addr", "r");
    if (f) {
        bool ok = parse_mac(f, addr);
        fclose(f);
        if (ok) return;
    }
    f = popen("getprop ro.boot.btmacaddr", "r");
    if (f) {
        parse_mac(f, addr);
        pclose(f);
    }
}

static size_t sanitize_hci_event(uint8_t* tx_frame, size_t out_len) {
    // tx_frame layout: [0]=0x04, [1]=evt_code, [2]=param_len, [3]=num_pkts, [4..5]=opcode, [6]=status, [7..]=payload
    if (out_len < 7 || tx_frame[1] != 0x0E) return out_len;

    uint16_t opcode = (uint16_t)(tx_frame[4] | ((uint16_t)tx_frame[5] << 8));
    uint8_t status = tx_frame[6];

    if (status != 0x00) {
        printf("[HCI ERR] opcode=0x%04X status=0x%02X\n", opcode, status);
    }

    // Ensure Read_BD_ADDR (0x1009) never returns 00:00:00:00:00:00 (LSB-first on wire)
    if (opcode == 0x1009 && status == 0x00 && out_len >= 13) {
        bool all_zero = true;
        for (int i = 0; i < 6; i++) {
            if (tx_frame[7 + i] != 0x00) all_zero = false;
        }
        if (all_zero) {
            for (int i = 0; i < 6; i++) tx_frame[7 + i] = g_bdaddr[5 - i];
            printf("[HCI FIX] Replaced zero BD_ADDR with %02x:%02x:%02x:%02x:%02x:%02x\n",
                   g_bdaddr[0], g_bdaddr[1], g_bdaddr[2], g_bdaddr[3], g_bdaddr[4], g_bdaddr[5]);
        }
    }
    // Spoof optional BT 4.1 init commands if unsupported on WCN3620
    else if (opcode == 0x0C6D && status != 0x00) { // Write_LE_Host_Support
        tx_frame[2] = 4;
        tx_frame[6] = 0x00;
        out_len = 7;
    } else if ((opcode == 0x0C58 || opcode == 0x2007) && status != 0x00) { // Read Tx Power
        tx_frame[2] = 5;
        tx_frame[6] = 0x00;
        tx_frame[7] = 0x04;
        out_len = 8;
    } else if (opcode == 0x201C && (status != 0x00 || out_len < 15)) { // LE_Read_Supported_States
        static const uint8_t le_states[8] = {0xFF, 0xFF, 0xFF, 0x1F, 0x00, 0x00, 0x00, 0x00};
        tx_frame[2] = 12;
        tx_frame[6] = 0x00;
        memcpy(tx_frame + 7, le_states, 8);
        out_len = 15;
    }

    return out_len;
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

static void* tcp_to_smd(void* unused) {
    (void)unused;
    int sock = atomic_load(&g_sock);
    uint8_t* frame = malloc(H4_MAX_FRAME);
    if (!frame) {
        g_stop = 1;
        return NULL;
    }

    while (!g_stop) {
        uint8_t type;
        size_t frame_len;
        if (recv_exact(sock, &type, 1) < 0) break;

        frame[0] = type;
        if (type == 0x01) {
            if (recv_exact(sock, frame + 1, 3) < 0) break;
            frame_len = 4u + frame[3];
            if (recv_exact(sock, frame + 4, frame[3]) < 0) break;
            if (write_smd_packet(g_fd_cmd, frame + 1, frame_len - 1, "command") < 0) break;
        } else if (type == 0x02) {
            if (recv_exact(sock, frame + 1, 4) < 0) break;
            uint16_t data_len = (uint16_t)(frame[3] | ((uint16_t)frame[4] << 8));
            frame_len = 5u + data_len;
            if (frame_len > H4_MAX_FRAME || recv_exact(sock, frame + 5, data_len) < 0) break;
            if (write_smd_packet(g_fd_acl_out, frame + 1, frame_len - 1, "ACL-out") < 0) break;
        } else if (type == 0x03) {
            if (recv_exact(sock, frame + 1, 3) < 0) break;
            if (recv_exact(sock, frame + 4, frame[3]) < 0) break;
        } else if (type == 0x05) {
            if (recv_exact(sock, frame + 1, 4) < 0) break;
            uint16_t data_len = (uint16_t)((frame[3] | ((uint16_t)frame[4] << 8)) & 0x3FFFu);
            if (5u + data_len > H4_MAX_FRAME || recv_exact(sock, frame + 5, data_len) < 0) break;
        } else {
            fprintf(stderr, "Unsupported H4 packet: 0x%02x\n", type);
            break;
        }
    }

    g_stop = 1;
    shutdown(sock, SHUT_RDWR);
    free(frame);
    return NULL;
}

int main(int argc, char** argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <host_ip> <port>\n", argv[0]);
        return 1;
    }
    const char* host = argv[1];
    int port = atoi(argv[2]);

    struct sigaction sa_sig = {0};
    sa_sig.sa_handler = on_sig;
    sigaction(SIGINT, &sa_sig, NULL);
    sigaction(SIGTERM, &sa_sig, NULL);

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

    read_bdaddr(g_bdaddr);
    printf("BD_ADDR: %02x:%02x:%02x:%02x:%02x:%02x\n",
           g_bdaddr[0], g_bdaddr[1], g_bdaddr[2], g_bdaddr[3], g_bdaddr[4], g_bdaddr[5]);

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

    if (vnd->init(&cbs, g_bdaddr) != 0) {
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

    int fds[CH_MAX] = {-1, -1, -1, -1};
    int n_fds = vnd->op(BT_VND_OP_USERIAL_OPEN, fds);
    printf("USERIAL_OPEN ret=%d fds=[%d, %d, %d, %d]\n", n_fds, fds[0], fds[1], fds[2], fds[3]);

    int fd_cmd     = fds[CH_CMD];
    int fd_evt     = (fds[CH_EVT] >= 0) ? fds[CH_EVT] : fds[CH_CMD];
    int fd_acl_out = (fds[CH_ACL_OUT] >= 0) ? fds[CH_ACL_OUT] : fds[CH_ACL_IN];
    int fd_acl_in  = (fds[CH_ACL_IN] >= 0) ? fds[CH_ACL_IN] : fds[CH_ACL_OUT];

    if (fd_cmd < 0 || fd_evt < 0 || fd_acl_out < 0 || fd_acl_in < 0) {
        fprintf(stderr, "Failed to open SMD channels\n");
        return 1;
    }
    g_fd_cmd = fd_cmd;
    g_fd_evt = fd_evt;
    g_fd_acl_out = fd_acl_out;

    vnd->op(BT_VND_OP_FW_CFG, NULL);
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += 5;
    pthread_mutex_lock(&g_mtx);
    while (!g_fw_done) {
        if (pthread_cond_timedwait(&g_cond, &g_mtx, &ts) == ETIMEDOUT) break;
    }
    pthread_mutex_unlock(&g_mtx);
    printf("FW_CFG done=%d res=%d\n", g_fw_done, g_fw_res);

    uint8_t lpm = 0;
    vnd->op(BT_VND_OP_SET_LPM_MODE, &lpm);

    uint8_t* rx_buf[2] = { malloc(H4_MAX_FRAME), malloc(H4_MAX_FRAME) };
    uint8_t* tx_frame = malloc(H4_MAX_FRAME + 16u);
    if (!rx_buf[0] || !rx_buf[1] || !tx_frame) g_quit = 1;

    while (!g_quit) {
        int sock = socket(AF_INET, SOCK_STREAM, 0);
        if (sock < 0) { sleep(1); continue; }
        int one = 1;
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        struct sockaddr_in sa = {0};
        sa.sin_family = AF_INET;
        sa.sin_port = htons((uint16_t)port);
        inet_pton(AF_INET, host, &sa.sin_addr);

        atomic_store(&g_sock, sock);
        if (connect(sock, (struct sockaddr*)&sa, sizeof(sa)) < 0) {
            atomic_store(&g_sock, -1);
            close(sock);
            if (!g_quit) sleep(1);
            continue;
        }

        printf("Connected to %s:%d\n", host, port);
        g_stop = 0;
        size_t rx_len[2] = {0, 0};

        pthread_t tx_thread;
        if (pthread_create(&tx_thread, NULL, tcp_to_smd, NULL) != 0) {
            atomic_store(&g_sock, -1);
            close(sock);
            break;
        }

        struct pollfd pfds[2] = {
            { .fd = fd_evt, .events = POLLIN },
            { .fd = (fd_acl_in != fd_evt) ? fd_acl_in : -1, .events = POLLIN },
        };

        while (!g_stop && !g_quit) {
            int ready = poll(pfds, 2, 100);
            if (ready < 0 && errno == EINTR) continue;
            if (ready < 0) break;
            if (ready == 0) continue;

            for (int i = 0; i < 2; ++i) {
                if (pfds[i].fd < 0) continue;
                if (pfds[i].revents & (POLLERR | POLLHUP | POLLNVAL)) {
                    g_stop = 1;
                    break;
                }
                if (!(pfds[i].revents & POLLIN)) continue;

                ssize_t n = read(pfds[i].fd, rx_buf[i] + rx_len[i], H4_MAX_FRAME - rx_len[i]);
                if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
                if (n <= 0) {
                    g_stop = 1;
                    break;
                }
                rx_len[i] += (size_t)n;

                uint8_t type = (i == 0) ? 0x04 : 0x02;
                size_t hdr_len = (i == 0) ? 2u : 4u;

                while (rx_len[i] >= hdr_len) {
                    size_t pkt_len = (i == 0)
                        ? (2u + (size_t)rx_buf[0][1])
                        : (4u + (size_t)rx_buf[1][2] + ((size_t)rx_buf[1][3] << 8));

                    if (pkt_len > H4_MAX_FRAME) {
                        fprintf(stderr, "Oversized SMD packet (%zu bytes)\n", pkt_len);
                        g_stop = 1;
                        break;
                    }
                    if (rx_len[i] < pkt_len) break;

                    // Drop Qualcomm 0xFF vendor debug events on /dev/smd3
                    if (!(i == 0 && rx_buf[0][0] == 0xFF)) {
                        tx_frame[0] = type;
                        memcpy(tx_frame + 1, rx_buf[i], pkt_len);
                        size_t out_len = 1u + pkt_len;
                        if (i == 0) out_len = sanitize_hci_event(tx_frame, out_len);

                        if (write_all(sock, tx_frame, out_len) < 0) {
                            g_stop = 1;
                            break;
                        }
                    }

                    rx_len[i] -= pkt_len;
                    if (rx_len[i] > 0) {
                        memmove(rx_buf[i], rx_buf[i] + pkt_len, rx_len[i]);
                    }
                }
                if (g_stop) break;
            }
        }

        g_stop = 1;
        shutdown(sock, SHUT_RDWR);
        pthread_join(tx_thread, NULL);
        atomic_store(&g_sock, -1);
        close(sock);
        if (!g_quit) {
            printf("Disconnected, reconnecting in 1s...\n");
            sleep(1);
        }
    }

    free(rx_buf[0]);
    free(rx_buf[1]);
    free(tx_frame);
    vnd->op(BT_VND_OP_USERIAL_CLOSE, NULL);
    pwr = BT_VND_PWR_OFF;
    vnd->op(BT_VND_OP_POWER_CTRL, &pwr);
    vnd->cleanup();
    return 0;
}
