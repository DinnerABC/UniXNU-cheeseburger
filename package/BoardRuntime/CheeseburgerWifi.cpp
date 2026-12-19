// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native MSM8998 WCN3990 SNOC Wi-Fi full bring-up (aligned with upstream UniXNU-sheng):
//   Desktop-first boot gate (wait for UI frames before touching UFS/DMA/Modem)
//   -> PM8998 LDOs (RPM-GLINK) -> ANOC2 SMMU (default HYP bypass)
//   -> MPSS Q6v5 boot + SMEM GLINK (IPCRTR) + in-kernel QRTR rmtfs/tqftpserv/pd-mapper
//   -> WCN3990 MMIO + 12 CE SPIs (default polling) + sub-page WC DMA arena
//   -> Ath10kWifi (QMI/CE/HTC/WMI/HTT/mac80211/cfg80211) -> WifiNet (en0 + Apple80211).
//
// System protections (matching upstream sheng):
//   1. Zero synchronous UFS writes from Wi-Fi/Modem/RMTFS/TQFTP: all logs go to lock-free
//      in-memory rings (native_wifi_text / native_wifi_note) flushed asynchronously by BootLog.
//   2. Desktop-first boot gate: wait until iOS UI renders frames (p20_display_frames >= 2)
//      + settle window before allocating DMA or loading MPSS/WCN3990 firmware.
//   3. CPU fairness & fault isolation: named "wifi" thread, preemption hooks, 2 ms
//      thread_yield_to_preemption() fairness guard, and clean halt/exit on fatal error.
//   4. Zero-VM-impact no-map reserved WC DMA arena (11 MiB pil_slpi + 4 MiB pil_video,
//      <4 GiB, zero inTaskWithPhysicalMask compaction, zero cached/WC physmap alias,
//      256-byte sub-page blocks with 4 KiB alignment for >=4 KiB requests).
//
// Boot-args:
//   cb-wifi=1            enable bring-up (opt-in; safe no-op when unset)
//   cb-wifi-wait-ui=1    strict desktop-first gate: abort if UI frames < 2 (default 1; 0 = fixed delay)
//   cb-wifi-wait-max=240 max seconds to wait for UI frames before aborting (default 240)
//   cb-wifi-settle=5     extra settle seconds after UI frames appear (default 5)
//   cb-wifi-delay=15    fixed delay seconds when cb-wifi-wait-ui=0 (default 15)
//   cb-wifi-max=99      stop after stage N (1..6) for staged bring-up
//   cb-wifi-irq=0       0 = worker-thread CE polling (default), 1 = attach 12 CE SPIs
//   cb-wifi-smmu=0      0 = keep HYP bypass (default), 1 = program ANOC2 SMMU
//   cb-wifi-srv=1       1 = enable in-kernel QRTR rmtfs/tqftpserv/pd-mapper (default)
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <kern/clock.h>
#include <kern/locks.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include "QcomPAS.h"
#include "CheeseburgerModem.h"
#include "CheeseburgerTqftp.h"
#include "CheeseburgerRmtfs.h"
#include "CheeseburgerPdMapper.h"
#include "CheeseburgerWifiBdwlan.h"
#include "nw_abi.h"
#include "nw_control_endpoint.h"
#include "nw_snoc_abi.h"

extern "C" {
volatile uint64_t cb_wifi[64];
char cheeseburger_wifi_row[160];
char cheeseburger_wifi_diag[224];
char cheeseburger_wifi_qrtr[224];
char native_wifi_text[512][112];
volatile uint32_t native_wifi_text_n;
char native_wifi_note[128][112];
volatile uint32_t native_wifi_note_n;

extern volatile uint64_t p20_display_frames __attribute__((weak_import));
extern volatile uint32_t native_legacy_frame_count __attribute__((weak_import));
void cheeseburger_bootlog_step(const char *) __attribute__((weak_import));
IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *) __attribute__((weak_import));
void sheng_wifi_net_start(const uint8_t mac[6]);
void _disable_preemption(void);
void _enable_preemption(void);
void thread_yield_to_preemption(void);
}

namespace {

constexpr uint64_t kRpmMsgBase   = 0x00778000ULL;
constexpr uint32_t kRpmMsgSize   = 0x00007000U;
constexpr uint64_t kApcsIpcBase  = 0x17911000ULL;
constexpr uint32_t kApcsIpcSize  = 0x00001000U;
constexpr uint64_t kAnoc2SmmuPa  = 0x016c0000ULL;
constexpr uint32_t kAnoc2SmmuSz  = 0x00040000U;
constexpr uint64_t kWcnMmioPa    = 0x18800000ULL;
constexpr uint32_t kWcnMmioSz    = 0x00800000U;
constexpr uint64_t kGicdPa       = 0x17a00000ULL;
constexpr uint32_t kGicdSz       = 0x00001000U;
constexpr uint32_t kWcnCeBase    = 0x00240000U;
constexpr uint32_t kWcnCeStride  = 0x00001000U;
constexpr uint32_t kWcnCeHostIeOff  = 0x2cU;
constexpr uint32_t kWcnCeHostIeMask = 0x1fU;   // copy_complete (bit 0) | wm_mask (bits 4:1)
constexpr uint32_t kWcnCeMiscIeOff  = 0x34U;
constexpr uint32_t kWcnCeMiscIeMask = 0x3e0U;  // err_mask (bits 9:5)

constexpr int kCeIrqBase = 100;
constexpr int kCeCount   = 12;
static const uint32_t kCeSpis[kCeCount] = {
    0x19d, 0x19e, 0x19f, 0x1a0, 0x1a1, 0x1a2,
    0x1a4, 0x1a5, 0x1a6, 0x1a7, 0x1a8, 0x1a9
};

struct RegWin {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *va = nullptr;
};

static bool mapWin(RegWin &w, uint64_t pa, uint32_t sz, IOOptionBits cacheMode = kIOMapInhibitCache) {
    IODeviceMemory *m = IODeviceMemory::withRange(pa, sz);
    w.map = m ? m->map(kIOMapAnywhere | cacheMode) : nullptr;
    OSSafeReleaseNULL(m);
    w.va = w.map ? reinterpret_cast<volatile uint32_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}

static inline uint32_t rd32(const RegWin &w, uint32_t off) {
    uint32_t v = w.va[off / 4];
    __asm__ volatile("dmb sy" ::: "memory");
    return v;
}

static inline void wr32(const RegWin &w, uint32_t off, uint32_t v) {
    w.va[off / 4] = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

static inline uint32_t le32(const uint8_t *p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
static inline void put32(uint8_t *p, uint32_t v) {
    p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
}
static inline uint32_t align8(uint32_t n) { return (n + 7u) & ~7u; }

static inline void dcacheCleanInv(const void *p, size_t n) {
    __asm__ volatile("dsb sy" ::: "memory");
    uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~uintptr_t(63);
    uintptr_t e = reinterpret_cast<uintptr_t>(p) + n;
    for (; a < e; a += 64) __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint64_t monoNs() {
    uint64_t absTime = mach_absolute_time(), ns = 0;
    absolutetime_to_nanoseconds(absTime, &ns);
    return ns;
}

static uint64_t monoMs() { return monoNs() / 1000000ULL; }

// ---- Lock-free in-memory Wi-Fi log rings (matching upstream sheng WifiProbe.cpp) ----
// Zero UFS writes from Wi-Fi; BootLog.c snapshots new lines asynchronously every 5s.
static volatile uint32_t gRecentHash[8] = {};
static volatile uint32_t gRecentPos = 0;

static uint32_t fnv1a32(const char *s) {
    uint32_t h = 2166136261u;
    for (; s && *s; ++s) {
        h ^= uint8_t(*s);
        h *= 16777619u;
    }
    return h ? h : 1u;
}

static void wifiRecordLine(int level, const char *line) {
    if (!line || !line[0]) return;
    // Deduplicate identical consecutive/recent debug spam (matching sheng pLog)
    uint32_t h = fnv1a32(line);
    if (level >= 6) {
        for (unsigned i = 0; i < 8; ++i) {
            if (__atomic_load_n(&gRecentHash[i], __ATOMIC_RELAXED) == h) return;
        }
        uint32_t p = __atomic_fetch_add(&gRecentPos, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&gRecentHash[p & 7u], h, __ATOMIC_RELAXED);
    }
    uint64_t sec = monoMs() / 1000ULL;
    uint32_t idx = __atomic_fetch_add(&native_wifi_text_n, 1u, __ATOMIC_RELAXED);
    snprintf(native_wifi_text[idx & 511u], sizeof(native_wifi_text[0]), "[%llu] %s",
             static_cast<unsigned long long>(sec), line);
    if (level <= 6) {
        uint32_t nidx = __atomic_fetch_add(&native_wifi_note_n, 1u, __ATOMIC_RELAXED);
        snprintf(native_wifi_note[nidx & 127u], sizeof(native_wifi_note[0]), "[%llu] %s",
                 static_cast<unsigned long long>(sec), line);
    }
    if (level <= 4) {
        IOLog("CB-WIFI[%d]: %s\n", level, line);
    }
}

static void wifiLogfImpl(int level, const char *fmt, ...) {
    char buf[160];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    wifiRecordLine(level, buf);
}

// ---- Hardware-verified SCM backend (MP_ASSIGN svc=12, cmd=22) ----
struct WifiScmBackend {
    void smc(QcomSecure::Registers &r) {
        register uint64_t x0 __asm__("x0") = r.x[0];
        register uint64_t x1 __asm__("x1") = r.x[1];
        register uint64_t x2 __asm__("x2") = r.x[2];
        register uint64_t x3 __asm__("x3") = r.x[3];
        register uint64_t x4 __asm__("x4") = r.x[4];
        register uint64_t x5 __asm__("x5") = r.x[5];
        register uint64_t x6 __asm__("x6") = r.x[6];
        register uint64_t x7 __asm__("x7") = r.x[7];
        __asm__ volatile("dsb sy\n\tsmc #0\n\tdsb sy\n\tisb"
                         : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3),
                           "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                         :
                         : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15",
                           "x16", "x17", "cc", "memory");
        r = {{x0, x1, x2, x3, x4, x5, x6, x7}};
    }
    void sleep(unsigned ms) { IOSleep(ms); }
};

static IOLock *gScmLock = nullptr;
static IOBufferMemoryDescriptor *gScmDesc = nullptr;
static uint8_t *gScmVa = nullptr;
static uint64_t gScmPa = 0;

static bool initScmScratch() {
    if (gScmVa) return true;
    gScmLock = IOLockAlloc();
    gScmDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIOMemoryPhysicallyContiguous | kIODirectionInOut, 4096, 0x00000000FFFFF000ULL);
    if (!gScmDesc || gScmDesc->prepare() != kIOReturnSuccess) return false;
    gScmVa = static_cast<uint8_t *>(gScmDesc->getBytesNoCopy());
    gScmPa = gScmDesc->getPhysicalSegment(0, nullptr);
    return gScmVa && gScmPa;
}

static int scmAssignMemImpl(uint64_t memAddr, size_t memSz, uint64_t *srcvm,
                            const int *dstVmids, const int *dstPerms, unsigned int dstCnt) {
    if (!gScmVa || !srcvm || !dstVmids || !dstPerms || !dstCnt || dstCnt > 4) return -22;
    IOLockLock(gScmLock);
    // Exact Linux qcom_scm.c / BasebandSecure.h layout in 4 KiB contiguous scratch:
    //   [0x000] mem_prot_info: { u64 addr, u64 size } (16 B)
    //   [0x040] src_vmids:     u32[4]                 (4 B each)
    //   [0x080] dst_perms:     { u32 vmid, u32 perm, u64 ctx, u64 ctx_sz }[4] (24 B each)
    //   [0x180] ext_args:      u64[4] (indirect SMC64 args 3..6)
    memset(gScmVa, 0, 512);
    uint64_t *memInfo = reinterpret_cast<uint64_t *>(gScmVa + 0x000);
    memInfo[0] = memAddr;
    memInfo[1] = memSz;

    uint32_t *srcArr = reinterpret_cast<uint32_t *>(gScmVa + 0x040);
    uint32_t srcCnt = 0;
    uint64_t mask = *srcvm;
    for (uint32_t v = 0; v < 64 && srcCnt < 4; ++v) {
        if (mask & (1ULL << v)) srcArr[srcCnt++] = v;
    }

    uint64_t newMask = 0;
    for (unsigned i = 0; i < dstCnt; ++i) {
        uint8_t *ent = gScmVa + 0x080 + i * 24u;
        put32(ent + 0, uint32_t(dstVmids[i]));
        put32(ent + 4, uint32_t(dstPerms[i]));
        newMask |= (1ULL << uint32_t(dstVmids[i]));
    }

    uint64_t *ext = reinterpret_cast<uint64_t *>(gScmVa + 0x180);
    ext[0] = uint64_t(srcCnt) * sizeof(uint32_t);
    ext[1] = gScmPa + 0x080;
    ext[2] = uint64_t(dstCnt) * 24ULL;
    ext[3] = 0;
    dcacheCleanInv(gScmVa, 512);

    WifiScmBackend backend;
    QcomSecure::Registers orig{};
    orig.x[0] = 0x42000c16ULL;
    orig.x[1] = 0x1117ULL;
    orig.x[2] = gScmPa + 0x000;
    orig.x[3] = 16ULL;
    orig.x[4] = gScmPa + 0x040;
    orig.x[5] = gScmPa + 0x180;

    int rc = -1;
    int32_t lastMon = 0;
    uint64_t lastVal = 0;
    for (unsigned busy = 0; busy <= 20; ++busy) {
        uint64_t fn = orig.x[0], cookie = 0;
        QcomSecure::Registers r{};
        for (unsigned intr = 0; intr < 1024; ++intr) {
            r = orig;
            r.x[0] = fn;
            r.x[6] = cookie;
            backend.smc(r);
            if (int32_t(r.x[0]) != 1) break;
            fn = 1;
            cookie = r.x[6];
        }
        lastMon = int32_t(r.x[0]);
        lastVal = r.x[1];
        if (lastMon == -12 && busy < 20) {
            IOSleep(30);
            continue;
        }
        if (lastMon == 0) {
            rc = (lastVal == 0) ? 0 : int(lastVal);
        } else {
            rc = lastMon;
        }
        break;
    }
    if (rc == 0) {
        *srcvm = newMask;
    } else {
        wifiLogfImpl(3, "scm MP_ASSIGN(0x%llx,0x%zx) fail mon=%d val=0x%llx rc=%d",
                     memAddr, memSz, lastMon, lastVal, rc);
    }
    IOLockUnlock(gScmLock);
    return rc;
}

static int snocScmAssignBridge(uint64_t memAddr, size_t memSz, uint64_t *srcvm,
                               const struct nw_snoc_vmperm *newvm, unsigned int dstCnt) {
    int vmids[4] = {}, perms[4] = {};
    if (dstCnt > 4) return -22;
    for (unsigned i = 0; i < dstCnt; ++i) {
        vmids[i] = newvm[i].vmid;
        perms[i] = newvm[i].perm;
    }
    int rc = scmAssignMemImpl(memAddr, memSz, srcvm, vmids, perms, dstCnt);
    wifiLogfImpl(rc ? 3 : 6, "snoc: scm_assign(0x%llx,0x%zx,cnt=%u vm=%d/%d) -> %d",
                 memAddr, memSz, dstCnt, vmids[0], vmids[1], rc);
    return rc;
}

// ---- Hardware-verified RPM-GLINK transport ----
struct RpmGlink {
    RegWin msg, ipc;
    IOLock *lock = nullptr;
    uint32_t txOff = 0, txLen = 0, rxOff = 0, rxLen = 0;
    uint32_t msgId = 0, expectedId = 0;
    uint16_t remoteId = 0;
    bool verAck = false, localAck = false, remoteOpen = false;
    int32_t lastAck = -1;
    uint8_t reply[256] = {};
    uint32_t replyBytes = 0;

    void kick() { wr32(ipc, 0x08, 1u); }

    bool cursor(uint32_t off, uint32_t len, uint32_t &head, uint32_t &tail) const {
        if (!len || (len & 7u)) return false;
        tail = rd32(msg, off);
        head = rd32(msg, off + 4);
        return head < len && tail < len && !(head & 7u) && !(tail & 7u);
    }

    bool locate() {
        uint32_t toc = kRpmMsgSize - 256;
        if (rd32(msg, toc) != 0x67727430u) return false;
        uint32_t cnt = rd32(msg, toc + 4);
        if (cnt > 20) return false;
        for (uint32_t i = 0; i < cnt; ++i) {
            uint32_t id = rd32(msg, toc + 8 + 12 * i);
            uint32_t off = rd32(msg, toc + 12 + 12 * i);
            uint32_t len = rd32(msg, toc + 16 + 12 * i);
            if (id == 0x61703272u) { txOff = off; txLen = len; }
            else if (id == 0x72326170u) { rxOff = off; rxLen = len; }
        }
        return txLen >= 512 && rxLen >= 512;
    }

    void peek(uint8_t *out, uint32_t cnt, uint32_t skip = 0) const {
        uint32_t tail = rd32(msg, rxOff);
        for (uint32_t i = 0; i < cnt; ++i) {
            uint32_t idx = (tail + skip + i) % rxLen;
            out[i] = static_cast<uint8_t>(rd32(msg, rxOff + 8 + (idx & ~3u)) >> (8 * (idx & 3u)));
        }
    }

    void consume(uint32_t cnt) {
        uint32_t tail = rd32(msg, rxOff);
        wr32(msg, rxOff, (tail + cnt) % rxLen);
    }

    bool send(uint16_t cmd, uint16_t ch, uint32_t param, const uint8_t *payload = nullptr, uint32_t cnt = 0) {
        uint32_t sz = align8(8 + cnt);
        uint32_t head = 0, tail = 0;
        if (cnt > 264 || !cursor(txOff, txLen, head, tail)) return false;
        if (txLen - ((head + txLen - tail) % txLen) <= sz + 8) return false;
        uint8_t frame[280] = {};
        put32(frame, uint32_t(cmd) | (uint32_t(ch) << 16));
        put32(frame + 4, param);
        if (payload && cnt) memcpy(frame + 8, payload, cnt);
        for (uint32_t i = 0; i < sz; i += 4)
            wr32(msg, txOff + 8 + ((head + i) % txLen), le32(frame + i));
        wr32(msg, txOff + 4, (head + sz) % txLen);
        kick();
        return true;
    }

    void parseReply() {
        if (replyBytes < 8 || le32(reply) != 0x00716572u) return;
        bool found = false, err = false;
        uint32_t id = 0;
        for (uint32_t pos = 8; pos + 8 <= replyBytes;) {
            uint32_t type = le32(reply + pos), len = le32(reply + pos + 4);
            if (len > replyBytes - pos - 8) break;
            if (type == 0x2367736du && len == 4) { found = true; id = le32(reply + pos + 8); }
            else if (type == 0x00727265u) err = true;
            pos += 8 + ((len + 3u) & ~3u);
        }
        if (found && id == expectedId && expectedId != 0) lastAck = err ? 1 : 0;
    }

    int step() {
        uint32_t head = 0, tail = 0;
        if (!cursor(rxOff, rxLen, head, tail)) return -1;
        uint32_t av = (head + rxLen - tail) % rxLen;
        if (av < 8) return 0;
        uint8_t hdr[16] = {};
        peek(hdr, 8);
        uint16_t cmd = uint16_t(le32(hdr) & 0xffffu);
        uint16_t cid = uint16_t(le32(hdr) >> 16);
        uint32_t param = le32(hdr + 4);
        uint32_t sz = 8;
        switch (cmd) {
        case 0: if (cid == 1) send(1, 1, 0); break;
        case 1: if (cid == 1 && param == 0) verAck = true; break;
        case 2: {
            if (!cid || !param || param > 64) return -1;
            sz = align8(8 + param);
            if (av < sz) return 0;
            char name[65] = {};
            peek(reinterpret_cast<uint8_t *>(name), param, 8);
            if (strcmp(name, "rpm_requests") == 0) {
                if (!send(4, cid, 0)) return 0;
                remoteId = cid; remoteOpen = true;
            }
            break;
        }
        case 3: if (cid && cid != remoteId) send(11, cid, 0); break;
        case 4: if (cid == 1) localAck = true; break;
        case 9:
        case 12: {
            if (av < 16) return 0;
            peek(hdr, 16);
            uint32_t chunk = le32(hdr + 8), left = le32(hdr + 12);
            if (!chunk || chunk > 256 || left > 256 - chunk) return -1;
            sz = align8(16 + chunk);
            if (av < sz) return 0;
            if (remoteOpen && cid == remoteId) {
                if (cmd == 9) replyBytes = 0;
                if (replyBytes + chunk <= sizeof(reply)) {
                    peek(reply + replyBytes, chunk, 16);
                    replyBytes += chunk;
                }
                if (left == 0) { parseReply(); replyBytes = 0; }
            }
            break;
        }
        case 13: kick(); break;
        default: break;
        }
        consume(sz);
        return 1;
    }

    bool connect() {
        lock = IOLockAlloc();
        if (!mapWin(msg, kRpmMsgBase, kRpmMsgSize) || !mapWin(ipc, kApcsIpcBase, kApcsIpcSize)) return false;
        if (!locate()) return false;
        if (!send(0, 1, 0)) return false;
        bool openSent = false;
        static const char kName[] = "rpm_requests";
        for (unsigned ms = 0; ms < 500; ++ms) {
            for (int k = 0; k < 16; ++k) if (step() <= 0) break;
            if (verAck && !openSent) {
                openSent = true;
                send(2, 1, sizeof(kName), reinterpret_cast<const uint8_t *>(kName), sizeof(kName));
            }
            if (verAck && localAck && remoteOpen) return true;
            IOSleep(1);
        }
        return false;
    }

    int request(uint32_t type, uint32_t resource, uint32_t key, uint32_t val) {
        if (!remoteOpen) return -1;
        IOLockLock(lock);
        uint32_t id = ++msgId;
        expectedId = id;
        lastAck = -1;
        uint8_t body[40] = {};
        put32(body + 0, 0x00716572u);
        put32(body + 4, 32);
        put32(body + 8, id);
        put32(body + 12, 0);
        put32(body + 16, type);
        put32(body + 20, resource);
        put32(body + 24, 12);
        put32(body + 28, key);
        put32(body + 32, 4);
        put32(body + 36, val);

        uint8_t tx[48] = {};
        put32(tx + 0, sizeof(body));
        put32(tx + 4, 0);
        memcpy(tx + 8, body, sizeof(body));
        if (!send(9, 1, 0, tx, sizeof(tx))) { IOLockUnlock(lock); return -2; }
        for (unsigned ms = 0; ms < 250; ++ms) {
            for (int k = 0; k < 16; ++k) if (step() <= 0) break;
            if (lastAck >= 0) break;
            IOSleep(1);
        }
        int rc = (lastAck == 0) ? 0 : -3;
        IOLockUnlock(lock);
        return rc;
    }
} gRpm;

static int rpmSendBridge(uint32_t type, uint32_t resource, uint32_t key, uint32_t val) {
    return gRpm.request(type, resource, key, val);
}

// ---- ANOC2 SMMU (0x016c0000) bypass for WCN3990 SIDs 0x1900 & 0x1901 ----
static int configureAnoc2SmmuBypass() {
    RegWin smmu;
    if (!mapWin(smmu, kAnoc2SmmuPa, kAnoc2SmmuSz)) return -1;
    uint32_t idr0 = rd32(smmu, 0x20);
    uint32_t numSmrg = idr0 & 0xffu;
    if (numSmrg == 0 || numSmrg > 128) numSmrg = 64;
    static const uint16_t kWlanSids[2] = { 0x1900, 0x1901 };
    int configured = 0;
    for (uint16_t sid : kWlanSids) {
        int slot = -1;
        for (uint32_t i = 0; i < numSmrg; ++i) {
            uint32_t smr = rd32(smmu, 0x800 + i * 4);
            if ((smr & (1u << 31)) && (smr & 0x7fffu) == sid) { slot = int(i); break; }
            if (slot < 0 && !(smr & (1u << 31))) slot = int(i);
        }
        if (slot >= 0) {
            wr32(smmu, 0x800 + uint32_t(slot) * 4, (1u << 31) | uint32_t(sid));
            wr32(smmu, 0xc00 + uint32_t(slot) * 4, (1u << 16)); // S2CR TYPE=1 (Bypass)
            configured++;
        }
    }
    OSSafeReleaseNULL(smmu.map);
    return configured;
}

// ---- Zero-VM-Impact No-Map Reserved WC DMA Arena (< 4 GiB) + 1 MiB WCN3990 MSA ----
// Backed exclusively by unused DTS no-map reserved DRAM (never in XNU's cached physmap):
//   - 0x94A00000 (1 MiB in pil_slpi_region): WCN3990 MSA (for SCM MP_ASSIGN)
//   - 0x94B00000 (11 MiB in pil_slpi_region): primary DMA pool (after RMTFS 0x94800000+2M & MSA 0x94A00000+1M)
//   - 0x94000000 (4 MiB in pil_video_region): secondary DMA pool (below modem.mdt 0x944f0000+64K)
// Eliminates late IOBufferMemoryDescriptor::inTaskWithPhysicalMask (no XNU VM compaction,
// no fragmentation failure, no dual-cacheability alias against XNU cached physmap).
struct DmaArena {
    static constexpr uint64_t kMsaPhys     = 0x94A00000ULL;
    static constexpr size_t kMsaBytes      = 1u * 1024u * 1024u;
    static constexpr uint64_t kPool0Phys   = 0x94B00000ULL;
    static constexpr size_t kPool0Bytes    = 11u * 1024u * 1024u;
    static constexpr uint64_t kPool1Phys   = 0x94000000ULL;
    static constexpr size_t kPool1Bytes    = 4u * 1024u * 1024u;
    static constexpr size_t kMinBytes      = 8u * 1024u * 1024u;
    static constexpr size_t kBlockSize     = 256u;
    static constexpr unsigned kMaxChunks   = 4u;

    struct Chunk {
        IOMemoryMap *dmaMap = nullptr;
        uint8_t *va = nullptr;
        uint64_t pa = 0;
        size_t bytes = 0;
        size_t blocks = 0;
        uint8_t *bitmap = nullptr;
        uint16_t *runBlocks = nullptr;
        size_t nextHint = 0;

        inline bool isUsed(size_t b) const { return (bitmap[b >> 3] & (1u << (b & 7u))) != 0; }
        inline void setUsed(size_t b) { bitmap[b >> 3] |= uint8_t(1u << (b & 7u)); }
        inline void clearUsed(size_t b) { bitmap[b >> 3] &= uint8_t(~(1u << (b & 7u))); }

        bool findRun(size_t startFrom, size_t endAt, size_t need, size_t alignBlk, size_t &outStart) const {
            size_t i = (startFrom + alignBlk - 1u) & ~(alignBlk - 1u);
            while (i + need <= endAt) {
                bool ok = true;
                for (size_t j = 0; j < need; ++j) {
                    if (isUsed(i + j)) {
                        i = (i + j + alignBlk) & ~(alignBlk - 1u);
                        ok = false;
                        break;
                    }
                }
                if (ok) {
                    outStart = i;
                    return true;
                }
            }
            return false;
        }
    };

    IOMemoryMap *msaMap = nullptr;
    uint8_t *msaVa = nullptr;
    IOLock *lock = nullptr;
    Chunk chunks[kMaxChunks] = {};
    unsigned chunkCount = 0;
    unsigned lastAllocChunk = 0;
    size_t totalBytes = 0;
    uint64_t liveBytes = 0;
    uint64_t peakBytes = 0;
    uint32_t allocCount = 0;
    uint32_t oomCount = 0;
    uint32_t mapCount = 0;
    bool msaUsed = false;

    bool mapReservedChunk(uint64_t phys, size_t wantBytes) {
        if (chunkCount >= kMaxChunks || !wantBytes) return false;
        IODeviceMemory *dm = IODeviceMemory::withRange(phys, wantBytes);
        IOMemoryMap *m = dm ? dm->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
        OSSafeReleaseNULL(dm);
        if (!m) {
            wifiLogfImpl(3, "dma-arena: map failed @0x%llx (%zuKiB)", phys, wantBytes >> 10);
            return false;
        }
        uint8_t *virt = reinterpret_cast<uint8_t *>(m->getVirtualAddress());
        if (!virt) { m->release(); return false; }

        size_t blks = wantBytes / kBlockSize;
        size_t bmBytes = (blks + 7u) / 8u;
        size_t rlBytes = blks * sizeof(uint16_t);
        uint8_t *bm = static_cast<uint8_t *>(IOMalloc(bmBytes));
        uint16_t *rl = static_cast<uint16_t *>(IOMalloc(rlBytes));
        if (!bm || !rl) {
            if (bm) IOFree(bm, bmBytes);
            if (rl) IOFree(rl, rlBytes);
            m->release();
            return false;
        }
        memset(bm, 0, bmBytes);
        memset(rl, 0, rlBytes);

        for (size_t off = 0; off < wantBytes; off += (1u << 20)) {
            size_t slice = (wantBytes - off < (1u << 20)) ? (wantBytes - off) : (1u << 20);
            memset(virt + off, 0, slice);
            __asm__ volatile("dsb sy" ::: "memory");
            IOSleep(1);
        }

        Chunk &c = chunks[chunkCount++];
        c.dmaMap = m;
        c.va = virt;
        c.pa = phys;
        c.bytes = wantBytes;
        c.blocks = blks;
        c.bitmap = bm;
        c.runBlocks = rl;
        c.nextHint = 0;
        totalBytes += wantBytes;
        return true;
    }

    bool init() {
        lock = IOLockAlloc();
        if (!lock) {
            wifiLogfImpl(3, "dma-arena: IOLockAlloc failed");
            return false;
        }

        IODeviceMemory *mm = IODeviceMemory::withRange(kMsaPhys, kMsaBytes);
        msaMap = mm ? mm->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
        OSSafeReleaseNULL(mm);
        if (!msaMap) {
            wifiLogfImpl(3, "dma-arena: MSA map failed @0x%llx", kMsaPhys);
            return false;
        }
        msaVa = reinterpret_cast<uint8_t *>(msaMap->getVirtualAddress());
        if (!msaVa) {
            wifiLogfImpl(3, "dma-arena: MSA VA null");
            return false;
        }
        memset(msaVa, 0, kMsaBytes);
        __asm__ volatile("dsb sy" ::: "memory");

        if (&cheeseburger_bootlog_step) cheeseburger_bootlog_step("wifi-s4-p0");
        mapReservedChunk(kPool0Phys, kPool0Bytes);
        if (&cheeseburger_bootlog_step) cheeseburger_bootlog_step("wifi-s4-p1");
        mapReservedChunk(kPool1Phys, kPool1Bytes);
        __asm__ volatile("dsb sy" ::: "memory");

        if (totalBytes < kMinBytes || chunkCount == 0) {
            wifiLogfImpl(3, "dma-arena: insufficient reserved DMA (%zuKiB in %u chunks)",
                         totalBytes >> 10, chunkCount);
            return false;
        }
        wifiLogfImpl(6, "dma-arena: ready %zuKiB reserved no-map WC in %u chunks (0x%llx + 0x%llx)",
                     totalBytes >> 10, chunkCount, kPool0Phys, kPool1Phys);
        return true;
    }

    void *alloc(size_t n, uint64_t *bus) {
        if (!chunkCount || !n) return nullptr;
        IOLockLock(lock);
        if (n == kMsaBytes && !msaUsed && msaVa) {
            msaUsed = true;
            memset(msaVa, 0, kMsaBytes);
            __asm__ volatile("dsb sy" ::: "memory");
            if (bus) *bus = kMsaPhys;
            IOLockUnlock(lock);
            return msaVa;
        }
        size_t need = (n + kBlockSize - 1u) / kBlockSize;
        if (need == 0 || need > 65535u) {
            oomCount++;
            IOLockUnlock(lock);
            return nullptr;
        }
        size_t alignBlk = (n >= 4096u) ? (4096u / kBlockSize) : 1u;
        for (unsigned k = 0; k < chunkCount; ++k) {
            unsigned ci = (lastAllocChunk + k) % chunkCount;
            Chunk &c = chunks[ci];
            if (need > c.blocks) continue;
            size_t start = 0;
            bool found = c.findRun(c.nextHint, c.blocks, need, alignBlk, start);
            if (!found && c.nextHint > 0) {
                found = c.findRun(0, c.blocks, need, alignBlk, start);
            }
            if (!found) continue;
            for (size_t j = 0; j < need; ++j) c.setUsed(start + j);
            c.runBlocks[start] = uint16_t(need);
            c.nextHint = (start + need < c.blocks) ? (start + need) : 0;
            lastAllocChunk = ci;
            size_t bytes = need * kBlockSize;
            liveBytes += bytes;
            if (liveBytes > peakBytes) peakBytes = liveBytes;
            allocCount++;
            uint8_t *p = c.va + start * kBlockSize;
            memset(p, 0, bytes);
            __asm__ volatile("dsb sy" ::: "memory");
            if (bus) *bus = c.pa + start * kBlockSize;
            IOLockUnlock(lock);
            return p;
        }
        oomCount++;
        uint32_t ooms = oomCount;
        uint64_t live = liveBytes;
        IOLockUnlock(lock);
        if (ooms <= 4) {
            wifiLogfImpl(3, "dma oom req=%zu live=%lluKiB peak=%lluKiB total=%zuKiB",
                         n, static_cast<unsigned long long>(live >> 10),
                         static_cast<unsigned long long>(peakBytes >> 10),
                         totalBytes >> 10);
        }
        return nullptr;
    }

    void free(size_t n, void *p, uint64_t bus) {
        (void)n; (void)bus;
        if (!chunkCount || !p) return;
        IOLockLock(lock);
        if (msaVa && p == msaVa) { msaUsed = false; IOLockUnlock(lock); return; }
        uintptr_t addr = reinterpret_cast<uintptr_t>(p);
        for (unsigned ci = 0; ci < chunkCount; ++ci) {
            Chunk &c = chunks[ci];
            uintptr_t base = reinterpret_cast<uintptr_t>(c.va);
            if (addr < base || addr >= base + c.bytes) continue;
            uintptr_t off = addr - base;
            if ((off & (kBlockSize - 1u)) != 0) break;
            size_t idx = off / kBlockSize;
            if (idx < c.blocks && c.runBlocks[idx]) {
                uint16_t cnt = c.runBlocks[idx];
                c.runBlocks[idx] = 0;
                for (uint16_t j = 0; j < cnt && idx + j < c.blocks; ++j) c.clearUsed(idx + j);
                size_t bytes = size_t(cnt) * kBlockSize;
                liveBytes = (liveBytes >= bytes) ? (liveBytes - bytes) : 0;
                if (idx < c.nextHint) c.nextHint = idx;
            }
            break;
        }
        IOLockUnlock(lock);
    }

    uint64_t map(void *p, size_t n, int dir) {
        (void)dir;
        if (!chunkCount || !p) return 0;
        uintptr_t addr = reinterpret_cast<uintptr_t>(p);
        for (unsigned ci = 0; ci < chunkCount; ++ci) {
            const Chunk &c = chunks[ci];
            uintptr_t base = reinterpret_cast<uintptr_t>(c.va);
            if (addr < base || addr >= base + c.bytes) continue;
            uintptr_t off = addr - base;
            if (off + n > c.bytes) return 0;
            __asm__ volatile("dsb sy" ::: "memory");
            uint32_t mc = ++mapCount;
            if (mc == 1u || mc == 10u || mc == 100u || mc == 511u || mc == 512u ||
                mc == 575u || mc == 1086u || mc == 1087u || mc == 1214u ||
                mc == 1725u || mc == 2236u || mc == 2746u) {
                wifiLogfImpl(6, "dma-map: #%u pa=0x%llx live=%lluKiB", mc,
                             static_cast<unsigned long long>(c.pa + off),
                             static_cast<unsigned long long>(liveBytes >> 10));
                if (&cheeseburger_bootlog_step) {
                    switch (mc) {
                    case 1u:    cheeseburger_bootlog_step("wifi-ce1-1"); break;
                    case 10u:   cheeseburger_bootlog_step("wifi-ce1-10"); break;
                    case 100u:  cheeseburger_bootlog_step("wifi-ce1-100"); break;
                    case 511u:  cheeseburger_bootlog_step("wifi-ce1-end"); break;
                    case 512u:  cheeseburger_bootlog_step("wifi-ce2-1"); break;
                    case 575u:  cheeseburger_bootlog_step("wifi-ce5-1"); break;
                    case 1086u: cheeseburger_bootlog_step("wifi-ce7-1"); break;
                    case 1087u: cheeseburger_bootlog_step("wifi-ce8-1"); break;
                    case 1214u: cheeseburger_bootlog_step("wifi-ce9-1"); break;
                    case 1725u: cheeseburger_bootlog_step("wifi-ce10-1"); break;
                    case 2236u: cheeseburger_bootlog_step("wifi-ce11-1"); break;
                    case 2746u: cheeseburger_bootlog_step("wifi-rx-done"); break;
                    default: break;
                    }
                }
            }
            return c.pa + off;
        }
        return 0;
    }

    void sync(uint64_t bus, size_t n, int dir) {
        (void)bus; (void)n; (void)dir;
        __asm__ volatile("dsb sy" ::: "memory");
    }
} gDma;

// ---- Heap allocator wrapper with size prefix for lx_platform ----
static void *platAlloc(size_t n) {
    size_t total = n + 16;
    uint64_t *p = static_cast<uint64_t *>(IOMalloc(total));
    if (!p) return nullptr;
    p[0] = total;
    p[1] = 0x57494649414c4c4fULL;
    memset(p + 2, 0, n);
    return p + 2;
}

static void platFree(void *ptr) {
    if (!ptr) return;
    uint64_t *p = static_cast<uint64_t *>(ptr) - 2;
    if (p[1] != 0x57494649414c4c4fULL) return;
    size_t total = size_t(p[0]);
    p[1] = 0;
    IOFree(p, total);
}

// ---- Firmware & MAC provider ----
static uint8_t gBoardMac[6] = { 0x02, 0x15, 0x89, 0x98, 0x39, 0x90 };
static char gWlanMacText[48] = "Intf0MacAddress=021589983990\n";

static void loadAndPublishMac() {
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (chosen) {
        OSData *d = OSDynamicCast(OSData, chosen->getProperty("mac-address-wifi0"));
        if (d && d->getLength() == 6) {
            const uint8_t *m = static_cast<const uint8_t *>(d->getBytesNoCopy());
            if ((m[0] | m[1] | m[2] | m[3] | m[4] | m[5]) != 0 && !(m[0] & 1)) {
                memcpy(gBoardMac, m, 6);
            }
        } else {
            chosen->setProperty("mac-address-wifi0", gBoardMac, sizeof(gBoardMac));
        }
        chosen->release();
    }
    if (IORegistryEntry *wlan = IORegistryEntry::fromPath("/arm-io/wlan", gIODTPlane)) {
        if (!wlan->getProperty("local-mac-address")) {
            wlan->setProperty("local-mac-address", gBoardMac, sizeof(gBoardMac));
        }
        wlan->release();
    }
    snprintf(gWlanMacText, sizeof(gWlanMacText),
             "Intf0MacAddress=%02X%02X%02X%02X%02X%02X\n",
             gBoardMac[0], gBoardMac[1], gBoardMac[2],
             gBoardMac[3], gBoardMac[4], gBoardMac[5]);
}

// Mainline ath10k API 5 metadata-only descriptor for WCN3990 SNOC (actual FW is wlanmdsp.mbn via PIL/TFTP)
static const uint8_t kWcn3990Fw5Meta[84] = {
    'Q','C','A','-','A','T','H','1','0','K', 0x00, 0x00,
    0x00,0x00,0x00,0x00, 0x1c,0x00,0x00,0x00,
    'W','L','A','N','.','H','L','.','1','.','0','-','W','C','N','3',
    '9','9','0','-','M','S','M','8','9','9','8', 0x00,
    0x02,0x00,0x00,0x00, 0x04,0x00,0x00,0x00,
    0x00,0x00,0x1c,0x00,
    0x05,0x00,0x00,0x00, 0x04,0x00,0x00,0x00,
    0x04,0x00,0x00,0x00,
    0x06,0x00,0x00,0x00, 0x04,0x00,0x00,0x00,
    0x03,0x00,0x00,0x00,
};

static int platFwGet(const char *name, const uint8_t **data, size_t *size) {
    if (!name || !data || !size) return -22;
    const char *base = strrchr(name, '/');
    base = base ? base + 1 : name;
    if (strcmp(base, "firmware-5.bin") == 0) {
        wifiLogfImpl(6, "fw_get: firmware-5.bin (%zu B)", sizeof(kWcn3990Fw5Meta));
        *data = kWcn3990Fw5Meta;
        *size = sizeof(kWcn3990Fw5Meta);
        return 0;
    }
    if (strcmp(base, "board.bin") == 0 || strcmp(base, "bdwlan.bin") == 0) {
        wifiLogfImpl(6, "fw_get: %s (%zu B)", base, cb_wifi_bdwlan_size);
        *data = cb_wifi_bdwlan;
        *size = cb_wifi_bdwlan_size;
        return 0;
    }
    if (strcmp(base, "wlan_mac.bin") == 0) {
        *data = reinterpret_cast<const uint8_t *>(gWlanMacText);
        *size = strlen(gWlanMacText);
        return 0;
    }
    return -2;
}

// ---- CE Interrupt delivery & Worker wakeup ----
static volatile uint32_t gPendingCeMask = 0;
static volatile uint32_t gCeIrqCount = 0;
static volatile uint32_t gCeMaskedMask = 0;
static volatile bool gWcnMmioActive = false;
static volatile bool gHalted = false;
static uint32_t gCeIrqRepeats[kCeCount] = {};
static int gWakeEvent = 0;
static bool gNetStarted = false;
static RegWin gWcnMmio;
static RegWin gGicd;

static void maskCeSpiGicd(uint32_t idx) {
    if (gGicd.va && idx < kCeCount) {
        uint32_t intid = 32u + kCeSpis[idx];
        wr32(gGicd, 0x180u + (intid / 32u) * 4u, 1u << (intid % 32u));
        __atomic_fetch_or(&gCeMaskedMask, 1u << idx, __ATOMIC_RELEASE);
    }
}

static void ceIrqHandler(void *ctx) {
    uint32_t idx = uint32_t(reinterpret_cast<uintptr_t>(ctx));
    if (idx >= kCeCount) return;

    bool mmioReady = __atomic_load_n(&gWcnMmioActive, __ATOMIC_ACQUIRE) && (gWcnMmio.va != nullptr);
    if (mmioReady) {
        uint32_t ceBase = kWcnCeBase + kWcnCeStride * idx;
        uint32_t hostIe = rd32(gWcnMmio, ceBase + kWcnCeHostIeOff);
        if (hostIe & kWcnCeHostIeMask) {
            wr32(gWcnMmio, ceBase + kWcnCeHostIeOff, hostIe & ~kWcnCeHostIeMask);
        }
        uint32_t miscIe = rd32(gWcnMmio, ceBase + kWcnCeMiscIeOff);
        if (miscIe & kWcnCeMiscIeMask) {
            wr32(gWcnMmio, ceBase + kWcnCeMiscIeOff, miscIe & ~kWcnCeMiscIeMask);
        }
        (void)rd32(gWcnMmio, ceBase + kWcnCeHostIeOff);
    } else {
        maskCeSpiGicd(idx);
    }

    uint32_t bit = 1u << idx;
    uint32_t before = __atomic_fetch_or(&gPendingCeMask, bit, __ATOMIC_ACQ_REL);
    if (!(before & bit)) {
        gCeIrqRepeats[idx] = 0;
    } else if (mmioReady && ++gCeIrqRepeats[idx] >= 1000u) {
        maskCeSpiGicd(idx);
    }
    __atomic_fetch_add(&gCeIrqCount, 1u, __ATOMIC_RELAXED);
}

static void drainPendingIrqs() {
    uint32_t mask = __atomic_exchange_n(&gPendingCeMask, 0u, __ATOMIC_ACQ_REL);
    if (mask) {
        nw_wifi_irq_pending(mask);
    }
}

static CbTqftp::Server gTqftp;
static CbRmtfs::Server gRmtfs;
static CbPdMapper::Server gPdMapper;

static bool gQrtrSrvEnabled = false;
static uint32_t gRxPktCount = 0;

static uint32_t gLastWlfwMode = 0xffffffffu;

static void traceWlfwQmi(const char *dir, const uint8_t *b, size_t len) {
    if (!b || len < 39 || b[0] != 1) return;
    uint32_t t = le32(b + 4), sp = le32(b + 12), psz = le32(b + 20), dp = le32(b + 28);
    if (t != 1u || (sp != 0x4000u && dp != 0x4000u) || 32u + psz > len || psz < 7) return;
    const uint8_t *q = b + 32;
    uint8_t qt = q[0];
    uint16_t txn = uint16_t(q[1]) | (uint16_t(q[2]) << 8);
    uint16_t mid = uint16_t(q[3]) | (uint16_t(q[4]) << 8);
    uint16_t tl  = uint16_t(q[5]) | (uint16_t(q[6]) << 8);
    uint16_t res = 0xffffu, err = 0xffffu;
    if (7u + tl <= psz && tl >= 7 && q[7] == 2u) {
        res = uint16_t(q[10]) | (uint16_t(q[11]) << 8);
        err = uint16_t(q[12]) | (uint16_t(q[13]) << 8);
    }
    if (dir && dir[0] == 't' && qt == 0u && mid == 0x22u && 7u + tl <= psz && tl >= 7 && q[7] == 1u) {
        uint32_t mode = le32(q + 10);
        gLastWlfwMode = mode;
        if (mode == 4u) {
            __atomic_store_n(&gWcnMmioActive, false, __ATOMIC_RELEASE);
        }
    }
    if (dir && dir[0] == 'r' && qt == 2u && mid == 0x22u && res == 0u) {
        if (gLastWlfwMode == 0u) {
            __atomic_store_n(&gWcnMmioActive, true, __ATOMIC_RELEASE);
            if (&cheeseburger_bootlog_step) cheeseburger_bootlog_step("wifi-wlfw-on");
        } else {
            __atomic_store_n(&gWcnMmioActive, false, __ATOMIC_RELEASE);
        }
    }
    wifiLogfImpl(6, "wlfw-%s: qt=%u mid=0x%x txn=%u len=%u res=%u err=%u", dir, qt, mid, txn, tl, res, err);
}

static void glinkRxBridge(const void *pkt, size_t len) {
    uint32_t n = ++gRxPktCount;
    const uint8_t *b = static_cast<const uint8_t *>(pkt);
    traceWlfwQmi("rx", b, len);
    bool dropNonWlfwSrv = false;
    if (b && len >= 52 && b[0] == 1) {
        uint32_t t = le32(b + 4);
        if (t == 4u || t == 5u || t == 10u || t == 11u) {
            uint32_t cmd = le32(b + 32), svc = le32(b + 36), inst = le32(b + 40);
            uint32_t snode = le32(b + 44), sport = le32(b + 48);
            if (svc == 0x45u || svc == 14u || svc == 4096u || svc == 66u) {
                wifiLogfImpl(6, "qrtr-ctrl#%u t=%u cmd=%u svc=0x%x inst=0x%x @%u:%x",
                             n, t, cmd, svc, inst, snode, sport);
            }
            if ((t == 4u || t == 5u) && svc != 0x45u) {
                dropNonWlfwSrv = true;
            }
        }
    }
    if (gQrtrSrvEnabled) {
        if (gRmtfs.interceptRx(pkt, len)) return;
        if (gTqftp.interceptRx(pkt, len)) return;
        if (gPdMapper.interceptRx(pkt, len)) return;
    }
    if (dropNonWlfwSrv) return;
    nw_qrtr_glink_rx(pkt, len);
}

static int glinkTxBridge(void *, const void *pkt, size_t len) {
    const uint8_t *b = static_cast<const uint8_t *>(pkt);
    traceWlfwQmi("tx", b, len);
    if (b && len >= 52 && len <= 64 && b[0] == 1 && le32(b + 4) == 7u) {
        uint8_t fix[64];
        memcpy(fix, b, len);
        put32(fix + 12, 0xfffffffeu);
        put32(fix + 28, 0xfffffffeu);
        return cb_modem_glink_tx(fix, len);
    }
    return cb_modem_glink_tx(pkt, len);
}

static void glinkPollBridge(void *) {
    cb_modem_glink_poll(glinkRxBridge);
}

static void platPoll() {
    cb_modem_glink_poll(glinkRxBridge);
    drainPendingIrqs();
    nw_wifi_poll();
}

static void platSleepMs(unsigned int ms) {
    if (ms == 0) return;
    if (ms > 50) ms = 50;
    IOSleep(ms);
}

static void platLog(int level, const char *line) {
    if (!line || !line[0]) return;
    char prefixed[144];
    snprintf(prefixed, sizeof(prefixed), "ath10k: %s", line);
    wifiRecordLine(level, prefixed);
}

static void platHalt() {
    __atomic_store_n(&gHalted, true, __ATOMIC_RELEASE);
    wifiLogfImpl(3, "ath10k halt requested; stopping wifi worker cleanly");
}

static void platBusyDelayUs(unsigned int us) { IODelay(us); }

static const struct lx_platform gPlat = {
    .now_ms = monoMs,
    .sleep_ms = platSleepMs,
    .poll = platPoll,
    .log = platLog,
    .halt = platHalt,
    .alloc = platAlloc,
    .free = platFree,
    .dma_alloc = [](size_t n, uint64_t *bus) -> void * { return gDma.alloc(n, bus); },
    .dma_free = [](size_t n, void *p, uint64_t bus) { gDma.free(n, p, bus); },
    .dma_map = [](void *p, size_t n, int dir) -> uint64_t { return gDma.map(p, n, dir); },
    .dma_sync = [](uint64_t bus, size_t n, int dir) { gDma.sync(bus, n, dir); },
    .fw_get = platFwGet,
    .now_ns = monoNs,
    .boottime_ns = monoNs,
    .busy_delay_us = platBusyDelayUs,
    .preempt_disable = _disable_preemption,
    .preempt_enable = _enable_preemption,
};

static int wifiCtlSend(void *, uint64_t, const void *, size_t) {
    return NW_CONTROL_SEND_CLOSED;
}

static void wifiCtlWake(void *) {
    thread_wakeup(&gWakeEvent);
}

static struct nw_board gBoard = {};

static void updateDiag(uint32_t topStage, int32_t topErr, uint32_t railsMask,
                       int smmuSids, int irqsAttached, const CbModemStatus &ms) {
    cb_wifi[0] = topStage;
    cb_wifi[1] = uint64_t(int64_t(topErr));
    cb_wifi[2] = railsMask;
    cb_wifi[3] = uint64_t(smmuSids);
    cb_wifi[4] = ms.stage;
    cb_wifi[5] = uint64_t(int64_t(ms.err));
    cb_wifi[6] = ms.glink_open;
    cb_wifi[7] = nw_wifi_stats.stage;
    cb_wifi[8] = uint64_t(int64_t(nw_wifi_stats.last_err));
    cb_wifi[9] = gCeIrqCount;
    cb_wifi[10] = gNetStarted ? 1 : 0;
    cb_wifi[11] = gCeMaskedMask;
    cb_wifi[12] = gDma.liveBytes;
    cb_wifi[13] = gDma.peakBytes;
    cb_wifi[14] = gDma.oomCount;

    snprintf(cheeseburger_wifi_row, sizeof(cheeseburger_wifi_row),
             "CB WIFI stg=%u err=%d rails=%x smmu=%d irq=%d mdm=%u/%d gl=%u/%u/%u",
             topStage, topErr, railsMask, smmuSids, irqsAttached,
             ms.stage, ms.err, ms.glink_open, ms.glink_tx_cnt, ms.glink_rx_cnt);
    snprintf(cheeseburger_wifi_diag, sizeof(cheeseburger_wifi_diag),
             "CB WIFI2 ath=%u/%d scans=%u bss=%u ce=%u/%x net=%u dma=%llu/%lluK oom=%u smp2p=%x",
             nw_wifi_stats.stage, nw_wifi_stats.last_err,
             nw_wifi_stats.scans, nw_wifi_stats.bss_seen,
             gCeIrqCount, gCeMaskedMask, gNetStarted ? 1u : 0u,
             static_cast<unsigned long long>(gDma.liveBytes >> 10),
             static_cast<unsigned long long>(gDma.peakBytes >> 10),
             gDma.oomCount, ms.smp2p_bits);
    snprintf(cheeseburger_wifi_qrtr, sizeof(cheeseburger_wifi_qrtr),
             "CB WIFI3 qrtr=%u/%u v=%u t=%u cmd=%u svc=0x%x/0x%x wlfw=%u tftp=%u/%u/%u rmt=%u/%u/%u",
             nw_qrtr_diag[0], nw_qrtr_diag[1], nw_qrtr_diag[2], nw_qrtr_diag[3],
             nw_qrtr_diag[4], nw_qrtr_diag[5], nw_qrtr_diag[6], nw_qrtr_diag[7],
             gTqftp.rrqCnt, gTqftp.doneCnt, gTqftp.errCnt,
             gRmtfs.openCnt, gRmtfs.allocCnt, gRmtfs.iovecCnt);
}

static uint64_t currentUiFrames() {
    uint64_t f = 0;
    if (&p20_display_frames) {
        uint64_t pf = p20_display_frames;
        if (pf > f) f = pf;
    }
    if (&native_legacy_frame_count) {
        uint64_t lf = native_legacy_frame_count;
        if (lf > f) f = lf;
    }
    return f;
}

static bool waitForDesktopReady(const CbModemStatus &ms) {
    uint32_t waitUi = 1;
    PE_parse_boot_argn("cb-wifi-wait-ui", &waitUi, sizeof(waitUi));
    if (waitUi == 0) {
        uint32_t delaySec = 15;
        PE_parse_boot_argn("cb-wifi-delay", &delaySec, sizeof(delaySec));
        if (delaySec < 1) delaySec = 1;
        if (delaySec > 120) delaySec = 120;
        wifiLogfImpl(6, "boot-gate: fixed delay %us (cb-wifi-wait-ui=0)", delaySec);
        updateDiag(0, 0, 0, 0, 0, ms);
        for (uint32_t s = 0; s < delaySec; ++s) IOSleep(1000);
        return true;
    }

    uint32_t waitMax = 240;
    PE_parse_boot_argn("cb-wifi-wait-max", &waitMax, sizeof(waitMax));
    if (waitMax < 10) waitMax = 10;
    if (waitMax > 300) waitMax = 300;
    uint32_t settleSec = 60;
    PE_parse_boot_argn("cb-wifi-settle", &settleSec, sizeof(settleSec));
    if (settleSec > 180) settleSec = 180;

    wifiLogfImpl(6, "boot-gate: waiting for desktop frames (max=%us settle=%us)", waitMax, settleSec);
    updateDiag(0, 0, 0, 0, 0, ms);

    uint64_t startMs = monoMs();
    uint64_t maxMs = uint64_t(waitMax) * 1000ULL;
    bool uiSeen = false;
    while (monoMs() - startMs < maxMs) {
        if (currentUiFrames() >= 2) {
            uiSeen = true;
            break;
        }
        IOSleep(500);
    }
    uint64_t waitedMs = monoMs() - startMs;
    if (!uiSeen) {
        wifiLogfImpl(4, "boot-gate: timeout after %llums (frames=%llu < 2); aborting wifi to protect boot",
                     static_cast<unsigned long long>(waitedMs),
                     static_cast<unsigned long long>(currentUiFrames()));
        return false;
    }
    wifiLogfImpl(6, "boot-gate: desktop live after %llums (frames=%llu); settling %us",
                 static_cast<unsigned long long>(waitedMs),
                 static_cast<unsigned long long>(currentUiFrames()),
                 settleSec);
    for (uint32_t s = 0; s < settleSec; ++s) IOSleep(1000);
    return true;
}

static void wifiWorkerThread(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "wifi");

    uint32_t maxStage = 99;
    PE_parse_boot_argn("cb-wifi-max", &maxStage, sizeof(maxStage));
    uint32_t touchSmmu = 0;
    PE_parse_boot_argn("cb-wifi-smmu", &touchSmmu, sizeof(touchSmmu));

    loadAndPublishMac();
    CbModemStatus ms{};
    if (!waitForDesktopReady(ms)) {
        updateDiag(0, -10, 0, 0, 0, ms);
        return;
    }

    uint32_t railsMask = 0;
    int smmuSids = 0, irqsAttached = 0;
    updateDiag(1, 0, 0, 0, 0, ms);
    wifiLogfImpl(6, "stage 1: SCM + RPM-GLINK + WCN3990 LDOs");
    if (maxStage < 1) return;

    // Stage 1: Init SCM scratch + RPM-GLINK + 4 PM8998 WCN3990 LDOs
    if (!initScmScratch() || !gRpm.connect()) {
        updateDiag(1, -1, 0, 0, 0, ms);
        wifiLogfImpl(3, "stage 1 failed: SCM or RPM-GLINK init");
        return;
    }

    struct LdoSpec { uint32_t id, uv; };
    static const LdoSpec kLdos[4] = {
        { 5,  800000 },  // vdd-0.8-cx-mx
        { 7,  1800000 }, // vdd-1.8-xo
        { 17, 1304000 }, // vdd-1.3-rfa
        { 25, 3312000 }, // vdd-3.3-ch0
    };
    for (int i = 0; i < 4; ++i) {
        if (gRpm.request(0x616f646cu, kLdos[i].id, 0x00007675u, kLdos[i].uv) == 0 &&
            gRpm.request(0x616f646cu, kLdos[i].id, 0x6e657773u, 1) == 0) {
            railsMask |= (1u << i);
        }
    }
    if (gRpm.request(0x616b6c63u, 5, 0x62636370u, 1) == 0) {
        railsMask |= (1u << 4);
    }
    updateDiag(2, 0, railsMask, 0, 0, ms);
    wifiLogfImpl(6, "stage 2: LDOs rails=0x%x smmu=%u", railsMask, touchSmmu);
    if (maxStage < 2) return;

    // Stage 2: ANOC2 SMMU (default HYP bypass)
    if (touchSmmu) {
        smmuSids = configureAnoc2SmmuBypass();
    } else {
        smmuSids = -2;
    }
    updateDiag(3, 0, railsMask, smmuSids, 0, ms);
    if (maxStage < 3) return;

    // Enable in-kernel QRTR servers BEFORE MPSS boot & nw_wifi_start() so MPSS/WCN3990
    // immediately receive rmtfs / tqftpserv / pd-mapper responses during early handshake.
    uint32_t srvFlag = 1;
    PE_parse_boot_argn("cb-wifi-srv", &srvFlag, sizeof(srvFlag));
    if (srvFlag != 0) {
        gRmtfs.glinkTx = cb_modem_glink_tx;
        gRmtfs.scmAssign = scmAssignMemImpl;
        gRmtfs.logf = wifiLogfImpl;

        gTqftp.glinkTx = cb_modem_glink_tx;
        gTqftp.logf = wifiLogfImpl;

        gPdMapper.glinkTx = cb_modem_glink_tx;
        gPdMapper.logf = wifiLogfImpl;

        gQrtrSrvEnabled = true;
    }

    // Stage 3: Boot MSM8998 MPSS Q6v5 + open SMEM GLINK "IPCRTR"
    wifiLogfImpl(6, "stage 3: booting MPSS Q6v5 + SMEM GLINK (qrtr_srv=%u)", gQrtrSrvEnabled ? 1u : 0u);
    CbModemCallbacks mcb = {
        .rpm_send = rpmSendBridge,
        .scm_assign = scmAssignMemImpl,
        .logf = wifiLogfImpl,
    };
    int mrc = cb_modem_boot_and_glink_start(&mcb, &ms);
    updateDiag(4, mrc, railsMask, smmuSids, 0, ms);
    if (mrc != 0) {
        wifiLogfImpl(3, "stage 3 failed: MPSS rc=%d stg=%u err=%d", mrc, ms.stage, ms.err);
        return;
    }
    wifiLogfImpl(6, "stage 3 ok: MPSS booted glink_open=%u", ms.glink_open);
    if (&cheeseburger_bootlog_step) cheeseburger_bootlog_step("wifi-s3-ok");
    if (maxStage < 4) return;

    // Stage 4: Map WCN3990 MMIO + zero-VM-impact reserved no-map WC DMA arena + optional CE SPIs
    wifiLogfImpl(6, "stage 4: mapping WCN3990 MMIO + reserved no-map WC DMA arena");
    if (!mapWin(gWcnMmio, kWcnMmioPa, kWcnMmioSz)) {
        updateDiag(5, -51, railsMask, smmuSids, 0, ms);
        wifiLogfImpl(3, "stage 4 failed: WCN3990 MMIO map @0x%llx", kWcnMmioPa);
        return;
    }
    if (!gDma.init()) {
        updateDiag(5, -52, railsMask, smmuSids, 0, ms);
        wifiLogfImpl(3, "stage 4 failed: DMA arena init");
        return;
    }
    mapWin(gGicd, kGicdPa, kGicdSz);

    uint32_t useIrq = 0;
    PE_parse_boot_argn("cb-wifi-irq", &useIrq, sizeof(useIrq));
    if (useIrq && &armcpu_spi_attach) {
        for (int i = 0; i < kCeCount; ++i) {
            uint32_t rb = 0; uint64_t route = 0;
            if (armcpu_spi_attach(32u + kCeSpis[i], false, ceIrqHandler,
                                  reinterpret_cast<void *>(uintptr_t(i)), &rb, &route) == kIOReturnSuccess) {
                irqsAttached++;
            }
        }
    }
    nw_wifi_irq_mode((useIrq && irqsAttached == kCeCount) ? 1 : 0);
    wifiLogfImpl(6, "stage 4 ok: mmio+dma ready irq_attached=%d", irqsAttached);
    if (&cheeseburger_bootlog_step) cheeseburger_bootlog_step("wifi-s4-ok");
    if (maxStage < 5) return;

    // Stage 5: Configure SNOC + start Ath10kWifi
    wifiLogfImpl(6, "stage 5: starting Ath10kWifi (irq_mode=%d)", (useIrq && irqsAttached == kCeCount) ? 1 : 0);
    struct nw_snoc_ops sops = {};
    sops.mmio_pa = kWcnMmioPa;
    sops.mmio_va = const_cast<uint32_t *>(gWcnMmio.va);
    sops.mmio_len = kWcnMmioSz;
    sops.ce_irq_base = kCeIrqBase;
    sops.ce_irq_count = kCeCount;
    sops.scm_assign_mem = snocScmAssignBridge;
    sops.glink_tx = glinkTxBridge;
    sops.glink_poll = glinkPollBridge;
    sops.glink_ctx = nullptr;
    nw_snoc_configure(&sops);

    gBoard.bar = const_cast<uint32_t *>(gWcnMmio.va);
    gBoard.bar_len = kWcnMmioSz;
    gBoard.irq_base = kCeIrqBase;

    static const struct nw_control_transport kCtlTransport = {
        nullptr, wifiCtlSend, wifiCtlWake
    };
    nw_wifi_control_transport_set(&kCtlTransport);

    nw_wifi_set_platform(&gPlat);
    if (&cheeseburger_bootlog_step) cheeseburger_bootlog_step("wifi-s5-in");
    int wrc = nw_wifi_start(&gPlat, &gBoard);
    cb_modem_get_status(&ms);
    updateDiag(6, wrc, railsMask, smmuSids, irqsAttached, ms);
    if (wrc != 0 || __atomic_load_n(&gHalted, __ATOMIC_ACQUIRE)) {
        wifiLogfImpl(3, "stage 5 failed: nw_wifi_start rc=%d halted=%u", wrc, gHalted ? 1u : 0u);
        return;
    }
    if (&cheeseburger_bootlog_step) cheeseburger_bootlog_step("wifi-s5-ok");
    wifiLogfImpl(6, "stage 5 ok: Ath10kWifi up, entering worker loop");

    // Stage 6: Steady-state worker loop with sheng-style 2 ms preemption fairness guard
    uint64_t lastDiagMs = 0;
    uint64_t sliceStarted = 0;
    bool ssrLogged = false;
    for (;;) {
        if (__atomic_load_n(&gHalted, __ATOMIC_ACQUIRE)) {
            cb_modem_get_status(&ms);
            updateDiag(gNetStarted ? 8 : 7, -99, railsMask, smmuSids, irqsAttached, ms);
            return;
        }

        uint32_t rxBefore = gRxPktCount;
        cb_modem_glink_poll(glinkRxBridge);
        drainPendingIrqs();
        int busy = nw_wifi_step();
        if (gRxPktCount != rxBefore) {
            busy = 1;
        }

        if (!gNetStarted && nw_wifi_stats.stage >= 3) {
            struct nw_wifi_status st{};
            nw_wifi_status_get(&st);
            const uint8_t *mac = (st.mac[0] | st.mac[1] | st.mac[2] | st.mac[3] | st.mac[4] | st.mac[5])
                ? st.mac : gBoardMac;
            gNetStarted = true;
            sheng_wifi_net_start(mac);
            if (&cheeseburger_bootlog_step) cheeseburger_bootlog_step("wifi-net-ok");
            wifiLogfImpl(6, "WifiNet started en0 mac=%02x:%02x:%02x:%02x:%02x:%02x",
                         mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        }

        uint64_t nowMs = monoMs();
        if (nowMs - lastDiagMs >= 1000) {
            lastDiagMs = nowMs;
            cb_modem_get_status(&ms);
            if (!ssrLogged) {
                char ssr[128] = {};
                if (cb_modem_read_ssr_reason(ssr, sizeof(ssr)) > 0) {
                    ssrLogged = true;
                    wifiLogfImpl(4, "modem SMEM421 SSR: %s", ssr);
                }
            }
            updateDiag(gNetStarted ? 8 : 7, 0, railsMask, smmuSids, irqsAttached, ms);
        }

        if (busy || __atomic_load_n(&gPendingCeMask, __ATOMIC_ACQUIRE)) {
            uint64_t nowNs = monoNs();
            if (!sliceStarted) {
                sliceStarted = nowNs;
            } else if (nowNs - sliceStarted >= 2000000ULL) {
                thread_yield_to_preemption();
                sliceStarted = 0;
            }
            continue;
        }

        sliceStarted = 0;
        unsigned maxWait = gTqftp.hasActiveSession() ? 1u : 10u;
        unsigned waitMs = nw_wifi_wait_ms(maxWait);
        if (waitMs > 0) {
            uint64_t dl = 0;
            clock_interval_to_deadline(waitMs, kMillisecondScale, &dl);
            assert_wait_deadline(&gWakeEvent, THREAD_UNINT, dl);
            if (!__atomic_load_n(&gPendingCeMask, __ATOMIC_ACQUIRE))
                thread_block(THREAD_CONTINUE_NULL);
            else
                clear_wait(current_thread(), THREAD_AWAKENED);
        }
    }
}

} // namespace

// Hooks called by WifiNet.cpp
extern "C" void native_wifi_logf(int level, const char *fmt, ...) {
    char buf[160];
    va_list ap; va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    wifiRecordLine(level, buf);
}

extern "C" int sheng_wifi_file(const char *name, const uint8_t **data, size_t *size) {
    return platFwGet(name, data, size);
}

extern "C" void sheng_wifi_wake(void) {
    thread_wakeup(&gWakeEvent);
}

extern "C" void cheeseburger_wifi_probe(void) {
    // Temporarily disabled while WCN3990 CE2 post-desktop hang is paused.
    // To re-enable, uncomment the cb-wifi boot-arg gate below and pack with --kernel-arg cb-wifi=1.
    // uint32_t en = 0;
    // PE_parse_boot_argn("cb-wifi", &en, sizeof(en));
    // if (en != 1) return;
    // thread_t t = nullptr;
    // if (kernel_thread_start(wifiWorkerThread, nullptr, &t) == KERN_SUCCESS) {
    //     thread_deallocate(t);
    // }
    (void)&wifiWorkerThread;
}
