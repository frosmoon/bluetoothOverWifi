#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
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

static int parse_port(const char* value, int* port) {
    char* end = NULL;
    errno = 0;
    unsigned long parsed = strtoul(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0' || parsed == 0 || parsed > 65535)
        return -1;
    *port = (int)parsed;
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
    int port = 9000;
    if (argc > 2 || (argc > 1 && parse_port(argv[1], &port) < 0)) {
        fprintf(stderr, "Usage: %s [port] (port must be 1-65535)\n", argv[0]);
        return 1;
    }

    int srv = socket(AF_INET, SOCK_STREAM, 0);
    if (srv < 0) { perror("socket"); return 1; }
    int one = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_addr.s_addr = INADDR_ANY;
    sa.sin_port = htons((uint16_t)port);

    if (bind(srv, (struct sockaddr*)&sa, sizeof(sa)) < 0) { perror("bind"); return 1; }
    if (listen(srv, 1) < 0) { perror("listen"); return 1; }

    uint8_t pkt[H4_MAX_FRAME];

    for (;;) {
        printf("Listening for phone on 0.0.0.0:%d...\n", port);
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        int sock = accept(srv, (struct sockaddr*)&peer, &plen);
        if (sock < 0) {
            if (errno == EINTR) continue;
            perror("accept");
            break;
        }
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
        printf("Phone connected from %s:%d\n", inet_ntoa(peer.sin_addr), ntohs(peer.sin_port));

        int vhci = open("/dev/vhci", O_RDWR);
        if (vhci < 0) {
            perror("open /dev/vhci (try: sudo modprobe hci_vhci)");
            close(sock);
            return 1;
        }

        uint8_t create_pkt[2] = {0xff, 0x00};
        if (write(vhci, create_pkt, 2) != 2) {
            perror("vhci create");
            close(vhci);
            close(sock);
            return 1;
        }
        printf("Virtual HCI adapter registered with kernel\n");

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

        printf("Disconnected; destroying virtual HCI adapter\n");
        close(vhci);
        close(sock);
    }

    close(srv);
    return 0;
}
