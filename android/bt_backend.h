#ifndef BT_BACKEND_H
#define BT_BACKEND_H

#include <stddef.h>
#include <stdint.h>

#define BT_BACKEND_ABI_VERSION 2
#define BT_EXPORT __attribute__((visibility("default")))

typedef struct {
    int abi_version;
    const char *name;
    int (*open)(void *ctx, int *fds, int max_fds);
    int (*set_bdaddr)(void *ctx, const uint8_t bdaddr[6]);
    int (*write_h4)(void *ctx, const uint8_t *buf, size_t len);
    int (*read_h4)(void *ctx, int fd_idx, uint8_t *buf, size_t max_len);
    int (*pending_h4)(void *ctx, int fd_idx); /* optional: returns >0 if buffered frames remain */
    void (*close)(void *ctx);
    void *ctx;
} bt_backend_t;

/* Every plugin exports this symbol */
typedef bt_backend_t *(*bt_backend_entry_fn)(void);

#endif