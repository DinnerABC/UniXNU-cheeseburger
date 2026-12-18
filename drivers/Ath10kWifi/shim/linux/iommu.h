#ifndef _ATH10K_SHIM_IOMMU_H
#define _ATH10K_SHIM_IOMMU_H
#include <linux/device.h>
#include <linux/err.h>
struct iommu_domain { unsigned type; };
#define IOMMU_DOMAIN_UNMANAGED 2
#define IOMMU_DOMAIN_DMA 3
#define IOMMU_DOMAIN_IDENTITY 1
#define IOMMU_READ (1 << 0)
#define IOMMU_WRITE (1 << 1)
static inline struct iommu_domain *iommu_get_domain_for_dev(struct device *dev) { (void)dev; return NULL; }
static inline struct iommu_domain *iommu_paging_domain_alloc(struct device *dev) { (void)dev; return ERR_PTR(-ENODEV); }
static inline int iommu_attach_device(struct iommu_domain *d, struct device *dev) { (void)d; (void)dev; return -ENODEV; }
static inline void iommu_detach_device(struct iommu_domain *d, struct device *dev) { (void)d; (void)dev; }
static inline void iommu_domain_free(struct iommu_domain *d) { (void)d; }
static inline int iommu_map(struct iommu_domain *d, unsigned long iova, phys_addr_t paddr, size_t size, int prot, gfp_t gfp) {
    (void)d; (void)iova; (void)paddr; (void)size; (void)prot; (void)gfp; return 0;
}
static inline size_t iommu_unmap(struct iommu_domain *d, unsigned long iova, size_t size) {
    (void)d; (void)iova; return size;
}
#endif
