#ifndef BT_BACKEND_H
#define BT_BACKEND_H

#include <stddef.h>
#include <stdint.h>

typedef struct bt_backend {
    const char *name;
    /* Opens radio, uploads firmware if needed, and fills fds[] (returns fd count, or < 0 on error) */
    int (*open)(void *ctx, int *fds, int max_fds);
    /* Sends one complete H4 packet (buf[0] = H4 type: 0x01 CMD, 0x02 ACL, 0x03 SCO, 0x04 EVT) */
    int (*write_h4)(void *ctx, const uint8_t *buf, size_t len);
    /* Reads next H4 packet from fd_idx into buf (returns bytes read, or <= 0 on error) */
    int (*read_h4)(void *ctx, int fd_idx, uint8_t *buf, size_t max_len);
    void (*close)(void *ctx);
    void *ctx;
} bt_backend_t;

extern bt_backend_t backend_libbt_vendor;
extern bt_backend_t backend_chardev;

// Devices
extern bt_backend_t backend_huawei;
#endif
