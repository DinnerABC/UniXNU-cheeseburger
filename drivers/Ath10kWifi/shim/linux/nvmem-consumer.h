#ifndef _ATH10K_SHIM_NVMEM_H
#define _ATH10K_SHIM_NVMEM_H
#include <linux/err.h>
struct device;
struct nvmem_cell;
static inline int nvmem_cell_read_variable_le_u32(struct device *dev, const char *cell_id, u32 *val) {
    (void)dev; (void)cell_id; (void)val; return -ENOENT;
}
static inline struct nvmem_cell *devm_nvmem_cell_get(struct device *dev, const char *id) {
    (void)dev; (void)id; return ERR_PTR(-ENOENT);
}
static inline struct nvmem_cell *nvmem_cell_get(struct device *dev, const char *id) { (void)dev; (void)id; return ERR_PTR(-ENOENT); }
static inline void nvmem_cell_put(struct nvmem_cell *cell) { (void)cell; }
static inline void *nvmem_cell_read(struct nvmem_cell *cell, size_t *len) { (void)cell; (void)len; return ERR_PTR(-ENOENT); }
#endif
