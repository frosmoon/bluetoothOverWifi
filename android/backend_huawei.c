#include "bt_backend.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    int fd;
} huawei_ctx_t;

static huawei_ctx_t g_hw = { .fd = -1 };

static int hw_open(void *ctx, int *fds, int max_fds) {
    huawei_ctx_t *h = ctx;
    (void)max_fds;

    system("start octty 2>/dev/null; start himcu 2>/dev/null");
    usleep(100000);

    const char *devs[] = { "/dev/hwbt", "/dev/ttyAMA4", NULL };
    for (int i = 0; devs[i] && h->fd < 0; i++) {
        h->fd = open(devs[i], O_RDWR | O_NOCTTY);
        if (h->fd >= 0) {
            fprintf(stderr, "[huawei] opened %s (fd=%d)\n", devs[i], h->fd);
        } else {
            fprintf(stderr, "[huawei] open(%s) failed: %s\n", devs[i], strerror(errno));
        }
    }

    if (h->fd < 0) return -1;
    usleep(300000);
    fds[0] = h->fd;
    return 1;
}

static int hw_write_h4(void *ctx, const uint8_t *buf, size_t len) {
    huawei_ctx_t *h = ctx;
    return (int)write(h->fd, buf, len);
}

static int hw_read_h4(void *ctx, int fd_idx, uint8_t *buf, size_t max_len) {
    huawei_ctx_t *h = ctx;
    (void)fd_idx;
    return (int)read(h->fd, buf, max_len);
}

static void hw_close(void *ctx) {
    huawei_ctx_t *h = ctx;
    if (h->fd >= 0) {
        close(h->fd);
        h->fd = -1;
    }
}

static bt_backend_t g_backend = {
    .abi_version = BT_BACKEND_ABI_VERSION,
    .name        = "huawei-hi1102",
    .open        = hw_open,
    .write_h4    = hw_write_h4,
    .read_h4     = hw_read_h4,
    .close       = hw_close,
    .ctx         = &g_hw,
};

BT_EXPORT bt_backend_t *bt_backend_entry(void) {
    return &g_backend;
}
