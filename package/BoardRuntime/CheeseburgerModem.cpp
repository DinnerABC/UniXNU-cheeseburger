// SPDX-License-Identifier: BSD-2-Clause-Patent
// MSM8998 MPSS Q6v5 boot + APSS<->MPSS SMEM GLINK ("IPCRTR") transport.
#include "CheeseburgerModem.h"
#include "CheeseburgerModemFat.h"
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/locks.h>
#include <stdint.h>
#include <string.h>

extern "C" void cheeseburger_bootlog_step(const char *) __attribute__((weak_import));

namespace {

static inline void mdmStep(const char *tag) {
    if (&cheeseburger_bootlog_step) cheeseburger_bootlog_step(tag);
}

constexpr uint64_t kSmemBase     = 0x86000000ULL;
constexpr uint32_t kSmemSize     = 0x00200000U;
constexpr uint64_t kGccBase      = 0x00100000ULL;
constexpr uint32_t kGccSize      = 0x00090000U;
constexpr uint64_t kAxiBase      = 0x01f60000ULL;
constexpr uint32_t kAxiSize      = 0x00020000U;
constexpr uint64_t kQ6Base       = 0x04080000ULL;
constexpr uint32_t kQ6Size       = 0x00001000U;
constexpr uint64_t kRmbBase      = 0x04180000ULL;
constexpr uint32_t kRmbSize      = 0x00001000U;
constexpr uint64_t kApcsIpcBase  = 0x17911000ULL;
constexpr uint32_t kApcsIpcSize  = 0x00001000U;

constexpr uint64_t kModemPhys    = 0x8d000000ULL;
constexpr uint32_t kModemSize    = 0x07000000U;
constexpr uint64_t kMetaPhys     = 0x944f0000ULL; // 64 KiB no-map slot in unused pil_video_region (0x94000000..0x94500000)
constexpr uint32_t kMetaSize     = 0x00010000U;
constexpr uint64_t kMbaPhys      = 0x94500000ULL;
constexpr uint32_t kMbaSize      = 0x00200000U;
constexpr uint64_t kTcsrMutex3   = 0x01f43000ULL; // SMEM HW spinlock (tcsr_mutex 3, msm8998.dtsi)

constexpr int kVmidHlos = 3;
constexpr int kVmidMss  = 15;
constexpr int kPermRw   = 6;

// SMEM GLINK items for APSS(0)<->Modem(1)
constexpr uint16_t kSmemGlinkDesc = 478;
constexpr uint16_t kSmemGlinkTx   = 479;
constexpr uint16_t kSmemGlinkRx   = 480;
constexpr uint32_t kGlinkFifoSz   = 16384;

// SMEM SMP2P items for APSS(0)<->Modem(1) (msm8998.dtsi: qcom,smem = <435>, <428>, mboxes = <&apcs_glb 14>)
constexpr uint16_t kSmemSmp2pIn   = 435;
constexpr uint16_t kSmemSmp2pOut  = 428;
constexpr uint32_t kSmp2pMagic    = 0x504d5324u; // "$SMP"

// GLINK commands
enum GlinkCmd : uint16_t {
    kCmdVersion = 0, kCmdVersionAck = 1, kCmdOpen = 2, kCmdClose = 3,
    kCmdOpenAck = 4, kCmdIntent = 5, kCmdRxDone = 6, kCmdIntentReq = 7,
    kCmdIntentReqAck = 8, kCmdTxData = 9, kCmdCloseAck = 11,
    kCmdTxDataCont = 12, kCmdReadNotify = 13, kCmdRxDoneReuse = 14,
    kCmdSignals = 15
};

struct RegWin {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *va = nullptr;
    uint8_t *bytes() const { return reinterpret_cast<uint8_t *>(const_cast<uint32_t *>(va)); }
};

static bool mapWin(RegWin &w, uint64_t pa, uint32_t sz, IOOptionBits cache = kIOMapInhibitCache) {
    IODeviceMemory *m = IODeviceMemory::withRange(pa, sz);
    w.map = m ? m->map(kIOMapAnywhere | cache) : nullptr;
    OSSafeReleaseNULL(m);
    w.va = w.map ? reinterpret_cast<volatile uint32_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
}

static void unmapWin(RegWin &w) {
    w.va = nullptr;
    OSSafeReleaseNULL(w.map);
}

static inline void flushRange(const void *p, size_t len) {
    __asm__ volatile("dsb sy" ::: "memory");
    uintptr_t a = reinterpret_cast<uintptr_t>(p) & ~uintptr_t(63);
    uintptr_t end = reinterpret_cast<uintptr_t>(p) + len;
    for (; a < end; a += 64)
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

static bool writePhysChunked(uint64_t phys, const void *src, size_t len) {
    const uint8_t *p = static_cast<const uint8_t *>(src);
    constexpr size_t kChunk = 0x200000u; // 2 MiB max IODeviceMemory map at a time
    while (len) {
        uint64_t pagePa = phys & ~uint64_t(4095u);
        size_t pageOff = size_t(phys - pagePa);
        size_t n = kChunk - pageOff;
        if (n > len) n = len;
        uint32_t mapSz = uint32_t((pageOff + n + 4095u) & ~size_t(4095u));
        RegWin w;
        if (!mapWin(w, pagePa, mapSz, kIOMapWriteCombineCache)) return false;
        memcpy(w.bytes() + pageOff, p, n);
        flushRange(w.bytes() + pageOff, n);
        unmapWin(w);
        phys += n;
        p += n;
        len -= n;
    }
    return true;
}

static bool zeroPhysChunked(uint64_t phys, size_t len) {
    constexpr size_t kChunk = 0x200000u;
    while (len) {
        uint64_t pagePa = phys & ~uint64_t(4095u);
        size_t pageOff = size_t(phys - pagePa);
        size_t n = kChunk - pageOff;
        if (n > len) n = len;
        uint32_t mapSz = uint32_t((pageOff + n + 4095u) & ~size_t(4095u));
        RegWin w;
        if (!mapWin(w, pagePa, mapSz, kIOMapWriteCombineCache)) return false;
        memset(w.bytes() + pageOff, 0, n);
        flushRange(w.bytes() + pageOff, n);
        unmapWin(w);
        phys += n;
        len -= n;
    }
    return true;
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

static inline uint16_t le16(const uint8_t *p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }
static inline uint32_t le32(const uint8_t *p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
static inline void put16(uint8_t *p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
static inline void put32(uint8_t *p, uint32_t v) {
    p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
}
static inline uint32_t align8(uint32_t n) { return (n + 7u) & ~7u; }

static CbModemCallbacks gCb;
static CbModemStatus gSt;
static IOLock *gGlinkLock = nullptr;

// Retained SMEM + APCS IPC mappings for live GLINK
static RegWin gSmem, gIpc;
static uint32_t gPartOff = 0, gPartSz = 0, gPartLine = 64;

// GLINK SMEM state
struct GlinkState {
    uint32_t descOff = 0;
    uint32_t txFifoOff = 0, txFifoLen = 0;
    uint32_t rxFifoOff = 0, rxFifoLen = 0;
    bool verAck = false;
    bool localOpenAck = false;
    bool remoteOpen = false;
    bool intentsSent = false;
    uint16_t localCid = 1;
    uint16_t remoteCid = 0;
    struct RIntent { uint32_t id; uint32_t size; bool busy; };
    RIntent rIntents[32] = {};
    uint8_t rxAsm[16384] = {};
    uint32_t rxAsmLen = 0;
    uint32_t rxAsmIntent = 0;
    bool active = false;
} gGlink;

static inline void glinkKick() {
    wr32(gIpc, 0x08, 1u << 15); // APCS IPC bit 15 = MPSS SMEM GLINK doorbell
}

static inline void smp2pKick() {
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(gIpc, 0x08, 1u << 14); // APCS IPC bit 14 = MPSS SMP2P doorbell (msm8998.dtsi)
}

static struct {
    uint32_t outOff = 0;
    bool negotiated = false;
    bool ssr = false;
    bool ack = false;
    bool ipaAnswered = false;
    bool handoverDone = false;
    uint32_t lastBits = 0xffffffffu;
    uint32_t lastIpa = 0xffffffffu;
} gSmp2p;

// Find or allocate uncached item in APSS(0)<->Modem(1) SMEM private partition
static bool smemFindItem(uint16_t item, uint32_t &outOff, uint32_t &outSz) {
    if (!gPartOff || gPartSz < 32) return false;
    const uint8_t *p = gSmem.bytes() + gPartOff;
    if (le32(p) != 0x54525024u) return false;
    uint32_t uncached = le32(p + 12);
    if (uncached < 32 || uncached > gPartSz) return false;
    uint32_t pos = 32;
    while (pos + 16 <= uncached) {
        const uint8_t *e = p + pos;
        if (le16(e) != 0xa5a5u) return false;
        uint16_t id = le16(e + 2);
        uint32_t n = le32(e + 4);
        uint16_t pad = le16(e + 8);
        uint16_t gap = le16(e + 10);
        if (!n || (n & 7u) || pos + 16 + gap + n > uncached) return false;
        if (id == item) {
            outOff = gPartOff + pos + 16 + gap;
            outSz = n - pad;
            return true;
        }
        pos += 16 + gap + n;
    }
    // Also scan cached entries (grow downwards from end of partition; data precedes header)
    uint32_t cached = le32(p + 16);
    uint32_t line = gPartLine >= 8 ? gPartLine : 64u;
    uint32_t hdrSz = (16u + line - 1u) & ~(line - 1u);
    if (cached >= uncached && cached <= gPartSz) {
        uint32_t cpos = gPartSz;
        while (cpos > cached && cpos - cached >= hdrSz) {
            uint32_t at = cpos - hdrSz;
            const uint8_t *e = p + at;
            if (le16(e) != 0xa5a5u) break;
            uint16_t id = le16(e + 2);
            uint32_t n = le32(e + 4);
            uint16_t pad = le16(e + 8);
            if (!n || n > at - cached || pad > n) break;
            if (id == item) {
                outOff = gPartOff + at - n;
                outSz = n - pad;
                return true;
            }
            cpos = at - n;
        }
    }
    return false;
}

static bool smemAllocItem(uint16_t item, uint32_t size, uint32_t &outOff, uint32_t &outSz) {
    if (smemFindItem(item, outOff, outSz)) return true;
    if (!gPartOff || gPartSz < 64) return false;
    RegWin mtx;
    bool locked = false;
    if (mapWin(mtx, kTcsrMutex3, 0x1000)) {
        for (unsigned tries = 0; tries < 2000; ++tries) {
            wr32(mtx, 0, 1u); // HLOS_PID = 1
            if (rd32(mtx, 0) == 1u) { locked = true; break; }
            IODelay(5);
        }
    }
    auto unlockMtx = [&]() {
        if (locked) { __asm__ volatile("dsb sy" ::: "memory"); wr32(mtx, 0, 0u); }
        unmapWin(mtx);
    };
    if (smemFindItem(item, outOff, outSz)) { unlockMtx(); return true; }
    uint8_t *p = gSmem.bytes() + gPartOff;
    if (le32(p) != 0x54525024u) { unlockMtx(); return false; }
    uint32_t uncached = le32(p + 12);
    uint32_t cached = le32(p + 16);
    uint32_t aligned = align8(size);
    if (uncached < 32 || uncached + 16 + aligned > cached) { unlockMtx(); return false; }

    uint8_t *e = p + uncached;
    put16(e + 0, 0xa5a5u);
    put16(e + 2, item);
    put32(e + 4, aligned);
    put16(e + 8, uint16_t(aligned - size));
    put16(e + 10, 0);
    put32(e + 12, 0);
    memset(e + 16, 0, aligned);
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(gSmem, gPartOff + 12, uncached + 16 + aligned);
    outOff = gPartOff + uncached + 16;
    outSz = size;
    unlockMtx();
    return true;
}

static void smp2pCreate() {
    uint32_t outOff = 0, outSz = 0;
    if (!smemAllocItem(kSmemSmp2pOut, 20u + 16u * 20u, outOff, outSz) || outSz < 20u + 16u * 20u)
        return;
    memset(gSmem.bytes() + outOff, 0, 20u + 16u * 20u);
    wr32(gSmem, outOff + 0, kSmp2pMagic);
    wr32(gSmem, outOff + 4, 1u << 8);             // SSR_ACK feature, version=0 until header ready
    wr32(gSmem, outOff + 8, 0u | (1u << 16));     // local_pid=0 (APSS), remote_pid=1 (MPSS)
    wr32(gSmem, outOff + 12, 16u);                // total=16, valid=0
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(gSmem, outOff + 4, 2u | (1u << 8));      // version=2, SSR_ACK
    smp2pKick();

    static const char kNames[2][16] = { "master-kernel", "ipa" };
    for (uint32_t e = 0; e < 2; ++e) {
        memcpy(gSmem.bytes() + outOff + 20u + 20u * e, kNames[e], 16);
        wr32(gSmem, outOff + 36u + 20u * e, 0u);
        __asm__ volatile("dsb sy" ::: "memory");
        wr32(gSmem, outOff + 12, 16u | ((e + 1u) << 16));
    }
    smp2pKick();
    gSmp2p.outOff = outOff;
}

static void smp2pPoll() {
    if (!gSmem.va || !gPartOff) return;
    uint32_t inOff = 0, inSz = 0;
    if (!smemFindItem(kSmemSmp2pIn, inOff, inSz) || inSz < 20u) return;
    if (rd32(gSmem, inOff + 0) != kSmp2pMagic) return;

    uint32_t inWord = rd32(gSmem, inOff + 4);
    uint32_t inVer  = inWord & 0xffu;
    uint32_t inFlags = rd32(gSmem, inOff + 16);
    uint32_t valid = rd32(gSmem, inOff + 12) >> 16;
    uint32_t out = gSmp2p.outOff;

    if (out && !gSmp2p.negotiated) {
        uint32_t outWord = rd32(gSmem, out + 4);
        uint32_t outVer  = outWord & 0xffu;
        if (inVer == outVer) {
            uint32_t feat = (outWord >> 8) & (inWord >> 8);
            wr32(gSmem, out + 4, outVer | (feat << 8));
            gSmp2p.ssr = (feat & 1u) != 0;
            gSmp2p.negotiated = true;
            if (gCb.logf) gCb.logf(6, "smp2p: negotiated ver=%u feat=0x%x", outVer, feat);
        } else if (inVer && inVer < outVer) {
            wr32(gSmem, out + 4, inVer | (outWord & ~0xffu));
            smp2pKick();
            if (gCb.logf) gCb.logf(6, "smp2p: lowered ver=%u", inVer);
        }
    }

    for (uint32_t e = 0; e < valid && e < 16u; ++e) {
        char name[17] = {};
        memcpy(name, gSmem.bytes() + inOff + 20u + 20u * e, 16);
        uint32_t val = rd32(gSmem, inOff + 36u + 20u * e);
        if (strcmp(name, "slave-kernel") == 0) {
            gSt.smp2p_bits = val;
            if (val != gSmp2p.lastBits) {
                gSmp2p.lastBits = val;
                if (gCb.logf) gCb.logf(6, "smp2p: slave-kernel=0x%x (fatal=%u rdy=%u ho=%u)",
                                       val, val & 1u, (val >> 1) & 1u, (val >> 2) & 1u);
            }
            if ((val & 4u) && !gSmp2p.handoverDone && gCb.rpm_send) {
                gSmp2p.handoverDone = true;
                // Withdraw proxy votes at handover per Linux qcom_q6v5_mss.c & Trogdor-ipadOS
                gCb.rpm_send(0x306b6c63u, 1, 0x54415453u, 0); // ModemQDSS = 0
                gCb.rpm_send(0x306b6c63u, 0, 0x62616e45u, 0); // ModemXO = 0
                gCb.rpm_send(0x786d7772u, 0, 0x6c766c76u, 0); // mx = 0
                gCb.rpm_send(0x78637772u, 0, 0x6c766c76u, 0); // cx = 0
                if (gCb.logf) gCb.logf(6, "smp2p: handover proxy votes withdrawn");
            }
        } else if (strcmp(name, "ipa") == 0) {
            if (val != gSmp2p.lastIpa) {
                gSmp2p.lastIpa = val;
                if (gCb.logf) gCb.logf(6, "smp2p: modem ipa=0x%x", val);
            }
            if (out && (val & 1u) && !gSmp2p.ipaAnswered) {
                wr32(gSmem, out + 36u + 20u * 1u, 3u); // clock valid (bit 0) | enabled (bit 1)
                smp2pKick();
                gSmp2p.ipaAnswered = true;
                if (gCb.logf) gCb.logf(6, "smp2p: answered IPA clock query");
            }
        }
    }

    if (out && gSmp2p.negotiated && gSmp2p.ssr && ((inFlags & 1u) != 0) != gSmp2p.ack) {
        gSmp2p.ack = !gSmp2p.ack;
        uint32_t flags = rd32(gSmem, out + 16) & ~2u;
        wr32(gSmem, out + 16, flags | (gSmp2p.ack ? 2u : 0u));
        smp2pKick();
        if (gCb.logf) gCb.logf(6, "smp2p: SSR restart ack=%u", gSmp2p.ack ? 1u : 0u);
    }
}

static bool glinkTxCursor(uint32_t &head, uint32_t &tail) {
    tail = rd32(gSmem, gGlink.descOff + 0);
    head = rd32(gSmem, gGlink.descOff + 4);
    return head < gGlink.txFifoLen && tail < gGlink.txFifoLen && !(head & 7u) && !(tail & 7u);
}

static bool glinkRxCursor(uint32_t &head, uint32_t &tail) {
    tail = rd32(gSmem, gGlink.descOff + 8);
    head = rd32(gSmem, gGlink.descOff + 12);
    return head < gGlink.rxFifoLen && tail < gGlink.rxFifoLen && !(head & 7u) && !(tail & 7u);
}

static uint32_t glinkTxFree() {
    uint32_t h = 0, t = 0;
    if (!glinkTxCursor(h, t)) return 0;
    uint32_t used = (h >= t) ? (h - t) : (gGlink.txFifoLen - t + h);
    return gGlink.txFifoLen > used + 8 ? (gGlink.txFifoLen - used - 8) : 0;
}

static bool glinkWriteRaw(const uint8_t *hdr, uint32_t hdrLen, const uint8_t *pay, uint32_t payLen) {
    uint32_t total = align8(hdrLen + payLen);
    if (glinkTxFree() < total) return false;
    uint32_t h = rd32(gSmem, gGlink.descOff + 4);
    uint8_t *fifo = gSmem.bytes() + gGlink.txFifoOff;
    uint32_t len = gGlink.txFifoLen;
    auto writeBytes = [&](const uint8_t *src, uint32_t n) {
        while (n) {
            uint32_t c = (len - h < n) ? (len - h) : n;
            memcpy(fifo + h, src, c);
            h = (h + c) % len;
            src += c;
            n -= c;
        }
    };
    writeBytes(hdr, hdrLen);
    if (pay && payLen) writeBytes(pay, payLen);
    uint32_t pad = total - (hdrLen + payLen);
    if (pad) {
        uint8_t zero[8] = {};
        writeBytes(zero, pad);
    }
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(gSmem, gGlink.descOff + 4, h);
    glinkKick();
    return true;
}

static bool glinkSendCmd(uint16_t cmd, uint16_t cid, uint32_t arg, const uint8_t *pay = nullptr, uint32_t payLen = 0) {
    uint8_t hdr[8];
    put16(hdr + 0, cmd);
    put16(hdr + 2, cid);
    put32(hdr + 4, arg);
    return glinkWriteRaw(hdr, 8, pay, payLen);
}

static void glinkPeekRx(uint32_t skip, uint8_t *dst, uint32_t n) {
    uint32_t t = rd32(gSmem, gGlink.descOff + 8);
    uint32_t len = gGlink.rxFifoLen;
    const uint8_t *fifo = gSmem.bytes() + gGlink.rxFifoOff;
    uint32_t pos = (t + skip) % len;
    while (n) {
        uint32_t c = (len - pos < n) ? (len - pos) : n;
        memcpy(dst, fifo + pos, c);
        pos = (pos + c) % len;
        dst += c;
        n -= c;
    }
}

static void glinkConsumeRx(uint32_t n) {
    uint32_t t = rd32(gSmem, gGlink.descOff + 8);
    uint32_t next = (t + n) % gGlink.rxFifoLen;
    __asm__ volatile("dsb sy" ::: "memory");
    wr32(gSmem, gGlink.descOff + 8, next);
}

static void glinkAdvertiseIntents() {
    if (gGlink.intentsSent || !gGlink.remoteOpen) return;
    // Advertise 8 reusable 4096-byte RX intents on our localCid
    uint8_t buf[8 * 8];
    for (uint32_t i = 0; i < 8; ++i) {
        put32(buf + i * 8 + 0, 4096u);
        put32(buf + i * 8 + 4, i + 1u);
    }
    if (glinkSendCmd(kCmdIntent, gGlink.localCid, 8, buf, sizeof(buf))) {
        gGlink.intentsSent = true;
    }
}

static uint8_t gGlinkDeliverBuf[16384];

static int glinkStepOnce(uint8_t *rxOut, size_t rxCap, size_t *rxOutLen) {
    if (rxOutLen) *rxOutLen = 0;
    uint32_t h = 0, t = 0;
    if (!glinkRxCursor(h, t)) return -1;
    uint32_t av = (h >= t) ? (h - t) : (gGlink.rxFifoLen - t + h);
    if (av < 8) return 0;

    uint8_t hdr[16] = {};
    glinkPeekRx(0, hdr, 8);
    uint16_t cmd = le16(hdr + 0);
    uint16_t cid = le16(hdr + 2);
    uint32_t arg = le32(hdr + 4);
    uint32_t hdrLen = 8, extra = 0, chunk = 0, rem = 0;

    switch (cmd) {
    case kCmdVersion:
    case kCmdVersionAck:
    case kCmdReadNotify:
    case kCmdClose:
    case kCmdOpenAck:
    case kCmdRxDone:
    case kCmdIntentReq:
    case kCmdIntentReqAck:
    case kCmdCloseAck:
    case kCmdRxDoneReuse:
    case kCmdSignals:
        break;
    case kCmdOpen:
        if (!cid || arg < 2 || arg > 64) return -1;
        extra = arg;
        break;
    case kCmdIntent:
        if (!cid || !arg || arg > 32) return -1;
        extra = arg * 8u;
        break;
    case kCmdTxData:
    case kCmdTxDataCont:
        if (av < 16) return 0;
        glinkPeekRx(0, hdr, 16);
        hdrLen = 16;
        chunk = le32(hdr + 8);
        rem = le32(hdr + 12);
        if (!chunk || chunk > 16384u) return -1;
        extra = chunk;
        break;
    default:
        return -1;
    }

    uint32_t wire = align8(hdrLen + extra);
    if (av < wire) return 0;

    switch (cmd) {
    case kCmdVersion:
        // Echo VersionAck(version=1, features=arg & 1)
        glinkSendCmd(kCmdVersionAck, cid, arg & 1u);
        break;
    case kCmdVersionAck:
        gGlink.verAck = true;
        break;
    case kCmdOpen: {
        char name[65] = {};
        glinkPeekRx(8, reinterpret_cast<uint8_t *>(name), extra);
        name[extra < 64 ? extra : 64] = 0;
        glinkSendCmd(kCmdOpenAck, cid, 0);
        if (strcmp(name, "IPCRTR") == 0) {
            gGlink.remoteCid = cid;
            gGlink.remoteOpen = true;
            gSt.glink_open = 1;
            glinkAdvertiseIntents();
        }
        break;
    }
    case kCmdOpenAck:
        if (cid == gGlink.localCid) {
            gGlink.localOpenAck = true;
            glinkAdvertiseIntents();
        }
        break;
    case kCmdClose:
        glinkSendCmd(kCmdCloseAck, cid, 0);
        break;
    case kCmdIntent:
        if (cid == gGlink.remoteCid) {
            uint8_t ibuf[32 * 8];
            glinkPeekRx(8, ibuf, extra);
            for (uint32_t i = 0; i < arg; ++i) {
                uint32_t isz = le32(ibuf + i * 8 + 0);
                uint32_t iid = le32(ibuf + i * 8 + 4);
                for (auto &ri : gGlink.rIntents) {
                    if (ri.id == iid) { ri.size = isz; ri.busy = false; break; }
                    if (ri.id == 0) { ri.id = iid; ri.size = isz; ri.busy = false; break; }
                }
            }
        }
        break;
    case kCmdIntentReq:
        if (cid == gGlink.remoteCid) {
            glinkSendCmd(kCmdIntentReqAck, cid, 1);
            // Supply a fresh intent matching requested size
            static uint32_t nextDynId = 100;
            uint8_t pair[8];
            put32(pair + 0, arg < 4096u ? 4096u : arg);
            put32(pair + 4, ++nextDynId);
            glinkSendCmd(kCmdIntent, gGlink.localCid, 1, pair, 8);
        }
        break;
    case kCmdRxDone:
    case kCmdRxDoneReuse:
        for (auto &ri : gGlink.rIntents) {
            if (ri.id == arg) {
                if (cmd == kCmdRxDoneReuse) ri.busy = false;
                else { ri.id = 0; ri.size = 0; ri.busy = false; }
                break;
            }
        }
        break;
    case kCmdTxData:
    case kCmdTxDataCont:
        if (cid == gGlink.remoteCid) {
            if (cmd == kCmdTxData) {
                gGlink.rxAsmLen = 0;
                gGlink.rxAsmIntent = arg;
            }
            if (gGlink.rxAsmLen + chunk <= sizeof(gGlink.rxAsm)) {
                glinkPeekRx(16, gGlink.rxAsm + gGlink.rxAsmLen, chunk);
                gGlink.rxAsmLen += chunk;
            }
            if (rem == 0) {
                uint32_t doneId = gGlink.rxAsmIntent;
                uint32_t pktLen = gGlink.rxAsmLen;
                gGlink.rxAsmLen = 0;
                // Reuse our RX intent immediately
                glinkSendCmd(kCmdRxDoneReuse, gGlink.localCid, doneId);
                gSt.glink_rx_cnt++;
                glinkConsumeRx(wire);
                if (rxOut && rxOutLen && pktLen && pktLen <= rxCap) {
                    memcpy(rxOut, gGlink.rxAsm, pktLen);
                    *rxOutLen = pktLen;
                }
                return 1;
            }
        }
        break;
    case kCmdReadNotify:
        glinkKick();
        break;
    default:
        break;
    }

    glinkConsumeRx(wire);
    return 1;
}

static bool q6WaitReg(const RegWin &w, uint32_t off, uint32_t mask, uint32_t expect, uint32_t timeoutUs, bool signedErr = false) {
    for (uint32_t t = 0; t <= timeoutUs; t += 10) {
        uint32_t v = rd32(w, off);
        if (signedErr && int32_t(v) < 0) return false;
        if ((v & mask) == expect) return true;
        IODelay(10);
    }
    return false;
}

static bool enableGccClk(const RegWin &gcc, uint32_t enOff, uint32_t bit, uint32_t haltOff, bool hasHalt) {
    uint32_t v = rd32(gcc, enOff);
    wr32(gcc, enOff, v | (1u << bit));
    if (!hasHalt) { IODelay(10); return true; }
    for (unsigned i = 0; i < 1000; ++i) {
        if ((rd32(gcc, haltOff) & (1u << 31)) == 0) return true;
        IODelay(10);
    }
    return false;
}

static int scmAssignSingle(uint64_t pa, size_t sz, uint64_t &srcvm, int dstVmid) {
    int vmids[1] = { dstVmid };
    int perms[1] = { kPermRw };
    return gCb.scm_assign(pa, sz, &srcvm, vmids, perms, 1);
}

static int scmAssignShared(uint64_t pa, size_t sz, uint64_t &srcvm) {
    int vmids[2] = { kVmidHlos, kVmidMss };
    int perms[2] = { kPermRw, kPermRw };
    return gCb.scm_assign(pa, sz, &srcvm, vmids, perms, 2);
}

} // namespace

extern "C" {

int cb_modem_boot_and_glink_start(const struct CbModemCallbacks *cb, struct CbModemStatus *st) {
    memset(&gSt, 0, sizeof(gSt));
    if (!cb || !cb->rpm_send || !cb->scm_assign) {
        gSt.err = -22;
        if (st) *st = gSt;
        return -22;
    }
    gCb = *cb;
    if (!gGlinkLock) gGlinkLock = IOLockAlloc();

    auto log = [&](int lvl, const char *fmt, ...) {
        if (!gCb.logf) return;
        char buf[192];
        va_list ap; va_start(ap, fmt);
        vsnprintf(buf, sizeof(buf), fmt, ap);
        va_end(ap);
        gCb.logf(lvl, "%s", buf);
    };

    // 1. RPM modem resources: cx=512, mx=512, ModemXO=1, ModemQDSS=4
    gSt.stage = 1;
    mdmStep("mdm-s1-rpm");
    if (gCb.rpm_send(0x78637772u, 0, 0x6c766c76u, 512) != 0 ||
        gCb.rpm_send(0x786d7772u, 0, 0x6c766c76u, 512) != 0 ||
        gCb.rpm_send(0x306b6c63u, 0, 0x62616e45u, 1) != 0 ||
        gCb.rpm_send(0x306b6c63u, 1, 0x54415453u, 4) != 0) {
        gSt.err = -101;
        log(3, "modem: RPM resource vote failed");
        if (st) *st = gSt;
        return gSt.err;
    }

    // 2. Map GCC, AXI, Q6, RMB, SMEM, APCS IPC and enable 6 MSS clocks
    gSt.stage = 2;
    mdmStep("mdm-s2-clk");
    RegWin gcc, axi, q6, rmb;
    if (!mapWin(gcc, kGccBase, kGccSize) ||
        !mapWin(axi, kAxiBase, kAxiSize) ||
        !mapWin(q6, kQ6Base, kQ6Size) ||
        !mapWin(rmb, kRmbBase, kRmbSize) ||
        !mapWin(gSmem, kSmemBase, kSmemSize, kIOMapWriteCombineCache) ||
        !mapWin(gIpc, kApcsIpcBase, kApcsIpcSize)) {
        gSt.err = -102;
        log(3, "modem: MMIO map failed");
        if (st) *st = gSt;
        return gSt.err;
    }

    enableGccClk(gcc, 0x4401c, 0, 0x4401c, true);  // bimc_mss_q6_axi
    enableGccClk(gcc, 0x8a000, 0, 0x8a000, true);  // mss_cfg_ahb
    enableGccClk(gcc, 0x52004, 10, 0x38004, true); // boot_rom_ahb
    enableGccClk(gcc, 0x5200c, 2, 0, false);       // mss_gpll0_div
    enableGccClk(gcc, 0x8a03c, 0, 0x8a03c, true);  // mss_snoc_axi
    enableGccClk(gcc, 0x8a004, 0, 0x8a004, true);  // mss_mnoc_bimc_axi

    // Locate APSS(0)<->Modem(1) SMEM private partition (smem_ptable_entry is 48 bytes!)
    uint32_t toc = kSmemSize - 4096u;
    if (rd32(gSmem, toc) == 0x434f5424u) {
        uint32_t cnt = rd32(gSmem, toc + 8);
        if (cnt > 84) cnt = 84;
        for (uint32_t i = 0; i < cnt; ++i) {
            uint32_t off = toc + 32u + i * 48u;
            uint32_t poff = rd32(gSmem, off + 0);
            uint32_t psz  = rd32(gSmem, off + 4);
            uint32_t hosts = rd32(gSmem, off + 12);
            uint32_t cline = rd32(gSmem, off + 16);
            uint16_t h0 = uint16_t(hosts & 0xffffu), h1 = uint16_t(hosts >> 16);
            if (psz >= 32 && ((h0 == 0 && h1 == 1) || (h0 == 1 && h1 == 0))) {
                gPartOff = poff;
                gPartSz = psz;
                gPartLine = (cline >= 8 && cline <= 4096) ? cline : 64u;
                break;
            }
        }
    }
    log(6, "modem: SMEM part off=0x%x sz=0x%x line=%u", gPartOff, gPartSz, gPartLine);

    // 3. AXI halt + GCC_MSS_RESTART assert (ensure clean cold Q6 state)
    gSt.stage = 3;
    mdmStep("mdm-s3-axi");
    static const uint32_t kPorts[3] = { 0x3000, 0x5000, 0x4000 };
    if ((rd32(gcc, 0x79000) & 1u) == 0) {
        for (uint32_t p : kPorts) wr32(axi, p + 0, 1);
        for (uint32_t p : kPorts) {
            q6WaitReg(axi, p + 4, 1, 1, 100000);
            q6WaitReg(axi, p + 8, 1, 1, 100000);
        }
        wr32(gcc, 0x79000, 1);
        IODelay(100);
        for (uint32_t p : kPorts) q6WaitReg(axi, p + 8, 1, 1, 100000);
    }
    for (uint32_t p : kPorts) wr32(axi, p + 0, 0);

    // Pre-allocate SMEM GLINK descriptor (478), TX FIFO (479), and SMP2P outbound (428) while MPSS is in reset
    uint32_t descSz = 0, txSz = 0;
    if (gPartOff) {
        smp2pCreate();
        smemAllocItem(kSmemGlinkDesc, 32, gGlink.descOff, descSz);
        smemAllocItem(kSmemGlinkTx, kGlinkFifoSz, gGlink.txFifoOff, txSz);
        gGlink.txFifoLen = txSz;
        if (gGlink.descOff) {
            wr32(gSmem, gGlink.descOff + 0, 0);
            wr32(gSmem, gGlink.descOff + 4, 0);
            wr32(gSmem, gGlink.descOff + 8, 0);
            wr32(gSmem, gGlink.descOff + 12, 0);
        }
    }

    // 4. Mount UFS LUN 4 "modem" FAT16 partition (wait up to 8s for NativeUfs)
    gSt.stage = 4;
    mdmStep("mdm-s4-fat");
    CbModemFat::Reader *fat = static_cast<CbModemFat::Reader *>(IOMalloc(sizeof(CbModemFat::Reader)));
    if (!fat) {
        gSt.err = -103;
        if (st) *st = gSt;
        return gSt.err;
    }
    memset(fat, 0, sizeof(CbModemFat::Reader));
    bool mounted = false;
    for (unsigned waited = 0; waited < 8000; waited += 100) {
        if (native_ufs_lun_last_block(4) != 0 && fat->mount(4)) {
            mounted = true;
            break;
        }
        IOSleep(100);
    }
    if (!mounted) {
        IOFree(fat, sizeof(CbModemFat::Reader));
        gSt.err = -104;
        log(3, "modem: UFS LUN 4 modem FAT mount failed");
        if (st) *st = gSt;
        return gSt.err;
    }
    mdmStep("mdm-s4-mnt");

    // Load mba.mbn via heap buffer, then copy into 0x94500000 in <=2 MiB WC chunks
    uint8_t *mbaBuf = static_cast<uint8_t *>(IOMalloc(kMbaSize));
    if (!mbaBuf) {
        IOFree(fat, sizeof(CbModemFat::Reader));
        gSt.err = -105;
        if (st) *st = gSt;
        return gSt.err;
    }
    size_t mbaLen = 0;
    if (!fat->readFile("image", "mba.mbn", mbaBuf, kMbaSize, &mbaLen) || !mbaLen) {
        IOFree(mbaBuf, kMbaSize);
        IOFree(fat, sizeof(CbModemFat::Reader));
        gSt.err = -106;
        log(3, "modem: failed to read image/mba.mbn");
        if (st) *st = gSt;
        return gSt.err;
    }
    if (mbaLen < kMbaSize) memset(mbaBuf + mbaLen, 0, kMbaSize - mbaLen);
    mdmStep("mdm-s4-mba");
    bool mbaWritten = writePhysChunked(kMbaPhys, mbaBuf, kMbaSize);
    IOFree(mbaBuf, kMbaSize);
    if (!mbaWritten) {
        IOFree(fat, sizeof(CbModemFat::Reader));
        gSt.err = -105;
        log(3, "modem: MBA reserved RAM write failed");
        if (st) *st = gSt;
        return gSt.err;
    }
    mdmStep("mdm-s4-mdt");

    // Stage modem.mdt into dedicated no-map reserved DRAM (kMetaPhys = 0x944f0000, 64 KiB)
    // outside XNU's managed RAM so SCM MP_ASSIGN NEVER touches XNU's 1:1 physmap/Stage-2 blocks.
    uint8_t *mdtCopy = static_cast<uint8_t *>(IOMalloc(kMetaSize));
    if (!mdtCopy) {
        IOFree(fat, sizeof(CbModemFat::Reader));
        gSt.err = -107;
        if (st) *st = gSt;
        return gSt.err;
    }
    memset(mdtCopy, 0, kMetaSize);
    size_t mdtLen = 0;
    if (!fat->readFile("image", "modem.mdt", mdtCopy, kMetaSize, &mdtLen) || mdtLen < 52 ||
        memcmp(mdtCopy, "\x7f""ELF", 4) != 0) {
        IOFree(mdtCopy, kMetaSize);
        IOFree(fat, sizeof(CbModemFat::Reader));
        gSt.err = -108;
        log(3, "modem: failed to read image/modem.mdt (len=%zu)", mdtLen);
        if (st) *st = gSt;
        return gSt.err;
    }
    // Copy modem.mdt into kMetaPhys via WC mapping and unmap BEFORE SCM MP_ASSIGN
    if (!writePhysChunked(kMetaPhys, mdtCopy, kMetaSize)) {
        IOFree(mdtCopy, kMetaSize);
        IOFree(fat, sizeof(CbModemFat::Reader));
        gSt.err = -109;
        log(3, "modem: metadata reserved RAM write failed");
        if (st) *st = gSt;
        return gSt.err;
    }

    // 5. Assign modem + mba to MSS, deassert GCC_MSS_RESTART, boot Q6 + MBA
    gSt.stage = 5;
    mdmStep("mdm-s5-q6");
    uint64_t modemOwner = 1ULL << kVmidHlos;
    uint64_t mbaOwner   = 1ULL << kVmidHlos;
    uint64_t metaOwner  = 1ULL << kVmidHlos;
    if (scmAssignSingle(kModemPhys, kModemSize, modemOwner, kVmidMss) != 0 ||
        scmAssignSingle(kMbaPhys, kMbaSize, mbaOwner, kVmidMss) != 0) {
        gSt.err = -110;
        log(3, "modem: SCM MP_ASSIGN mba/modem->MSS failed");
        IOFree(mdtCopy, kMetaSize);
        IOFree(fat, sizeof(CbModemFat::Reader));
        if (st) *st = gSt;
        return gSt.err;
    }
    mdmStep("mdm-s5-scm");

    wr32(gcc, 0x79000, 0); // deassert GCC_MSS_RESTART
    IODelay(100);

    // Q6v5 start sequence (exact BasebandQ6.h)
    wr32(rmb, 0x00, uint32_t(kMbaPhys));
    wr32(q6, 0x110, 0x20);
    wr32(q6, 0x14, rd32(q6, 0x14) | 7u);
    wr32(q6, 0x38, rd32(q6, 0x38) | 1u);
    q6WaitReg(q6, 0x38, 1u << 31, 0, 200);
    wr32(q6, 0x30, rd32(q6, 0x30) | (1u << 24));
    (void)rd32(q6, 0x30);
    IODelay(1);
    wr32(q6, 0x30, rd32(q6, 0x30) | (1u << 25));
    wr32(q6, 0x30, rd32(q6, 0x30) & ~(1u << 22));
    wr32(q6, 0x30, rd32(q6, 0x30) | (1u << 18) | (1u << 19));
    uint32_t memv = rd32(q6, 0x34);
    for (int bit = 28; bit >= 0; --bit) {
        memv |= (1u << bit);
        wr32(q6, 0x34, memv);
        memv = rd32(q6, 0x34);
        IODelay(1);
    }
    wr32(q6, 0x30, rd32(q6, 0x30) & ~(1u << 21));
    wr32(q6, 0x30, rd32(q6, 0x30) & ~(1u << 20));
    wr32(q6, 0x14, rd32(q6, 0x14) & ~2u);
    wr32(q6, 0x20, rd32(q6, 0x20) | 2u);
    wr32(q6, 0x14, rd32(q6, 0x14) & ~1u);

    // Wait PBLStatus == 1 (up to 1s)
    bool pblOk = false;
    for (unsigned ms = 0; ms < 1000; ++ms) {
        uint32_t pv = rd32(rmb, 0x04);
        gSt.pbl_status = pv;
        if (pv) { pblOk = (pv == 1); break; }
        IOSleep(1);
    }
    if (!pblOk) {
        gSt.err = -111;
        log(3, "modem: PBL failed status=%u", gSt.pbl_status);
        IOFree(mdtCopy, kMetaSize);
        IOFree(fat, sizeof(CbModemFat::Reader));
        if (st) *st = gSt;
        return gSt.err;
    }
    mdmStep("mdm-s5-pbl");

    // Wait MBAStatus == 1 or 2 (up to 5s)
    bool mbaOk = false;
    for (unsigned ms = 0; ms < 5000; ++ms) {
        uint32_t mv = rd32(rmb, 0x0c);
        gSt.mba_status = mv;
        if (int32_t(mv) < 0) break;
        if (mv == 1 || mv == 2) { mbaOk = true; break; }
        IOSleep(1);
    }
    if (!mbaOk) {
        gSt.err = -112;
        log(3, "modem: MBA boot failed status=0x%x", gSt.mba_status);
        IOFree(mdtCopy, kMetaSize);
        IOFree(fat, sizeof(CbModemFat::Reader));
        if (st) *st = gSt;
        return gSt.err;
    }

    // 6. Authenticate modem.mdt metadata (in no-map reserved DRAM kMetaPhys)
    gSt.stage = 6;
    if (scmAssignSingle(kMetaPhys, kMetaSize, metaOwner, kVmidMss) != 0) {
        gSt.err = -113;
        IOFree(mdtCopy, kMetaSize);
        IOFree(fat, sizeof(CbModemFat::Reader));
        if (st) *st = gSt;
        return gSt.err;
    }
    wr32(rmb, 0x18, 0); // CodeLength = 0
    wr32(rmb, 0x10, uint32_t(kMetaPhys));
    wr32(rmb, 0x08, 1); // Command = authenticate metadata
    bool metaOk = false;
    for (unsigned ms = 0; ms < 2000; ++ms) {
        uint32_t mv = rd32(rmb, 0x0c);
        gSt.mba_status = mv;
        if (int32_t(mv) < 0) break;
        if (mv == 3) { metaOk = true; break; }
        IOSleep(1);
    }
    if (!metaOk) {
        gSt.err = -114;
        log(3, "modem: metadata auth failed status=0x%x", gSt.mba_status);
        scmAssignSingle(kMetaPhys, kMetaSize, metaOwner, kVmidHlos);
        IOFree(mdtCopy, kMetaSize);
        IOFree(fat, sizeof(CbModemFat::Reader));
        if (st) *st = gSt;
        return gSt.err;
    }

    // 7. Reclaim modem -> HLOS -> Shared(HLOS+MSS) and load ELF32 PT_LOAD segments
    gSt.stage = 7;
    mdmStep("mdm-s7-elf");
    if (scmAssignSingle(kModemPhys, kModemSize, modemOwner, kVmidHlos) != 0 ||
        scmAssignShared(kModemPhys, kModemSize, modemOwner) != 0) {
        gSt.err = -115;
        IOFree(mdtCopy, kMetaSize);
        IOFree(fat, sizeof(CbModemFat::Reader));
        if (st) *st = gSt;
        return gSt.err;
    }

    uint32_t phoff = le32(mdtCopy + 28);
    uint16_t phentsz = le16(mdtCopy + 42);
    uint16_t phnum = le16(mdtCopy + 44);
    uint32_t minPaddr = 0xffffffffu;
    for (uint16_t i = 0; i < phnum; ++i) {
        if (phoff + uint32_t(i + 1) * phentsz > mdtLen) break;
        const uint8_t *ph = mdtCopy + phoff + i * phentsz;
        uint32_t ptype = le32(ph + 0), paddr = le32(ph + 12), memsz = le32(ph + 20), pflags = le32(ph + 24);
        if (ptype != 1 || memsz == 0 || ((pflags >> 24) & 7u) == 2u) continue;
        if (paddr < minPaddr) minPaddr = paddr;
    }

    uint32_t cumulative = 0;
    for (uint16_t i = 0; i < phnum; ++i) {
        if (phoff + uint32_t(i + 1) * phentsz > mdtLen) break;
        const uint8_t *ph = mdtCopy + phoff + i * phentsz;
        uint32_t ptype = le32(ph + 0), paddr = le32(ph + 12), filesz = le32(ph + 16), memsz = le32(ph + 20), pflags = le32(ph + 24);
        if (ptype != 1 || memsz == 0 || ((pflags >> 24) & 7u) == 2u) continue;
        uint32_t off = (paddr >= uint32_t(kModemPhys) && paddr - uint32_t(kModemPhys) + memsz <= kModemSize)
            ? (paddr - uint32_t(kModemPhys)) : (paddr - minPaddr);
        if (off + memsz > kModemSize) {
            gSt.err = -116;
            log(3, "modem: seg %u out of range off=0x%x memsz=0x%x", i, off, memsz);
            IOFree(mdtCopy, kMetaSize);
            IOFree(fat, sizeof(CbModemFat::Reader));
            if (st) *st = gSt;
            return gSt.err;
        }
        if (filesz > 0) {
            char fname[24];
            snprintf(fname, sizeof(fname), "modem.b%02u", i);
            uint8_t *segBuf = static_cast<uint8_t *>(IOMalloc(filesz));
            size_t got = 0;
            bool ok = segBuf && fat->readFile("image", fname, segBuf, filesz, &got) && got >= filesz &&
                      writePhysChunked(kModemPhys + off, segBuf, filesz);
            if (segBuf) IOFree(segBuf, filesz);
            if (!ok) {
                gSt.err = -117;
                log(3, "modem: failed loading image/%s (got=%zu want=%u)", fname, got, filesz);
                IOFree(mdtCopy, kMetaSize);
                IOFree(fat, sizeof(CbModemFat::Reader));
                if (st) *st = gSt;
                return gSt.err;
            }
        }
        if (memsz > filesz && !zeroPhysChunked(kModemPhys + off + filesz, memsz - filesz)) {
            gSt.err = -117;
            IOFree(mdtCopy, kMetaSize);
            IOFree(fat, sizeof(CbModemFat::Reader));
            if (st) *st = gSt;
            return gSt.err;
        }
        if (cumulative == 0) {
            wr32(rmb, 0x14, uint32_t(kModemPhys)); // CodeStart
            wr32(rmb, 0x08, 2);                    // Command = load
        }
        cumulative += memsz;
        wr32(rmb, 0x18, cumulative);
        uint32_t mv = rd32(rmb, 0x0c);
        gSt.mba_status = mv;
        if (int32_t(mv) < 0) {
            gSt.err = -118;
            log(3, "modem: MBA error during seg %u status=0x%x", i, mv);
            IOFree(mdtCopy, kMetaSize);
            IOFree(fat, sizeof(CbModemFat::Reader));
            if (st) *st = gSt;
            return gSt.err;
        }
        gSt.segs_loaded++;
    }
    IOFree(mdtCopy, kMetaSize);
    IOFree(fat, sizeof(CbModemFat::Reader));

    // 8. Assign modem to sole MSS and wait MBA authentication == 4
    gSt.stage = 8;
    mdmStep("mdm-s8-auth");
    if (scmAssignSingle(kModemPhys, kModemSize, modemOwner, kVmidMss) != 0) {
        gSt.err = -119;
        if (st) *st = gSt;
        return gSt.err;
    }
    bool authOk = false;
    for (unsigned ms = 0; ms < 10000; ++ms) {
        uint32_t mv = rd32(rmb, 0x0c);
        gSt.mba_status = mv;
        if (int32_t(mv) < 0) break;
        if (mv == 4) { authOk = true; break; }
        IOSleep(1);
    }
    unmapWin(gcc);
    unmapWin(axi);
    unmapWin(q6);
    unmapWin(rmb);
    if (!authOk) {
        gSt.err = -120;
        log(3, "modem: MBA auth failed status=0x%x", gSt.mba_status);
        if (st) *st = gSt;
        return gSt.err;
    }
    // Reclaim no-map MBA and metadata regions back to HLOS after MBA auth == 4.
    scmAssignSingle(kMbaPhys, kMbaSize, mbaOwner, kVmidHlos);
    scmAssignSingle(kMetaPhys, kMetaSize, metaOwner, kVmidHlos);

    // 9. Wait for Modem to publish SMEM GLINK RX FIFO (item 480) up to 8s
    gSt.stage = 9;
    mdmStep("mdm-s9-gl");
    uint32_t rxSz = 0;
    for (unsigned ms = 0; ms < 8000; ms += 20) {
        if (smemFindItem(kSmemGlinkRx, gGlink.rxFifoOff, rxSz) && rxSz >= 512) {
            gGlink.rxFifoLen = rxSz;
            break;
        }
        IOSleep(20);
    }
    if (!gGlink.rxFifoOff || !gGlink.descOff || !gGlink.txFifoOff) {
        gSt.err = -121;
        log(3, "modem: SMEM GLINK RX FIFO 480 not found (desc=0x%x tx=0x%x rx=0x%x)",
            gGlink.descOff, gGlink.txFifoOff, gGlink.rxFifoOff);
        if (st) *st = gSt;
        return gSt.err;
    }

    // 10. Bring up SMEM GLINK + open "IPCRTR" channel
    gSt.stage = 10;
    gGlink.active = true;
    glinkSendCmd(kCmdVersion, 1, 1); // Version 1, IntentReuse
    static const char kChan[] = "IPCRTR";
    bool sentOpen = false;
    for (unsigned ms = 0; ms < 4000; ms += 5) {
        smp2pPoll();
        IOLockLock(gGlinkLock);
        for (int k = 0; k < 16; ++k) {
            if (glinkStepOnce(nullptr, 0, nullptr) <= 0) break;
        }
        if (gGlink.verAck && !sentOpen) {
            sentOpen = true;
            glinkSendCmd(kCmdOpen, gGlink.localCid, sizeof(kChan),
                         reinterpret_cast<const uint8_t *>(kChan), sizeof(kChan));
        }
        bool ready = gGlink.localOpenAck && gGlink.remoteOpen;
        IOLockUnlock(gGlinkLock);
        if (ready) break;
        IOSleep(5);
    }

    log(6, "modem: booted! segs=%u mba=0x%x glink_open=%u ver=%u loc=%u rem=%u",
        gSt.segs_loaded, gSt.mba_status, gSt.glink_open,
        unsigned(gGlink.verAck), unsigned(gGlink.localOpenAck), unsigned(gGlink.remoteOpen));
    if (st) *st = gSt;
    return gSt.glink_open ? 0 : -122;
}

int cb_modem_glink_tx(const void *pkt, size_t len) {
    if (!gGlink.active || !pkt || !len || len > 16384u) return -22;
    IOLockLock(gGlinkLock);
    // Find a free remote intent >= len (or request one and poll briefly)
    uint32_t iid = 0;
    for (unsigned attempt = 0; attempt < 200; ++attempt) {
        for (auto &ri : gGlink.rIntents) {
            if (ri.id && !ri.busy && ri.size >= len) {
                ri.busy = true;
                iid = ri.id;
                break;
            }
        }
        if (iid) break;
        if (attempt == 0 || attempt == 50)
            glinkSendCmd(kCmdIntentReq, gGlink.remoteCid, uint32_t(len));
        for (int k = 0; k < 8; ++k) {
            if (glinkStepOnce(nullptr, 0, nullptr) <= 0) break;
        }
        IOLockUnlock(gGlinkLock);
        IOSleep(2);
        IOLockLock(gGlinkLock);
    }
    if (!iid) {
        IOLockUnlock(gGlinkLock);
        return -11; // EAGAIN
    }

    uint8_t hdr[16];
    put16(hdr + 0, kCmdTxData);
    put16(hdr + 2, gGlink.localCid);
    put32(hdr + 4, iid);
    put32(hdr + 8, uint32_t(len));
    put32(hdr + 12, 0);
    bool ok = glinkWriteRaw(hdr, 16, static_cast<const uint8_t *>(pkt), uint32_t(len));
    if (ok) gSt.glink_tx_cnt++;
    IOLockUnlock(gGlinkLock);
    return ok ? 0 : -11;
}

void cb_modem_glink_poll(void (*rx_cb)(const void *pkt, size_t len)) {
    if (!gGlink.active || !gGlinkLock) return;
    smp2pPoll();
    for (int k = 0; k < 32; ++k) {
        size_t rxLen = 0;
        IOLockLock(gGlinkLock);
        int r = glinkStepOnce(rx_cb ? gGlinkDeliverBuf : nullptr, sizeof(gGlinkDeliverBuf), &rxLen);
        IOLockUnlock(gGlinkLock);
        if (rx_cb && rxLen) {
            rx_cb(gGlinkDeliverBuf, rxLen);
        }
        if (r <= 0) break;
    }
}

void cb_modem_get_status(struct CbModemStatus *st) {
    if (st) *st = gSt;
}

// Read Qualcomm SMEM_SSR_REASON_MSS0 (item 421) from private APSS<->Modem partition
// or global SMEM heap table (offset 0x20 + item*16: {u32 allocated, u32 offset, u32 size, u32 aux}).
size_t cb_modem_read_ssr_reason(char *out, size_t cap) {
    if (!out || cap < 2 || !gSmem.va) return 0;
    out[0] = 0;
    uint32_t off = 0, sz = 0;
    if (!smemFindItem(421u, off, sz)) {
        // Fallback: global SMEM legacy table at gSmem + 0x20 + 421 * 16
        uint32_t ent = 0x20u + 421u * 16u;
        if (ent + 16u <= kSmemSize) {
            uint32_t alloc = rd32(gSmem, ent + 0);
            uint32_t gOff  = rd32(gSmem, ent + 4);
            uint32_t gSz   = rd32(gSmem, ent + 8);
            if (alloc == 1u && gOff < kSmemSize && gSz > 0 && gOff + gSz <= kSmemSize) {
                off = gOff;
                sz = gSz;
            }
        }
    }
    if (!off || !sz || off + sz > kSmemSize) return 0;
    const uint8_t *src = gSmem.bytes() + off;
    size_t n = 0;
    for (size_t i = 0; i < sz && n + 1 < cap; ++i) {
        uint8_t c = src[i];
        if (c == 0) break;
        out[n++] = (c >= 32 && c < 127) ? char(c) : ' ';
    }
    out[n] = 0;
    return n;
}

} // extern "C"
