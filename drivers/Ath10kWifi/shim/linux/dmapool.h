#ifndef _ATH10K_SHIM_DMAPOOL_H
#define _ATH10K_SHIM_DMAPOOL_H
#include <linux/dma-mapping.h>
struct dma_pool {
    struct device *dev;
    size_t size;
    size_t align;
};
static inline struct dma_pool *dma_pool_create(const char *name, struct device *dev,
                                               size_t size, size_t align, size_t allocation) {
    (void)name; (void)allocation;
    struct dma_pool *p = (struct dma_pool *)kzalloc(sizeof(*p), GFP_KERNEL);
    if (!p) return NULL;
    p->dev = dev; p->size = size; p->align = align;
    return p;
}
static inline void dma_pool_destroy(struct dma_pool *pool) { kfree(pool); }
static inline void *dma_pool_alloc(struct dma_pool *pool, gfp_t gfp, dma_addr_t *handle) {
    return dma_alloc_coherent(pool->dev, pool->size, handle, gfp);
}
static inline void *dma_pool_zalloc(struct dma_pool *pool, gfp_t gfp, dma_addr_t *handle) {
    return dma_alloc_coherent(pool->dev, pool->size, handle, gfp);
}
static inline void dma_pool_free(struct dma_pool *pool, void *vaddr, dma_addr_t addr) {
    dma_free_coherent(pool->dev, pool->size, vaddr, addr);
}
#endif
