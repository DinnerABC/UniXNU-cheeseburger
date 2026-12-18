#ifndef _ATH10K_SHIM_CLK_H
#define _ATH10K_SHIM_CLK_H
#include <linux/device.h>
struct clk;
struct clk_bulk_data {
    const char *id;
    struct clk *clk;
};
static inline struct clk *devm_clk_get_optional(struct device *dev, const char *id) { (void)dev; (void)id; return NULL; }
static inline int devm_clk_bulk_get_optional(struct device *dev, int num, struct clk_bulk_data *c) { (void)dev; (void)num; (void)c; return 0; }
static inline int clk_bulk_prepare_enable(int num, struct clk_bulk_data *c) { (void)num; (void)c; return 0; }
static inline void clk_bulk_disable_unprepare(int num, struct clk_bulk_data *c) { (void)num; (void)c; }
static inline int clk_prepare_enable(struct clk *c) { (void)c; return 0; }
static inline void clk_disable_unprepare(struct clk *c) { (void)c; }
#endif
