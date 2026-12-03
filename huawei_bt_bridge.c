#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

typedef enum {
  BT_VND_OP_POWER_CTRL,
  BT_VND_OP_FW_CFG,
  BT_VND_OP_SCO_CFG,
  BT_VND_OP_USERIAL_OPEN,
  BT_VND_OP_USERIAL_CLOSE,
  BT_VND_OP_GET_LPM_IDLE_TIMEOUT,
  BT_VND_OP_LPM_SET_MODE,
  BT_VND_OP_LPM_WAKE_SET_STATE,
  BT_VND_OP_SET_AUDIO_STATE,
  BT_VND_OP_EPILOG
} bt_vendor_opcode_t;

typedef enum { BT_VND_PWR_OFF, BT_VND_PWR_ON } bt_vendor_power_state_t;
typedef enum {
  BT_VND_OP_RESULT_SUCCESS,
  BT_VND_OP_RESULT_FAIL
} bt_vendor_op_result_t;

typedef void (*cfg_result_cb)(bt_vendor_op_result_t result);
typedef void *(*malloc_cb)(int size);
typedef void (*dealloc_cb)(void *p_buf);
typedef uint8_t (*cmd_xmit_cb)(uint16_t opcode, void *p_buf,
                               void (*p_cback)(void *));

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

static atomic_int fw_done = 0;
static int uart_fd = -1;
static atomic_int net_fd = -1;
static atomic_int fw_failed = 0;
static pthread_mutex_t net_tx_lock = PTHREAD_MUTEX_INITIALIZER;

void log_info(const char *msg) { fprintf(stdout, "[+] %s\n", msg); }
void log_err(const char *msg) { fprintf(stderr, "[-] %s: %s\n", msg, strerror(errno)); }

static void on_fwcfg(bt_vendor_op_result_t res) {
  printf("[+] Broadcom firmware patch complete (status=%d)\n", res);
  if (res != BT_VND_OP_RESULT_SUCCESS)
    fw_failed = 1;
  fw_done = 1;
}
static void on_dummy(bt_vendor_op_result_t res) { (void)res; }
static void *vnd_alloc(int size) { return malloc(size + 8); }
static void vnd_dealloc(void *p) { free(p); }

static int read_exact_fd(int fd, uint8_t *buf, int len, int timeout_ms) {
  int got = 0;
  struct pollfd pfd = {.fd = fd, .events = POLLIN};
  while (got < len) {
    int pr;
    do {
      pr = poll(&pfd, 1, timeout_ms);
    } while (pr < 0 && errno == EINTR);
    if (pr <= 0)
      return -1;
    int r = read(fd, buf + got, len - got);
    if (r <= 0)
      return -1;
    got += r;
  }
  return got;
}

static int write_all_fd(int fd, const uint8_t *buf, size_t len) {
  size_t sent = 0;
  while (sent < len) {
    int n = write(fd, buf + sent, len - sent);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return -1;
    sent += (size_t)n;
  }
  return 0;
}

static int recv_exact_sock(int fd, uint8_t *buf, size_t len) {
  size_t got = 0;
  while (got < len) {
    ssize_t n = recv(fd, buf + got, len - got, 0);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return -1;
    got += (size_t)n;
  }
  return 0;
}

static int send_all_sock(int fd, const uint8_t *buf, size_t len) {
  size_t sent = 0;
  while (sent < len) {
    ssize_t n = send(fd, buf + sent, len - sent, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return -1;
    sent += (size_t)n;
  }
  return 0;
}

static int uart_read_exact(uint8_t *buf, size_t len) {
  size_t got = 0;
  while (got < len) {
    int n = read_exact_fd(uart_fd, buf + got, (int)(len - got), 2000);
    if (n <= 0)
      return -1;
    got += (size_t)n;
  }
  return 0;
}

static uint8_t vnd_xmit(uint16_t opcode, void *p_buf, void (*p_cback)(void *)) {
  (void)opcode;
  uint8_t *hdr = (uint8_t *)p_buf;
  uint16_t len = *(uint16_t *)(hdr + 2);
  uint16_t offset = *(uint16_t *)(hdr + 4);
  if (len > 299 || offset > 4096)
    return 0;
  uint8_t *payload = hdr + 8 + offset;

  uint8_t pkt[300];
  pkt[0] = 0x01;
  memcpy(pkt + 1, payload, len);
  int sent = 0;
  while (sent < (int)len + 1) {
    int n = write(uart_fd, pkt + sent, len + 1 - sent);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return 0;
    sent += n;
  }

  uint8_t evt_hdr[3];
  if (read_exact_fd(uart_fd, evt_hdr, 3, 2000) != 3 || evt_hdr[0] != 0x04) {
    fprintf(stderr, "[-] Timeout waiting for HCI event on opcode 0x%04X\n",
            opcode);
    return 0;
  }

  uint8_t param_len = evt_hdr[2];
  uint8_t *rsp = (uint8_t *)vnd_alloc(2 + param_len);
  if (!rsp)
    return 0;
  memset(rsp, 0, 8 + 2 + param_len);
  *(uint16_t *)(rsp + 0) = 0x1000;
  *(uint16_t *)(rsp + 2) = 2 + param_len;
  *(uint16_t *)(rsp + 4) = 0;
  rsp[8] = evt_hdr[1];
  rsp[9] = param_len;
  if (param_len > 0 &&
      read_exact_fd(uart_fd, rsp + 10, param_len, 2000) != param_len) {
    vnd_dealloc(rsp);
    return 0;
  }

  if (p_cback)
    p_cback(rsp);
  return 1;
}

static void *uart_to_tcp(void *arg) {
  (void)arg;
  uint8_t *frame = malloc(1 + 4 + 0xFFFF);
  if (!frame) {
    perror("malloc UART H4 frame");
    return NULL;
  }
  int rx_logged = 0;
  struct pollfd serial = {.fd = uart_fd, .events = POLLIN};
  while (net_fd >= 0) {
    int ready = poll(&serial, 1, 500);
    if (ready < 0 && errno == EINTR)
      continue;
    if (ready == 0)
      continue;
    if (ready < 0 || (serial.revents & (POLLERR | POLLHUP | POLLNVAL))) {
      fprintf(stderr, "UART poll failed/reported disconnect (revents=0x%x)\n", serial.revents);
      break;
    }
    int fd = net_fd;
    ssize_t n = read(uart_fd, frame, 1);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0) {
      fprintf(stderr, "UART H4 type read failed: %s\n", n == 0 ? "empty read" : strerror(errno));
      break;
    }
    size_t frame_len;
    if (frame[0] == 0x04) {
      if (uart_read_exact(frame + 1, 2) < 0) {
        fprintf(stderr, "Truncated UART HCI event header\n");
        break;
      }
      frame_len = 3u + frame[2];
      if (uart_read_exact(frame + 3, frame[2]) < 0) {
        fprintf(stderr, "Truncated UART HCI event body (%u bytes expected)\n", frame[2]);
        break;
      }
    } else if (frame[0] == 0x02) {
      if (uart_read_exact(frame + 1, 4) < 0) {
        fprintf(stderr, "Truncated UART ACL header\n");
        break;
      }
      uint16_t data_len = (uint16_t)(frame[3] | ((uint16_t)frame[4] << 8));
      frame_len = 5u + data_len;
      if (frame_len > 1u + 4u + 0xFFFFu ||
          uart_read_exact(frame + 5, data_len) < 0) {
        fprintf(stderr, "Truncated/oversized UART ACL frame (%u bytes declared)\n", data_len);
        break;
      }
    } else if (frame[0] == 0x03) {
      if (uart_read_exact(frame + 1, 3) < 0) {
        fprintf(stderr, "Truncated UART SCO header\n");
        break;
      }
      frame_len = 4u + frame[3];
      if (uart_read_exact(frame + 4, frame[3]) < 0) {
        fprintf(stderr, "Truncated UART SCO body\n");
        break;
      }
    } else if (frame[0] == 0x05) {
      if (uart_read_exact(frame + 1, 4) < 0) {
        fprintf(stderr, "Truncated UART ISO header\n");
        break;
      }
      uint16_t data_len = (uint16_t)(frame[3] | ((uint16_t)(frame[4] & 0x3F) << 8));
      frame_len = 5u + data_len;
      if (frame_len > 1u + 4u + 0xFFFFu ||
          uart_read_exact(frame + 5, data_len) < 0) {
        fprintf(stderr, "Truncated/oversized UART ISO frame\n");
        break;
      }
    } else {
      fprintf(stderr, "Unsupported H4 packet type from UART: 0x%02X\n", frame[0]);
      break;
    }
    if (rx_logged < 12) {
      fprintf(stderr, "[RX UART->TCP] type=0x%02X len=%zu\n", frame[0], frame_len);
      rx_logged++;
    }
    pthread_mutex_lock(&net_tx_lock);
    int rc = send_all_sock(fd, frame, frame_len);
    pthread_mutex_unlock(&net_tx_lock);
    if (rc < 0) {
      log_err("send H4 frame to host");
      break;
    }
  }
  if (net_fd >= 0)
    shutdown(net_fd, SHUT_RDWR);
  free(frame);
  return NULL;
}

int main(int argc, char **argv) {
  if (argc < 3) {
    fprintf(stderr, "Usage: %s <HOST_IP> <PORT>\n", argv[0]);
    return 1;
  }
  const char *win_ip = argv[1];
  char *port_end = NULL;
  errno = 0;
  long parsed_port = strtol(argv[2], &port_end, 10);
  if (errno != 0 || port_end == argv[2] || *port_end != '\0' ||
      parsed_port < 1 || parsed_port > 65535) {
    fprintf(stderr, "Invalid TCP port: %s\n", argv[2]);
    return 1;
  }
  int win_port = (int)parsed_port;

  const char *paths[] = {"/vendor/lib/libbt-vendor-hisi.so",
                         "/vendor/lib/hw/libbt-vendor-hisi.so",
                         "/vendor/lib64/hw/libbt-vendor-hisi.so",
                         "/system/lib/hw/libbt-vendor-hisi.so",
                         "/system/lib64/hw/libbt-vendor-hisi.so"};
  void *lib = NULL;
  for (size_t i = 0; i < sizeof(paths) / sizeof(paths[0]); ++i) {
    dlerror();
    lib = dlopen(paths[i], RTLD_NOW | RTLD_GLOBAL);
    if (lib) {
      printf("[+] Loaded vendor library: %s\n", paths[i]);
      break;
    }
  }
  if (!lib)
    return 1;

  bt_vendor_interface_t *vnd =
      (bt_vendor_interface_t *)dlsym(lib, "BLUETOOTH_VENDOR_LIB_INTERFACE");
  if (!vnd) {
    return 1;
  }

  bt_vendor_callbacks_t cbs = {.size = sizeof(bt_vendor_callbacks_t),
                               .fwcfg_cb = on_fwcfg,
                               .scocfg_cb = on_dummy,
                               .lpm_cb = on_dummy,
                               .alloc = vnd_alloc,
                               .dealloc = vnd_dealloc,
                               .xmit_cb = vnd_xmit,
                               .epilog_cb = on_dummy};

  uint8_t bdaddr[6] = {0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
  if (vnd->init(&cbs, bdaddr) != 0) {
    return 1;
  }

  int pwr_off = BT_VND_PWR_OFF;
  int pwr_on = BT_VND_PWR_ON;
  vnd->op(BT_VND_OP_POWER_CTRL, &pwr_off);
  usleep(200000);
  vnd->op(BT_VND_OP_POWER_CTRL, &pwr_on);
  usleep(200000);

  int fd_array[4] = {-1};
  int opened = vnd->op(BT_VND_OP_USERIAL_OPEN, fd_array);
  uart_fd = fd_array[0];
  if (opened <= 0 || uart_fd < 0) {
    return 1;
  }

  vnd->op(BT_VND_OP_FW_CFG, NULL);
  for (int i = 0; i < 6000 && !fw_done; ++i)
    usleep(10000);
  if (!fw_done || fw_failed) {
    return 1;
  }

  uint8_t lpm_disable = 0; // BT_VND_LPM_DISABLE
  uint8_t wake_assert = 0; // BT_VND_LPM_WAKE_ASSERT
  vnd->op(BT_VND_OP_LPM_SET_MODE, &lpm_disable);
  vnd->op(BT_VND_OP_LPM_WAKE_SET_STATE, &wake_assert);

  struct sockaddr_in dst = {.sin_family = AF_INET, .sin_port = htons((uint16_t)win_port)};
  if (inet_pton(AF_INET, win_ip, &dst.sin_addr) != 1) {
    fprintf(stderr, "Invalid IPv4 address: %s\n", win_ip);
    return 1;
  }

  for (;;) {
    net_fd = socket(AF_INET, SOCK_STREAM, 0);
    if (net_fd < 0) {
      log_err("socket");
      sleep(2);
      continue;
    }
    int opt = 1;
    setsockopt(net_fd, SOL_SOCKET, SO_KEEPALIVE, &opt, sizeof(opt));
    setsockopt(net_fd, IPPROTO_TCP, TCP_NODELAY, &opt, sizeof(opt));

    if (connect(net_fd, (struct sockaddr *)&dst, sizeof(dst)) < 0) {
      log_err("TCP connect; retrying in 2 seconds");
      close(net_fd);
      net_fd = -1;
      sleep(2);
      continue;
    }
    log_info("Connected to host");

    pthread_t tid;
    if (pthread_create(&tid, NULL, uart_to_tcp, NULL) != 0) {
      log_err("pthread_create");
      close(net_fd);
      return 1;
    }
    uint8_t *frame = malloc(1 + 4 + 0xFFFF);
    if (!frame) {
      perror("malloc TCP H4 frame");
      close(net_fd);
      net_fd = -1;
      return 1;
    }
    int tx_logged = 0;
    while (net_fd >= 0) {
      if (recv_exact_sock(net_fd, frame, 1) < 0)
        break;
      size_t frame_len;
      if (frame[0] == 0x01) {
        if (recv_exact_sock(net_fd, frame + 1, 3) < 0)
          break;
        frame_len = 4u + frame[3];
        if (recv_exact_sock(net_fd, frame + 4, frame[3]) < 0)
          break;
      } else if (frame[0] == 0x02) {
        if (recv_exact_sock(net_fd, frame + 1, 4) < 0)
          break;
        uint16_t data_len = (uint16_t)(frame[3] | ((uint16_t)frame[4] << 8));
        frame_len = 5u + data_len;
        if (frame_len > 1u + 4u + 0xFFFFu ||
            recv_exact_sock(net_fd, frame + 5, data_len) < 0)
          break;
      } else if (frame[0] == 0x03) {
        if (recv_exact_sock(net_fd, frame + 1, 3) < 0)
          break;
        frame_len = 4u + frame[3];
        if (recv_exact_sock(net_fd, frame + 4, frame[3]) < 0)
          break;
      } else if (frame[0] == 0x05) {
        if (recv_exact_sock(net_fd, frame + 1, 4) < 0)
          break;
        uint16_t data_len = (uint16_t)(frame[3] | ((uint16_t)(frame[4] & 0x3F) << 8));
        frame_len = 5u + data_len;
        if (frame_len > 1u + 4u + 0xFFFFu ||
            recv_exact_sock(net_fd, frame + 5, data_len) < 0)
          break;
      } else {
        fprintf(stderr, "Unsupported H4 packet type from host: 0x%02X\n", frame[0]);
        break;
      }

      // Broadcom/HiSilicon chips reset UART baudrate back to 115200 on raw HCI_Reset
      if (frame_len == 4 && frame[0] == 0x01 && frame[1] == 0x03 &&
          frame[2] == 0x0C && frame[3] == 0x00) {
        uint8_t reset_rsp[7] = {0x04, 0x0E, 0x04, 0x01, 0x03, 0x0C, 0x00};
        fprintf(stderr, "[Intercept] HCI_Reset (0x0c03) -> synthetic Command Complete\n");
        pthread_mutex_lock(&net_tx_lock);
        int rc = send_all_sock(net_fd, reset_rsp, sizeof(reset_rsp));
        pthread_mutex_unlock(&net_tx_lock);
        if (rc < 0) {
          log_err("send synthetic HCI_Reset reply");
          break;
        }
        continue;
      }

      if (tx_logged < 12) {
        fprintf(stderr, "[TX TCP->UART] type=0x%02X len=%zu\n", frame[0], frame_len);
        tx_logged++;
      }
      if (frame[0] == 0x02) {
        usleep(3000); // 3 ms pacing prevents UART RX overflow on burst L2CAP/ACL frames
      }
      if (write_all_fd(uart_fd, frame, frame_len) < 0) {
        log_err("UART H4 packet write");
        break;
      }
    }
    free(frame);
    int old_fd = net_fd;
    net_fd = -1;
    shutdown(old_fd, SHUT_RDWR);
    pthread_join(tid, NULL);
    close(old_fd);
    log_info("TCP disconnected; reconnecting in 2 seconds");
    sleep(2);
  }
}