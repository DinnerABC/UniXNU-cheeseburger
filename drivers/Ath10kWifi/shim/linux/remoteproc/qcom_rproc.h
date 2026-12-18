#ifndef _ATH10K_SHIM_QCOM_RPROC_H
#define _ATH10K_SHIM_QCOM_RPROC_H
#include <linux/notifier.h>
enum qcom_ssr_notify_type {
    QCOM_SSR_BEFORE_POWERUP,
    QCOM_SSR_AFTER_POWERUP,
    QCOM_SSR_BEFORE_SHUTDOWN,
    QCOM_SSR_AFTER_SHUTDOWN,
};
struct qcom_ssr_notify_data {
    const char *name;
    bool crashed;
};
static inline void *qcom_register_ssr_notifier(const char *name, struct notifier_block *nb) {
    (void)name; (void)nb; return (void *)1;
}
static inline int qcom_unregister_ssr_notifier(void *notify, struct notifier_block *nb) {
    (void)notify; (void)nb; return 0;
}
#endif
