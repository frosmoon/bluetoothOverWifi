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

struct sockaddr_hci {
    sa_family_t    hci_family;
    unsigned short hci_dev;
    unsigned short hci_channel;
};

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

static int open_hci_user(uint16_t dev_id) {
    int fd = socket(AF_BLUETOOTH, SOCK_RAW, BTPROTO_HCI);
    if (fd < 0) {
        perror("socket(AF_BLUETOOTH)");
        return -1;
    }

    // Adapter must be DOWN before binding HCI_CHANNEL_USER
    if (ioctl(fd, HCIDEVDOWN, (int)dev_id) < 0 && errno != EALREADY) {
        perror("ioctl(HCIDEVDOWN)");
        close(fd);
        return -1;
    }

    struct sockaddr_hci addr = {0};
    addr.hci_family  = AF_BLUETOOTH;
    addr.hci_dev     = dev_id;
    addr.hci_channel = HCI_CHANNEL_USER;

    if (bind(fd, (struct sockaddr*)&addr, sizeof(addr)) < 0) {
        perror("bind(HCI_CHANNEL_USER)");
        close(fd);
        return -1;
    }

    return fd;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s <client_ip> [port] [hci_index]\n", argv[0]);
        return 1;
    }

    const char* host = argv[1];
    int port         = (argc > 2) ? atoi(argv[2]) : 9000;
    uint16_t dev_id  = (argc > 3) ? (uint16_t)atoi(argv[3]) : 0;

    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_port   = htons((uint16_t)port);
    if (inet_pton(AF_INET, host, &sa.sin_addr) != 1) {
        fprintf(stderr, "Invalid IPv4 address: %s\n", host);
        return 1;
    }

    while (1) {
        int sock = socket(AF_INET, SOCK_STREAM, 0);
        if (sock < 0) {
            perror("socket");
            return 1;
        }
        int one = 1;
        setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

        if (connect(sock, (struct sockaddr*)&sa, sizeof(sa)) < 0) {
            fprintf(stderr, "[-] Connect to %s:%d failed (%s); retrying in 2s...\n",
                    host, port, strerror(errno));
            close(sock);
            sleep(2);
            continue;
        }

        int hci_fd = open_hci_user(dev_id);
        if (hci_fd < 0) {
            close(sock);
            sleep(2);
            continue;
        }

        printf("[+] Forwarding hci%u <-> %s:%d\n", dev_id, host, port);

        struct pollfd pfds[2] = {
            { .fd = hci_fd, .events = POLLIN },
            { .fd = sock,   .events = POLLIN },
        };

        uint8_t buf[4096];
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

        printf("[-] Disconnected; releasing hci%u and reconnecting in 2s...\n", dev_id);
        close(hci_fd);
        close(sock);
        sleep(2);
    }
}
