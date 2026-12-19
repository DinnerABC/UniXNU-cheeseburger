#ifndef _ATH10K_COMPAT_H
#define _ATH10K_COMPAT_H

#ifndef __nonstring
#define __nonstring
#endif

typedef uint32_t u_int32_t;
typedef phys_addr_t resource_size_t;

#ifndef ENOSR
#define ENOSR 63
#endif
#ifndef ENOMEDIUM
#define ENOMEDIUM 123
#endif
#ifndef ELNRNG
#define ELNRNG 48
#endif
#ifndef DMA_MAPPING_ERROR
#define DMA_MAPPING_ERROR (~(dma_addr_t)0)
#endif
#ifndef IRQF_NO_AUTOEN
#define IRQF_NO_AUTOEN (1u << 18)
#endif
#ifndef UUID_STRING_LEN
#define UUID_STRING_LEN 36
#endif
#ifndef IORESOURCE_MEM
#define IORESOURCE_MEM 0x00000200
#endif
#ifndef MEMREMAP_WT
#define MEMREMAP_WT (1u << 1)
#endif
#ifndef BITS_PER_TYPE
#define BITS_PER_TYPE(type) (sizeof(type) * 8)
#endif
#ifndef round_up
#define round_up(x, y) ((((x) - 1) | ((__typeof__(x))((y) - 1))) + 1)
#endif
#ifndef round_down
#define round_down(x, y) ((x) & ~((__typeof__(x))((y) - 1)))
#endif
#ifndef lockdep_assert_not_held
#define lockdep_assert_not_held(l) do { (void)(l); } while (0)
#endif

static inline void hlist_add_head(struct hlist_node *n, struct hlist_head *h) {
    struct hlist_node *first = h->first;
    n->next = first;
    if (first) first->pprev = &n->next;
    h->first = n;
    n->pprev = &h->first;
}
static inline void hlist_del_init(struct hlist_node *n) {
    if (n->pprev) {
        struct hlist_node *next = n->next;
        struct hlist_node **pprev = n->pprev;
        *pprev = next;
        if (next) next->pprev = pprev;
        n->next = NULL;
        n->pprev = NULL;
    }
}
#ifndef hlist_for_each_entry
#define hlist_for_each_entry(pos, head, member) \
    for (struct hlist_node *__hn = (head)->first; \
         __hn && ((pos) = container_of(__hn, typeof(*(pos)), member), 1); \
         __hn = __hn->next)
#endif
#ifndef hlist_for_each_entry_safe
#define hlist_for_each_entry_safe(pos, n, head, member) \
    for (struct hlist_node *__hn = (head)->first; \
         __hn && ((n) = __hn->next, (pos) = container_of(__hn, typeof(*(pos)), member), 1); \
         __hn = (n))
#endif

#ifndef _STRUCT_TIMESPEC64_DEFINED
#define _STRUCT_TIMESPEC64_DEFINED
struct timespec64 {
    s64 tv_sec;
    long tv_nsec;
};
#endif

#ifndef _STRUCT_GPIO_LED_DEFINED
#define _STRUCT_GPIO_LED_DEFINED
struct gpio_led {
    const char *name;
    const char *default_trigger;
    unsigned gpio;
    unsigned active_low:1;
    unsigned retain_state_suspended:1;
    unsigned panic_indicator:1;
    unsigned default_state:2;
    unsigned retain_state_shutdown:1;
};
struct led_classdev {
    const char *name;
    int brightness;
    int max_brightness;
    int flags;
    void (*brightness_set)(struct led_classdev *led_cdev, int brightness);
    int (*brightness_set_blocking)(struct led_classdev *led_cdev, int brightness);
    const char *default_trigger;
};
#endif

#ifndef ktime_get_boottime_ts64
static inline void ktime_get_boottime_ts64(struct timespec64 *ts) {
    u64 ns = ktime_get_boottime_ns();
    ts->tv_sec = (s64)(ns / 1000000000ull);
    ts->tv_nsec = (long)(ns % 1000000000ull);
}
#endif
#ifndef ktime_get_real_ts64
static inline void ktime_get_real_ts64(struct timespec64 *ts) {
    ktime_get_boottime_ts64(ts);
}
#endif

#undef of_property_read_bool
static inline bool of_property_read_bool(const struct device_node *np, const char *propname) {
    (void)np;
    if (!propname)
        return false;
    if (strcmp(propname, "qcom,snoc-host-cap-8bit-quirk") == 0)
        return true;
    /* MSM8998 WCN3990 firmware never sends QMI_WLFW_MSA_READY_IND_V01; matches mainline msm8998.dtsi */
    if (strcmp(propname, "qcom,no-msa-ready-indicator") == 0)
        return true;
    return false;
}

/* Expand Linux "%pV" (struct va_format *) used by ath10k_info/err/warn/dbg */
static inline void ath10k_compat_dev_log(int level, const char *fmt, ...) {
    char buf[224];
    va_list ap;
    va_start(ap, fmt);
    if (fmt && strcmp(fmt, "%pV") == 0) {
        const struct va_format *vaf = va_arg(ap, const struct va_format *);
        if (vaf && vaf->fmt && vaf->va) {
            va_list cp;
            va_copy(cp, *vaf->va);
            vsnprintf(buf, sizeof(buf), vaf->fmt, cp);
            va_end(cp);
        } else {
            buf[0] = '\0';
        }
    } else if (fmt) {
        vsnprintf(buf, sizeof(buf), fmt, ap);
    } else {
        buf[0] = '\0';
    }
    va_end(ap);
    size_t len = strlen(buf);
    while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
        buf[--len] = '\0';
    if (len > 0)
        lx_log(level, "%s", buf);
}
#undef dev_err
#define dev_err(dev, fmt, ...) do { (void)(dev); ath10k_compat_dev_log(3, fmt, ##__VA_ARGS__); } while (0)
#undef dev_warn
#define dev_warn(dev, fmt, ...) do { (void)(dev); ath10k_compat_dev_log(4, fmt, ##__VA_ARGS__); } while (0)
#undef dev_warn_ratelimited
#define dev_warn_ratelimited(dev, fmt, ...) do { (void)(dev); ath10k_compat_dev_log(4, fmt, ##__VA_ARGS__); } while (0)
#undef dev_info
#define dev_info(dev, fmt, ...) do { (void)(dev); ath10k_compat_dev_log(6, fmt, ##__VA_ARGS__); } while (0)
#undef dev_printk
#define dev_printk(lvl, dev, fmt, ...) do { (void)(lvl); (void)(dev); ath10k_compat_dev_log(7, fmt, ##__VA_ARGS__); } while (0)

static inline int of_property_read_u8(const struct device_node *np, const char *propname, u8 *out) {
    (void)np; (void)propname; (void)out; return -ENOENT;
}
static inline int of_property_read_u8_array(const struct device_node *np, const char *propname, u8 *out_values, size_t sz) {
    (void)np; (void)propname; (void)out_values; (void)sz; return -ENOENT;
}
static inline int of_property_read_string_index(const struct device_node *np, const char *propname, int index, const char **out) {
    (void)np; (void)propname; (void)index; (void)out; return -ENOENT;
}

static inline struct sk_buff *skb_dequeue_tail(struct sk_buff_head *list) {
    struct sk_buff *skb = skb_peek_tail(list);
    if (skb) __skb_unlink(skb, list);
    return skb;
}

static inline size_t strlcat(char *dest, const char *src, size_t count) {
    size_t dsize = strlen(dest);
    size_t len = strlen(src);
    size_t res = dsize + len;
    if (dsize >= count) return res;
    dest += dsize;
    count -= dsize;
    if (len >= count) len = count - 1;
    memcpy(dest, src, len);
    dest[len] = 0;
    return res;
}

static inline void *devm_kzalloc(struct device *dev, size_t size, gfp_t gfp) {
    (void)dev; return kzalloc(size, gfp);
}
static inline void *devm_kcalloc(struct device *dev, size_t n, size_t size, gfp_t gfp) {
    (void)dev; return kcalloc(n, size, gfp);
}
static inline void *devm_kmalloc_array(struct device *dev, size_t n, size_t size, gfp_t gfp) {
    (void)dev; return kcalloc(n, size, gfp);
}

static inline void bitmap_clear(unsigned long *map, unsigned int start, int len) {
    for (int i = 0; i < len; i++) clear_bit(start + i, map);
}

static inline void netif_threaded_enable(struct net_device *dev) { (void)dev; }
static inline bool napi_complete(struct napi_struct *n) { return napi_complete_done(n, 0); }

/* ACPI stubs for mac.c */
#define ACPI_TYPE_INTEGER 1
#define ACPI_TYPE_STRING  2
#define ACPI_TYPE_BUFFER  3
#define ACPI_TYPE_PACKAGE 4
#define ACPI_ALLOCATE_BUFFER ((size_t)-1)
#define AE_OK 0
typedef void *acpi_handle;
typedef char *acpi_string;
typedef int acpi_status;
struct acpi_buffer { size_t length; void *pointer; };
union acpi_object {
    u32 type;
    struct { u32 type; u64 value; } integer;
    struct { u32 type; u32 count; union acpi_object *elements; } package;
    struct { u32 type; u32 length; u8 *pointer; } buffer;
};
#define ACPI_HANDLE(dev) ((acpi_handle)NULL)
#define ACPI_FAILURE(s) ((s) != AE_OK)
static inline acpi_status acpi_get_handle(acpi_handle p, const char *path, acpi_handle *ret) { (void)p; (void)path; (void)ret; return -1; }
static inline acpi_status acpi_evaluate_object(acpi_handle h, const char *p, void *a, struct acpi_buffer *b) { (void)h; (void)p; (void)a; (void)b; return -1; }

/* Platform / SNOC hooks */
struct resource *nw_snoc_get_resource_byname(struct platform_device *pdev, unsigned int type, const char *name);
void __iomem *nw_snoc_devm_ioremap(struct device *dev, resource_size_t offset, resource_size_t size);
int nw_snoc_platform_get_irq(struct platform_device *pdev, unsigned int num);
int nw_snoc_platform_get_irq_byname(struct platform_device *pdev, const char *name);
int nw_snoc_request_irq(unsigned int irq, irq_handler_t h, unsigned long fl, const char *n, void *id);
void nw_snoc_free_irq(unsigned int irq, void *id);
void nw_snoc_enable_irq(unsigned int irq);
void nw_snoc_disable_irq(unsigned int irq);
#undef request_irq
#define request_irq(i, h, f, n, d) nw_snoc_request_irq((i), (h), (f), (n), (d))
#undef free_irq
#define free_irq(i, d) nw_snoc_free_irq((i), (d))
#undef enable_irq
#define enable_irq(i) nw_snoc_enable_irq((i))
#undef disable_irq
#define disable_irq(i) nw_snoc_disable_irq((i))
#undef disable_irq_nosync
#define disable_irq_nosync(i) nw_snoc_disable_irq((i))
static inline struct resource *platform_get_resource_byname(struct platform_device *pdev, unsigned int type, const char *name) {
    return nw_snoc_get_resource_byname(pdev, type, name);
}
static inline void __iomem *devm_ioremap(struct device *dev, resource_size_t offset, resource_size_t size) {
    return nw_snoc_devm_ioremap(dev, offset, size);
}
static inline resource_size_t resource_size(const struct resource *res) {
    return res->end - res->start + 1;
}
#undef platform_get_irq
#define platform_get_irq(pdev, num) nw_snoc_platform_get_irq((pdev), (num))
#undef platform_get_irq_byname
#define platform_get_irq_byname(pdev, name) nw_snoc_platform_get_irq_byname((pdev), (name))

static inline int of_reserved_mem_region_to_resource(const struct device_node *np, unsigned int idx, struct resource *res) {
    (void)np; (void)idx; (void)res; return -ENODEV;
}
static inline void *devm_memremap(struct device *dev, resource_size_t offset, size_t size, unsigned long flags) {
    (void)dev; (void)offset; (void)size; (void)flags; return ERR_PTR(-ENODEV);
}
static inline void *dmam_alloc_coherent(struct device *dev, size_t size, dma_addr_t *dma_handle, gfp_t gfp) {
    return dma_alloc_coherent(dev, size, dma_handle, gfp);
}
struct fwnode_handle { int dummy; };
struct platform_device_info {
    struct device *parent;
    struct fwnode_handle *fwnode;
    bool of_node_reused;
    const char *name;
    int id;
    const struct resource *res;
    unsigned int num_res;
    const void *data;
    size_t size_data;
    u64 dma_mask;
};
static inline void platform_set_drvdata(struct platform_device *pdev, void *data) { dev_set_drvdata(&pdev->dev, data); }
static inline void *platform_get_drvdata(const struct platform_device *pdev) { return dev_get_drvdata(&pdev->dev); }
#define to_platform_device(x) container_of((x), struct platform_device, dev)
struct platform_device *nw_snoc_platform_device_register_full(const struct platform_device_info *pdevinfo);
static inline struct platform_device *platform_device_register_full(const struct platform_device_info *pdevinfo) {
    return nw_snoc_platform_device_register_full(pdevinfo);
}
static inline void platform_device_unregister(struct platform_device *pdev) { (void)pdev; }
static inline int of_dma_configure(struct device *dev, struct device_node *np, bool force_dma) {
    (void)dev; (void)np; (void)force_dma; return 0;
}
static inline struct fwnode_handle *of_fwnode_handle(struct device_node *np) { (void)np; return NULL; }

/* Forward enum for debug.h included from qmi.c before htt.h */
enum ath10k_pkt_rx_err {
    ATH10K_PKT_RX_ERR_FCS = 0,
    ATH10K_PKT_RX_ERR_TKIP,
    ATH10K_PKT_RX_ERR_CRYPT,
    ATH10K_PKT_RX_ERR_PEER_IDX_INVAL,
    ATH10K_PKT_RX_ERR_MAX,
};


static inline int hex_dump_to_buffer(const void *buf, size_t len, int rowsize,
                                     int groupsize, char *linebuf, size_t linebuflen,
                                     bool ascii) {
    (void)rowsize; (void)groupsize; (void)ascii;
    const u8 *b = (const u8 *)buf;
    size_t n = len > 16 ? 16 : len;
    int pos = 0;
    for (size_t i = 0; i < n && (size_t)pos + 4 < linebuflen; i++)
        pos += snprintf(linebuf + pos, linebuflen - (size_t)pos, "%02x ", b[i]);
    if (linebuflen) linebuf[pos < (int)linebuflen ? pos : (int)linebuflen - 1] = 0;
    return pos;
}

#endif
