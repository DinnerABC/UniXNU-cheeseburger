#ifndef _ATH10K_SHIM_KFIFO_H
#define _ATH10K_SHIM_KFIFO_H
#include <linux/types.h>
#include <linux/slab.h>
#define DECLARE_KFIFO_PTR(fifo, type) struct { type *data; unsigned int in, out, mask; } fifo
#define kfifo_alloc(fifo, size, gfp) ({ \
    unsigned int __sz = (size); \
    if (__sz & (__sz - 1)) { unsigned int __p = 1; while (__p < __sz) __p <<= 1; __sz = __p; } \
    (fifo)->data = kcalloc(__sz, sizeof(*(fifo)->data), (gfp)); \
    (fifo)->in = (fifo)->out = 0; \
    (fifo)->mask = (fifo)->data ? (__sz - 1) : 0; \
    (fifo)->data ? 0 : -ENOMEM; \
})
#define kfifo_free(fifo) do { kfree((fifo)->data); (fifo)->data = NULL; (fifo)->in = (fifo)->out = (fifo)->mask = 0; } while (0)
#define kfifo_initialized(fifo) ((fifo)->data != NULL)
#define kfifo_reset(fifo) do { (fifo)->in = (fifo)->out = 0; } while (0)
#define kfifo_len(fifo) ((fifo)->in - (fifo)->out)
#define kfifo_size(fifo) ((fifo)->data ? ((fifo)->mask + 1) : 0)
#define kfifo_avail(fifo) (kfifo_size(fifo) - kfifo_len(fifo))
#define kfifo_is_empty(fifo) ((fifo)->in == (fifo)->out)
#define kfifo_is_full(fifo) (kfifo_len(fifo) > (fifo)->mask)
#define kfifo_put(fifo, val) ({ \
    unsigned int __ret = !kfifo_is_full(fifo); \
    if (__ret) { (fifo)->data[(fifo)->in & (fifo)->mask] = (val); (fifo)->in++; } \
    __ret; \
})
#define kfifo_get(fifo, val) ({ \
    unsigned int __ret = !kfifo_is_empty(fifo); \
    if (__ret) { *(val) = (fifo)->data[(fifo)->out & (fifo)->mask]; (fifo)->out++; } \
    __ret; \
})
#endif
