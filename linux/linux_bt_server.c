#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <unistd.h>

#ifndef AF_BLUETOOTH
#define AF_BLUETOOTH 31
#endif
#define BTPROTO_HCI      1
#define HCI_CHANNEL_USER 1
#define HCIDEVDOWN       _IOW('H', 202, int)
#define H4_MAX_FRAME     (1u + 4u + 0xFFFFu)

struct sockaddr_hci {
    sa_family_t    hci_family;
    unsigned short hci_dev;
    unsigned short hci_channel;
};

static int parse_uint(const char* value, unsigned long max, unsigned long* result) {
    char* end = NULL;
    errno = 0;
    unsigned long parsed = strtoul(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0' || parsed > max) return -1;
    *result = parsed;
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

static int consume_optional_mac_preface(int fd) {
    struct pollfd pfd = { .fd = fd, .events = POLLIN };
    int pr;
    uint8_t first;
    do { pr = poll(&pfd, 1, 2000); } while (pr < 0 && errno == EINTR);
    if (pr < 0) return -1;
    if (pr == 0) return 0; /* A plain-H4 peer may not send until HCI starts. */
    ssize_t n = recv(fd, &first, 1, MSG_PEEK);
    if (n != 1) return -1;
    if (first != 'B') return 0;

    uint8_t preface[12];
    if (read_exact(fd, preface, sizeof(preface)) < 0 ||
        memcmp(preface, "BTMAC\x01", 6) != 0) {
        fprintf(stderr, "Invalid BTMAC preface\n");
        return -1;
    }
    fprintf(stderr,
            "Received BTMAC request %02X:%02X:%02X:%02X:%02X:%02X; "
            "physical adapter keeps its current address\n",
            preface[6], preface[7], preface[8], preface[9], preface[10], preface[11]);
    return 0;
}

static int open_hci_user(uint16_t dev_id) {
    struct sockaddr_hci addr = {0};
    addr.hci_family  = AF_BLUETOOTH;
    addr.hci_dev     = dev_id;
    addr.hci_channel = HCI_CHANNEL_USER;

    // A previous process may have just closed the user channel. Let the
    // kernel release the device before giving up on a reconnect.
    for (int attempt = 0; attempt < 10; ++attempt) {
        int fd = socket(AF_BLUETOOTH, SOCK_RAW, BTPROTO_HCI);
        if (fd < 0) {
            perror("socket(AF_BLUETOOTH)");
            return -1;
        }

        // Adapter must be DOWN before binding HCI_CHANNEL_USER.
        if (ioctl(fd, HCIDEVDOWN, (int)dev_id) < 0 && errno != EALREADY) {
            int saved_errno = errno;
            close(fd);
            if (saved_errno == EBUSY && attempt < 9) {
                fprintf(stderr, "HCIDEVDOWN busy; retrying (%d/10)\n", attempt + 1);
                usleep(200000);
                continue;
            }
            errno = saved_errno;
            perror("ioctl(HCIDEVDOWN)");
            return -1;
        }

        if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) == 0) {
            // Reset stale scan/advertising state left by the previous host.
            // The Command Complete event is delivered through this same HCI
            // user channel to the remote host.
            static const uint8_t reset_cmd[] = {0x01, 0x03, 0x0C, 0x00};
            ssize_t written = write(fd, reset_cmd, sizeof(reset_cmd));
            if (written == (ssize_t)sizeof(reset_cmd))
                return fd;
            if (written >= 0) errno = EIO;
            perror("write(HCI_Reset)");
            close(fd);
            return -1;
        }

        int saved_errno = errno;
        close(fd);
        if (saved_errno == EBUSY && attempt < 9) {
            fprintf(stderr, "HCI_CHANNEL_USER busy; retrying (%d/10)\n", attempt + 1);
            usleep(200000);
            continue;
        }
        errno = saved_errno;
        perror("bind(HCI_CHANNEL_USER)");
        return -1;
    }
    errno = EBUSY;
    perror("bind(HCI_CHANNEL_USER) after retries");
    return -1;
}

int main(int argc, char** argv) {
    int listen_mode = 0;
    const char* host = NULL;
    const char* bind_ip = "0.0.0.0";
    unsigned long parsed_port = 9000;
    unsigned long parsed_dev_id = 0;
    if (argc >= 2 && strcmp(argv[1], "--listen") == 0) {
        listen_mode = 1;
        if (argc > 5 || (argc > 2 && parse_uint(argv[2], 65535, &parsed_port) < 0) ||
            parsed_port == 0) {
            fprintf(stderr, "Usage: %s --listen [port] [bind_ipv4] [hci_index]\n", argv[0]);
            return 1;
        }
        if (argc > 3) bind_ip = argv[3];
        if (argc > 4 && parse_uint(argv[4], 65535, &parsed_dev_id) < 0) {
            fprintf(stderr, "Invalid HCI index\n");
            return 1;
        }
    } else {
        if (argc < 2 || argc > 4) {
            fprintf(stderr, "Usage: %s <peer_ipv4> [port] [hci_index]\n", argv[0]);
            fprintf(stderr, "       %s --listen [port] [bind_ipv4] [hci_index]\n", argv[0]);
            return 1;
        }
        host = argv[1];
        if ((argc > 2 && parse_uint(argv[2], 65535, &parsed_port) < 0) ||
            parsed_port == 0 || (argc > 3 && parse_uint(argv[3], 65535, &parsed_dev_id) < 0)) {
            fprintf(stderr, "Invalid port or HCI index\n");
            return 1;
        }
    }
    int port = (int)parsed_port;
    uint16_t dev_id = (uint16_t)parsed_dev_id;

    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_port   = htons((uint16_t)port);
    if (!listen_mode && inet_pton(AF_INET, host, &sa.sin_addr) != 1) {
        fprintf(stderr, "Invalid IPv4 address: %s\n", host);
        return 1;
    }

    int listener = -1;
    if (listen_mode) {
        if (inet_pton(AF_INET, bind_ip, &sa.sin_addr) != 1) {
            fprintf(stderr, "Invalid bind IPv4 address: %s\n", bind_ip);
            return 1;
        }
        listener = socket(AF_INET, SOCK_STREAM, 0);
        if (listener < 0) { perror("socket"); return 1; }
        int reuse = 1;
        setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
        if (bind(listener, (struct sockaddr*)&sa, sizeof(sa)) < 0 || listen(listener, 1) < 0) {
            perror("bind/listen");
            close(listener);
            return 1;
        }
        fprintf(stderr, "Listening on %s:%lu for a host bridge\n", bind_ip, parsed_port);
    }

    while (1) {
        int sock;
        int one = 1;
        if (listen_mode) {
            struct sockaddr_in peer = {0};
            socklen_t peer_len = sizeof(peer);
            sock = accept(listener, (struct sockaddr*)&peer, &peer_len);
            if (sock < 0) {
                if (errno == EINTR) continue;
                perror("accept");
                sleep(1);
                continue;
            }
            char peer_ip[INET_ADDRSTRLEN] = "unknown";
            inet_ntop(AF_INET, &peer.sin_addr, peer_ip, sizeof(peer_ip));
            fprintf(stderr, "Peer connected from %s:%u\n", peer_ip, ntohs(peer.sin_port));
            if (consume_optional_mac_preface(sock) < 0) {
                close(sock);
                continue;
            }
        } else {
            sock = socket(AF_INET, SOCK_STREAM, 0);
            if (sock < 0) {
                perror("socket");
                return 1;
            }
            setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
            if (connect(sock, (struct sockaddr*)&sa, sizeof(sa)) < 0) {
                fprintf(stderr, "[-] Connect to %s:%d failed (%s); retrying in 2s...\n",
                        host, port, strerror(errno));
                close(sock);
                sleep(2);
                continue;
            }
        }
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        int hci_fd = open_hci_user(dev_id);
        if (hci_fd < 0) {
            close(sock);
            sleep(2);
            continue;
        }

        if (listen_mode)
            printf("[+] Forwarding hci%u <-> accepted host bridge\n", dev_id);
        else
            printf("[+] Forwarding hci%u <-> %s:%d\n", dev_id, host, port);

        struct pollfd pfds[2] = {
            { .fd = hci_fd, .events = POLLIN },
            { .fd = sock,   .events = POLLIN },
        };

        uint8_t buf[H4_MAX_FRAME];
        while (poll(pfds, 2, -1) > 0) {
            // 1. Physical Bluetooth radio -> Remote Linux client
            if (pfds[0].revents & POLLIN) {
                ssize_t n = read(hci_fd, buf, sizeof(buf));
                if (n <= 0 || write_all(sock, buf, (size_t)n) < 0) break;
            }

            // 2. Remote Linux client -> Physical Bluetooth radio (1 complete H4 frame per write)
            if (pfds[1].revents & POLLIN) {
                uint8_t ptype = 0;
                if (read_exact(sock, &ptype, 1) < 0) break;
                buf[0] = ptype;

                size_t total = 0;
                if (ptype == 0x01) { // HCI Command: [0x01][op_lo][op_hi][plen][payload]
                    if (read_exact(sock, buf + 1, 3) < 0) break;
                    uint8_t len = buf[3];
                    if (len > 0 && read_exact(sock, buf + 4, len) < 0) break;
                    total = 4 + (size_t)len;
                } else if (ptype == 0x02) { // HCI ACL: [0x02][hdl_lo][hdl_hi][len_lo][len_hi][payload]
                    if (read_exact(sock, buf + 1, 4) < 0) break;
                    uint16_t len = (uint16_t)(buf[3] | (buf[4] << 8));
                    if (5 + (size_t)len > sizeof(buf)) break;
                    if (len > 0 && read_exact(sock, buf + 5, len) < 0) break;
                    total = 5 + (size_t)len;
                } else if (ptype == 0x03) { // HCI SCO: [0x03][hdl_lo][hdl_hi][plen][payload]
                    if (read_exact(sock, buf + 1, 3) < 0) break;
                    uint8_t len = buf[3];
                    if (len > 0 && read_exact(sock, buf + 4, len) < 0) break;
                    total = 4 + (size_t)len;
                } else if (ptype == 0x05) { // HCI ISO: [0x05][handle/flags][len:14][payload]
                    if (read_exact(sock, buf + 1, 4) < 0) break;
                    uint16_t len = (uint16_t)(buf[3] | ((buf[4] & 0x3F) << 8));
                    total = 5 + (size_t)len;
                    if (total > sizeof(buf) ||
                        (len > 0 && read_exact(sock, buf + 5, len) < 0)) break;
                } else {
                    fprintf(stderr, "[-] Invalid H4 packet type from client: 0x%02x\n", ptype);
                    break;
                }

                if (write(hci_fd, buf, total) != (ssize_t)total) {
                    perror("write(hci_fd)");
                    break;
                }
            }

            if ((pfds[0].revents | pfds[1].revents) & (POLLERR | POLLHUP)) break;
        }

        printf("[-] Disconnected; releasing hci%u\n", dev_id);
        close(hci_fd);
        close(sock);
        if (!listen_mode) sleep(2);
    }
}
