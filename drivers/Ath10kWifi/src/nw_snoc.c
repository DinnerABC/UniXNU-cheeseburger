#include "lx_pci.h"
#include "lx_plat.h"
#include "ath10k_compat.h"
#include "nw_snoc_abi.h"
#include <linux/firmware/qcom/qcom_scm.h>
#include <net/cfg80211.h>
#include "ath.h"
#include "regd.h"

extern int nw_ath10k_snoc_probe(struct platform_device *pdev);
extern void nw_ath10k_snoc_remove(struct platform_device *pdev);
extern const void *nw_ath10k_wcn3990_drv_data(void);

static struct nw_snoc_ops g_snoc_ops;
static struct platform_device g_snoc_pdev;
static struct resource g_snoc_mem_res;
static struct platform_device g_snoc_msa_pdev;
static int g_snoc_probed;

void nw_snoc_configure(const struct nw_snoc_ops *ops) {
    if (ops)
        g_snoc_ops = *ops;
    else
        memset(&g_snoc_ops, 0, sizeof(g_snoc_ops));
}

const struct nw_snoc_ops *nw_snoc_get_ops(void) {
    return &g_snoc_ops;
}

struct resource *nw_snoc_get_resource_byname(struct platform_device *pdev,
                                             unsigned int type, const char *name) {
    (void)pdev;
    if (type == IORESOURCE_MEM && name && strcmp(name, "membase") == 0) {
        g_snoc_mem_res.start = (resource_size_t)g_snoc_ops.mmio_pa;
        g_snoc_mem_res.end = (resource_size_t)(g_snoc_ops.mmio_pa + g_snoc_ops.mmio_len - 1);
        return &g_snoc_mem_res;
    }
    return NULL;
}

void __iomem *nw_snoc_devm_ioremap(struct device *dev, resource_size_t offset,
                                   resource_size_t size) {
    (void)dev;
    if (g_snoc_ops.mmio_va &&
        offset >= g_snoc_ops.mmio_pa &&
        offset + size <= g_snoc_ops.mmio_pa + g_snoc_ops.mmio_len) {
        return (u8 *)g_snoc_ops.mmio_va + (offset - g_snoc_ops.mmio_pa);
    }
    return NULL;
}

int nw_snoc_platform_get_irq(struct platform_device *pdev, unsigned int num) {
    (void)pdev;
    if ((int)num >= g_snoc_ops.ce_irq_count)
        return -ENXIO;
    return g_snoc_ops.ce_irq_base + (int)num;
}

int nw_snoc_platform_get_irq_byname(struct platform_device *pdev, const char *name) {
    (void)pdev;
    (void)name;
    return -ENXIO;
}

const void *nw_snoc_get_match_data(const struct device *dev) {
    (void)dev;
    return nw_ath10k_wcn3990_drv_data();
}

int nw_snoc_scm_assign_mem(phys_addr_t mem_addr, size_t mem_sz, u64 *srcvm,
                           const struct qcom_scm_vmperm *newvm, unsigned int dest_cnt) {
    if (!g_snoc_ops.scm_assign_mem) {
        lx_log(3, "snoc: scm_assign_mem callback not configured");
        return -ENODEV;
    }
    struct nw_snoc_vmperm tmp[4];
    if (dest_cnt > 4)
        return -EINVAL;
    for (unsigned int i = 0; i < dest_cnt; i++) {
        tmp[i].vmid = newvm[i].vmid;
        tmp[i].perm = newvm[i].perm;
    }
    return g_snoc_ops.scm_assign_mem((uint64_t)mem_addr, mem_sz, srcvm, tmp, dest_cnt);
}

struct platform_device *nw_snoc_platform_device_register_full(const struct platform_device_info *pdevinfo) {
    memset(&g_snoc_msa_pdev, 0, sizeof(g_snoc_msa_pdev));
    if (pdevinfo) {
        g_snoc_msa_pdev.dev.parent = pdevinfo->parent;
    }
    return &g_snoc_msa_pdev;
}

int nw_snoc_start_probe(void) {
    memset(&g_snoc_pdev, 0, sizeof(g_snoc_pdev));
    int r = nw_ath10k_snoc_probe(&g_snoc_pdev);
    if (r == 0)
        g_snoc_probed = 1;
    return r;
}

void nw_snoc_stop_remove(void) {
    if (g_snoc_probed) {
        nw_ath10k_snoc_remove(&g_snoc_pdev);
        g_snoc_probed = 0;
    }
}

/* Minimal ath common regulatory stubs (cfg80211 handles world regdomain) */
int ath_regd_init(struct ath_regulatory *reg, struct wiphy *wiphy,
                  void (*reg_notifier)(struct wiphy *wiphy, struct regulatory_request *request)) {
    (void)wiphy;
    if (reg) {
        reg->regpair = NULL;
        (void)reg_notifier;
    }
    return 0;
}

bool ath_is_world_regd(struct ath_regulatory *reg) {
    (void)reg;
    return true;
}

void ath_reg_notifier_apply(struct wiphy *wiphy, struct regulatory_request *request,
                            struct ath_regulatory *reg) {
    (void)wiphy;
    (void)request;
    (void)reg;
}

