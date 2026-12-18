#ifndef _ATH10K_SHIM_QCOM_SCM_H
#define _ATH10K_SHIM_QCOM_SCM_H
#include <linux/types.h>
#define QCOM_SCM_VMID_HLOS 0x3
#define QCOM_SCM_VMID_MSS_MSA 0xF
#define QCOM_SCM_VMID_WLAN 0x18
#define QCOM_SCM_VMID_WLAN_CE 0x19
#define QCOM_SCM_PERM_READ 0x4
#define QCOM_SCM_PERM_WRITE 0x2
#define QCOM_SCM_PERM_RW (QCOM_SCM_PERM_READ | QCOM_SCM_PERM_WRITE)
struct qcom_scm_vmperm {
    int vmid;
    int perm;
};
int nw_snoc_scm_assign_mem(phys_addr_t mem_addr, size_t mem_sz, u64 *srcvm,
                           const struct qcom_scm_vmperm *newvm, unsigned int dest_cnt);
static inline int qcom_scm_assign_mem(phys_addr_t mem_addr, size_t mem_sz, u64 *srcvm,
                                      const struct qcom_scm_vmperm *newvm, unsigned int dest_cnt) {
    return nw_snoc_scm_assign_mem(mem_addr, mem_sz, srcvm, newvm, dest_cnt);
}
#endif
