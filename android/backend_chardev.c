#include "bt_backend.h"
#include <fcntl.h>
#include <unistd.h>

static int g_chardev_fd = -1;

static int cd_open(void *ctx, int *fds, int max_fds) {
    (void)ctx;
    if (max_fds < 1) return -1;
    const char *devs[] = {"/dev/stpbt", "/dev/hci_smd", "/dev/ttyBT0", NULL};
    for (int i = 0; devs[i] && g_chardev_fd < 0; i++) {
        g_chardev_fd = open(devs[i], O_RDWR | O_NOCTTY);
    }
    if (g_chardev_fd < 0) return -1;
    fds[0] = g_chardev_fd;
    return 1;
}

static int cd_write(void *ctx, const uint8_t *b, size_t l) {
    (void)ctx;
    return (int)write(g_chardev_fd, b, l);
}

static int cd_read(void *ctx, int idx, uint8_t *b, size_t m) {
    (void)ctx; (void)idx;
    return (int)read(g_chardev_fd, b, m);
}

static void cd_close(void *ctx) {
    (void)ctx;
    if (g_chardev_fd >= 0) {
        close(g_chardev_fd);
        g_chardev_fd = -1;
    }
}

static bt_backend_t backend_chardev = {
    .abi_version = BT_BACKEND_ABI_VERSION,
    .name = "chardev",
    .open = cd_open,
    .write_h4 = cd_write,
    .read_h4 = cd_read,
    .close = cd_close,
    .ctx = NULL,
};

BT_EXPORT bt_backend_t *bt_backend_entry(void) {
    return &backend_chardev;
}
