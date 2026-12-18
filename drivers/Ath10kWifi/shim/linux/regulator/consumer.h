#ifndef _ATH10K_SHIM_REGULATOR_H
#define _ATH10K_SHIM_REGULATOR_H
#include <linux/device.h>
struct regulator;
struct regulator_bulk_data {
    const char *supply;
    struct regulator *consumer;
    int init_load_uA;
};
static inline int devm_regulator_bulk_get(struct device *dev, int num, struct regulator_bulk_data *c) {
    (void)dev; (void)num; (void)c; return 0;
}
static inline int regulator_bulk_enable(int num, struct regulator_bulk_data *c) {
    (void)num; (void)c; return 0;
}
static inline int regulator_bulk_disable(int num, struct regulator_bulk_data *c) {
    (void)num; (void)c; return 0;
}
static inline int regulator_set_voltage(struct regulator *r, int min_uV, int max_uV) {
    (void)r; (void)min_uV; (void)max_uV; return 0;
}
static inline int regulator_set_load(struct regulator *r, int uA) {
    (void)r; (void)uA; return 0;
}
static inline int regulator_enable(struct regulator *r) { (void)r; return 0; }
static inline int regulator_disable(struct regulator *r) { (void)r; return 0; }
#endif
