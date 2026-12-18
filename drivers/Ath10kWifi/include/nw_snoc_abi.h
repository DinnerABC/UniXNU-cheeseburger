#ifndef NW_SNOC_ABI_H
#define NW_SNOC_ABI_H

#include <stdint.h>
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

struct nw_snoc_vmperm {
    int vmid;
    int perm;
};

struct nw_snoc_ops {
    uint64_t mmio_pa;
    void *mmio_va;
    size_t mmio_len;
    int ce_irq_base;
    int ce_irq_count;
    int (*scm_assign_mem)(uint64_t mem_addr, size_t mem_sz, uint64_t *srcvm,
                          const struct nw_snoc_vmperm *newvm, unsigned int dest_cnt);
    int (*glink_tx)(void *ctx, const void *pkt, size_t len);
    void (*glink_poll)(void *ctx);
    void *glink_ctx;
};

void nw_snoc_configure(const struct nw_snoc_ops *ops);
void nw_qrtr_glink_rx(const void *pkt, size_t len);
extern uint32_t nw_qrtr_diag[8];

#ifdef __cplusplus
}
#endif

#endif
