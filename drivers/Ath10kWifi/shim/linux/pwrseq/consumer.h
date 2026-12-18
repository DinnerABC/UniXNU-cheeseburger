#ifndef _ATH10K_SHIM_PWRSEQ_H
#define _ATH10K_SHIM_PWRSEQ_H
#include <linux/err.h>
struct pwrseq_desc;
static inline struct pwrseq_desc *devm_pwrseq_get(struct device *dev, const char *target) {
    (void)dev; (void)target; return ERR_PTR(-EPROBE_DEFER);
}
static inline int pwrseq_power_on(struct pwrseq_desc *desc) { (void)desc; return 0; }
static inline int pwrseq_power_off(struct pwrseq_desc *desc) { (void)desc; return 0; }
#endif
