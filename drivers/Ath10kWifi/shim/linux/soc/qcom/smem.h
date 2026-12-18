#ifndef _ATH10K_SHIM_QCOM_SMEM_H
#define _ATH10K_SHIM_QCOM_SMEM_H
#include <linux/types.h>
#include <linux/err.h>
#define QCOM_SMEM_HOST_ANY 0xffffffff
static inline void *qcom_smem_get(unsigned host, unsigned item, size_t *size) {
    (void)host; (void)item; (void)size; return ERR_PTR(-ENOENT);
}
#endif
