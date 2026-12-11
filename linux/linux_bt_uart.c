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
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>

#define N_HCI 15
#define HCIUARTSETPROTO _IOW('U', 200, int)
#define HCI_UART_H4 0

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
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

static int send_all(int sock, const uint8_t* buf, size_t len) {
    size_t off = 0;
    while (off < len) {
        ssize_t n = send(sock, buf + off, len - off, MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        off += (size_t)n;
    }
    return 0;
}

int main(int argc, char** argv) {
    int port = 9000;
    int connect_mode = 0;
    const char* peer_ip = NULL;
    const char* bind_ip = "0.0.0.0";
    if (argc >= 2 && strcmp(argv[1], "--connect") == 0) {
        if (argc < 3 || argc > 4) {
            fprintf(stderr, "Usage: %s --connect peer_ipv4 [port]\n", argv[0]);
            return 1;
        }
        connect_mode = 1;
        peer_ip = argv[2];
        if (argc == 4 && parse_port(argv[3], &port) < 0) {
            fprintf(stderr, "Invalid port: %s\n", argv[3]);
            return 1;
        }
    } else if (argc >= 2 && strcmp(argv[1], "--listen") == 0) {
        if (argc > 4 || (argc > 2 && parse_port(argv[2], &port) < 0)) {
            fprintf(stderr, "Usage: %s --listen [port] [bind_ipv4]\n", argv[0]);
            return 1;
        }
        if (argc > 3) bind_ip = argv[3];
    } else {
        if (argc > 3 || (argc > 1 && parse_port(argv[1], &port) < 0)) {
            fprintf(stderr, "Usage: %s [port] [bind_ipv4] (port must be 1-65535)\n", argv[0]);
            return 1;
        }
        if (argc > 2) bind_ip = argv[2];
    }

    int srv = -1;
    int one = 1;
    struct sockaddr_in sa = {0};
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    if (connect_mode) {
        if (inet_pton(AF_INET, peer_ip, &sa.sin_addr) != 1) {
            fprintf(stderr, "Invalid peer IPv4 address: %s\n", peer_ip);
            return 1;
        }
    } else {
        if (inet_pton(AF_INET, bind_ip, &sa.sin_addr) != 1) {
            fprintf(stderr, "Invalid bind IPv4 address: %s\n", bind_ip);
            return 1;
        }
        srv = socket(AF_INET, SOCK_STREAM, 0);
        if (srv < 0) { perror("socket"); return 1; }
        setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
        if (bind(srv, (struct sockaddr*)&sa, sizeof(sa)) < 0) { perror("bind"); return 1; }
        if (listen(srv, 1) < 0) { perror("listen"); return 1; }
    }
    int sock;
    if (connect_mode) {
        sock = socket(AF_INET, SOCK_STREAM, 0);
        if (sock < 0) { perror("socket"); return 1; }
        if (connect(sock, (struct sockaddr*)&sa, sizeof(sa)) < 0) {
            perror("connect"); close(sock); return 1;
        }
        printf("Connected to peer %s:%d\n", peer_ip, port);
    } else {
        printf("Listening for peer on %s:%d...\n", bind_ip, port);
        struct sockaddr_in peer;
        socklen_t plen = sizeof(peer);
        sock = accept(srv, (struct sockaddr*)&peer, &plen);
        if (sock < 0) { perror("accept"); return 1; }
    }
    setsockopt(sock, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    int ptmx = posix_openpt(O_RDWR | O_NOCTTY);
    if (ptmx < 0 || grantpt(ptmx) < 0 || unlockpt(ptmx) < 0) {
        perror("posix_openpt");
        return 1;
    }

    const char* pts = ptsname(ptmx);
    int slave = open(pts, O_RDWR | O_NOCTTY);
    if (slave < 0) { perror("open pts"); return 1; }

    struct termios tio;
    tcgetattr(slave, &tio);
    cfmakeraw(&tio);
    tcsetattr(slave, TCSANOW, &tio);

    int ldisc = N_HCI;
    if (ioctl(slave, TIOCSETD, &ldisc) < 0) {
        perror("TIOCSETD N_HCI (run: sudo modprobe hci_uart)");
        return 1;
    }
    if (ioctl(slave, HCIUARTSETPROTO, HCI_UART_H4) < 0) {
        perror("HCIUARTSETPROTO");
        return 1;
    }
    printf("Registered real Bus: UART HCI adapter via %s\n", pts);

    struct pollfd pfds[2] = {
        { .fd = ptmx, .events = POLLIN },
        { .fd = sock, .events = POLLIN },
    };

    uint8_t buf[4096];
    while (poll(pfds, 2, -1) > 0) {
        if (pfds[0].revents & POLLIN) {
            ssize_t n = read(ptmx, buf, sizeof(buf));
            if (n <= 0 || send_all(sock, buf, (size_t)n) < 0) break;
        }
        if (pfds[1].revents & POLLIN) {
            ssize_t n = read(sock, buf, sizeof(buf));
            if (n <= 0 || write_all(ptmx, buf, (size_t)n) < 0) break;
        }
        if ((pfds[0].revents | pfds[1].revents) & (POLLERR | POLLHUP)) break;
    }

    printf("Disconnected\n");
    close(slave);
    close(ptmx);
    close(sock);
    close(srv);
    return 0;
}
