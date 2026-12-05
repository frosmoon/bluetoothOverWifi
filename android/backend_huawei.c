#include "bt_backend.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    int fd;
    int delegated_to_vendor;
} huawei_ctx_t;

static huawei_ctx_t g_hw = { .fd = -1, .delegated_to_vendor = 0 };

static int hw_open(void *ctx, int *fds, int max_fds) {
    huawei_ctx_t *h = ctx;
    (void)max_fds;

    /* Hi1102 kernel driver (hisi_bfgx) relies on userspace 'octty' daemon to load BT firmware */
    system("start octty 2>/dev/null; start himcu 2>/dev/null");
    usleep(100000);

    /* Primary Kirin 650 / Hi1102 HCI H4 character device */
    const char *devs[] = { "/dev/hwbt", "/dev/ttyAMA4", NULL };
    for (int i = 0; devs[i] && h->fd < 0; i++) {
        h->fd = open(devs[i], O_RDWR | O_NOCTTY);
        if (h->fd >= 0) {
            printf("[huawei] opened %s (fd=%d)\n", devs[i], h->fd);
        } else {
            fprintf(stderr, "[huawei] open(%s) failed: %s\n", devs[i], strerror(errno));
        }
    }

    if (h->fd >= 0) {
        /* Give Hi1102 BCPU firmware download up to 300ms to settle after open() */
        usleep(300000);
        fds[0] = h->fd;
        return 1;
    }

    /* Fallback for non-Hi1102 P9 Lite variants (e.g., Qualcomm/Broadcom): use libbt-vendor.so */
    fprintf(stderr, "[huawei] /dev/hwbt unavailable, falling back to libbt-vendor\n");
    int n = backend_libbt_vendor.open(backend_libbt_vendor.ctx, fds, max_fds);
    if (n > 0) h->delegated_to_vendor = 1;
    return n;
}

static int hw_write_h4(void *ctx, const uint8_t *buf, size_t len) {
    huawei_ctx_t *h = ctx;
    if (h->delegated_to_vendor) {
        return backend_libbt_vendor.write_h4(backend_libbt_vendor.ctx, buf, len);
    }
    return (int)write(h->fd, buf, len);
}

static int hw_read_h4(void *ctx, int fd_idx, uint8_t *buf, size_t max_len) {
    huawei_ctx_t *h = ctx;
    if (h->delegated_to_vendor) {
        return backend_libbt_vendor.read_h4(backend_libbt_vendor.ctx, fd_idx, buf, max_len);
    }
    (void)fd_idx;
    return (int)read(h->fd, buf, max_len);
}

static void hw_close(void *ctx) {
    huawei_ctx_t *h = ctx;
    if (h->delegated_to_vendor) {
        backend_libbt_vendor.close(backend_libbt_vendor.ctx);
        h->delegated_to_vendor = 0;
        return;
    }
    if (h->fd >= 0) {
        close(h->fd);
        h->fd = -1;
    }
}

bt_backend_t backend_huawei = {
    .name = "huawei-hi1102",
    .open = hw_open,
    .write_h4 = hw_write_h4,
    .read_h4 = hw_read_h4,
    .close = hw_close,
    .ctx = &g_hw,
};
