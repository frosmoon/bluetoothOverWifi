/*
 * Qualcomm WCNSS Pronto SMD backend (MSM8916 / MSM8937, 32-bit armv7a).
 * Tested on Samsung Galaxy J5 and Galaxy J2 Core (SM-J260FU).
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
  uint8_t data[];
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
static pthread_cond_t g_cv = PTHREAD_COND_INITIALIZER;
static int g_fw_done = 0;

static void *g_dl = NULL;
static bt_vendor_interface_t *g_vnd = NULL;
static int g_vnd_initialized = 0;
static int g_userial_opened = 0;

static int g_cmd_out_fd = -1;
static int g_evt_in_fd = -1;
static int g_acl_out_fd = -1;
static int g_acl_in_fd = -1;
static int g_unified_h4 = 0;

/* Custom BD_ADDR state */
static uint8_t g_custom_mac[6] = {0}; /* big-endian from BTMAC\x01 */
static int g_has_custom_mac = 0;
static int g_swallow_fc00_evt = 0;
static int g_used_vendor_init = 0;

/* Queue for unrelated HCI events received while synchronously awaiting 0xFC00 */
#define PENDING_EVT_MAX 8
#define PENDING_EVT_BUF 300
static uint8_t g_pending_evts[PENDING_EVT_MAX][PENDING_EVT_BUF];
static size_t g_pending_evt_lens[PENDING_EVT_MAX];
static int g_pending_evt_head = 0;
static int g_pending_evt_count = 0;

static void queue_pending_evt(const uint8_t *h4_evt, size_t len) {
  if (len == 0 || len > PENDING_EVT_BUF)
    return;
  if (g_pending_evt_count >= PENDING_EVT_MAX) {
    fprintf(stderr,
            "[qcom-smd] pending event queue full, dropping event 0x%02X\n",
            len > 1 ? h4_evt[1] : 0);
    return;
  }
  int slot = (g_pending_evt_head + g_pending_evt_count) % PENDING_EVT_MAX;
  memcpy(g_pending_evts[slot], h4_evt, len);
  g_pending_evt_lens[slot] = len;
  g_pending_evt_count++;
}

static int pop_pending_evt(uint8_t *buf, size_t max_len) {
  if (g_pending_evt_count <= 0)
    return 0;
  size_t len = g_pending_evt_lens[g_pending_evt_head];
  if (len > max_len)
    return -1;
  memcpy(buf, g_pending_evts[g_pending_evt_head], len);
  g_pending_evt_head = (g_pending_evt_head + 1) % PENDING_EVT_MAX;
  g_pending_evt_count--;
  return (int)len;
}

static void on_fwcfg_cb(int result) {
  pthread_mutex_lock(&g_mtx);
  g_fw_done = (result == 0) ? 1 : -1;
  pthread_cond_broadcast(&g_cv);
  pthread_mutex_unlock(&g_mtx);
}

static void on_noop_cb(int result) { (void)result; }

static void on_ssr_cleanup_cb(void) {}

static void *on_alloc(int size) {
  if (size <= 0)
    return NULL;
  return calloc(1, (size_t)size);
}

static void on_dealloc(void *p_buf) { free(p_buf); }

static int write_all_fd(int fd, const uint8_t *buf, size_t len) {
  size_t sent = 0;
  while (sent < len) {
    ssize_t n = write(fd, buf + sent, len - sent);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return -1;
    }
    if (n == 0)
      return -1;
    sent += (size_t)n;
  }
  return 0;
}

/* Returns 1 when len bytes were read, -1 on error or EOF. Never returns 0. */
static int read_all_fd(int fd, uint8_t *buf, size_t len) {
  size_t got = 0;
  while (got < len) {
    ssize_t n = read(fd, buf + got, len - got);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      return -1;
    }
    if (n == 0)
      return -1; /* EOF: sempre errore */
    got += (size_t)n;
  }
  return 1;
}

static uint8_t on_xmit_cb(uint16_t opcode, void *p_buf,
                          void (*p_cback)(void *)) {
  (void)opcode;
  bt_hdr_t *cmd = (bt_hdr_t *)p_buf;
  if (!cmd)
    return 0;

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

  if (!p_cback)
    return 1;

  struct pollfd pfd = {.fd = rx_fd, .events = POLLIN};
  if (poll(&pfd, 1, 2000) <= 0)
    return 0;

  uint8_t rx[512];
  if (g_unified_h4) {
    uint8_t h4_type = 0;
    if (read_all_fd(rx_fd, &h4_type, 1) != 1 || h4_type != 0x04)
      return 0;
  }
  if (read_all_fd(rx_fd, rx, 2) != 1)
    return 0;
  size_t plen = rx[1];
  if (2 + plen > sizeof(rx))
    return 0;
  if (read_all_fd(rx_fd, rx + 2, plen) != 1)
    return 0;

  size_t evt_len = 2 + plen;
  bt_hdr_t *evt = (bt_hdr_t *)calloc(1, sizeof(bt_hdr_t) + evt_len);
  if (!evt)
    return 0;

  evt->event = 0x1000;
  evt->len = (uint16_t)evt_len;
  evt->offset = 0;
  memcpy(evt->data, rx, evt_len);

  p_cback(evt);
  return 1;
}

static const bt_vendor_callbacks_t g_cbs = {
    .size = sizeof(bt_vendor_callbacks_t),
    .fwcfg_cb = on_fwcfg_cb,
    .scocfg_cb = on_noop_cb,
    .lpm_cb = on_noop_cb,
    .alloc = on_alloc,
    .dealloc = on_dealloc,
    .xmit_cb = on_xmit_cb,
    .epilog_cb = on_noop_cb,
    .a2dp_offload_cb = NULL,
    .ssr_cleanup_cb = on_ssr_cleanup_cb,
};

static int bdaddr_is_valid(const unsigned char b[6]) {
  int all_zero = 1, all_ff = 1;
  for (int i = 0; i < 6; i++) {
    if (b[i] != 0x00)
      all_zero = 0;
    if (b[i] != 0xFF)
      all_ff = 0;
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
        sscanf(buf, "%2hhx:%2hhx:%2hhx:%2hhx:%2hhx:%2hhx", &bdaddr[0],
               &bdaddr[1], &bdaddr[2], &bdaddr[3], &bdaddr[4],
               &bdaddr[5]) == 6 &&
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
  bdaddr[0] = (unsigned char)((bdaddr[0] & 0xFE) | 0x02);
}

static void drain_fd(int fd) {
  if (fd < 0)
    return;
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags < 0)
    return;
  fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  uint8_t junk[512];
  while (read(fd, junk, sizeof(junk)) > 0) {
  }
  fcntl(fd, F_SETFL, flags);
}

static void close_raw_fds(void) {
  int raw[4] = {g_cmd_out_fd, g_evt_in_fd, g_acl_out_fd, g_acl_in_fd};
  for (int i = 0; i < 4; i++) {
    if (raw[i] < 0)
      continue;
    int already_closed = 0;
    for (int j = 0; j < i; j++) {
      if (raw[j] == raw[i]) {
        already_closed = 1;
        break;
      }
    }
    if (!already_closed)
      close(raw[i]);
  }
  g_cmd_out_fd = g_evt_in_fd = g_acl_out_fd = g_acl_in_fd = -1;
}

static void vnd_teardown(int do_pwr_off) {
  if (g_vnd) {
    if (g_userial_opened) {
      g_vnd->op(BT_VND_OP_USERIAL_CLOSE, NULL);
      g_userial_opened = 0;
    }
    if (g_vnd_initialized) {
      if (do_pwr_off) {
        int pwr_off = BT_VND_PWR_OFF;
        g_vnd->op(BT_VND_OP_POWER_CTRL, &pwr_off);
      }
      g_vnd->cleanup();
      g_vnd_initialized = 0;
    }
    g_vnd = NULL;
    g_cmd_out_fd = g_evt_in_fd = g_acl_out_fd = g_acl_in_fd = -1;
  }
  g_unified_h4 = 0;
  if (g_dl) {
    dlclose(g_dl);
    g_dl = NULL;
  }
}

static void qcom_close(void *ctx) {
  (void)ctx;
  if (g_vnd) {
    vnd_teardown(1);
  } else {
    close_raw_fds();
    g_unified_h4 = 0;
  }
  g_has_custom_mac = 0;
  g_swallow_fc00_evt = 0;
  g_used_vendor_init = 0;
  g_pending_evt_head = 0;
  g_pending_evt_count = 0;
  memset(g_custom_mac, 0, sizeof(g_custom_mac));
}

/*
 * Fast-path for Treble/Oreo WCNSS Pronto where SMD channels are already active.
 * Probes with HCI_Reset (250 ms timeout) so pre-Treble devices with cold WCNSS
 * fall back cleanly to libbt-vendor.so power-on + FW_CFG.
 */
static int try_raw_smd_open(void) {
  int smd3 = open("/dev/smd3", O_RDWR | O_NOCTTY);
  int smd2 = open("/dev/smd2", O_RDWR | O_NOCTTY);
  if (smd3 < 0 || smd2 < 0) {
    if (smd3 >= 0)
      close(smd3);
    if (smd2 >= 0)
      close(smd2);
    return -1;
  }

  drain_fd(smd3);
  drain_fd(smd2);

  const uint8_t hci_reset[3] = {0x03, 0x0C, 0x00};
  if (write_all_fd(smd3, hci_reset, sizeof(hci_reset)) < 0) {
    close(smd3);
    close(smd2);
    return -1;
  }

  struct pollfd pfd = {.fd = smd3, .events = POLLIN};
  if (poll(&pfd, 1, 250) <= 0 || !(pfd.revents & POLLIN)) {
    close(smd3);
    close(smd2);
    return -1;
  }

  uint8_t evt[260];
  if (read_all_fd(smd3, evt, 2) != 1 ||
      read_all_fd(smd3, evt + 2, evt[1]) != 1) {
    close(smd3);
    close(smd2);
    return -1;
  }

  g_unified_h4 = 0;
  g_cmd_out_fd = g_evt_in_fd = smd3;
  g_acl_out_fd = g_acl_in_fd = smd2;
  fprintf(stderr, "[qcom-smd] initialized via raw /dev/smd3 + /dev/smd2\n");
  return 0;
}

static int try_vendor_open_with_bdaddr(const uint8_t custom_bdaddr[6]) {
  const char *so_paths[] = {"/vendor/lib/libbt-vendor.so",
                            "/system/vendor/lib/libbt-vendor.so",
                            "/system/lib/libbt-vendor.so",
                            "/vendor/lib64/libbt-vendor.so",
                            "/system/vendor/lib64/libbt-vendor.so",
                            "/system/lib64/libbt-vendor.so",
                            NULL};

  for (int i = 0; so_paths[i] && !g_dl; i++) {
    g_dl = dlopen(so_paths[i], RTLD_NOW);
  }
  if (!g_dl)
    return -1;

  g_vnd =
      (bt_vendor_interface_t *)dlsym(g_dl, "BLUETOOTH_VENDOR_LIB_INTERFACE");
  if (!g_vnd ||
      (g_vnd->size != 0 && g_vnd->size < sizeof(bt_vendor_interface_t))) {
    g_vnd = NULL;
    vnd_teardown(0);
    return -1;
  }

  unsigned char bdaddr[6] = {0};
  if (custom_bdaddr && bdaddr_is_valid(custom_bdaddr)) {
    memcpy(bdaddr, custom_bdaddr, 6);
  } else {
    load_bdaddr(bdaddr);
  }

  if (g_vnd->init(&g_cbs, bdaddr) != 0) {
    g_vnd = NULL;
    vnd_teardown(0);
    return -1;
  }
  g_vnd_initialized = 1;

  int pwr_off = BT_VND_PWR_OFF;
  int pwr_on = BT_VND_PWR_ON;
  g_vnd->op(BT_VND_OP_POWER_CTRL, &pwr_off);
  usleep(100000);
  if (g_vnd->op(BT_VND_OP_POWER_CTRL, &pwr_on) < 0) {
    fprintf(stderr, "[qcom-smd] BT_VND_PWR_ON returned <0, trying USERIAL_OPEN "
                    "anyway...\n");
  }
  usleep(100000);

  int fd_arr[CH_MAX] = {-1, -1, -1, -1};
  int n = g_vnd->op(BT_VND_OP_USERIAL_OPEN, fd_arr);
  if (n <= 0 || fd_arr[0] < 0) {
    vnd_teardown(0);
    return -1;
  }
  g_userial_opened = 1;

  if (n == 1) {
    g_unified_h4 = 1;
    g_cmd_out_fd = g_evt_in_fd = fd_arr[0];
  } else if (n >= 4 && fd_arr[CH_CMD] >= 0 && fd_arr[CH_EVT] >= 0 &&
             fd_arr[CH_ACL_OUT] >= 0 && fd_arr[CH_ACL_IN] >= 0) {
    g_unified_h4 = 0;
    g_cmd_out_fd = fd_arr[CH_CMD];
    g_evt_in_fd = fd_arr[CH_EVT];
    g_acl_out_fd = fd_arr[CH_ACL_OUT];
    g_acl_in_fd = fd_arr[CH_ACL_IN];
  } else {
    /* n == 2 or malformed: channel mapping is ambiguous, do not guess */
    vnd_teardown(0);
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
    if (pthread_cond_timedwait(&g_cv, &g_mtx, &ts) == ETIMEDOUT)
      break;
  }
  int fw_res = g_fw_done;
  pthread_mutex_unlock(&g_mtx);

  if (fw_res <= 0) {
    vnd_teardown(0);
    return -1;
  }

  int lpm = BT_VND_LPM_DISABLE;
  g_vnd->op(BT_VND_OP_LPM_SET_MODE, &lpm);
  fprintf(stderr, "[qcom-smd] initialized via libbt-vendor\n");
  return 0;
}

static int try_vendor_open(void) {
  return try_vendor_open_with_bdaddr(g_has_custom_mac ? g_custom_mac : NULL);
}

/* Read one complete HCI Event frame from g_evt_in_fd into H4 format (0x04 ...) */
static int read_one_hci_event_h4(int fd, uint8_t *buf, size_t max_len) {
  if (g_unified_h4) {
    int r = read_all_fd(fd, buf, 1);
    if (r <= 0)
      return r;
    if (buf[0] != 0x04)
      return -1;
    if (read_all_fd(fd, buf + 1, 2) != 1)
      return -1;
    size_t plen = buf[2];
    size_t total = 3 + plen;
    if (total > max_len)
      return -1;
    if (read_all_fd(fd, buf + 3, plen) != 1)
      return -1;
    return (int)total;
  }

  buf[0] = 0x04;
  int r = read_all_fd(fd, buf + 1, 2);
  if (r <= 0)
    return r;
  size_t plen = buf[2];
  size_t total = 3 + plen;
  if (total > max_len)
    return -1;
  if (read_all_fd(fd, buf + 3, plen) != 1)
    return -1;
  return (int)total;
}

/*
 * Synchronously send Qualcomm VS_NVM_CMD (0xFC00, sub-op 0x01 NVM_WRITE,
 * tag 0x02 TAG_BD_ADDR, len 6, MAC in little-endian) and drain /dev/smd3
 * until its Command Complete arrives (queuing any unrelated events).
 * Returns 0 if status == 0x00, -1 on firmware error or timeout.
 */
static int send_fc00_bdaddr_sync(const uint8_t mac_be[6]) {
  if (g_cmd_out_fd < 0 || g_evt_in_fd < 0)
    return -1;

  uint8_t cmd[13] = {
      0x01,            /* H4 Command */
      0x00,      0xFC, /* Opcode 0xFC00 (VS_NVM_CMD) */
      0x09,            /* Parameter length */
      0x01,            /* Sub-op: NVM_WRITE */
      0x02,            /* Tag: TAG_BD_ADDR */
      0x06,            /* Length: 6 */
      mac_be[5], mac_be[4], mac_be[3], mac_be[2], mac_be[1], mac_be[0] /* LE */
  };

  const uint8_t *tx_buf = g_unified_h4 ? cmd : (cmd + 1);
  size_t tx_len = g_unified_h4 ? sizeof(cmd) : (sizeof(cmd) - 1);

  g_swallow_fc00_evt = 1;
  if (write_all_fd(g_cmd_out_fd, tx_buf, tx_len) < 0) {
    g_swallow_fc00_evt = 0;
    return -1;
  }

  struct timespec ts_start, ts_now;
  clock_gettime(CLOCK_MONOTONIC, &ts_start);

  uint8_t ev[PENDING_EVT_BUF];
  while (1) {
    clock_gettime(CLOCK_MONOTONIC, &ts_now);
    long elapsed_ms = (ts_now.tv_sec - ts_start.tv_sec) * 1000L +
                      (ts_now.tv_nsec - ts_start.tv_nsec) / 1000000L;
    if (elapsed_ms >= 500) {
      fprintf(stderr, "[qcom-smd] 0xFC00 Command Complete timed out\n");
      g_swallow_fc00_evt = 0;
      return -1;
    }

    struct pollfd pfd = {.fd = g_evt_in_fd, .events = POLLIN};
    int pr = poll(&pfd, 1, (int)(500 - elapsed_ms));
    if (pr < 0) {
      if (errno == EINTR)
        continue;
      g_swallow_fc00_evt = 0;
      return -1;
    }
    if (pr == 0)
      continue;

    int n = read_one_hci_event_h4(g_evt_in_fd, ev, sizeof(ev));
    if (n <= 0) {
      g_swallow_fc00_evt = 0;
      return -1;
    }

    /* Command Complete (0x04 0x0E) for opcode 0xFC00 (0x00 0xFC) */
    if (n >= 7 && ev[0] == 0x04 && ev[1] == 0x0E && ev[4] == 0x00 &&
        ev[5] == 0xFC) {
      g_swallow_fc00_evt = 0;
      uint8_t status = ev[6];
      if (status != 0x00) {
        fprintf(stderr,
                "[qcom-smd] 0xFC00 rejected by firmware (status=0x%02X)\n",
                status);
        return -1;
      }
      fprintf(stderr,
              "[qcom-smd] BD_ADDR programmed via 0xFC00: "
              "%02X:%02X:%02X:%02X:%02X:%02X\n",
              mac_be[0], mac_be[1], mac_be[2], mac_be[3], mac_be[4], mac_be[5]);
      return 0;
    }

    /* Preserve unrelated events so nothing is dropped */
    queue_pending_evt(ev, (size_t)n);
  }
}

/*
 * Remap reopened fds onto the existing fd numbers already registered in
 * bt_bridge's poll() array.
 */
static void remap_fd_pair(int saved_evt, int saved_acl, int new_evt,
                          int new_acl) {
  int tmp_acl = -1;
  if (saved_acl >= 0 && new_acl >= 0 && new_evt == saved_acl) {
    tmp_acl = fcntl(new_acl, F_DUPFD, 16);
  }
  if (saved_evt >= 0 && new_evt >= 0 && new_evt != saved_evt) {
    dup2(new_evt, saved_evt);
  }
  if (saved_acl >= 0 && new_acl >= 0) {
    int src_acl = (tmp_acl >= 0) ? tmp_acl : new_acl;
    if (src_acl != saved_acl) {
      dup2(src_acl, saved_acl);
    }
  }
  if (tmp_acl >= 0)
    close(tmp_acl);

  if (saved_evt >= 0) {
    if (g_cmd_out_fd == g_evt_in_fd)
      g_cmd_out_fd = saved_evt;
    g_evt_in_fd = saved_evt;
  }
  if (saved_acl >= 0) {
    if (g_acl_out_fd == g_acl_in_fd)
      g_acl_out_fd = saved_acl;
    g_acl_in_fd = saved_acl;
  }
}

/*
 * Fallback when warm SMD rejects 0xFC00:
 * 1) Reopen controller via libbt-vendor.so passing custom_mac into init(&g_cbs,
 * bdaddr) so BT_VND_OP_FW_CFG programs NVM TAG_BD_ADDR during firmware init.
 * 2) If libbt-vendor fails, reopen raw SMD to recover transport, but report
 *    failure. Never spoof HCI_Read_BD_ADDR: reported and on-air identities
 *    must agree.
 */
static int qcom_pending_h4(void *ctx, int fd_idx) {
  (void)ctx;
  return (fd_idx == 0 && g_pending_evt_count > 0) ? 1 : 0;
}

static int fallback_apply_bdaddr(const uint8_t mac_be[6]) {
  int saved_evt = g_evt_in_fd;
  int saved_acl = g_acl_in_fd;

  if (g_vnd) {
    vnd_teardown(1);
  } else {
    close_raw_fds();
  }

  if (try_vendor_open_with_bdaddr(mac_be) == 0 && !g_unified_h4 &&
      g_evt_in_fd >= 0 && g_acl_in_fd >= 0) {
    remap_fd_pair(saved_evt, saved_acl, g_evt_in_fd, g_acl_in_fd);
    g_used_vendor_init = 1;
    fprintf(stderr, "[qcom-smd] fell back to libbt-vendor init for BD_ADDR\n");
    return 0;
  }

  if (g_vnd)
    vnd_teardown(0);
  if (try_raw_smd_open() == 0) {
    remap_fd_pair(saved_evt, saved_acl, g_evt_in_fd, g_acl_in_fd);
  }

  fprintf(stderr,
          "[qcom-smd] could not program BD_ADDR; retaining controller identity\n");
  return -1;
}

static int qcom_set_bdaddr(void *ctx, const uint8_t bdaddr[6]) {
  (void)ctx;
  if (!bdaddr || !bdaddr_is_valid(bdaddr)) {
    g_has_custom_mac = 0;
    g_swallow_fc00_evt = 0;
    memset(g_custom_mac, 0, sizeof(g_custom_mac));
    return 0;
  }

  memcpy(g_custom_mac, bdaddr, 6);
  g_has_custom_mac = 1;

  if (g_cmd_out_fd < 0 || g_evt_in_fd < 0) {
    fprintf(stderr, "[qcom-smd] cannot set BD_ADDR without an open controller\n");
    return -1;
  }
  if (send_fc00_bdaddr_sync(g_custom_mac) < 0) {
    return fallback_apply_bdaddr(g_custom_mac);
  }
  return 0;
}

static int qcom_open(void *ctx, int *fds, int max_fds) {
  (void)ctx;
  if (max_fds < 2)
    return -1;

  uint8_t init_mac[6] = {0};
  if (g_has_custom_mac) {
    memcpy(init_mac, g_custom_mac, 6);
  }

  /* Boot WCNSS firmware via libbt-vendor first so SMD isn't cold on first connect */
  if (try_vendor_open_with_bdaddr(init_mac) == 0) {
    g_used_vendor_init = 1;
    fprintf(stderr, "[qcom-smd] initialized via libbt-vendor\n");
  } else if (try_raw_smd_open() == 0) {
    fprintf(stderr, "[qcom-smd] initialized via raw /dev/smd3 + /dev/smd2\n");
  } else {
    fprintf(stderr, "[qcom-smd] failed to open QCOM HCI transport\n");
    return -1;
  }

  fds[0] = g_evt_in_fd;
  fds[1] = g_acl_in_fd;
  return 2;
}

static int qcom_write_h4(void *ctx, const uint8_t *buf, size_t len) {
  (void)ctx;
  if (!buf || len < 2)
    return -1;

  if (g_unified_h4) {
    return (write_all_fd(g_cmd_out_fd, buf, len) < 0) ? -1 : (int)len;
  }

  uint8_t pkt_type = buf[0];
  const uint8_t *payload = buf + 1;
  size_t payload_len = len - 1;

  if (pkt_type == 0x01) {
    return (write_all_fd(g_cmd_out_fd, payload, payload_len) < 0) ? -1
                                                                  : (int)len;
  }
  if (pkt_type == 0x02) {
    return (write_all_fd(g_acl_out_fd, payload, payload_len) < 0) ? -1
                                                                  : (int)len;
  }
  if (pkt_type == 0x03) {
    return (int)len;
  }
  return -1;
}

static int qcom_read_h4(void *ctx, int fd_idx, uint8_t *buf, size_t max_len) {
  (void)ctx;
  if (!buf || max_len < 6)
    return -1;

  if (g_unified_h4) {
    int queued = pop_pending_evt(buf, max_len);
    if (queued != 0)
      return queued;

    int r = read_all_fd(g_evt_in_fd, buf, 1);
    if (r <= 0)
      return -1;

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

    if (read_all_fd(g_evt_in_fd, buf + 1, hdr_len) != 1)
      return -1;

    if (buf[0] == 0x04) {
      payload_len = buf[2];
    } else if (buf[0] == 0x02) {
      payload_len = (size_t)buf[3] | ((size_t)buf[4] << 8);
    } else {
      payload_len = buf[3];
    }

    size_t total = 1 + hdr_len + payload_len;
    if (total > max_len)
      return -1;
    if (read_all_fd(g_evt_in_fd, buf + 1 + hdr_len, payload_len) != 1)
      return -1;

    if (buf[0] == 0x04) {
      /* Swallow stray 0xFC00 Command Complete if flagged */
      if (g_swallow_fc00_evt && total >= 7 && buf[1] == 0x0E &&
          buf[4] == 0x00 && buf[5] == 0xFC) {
        g_swallow_fc00_evt = 0;
        return 0;
      }
      /* Synchronously re-apply 0xFC00 after HCI_Reset (0x0C03) before returning */
      if (g_has_custom_mac && !g_used_vendor_init &&
          total >= 7 && buf[1] == 0x0E && buf[4] == 0x03 && buf[5] == 0x0C &&
          buf[6] == 0x00) {
        if (send_fc00_bdaddr_sync(g_custom_mac) < 0) {
          fprintf(stderr, "[qcom-smd] BD_ADDR reapply after HCI_Reset failed\n");
          return -1;
        }
      }
    }
    return (int)total;
  }

  if (fd_idx == 0) {
    int queued = pop_pending_evt(buf, max_len);
    if (queued != 0)
      return queued;

    buf[0] = 0x04;
    int r = read_all_fd(g_evt_in_fd, buf + 1, 2);
    if (r <= 0)
      return -1;

    size_t plen = buf[2];
    size_t total = 3 + plen;
    if (total > max_len)
      return -1;
    if (read_all_fd(g_evt_in_fd, buf + 3, plen) != 1)
      return -1;

    /* Swallow stray 0xFC00 Command Complete if flagged */
    if (g_swallow_fc00_evt && total >= 7 && buf[1] == 0x0E && buf[4] == 0x00 &&
        buf[5] == 0xFC) {
      g_swallow_fc00_evt = 0;
      return 0;
    }

    /*
     * Eliminate 0x0C03 -> 0xFC00 -> 0x1009 race:
     * Program 0xFC00 and drain its Command Complete synchronously BEFORE
     * returning 0x0C03 Command Complete to Windows.
     */
    if (g_has_custom_mac && !g_used_vendor_init &&
        total >= 7 && buf[1] == 0x0E && buf[4] == 0x03 && buf[5] == 0x0C &&
        buf[6] == 0x00) {
      if (send_fc00_bdaddr_sync(g_custom_mac) < 0) {
        if (fallback_apply_bdaddr(g_custom_mac) < 0) {
          fprintf(stderr, "[qcom-smd] failed to restore requested BD_ADDR after HCI_Reset\n");
          return -1;
        }
      }
    }

    return (int)total;
  }

  if (fd_idx == 1) {
    buf[0] = 0x02;
    int r = read_all_fd(g_acl_in_fd, buf + 1, 4);
    if (r <= 0)
      return -1;

    size_t dlen = (size_t)buf[3] | ((size_t)buf[4] << 8);
    size_t total = 5 + dlen;
    if (total > max_len)
      return -1;
    if (read_all_fd(g_acl_in_fd, buf + 5, dlen) != 1)
      return -1;
    return (int)total;
  }

  return -1;
}

static bt_backend_t backend_qcom_smd = {
    .abi_version = BT_BACKEND_ABI_VERSION,
    .name = "qcom-smd",
    .open = qcom_open,
    .set_bdaddr = qcom_set_bdaddr,
    .write_h4 = qcom_write_h4,
    .read_h4 = qcom_read_h4,
    .pending_h4 = qcom_pending_h4,
    .close = qcom_close,
    .ctx = NULL,
};

BT_EXPORT bt_backend_t *bt_backend_entry(void) { return &backend_qcom_smd; }
