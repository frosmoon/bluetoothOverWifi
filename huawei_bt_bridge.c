#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <unistd.h>
#include <dlfcn.h>
#include <poll.h>
#include <pthread.h>
#include <arpa/inet.h>
#include <sys/socket.h>

typedef enum {
    BT_VND_OP_POWER_CTRL,
    BT_VND_OP_FW_CFG,
    BT_VND_OP_SCO_CFG,
    BT_VND_OP_USERIAL_OPEN,
    BT_VND_OP_USERIAL_CLOSE,
    BT_VND_OP_GET_LPM_IDLE_TIMEOUT,
    BT_VND_OP_SET_AUDIO_STATE,
    BT_VND_OP_EPILOG
} bt_vendor_opcode_t;

typedef enum { BT_VND_PWR_OFF, BT_VND_PWR_ON } bt_vendor_power_state_t;
typedef enum { BT_VND_OP_RESULT_SUCCESS, BT_VND_OP_RESULT_FAIL } bt_vendor_op_result_t;

typedef void (*cfg_result_cb)(bt_vendor_op_result_t result);
typedef void* (*malloc_cb)(int size);
typedef void (*dealloc_cb)(void *p_buf);
typedef uint8_t (*cmd_xmit_cb)(uint16_t opcode, void *p_buf, void (*p_cback)(void *));

typedef struct {
    size_t size;
    cfg_result_cb fwcfg_cb;
    cfg_result_cb scocfg_cb;
    cfg_result_cb lpm_cb;
    void *audio_state_cb;
    malloc_cb alloc;
    dealloc_cb dealloc;
    cmd_xmit_cb xmit_cb;
    cfg_result_cb epilog_cb;
} bt_vendor_callbacks_t;

typedef struct {
    size_t size;
    int (*init)(const bt_vendor_callbacks_t *p_cb, unsigned char *local_bdaddr);
    int (*op)(bt_vendor_opcode_t opcode, void *param);
    void (*cleanup)(void);
} bt_vendor_interface_t;

static volatile int fw_done = 0;
static int uart_fd = -1;
static int net_fd = -1;

static void on_fwcfg(bt_vendor_op_result_t res) {
    printf("[+] Broadcom firmware patch complete (status=%d)\n", res);
    fw_done = 1;
}
static void on_dummy(bt_vendor_op_result_t res) { (void)res; }
static void* vnd_alloc(int size) { return malloc(size + 8); }
static void vnd_dealloc(void *p) { free(p); }

static int read_exact_fd(int fd, uint8_t *buf, int len, int timeout_ms) {
    int got = 0;
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    while (got < len) {
        int pr = poll(&pfd, 1, timeout_ms);
        if (pr <= 0) return -1;
        int r = read(fd, buf + got, len - got);
        if (r <= 0) return -1;
        got += r;
    }
    return got;
}

// Synchronous H4 command/event exchange used exclusively during BT_VND_OP_FW_CFG
static uint8_t vnd_xmit(uint16_t opcode, void *p_buf, void (*p_cback)(void *)) {
    (void)opcode;
    uint8_t *hdr = (uint8_t *)p_buf;
    uint16_t len = *(uint16_t *)(hdr + 2);
    uint16_t offset = *(uint16_t *)(hdr + 4);
    uint8_t *payload = hdr + 8 + offset;

    uint8_t pkt[300];
    pkt[0] = 0x01; // H4 HCI Command
    memcpy(pkt + 1, payload, len);
    if (write(uart_fd, pkt, len + 1) != len + 1) return 0;

    // Read H4 Event header: [0x04][evt_code][param_len]
    uint8_t evt_hdr[3];
    if (read_exact_fd(uart_fd, evt_hdr, 3, 2000) != 3 || evt_hdr[0] != 0x04) {
        fprintf(stderr, "[-] Timeout waiting for HCI event on opcode 0x%04X\n", opcode);
        return 0;
    }

    uint8_t param_len = evt_hdr[2];
    uint8_t *rsp = (uint8_t *)vnd_alloc(2 + param_len);
    *(uint16_t *)(rsp + 0) = 0x1000;
    *(uint16_t *)(rsp + 2) = 2 + param_len;
    *(uint16_t *)(rsp + 4) = 0;
    rsp[8] = evt_hdr[1];
    rsp[9] = param_len;
    if (param_len > 0 && read_exact_fd(uart_fd, rsp + 10, param_len, 2000) != param_len) {
        vnd_dealloc(rsp);
        return 0;
    }

    if (p_cback) p_cback(rsp);
    return 1;
}

void *uart_to_tcp(void *arg) {
    (void)arg;
    uint8_t buf[2048];
    while (1) {
        int n = read(uart_fd, buf, sizeof(buf));
        if (n <= 0) break;
        if (net_fd >= 0) send(net_fd, buf, n, 0);
    }
    return NULL;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "Usage: %s <WIN_IP> <PORT>\n", argv[0]);
        return 1;
    }
    const char *win_ip = argv[1];
    int win_port = atoi(argv[2]);

    void *lib = dlopen("/vendor/lib64/hw/libbt-vendor.so", RTLD_NOW);
    if (!lib) lib = dlopen("/system/lib64/hw/libbt-vendor.so", RTLD_NOW);
    if (!lib) { fprintf(stderr, "[-] dlopen failed: %s\n", dlerror()); return 1; }

    bt_vendor_interface_t *vnd = (bt_vendor_interface_t *)dlsym(lib, "BLUETOOTH_VENDOR_LIB_INTERFACE");
    if (!vnd) { fprintf(stderr, "[-] dlsym failed\n"); return 1; }

    bt_vendor_callbacks_t cbs = {
        .size = sizeof(bt_vendor_callbacks_t),
        .fwcfg_cb = on_fwcfg,
        .scocfg_cb = on_dummy,
        .lpm_cb = on_dummy,
        .alloc = vnd_alloc,
        .dealloc = vnd_dealloc,
        .xmit_cb = vnd_xmit,
        .epilog_cb = on_dummy
    };

    uint8_t bdaddr[6] = {0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
    vnd->init(&cbs, bdaddr);

    // Explicit OFF -> ON cold-resets BCM4345C0 back to 115200 baud
    int pwr_off = BT_VND_PWR_OFF;
    int pwr_on  = BT_VND_PWR_ON;
    vnd->op(BT_VND_OP_POWER_CTRL, &pwr_off);
    usleep(200000);
    vnd->op(BT_VND_OP_POWER_CTRL, &pwr_on);
    usleep(200000);

    int fd_array[4] = {-1};
    vnd->op(BT_VND_OP_USERIAL_OPEN, fd_array);
    uart_fd = fd_array[0];
    printf("[+] Opened /dev/ttyAMA4 (fd=%d)\n", uart_fd);

    printf("[*] Uploading Broadcom firmware patch...\n");
    vnd->op(BT_VND_OP_FW_CFG, NULL);
    while (!fw_done) usleep(10000);

    // Start forwarding UART -> TCP only after FW_CFG finishes
    pthread_t tid;
    pthread_create(&tid, NULL, uart_to_tcp, NULL);

    net_fd = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in dst = { .sin_family = AF_INET, .sin_port = htons(win_port) };
    inet_pton(AF_INET, win_ip, &dst.sin_addr);

    if (connect(net_fd, (struct sockaddr *)&dst, sizeof(dst)) < 0) {
        perror("[-] TCP connect to Windows failed");
        return 1;
    }
    printf("[+] Connected to Windows host %s:%d\n", win_ip, win_port);

    uint8_t buf[2048];
    int n;
    while ((n = recv(net_fd, buf, sizeof(buf), 0)) > 0) {
        write(uart_fd, buf, n);
    }
    return 0;
}