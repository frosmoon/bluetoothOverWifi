#define _GNU_SOURCE
#include "bt_backend.h"
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#define MAX_HCI_FDS 4
#define MAX_H4_FRAME 4096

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

static int watch_stdin_enabled(void) {
    struct stat st;
    if (fstat(STDIN_FILENO, &st) < 0) return 0;
    /* Ignore /dev/null or detached char devices; watch TTYs, pipes, and sockets */
    if (S_ISCHR(st.st_mode) && !isatty(STDIN_FILENO)) return 0;
    return 1;
}

static int stdin_got_ctrl_c(void) {
    uint8_t buf[64];
    ssize_t r = read(STDIN_FILENO, buf, sizeof(buf));
    if (r == 0) return 1; /* EOF */
    if (r < 0) return (errno != EINTR && errno != EAGAIN);
    for (ssize_t i = 0; i < r; i++) {
        if (buf[i] == 0x03) return 1; /* Raw Ctrl-C from su PTY */
    }
    return 0;
}

static int send_all(int fd, const uint8_t *buf, size_t len) {
    size_t sent = 0;
    while (sent < len && g_running) {
        ssize_t r = send(fd, buf + sent, len - sent, MSG_NOSIGNAL);
        if (r < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (r == 0) return -1;
        sent += (size_t)r;
    }
    return (sent == len) ? 0 : -1;
}

static size_t h4_expected_len(const uint8_t *b, size_t have) {
    if (have < 1) return 0;
    switch (b[0]) {
        case 0x01: return (have < 4) ? 0 : (4 + (size_t)b[3]);
        case 0x02: return (have < 5) ? 0 : (5 + (size_t)(b[3] | (b[4] << 8)));
        case 0x03: return (have < 4) ? 0 : (4 + (size_t)b[3]);
        case 0x04: return (have < 3) ? 0 : (3 + (size_t)b[2]);
        default:   return (size_t)-1;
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
    if (srv < 0) return -1;
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = INADDR_ANY;
    addr.sin_port = htons(port);

    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(srv, 2) < 0) {
        close(srv);
        return -1;
    }
    return srv;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    setvbuf(stderr, NULL, _IONBF, 0);
    install_signals();

    uint16_t port = (argc > 1) ? (uint16_t)atoi(argv[1]) : 9000;
    const char *mode = (argc > 2) ? argv[2] : "vendor";
    int watch_stdin = watch_stdin_enabled();

    system("svc bluetooth disable 2>/dev/null; stop bluetooth 2>/dev/null; stop vendor.bluetooth-1-0 2>/dev/null");

    bt_backend_t *be = &backend_libbt_vendor;
    if (strcmp(mode, "chardev") == 0) be = &backend_chardev;
    else if (strcmp(mode, "huawei") == 0) be = &backend_huawei;

    int hci_fds[MAX_HCI_FDS] = {-1, -1, -1, -1};
    int nfds = be->open(be->ctx, hci_fds, MAX_HCI_FDS);
    if (nfds <= 0) {
        fprintf(stderr, "[bridge] backend '%s' failed to open\n", be->name);
        return 1;
    }

    int srv = start_tcp_listener(port);
    if (srv < 0) {
        perror("bind/listen");
        be->close(be->ctx);
        return 1;
    }
    fprintf(stderr, "[bridge] '%s' active (%d hci fds), listening on :%u\n", be->name, nfds, port);

    while (g_running) {
        struct pollfd wait_fds[2];
        int nwait = 0;
        int idx_in = -1, idx_srv = -1;

        if (watch_stdin) {
            idx_in = nwait;
            wait_fds[nwait++] = (struct pollfd){ .fd = STDIN_FILENO, .events = POLLIN };
        }
        idx_srv = nwait;
        wait_fds[nwait++] = (struct pollfd){ .fd = srv, .events = POLLIN };

        int wr = poll(wait_fds, (nfds_t)nwait, -1);
        if (wr < 0) {
            if (!g_running || errno == EINTR) break;
            continue;
        }
        if (idx_in >= 0) {
            short re = wait_fds[idx_in].revents;
            if ((re & (POLLHUP | POLLERR | POLLNVAL)) || ((re & POLLIN) && stdin_got_ctrl_c())) {
                fprintf(stderr, "[bridge] interrupted, exiting\n");
                break;
            }
        }
        if (!(wait_fds[idx_srv].revents & POLLIN)) continue;

        struct sockaddr_in peer;
        socklen_t peer_len = sizeof(peer);
        int cli = accept(srv, (struct sockaddr *)&peer, &peer_len);
        if (cli < 0) {
            if (!g_running || errno == EINTR) break;
            continue;
        }
        tune_client_socket(cli);

        char ip_str[INET_ADDRSTRLEN] = "unknown";
        inet_ntop(AF_INET, &peer.sin_addr, ip_str, sizeof(ip_str));
        fprintf(stderr, "[bridge] PC connected (%s:%u)\n", ip_str, ntohs(peer.sin_port));

        uint8_t tcp_acc[MAX_H4_FRAME * 2];
        size_t acc_len = 0;
        uint8_t radio_buf[MAX_H4_FRAME];

        struct pollfd pfds[3 + MAX_HCI_FDS];
        int npfds = 0;
        int p_in = -1, p_srv = -1, p_cli = -1, p_hci = -1;

        if (watch_stdin) {
            p_in = npfds;
            pfds[npfds++] = (struct pollfd){ .fd = STDIN_FILENO, .events = POLLIN };
        }
        p_srv = npfds;
        pfds[npfds++] = (struct pollfd){ .fd = srv, .events = POLLIN };
        p_cli = npfds;
        pfds[npfds++] = (struct pollfd){ .fd = cli, .events = POLLIN };
        p_hci = npfds;
        for (int i = 0; i < nfds; i++) {
            pfds[npfds++] = (struct pollfd){ .fd = hci_fds[i], .events = POLLIN };
        }

        while (g_running) {
            int pr = poll(pfds, (nfds_t)npfds, -1);
            if (pr < 0) {
                if (!g_running || errno == EINTR) break;
                break;
            }

            if (p_in >= 0) {
                short re = pfds[p_in].revents;
                if ((re & (POLLHUP | POLLERR | POLLNVAL)) || ((re & POLLIN) && stdin_got_ctrl_c())) {
                    g_running = 0;
                    break;
                }
            }
            if (pfds[p_srv].revents & POLLIN) {
                fprintf(stderr, "[bridge] incoming reconnect, dropping stale client\n");
                break;
            }
            if (pfds[p_cli].revents & (POLLIN | POLLHUP | POLLERR)) {
                ssize_t r = recv(cli, tcp_acc + acc_len, sizeof(tcp_acc) - acc_len, 0);
                if (r < 0 && errno == EINTR) continue;
                if (r <= 0) break;
                acc_len += (size_t)r;

                while (acc_len > 0) {
                    size_t need = h4_expected_len(tcp_acc, acc_len);
                    if (need == (size_t)-1) {
                        fprintf(stderr, "[bridge] H4 framing error (0x%02x), dropping client\n", tcp_acc[0]);
                        acc_len = 0;
                        goto disconnect;
                    }
                    if (need == 0 || acc_len < need) break;
                    if (be->write_h4(be->ctx, tcp_acc, need) < 0) {
                        fprintf(stderr, "[bridge] radio write failed: %s\n", strerror(errno));
                        goto disconnect;
                    }
                    memmove(tcp_acc, tcp_acc + need, acc_len - need);
                    acc_len -= need;
                }
            }

            for (int i = 0; i < nfds; i++) {
                if (pfds[p_hci + i].revents & POLLIN) {
                    int n = be->read_h4(be->ctx, i, radio_buf, sizeof(radio_buf));
                    if (n > 0 && send_all(cli, radio_buf, (size_t)n) < 0) {
                        goto disconnect;
                    }
                }
            }
        }
disconnect:
        close(cli);
        fprintf(stderr, "[bridge] PC disconnected\n");
    }

    close(srv);
    be->close(be->ctx);
    fprintf(stderr, "[bridge] stopped\n");
    return 0;
}
