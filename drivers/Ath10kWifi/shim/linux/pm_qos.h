#ifndef _ATH10K_SHIM_PM_QOS_H
#define _ATH10K_SHIM_PM_QOS_H
#include <linux/types.h>
struct pm_qos_request { int dummy; };
#define PM_QOS_DEFAULT_VALUE (-1)
static inline void cpu_latency_qos_add_request(struct pm_qos_request *req, s32 value) { (void)req; (void)value; }
static inline void cpu_latency_qos_update_request(struct pm_qos_request *req, s32 value) { (void)req; (void)value; }
static inline void cpu_latency_qos_remove_request(struct pm_qos_request *req) { (void)req; }
#endif
