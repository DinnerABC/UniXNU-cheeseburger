#ifndef _ATH10K_SHIM_HASHTABLE_H
#define _ATH10K_SHIM_HASHTABLE_H
#include <linux/list.h>
#include <linux/log2.h>
#ifndef INIT_HLIST_HEAD
#define INIT_HLIST_HEAD(ptr) ((ptr)->first = NULL)
#endif
static inline u32 ath10k_hash_32(u32 val, unsigned int bits) {
    return (val * 0x61C88647u) >> (32 - bits);
}
static inline u32 ath10k_hash_64(u64 val, unsigned int bits) {
    return (u32)((val * 0x61C8864680B583EBull) >> (64 - bits));
}
#define DECLARE_HASHTABLE(name, bits) struct hlist_head name[1 << (bits)]
#define HASH_SIZE(name) (ARRAY_SIZE(name))
#define HASH_BITS(name) ilog2(HASH_SIZE(name))
static inline void __hash_init(struct hlist_head *ht, unsigned int sz) {
    for (unsigned int i = 0; i < sz; i++) INIT_HLIST_HEAD(&ht[i]);
}
#define hash_init(hashtable) __hash_init(hashtable, HASH_SIZE(hashtable))
#define hash_min(val, bits) (sizeof(val) <= 4 ? ath10k_hash_32((u32)(val), (bits)) : ath10k_hash_64((u64)(val), (bits)))
#define hash_add(hashtable, node, key) hlist_add_head(node, &hashtable[hash_min(key, HASH_BITS(hashtable))])
#define hash_del(node) hlist_del_init(node)
#define hash_for_each_possible(name, obj, member, key) \
    hlist_for_each_entry(obj, &name[hash_min(key, HASH_BITS(name))], member)
#define hash_for_each(name, bkt, obj, member) \
    for ((bkt) = 0, (obj) = NULL; (obj) == NULL && (bkt) < HASH_SIZE(name); (bkt)++) \
        hlist_for_each_entry(obj, &name[bkt], member)
#define hash_for_each_safe(name, bkt, tmp, obj, member) \
    for ((bkt) = 0, (obj) = NULL; (obj) == NULL && (bkt) < HASH_SIZE(name); (bkt)++) \
        hlist_for_each_entry_safe(obj, tmp, &name[bkt], member)
#endif
