#ifndef _ATH10K_SHIM_PROPERTY_H
#define _ATH10K_SHIM_PROPERTY_H
#include <linux/device.h>
const void *nw_snoc_get_match_data(const struct device *dev);
#undef device_get_match_data
#define device_get_match_data(dev) nw_snoc_get_match_data(dev)
#ifndef device_property_read_bool
static inline bool device_property_read_bool(const struct device *dev, const char *propname) {
    (void)dev; (void)propname; return false;
}
#endif
#ifndef device_property_read_u8_array
static inline int device_property_read_u8_array(const struct device *dev, const char *propname, u8 *val, size_t nval) {
    (void)dev; (void)propname; (void)val; (void)nval; return -ENOENT;
}
#endif
#ifndef device_get_mac_address
static inline int device_get_mac_address(struct device *dev, char *addr) {
    (void)dev; (void)addr; return -ENOENT;
}
#endif
#endif
