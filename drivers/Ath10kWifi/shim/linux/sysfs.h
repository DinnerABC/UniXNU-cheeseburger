#ifndef _ATH10K_SHIM_SYSFS_H
#define _ATH10K_SHIM_SYSFS_H
#include <linux/kernel.h>
#ifndef sysfs_emit
#define sysfs_emit(buf, fmt, ...) snprintf((buf), 4096, fmt, ##__VA_ARGS__)
#endif
#endif
