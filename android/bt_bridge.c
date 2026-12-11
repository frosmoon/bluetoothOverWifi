#define _GNU_SOURCE
#include "bt_backend.h"
#include <arpa/inet.h>
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <unistd.h>

#define MAX_HCI_FDS 4
#define MAX_ACL_PAYLOAD 4096
/* type(1) + ACL header(4) + payload: largest H4 frame this bridge handles */
#define MAX_H4_FRAME (1 + 4 + MAX_ACL_PAYLOAD)
#define TCP_ACC_SIZE (MAX_H4_FRAME * 2)
#define PLUGIN_CACHE_DIR "/data/local/tmp/bt_plugins"
#define HANDSHAKE_LEN 12

static volatile sig_atomic_t g_running = 1;

static void on_sig(int sig) {
  (void)sig;
  g_running = 0;
}

static void install_signals(void) {
  struct sigaction sa;
  memset(&sa, 0, sizeof(sa));
  sa.sa_handler = on_sig;
  sa.sa_flags = 0;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, NULL);
  sigaction(SIGTERM, &sa, NULL);
  sigaction(SIGHUP, &sa, NULL);
  signal(SIGPIPE, SIG_IGN);
}

/* --- --device-info implementation --- */

static void read_prop(const char *prop, char *out, size_t out_sz) {
  out[0] = '\0';
  char cmd[256];
  snprintf(cmd, sizeof(cmd), "getprop %s 2>/dev/null", prop);
  FILE *fp = popen(cmd, "r");
  if (!fp)
    return;
  if (fgets(out, (int)out_sz, fp)) {
    size_t l = strlen(out);
    while (l > 0 && (out[l - 1] == '\n' || out[l - 1] == '\r'))
      out[--l] = '\0';
  }
  pclose(fp);
}

static void print_cpu_hardware(void) {
  FILE *fp = fopen("/proc/cpuinfo", "r");
  if (!fp)
    return;
  char line[256];
  while (fgets(line, sizeof(line), fp)) {
    if (strncmp(line, "Hardware", 8) == 0 ||
        strncmp(line, "model name", 10) == 0) {
      printf("  %s", line);
      break;
    }
  }
  fclose(fp);
}

static int name_matches_bt(const char *n) {
  return strstr(n, "bt") || strstr(n, "BT") || strncmp(n, "ttyAMA", 6) == 0 ||
         strncmp(n, "ttyHS", 5) == 0 || strncmp(n, "smd", 3) == 0 ||
         strncmp(n, "hci", 3) == 0;
}

static void scan_dev_nodes(void) {
  printf("[Device Nodes (/dev)]\n");
  DIR *d = opendir("/dev");
  if (!d) {
    printf("  (cannot open /dev: %s)\n", strerror(errno));
    return;
  }
  int found = 0;
  struct dirent *ent;
  while ((ent = readdir(d)) != NULL) {
    if (ent->d_name[0] == '.')
      continue;
    if (!name_matches_bt(ent->d_name))
      continue;
    char path[PATH_MAX];
    struct stat st;
    snprintf(path, sizeof(path), "/dev/%s", ent->d_name);
    if (stat(path, &st) == 0 && S_ISCHR(st.st_mode)) {
      printf("  %-20s (mode %04o, uid=%u gid=%u)\n", path, st.st_mode & 07777,
             st.st_uid, st.st_gid);
      found++;
    }
  }
  closedir(d);
  if (!found)
    printf("  (none found)\n");
}

static void scan_vendor_libs(void) {
  printf("[Vendor BT HAL Libraries]\n");
  const char *dirs[] = {"/vendor/lib/hw",
                        "/vendor/lib64/hw",
                        "/system/lib/hw",
                        "/system/lib64/hw",
                        "/odm/lib/hw",
                        "/odm/lib64/hw",
                        NULL};
  int found = 0;
  for (int i = 0; dirs[i]; i++) {
    DIR *d = opendir(dirs[i]);
    if (!d)
      continue;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
      if (strstr(ent->d_name, "bt") || strstr(ent->d_name, "bluetooth")) {
        printf("  %s/%s\n", dirs[i], ent->d_name);
        found++;
      }
    }
    closedir(d);
  }
  if (!found)
    printf("  (none found)\n");
}

static void scan_bt_daemons(void) {
  printf("[Running BT / Firmware Daemons]\n");
  FILE *fp = popen("ps -A 2>/dev/null || ps 2>/dev/null", "r");
  if (!fp)
    return;
  char line[512];
  int found = 0;
  while (fgets(line, sizeof(line), fp)) {
    if (strstr(line, "octty") || strstr(line, "himcu") || strstr(line, "wmt") ||
        strstr(line, "bluetooth") || strstr(line, "hci") ||
        strstr(line, "bt_")) {
      printf("  %s", line);
      found++;
    }
  }
  pclose(fp);
  if (!found)
    printf("  (none running)\n");
}

static void print_device_info(void) {
  struct utsname u;
  uname(&u);
  char model[128], device[128], platform[128], hw[128], android_ver[64],
      abi[64];
  read_prop("ro.product.model", model, sizeof(model));
  read_prop("ro.product.device", device, sizeof(device));
  read_prop("ro.board.platform", platform, sizeof(platform));
  read_prop("ro.hardware", hw, sizeof(hw));
  read_prop("ro.build.version.release", android_ver, sizeof(android_ver));
  read_prop("ro.product.cpu.abi", abi, sizeof(abi));

  printf("=== bt_bridge Device Info ===\n");
  printf("[System]\n");
  printf("  Model / Device : %s (%s)\n", model[0] ? model : "?",
         device[0] ? device : "?");
  printf("  Android / ABI  : Android %s | %s (bridge binary: %d-bit)\n",
         android_ver[0] ? android_ver : "?", abi[0] ? abi : u.machine,
         (int)(sizeof(void *) * 8));
  printf("  Kernel         : %s %s\n", u.sysname, u.release);
  printf("  Platform / HW  : %s / %s\n", platform[0] ? platform : "?",
         hw[0] ? hw : "?");
  print_cpu_hardware();

  scan_dev_nodes();
  scan_vendor_libs();
  scan_bt_daemons();
}

/* --- Plugin loader (.so or on-the-fly .c compilation) --- */

static int has_suffix(const char *s, const char *suf) {
  size_t ls = strlen(s), lsub = strlen(suf);
  return ls >= lsub && strcmp(s + ls - lsub, suf) == 0;
}

static int compile_c_plugin(const char *c_path, char *so_out, size_t so_out_sz,
                            int force_rebuild) {
  char abs_c[PATH_MAX];
  if (!realpath(c_path, abs_c)) {
    fprintf(stderr, "[plugin] cannot resolve '%s': %s\n", c_path,
            strerror(errno));
    return -1;
  }

  mkdir(PLUGIN_CACHE_DIR, 0755);

  char tmp_copy[PATH_MAX];
  snprintf(tmp_copy, sizeof(tmp_copy), "%s", abs_c);
  char *base = basename(tmp_copy);
  char stem[256];
  snprintf(stem, sizeof(stem), "%s", base);
  char *dot = strrchr(stem, '.');
  if (dot)
    *dot = '\0';

  snprintf(so_out, so_out_sz, "%s/%s.so", PLUGIN_CACHE_DIR, stem);

  struct stat st_c, st_so;
  if (stat(abs_c, &st_c) < 0) {
    perror("stat plugin .c");
    return -1;
  }

  if (!force_rebuild && stat(so_out, &st_so) == 0 &&
      st_so.st_mtime >= st_c.st_mtime) {
    fprintf(stderr, "[plugin] using cached %s\n", so_out);
    return 0;
  }

  char dir_copy[PATH_MAX];
  snprintf(dir_copy, sizeof(dir_copy), "%s", abs_c);
  char *c_dir = dirname(dir_copy);

  /* Ensure Termux clang & shared libs work even under stripped `su` PATH */
  char cmd[PATH_MAX * 3];
  snprintf(cmd, sizeof(cmd),
           "PATH=\"$PATH:/data/data/com.termux/files/usr/bin\" "
           "LD_LIBRARY_PATH=\"${LD_LIBRARY_PATH:+$LD_LIBRARY_PATH:}/data/data/"
           "com.termux/files/usr/lib\" "
           "clang -shared -fPIC -O2 -Wall -I\"%s\" -I. \"%s\" -ldl -o \"%s\"",
           c_dir, abs_c, so_out);

  fprintf(stderr, "[plugin] compiling %s -> %s\n", abs_c, so_out);
  int rc = system(cmd);
  if (rc != 0) {
    fprintf(stderr, "[plugin] compilation failed (rc=%d)\n", rc);
    return -1;
  }
  return 0;
}

static bt_backend_t *load_backend_file(const char *path, void **dl_handle,
                                       int force_rebuild) {
  char so_path[PATH_MAX];
  if (has_suffix(path, ".c")) {
    if (compile_c_plugin(path, so_path, sizeof(so_path), force_rebuild) < 0)
      return NULL;
  } else {
    snprintf(so_path, sizeof(so_path), "%s", path);
  }

  void *h = dlopen(so_path, RTLD_NOW | RTLD_LOCAL);
  if (!h) {
    fprintf(stderr, "[plugin] dlopen(%s) failed: %s\n", so_path, dlerror());
    return NULL;
  }

  dlerror();
  bt_backend_entry_fn entry = (bt_backend_entry_fn)dlsym(h, "bt_backend_entry");
  const char *err = dlerror();
  if (err || !entry) {
    fprintf(stderr, "[plugin] missing bt_backend_entry() in %s: %s\n", so_path,
            err ? err : "null");
    dlclose(h);
    return NULL;
  }

  bt_backend_t *be = entry();
  if (!be || be->abi_version != BT_BACKEND_ABI_VERSION) {
    fprintf(stderr, "[plugin] ABI mismatch in %s (got %d, expected %d)\n",
            so_path, be ? be->abi_version : -1, BT_BACKEND_ABI_VERSION);
    dlclose(h);
    return NULL;
  }

  *dl_handle = h;
  return be;
}

/* --- Networking, BD_ADDR provisioning & H4 framing --- */

static int watch_stdin_enabled(void) {
  struct stat st;
  if (fstat(STDIN_FILENO, &st) < 0)
    return 0;
  if (S_ISCHR(st.st_mode) && !isatty(STDIN_FILENO))
    return 0;
  return 1;
}

static int stdin_got_ctrl_c(void) {
  uint8_t buf[64];
  ssize_t r = read(STDIN_FILENO, buf, sizeof(buf));
  if (r == 0)
    return 1;
  if (r < 0)
    return (errno != EINTR && errno != EAGAIN);
  for (ssize_t i = 0; i < r; i++) {
    if (buf[i] == 0x03)
      return 1;
  }
  return 0;
}

static int send_all(int fd, const uint8_t *buf, size_t len) {
  size_t sent = 0;
  while (sent < len && g_running) {
    ssize_t r = send(fd, buf + sent, len - sent, MSG_NOSIGNAL);
    if (r < 0) {
      if (errno == EINTR)
        continue;
      return -1;
    }
    if (r == 0)
      return -1;
    sent += (size_t)r;
  }
  return (sent == len) ? 0 : -1;
}

static int recv_handshake_mac(int cli, uint8_t mac_out[6],
                              int *has_custom_mac) {
  uint8_t hs[HANDSHAKE_LEN];
  uint8_t first;
  struct pollfd first_pfd = {.fd = cli, .events = POLLIN};
  int first_pr;

  /* The BTMAC preface is optional so plain H4 peers can use the same listener.
   * H4 packet types are small values (0x01-0x05); 'B' cannot begin an H4 frame.
   */
  do {
    first_pr = poll(&first_pfd, 1, 2000);
  } while (first_pr < 0 && errno == EINTR && g_running);
  if (first_pr < 0) {
    return -1;
  }
  if (first_pr == 0) {
    memset(mac_out, 0, 6);
    *has_custom_mac = 0;
    fprintf(stderr, "[bridge] no BTMAC preface; using plain H4 mode\n");
    return 0;
  }
  ssize_t peeked = recv(cli, &first, 1, MSG_PEEK);
  if (peeked != 1)
    return -1;
  if (first != 'B') {
    memset(mac_out, 0, 6);
    *has_custom_mac = 0;
    fprintf(stderr, "[bridge] plain H4 peer (no BTMAC preface)\n");
    return 0;
  }

  size_t got = 0;
  while (got < HANDSHAKE_LEN && g_running) {
    struct pollfd pfd = {.fd = cli, .events = POLLIN};
    int pr = poll(&pfd, 1, 2000);
    if (pr < 0) {
      if (errno == EINTR)
        continue;
      return -1;
    }
    if (pr == 0) {
      fprintf(stderr, "[bridge] timed out waiting for BTMAC handshake\n");
      return -1;
    }
    ssize_t r = recv(cli, hs + got, HANDSHAKE_LEN - got, 0);
    if (r < 0 && errno == EINTR)
      continue;
    if (r <= 0)
      return -1;
    got += (size_t)r;
  }
  if (got != HANDSHAKE_LEN || memcmp(hs, "BTMAC\x01", 6) != 0) {
    fprintf(stderr, "[bridge] invalid BTMAC handshake magic\n");
    return -1;
  }
  memcpy(mac_out, hs + 6, 6);
  *has_custom_mac = (mac_out[0] | mac_out[1] | mac_out[2] | mac_out[3] |
                     mac_out[4] | mac_out[5]) != 0;
  return 0;
}

static int is_hci_reset_complete(const uint8_t *buf, size_t len) {
  return len >= 7 && buf[0] == 0x04 && buf[1] == 0x0E && buf[4] == 0x03 &&
         buf[5] == 0x0C && buf[6] == 0x00;
}

static int is_vs_nvm_complete(const uint8_t *buf, size_t len,
                              uint8_t *status_out) {
  if (len >= 7 && buf[0] == 0x04 && buf[1] == 0x0E && buf[4] == 0x00 &&
      buf[5] == 0xFC) {
    *status_out = buf[6];
    return 1;
  }
  return 0;
}

/* Fallback for backends that do not implement be->set_bdaddr */
static int fallback_program_bdaddr(bt_backend_t *be, const int *hci_fds,
                                   int nfds, int cli, const uint8_t mac[6]) {
  uint8_t cmd[13] = {0x01,   0x00,   0xFC,   0x09,   0x01,   0x02,  0x06,
                     mac[5], mac[4], mac[3], mac[2], mac[1], mac[0]};

  if (be->write_h4(be->ctx, cmd, sizeof(cmd)) < 0) {
    fprintf(stderr, "[bridge] failed to write 0xFC00 BD_ADDR command: %s\n",
            strerror(errno));
    return -1;
  }

  struct pollfd pfds[MAX_HCI_FDS];
  for (int i = 0; i < nfds; i++) {
    pfds[i] = (struct pollfd){.fd = hci_fds[i], .events = POLLIN};
  }

  uint8_t radio_buf[MAX_H4_FRAME];
  for (int attempt = 0; attempt < 8 && g_running; attempt++) {
    int pr = poll(pfds, (nfds_t)nfds, 250);
    if (pr < 0) {
      if (errno == EINTR)
        continue;
      return -1;
    }
    if (pr == 0)
      break;

    for (int i = 0; i < nfds; i++) {
      if (!(pfds[i].revents & POLLIN))
        continue;
      int n = be->read_h4(be->ctx, i, radio_buf, sizeof(radio_buf));
      if (n <= 0)
        continue;

      uint8_t status = 0xFF;
      if (is_vs_nvm_complete(radio_buf, (size_t)n, &status)) {
        if (status == 0x00) {
          fprintf(stderr,
                  "[bridge] BD_ADDR programmed via 0xFC00: "
                  "%02X:%02X:%02X:%02X:%02X:%02X\n",
                  mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
          return 0;
        }
        fprintf(stderr,
                "[bridge] 0xFC00 rejected by firmware (status=0x%02X)\n",
                status);
        return -1;
      }

      if (send_all(cli, radio_buf, (size_t)n) < 0)
        return -1;
    }
  }

  fprintf(stderr, "[bridge] timed out waiting for 0xFC00 Command Complete\n");
  return -1;
}

/*
 * Returns the total length of the H4 frame starting at b, or 0 if more header
 * bytes are needed, or (size_t)-1 on an invalid packet type.
 */
static size_t h4_expected_len(const uint8_t *b, size_t have) {
  if (have < 1)
    return 0;
  switch (b[0]) {
  case 0x01:
    return (have < 4) ? 0 : (4 + (size_t)b[3]);
  case 0x02:
    return (have < 5) ? 0 : (5 + (size_t)(b[3] | (b[4] << 8)));
  case 0x03:
    return (have < 4) ? 0 : (4 + (size_t)b[3]);
  case 0x04:
    return (have < 3) ? 0 : (3 + (size_t)b[2]);
  default:
    return (size_t)-1;
  }
}

static void tune_client_socket(int fd) {
  int one = 1, idle = 5, intvl = 2, cnt = 3;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  setsockopt(fd, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof(one));
  setsockopt(fd, IPPROTO_TCP, TCP_KEEPIDLE, &idle, sizeof(idle));
  setsockopt(fd, IPPROTO_TCP, TCP_KEEPINTVL, &intvl, sizeof(intvl));
  setsockopt(fd, IPPROTO_TCP, TCP_KEEPCNT, &cnt, sizeof(cnt));
}

static int start_tcp_listener(uint16_t port) {
  int srv = socket(AF_INET, SOCK_STREAM, 0);
  if (srv < 0)
    return -1;
  int one = 1;
  setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = INADDR_ANY;
  addr.sin_port = htons(port);

  if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0 ||
      listen(srv, 2) < 0) {
    close(srv);
    return -1;
  }
  return srv;
}

static int connect_tcp_peer(const char *host, uint16_t port,
                            struct sockaddr_in *peer_out) {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return -1;
  struct sockaddr_in peer;
  memset(&peer, 0, sizeof(peer));
  peer.sin_family = AF_INET;
  peer.sin_port = htons(port);
  if (inet_pton(AF_INET, host, &peer.sin_addr) != 1) {
    errno = EINVAL;
    close(fd);
    return -1;
  }
  if (connect(fd, (struct sockaddr *)&peer, sizeof(peer)) < 0) {
    close(fd);
    return -1;
  }
  if (peer_out)
    *peer_out = peer;
  return fd;
}

static void usage(const char *prog) {
  fprintf(
      stderr,
      "Usage:\n"
      "  %s --device-info\n"
      "  %s -f <backend.c|backend.so> [-p <port>] [-c <peer_ipv4>] [-r]\n\n"
      "Options:\n"
      "  -f <file>       Backend plugin (.so or .c auto-compiled & cached)\n"
      "  -p <port>       TCP peer/listen port, 1-65535 (default: 9000)\n"
      "  -c <IPv4>       Connect outbound instead of listening\n"
      "  -r              Force recompile if -f points to a .c file\n"
      "  --device-info   Print hardware, /dev nodes, HAL libs, and exit\n",
      prog, prog);
}

int main(int argc, char **argv) {
  setvbuf(stdout, NULL, _IONBF, 0);
  setvbuf(stderr, NULL, _IONBF, 0);

  const char *plugin_path = NULL;
  const char *connect_host = NULL;
  uint16_t port = 9000;
  int force_rebuild = 0;

  for (int i = 1; i < argc; i++) {
    if (strcmp(argv[i], "--device-info") == 0) {
      print_device_info();
      return 0;
    } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
      usage(argv[0]);
      return 0;
    } else if (strcmp(argv[i], "-f") == 0 && i + 1 < argc) {
      plugin_path = argv[++i];
    } else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
      long p = strtol(argv[++i], NULL, 10);
      if (p < 1 || p > 65535) {
        fprintf(stderr, "Invalid port: %s (must be 1-65535)\n", argv[i]);
        return 1;
      }
      port = (uint16_t)p;
    } else if (strcmp(argv[i], "-c") == 0 && i + 1 < argc) {
      connect_host = argv[++i];
    } else if (strcmp(argv[i], "-r") == 0) {
      force_rebuild = 1;
    } else {
      fprintf(stderr, "Unknown argument: %s\n", argv[i]);
      usage(argv[0]);
      return 1;
    }
  }

  if (!plugin_path) {
    usage(argv[0]);
    return 1;
  }

  install_signals();
  int watch_stdin = watch_stdin_enabled();

  void *dl_handle = NULL;
  bt_backend_t *be = load_backend_file(plugin_path, &dl_handle, force_rebuild);
  if (!be)
    return 1;

  system("svc bluetooth disable 2>/dev/null; stop bluetooth 2>/dev/null; stop "
         "vendor.bluetooth-1-0 2>/dev/null");

  int hci_fds[MAX_HCI_FDS] = {-1, -1, -1, -1};
  int nfds = be->open(be->ctx, hci_fds, MAX_HCI_FDS);
  if (nfds <= 0 || nfds > MAX_HCI_FDS) {
    fprintf(stderr, "[bridge] backend '%s' failed to open (nfds=%d)\n",
            be->name, nfds);
    if (nfds > 0)
      be->close(be->ctx);
    dlclose(dl_handle);
    return 1;
  }

  int srv = -1;
  if (!connect_host) {
    srv = start_tcp_listener(port);
    if (srv < 0) {
      perror("bind/listen");
      be->close(be->ctx);
      dlclose(dl_handle);
      return 1;
    }
  }
  if (connect_host) {
    struct in_addr parsed;
    if (inet_pton(AF_INET, connect_host, &parsed) != 1) {
      fprintf(stderr, "Invalid peer IPv4 address: %s\n", connect_host);
      be->close(be->ctx);
      dlclose(dl_handle);
      return 1;
    }
    fprintf(stderr, "[bridge] '%s' active (%d hci fds), connecting to %s:%u\n",
            be->name, nfds, connect_host, port);
  } else {
    fprintf(stderr, "[bridge] '%s' active (%d hci fds), listening on :%u\n",
            be->name, nfds, port);
  }

  static const uint8_t zero_mac[6] = {0};

  while (g_running) {
    int cli = -1;
    struct sockaddr_in peer;
    memset(&peer, 0, sizeof(peer));
    if (connect_host) {
      cli = connect_tcp_peer(connect_host, port, &peer);
      if (cli < 0) {
        fprintf(stderr, "[bridge] connect to %s:%u failed: %s; retrying\n",
                connect_host, port, strerror(errno));
        if (watch_stdin) {
          struct pollfd in = {.fd = STDIN_FILENO, .events = POLLIN};
          int pr = poll(&in, 1, 1000);
          if (pr > 0 && ((in.revents & (POLLHUP | POLLERR | POLLNVAL)) ||
                         ((in.revents & POLLIN) && stdin_got_ctrl_c())))
            break;
        } else {
          usleep(1000000);
        }
        continue;
      }
    } else {
      struct pollfd wait_fds[2];
      int nwait = 0, idx_in = -1, idx_srv = -1;
      if (watch_stdin) {
        idx_in = nwait;
        wait_fds[nwait++] = (struct pollfd){.fd = STDIN_FILENO, .events = POLLIN};
      }
      idx_srv = nwait;
      wait_fds[nwait++] = (struct pollfd){.fd = srv, .events = POLLIN};
      int wr = poll(wait_fds, (nfds_t)nwait, -1);
      if (wr < 0) {
        if (!g_running || errno == EINTR)
          break;
        fprintf(stderr, "[bridge] poll failed: %s\n", strerror(errno));
        break;
      }
      if (idx_in >= 0) {
        short re = wait_fds[idx_in].revents;
        if ((re & (POLLHUP | POLLERR | POLLNVAL)) ||
            ((re & POLLIN) && stdin_got_ctrl_c())) {
          fprintf(stderr, "[bridge] interrupted, exiting\n");
          break;
        }
      }
      if (!(wait_fds[idx_srv].revents & POLLIN))
        continue;
      socklen_t peer_len = sizeof(peer);
      cli = accept(srv, (struct sockaddr *)&peer, &peer_len);
      if (cli < 0) {
        if (!g_running || errno == EINTR)
          break;
        continue;
      }
    }
    tune_client_socket(cli);

    char ip_str[INET_ADDRSTRLEN] = "unknown";
    inet_ntop(AF_INET, &peer.sin_addr, ip_str, sizeof(ip_str));
    fprintf(stderr, "[bridge] peer connected (%s:%u)\n", ip_str,
            ntohs(peer.sin_port));

    uint8_t session_mac[6] = {0};
    int has_custom_mac = 0;
    if (!connect_host &&
        recv_handshake_mac(cli, session_mac, &has_custom_mac) < 0) {
      close(cli);
      fprintf(stderr, "[bridge] PC disconnected (handshake failed)\n");
      continue;
    }
    if (has_custom_mac) {
      fprintf(stderr,
              "[bridge] requested BD_ADDR: %02X:%02X:%02X:%02X:%02X:%02X\n",
              session_mac[0], session_mac[1], session_mac[2], session_mac[3],
              session_mac[4], session_mac[5]);
      int mac_status = be->set_bdaddr
                           ? be->set_bdaddr(be->ctx, session_mac)
                           : fallback_program_bdaddr(be, hci_fds, nfds, cli,
                                                     session_mac);
      if (mac_status < 0) {
        fprintf(stderr,
                "[bridge] backend could not apply requested controller address; "
                "rejecting session\n");
        if (be->set_bdaddr)
          be->set_bdaddr(be->ctx, zero_mac);
        close(cli);
        continue;
      }
    } else {
      fprintf(stderr, "[bridge] using controller default BD_ADDR\n");
      if (be->set_bdaddr && be->set_bdaddr(be->ctx, zero_mac) < 0) {
        fprintf(stderr, "[bridge] backend failed to select controller-default address\n");
        close(cli);
        continue;
      }
    }

    uint8_t tcp_acc[TCP_ACC_SIZE];
    size_t acc_len = 0;
    uint8_t radio_buf[MAX_H4_FRAME];

    struct pollfd pfds[3 + MAX_HCI_FDS];
    int npfds = 0, p_in = -1, p_srv = -1, p_cli = -1, p_hci = -1;

    if (watch_stdin) {
      p_in = npfds;
      pfds[npfds++] = (struct pollfd){.fd = STDIN_FILENO, .events = POLLIN};
    }
    if (srv >= 0) {
      p_srv = npfds;
      pfds[npfds++] = (struct pollfd){.fd = srv, .events = POLLIN};
    }
    p_cli = npfds;
    pfds[npfds++] = (struct pollfd){.fd = cli, .events = POLLIN};
    p_hci = npfds;
    for (int i = 0; i < nfds; i++) {
      pfds[npfds++] = (struct pollfd){.fd = hci_fds[i], .events = POLLIN};
    }

    while (g_running) {
      int pr = poll(pfds, (nfds_t)npfds, -1);
      if (pr < 0) {
        if (!g_running || errno == EINTR)
          break;
        fprintf(stderr, "[bridge] poll failed: %s\n", strerror(errno));
        break;
      }

      if (p_in >= 0) {
        short re = pfds[p_in].revents;
        if ((re & (POLLHUP | POLLERR | POLLNVAL)) ||
            ((re & POLLIN) && stdin_got_ctrl_c())) {
          g_running = 0;
          break;
        }
      }
      if (p_srv >= 0 && (pfds[p_srv].revents & POLLIN)) {
        fprintf(stderr, "[bridge] incoming reconnect, dropping stale client\n");
        break;
      }
      if (pfds[p_cli].revents & (POLLIN | POLLHUP | POLLERR)) {
        /* acc_len == size means a frame larger than the buffer; never recv(0)
         */
        if (acc_len == sizeof(tcp_acc)) {
          fprintf(stderr, "[bridge] TCP accumulator full, dropping client\n");
          goto disconnect;
        }
        ssize_t r = recv(cli, tcp_acc + acc_len, sizeof(tcp_acc) - acc_len, 0);
        if (r < 0 && errno == EINTR)
          continue;
        if (r <= 0)
          break;
        acc_len += (size_t)r;

        while (acc_len > 0) {
          size_t need = h4_expected_len(tcp_acc, acc_len);
          if (need == (size_t)-1 || need > MAX_H4_FRAME) {
            fprintf(stderr,
                    "[bridge] invalid H4 frame (type 0x%02x, len %zu), "
                    "dropping client\n",
                    tcp_acc[0], need == (size_t)-1 ? (size_t)0 : need);
            acc_len = 0;
            goto disconnect;
          }
          if (need == 0 || acc_len < need)
            break;
          if (be->write_h4(be->ctx, tcp_acc, need) < 0) {
            fprintf(stderr, "[bridge] radio write failed: %s\n",
                    strerror(errno));
            goto disconnect;
          }
          memmove(tcp_acc, tcp_acc + need, acc_len - need);
          acc_len -= need;
        }
      }

      for (int i = 0; i < nfds; i++) {
        short rev = pfds[p_hci + i].revents;
        if (rev & POLLNVAL) {
          fprintf(stderr, "[bridge] HCI fd %d is invalid, dropping client\n",
                  i);
          goto disconnect;
        }
        int has_pending = (be->pending_h4 && be->pending_h4(be->ctx, i) > 0);
        if (!(rev & (POLLIN | POLLERR | POLLHUP)) && !has_pending)
          continue;

        do {
          int n = be->read_h4(be->ctx, i, radio_buf, sizeof(radio_buf));
          if (n < 0) {
            fprintf(stderr, "[bridge] radio read failed on fd %d: %s\n", i,
                    strerror(errno));
            goto disconnect;
          }
          if (n > 0) {
            if (!be->set_bdaddr && has_custom_mac &&
                is_hci_reset_complete(radio_buf, (size_t)n)) {
              fallback_program_bdaddr(be, hci_fds, nfds, cli, session_mac);
            }
            if (send_all(cli, radio_buf, (size_t)n) < 0)
              goto disconnect;
          }
        } while (be->pending_h4 && be->pending_h4(be->ctx, i) > 0);
      }
    }
  disconnect:
    if (be->set_bdaddr) {
      be->set_bdaddr(be->ctx, zero_mac);
    }
    close(cli);
    fprintf(stderr, "[bridge] PC disconnected\n");
    if (connect_host && g_running) {
      if (watch_stdin) {
        struct pollfd in = {.fd = STDIN_FILENO, .events = POLLIN};
        int pr = poll(&in, 1, 1000);
        if (pr > 0 && ((in.revents & (POLLHUP | POLLERR | POLLNVAL)) ||
                       ((in.revents & POLLIN) && stdin_got_ctrl_c())))
          g_running = 0;
      } else {
        usleep(1000000);
      }
    }
  }

  if (srv >= 0)
    close(srv);
  be->close(be->ctx);
  dlclose(dl_handle);
  fprintf(stderr, "[bridge] stopped\n");
  return 0;
}
