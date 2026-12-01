#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <sys/poll.h>
#include <arpa/inet.h>
#include <bluetooth/bluetooth.h>
#include <bluetooth/hci.h>
#include <bluetooth/hci_lib.h>

#define MAX_PACKET_SIZE 2048

int open_hci_socket() {
    int dd = socket(AF_BLUETOOTH, SOCK_RAW, BTPROTO_HCI);
    if (dd < 0) {
        perror("Failed to open HCI socket");
        return -1;
    }

    struct sockaddr_hci addr;
    memset(&addr, 0, sizeof(addr));
    addr.hci_family = AF_BLUETOOTH;
    addr.hci_dev = 0; // Use first HCI device
    addr.hci_channel = HCI_CHANNEL_USER; // Take exclusive control

    if (bind(dd, (struct sockaddr *)&addr, sizeof(addr)) < 0) {
        perror("Failed to bind HCI socket. Try 'hciconfig hci0 down' first.");
        close(dd);
        return -1;
    }
    return dd;
}

int main(int argc, char **argv) {
    if (argc < 3) {
        printf("Usage: %s <PC_IP> <PORT>\n", argv[0]);
        return 1;
    }

    const char *pc_ip = argv[1];
    int pc_port = atoi(argv[2]);

    int hci_fd = open_hci_socket();
    if (hci_fd < 0) return 1;

    printf("[+] HCI socket opened in User Channel mode.\n");

    while (1) {
        int net_fd = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in server_addr;
        server_addr.sin_family = AF_INET;
        server_addr.sin_port = htons(pc_port);
        inet_pton(AF_INET, pc_ip, &server_addr.sin_addr);

        printf("[*] Connecting to PC at %s:%d...\n", pc_ip, pc_port);
        if (connect(net_fd, (struct sockaddr *)&server_addr, sizeof(server_addr)) < 0) {
            perror("Connect failed");
            close(net_fd);
            sleep(2);
            continue;
        }

        printf("[+] Connected to PC.\n");

        struct pollfd fds[2];
        fds[0].fd = hci_fd;
        fds[0].events = POLLIN;
        fds[1].fd = net_fd;
        fds[1].events = POLLIN;

        uint8_t buffer[MAX_PACKET_SIZE];

        while (1) {
            if (poll(fds, 2, -1) < 0) break;

            if (fds[0].revents & POLLIN) {
                // HCI -> PC
                ssize_t n = read(hci_fd, buffer, sizeof(buffer));
                if (n <= 0) break;
                // VirtualBth expects H4 packets. HCI_CHANNEL_USER already provides them?
                // Actually, for some kernels we might need to prepend the packet type if it's missing.
                // But usually User Channel is raw H4.
                if (send(net_fd, buffer, n, 0) <= 0) break;
            }

            if (fds[1].revents & POLLIN) {
                // PC -> HCI
                ssize_t n = recv(net_fd, buffer, sizeof(buffer), 0);
                if (n <= 0) break;
                if (write(hci_fd, buffer, n) <= 0) break;
            }

            if (fds[1].revents & (POLLERR | POLLHUP)) break;
        }

        printf("[-] Disconnected. Retrying...\n");
        close(net_fd);
        sleep(1);
    }

    close(hci_fd);
    return 0;
}
