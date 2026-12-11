#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define H4_MAX_FRAME (1u + 4u + 0xFFFFu)
#define DEFAULT_PORT 9000

static int parse_port(const char* value, int* port) {
    char* end = NULL;
    errno = 0;
    unsigned long parsed = strtoul(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0' || parsed == 0 || parsed > 65535)
        return -1;
    *port = (int)parsed;
    return 0;
}

static int parse_mac(const char* value, uint8_t mac[6]) {
    unsigned int b[6];
    char tail;
    if (sscanf(value, "%2x:%2x:%2x:%2x:%2x:%2x%c",
               &b[0], &b[1], &b[2], &b[3], &b[4], &b[5], &tail) != 6)
        return -1;
    for (int i = 0; i < 6; i++) mac[i] = (uint8_t)b[i];
    int all_zero = 1, all_ff = 1;
    for (int i = 0; i < 6; i++) {
        if (mac[i] != 0) all_zero = 0;
        if (mac[i] != 0xFF) all_ff = 0;
    }
    if (all_zero || all_ff || (mac[0] & 1)) return -1;
    return 0;
}

static int send_mac_handshake(int fd, const uint8_t mac[6]) {
    uint8_t hs[12] = {'B', 'T', 'M', 'A', 'C', 1};
    memcpy(hs + 6, mac, 6);
    size_t off = 0;
    while (off < sizeof(hs)) {
        ssize_t n = send(fd, hs + off, sizeof(hs) - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        off += (size_t)n;
    }
    return 0;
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

int main(int argc, char** argv) {
    int port = DEFAULT_PORT, connect_mode = 0, opt;
    const char* remote_host = NULL;
    uint8_t requested_mac[6] = {0};
    int virtual_mac = 0;

    static const struct option options[] = {
        {"connect", required_argument, NULL, 'c'},
        {"listen", required_argument, NULL, 'l'},
        {"port", required_argument, NULL, 'p'},
        {"mac", required_argument, NULL, 'm'},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0}
    };
    while ((opt = getopt_long(argc, argv, "c:l:p:m:h", options, NULL)) != -1) {
        switch (opt) {
        case 'c': remote_host = optarg; connect_mode = 1; break;
        case 'l':
            connect_mode = 0;
            if (parse_port(optarg, &port) < 0) {
                fprintf(stderr, "Invalid listen port: %s\n", optarg);
                return 1;
            }
            break;
        case 'p':
            if (parse_port(optarg, &port) < 0) {
                fprintf(stderr, "Invalid port: %s\n", optarg);
                return 1;
            }
            break;
        case 'm':
            if (strcmp(optarg, "passthrough") == 0) {
                virtual_mac = 0;
                memset(requested_mac, 0, sizeof(requested_mac));
            } else if (strncmp(optarg, "virtual:", 8) == 0 &&
                       parse_mac(optarg + 8, requested_mac) == 0) {
                virtual_mac = 1;
            } else {
                fprintf(stderr, "--mac must be 'passthrough' or 'virtual:XX:XX:XX:XX:XX:XX'\n");
                return 1;
            }
            break;
        case 'h':
            printf("Usage: %s [--listen PORT | --connect IPv4] [--port PORT] [--mac passthrough|virtual:XX:XX:XX:XX:XX:XX]\n", argv[0]);
            printf("       %s [port]  (legacy listen form; default 9000)\n", argv[0]);
            return 0;
        default: return 1;
        }
    }
    if (optind < argc) {
        if (optind + 1 != argc || connect_mode || parse_port(argv[optind], &port) < 0) {
            fprintf(stderr, "Unexpected arguments; use --help\n");
            return 1;
        }
    }

    if (connect_mode && !remote_host) return 1;
    if (virtual_mac && !connect_mode) {
        fprintf(stderr, "Virtual MAC provisioning requires --connect to a peer that supports BTMAC.\n");
        return 1;
    }

    int srv = -1;
    int one = 1;
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    if (connect_mode) {
        if (inet_pton(AF_INET, remote_host, &sa.sin_addr) != 1) {
            fprintf(stderr, "Invalid IPv4 address: %s\n", remote_host);
            return 1;
        }
    } else {
        srv = socket(AF_INET, SOCK_STREAM, 0);
        if (srv < 0) { perror("socket"); return 1; }
        setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        sa.sin_addr.s_addr = INADDR_ANY;
        if (bind(srv, (struct sockaddr*)&sa, sizeof(sa)) < 0) { perror("bind"); return 1; }
        if (listen(srv, 1) < 0) { perror("listen"); return 1; }
    }

    int vhci = open("/dev/vhci", O_RDWR);
    if (vhci < 0) {
        perror("open /dev/vhci (try: sudo modprobe hci_vhci)");
        if (srv >= 0) close(srv);
        return 1;
    }
    uint8_t create_pkt[2] = {0xff, 0x00};
    if (write(vhci, create_pkt, sizeof(create_pkt)) != (ssize_t)sizeof(create_pkt)) {
        perror("vhci create");
        close(vhci);
        if (srv >= 0) close(srv);
        return 1;
    }
    printf("Virtual HCI adapter registered with kernel\n");

    uint8_t pkt[H4_MAX_FRAME];

    for (;;) {
        int sock;
        struct sockaddr_in peer = {0};
        if (connect_mode) {
            printf("Connecting to %s:%d...\n", remote_host, port);
            sock = socket(AF_INET, SOCK_STREAM, 0);
            if (sock < 0) { perror("socket"); sleep(2); continue; }
            if (connect(sock, (struct sockaddr*)&sa, sizeof(sa)) < 0) {
                fprintf(stderr, "Connect failed (%s); retrying in 2s...\n", strerror(errno));
                close(sock);
                sleep(2);
                continue;
            }
            if (virtual_mac && send_mac_handshake(sock, requested_mac) < 0) {
                perror("send BTMAC handshake");
                close(sock);
                sleep(2);
                continue;
            }
        } else {
            printf("Listening for peer on 0.0.0.0:%d...\n", port);
            socklen_t plen = sizeof(peer);
            sock = accept(srv, (struct sockaddr*)&peer, &plen);
            if (sock < 0) {
                if (errno == EINTR) continue;
                perror("accept");
                break;
            }
        }
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        if (connect_mode)
            printf("Connected to %s:%d; MAC mode: %s\n", remote_host, port,
                   virtual_mac ? "virtual" : "passthrough");
        else
            printf("Peer connected from %s:%d\n", inet_ntoa(peer.sin_addr), ntohs(peer.sin_port));

        struct pollfd pfds[2] = {
            { .fd = vhci, .events = POLLIN },
            { .fd = sock, .events = POLLIN },
        };

        int tx_log = 0, rx_log = 0;
        while (poll(pfds, 2, -1) > 0) {
            if (pfds[0].revents & POLLIN) {
                ssize_t n = read(vhci, pkt, sizeof(pkt));
                if (n <= 0) { perror("read vhci"); break; }
                if (pkt[0] == 0xFF) continue;
                if (tx_log < 10) {
                    printf("[VHCI->TCP] type=0x%02x len=%zd\n", pkt[0], n);
                    tx_log++;
                }
                if (write_all(sock, pkt, (size_t)n) < 0) { perror("write tcp"); break; }
            }

            if (pfds[1].revents & POLLIN) {
                uint8_t ptype = 0;
                if (read_exact(sock, &ptype, 1) < 0) break;
                pkt[0] = ptype;

                size_t total = 0;
                if (ptype == 0x04) {
                    if (read_exact(sock, pkt + 1, 2) < 0) break;
                    uint8_t len = pkt[2];
                    if (len > 0 && read_exact(sock, pkt + 3, len) < 0) break;
                    total = 3 + (size_t)len;
                } else if (ptype == 0x02) {
                    if (read_exact(sock, pkt + 1, 4) < 0) break;
                    uint16_t len = (uint16_t)(pkt[3] | (pkt[4] << 8));
                    if (5 + (size_t)len > sizeof(pkt)) {
                        fprintf(stderr, "Oversized ACL packet: %u\n", len);
                        break;
                    }
                    if (len > 0 && read_exact(sock, pkt + 5, len) < 0) break;
                    total = 5 + (size_t)len;
                } else if (ptype == 0x03) {
                    if (read_exact(sock, pkt + 1, 3) < 0) break;
                    uint8_t len = pkt[3];
                    if (len > 0 && read_exact(sock, pkt + 4, len) < 0) break;
                    total = 4 + (size_t)len;
                } else if (ptype == 0x05) {
                    if (read_exact(sock, pkt + 1, 4) < 0) break;
                    uint16_t len = (uint16_t)(pkt[3] | ((pkt[4] & 0x3F) << 8));
                    total = 5 + (size_t)len;
                    if (total > sizeof(pkt) ||
                        (len > 0 && read_exact(sock, pkt + 5, len) < 0)) break;
                } else {
                    fprintf(stderr, "Invalid H4 type from phone: 0x%02x\n", ptype);
                    break;
                }

                if (rx_log < 10) {
                    printf("[TCP->VHCI] type=0x%02x len=%zu\n", ptype, total);
                    rx_log++;
                }
                if (write(vhci, pkt, total) != (ssize_t)total) {
                    perror("write vhci");
                    break;
                }
            }

            if ((pfds[0].revents | pfds[1].revents) & (POLLERR | POLLHUP)) break;
        }

        printf("Disconnected; retaining virtual HCI adapter for reconnect\n");
        close(sock);
        if (connect_mode) sleep(2);
    }

    close(vhci);
    if (srv >= 0) close(srv);
    return 0;
}
