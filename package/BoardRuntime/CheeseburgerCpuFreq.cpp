// SPDX-License-Identifier: BSD-2-Clause-Patent
// MSM8998 OSM v1/v2 CPU frequency probe and controller (fail-closed).
// Register layout and validation policy follow Qualcomm clock-osm.c and the
// pinned MSM8998 reference (OSMController.h):
//   OSM MMIO base: 0x179c0000 (0x4000), Cluster 0 (Silver) +0x0000, Cluster 1 (Gold) +0x2000
//     +0x1004 ENABLE (bit 0)
//     +0x1150 + 32*i LUT row i (i=0..39): +0 index, +4 freq (src[27:26], cores[18:16], l[7:0]),
//                                         +8 volt (mv[11:0]), +12 override, +20 spare
//     +0x1f10 PERF_STATE_DESIRED (write validated quad-core LUT index)
//   APCS PLL/RCGR registers: 0x17910000 (Silver/pwrcl), 0x17810000 (Gold/perfcl), size 0x8000
//     +0x1050 rcgr-cmd, +0x1054 rcgr-cfg, +0x6000 pll-mode, +0x6004 pll-l, +0x602c pll-status
//
// Boot-arg `cheeseburger-cpufreq=<mode>`:
//   0 (default): off
//   1: read-only probe & telemetry (OSM LUT + APCS PLL)
//   2: vote highest validated quad-core OPP on Cluster 0 (Silver)
//   3: vote highest validated quad-core OPP on both Cluster 0 (Silver) and Cluster 1 (Gold)
// Optional `cheeseburger-cpufreq-cap=<MHz>`: cap target OPP at or below this MHz.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <pexpert/pexpert.h>
#include <libkern/libkern.h>

extern "C" {
char cheeseburger_cpufreq_row[160];
volatile uint32_t cheeseburger_cpufreq_stage;
void cheeseburger_cpufreq_probe(void);
void cheeseburger_cpufreq_poll(void);
}

namespace {
constexpr uint64_t kOsmBase = 0x179c0000ULL;
constexpr uint32_t kOsmSize = 0x4000;
constexpr uint64_t kApcsBase[2] = {0x17910000ULL, 0x17810000ULL};
constexpr uint32_t kApcsSize = 0x8000;
constexpr uint32_t kXoHz = 19200000U;
constexpr uint32_t kGpllHalfHz = 300000000U;
constexpr unsigned kLutRows = 40;

struct OppEntry {
    uint32_t hz, uv, index, rawF, rawV;
};
struct LutRow {
    uint32_t rawF, rawV, state, overrideVal, spare;
};
struct ClusterState {
    OppEntry opp[kLutRows];
    LutRow rows[kLutRows];
    unsigned count;
    bool ready, fault, enabled;
    uint32_t failReason;
    int votedIdx;
    uint32_t preMHz, votedMHz, maxMHz;
    uint32_t apcsPllL, apcsPllMode, apcsPllStatus, apcsRcgrCmd, apcsRcgrCfg;
    uint32_t osmEnRaw, osmDesiredRaw;
};

IOMemoryMap *gOsmMap = nullptr;
volatile uint32_t *gOsm = nullptr;
IOMemoryMap *gApcsMap[2] = {};
volatile uint32_t *gApcs[2] = {};
ClusterState gCluster[2] = {};
unsigned gMode = 0;
uint32_t gCapMHz = 0;
bool gInited = false;

static inline uint32_t osmBase(unsigned c) { return c * 0x2000U; }
static inline uint32_t osmRd(uint32_t off) {
    uint32_t v = gOsm[off / 4];
    __asm__ volatile("dmb sy" ::: "memory");
    return v;
}
static inline void osmWr(uint32_t off, uint32_t v) {
    __asm__ volatile("dsb sy" ::: "memory");
    gOsm[off / 4] = v;
    __asm__ volatile("dsb sy" ::: "memory");
}
static inline uint32_t apcsRd(unsigned c, uint32_t off) {
    if (!gApcs[c]) return 0;
    uint32_t v = gApcs[c][off / 4];
    __asm__ volatile("dmb sy" ::: "memory");
    return v;
}
static inline void apcsWr(unsigned c, uint32_t off, uint32_t v) {
    if (!gApcs[c]) return;
    __asm__ volatile("dsb sy" ::: "memory");
    gApcs[c][off / 4] = v;
    __asm__ volatile("dsb sy" ::: "memory");
}

static uint32_t rowHz(unsigned c, uint32_t idx) {
    if (idx >= kLutRows) return 0;
    const LutRow &r = gCluster[c].rows[idx];
    if (!r.state) return 0;
    const uint32_t off = osmBase(c) + 0x1150U + 32U * idx;
    if (osmRd(off) != idx || osmRd(off + 4) != r.rawF || osmRd(off + 8) != r.rawV ||
        osmRd(off + 12) != r.overrideVal || osmRd(off + 20) != r.spare)
        return 0;
    return gCluster[c].opp[r.state - 1].hz;
}

static void readApcsDiag(unsigned c) {
    if (gOsm) {
        gCluster[c].osmEnRaw = osmRd(osmBase(c) + 0x1004U);
        gCluster[c].osmDesiredRaw = osmRd(osmBase(c) + 0x1f10U);
    }
    if (!gApcs[c]) return;
    gCluster[c].apcsRcgrCmd = apcsRd(c, 0x1050);
    gCluster[c].apcsRcgrCfg = apcsRd(c, 0x1054);
    gCluster[c].apcsPllMode = apcsRd(c, 0x6000);
    gCluster[c].apcsPllL = apcsRd(c, 0x6004) & 0xffU;
    gCluster[c].apcsPllStatus = apcsRd(c, 0x602c);
}

static bool validateCluster(unsigned c) {
    ClusterState &st = gCluster[c];
    st.count = 0;
    st.ready = false;
    st.fault = false;
    st.failReason = 0;
    st.maxMHz = 0;
    if (!gOsm) { st.failReason = 1; return false; }
    const uint32_t en = osmRd(osmBase(c) + 0x1004U);
    st.enabled = (en & 1U) != 0;
    if (!st.enabled) { st.failReason = 2; return false; }

    uint32_t lastHz = 0, lastUV = 0;
    for (unsigned i = 0; i < kLutRows; ++i) {
        const uint32_t off = osmBase(c) + 0x1150U + 32U * i;
        const uint32_t idx = osmRd(off);
        const uint32_t f = osmRd(off + 4);
        const uint32_t v = osmRd(off + 8);
        const uint32_t ov = osmRd(off + 12);
        const uint32_t sp = osmRd(off + 20);
        if (idx != i) { st.failReason = 3; return false; }
        const uint32_t cores = (f >> 16) & 7U;
        const uint32_t src = (f >> 26) & 3U;
        const uint32_t l = f & 0xffU;
        if (cores != 1U && cores != 4U) { st.failReason = 4; return false; }
        const uint64_t decodedHz = src ? (uint64_t)kXoHz * l : (uint64_t)kGpllHalfHz;
        const uint32_t uv = (v & 0xfffU) * 1000U;
        if (!decodedHz || decodedHz > 2800000000ULL) { st.failReason = 5; return false; }
        if (uv < 300000U || uv > 1500000U) { st.failReason = 6; return false; }
        const uint32_t hz = (uint32_t)decodedHz;
        if (cores != 4U) {
            st.rows[i] = {f, v, 0, ov, sp};
            continue;
        }
        if (hz < lastHz) { st.failReason = 7; return false; }
        if (uv < lastUV) { st.failReason = 8; return false; }
        if (hz == lastHz) {
            if (uv != lastUV) { st.failReason = 9; return false; }
            st.rows[i] = {f, v, st.count, ov, sp};
            continue;
        }
        st.opp[st.count++] = {hz, uv, i, f, v};
        st.rows[i] = {f, v, st.count, ov, sp};
        lastHz = hz;
        lastUV = uv;
    }
    if (!st.count) { st.failReason = 10; return false; }
    st.maxMHz = lastHz / 1000000U;
    st.ready = true;
    return true;
}

static void voteClusterMax(unsigned c) {
    ClusterState &st = gCluster[c];
    if (!st.ready || st.fault || !gOsm) return;
    const OppEntry *target = nullptr;
    for (unsigned i = 0; i < st.count; ++i) {
        const uint32_t mhz = st.opp[i].hz / 1000000U;
        if (gCapMHz && mhz > gCapMHz) continue;
        target = &st.opp[i];
    }
    if (!target) return;
    const uint32_t b = osmBase(c);
    if (!(osmRd(b + 0x1004U) & 1U) || rowHz(c, target->index) != target->hz) {
        st.fault = true;
        st.failReason = 11;
        return;
    }
    const uint32_t before = osmRd(b + 0x1f10U);
    const uint32_t beforeHz = rowHz(c, before);
    st.preMHz = beforeHz / 1000000U;
    if (!beforeHz) {
        st.fault = true;
        st.failReason = 12;
        return;
    }
    osmWr(b + 0x1f10U, target->index);
    bool ok = false;
    for (unsigned i = 0; i < 100; ++i) {
        if (osmRd(b + 0x1f10U) == target->index) { ok = true; break; }
        IODelay(10);
    }
    if (!ok) {
        if ((osmRd(b + 0x1004U) & 1U) && rowHz(c, before) == beforeHz) {
            osmWr(b + 0x1f10U, before);
        }
        st.fault = true;
        st.failReason = 13;
        return;
    }
    if (!(osmRd(b + 0x1004U) & 1U) || rowHz(c, target->index) != target->hz) {
        st.fault = true;
        st.failReason = 14;
        return;
    }
    st.votedIdx = (int)target->index;
    st.votedMHz = target->hz / 1000000U;
}

static void formatRow() {
    char *out = cheeseburger_cpufreq_row;
    const size_t cap = sizeof(cheeseburger_cpufreq_row);
    int n = snprintf(out, cap, "CPUFREQ mode=%u", gMode);
    if (n < 0) n = 0;
    for (unsigned c = 0; c < 2 && (size_t)n < cap; ++c) {
        const ClusterState &st = gCluster[c];
        readApcsDiag(c);
        const uint32_t pllMHz = (st.apcsPllL * 192U) / 10U;
        if (!gOsm) {
            n += snprintf(out + n, cap - (size_t)n, " c%u:nomap", c);
        } else if (!st.ready) {
            n += snprintf(out + n, cap - (size_t)n, " c%u:en=%u/r=%u/pll=%uMHz",
                          c, st.enabled ? 1U : 0U, st.failReason, pllMHz);
        } else {
            const uint32_t curIdx = osmRd(osmBase(c) + 0x1f10U);
            const uint32_t curMHz = rowHz(c, curIdx) / 1000000U;
            n += snprintf(out + n, cap - (size_t)n, " c%u:%u->%u/%uMHz(opp=%u,pll=%u,f=%u)",
                          c, st.preMHz, curMHz, st.maxMHz, st.count, pllMHz, st.fault ? st.failReason : 0U);
        }
    }
}
} // namespace

extern "C" void cheeseburger_cpufreq_probe(void) {
    if (gInited) return;
    gInited = true;
    unsigned mode = 0;
    PE_parse_boot_argn("cheeseburger-cpufreq", &mode, sizeof(mode));
    gMode = mode;
    PE_parse_boot_argn("cheeseburger-cpufreq-cap", &gCapMHz, sizeof(gCapMHz));
    if (!gMode) {
        snprintf(cheeseburger_cpufreq_row, sizeof(cheeseburger_cpufreq_row), "CPUFREQ mode=0");
        cheeseburger_cpufreq_stage = 0;
        return;
    }
    IODeviceMemory *m = IODeviceMemory::withRange(kOsmBase, kOsmSize);
    gOsmMap = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(m);
    gOsm = gOsmMap ? reinterpret_cast<volatile uint32_t *>(gOsmMap->getVirtualAddress()) : nullptr;

    for (unsigned c = 0; c < 2; ++c) {
        gCluster[c].votedIdx = -1;
        IODeviceMemory *am = IODeviceMemory::withRange(kApcsBase[c], kApcsSize);
        gApcsMap[c] = am ? am->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(am);
        gApcs[c] = gApcsMap[c] ? reinterpret_cast<volatile uint32_t *>(gApcsMap[c]->getVirtualAddress()) : nullptr;
        readApcsDiag(c);
    }

    // Read-only SPMI PMIC Arbiter v3 buck/FTSMPS rail scan for live CPU/GPU rail telemetry.
    if (gMode >= 1) {
        IODeviceMemory *cm = IODeviceMemory::withRange(0x800f000ULL, 0x1000);
        IOMemoryMap *coreMap = cm ? cm->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(cm);
        volatile uint32_t *core = coreMap ? reinterpret_cast<volatile uint32_t *>(coreMap->getVirtualAddress()) : nullptr;
        if (core) {
            const uint32_t ver = core[0];
            __asm__ volatile("dmb sy" ::: "memory");
            if (ver == 0x30000000U) {
                for (unsigned apid = 0; apid < 256; ++apid) {
                    const uint32_t rv = core[(0x800U + 4U * apid) / 4];
                    __asm__ volatile("dmb sy" ::: "memory");
                    if (!rv) continue;
                    const uint32_t ppid = (rv >> 8) & 0xfffU;
                    // Only inspect FTSMPS/SMPS/LDO buck-range APIDs on SID 0..5.
                    if ((ppid >> 8) > 5U) continue;
                    const unsigned obsOff = 0x8000U * apid;
                    if (obsOff >= 0x400000U) continue;
                    IODeviceMemory *om = IODeviceMemory::withRange(0x9400000ULL + (obsOff & ~0xfffULL), 0x1000);
                    IOMemoryMap *obsMap = om ? om->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
                    OSSafeReleaseNULL(om);
                    volatile uint32_t *obs = obsMap ? reinterpret_cast<volatile uint32_t *>(obsMap->getVirtualAddress()) : nullptr;
                    if (obs) {
                        const unsigned rel = obsOff & 0xfffU;
                        auto sRd = [&](uint8_t reg, uint32_t &out) -> int {
                            __asm__ volatile("dsb sy" ::: "memory");
                            obs[rel / 4] = (1U << 27) | ((uint32_t)reg << 4);
                            __asm__ volatile("dsb sy" ::: "memory");
                            for (unsigned t = 0; t < 150; ++t) {
                                const uint32_t st = obs[(rel + 0x8U) / 4];
                                __asm__ volatile("dmb sy" ::: "memory");
                                if (st & 1U) {
                                    if (st & 0xeU) return (int)st;
                                    out = obs[(rel + 0x18U) / 4] & 0xffU;
                                    return 0;
                                }
                                IODelay(1);
                            }
                            return -1;
                        };
                        uint32_t ty = 0, sub = 0, en = 0, vl = 0, vh = 0, ul = 0, uh = 0;
                        if (sRd(0x04, ty) == 0 && (ty == 0x1cU || ty == 0x03U || ty == 0x04U)) {
                            (void)sRd(0x05, sub);
                            (void)sRd(0x46, en);
                            (void)sRd(0x40, vl);
                            (void)sRd(0x41, vh);
                            int r6 = sRd(0x68, ul), r7 = sRd(0x69, uh);
                            const unsigned curMv = (vh << 8) | vl;
                            const unsigned ulsMv = (r6 == 0 && r7 == 0) ? ((uh << 8) | ul) : 0U;
                            IOLog("CB CPUFREQ spmi apid=%u ppid=%x type=%x/%x v=%umV uls=%umV en=%x\n",
                                  apid, ppid, ty, sub, curMv, ulsMv, en);
                        }
                    }
                    OSSafeReleaseNULL(obsMap);
                }
            }
        }
        OSSafeReleaseNULL(coreMap);
    }

    // Safe Gold RCGR switch + optional PLL L boost (boot-arg cheeseburger-cpufreq-gold=<MHz>).
    // Only executes from Silver (Aff1==0) so we never stall the calling core while reprogramming c1.
    if (gMode >= 3 && gApcs[1]) {
        uint64_t mpidr = 0;
        __asm__ volatile("mrs %0, mpidr_el1" : "=r"(mpidr));
        const bool onSilver = ((mpidr >> 8) & 0xffU) == 0U;
        const ClusterState &g = gCluster[1];
        if (g.apcsRcgrCfg == 0x403U && g.apcsPllMode == 7U &&
            (g.apcsPllStatus & 0x10000U) != 0U && g.apcsPllL >= 0x10U && g.apcsPllL <= 0x40U) {
            const uint32_t preCfg = g.apcsRcgrCfg;
            const uint32_t preCmd = g.apcsRcgrCmd;
            apcsWr(1, 0x1054U, 0x301U);
            apcsWr(1, 0x1050U, 0x3U);
            bool ok = false;
            for (unsigned i = 0; i < 1000; ++i) {
                if ((apcsRd(1, 0x1050U) & 1U) == 0U) { ok = true; break; }
                IODelay(1);
            }
            readApcsDiag(1);
            IOLog("CB CPUFREQ c1 rcgr switch: %x/%x->%x/%x ok=%u L=%x pll=%uMHz\n",
                  preCfg, preCmd, gCluster[1].apcsRcgrCfg, gCluster[1].apcsRcgrCmd,
                  ok ? 1U : 0U, gCluster[1].apcsPllL, (gCluster[1].apcsPllL * 192U) / 10U);
        }
        unsigned goldReqMhz = 0;
        PE_parse_boot_argn("cheeseburger-cpufreq-gold", &goldReqMhz, sizeof(goldReqMhz));
        if (onSilver && goldReqMhz > 614U &&
            (gCluster[1].apcsRcgrCfg == 0x301U || gCluster[1].apcsRcgrCfg == 0x403U) &&
            gCluster[1].apcsPllMode == 7U && (gCluster[1].apcsPllStatus & 0x10000U) != 0U) {
            const uint32_t oldL = gCluster[1].apcsPllL;
            uint32_t targetL = (goldReqMhz * 10U + 96U) / 192U;
            // Cap at MSM8998V2_PERFCL_BOOT_RATE (1728 MHz, L=0x5a) until vdd_perfcl is raised.
            if (targetL > 0x5aU) targetL = 0x5aU;
            if (targetL > oldL && oldL >= 0x18U) {
                // Step 1: park Gold RCGR on GPLL0 (cfg=0x403, cmd=0x3).
                apcsWr(1, 0x1054U, 0x403U);
                apcsWr(1, 0x1050U, 0x3U);
                bool parked = false;
                for (unsigned i = 0; i < 1000; ++i) {
                    if ((apcsRd(1, 0x1050U) & 1U) == 0U) { parked = true; break; }
                    IODelay(1);
                }
                if (parked) {
                    // Step 2: reprogram PLL_L_VAL per clock-osm.c clk_osm_setup_cluster_pll().
                    auto programL = [&](uint32_t lVal) -> bool {
                        apcsWr(1, 0x6000U, 0x0U);
                        apcsWr(1, 0x6004U, lVal);
                        apcsWr(1, 0x6000U, 0x2U);
                        (void)apcsRd(1, 0x6000U);
                        IODelay(15);
                        apcsWr(1, 0x6000U, 0x6U);
                        (void)apcsRd(1, 0x6000U);
                        IODelay(75);
                        apcsWr(1, 0x6000U, 0x7U);
                        for (unsigned t = 0; t < 500; ++t) {
                            if (apcsRd(1, 0x602cU) & 0x10000U) return true;
                            IODelay(1);
                        }
                        return false;
                    };
                    const bool locked = programL(targetL);
                    if (!locked) {
                        (void)programL(oldL);
                    }
                    // Step 3: switch Gold RCGR back to PLL_MAIN_SEL (cfg=0x301, cmd=0x3).
                    apcsWr(1, 0x1054U, 0x301U);
                    apcsWr(1, 0x1050U, 0x3U);
                    bool back = false;
                    for (unsigned i = 0; i < 1000; ++i) {
                        if ((apcsRd(1, 0x1050U) & 1U) == 0U) { back = true; break; }
                        IODelay(1);
                    }
                    readApcsDiag(1);
                    IOLog("CB CPUFREQ c1 pll boost: req=%u L=%x->%x(%uMHz) lock=%u cfg=%x back=%u st=%x\n",
                          goldReqMhz, oldL, gCluster[1].apcsPllL,
                          (gCluster[1].apcsPllL * 192U) / 10U,
                          locked ? 1U : 0U, gCluster[1].apcsRcgrCfg,
                          back ? 1U : 0U, gCluster[1].apcsPllStatus);
                } else {
                    IOLog("CB CPUFREQ c1 pll boost skipped: park timeout cfg=%x cmd=%x\n",
                          apcsRd(1, 0x1054U), apcsRd(1, 0x1050U));
                }
            }
        }
    }

    cheeseburger_cpufreq_stage = gOsm ? 1 : 0xff;
    if (gOsm) {
        const bool ok0 = validateCluster(0);
        const bool ok1 = validateCluster(1);
        if (ok0 && gMode >= 2) voteClusterMax(0);
        if (ok1 && gMode >= 3) voteClusterMax(1);
        cheeseburger_cpufreq_stage = (ok0 || ok1) ? 2 : 3;
    }
    formatRow();
    IOLog("CB %s\n", cheeseburger_cpufreq_row);
    for (unsigned c = 0; c < 2; ++c) {
        const ClusterState &st = gCluster[c];
        IOLog("CB CPUFREQ c%u raw: osmEn=%x osmDes=%x cmd=%x cfg=%x mode=%x L=%x st=%x\n",
              c, st.osmEnRaw, st.osmDesiredRaw, st.apcsRcgrCmd, st.apcsRcgrCfg,
              st.apcsPllMode, st.apcsPllL, st.apcsPllStatus);
        if (gOsm) {
            const uint32_t b = osmBase(c);
            IOLog("CB CPUFREQ c%u osm: lut0=%x/%x/%x lut1=%x/%x/%x s0=%x s16=%x s17=%x s33=%x s82=%x s83=%x fsm=%x cc0=%x\n",
                  c, osmRd(b + 0x1150U), osmRd(b + 0x1154U), osmRd(b + 0x1158U),
                  osmRd(b + 0x1170U), osmRd(b + 0x1174U), osmRd(b + 0x1178U),
                  osmRd(b + 0x300U), osmRd(b + 0x340U), osmRd(b + 0x344U),
                  osmRd(b + 0x384U), osmRd(b + 0x448U), osmRd(b + 0x44cU),
                  osmRd(b + 0x1070U), osmRd(b + 0x100cU));
        }
    }
}

extern "C" void cheeseburger_cpufreq_poll(void) {
    if (!gInited || !gMode || !gOsm) return;
    // Retry enabling/voting a cluster that was still offline at early boot.
    for (unsigned c = 0; c < 2; ++c) {
        if (!gCluster[c].ready && !gCluster[c].fault) {
            if (validateCluster(c)) {
                if ((c == 0 && gMode >= 2) || (c == 1 && gMode >= 3)) voteClusterMax(c);
            }
        }
    }
    formatRow();
}
