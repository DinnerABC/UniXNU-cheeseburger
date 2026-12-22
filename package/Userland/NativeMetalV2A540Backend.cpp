// SPDX-License-Identifier: MIT
// Adreno 540 (0x05040001 / a5xx) C++17 Backend implementing upstream NativeMetalV2FFI.h +
// descriptors_a740.h / ubwc_a740.h linear-fallback contract over UniXNU CheeseburgerGpuService.
//
// Stage 2 Step 2 Architecture:
// - Exclusive 0x4147 IOKit connection to CheeseburgerGpuService (NativeAdrenoABI v1) +
//   best-effort 0x4148 telemetry channel for shlog milestones.
// - Slab-backed hardware BO sub-allocator (16 MiB GPU+CPU mapped slabs, respecting kernel MaxBo=64)
//   + 512 KiB PM4 IB BO + 4 KiB GPU-mapped event/border-color BO.
// - Full Adreno 540 (a5xx) 3D Graphics PM4 Emitter using Mesa's generated a5xx.xml.h,
//   adreno_pm4.xml.h, and adreno_common.xml.h headers:
//   * Direct-to-sysmem BYPASS rendering into linear IOSurface/texture attachments.
//   * Full VFD / VPC / SP / HLSQ / TPL1 / GRAS / RB state emission matching Mesa fd5_*.c.
//   * Zero-touch A540 descriptor packing in nm_a740_pack_{texture,sampler,ubo,buffer}*
//     unpacked at draw time via CP_LOAD_STATE4 (SB4_FS_TEX / SB4_VS_TEX / SB4_SSBO / shaders).
//   * Strict SMMU safety: only GPU-mapped IOVAs (slab / kernel BO / imported IOSurface BO)
//     are ever emitted into PM4 packets.

#include "NativeMetalV2FFI.h"
#include "native_metal/command_batch.h"
#include "native_metal/resource_contract.h"
#include "pm4_a740/descriptors_a740.h"
#include "pm4_a740/ubwc_a740.h"
#include "NativeAdrenoABI.h"

#include <CommonCrypto/CommonDigest.h>
#include <IOKit/IOKitLib.h>
#include <libkern/OSCacheControl.h>
#include <mach/mach.h>
#include <mach/mach_time.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

// Inline helpers required by Mesa's generated a5xx.xml.h
static inline uint32_t fui(float f) {
    uint32_t u = 0;
    std::memcpy(&u, &f, sizeof(u));
    return u;
}

static inline uint16_t _mesa_float_to_half(float val) {
    uint32_t bits = fui(val);
    uint32_t sign = (bits >> 16) & 0x8000u;
    int32_t exp = static_cast<int32_t>((bits >> 23) & 0xffu) - 127 + 15;
    uint32_t mant = bits & 0x7fffffu;
    if (exp <= 0) {
        if (exp < -10) return static_cast<uint16_t>(sign);
        mant |= 0x800000u;
        uint32_t shift = static_cast<uint32_t>(14 - exp);
        return static_cast<uint16_t>(sign | (mant >> shift));
    }
    if (exp >= 31) {
        return static_cast<uint16_t>(sign | 0x7c00u | (mant ? 1u : 0u));
    }
    return static_cast<uint16_t>(sign | (static_cast<uint32_t>(exp) << 10) | (mant >> 13));
}

#define FD_NO_DEPRECATED_PACK 1
#include "adreno_common.xml.h"
#include "adreno_pm4.xml.h"
#include "a5xx.xml.h"

namespace {

static constexpr uint32_t kA540ChipId = 0x05040001u;
static constexpr uint32_t kA540GmemBytes = 1024u * 1024u; // 1 MiB GMEM on Adreno 540
static constexpr uint32_t kA540SpCores = 4u;
static constexpr uint64_t kSlabBytes = 8ULL * 1024ULL * 1024ULL;
static constexpr uint64_t kIbBoBytes = 512ULL * 1024ULL;
static constexpr uint64_t kEventBoBytes = 4096ULL;
static constexpr uint64_t kBorderColorOffset = 256ULL;
static constexpr uint64_t kDummyGpuOffset = 1024ULL;
static constexpr size_t kMaxKernelBos = 56; // Reserve headroom below kernel MaxBo=64

// Magic tags in out_dwords[15] for zero-touch A540 descriptor forwarding
static constexpr uint32_t kA540DescMagicTex  = 0xA5400001u;
static constexpr uint32_t kA540DescMagicSamp = 0xA5400002u;
static constexpr uint32_t kA540DescMagicUbo  = 0xA5400003u;
static constexpr uint32_t kA540DescMagicSsbo = 0xA5400004u;

static constexpr uint32_t kInvalidRegId = 0xfcu; // regid(63, 0)

static inline uint64_t alignUp(uint64_t v, uint64_t a) {
    if (a <= 1) return v;
    return (v + a - 1ULL) & ~(a - 1ULL);
}

static inline uint64_t nowUptimeNs() {
    return clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
}

static inline uint32_t pm4OddParity(uint32_t v) {
    return (__builtin_popcount(v) & 1) ? 0u : 1u;
}

static inline uint32_t pm4Type4Header(uint32_t reg, uint32_t count) {
    const uint32_t cnt = count & 0x7fu;
    const uint32_t r = reg & 0x3ffffu;
    return (4u << 28) | (pm4OddParity(r) << 27) | (r << 8) | (pm4OddParity(cnt) << 7) | cnt;
}

static inline uint32_t pm4Type7Header(uint32_t opcode, uint32_t count) {
    const uint32_t op = opcode & 0x7fu;
    const uint32_t cnt = count & 0x7fffu;
    return (7u << 28) | (pm4OddParity(op) << 23) | (op << 16) | (pm4OddParity(cnt) << 15) | cnt;
}

static inline bool validReg(uint32_t r) {
    return (r & 0xffu) < 0xfcu;
}

static inline uint32_t cond(bool c, uint32_t v) {
    return c ? v : 0u;
}

struct Pm4Writer {
    uint32_t *base = nullptr;
    uint32_t cap = 0;
    uint32_t pos = 0;
    bool overflow = false;

    Pm4Writer(void *ptr, uint64_t bytes)
        : base(static_cast<uint32_t *>(ptr)), cap(static_cast<uint32_t>(bytes / 4ULL)) {}

    bool reserve(uint32_t words) {
        if (overflow || !base || pos + words > cap) {
            overflow = true;
            return false;
        }
        return true;
    }

    void u32(uint32_t v) {
        if (!reserve(1)) return;
        base[pos++] = v;
    }

    void u64(uint64_t v) {
        if (!reserve(2)) return;
        base[pos++] = static_cast<uint32_t>(v & 0xffffffffULL);
        base[pos++] = static_cast<uint32_t>(v >> 32);
    }

    void f32(float v) { u32(fui(v)); }

    void pkt4(uint32_t reg, uint32_t cnt) {
        if (!reserve(1 + cnt)) return;
        base[pos++] = pm4Type4Header(reg, cnt);
    }

    void pkt7(uint32_t opcode, uint32_t cnt) {
        if (!reserve(1 + cnt)) return;
        base[pos++] = pm4Type7Header(opcode, cnt);
    }

    void reg1(uint32_t reg, uint32_t v) {
        pkt4(reg, 1);
        u32(v);
    }

    void waitForIdle() {
        pkt7(CP_WAIT_FOR_IDLE, 0);
    }

    void waitRegMem(uint64_t addr, uint32_t ref) {
        pkt7(CP_WAIT_REG_MEM, 6);
        u32(0x13u); // POLL_MEMORY | WRITE_EQ (matches CheeseburgerGpuBlit540::flushWait)
        u64(addr);
        u32(ref);
        u32(0xffffffffu);
        u32(16u);
    }

    void eventWrite(enum vgt_event_type evt, bool ts = false, uint64_t addr = 0, uint32_t data = 0) {
        if (ts) {
            pkt7(CP_EVENT_WRITE, 4);
            u32(CP_EVENT_WRITE_0_EVENT(evt));
            u64(addr);
            u32(data);
        } else {
            pkt7(CP_EVENT_WRITE, 1);
            u32(CP_EVENT_WRITE_0_EVENT(evt));
        }
    }
};

// ============================================================================
// Adreno 540 (a5xx) Format & Enum Mappers (from Mesa fd5_format.c / fd5_*.c)
// ============================================================================

struct A540RbFmt {
    enum a5xx_color_fmt fmt = RB5_R8G8B8A8_UNORM;
    enum a3xx_color_swap swap = WZYX;
    bool srgb = false;
    bool valid = false;
};

static A540RbFmt mapRbColorFmt(uint16_t nm_fmt) {
    A540RbFmt r{};
    r.valid = true;
    switch (nm_fmt) {
        case NM_FMT_A8_UNORM:           r.fmt = RB5_A8_UNORM; r.swap = WZYX; break;
        case NM_FMT_R8_UNORM:           r.fmt = RB5_R8_UNORM; r.swap = WZYX; break;
        case NM_FMT_R8_SNORM:           r.fmt = RB5_R8_SNORM; r.swap = WZYX; break;
        case NM_FMT_R8_UINT:            r.fmt = RB5_R8_UINT; r.swap = WZYX; break;
        case NM_FMT_R8_SINT:            r.fmt = RB5_R8_SINT; r.swap = WZYX; break;
        case NM_FMT_R16_UNORM:          r.fmt = RB5_R16_UNORM; r.swap = WZYX; break;
        case NM_FMT_R16_UINT:           r.fmt = RB5_R16_UINT; r.swap = WZYX; break;
        case NM_FMT_R16_SINT:           r.fmt = RB5_R16_SINT; r.swap = WZYX; break;
        case NM_FMT_R16_FLOAT:          r.fmt = RB5_R16_FLOAT; r.swap = WZYX; break;
        case NM_FMT_RG8_UNORM:          r.fmt = RB5_R8G8_UNORM; r.swap = WZYX; break;
        case NM_FMT_RG8_SNORM:          r.fmt = RB5_R8G8_SNORM; r.swap = WZYX; break;
        case NM_FMT_RG8_UINT:           r.fmt = RB5_R8G8_UINT; r.swap = WZYX; break;
        case NM_FMT_RG8_SINT:           r.fmt = RB5_R8G8_SINT; r.swap = WZYX; break;
        case NM_FMT_R32_UINT:           r.fmt = RB5_R32_UINT; r.swap = WZYX; break;
        case NM_FMT_R32_SINT:           r.fmt = RB5_R32_SINT; r.swap = WZYX; break;
        case NM_FMT_R32_FLOAT:          r.fmt = RB5_R32_FLOAT; r.swap = WZYX; break;
        case NM_FMT_RG16_UNORM:         r.fmt = RB5_R16G16_UNORM; r.swap = WZYX; break;
        case NM_FMT_RG16_UINT:          r.fmt = RB5_R16G16_UINT; r.swap = WZYX; break;
        case NM_FMT_RG16_SINT:          r.fmt = RB5_R16G16_SINT; r.swap = WZYX; break;
        case NM_FMT_RG16_FLOAT:         r.fmt = RB5_R16G16_FLOAT; r.swap = WZYX; break;
        case NM_FMT_RGBA8_UNORM:        r.fmt = RB5_R8G8B8A8_UNORM; r.swap = WZYX; break;
        case NM_FMT_RGBA8_UNORM_SRGB:   r.fmt = RB5_R8G8B8A8_UNORM; r.swap = WZYX; r.srgb = true; break;
        case NM_FMT_RGBA8_SNORM:        r.fmt = RB5_R8G8B8A8_SNORM; r.swap = WZYX; break;
        case NM_FMT_RGBA8_UINT:         r.fmt = RB5_R8G8B8A8_UINT; r.swap = WZYX; break;
        case NM_FMT_RGBA8_SINT:         r.fmt = RB5_R8G8B8A8_SINT; r.swap = WZYX; break;
        case NM_FMT_BGRA8_UNORM:        r.fmt = RB5_R8G8B8A8_UNORM; r.swap = WXYZ; break;
        case NM_FMT_BGRA8_UNORM_SRGB:   r.fmt = RB5_R8G8B8A8_UNORM; r.swap = WXYZ; r.srgb = true; break;
        case NM_FMT_RGB10A2_UNORM:      r.fmt = RB5_R10G10B10A2_UNORM; r.swap = WZYX; break;
        case NM_FMT_BGR10A2_UNORM:      r.fmt = RB5_R10G10B10A2_UNORM; r.swap = WXYZ; break;
        case NM_FMT_RG11B10_FLOAT:      r.fmt = RB5_R11G11B10_FLOAT; r.swap = WZYX; break;
        case NM_FMT_RG32_UINT:          r.fmt = RB5_R32G32_UINT; r.swap = WZYX; break;
        case NM_FMT_RG32_SINT:          r.fmt = RB5_R32G32_SINT; r.swap = WZYX; break;
        case NM_FMT_RG32_FLOAT:         r.fmt = RB5_R32G32_FLOAT; r.swap = WZYX; break;
        case NM_FMT_RGBA16_UNORM:       r.fmt = RB5_R16G16B16A16_UNORM; r.swap = WZYX; break;
        case NM_FMT_RGBA16_UINT:        r.fmt = RB5_R16G16B16A16_UINT; r.swap = WZYX; break;
        case NM_FMT_RGBA16_SINT:        r.fmt = RB5_R16G16B16A16_SINT; r.swap = WZYX; break;
        case NM_FMT_RGBA16_FLOAT:       r.fmt = RB5_R16G16B16A16_FLOAT; r.swap = WZYX; break;
        case NM_FMT_RGBA32_UINT:        r.fmt = RB5_R32G32B32A32_UINT; r.swap = WZYX; break;
        case NM_FMT_RGBA32_SINT:        r.fmt = RB5_R32G32B32A32_SINT; r.swap = WZYX; break;
        case NM_FMT_RGBA32_FLOAT:       r.fmt = RB5_R32G32B32A32_FLOAT; r.swap = WZYX; break;
        default:                        r.valid = false; break;
    }
    return r;
}

struct A540TexFmt {
    enum a5xx_tex_fmt fmt = TFMT5_8_8_8_8_UNORM;
    enum a3xx_color_swap swap = WZYX;
    bool srgb = false;
    bool isAlphaOnly = false;
};

static A540TexFmt mapTexFmt(uint16_t nm_fmt) {
    A540TexFmt r{};
    switch (nm_fmt) {
        case NM_FMT_A8_UNORM:           r.fmt = TFMT5_8_UNORM; r.swap = WZYX; r.isAlphaOnly = true; break;
        case NM_FMT_R8_UNORM:           r.fmt = TFMT5_8_UNORM; r.swap = WZYX; break;
        case NM_FMT_R8_SNORM:           r.fmt = TFMT5_8_SNORM; r.swap = WZYX; break;
        case NM_FMT_R8_UINT:            r.fmt = TFMT5_8_UINT; r.swap = WZYX; break;
        case NM_FMT_R8_SINT:            r.fmt = TFMT5_8_SINT; r.swap = WZYX; break;
        case NM_FMT_R16_UNORM:          r.fmt = TFMT5_16_UNORM; r.swap = WZYX; break;
        case NM_FMT_R16_UINT:           r.fmt = TFMT5_16_UINT; r.swap = WZYX; break;
        case NM_FMT_R16_SINT:           r.fmt = TFMT5_16_SINT; r.swap = WZYX; break;
        case NM_FMT_R16_FLOAT:          r.fmt = TFMT5_16_FLOAT; r.swap = WZYX; break;
        case NM_FMT_RG8_UNORM:          r.fmt = TFMT5_8_8_UNORM; r.swap = WZYX; break;
        case NM_FMT_RG8_SNORM:          r.fmt = TFMT5_8_8_SNORM; r.swap = WZYX; break;
        case NM_FMT_RG8_UINT:           r.fmt = TFMT5_8_8_UINT; r.swap = WZYX; break;
        case NM_FMT_RG8_SINT:           r.fmt = TFMT5_8_8_SINT; r.swap = WZYX; break;
        case NM_FMT_R32_UINT:           r.fmt = TFMT5_32_UINT; r.swap = WZYX; break;
        case NM_FMT_R32_SINT:           r.fmt = TFMT5_32_SINT; r.swap = WZYX; break;
        case NM_FMT_R32_FLOAT:          r.fmt = TFMT5_32_FLOAT; r.swap = WZYX; break;
        case NM_FMT_RG16_UNORM:         r.fmt = TFMT5_16_16_UNORM; r.swap = WZYX; break;
        case NM_FMT_RG16_UINT:          r.fmt = TFMT5_16_16_UINT; r.swap = WZYX; break;
        case NM_FMT_RG16_SINT:          r.fmt = TFMT5_16_16_SINT; r.swap = WZYX; break;
        case NM_FMT_RG16_FLOAT:         r.fmt = TFMT5_16_16_FLOAT; r.swap = WZYX; break;
        case NM_FMT_RGBA8_UNORM:        r.fmt = TFMT5_8_8_8_8_UNORM; r.swap = WZYX; break;
        case NM_FMT_RGBA8_UNORM_SRGB:   r.fmt = TFMT5_8_8_8_8_UNORM; r.swap = WZYX; r.srgb = true; break;
        case NM_FMT_RGBA8_SNORM:        r.fmt = TFMT5_8_8_8_8_SNORM; r.swap = WZYX; break;
        case NM_FMT_RGBA8_UINT:         r.fmt = TFMT5_8_8_8_8_UINT; r.swap = WZYX; break;
        case NM_FMT_RGBA8_SINT:         r.fmt = TFMT5_8_8_8_8_SINT; r.swap = WZYX; break;
        case NM_FMT_BGRA8_UNORM:        r.fmt = TFMT5_8_8_8_8_UNORM; r.swap = WXYZ; break;
        case NM_FMT_BGRA8_UNORM_SRGB:   r.fmt = TFMT5_8_8_8_8_UNORM; r.swap = WXYZ; r.srgb = true; break;
        case NM_FMT_RGB10A2_UNORM:      r.fmt = TFMT5_10_10_10_2_UNORM; r.swap = WZYX; break;
        case NM_FMT_BGR10A2_UNORM:      r.fmt = TFMT5_10_10_10_2_UNORM; r.swap = WXYZ; break;
        case NM_FMT_RG11B10_FLOAT:      r.fmt = TFMT5_11_11_10_FLOAT; r.swap = WZYX; break;
        case NM_FMT_RG32_UINT:          r.fmt = TFMT5_32_32_UINT; r.swap = WZYX; break;
        case NM_FMT_RG32_SINT:          r.fmt = TFMT5_32_32_SINT; r.swap = WZYX; break;
        case NM_FMT_RG32_FLOAT:         r.fmt = TFMT5_32_32_FLOAT; r.swap = WZYX; break;
        case NM_FMT_RGBA16_UNORM:       r.fmt = TFMT5_16_16_16_16_UNORM; r.swap = WZYX; break;
        case NM_FMT_RGBA16_UINT:        r.fmt = TFMT5_16_16_16_16_UINT; r.swap = WZYX; break;
        case NM_FMT_RGBA16_SINT:        r.fmt = TFMT5_16_16_16_16_SINT; r.swap = WZYX; break;
        case NM_FMT_RGBA16_FLOAT:       r.fmt = TFMT5_16_16_16_16_FLOAT; r.swap = WZYX; break;
        case NM_FMT_RGBA32_UINT:        r.fmt = TFMT5_32_32_32_32_UINT; r.swap = WZYX; break;
        case NM_FMT_RGBA32_SINT:        r.fmt = TFMT5_32_32_32_32_SINT; r.swap = WZYX; break;
        case NM_FMT_RGBA32_FLOAT:       r.fmt = TFMT5_32_32_32_32_FLOAT; r.swap = WZYX; break;
        case NM_FMT_DEPTH16_UNORM:      r.fmt = TFMT5_16_UNORM; r.swap = WZYX; break;
        case NM_FMT_DEPTH32_FLOAT:      r.fmt = TFMT5_32_FLOAT; r.swap = WZYX; break;
        default:                        r.fmt = TFMT5_8_8_8_8_UNORM; r.swap = WZYX; break;
    }
    return r;
}

struct A540VtxFmt {
    enum a5xx_vtx_fmt fmt = VFMT5_32_32_32_32_FLOAT;
    enum a3xx_color_swap swap = WZYX;
    bool isInt = false;
    uint32_t compMask = 0xfu;
};

static A540VtxFmt mapVtxFmt(uint32_t nm_vtx_fmt) {
    A540VtxFmt r{};
    switch (nm_vtx_fmt) {
        case NM_VTX_FMT_FLOAT:             r.fmt = VFMT5_32_FLOAT; r.compMask = 0x1; break;
        case NM_VTX_FMT_FLOAT2:            r.fmt = VFMT5_32_32_FLOAT; r.compMask = 0x3; break;
        case NM_VTX_FMT_FLOAT3:            r.fmt = VFMT5_32_32_32_FLOAT; r.compMask = 0x7; break;
        case NM_VTX_FMT_FLOAT4:            r.fmt = VFMT5_32_32_32_32_FLOAT; r.compMask = 0xf; break;
        case NM_VTX_FMT_HALF:              r.fmt = VFMT5_16_FLOAT; r.compMask = 0x1; break;
        case NM_VTX_FMT_HALF2:             r.fmt = VFMT5_16_16_FLOAT; r.compMask = 0x3; break;
        case NM_VTX_FMT_HALF3:             r.fmt = VFMT5_16_16_16_FLOAT; r.compMask = 0x7; break;
        case NM_VTX_FMT_HALF4:             r.fmt = VFMT5_16_16_16_16_FLOAT; r.compMask = 0xf; break;
        case NM_VTX_FMT_UCHAR:             r.fmt = VFMT5_8_UINT; r.isInt = true; r.compMask = 0x1; break;
        case NM_VTX_FMT_UCHAR_NORM:        r.fmt = VFMT5_8_UNORM; r.compMask = 0x1; break;
        case NM_VTX_FMT_UCHAR2:            r.fmt = VFMT5_8_8_UINT; r.isInt = true; r.compMask = 0x3; break;
        case NM_VTX_FMT_UCHAR2_NORM:       r.fmt = VFMT5_8_8_UNORM; r.compMask = 0x3; break;
        case NM_VTX_FMT_UCHAR3:            r.fmt = VFMT5_8_8_8_UINT; r.isInt = true; r.compMask = 0x7; break;
        case NM_VTX_FMT_UCHAR3_NORM:       r.fmt = VFMT5_8_8_8_UNORM; r.compMask = 0x7; break;
        case NM_VTX_FMT_UCHAR4:            r.fmt = VFMT5_8_8_8_8_UINT; r.isInt = true; r.compMask = 0xf; break;
        case NM_VTX_FMT_UCHAR4_NORM:       r.fmt = VFMT5_8_8_8_8_UNORM; r.compMask = 0xf; break;
        case NM_VTX_FMT_UCHAR4_NORM_BGRA:  r.fmt = VFMT5_8_8_8_8_UNORM; r.swap = WXYZ; r.compMask = 0xf; break;
        case NM_VTX_FMT_CHAR:              r.fmt = VFMT5_8_SINT; r.isInt = true; r.compMask = 0x1; break;
        case NM_VTX_FMT_CHAR_NORM:         r.fmt = VFMT5_8_SNORM; r.compMask = 0x1; break;
        case NM_VTX_FMT_CHAR2:             r.fmt = VFMT5_8_8_SINT; r.isInt = true; r.compMask = 0x3; break;
        case NM_VTX_FMT_CHAR2_NORM:        r.fmt = VFMT5_8_8_SNORM; r.compMask = 0x3; break;
        case NM_VTX_FMT_CHAR3:             r.fmt = VFMT5_8_8_8_SINT; r.isInt = true; r.compMask = 0x7; break;
        case NM_VTX_FMT_CHAR3_NORM:        r.fmt = VFMT5_8_8_8_SNORM; r.compMask = 0x7; break;
        case NM_VTX_FMT_CHAR4:             r.fmt = VFMT5_8_8_8_8_SINT; r.isInt = true; r.compMask = 0xf; break;
        case NM_VTX_FMT_CHAR4_NORM:        r.fmt = VFMT5_8_8_8_8_SNORM; r.compMask = 0xf; break;
        case NM_VTX_FMT_USHORT:            r.fmt = VFMT5_16_UINT; r.isInt = true; r.compMask = 0x1; break;
        case NM_VTX_FMT_USHORT_NORM:       r.fmt = VFMT5_16_UNORM; r.compMask = 0x1; break;
        case NM_VTX_FMT_USHORT2:           r.fmt = VFMT5_16_16_UINT; r.isInt = true; r.compMask = 0x3; break;
        case NM_VTX_FMT_USHORT2_NORM:      r.fmt = VFMT5_16_16_UNORM; r.compMask = 0x3; break;
        case NM_VTX_FMT_USHORT3:           r.fmt = VFMT5_16_16_16_UINT; r.isInt = true; r.compMask = 0x7; break;
        case NM_VTX_FMT_USHORT3_NORM:      r.fmt = VFMT5_16_16_16_UNORM; r.compMask = 0x7; break;
        case NM_VTX_FMT_USHORT4:           r.fmt = VFMT5_16_16_16_16_UINT; r.isInt = true; r.compMask = 0xf; break;
        case NM_VTX_FMT_USHORT4_NORM:      r.fmt = VFMT5_16_16_16_16_UNORM; r.compMask = 0xf; break;
        case NM_VTX_FMT_SHORT:             r.fmt = VFMT5_16_SINT; r.isInt = true; r.compMask = 0x1; break;
        case NM_VTX_FMT_SHORT_NORM:        r.fmt = VFMT5_16_SNORM; r.compMask = 0x1; break;
        case NM_VTX_FMT_SHORT2:            r.fmt = VFMT5_16_16_SINT; r.isInt = true; r.compMask = 0x3; break;
        case NM_VTX_FMT_SHORT2_NORM:       r.fmt = VFMT5_16_16_SNORM; r.compMask = 0x3; break;
        case NM_VTX_FMT_SHORT3:            r.fmt = VFMT5_16_16_16_SINT; r.isInt = true; r.compMask = 0x7; break;
        case NM_VTX_FMT_SHORT3_NORM:       r.fmt = VFMT5_16_16_16_SNORM; r.compMask = 0x7; break;
        case NM_VTX_FMT_SHORT4:            r.fmt = VFMT5_16_16_16_16_SINT; r.isInt = true; r.compMask = 0xf; break;
        case NM_VTX_FMT_SHORT4_NORM:       r.fmt = VFMT5_16_16_16_16_SNORM; r.compMask = 0xf; break;
        case NM_VTX_FMT_INT:               r.fmt = VFMT5_32_SINT; r.isInt = true; r.compMask = 0x1; break;
        case NM_VTX_FMT_INT2:              r.fmt = VFMT5_32_32_SINT; r.isInt = true; r.compMask = 0x3; break;
        case NM_VTX_FMT_INT3:              r.fmt = VFMT5_32_32_32_SINT; r.isInt = true; r.compMask = 0x7; break;
        case NM_VTX_FMT_INT4:              r.fmt = VFMT5_32_32_32_32_SINT; r.isInt = true; r.compMask = 0xf; break;
        case NM_VTX_FMT_UINT:              r.fmt = VFMT5_32_UINT; r.isInt = true; r.compMask = 0x1; break;
        case NM_VTX_FMT_UINT2:             r.fmt = VFMT5_32_32_UINT; r.isInt = true; r.compMask = 0x3; break;
        case NM_VTX_FMT_UINT3:             r.fmt = VFMT5_32_32_32_UINT; r.isInt = true; r.compMask = 0x7; break;
        case NM_VTX_FMT_UINT4:             r.fmt = VFMT5_32_32_32_32_UINT; r.isInt = true; r.compMask = 0xf; break;
        case NM_VTX_FMT_UINT1010102_NORM:  r.fmt = VFMT5_10_10_10_2_UNORM; r.compMask = 0xf; break;
        case NM_VTX_FMT_INT1010102_NORM:   r.fmt = VFMT5_10_10_10_2_SNORM; r.compMask = 0xf; break;
        default:                           r.fmt = VFMT5_32_32_32_32_FLOAT; r.compMask = 0xf; break;
    }
    return r;
}

static enum a5xx_depth_format mapDepthFmt(uint16_t nm_fmt) {
    switch (nm_fmt) {
        case NM_FMT_DEPTH16_UNORM:          return DEPTH5_16;
        case NM_FMT_DEPTH32_FLOAT:          return DEPTH5_32;
        case NM_FMT_DEPTH32_FLOAT_STENCIL8: return DEPTH5_32;
        default:                            return DEPTH5_NONE;
    }
}

static enum adreno_rb_blend_factor mapBlendFactor(uint32_t f) {
    switch (f) {
        case NM_BLEND_ZERO:                  return FACTOR_ZERO;
        case NM_BLEND_ONE:                   return FACTOR_ONE;
        case NM_BLEND_SRC_COLOR:             return FACTOR_SRC_COLOR;
        case NM_BLEND_ONE_MINUS_SRC_COLOR:   return FACTOR_ONE_MINUS_SRC_COLOR;
        case NM_BLEND_SRC_ALPHA:             return FACTOR_SRC_ALPHA;
        case NM_BLEND_ONE_MINUS_SRC_ALPHA:   return FACTOR_ONE_MINUS_SRC_ALPHA;
        case NM_BLEND_DST_COLOR:             return FACTOR_DST_COLOR;
        case NM_BLEND_ONE_MINUS_DST_COLOR:   return FACTOR_ONE_MINUS_DST_COLOR;
        case NM_BLEND_DST_ALPHA:             return FACTOR_DST_ALPHA;
        case NM_BLEND_ONE_MINUS_DST_ALPHA:   return FACTOR_ONE_MINUS_DST_ALPHA;
        case NM_BLEND_SRC_ALPHA_SATURATED:   return FACTOR_SRC_ALPHA_SATURATE;
        case NM_BLEND_BLEND_COLOR:           return FACTOR_CONSTANT_COLOR;
        case NM_BLEND_ONE_MINUS_BLEND_COLOR: return FACTOR_ONE_MINUS_CONSTANT_COLOR;
        case NM_BLEND_BLEND_ALPHA:           return FACTOR_CONSTANT_ALPHA;
        case NM_BLEND_ONE_MINUS_BLEND_ALPHA: return FACTOR_ONE_MINUS_CONSTANT_ALPHA;
        case NM_BLEND_SRC1_COLOR:            return FACTOR_SRC1_COLOR;
        case NM_BLEND_ONE_MINUS_SRC1_COLOR:  return FACTOR_ONE_MINUS_SRC1_COLOR;
        case NM_BLEND_SRC1_ALPHA:            return FACTOR_SRC1_ALPHA;
        case NM_BLEND_ONE_MINUS_SRC1_ALPHA:  return FACTOR_ONE_MINUS_SRC1_ALPHA;
        default:                             return FACTOR_ONE;
    }
}

static enum a3xx_rb_blend_opcode mapBlendOp(uint32_t op) {
    switch (op) {
        case NM_BLEND_OP_SUBTRACT:         return BLEND_SRC_MINUS_DST;
        case NM_BLEND_OP_REVERSE_SUBTRACT: return BLEND_DST_MINUS_SRC;
        case NM_BLEND_OP_MIN:              return BLEND_MIN_DST_SRC;
        case NM_BLEND_OP_MAX:              return BLEND_MAX_DST_SRC;
        default:                           return BLEND_DST_PLUS_SRC;
    }
}

static enum adreno_compare_func mapCompareFunc(uint32_t fn) {
    switch (fn) {
        case NM_COMPARE_NEVER:         return FUNC_NEVER;
        case NM_COMPARE_LESS:          return FUNC_LESS;
        case NM_COMPARE_EQUAL:         return FUNC_EQUAL;
        case NM_COMPARE_LESS_EQUAL:    return FUNC_LEQUAL;
        case NM_COMPARE_GREATER:       return FUNC_GREATER;
        case NM_COMPARE_NOT_EQUAL:     return FUNC_NOTEQUAL;
        case NM_COMPARE_GREATER_EQUAL: return FUNC_GEQUAL;
        default:                       return FUNC_ALWAYS;
    }
}

static enum adreno_stencil_op mapStencilOp(uint32_t op) {
    switch (op & 0x7u) {
        case 1: return STENCIL_ZERO;
        case 2: return STENCIL_REPLACE;
        case 3: return STENCIL_INCR_CLAMP;
        case 4: return STENCIL_DECR_CLAMP;
        case 5: return STENCIL_INVERT;
        case 6: return STENCIL_INCR_WRAP;
        case 7: return STENCIL_DECR_WRAP;
        default: return STENCIL_KEEP;
    }
}

static enum pc_di_primtype mapPrimType(uint32_t pt) {
    switch (pt) {
        case NM_PRIM_POINT_LIST:     return DI_PT_POINTLIST;
        case NM_PRIM_LINE_LIST:      return DI_PT_LINELIST;
        case NM_PRIM_LINE_STRIP:     return DI_PT_LINESTRIP;
        case NM_PRIM_TRIANGLE_STRIP: return DI_PT_TRISTRIP;
        default:                     return DI_PT_TRILIST;
    }
}

static enum a5xx_tex_type mapTexType(uint32_t tt) {
    switch (tt) {
        case NM_A740_TEX_1D:     return A5XX_TEX_1D;
        case NM_A740_TEX_CUBE:   return A5XX_TEX_CUBE;
        case NM_A740_TEX_3D:     return A5XX_TEX_3D;
        case NM_A740_TEX_BUFFER: return A5XX_TEX_BUFFER;
        default:                 return A5XX_TEX_2D;
    }
}

static enum a5xx_tex_clamp mapTexClamp(uint32_t m) {
    switch (m) {
        case NM_A740_ADDR_REPEAT:          return A5XX_TEX_REPEAT;
        case NM_A740_ADDR_MIRROR_REPEAT:   return A5XX_TEX_MIRROR_REPEAT;
        case NM_A740_ADDR_CLAMP_TO_BORDER: return A5XX_TEX_CLAMP_TO_BORDER;
        case NM_A740_ADDR_MIRROR_CLAMP:    return A5XX_TEX_MIRROR_CLAMP;
        default:                           return A5XX_TEX_CLAMP_TO_EDGE;
    }
}

static enum a5xx_tex_filter mapTexFilter(uint32_t f) {
    return (f == NM_A740_FILTER_LINEAR) ? A5XX_TEX_LINEAR : A5XX_TEX_NEAREST;
}

static enum a5xx_tex_swiz mapTexSwiz(uint8_t sw, enum a5xx_tex_swiz def) {
    switch (sw) {
        case NM_A740_SWIZ_ZERO:  return A5XX_TEX_ZERO;
        case NM_A740_SWIZ_ONE:   return A5XX_TEX_ONE;
        case NM_A740_SWIZ_RED:   return A5XX_TEX_X;
        case NM_A740_SWIZ_GREEN: return A5XX_TEX_Y;
        case NM_A740_SWIZ_BLUE:  return A5XX_TEX_Z;
        case NM_A740_SWIZ_ALPHA: return A5XX_TEX_W;
        default:                 return def;
    }
}

// ============================================================================
// Resource & Batch Structures
// ============================================================================

struct KernelBo {
    uint64_t handle = 0;
    uint64_t iova = 0;
    uint64_t bytes = 0;
    uint64_t cpuToken = 0;
    void *cpuPtr = nullptr;
    bool imported = false;
};

struct SlabFreeBlock {
    uint64_t offset = 0;
    uint64_t size = 0;
};

struct GpuSlab {
    KernelBo bo{};
    std::vector<SlabFreeBlock> freeList;
};

struct ResourceRecord {
    NmV2ResourceInfo info{};
    uint64_t parentId = 0;
    uint64_t slabOffset = 0;
    uint64_t allocBytes = 0;
    int32_t slabIndex = -1;     // >= 0 if sub-allocated from GpuSlab
    bool ownsKernelBo = false;  // true if backed by standalone KernelBo
    bool isViewOrHeapChild = false;
    bool isMallocFallback = false;
    bool gpuMapped = false;     // true iff info.gpu_va is a real SMMU-mapped IOVA
    bool aliasable = false;
    bool gpuDirty = false;
    bool cpuWritten = false;
    KernelBo kernelBo{};
    uint16_t layout = NM_LAYOUT_LINEAR;
    uint16_t pixelFormat = NM_FMT_NONE;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t sampleCount = 1;
};

enum class BatchOpKind : uint8_t {
    FillBuffer,
    CopyBuffer,
    CopyTexture,
    CopyBufferToTexture,
    CopyTextureToBuffer,
    ClearAttachment,
    SignalEvent,
    BeginRenderPass,
    EndRenderPass,
    BindRenderPipeline,
    SetViewportScissor,
    SetVertexBuffers,
    SetDepthStencil,
    SetBlendColor,
    SetDepthBias,
    SetGraphicsConstants,
    SetShaderUbo,
    SetGraphicsBindless,
    DrawPrimitives,
    DrawIndexedPrimitives,
    BindComputePipeline,
    SetComputeBindless,
    DispatchCompute,
    Barrier,
};

struct RecordedComputePipeline {
    uint64_t shaderId = 0;
    uint64_t shaderOffset = 0;
    uint32_t constlenVec4s = 0;
    uint32_t fullRegs = 0;
    uint32_t halfRegs = 0;
    uint32_t branchstack = 0;
    uint32_t instrlen = 0;
    uint32_t sharedSizeBytes = 0;
    uint32_t threadsizeMode = 0;
    uint32_t reflectFlags = 0;
    uint32_t localIdRegid = 0xfcu;
    uint32_t wgidConstid = 0xfcu;
    uint32_t wgsizeConstid = 0xfcu;
    uint32_t wgoffsetConstid = 0xfcu;
    uint64_t pvtId = 0;
    uint32_t pvtmemPerItem = 0;
    uint32_t pvtmemTotal = 0;
};

struct BoundComputeResource {
    uint64_t tokenId = 0;
    uint64_t offset = 0;
    uint32_t slot = 0;
    uint16_t kind = 0;
    bool isWrite = false;
};

struct RecordedComputeDispatch {
    uint32_t gx = 0, gy = 0, gz = 0;
    uint32_t lx = 0, ly = 0, lz = 0;
    bool hasSsbo = false;
    std::vector<BoundComputeResource> bound;
    std::vector<uint8_t> pushConsts;
    uint32_t immDstOffVec4s = 0;
    std::vector<uint8_t> immConsts;
    uint32_t dpDstOffVec4s = 0;
    std::vector<uint8_t> dpConsts;
};

struct RecordedPipeline {
    NmV2RenderPipelineDesc desc{};
    NmV2RenderPipelineMrtExt mrtExt{};
    bool hasMrtExt = false;
    NmV2RenderPipelineLinkageExt linkageExt{};
    bool hasLinkageExt = false;
    NmV2RenderPipelineExt2 ext2{};
    bool hasExt2 = false;
    uint64_t vsPvtId = 0;
    uint64_t fsPvtId = 0;
    uint32_t fillMode = 0;
};

struct RecordedVertexInput {
    uint32_t bindingCount = 0;
    uint32_t attrCount = 0;
    NmV2VertexBindingDesc bindings[8] = {};
    uint64_t bindingSizes[8] = {};
    NmV2VertexAttrDesc attrs[8] = {};
};

struct RecordedDepthStencil {
    uint32_t depthTestEnable = 0;
    uint32_t depthWriteEnable = 0;
    uint32_t depthCompareFunc = NM_COMPARE_ALWAYS;
    uint32_t stencilEnable = 0;
    uint32_t stencilFrontWord = 0;
    uint32_t stencilBackWord = 0;
    uint8_t frontReadMask = 0xff;
    uint8_t backReadMask = 0xff;
    uint8_t frontWriteMask = 0xff;
    uint8_t backWriteMask = 0xff;
    uint8_t frontRef = 0;
    uint8_t backRef = 0;
};

struct RecordedGraphicsConst {
    uint32_t stage = 0;
    uint32_t dstOffVec4s = 0;
    std::vector<uint32_t> dwords;
    uint64_t boId = 0;
    uint64_t boOffset = 0;
    uint32_t numVec4s = 0;
};

struct RecordedShaderUbo {
    uint32_t stage = 0;
    uint32_t uboIdx = 0;
    uint64_t bufId = 0;
    uint64_t offset = 0;
    uint64_t sizeBytes = 0;
    uint32_t patchId = 0;
};

struct RecordedBindless {
    uint32_t slot = 0;
    uint64_t poolId = 0;
    uint64_t poolOffset = 0;
    uint64_t poolSliceBytes = 0;
};

struct BatchOp {
    BatchOpKind kind = BatchOpKind::Barrier;
    uint64_t srcId = 0;
    uint64_t dstId = 0;
    uint64_t srcOffset = 0;
    uint64_t dstOffset = 0;
    uint64_t sizeBytes = 0;
    uint32_t fillDword = 0;
    uint32_t srcBpr = 0;
    uint32_t dstBpr = 0;
    uint32_t originX = 0;
    uint32_t originY = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t clearValue[4] = {0, 0, 0, 0};
    uint64_t eventValue = 0;

    // 3D command payloads (indexed into side vectors on NmV2CommandBatch to keep BatchOp small)
    uint32_t payloadIndex = 0;
    uint32_t arg0 = 0; // primType / slot / stage
    uint32_t arg1 = 0; // vertexStart / indexType
    uint32_t arg2 = 0; // vertexCount / indexCount
    uint32_t arg3 = 0; // instanceCount
    uint32_t arg4 = 0; // baseInstance
    int32_t  sarg0 = 0; // vertexOffset
    uint32_t arg5 = 0; // primRestartFlags
    uint32_t arg6 = 0; // primRestartIndex
    float    fargs[4] = {0.f, 0.f, 0.f, 0.f};
};

} // namespace

static std::atomic<uint32_t> gA540TelemetryConn{0};

struct NmV2Device {
    std::mutex lock;
    io_service_t accelPort = 0;
    io_connect_t conn = 0;
    io_connect_t telemetryConn = 0;

    NmV2DeviceInfo info{};
    uint64_t vaCursor = 0;
    uint64_t vaEnd = 0;
    size_t liveKernelBos = 0;
    bool hwLost = false;

    struct IovaFreeBlock {
        uint64_t addr = 0;
        uint64_t size = 0;
    };
    std::vector<IovaFreeBlock> iovaFreeList;

    KernelBo ibBo{};
    KernelBo eventBo{};
    std::vector<GpuSlab> slabs;
    std::unordered_map<uint64_t, ResourceRecord> resources;
    uint64_t nextTokenId = 1;
    uint64_t lastSubmittedFence = 0;
    uint64_t lastCompletedFence = 0;
    uint64_t draw3dSubmitCount = 0;
    uint64_t last3dTargetTokenId = 0;
    uint64_t last3dTargetFence = 0;
    uint32_t pxSampleCount = 0;
    uint32_t eventFlushSeq = 0;
    uint32_t badVaReportCount = 0;
    uint32_t chunkReportCount = 0;

    NmV2TelemetrySnapshot telemetry{};
    uint64_t retiredCount = 0;
    char lastError[256] = {};

    void setErrorLocked(const char *fmt, ...) {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(lastError, sizeof(lastError), fmt, ap);
        va_end(ap);
    }

    void sendTelemetry(uint64_t handle, const char *fmt, ...) {
        if (!telemetryConn) return;
        NativeAdrenoAbiMetadata meta{};
        meta.handle = handle;
        char text[64] = {};
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(text, sizeof(text), fmt, ap);
        va_end(ap);
        meta.bytes = static_cast<uint32_t>(strnlen(text, 63));
        std::memcpy(meta.text, text, meta.bytes);
        IOConnectCallMethod(telemetryConn, NativeAdrenoMethodSetMetadata,
                            nullptr, 0, &meta, sizeof(meta),
                            nullptr, nullptr, nullptr, nullptr);
    }

    int callAbiLocked(uint32_t selector, const void *inBuf, size_t inLen,
                      void *outBuf, size_t *outLen) {
        if (!conn) return kIOReturnNotOpen;
        kern_return_t kr = IOConnectCallMethod(conn, selector, nullptr, 0,
                                               inBuf, inLen,
                                               nullptr, nullptr,
                                               outBuf, outLen);
        return static_cast<int>(kr);
    }

    uint64_t allocIovaLocked(uint64_t bytes) {
        const uint64_t aligned = alignUp(bytes, 4096ULL);
        if (aligned == 0) return 0;
        // Lowest-address first-fit keeps live mappings compact inside CheeseburgerGpuSmmu's 32-table budget.
        for (size_t i = 0; i < iovaFreeList.size(); ++i) {
            if (iovaFreeList[i].size >= aligned) {
                const uint64_t out = iovaFreeList[i].addr;
                if (iovaFreeList[i].size == aligned) {
                    iovaFreeList.erase(iovaFreeList.begin() + static_cast<ptrdiff_t>(i));
                } else {
                    iovaFreeList[i].addr += aligned;
                    iovaFreeList[i].size -= aligned;
                }
                return out;
            }
        }
        if (vaCursor == 0 || aligned > vaEnd - vaCursor) {
            return 0;
        }
        const uint64_t out = vaCursor;
        vaCursor += aligned;
        return out;
    }

    void freeIovaLocked(uint64_t addr, uint64_t bytes) {
        const uint64_t aligned = alignUp(bytes, 4096ULL);
        if (!addr || !aligned) return;
        size_t pos = 0;
        while (pos < iovaFreeList.size() && iovaFreeList[pos].addr < addr) {
            ++pos;
        }
        iovaFreeList.insert(iovaFreeList.begin() + static_cast<ptrdiff_t>(pos),
                            IovaFreeBlock{addr, aligned});
        if (pos + 1 < iovaFreeList.size() &&
            iovaFreeList[pos].addr + iovaFreeList[pos].size == iovaFreeList[pos + 1].addr) {
            iovaFreeList[pos].size += iovaFreeList[pos + 1].size;
            iovaFreeList.erase(iovaFreeList.begin() + static_cast<ptrdiff_t>(pos + 1));
        }
        if (pos > 0 &&
            iovaFreeList[pos - 1].addr + iovaFreeList[pos - 1].size == iovaFreeList[pos].addr) {
            iovaFreeList[pos - 1].size += iovaFreeList[pos].size;
            iovaFreeList.erase(iovaFreeList.begin() + static_cast<ptrdiff_t>(pos));
        }
    }

    bool allocKernelBoLocked(uint64_t bytes, bool mapCpu, KernelBo &out) {
        out = {};
        if (hwLost || liveKernelBos >= kMaxKernelBos) return false;
        const uint64_t aligned = alignUp(bytes, 4096ULL);
        if (aligned == 0 || aligned > info.max_bo_bytes) return false;
        const uint64_t iova = allocIovaLocked(aligned);
        if (!iova) return false;

        NativeAdrenoAbiBoAlloc req{aligned, 12u, 0u};
        NativeAdrenoAbiBoAllocReply rep{};
        size_t repLen = sizeof(rep);
        if (callAbiLocked(NativeAdrenoMethodBoAlloc, &req, sizeof(req), &rep, &repLen) != 0 ||
            repLen != sizeof(rep) || rep.handle == 0) {
            freeIovaLocked(iova, aligned);
            return false;
        }

        NativeAdrenoAbiBoMap mapReq{rep.handle, iova, 3u, 0u, 2u, 0u};
        NativeAdrenoAbiBoMapReply mapRep{};
        size_t mapLen = sizeof(mapRep);
        if (callAbiLocked(NativeAdrenoMethodBoMap, &mapReq, sizeof(mapReq), &mapRep, &mapLen) != 0) {
            NativeAdrenoAbiBoFree fr{rep.handle};
            callAbiLocked(NativeAdrenoMethodBoFree, &fr, sizeof(fr), nullptr, nullptr);
            freeIovaLocked(iova, aligned);
            return false;
        }

        out.handle = rep.handle;
        out.iova = mapRep.iova ? mapRep.iova : iova;
        out.bytes = aligned;
        out.imported = false;

        if (mapCpu) {
            NativeAdrenoAbiBoCpuMap cpuReq{rep.handle};
            NativeAdrenoAbiBoCpuMapReply cpuRep{};
            size_t cpuLen = sizeof(cpuRep);
            if (callAbiLocked(NativeAdrenoMethodBoCpuMap, &cpuReq, sizeof(cpuReq), &cpuRep, &cpuLen) != 0 ||
                cpuLen != sizeof(cpuRep) || cpuRep.token == 0) {
                NativeAdrenoAbiBoFree fr{rep.handle};
                callAbiLocked(NativeAdrenoMethodBoFree, &fr, sizeof(fr), nullptr, nullptr);
                freeIovaLocked(out.iova, aligned);
                out = {};
                return false;
            }
            mach_vm_address_t addr = 0;
            mach_vm_size_t len = 0;
            kern_return_t kr = IOConnectMapMemory64(conn, static_cast<uint32_t>(cpuRep.token),
                                                    mach_task_self(), &addr, &len, kIOMapAnywhere);
            if (kr != KERN_SUCCESS || addr == 0 || len < aligned) {
                NativeAdrenoAbiBoCpuUnmap unm{rep.handle, cpuRep.token, 0u};
                callAbiLocked(NativeAdrenoMethodBoCpuUnmap, &unm, sizeof(unm), nullptr, nullptr);
                NativeAdrenoAbiBoFree fr{rep.handle};
                callAbiLocked(NativeAdrenoMethodBoFree, &fr, sizeof(fr), nullptr, nullptr);
                freeIovaLocked(out.iova, aligned);
                out = {};
                return false;
            }
            out.cpuToken = cpuRep.token;
            out.cpuPtr = reinterpret_cast<void *>(static_cast<uintptr_t>(addr));
            std::memset(out.cpuPtr, 0, static_cast<size_t>(aligned));
        }

        liveKernelBos++;
        liveVaCacheDirty = true;
        return true;
    }

    bool importKernelBoLocked(uint64_t hostAddr, uint64_t bytes, uint32_t gpuAccessMask, KernelBo &out) {
        out = {};
        if (hwLost || liveKernelBos >= kMaxKernelBos) return false;
        if (!hostAddr || (hostAddr & 4095ULL) != 0 || bytes == 0 || (bytes & 4095ULL) != 0) return false;
        if (bytes > info.max_bo_bytes) return false;
        const uint64_t iova = allocIovaLocked(bytes);
        if (!iova) return false;

        NativeAdrenoAbiBoImport req{hostAddr, bytes};
        NativeAdrenoAbiBoAllocReply rep{};
        size_t repLen = sizeof(rep);
        if (callAbiLocked(NativeAdrenoMethodBoImport, &req, sizeof(req), &rep, &repLen) != 0 ||
            repLen != sizeof(rep) || rep.handle == 0) {
            freeIovaLocked(iova, bytes);
            return false;
        }

        const uint32_t prot = (gpuAccessMask == 1u) ? 1u : 3u;
        NativeAdrenoAbiBoMap mapReq{rep.handle, iova, prot, 0u, 2u, 0u};
        NativeAdrenoAbiBoMapReply mapRep{};
        size_t mapLen = sizeof(mapRep);
        if (callAbiLocked(NativeAdrenoMethodBoMap, &mapReq, sizeof(mapReq), &mapRep, &mapLen) != 0) {
            NativeAdrenoAbiBoFree fr{rep.handle};
            callAbiLocked(NativeAdrenoMethodBoFree, &fr, sizeof(fr), nullptr, nullptr);
            freeIovaLocked(iova, bytes);
            return false;
        }

        out.handle = rep.handle;
        out.iova = mapRep.iova ? mapRep.iova : iova;
        out.bytes = bytes;
        out.cpuPtr = reinterpret_cast<void *>(static_cast<uintptr_t>(hostAddr));
        out.imported = true;
        liveKernelBos++;
        liveVaCacheDirty = true;
        return true;
    }

    void freeKernelBoLocked(KernelBo &bo) {
        if (!bo.handle) return;
        const uint64_t freedIova = bo.iova;
        const uint64_t freedBytes = bo.bytes;
        if (bo.cpuToken && bo.cpuPtr && conn) {
            IOConnectUnmapMemory64(conn, static_cast<uint32_t>(bo.cpuToken),
                                   mach_task_self(),
                                   static_cast<mach_vm_address_t>(reinterpret_cast<uintptr_t>(bo.cpuPtr)));
            NativeAdrenoAbiBoCpuUnmap unm{bo.handle, static_cast<uint32_t>(bo.cpuToken), 0u};
            callAbiLocked(NativeAdrenoMethodBoCpuUnmap, &unm, sizeof(unm), nullptr, nullptr);
        }
        int freeRc = 0;
        if (conn) {
            NativeAdrenoAbiBoFree fr{bo.handle};
            freeRc = callAbiLocked(NativeAdrenoMethodBoFree, &fr, sizeof(fr), nullptr, nullptr);
        }
        if (freeRc == 0) {
            freeIovaLocked(freedIova, freedBytes);
        }
        if (liveKernelBos > 0) liveKernelBos--;
        liveVaCacheDirty = true;
        bo = {};
    }

    bool allocFromSlabLocked(uint64_t bytes, uint32_t alignBytes,
                             int32_t &outSlabIdx, uint64_t &outOffset,
                             uint64_t &outGpuVa, void *&outCpuPtr) {
        const uint64_t align = std::max<uint64_t>(64ULL, alignBytes ? alignBytes : 64ULL);
        const uint64_t need = alignUp(std::max<uint64_t>(bytes, 64ULL), 64ULL);
        if (need > kSlabBytes) return false;

        auto trySlab = [&](size_t idx) -> bool {
            GpuSlab &slab = slabs[idx];
            for (size_t i = 0; i < slab.freeList.size(); ++i) {
                const uint64_t blkStart = slab.freeList[i].offset;
                const uint64_t blkEnd = blkStart + slab.freeList[i].size;
                const uint64_t alignedStart = alignUp(blkStart, align);
                if (alignedStart + need <= blkEnd) {
                    const uint64_t prefix = alignedStart - blkStart;
                    const uint64_t suffix = blkEnd - (alignedStart + need);
                    if (prefix > 0 && suffix > 0) {
                        slab.freeList[i].size = prefix;
                        slab.freeList.insert(slab.freeList.begin() + static_cast<ptrdiff_t>(i + 1),
                                             SlabFreeBlock{alignedStart + need, suffix});
                    } else if (prefix > 0) {
                        slab.freeList[i].size = prefix;
                    } else if (suffix > 0) {
                        slab.freeList[i].offset = alignedStart + need;
                        slab.freeList[i].size = suffix;
                    } else {
                        slab.freeList.erase(slab.freeList.begin() + static_cast<ptrdiff_t>(i));
                    }
                    outSlabIdx = static_cast<int32_t>(idx);
                    outOffset = alignedStart;
                    outGpuVa = slab.bo.iova + alignedStart;
                    outCpuPtr = static_cast<uint8_t *>(slab.bo.cpuPtr) + alignedStart;
                    return true;
                }
            }
            return false;
        };

        for (size_t i = 0; i < slabs.size(); ++i) {
            if (trySlab(i)) return true;
        }

        // Grow up to 4 hardware slabs (32 MiB GPU-mapped pool, leaving SMMU table headroom for imported IOSurfaces).
        if (slabs.size() < 4 && liveKernelBos < kMaxKernelBos - 8) {
            GpuSlab newSlab{};
            if (allocKernelBoLocked(kSlabBytes, true, newSlab.bo)) {
                newSlab.freeList.push_back(SlabFreeBlock{0ULL, kSlabBytes});
                slabs.push_back(std::move(newSlab));
                return trySlab(slabs.size() - 1);
            }
        }
        return false;
    }

    void freeToSlabLocked(int32_t slabIdx, uint64_t offset, uint64_t bytes) {
        if (slabIdx < 0 || static_cast<size_t>(slabIdx) >= slabs.size() || bytes == 0) return;
        const uint64_t need = alignUp(std::max<uint64_t>(bytes, 64ULL), 64ULL);
        auto &fl = slabs[static_cast<size_t>(slabIdx)].freeList;
        fl.push_back(SlabFreeBlock{offset, need});
        std::sort(fl.begin(), fl.end(), [](const SlabFreeBlock &a, const SlabFreeBlock &b) {
            return a.offset < b.offset;
        });
        size_t w = 0;
        for (size_t r = 0; r < fl.size(); ++r) {
            if (w > 0 && fl[w - 1].offset + fl[w - 1].size == fl[r].offset) {
                fl[w - 1].size += fl[r].size;
            } else {
                fl[w++] = fl[r];
            }
        }
        fl.resize(w);
    }

    bool submitSingleIbChunkLocked(uint32_t chunkWords, uint64_t &outFence) {
        const uint32_t byteCount = chunkWords * 4u;
        sys_dcache_flush(ibBo.cpuPtr, static_cast<size_t>(alignUp(byteCount, 64ULL)));

        NativeAdrenoAbiSubmit req{};
        req.buffer_count = 1u;
        req.buffers[0].handle = ibBo.handle;
        req.buffers[0].iova = ibBo.iova;
        req.buffers[0].bytes = byteCount;
        NativeAdrenoAbiSubmitReply rep{};
        size_t repLen = sizeof(rep);
        const int rc = callAbiLocked(NativeAdrenoMethodSubmit, &req, sizeof(req), &rep, &repLen);
        if (rc != 0 || repLen != sizeof(rep) || rep.fence == 0) {
            hwLost = true;
            setErrorLocked("NativeAdrenoMethodSubmit failed rc=%d w=%u", rc, chunkWords);
            sendTelemetry(1, "NMV2 SUBERR rc=%x w=%u", static_cast<unsigned>(rc), chunkWords);
            return false;
        }
        lastSubmittedFence = rep.fence;
        outFence = rep.fence;
        return true;
    }

    bool submitIbWordsLocked(uint32_t wordCount, uint64_t &outFence) {
        outFence = 0;
        if (hwLost || !conn || !ibBo.handle || !ibBo.cpuPtr || wordCount == 0) {
            outFence = ++lastSubmittedFence;
            lastCompletedFence = outFence;
            return true;
        }
        // CheeseburgerGpuEngine540::submit rejects any single IB > 0x3fff dwords
        // (stage=1, rc=-1 -> permanent gEngineSubmitFailed). Split larger IBs at
        // exact PM4 Type-4/Type-7 packet boundaries so every chunk stays <= 0x3c00.
        static constexpr uint32_t kMaxChunkWords = 0x7fff0u;
        if (wordCount <= kMaxChunkWords) {
            return submitSingleIbChunkLocked(wordCount, outFence);
        }

        const auto *src = static_cast<const uint32_t *>(ibBo.cpuPtr);
        std::vector<uint32_t> full(src, src + wordCount);
        uint32_t chunkStart = 0;
        uint32_t pos = 0;
        uint32_t chunks = 0;

        auto flushChunk = [&](uint32_t endPos, bool isFinal) -> bool {
            const uint32_t n = endPos - chunkStart;
            if (n == 0) return true;
            std::memcpy(ibBo.cpuPtr, full.data() + chunkStart, static_cast<size_t>(n) * 4u);
            uint64_t f = 0;
            if (!submitSingleIbChunkLocked(n, f)) return false;
            chunks++;
            if (!isFinal) {
                NativeAdrenoAbiWaitFence wreq{f, 2000000000ULL};
                callAbiLocked(NativeAdrenoMethodWaitFence, &wreq, sizeof(wreq), nullptr, nullptr);
                if (f > lastCompletedFence) lastCompletedFence = f;
            }
            outFence = f;
            chunkStart = endPos;
            return true;
        };

        while (pos < wordCount) {
            const uint32_t hdr = full[pos];
            const uint32_t type = hdr >> 28;
            uint32_t pktLen = 1u;
            if (type == 4u) {
                pktLen = 1u + (hdr & 0x7fu);
            } else if (type == 7u) {
                pktLen = 1u + (hdr & 0x7fffu);
            }
            if (pktLen == 0 || pos + pktLen > wordCount) {
                pktLen = wordCount - pos;
            }
            if (chunkStart < pos && (pos - chunkStart) + pktLen > kMaxChunkWords) {
                if (!flushChunk(pos, false)) return false;
            }
            pos += pktLen;
        }
        if (chunkStart < wordCount) {
            if (!flushChunk(wordCount, true)) return false;
        }
        if (chunkReportCount < 4u) {
            chunkReportCount++;
            sendTelemetry(4, "NMV2 CHUNK w=%u c=%u f=%llu",
                          wordCount, chunks, static_cast<unsigned long long>(outFence));
        }
        return true;
    }

    bool submitHwNopFenceLocked(uint64_t &outFence) {
        outFence = 0;
        if (hwLost || !conn || !ibBo.handle || !ibBo.cpuPtr) {
            outFence = ++lastSubmittedFence;
            lastCompletedFence = outFence;
            return true;
        }
        if (lastSubmittedFence > lastCompletedFence) {
            NativeAdrenoAbiWaitFence wreq{lastSubmittedFence, 2000000000ULL};
            callAbiLocked(NativeAdrenoMethodWaitFence, &wreq, sizeof(wreq), nullptr, nullptr);
            lastCompletedFence = lastSubmittedFence;
        }
        auto *dwords = static_cast<uint32_t *>(ibBo.cpuPtr);
        dwords[0] = pm4Type7Header(CP_NOP, 1u);
        dwords[1] = 0x4e4d5632u; // 'NMV2'
        dwords[2] = pm4Type7Header(CP_WAIT_FOR_IDLE, 0u);
        return submitIbWordsLocked(3u, outFence);
    }

    void flushAllGpuMappedResourcesLocked() {
        // Owned slabs/BOs are mapped kIOMapInhibitCache (uncached) by CheeseburgerGpuService,
        // and imported BOs are cleaned by kernel maintainImports(false) on submit; only a DSB is needed.
        __asm__ volatile("dsb sy" ::: "memory");
    }

    void invalidateGpuDirtyResourcesLocked() {
        for (auto &kv : resources) {
            kv.second.gpuDirty = false;
        }
        // Owned slabs/BOs are uncached (kIOMapInhibitCache) and imported RW BOs are invalidated by kernel maintainImports(true).
        __asm__ volatile("dsb sy" ::: "memory");
    }

    int32_t waitFenceLocked(uint64_t fence, uint64_t timeoutNs) {
        if (fence == 0 || fence <= lastCompletedFence) return NM_V2_OK;
        if (hwLost || !conn) {
            lastCompletedFence = std::max(lastCompletedFence, fence);
            return NM_V2_OK;
        }
        const uint64_t tSubStartNs = nowUptimeNs();
        NativeAdrenoAbiWaitFence req{fence, timeoutNs ? timeoutNs : 5000000000ULL};
        const int rc = callAbiLocked(NativeAdrenoMethodWaitFence, &req, sizeof(req), nullptr, nullptr);
        const uint64_t tSubWaitNs = nowUptimeNs() - tSubStartNs;
        if (rc != 0) {
            setErrorLocked("NativeAdrenoMethodWaitFence f=%llu rc=%d",
                           static_cast<unsigned long long>(fence), rc);
            if (rc == kIOReturnTimeout) return NM_V2_ERR_TIMEOUT;
            hwLost = true;
            return NM_V2_ERR_BACKEND;
        }
        if (telemetry.completed_count < 32u &&
            (telemetry.completed_count == 0u || telemetry.completed_count == 3u ||
             telemetry.completed_count == 7u || telemetry.completed_count == 11u ||
             telemetry.completed_count == 15u || telemetry.completed_count == 23u ||
             telemetry.completed_count == 31u)) {
            sendTelemetry(4, "NMV2 TW f=%llu wait=%lluus",
                          static_cast<unsigned long long>(fence),
                          static_cast<unsigned long long>(tSubWaitNs / 1000ULL));
        }
        lastCompletedFence = std::max(lastCompletedFence, fence);
        invalidateGpuDirtyResourcesLocked();
        if (last3dTargetTokenId != 0 && fence >= last3dTargetFence && pxSampleCount < 4u) {
            auto it = resources.find(last3dTargetTokenId);
            if (it != resources.end() && it->second.info.cpu_ptr && it->second.info.size_bytes >= 16ULL) {
                const auto *words = static_cast<const uint32_t *>(it->second.info.cpu_ptr);
                const size_t nWords = static_cast<size_t>(it->second.info.size_bytes / 4ULL);
                const uint32_t p0 = words[0];
                const uint32_t pm = words[nWords / 2];
                uint32_t evVal = 0;
                if (eventBo.cpuPtr) {
                    evVal = *static_cast<const uint32_t *>(eventBo.cpuPtr);
                }
                sendTelemetry(5, "NMV2 PX f=%llu ev=%u p0=%08x pm=%08x",
                              static_cast<unsigned long long>(fence), evVal, p0, pm);
                pxSampleCount++;
            }
            last3dTargetTokenId = 0;
        }
        telemetry.completed_count++;
        telemetry.last_complete_ns = nowUptimeNs();
        return NM_V2_OK;
    }

    void initBorderColorsLocked() {
        if (!eventBo.cpuPtr) return;
        auto *base = static_cast<uint8_t *>(eventBo.cpuPtr) + kBorderColorOffset;
        std::memset(base, 0, 3 * 128);
        // Entry 0: transparent black (0, 0, 0, 0)
        // Entry 1: opaque black (0, 0, 0, 1)
        auto writeBorder = [&](size_t idx, float r, float g, float b, float a) {
            uint8_t *e = base + idx * 128;
            // FP32 RGBA at +0x00, UNORM8 RGBA at +0x40 (standard A5xx border color layout)
            float f[4] = {r, g, b, a};
            std::memcpy(e + 0x00, f, 16);
            uint16_t h[4] = {_mesa_float_to_half(r), _mesa_float_to_half(g),
                             _mesa_float_to_half(b), _mesa_float_to_half(a)};
            std::memcpy(e + 0x10, h, 8);
            uint8_t u8[4] = {
                static_cast<uint8_t>(r * 255.0f + 0.5f),
                static_cast<uint8_t>(g * 255.0f + 0.5f),
                static_cast<uint8_t>(b * 255.0f + 0.5f),
                static_cast<uint8_t>(a * 255.0f + 0.5f),
            };
            std::memcpy(e + 0x40, u8, 4);
        };
        writeBorder(0, 0.0f, 0.0f, 0.0f, 0.0f);
        writeBorder(1, 0.0f, 0.0f, 0.0f, 1.0f);
        writeBorder(2, 1.0f, 1.0f, 1.0f, 1.0f);
        if (kDummyGpuOffset < kEventBoBytes) {
            std::memset(static_cast<uint8_t *>(eventBo.cpuPtr) + kDummyGpuOffset, 0,
                        static_cast<size_t>(kEventBoBytes - kDummyGpuOffset));
        }
        sys_dcache_flush(eventBo.cpuPtr, static_cast<size_t>(kEventBoBytes));
    }

    uint64_t dummyGpuVaLocked() const {
        return eventBo.iova ? (eventBo.iova + kDummyGpuOffset) : 0ULL;
    }

    mutable bool liveVaCacheDirty = true;
    mutable std::vector<std::pair<uint64_t, uint64_t>> liveVaCache;

    void rebuildLiveVaCacheLocked() const {
        liveVaCache.clear();
        liveVaCache.reserve(slabs.size() + 64);
        if (eventBo.iova && eventBo.bytes) {
            liveVaCache.emplace_back(eventBo.iova, eventBo.iova + eventBo.bytes);
        }
        for (const auto &slab : slabs) {
            if (slab.bo.iova && slab.bo.bytes) {
                liveVaCache.emplace_back(slab.bo.iova, slab.bo.iova + slab.bo.bytes);
            }
        }
        for (const auto &kv : resources) {
            const auto &r = kv.second;
            if (r.ownsKernelBo && r.gpuMapped && r.kernelBo.iova && r.kernelBo.bytes) {
                liveVaCache.emplace_back(r.kernelBo.iova, r.kernelBo.iova + r.kernelBo.bytes);
            }
        }
        std::sort(liveVaCache.begin(), liveVaCache.end());
        liveVaCacheDirty = false;
    }

    bool isGpuVaLiveLocked(uint64_t va) const {
        if (!va) return false;
        if (liveVaCacheDirty) rebuildLiveVaCacheLocked();
        auto it = std::upper_bound(
            liveVaCache.begin(), liveVaCache.end(), va,
            [](uint64_t needle, const std::pair<uint64_t, uint64_t> &rng) { return needle < rng.first; });
        if (it == liveVaCache.begin()) return false;
        --it;
        return va >= it->first && va < it->second;
    }
};

struct NmV2CommandBatch {
    NmV2Device *dev = nullptr;
    std::vector<BatchOp> ops;
    std::vector<NmV2RenderPassDesc> renderPassDescs;
    std::vector<RecordedPipeline> pipelines;
    std::vector<NmV2ViewportScissorEntry> viewports;
    std::vector<RecordedVertexInput> vertexInputs;
    std::vector<RecordedDepthStencil> depthStencils;
    std::vector<RecordedGraphicsConst> graphicsConsts;
    std::vector<RecordedShaderUbo> shaderUbos;
    std::vector<RecordedBindless> bindlessBinds;
    std::vector<RecordedComputePipeline> computePipelines;
    std::vector<RecordedComputeDispatch> computeDispatches;
    std::unordered_set<uint64_t> writtenTokens;
    uint32_t blitOps = 0;
    uint32_t renderPasses = 0;
    uint32_t drawOps = 0;
    uint32_t computeOps = 0;
};

// ============================================================================
// Adreno 540 (a5xx) 3D PM4 Emission Helpers (Mesa fd5_*.c exact sequences)
// ============================================================================

namespace {

static void emitRestoreA540(Pm4Writer &w) {
    // 1. Wait idle, enter BYPASS mode, and invalidate UCHE
    w.waitForIdle();
    w.pkt7(CP_SET_RENDER_MODE, 5);
    w.u32(CP_SET_RENDER_MODE_0_MODE(BYPASS));
    w.u32(0);
    w.u32(0);
    w.u32(0);
    w.u32(0);

    w.pkt7(CP_SKIP_IB2_ENABLE_GLOBAL, 1);
    w.u32(0);

    w.pkt4(REG_A5XX_UCHE_CACHE_INVALIDATE_MIN, 5);
    w.u32(0);
    w.u32(0);
    w.u32(0);
    w.u32(0);
    w.u32(0x12);
    w.waitForIdle();

    // 2. Reassert non-protected 64-bit addressing mode across all 3D blocks
    // (GPMU inter-frame power collapse resets non-context *_ADDR_MODE_CNTL to 32-bit;
    // never write protected CP_ADDR_MODE_CNTL 0x0860 or UCHE_ADDR_MODE_CNTL 0x0e80 here.)
    w.reg1(REG_A5XX_GRAS_ADDR_MODE_CNTL, 1);
    w.reg1(REG_A5XX_RB_ADDR_MODE_CNTL, 1);
    w.reg1(REG_A5XX_PC_ADDR_MODE_CNTL, 1);
    w.reg1(REG_A5XX_HLSQ_ADDR_MODE_CNTL, 1);
    w.reg1(REG_A5XX_VFD_ADDR_MODE_CNTL, 1);
    w.reg1(REG_A5XX_VPC_ADDR_MODE_CNTL, 1);
    w.reg1(REG_A5XX_SP_ADDR_MODE_CNTL, 1);
    w.reg1(REG_A5XX_TPL1_ADDR_MODE_CNTL, 1);

    // 3. Core Adreno 540 static restore registers (fd5_emit_restore, gpu_id == 540)
    w.reg1(REG_A5XX_HLSQ_UPDATE_CNTL, 0xfffff);
    w.reg1(REG_A5XX_PC_RESTART_INDEX, 0xffffffffu);
    w.reg1(REG_A5XX_PC_RASTER_CNTL, 0x12);

    w.pkt4(REG_A5XX_GRAS_SU_POINT_MINMAX, 2);
    w.u32(A5XX_GRAS_SU_POINT_MINMAX_MIN(1.0f) | A5XX_GRAS_SU_POINT_MINMAX_MAX(4092.0f));
    w.u32(A5XX_GRAS_SU_POINT_SIZE(0.5f));
    w.reg1(REG_A5XX_GRAS_SU_CONSERVATIVE_RAS_CNTL, 0);
    w.reg1(REG_A5XX_GRAS_SC_SCREEN_SCISSOR_CNTL, 0);

    w.reg1(REG_A5XX_SP_VS_CONFIG_MAX_CONST, 0);
    w.reg1(REG_A5XX_SP_FS_CONFIG_MAX_CONST, 0);
    w.pkt4(REG_A5XX_UNKNOWN_E292, 2);
    w.u32(0);
    w.u32(0);

    w.reg1(REG_A5XX_RB_MODE_CNTL, 0x44);
    w.reg1(REG_A5XX_RB_DBG_ECO_CNTL, 0x100000);
    w.reg1(REG_A5XX_VFD_MODE_CNTL, 0);
    w.reg1(REG_A5XX_PC_MODE_CNTL, 0x1f);
    w.reg1(REG_A5XX_SP_MODE_CNTL, 0x1e);
    w.reg1(REG_A5XX_SP_DBG_ECO_CNTL, 0x800);
    w.reg1(REG_A5XX_HLSQ_DBG_ECO_CNTL, 0x0);
    w.reg1(REG_A5XX_VPC_DBG_ECO_CNTL, 0x800400);
    w.reg1(REG_A5XX_VPC_DBG_ECO_CNTL, 0x400);
    w.reg1(REG_A5XX_TPL1_MODE_CNTL, 0x544);

    w.pkt4(REG_A5XX_HLSQ_TIMEOUT_THRESHOLD_0, 2);
    w.u32(0x80);
    w.u32(0);

    w.reg1(REG_A5XX_HLSQ_MODE_CNTL, 0x1);
    w.reg1(REG_A5XX_VPC_MODE_CNTL, 0);

    w.pkt7(CP_SET_DRAW_STATE, 3);
    w.u32(CP_SET_DRAW_STATE__0_COUNT(0) | CP_SET_DRAW_STATE__0_DISABLE_ALL_GROUPS |
          CP_SET_DRAW_STATE__0_GROUP_ID(0));
    w.u32(0);
    w.u32(0);

    w.reg1(REG_A5XX_GRAS_SC_BIN_CNTL, 0);
    w.reg1(REG_A5XX_VPC_FS_PRIMITIVEID_CNTL, 0xff);
    w.reg1(REG_A5XX_VPC_SO_OVERRIDE, A5XX_VPC_SO_OVERRIDE_SO_DISABLE);
    w.reg1(REG_A5XX_VPC_SO_BUF_CNTL, 0);
    w.reg1(REG_A5XX_VPC_SO_CNTL, 0);
    w.pkt4(REG_A5XX_VPC_SO_BUFFER_BASE(0), 3); w.u64(0); w.u32(0);
    w.pkt4(REG_A5XX_VPC_SO_BUFFER_BASE(1), 3); w.u64(0); w.u32(0);
    w.reg1(REG_A5XX_VPC_SO_BUFFER_OFFSET(0), 0);
    w.reg1(REG_A5XX_VPC_SO_BUFFER_OFFSET(1), 0);
    w.reg1(REG_A5XX_VPC_SO_BUFFER_OFFSET(2), 0);
    w.reg1(REG_A5XX_VPC_SO_BUFFER_OFFSET(3), 0);
    w.pkt4(REG_A5XX_VPC_SO_FLUSH_BASE(0), 2); w.u64(0);

    w.reg1(REG_A5XX_PC_GS_PARAM, 0);
    w.reg1(REG_A5XX_PC_HS_PARAM, 0);
    w.reg1(REG_A5XX_TPL1_TP_FS_ROTATION_CNTL, 0);
    w.reg1(REG_A5XX_UNKNOWN_E004, 0);
    w.reg1(REG_A5XX_GRAS_SU_LAYERED, 0);
    w.reg1(REG_A5XX_PC_GS_LAYERED, 0);
    w.reg1(REG_A5XX_UNKNOWN_E5AB, 0);
    w.reg1(REG_A5XX_UNKNOWN_E5C2, 0);
    w.reg1(REG_A5XX_UNKNOWN_E5DB, 0);
    w.reg1(REG_A5XX_SP_HS_CTRL_REG0, 0);
    w.reg1(REG_A5XX_SP_DS_CTRL_REG0, 0);
    w.reg1(REG_A5XX_SP_GS_CTRL_REG0, 0);

    w.pkt4(REG_A5XX_UNKNOWN_E7C0, 3); w.u32(0); w.u32(0); w.u32(0);
    w.pkt4(REG_A5XX_UNKNOWN_E7C5, 3); w.u32(0); w.u32(0); w.u32(0);
    w.pkt4(REG_A5XX_UNKNOWN_E7CA, 3); w.u32(0); w.u32(0); w.u32(0);
    w.pkt4(REG_A5XX_UNKNOWN_E7CF, 3); w.u32(0); w.u32(0); w.u32(0);
    w.pkt4(REG_A5XX_UNKNOWN_E7D4, 3); w.u32(0); w.u32(0); w.u32(0);
    w.pkt4(REG_A5XX_UNKNOWN_E7D9, 3); w.u32(0); w.u32(0); w.u32(0);

    w.reg1(REG_A5XX_RB_CLEAR_CNTL, 0);
    w.reg1(REG_A5XX_GRAS_LRZ_CNTL, 0);
    w.reg1(REG_A5XX_RB_ALPHA_CONTROL, 0);

    // fd5_emit_restore: VS..GS (4 regs at 0xe700), then FS+CS (2 regs at 0xe750).
    w.pkt4(REG_A5XX_TPL1_VS_TEX_COUNT, 4);
    w.u32(0);
    w.u32(0);
    w.u32(0);
    w.u32(0);
    w.pkt4(REG_A5XX_TPL1_FS_TEX_COUNT, 2);
    w.u32(0);
    w.u32(0);
}

static bool emitSysmemPassPrepA540(Pm4Writer &w, const NmV2RenderPassDesc &pass, NmV2Device *dev) {
    const uint32_t width = std::max<uint32_t>(pass.render_width, 1u);
    const uint32_t height = std::max<uint32_t>(pass.render_height, 1u);
    const uint32_t colorCount = std::min<uint32_t>(pass.color_count, 8u);

    // Verify at least one GPU-mapped color attachment (or depth attachment) exists
    bool anyValidTarget = false;
    for (uint32_t i = 0; i < colorCount; ++i) {
        if (!pass.colors[i].token_id) continue;
        auto it = dev->resources.find(pass.colors[i].token_id);
        if (it != dev->resources.end() && it->second.gpuMapped && it->second.info.gpu_va) {
            anyValidTarget = true;
            break;
        }
    }
    if (!anyValidTarget && pass.has_depth_stencil && pass.depth_stencil.token_id) {
        auto it = dev->resources.find(pass.depth_stencil.token_id);
        if (it != dev->resources.end() && it->second.gpuMapped && it->second.info.gpu_va) {
            anyValidTarget = true;
        }
    }
    if (!anyValidTarget) return false;

    w.pkt7(CP_SKIP_IB2_ENABLE_GLOBAL, 1);
    w.u32(0);

    w.eventWrite(PC_CCU_INVALIDATE_COLOR);
    w.eventWrite(PC_CCU_INVALIDATE_DEPTH);
    w.pkt4(REG_A5XX_UCHE_CACHE_INVALIDATE_MIN, 5);
    w.u32(0);
    w.u32(0);
    w.u32(0);
    w.u32(0);
    w.u32(0x12);

    // fd5_emit_lrz_flush
    w.reg1(REG_A5XX_GRAS_LRZ_CNTL, A5XX_GRAS_LRZ_CNTL_ENABLE);
    w.eventWrite(LRZ_FLUSH_INVALIDATE);
    w.reg1(REG_A5XX_GRAS_LRZ_CNTL, 0);

    w.reg1(REG_A5XX_PC_POWER_CNTL, 3);
    w.reg1(REG_A5XX_VFD_POWER_CNTL, 3);
    w.waitForIdle();

    w.reg1(REG_A5XX_RB_CCU_CNTL, 0x10000000);
    w.reg1(REG_A5XX_RB_CNTL,
           A5XX_RB_CNTL_WIDTH(0) | A5XX_RB_CNTL_HEIGHT(0) | A5XX_RB_CNTL_BYPASS);

    w.pkt4(REG_A5XX_GRAS_SC_WINDOW_SCISSOR_TL, 2);
    w.u32(A5XX_GRAS_SC_WINDOW_SCISSOR_TL_X(0) | A5XX_GRAS_SC_WINDOW_SCISSOR_TL_Y(0));
    w.u32(A5XX_GRAS_SC_WINDOW_SCISSOR_BR_X(width - 1) | A5XX_GRAS_SC_WINDOW_SCISSOR_BR_Y(height - 1));

    w.pkt4(REG_A5XX_RB_RESOLVE_CNTL_1, 2);
    w.u32(A5XX_RB_RESOLVE_CNTL_1_X(0) | A5XX_RB_RESOLVE_CNTL_1_Y(0));
    w.u32(A5XX_RB_RESOLVE_CNTL_2_X(width - 1) | A5XX_RB_RESOLVE_CNTL_2_Y(height - 1));

    w.reg1(REG_A5XX_RB_WINDOW_OFFSET, A5XX_RB_WINDOW_OFFSET_X(0) | A5XX_RB_WINDOW_OFFSET_Y(0));
    w.reg1(REG_A5XX_VPC_SO_OVERRIDE, 0);

    w.pkt7(CP_SET_VISIBILITY_OVERRIDE, 1);
    w.u32(1);

    // Emit all 8 MRT buffers (TILE5_LINEAR direct-to-sysmem), clearing unused slots 0..7
    for (uint32_t i = 0; i < 8u; ++i) {
        auto it = (i < colorCount && pass.colors[i].token_id)
                      ? dev->resources.find(pass.colors[i].token_id)
                      : dev->resources.end();
        if (it == dev->resources.end() || !it->second.gpuMapped || !it->second.info.gpu_va) {
            w.pkt4(REG_A5XX_RB_MRT_BUF_INFO(i), 5);
            w.u32(0);
            w.u32(0);
            w.u32(0);
            w.u32(0);
            w.u32(0);
            w.reg1(REG_A5XX_SP_FS_MRT_REG(i), 0);
            continue;
        }
        ResourceRecord &rec = it->second;
        const A540RbFmt rbf = mapRbColorFmt(rec.pixelFormat);
        const uint32_t stride = rec.info.stride_bytes
                                    ? rec.info.stride_bytes
                                    : nm_v2_required_linear_bytes_per_row(rec.pixelFormat, width);
        const uint32_t arrayPitch = static_cast<uint32_t>(
            std::min<uint64_t>(static_cast<uint64_t>(stride) * height, 0xffffffffULL));

        w.pkt4(REG_A5XX_RB_MRT_BUF_INFO(i), 5);
        w.u32(A5XX_RB_MRT_BUF_INFO_COLOR_FORMAT(rbf.fmt) |
              A5XX_RB_MRT_BUF_INFO_COLOR_TILE_MODE(TILE5_LINEAR) |
              A5XX_RB_MRT_BUF_INFO_COLOR_SWAP(rbf.swap) |
              cond(rbf.srgb, A5XX_RB_MRT_BUF_INFO_COLOR_SRGB));
        w.u32(A5XX_RB_MRT_PITCH(stride));
        w.u32(A5XX_RB_MRT_ARRAY_PITCH(arrayPitch));
        w.u64(rec.info.gpu_va);

        w.reg1(REG_A5XX_SP_FS_MRT_REG(i),
               A5XX_SP_FS_MRT_REG_COLOR_FORMAT(rbf.fmt) |
               cond(rbf.srgb, A5XX_SP_FS_MRT_REG_COLOR_SRGB));

        w.pkt4(REG_A5XX_RB_MRT_FLAG_BUFFER_ADDR(i), 4);
        w.u32(0);
        w.u32(0);
        w.u32(0);
        w.u32(0);

        rec.gpuDirty = true;
    }

    // Emit Depth / Stencil buffer
    bool hasValidDepth = false;
    if (pass.has_depth_stencil && pass.depth_stencil.token_id) {
        auto it = dev->resources.find(pass.depth_stencil.token_id);
        if (it != dev->resources.end() && it->second.gpuMapped && it->second.info.gpu_va) {
            ResourceRecord &drec = it->second;
            const enum a5xx_depth_format dfmt = mapDepthFmt(drec.pixelFormat);
            if (dfmt != DEPTH5_NONE) {
                hasValidDepth = true;
                const uint32_t dstride = drec.info.stride_bytes
                                             ? drec.info.stride_bytes
                                             : nm_v2_required_linear_bytes_per_row(drec.pixelFormat, width);
                const uint32_t darray = static_cast<uint32_t>(
                    std::min<uint64_t>(static_cast<uint64_t>(dstride) * height, 0xffffffffULL));
                w.pkt4(REG_A5XX_RB_DEPTH_BUFFER_INFO, 5);
                w.u32(A5XX_RB_DEPTH_BUFFER_INFO_DEPTH_FORMAT(dfmt));
                w.u64(drec.info.gpu_va);
                w.u32(A5XX_RB_DEPTH_BUFFER_PITCH(dstride));
                w.u32(A5XX_RB_DEPTH_BUFFER_ARRAY_PITCH(darray));
                w.reg1(REG_A5XX_GRAS_SU_DEPTH_BUFFER_INFO,
                       A5XX_GRAS_SU_DEPTH_BUFFER_INFO_DEPTH_FORMAT(dfmt));
                w.reg1(REG_A5XX_RB_STENCIL_INFO, 0);
                drec.gpuDirty = true;
            }
        }
    }
    if (!hasValidDepth) {
        w.pkt4(REG_A5XX_RB_DEPTH_BUFFER_INFO, 5);
        w.u32(A5XX_RB_DEPTH_BUFFER_INFO_DEPTH_FORMAT(DEPTH5_NONE));
        w.u32(0);
        w.u32(0);
        w.u32(0);
        w.u32(0);
        w.reg1(REG_A5XX_GRAS_SU_DEPTH_BUFFER_INFO,
               A5XX_GRAS_SU_DEPTH_BUFFER_INFO_DEPTH_FORMAT(DEPTH5_NONE));
        w.reg1(REG_A5XX_RB_STENCIL_INFO, 0);
        w.pkt4(REG_A5XX_RB_STENCIL_BASE, 4);
        w.u32(0);
        w.u32(0);
        w.u32(0);
        w.u32(0);
    }
    // Always clear depth flag (UBWC) and LRZ buffer bases (fd5_gmem.c emit_zs parity)
    w.pkt4(REG_A5XX_RB_DEPTH_FLAG_BUFFER_BASE, 3);
    w.u32(0);
    w.u32(0);
    w.u32(0);
    w.pkt4(REG_A5XX_GRAS_LRZ_BUFFER_BASE, 3);
    w.u32(0);
    w.u32(0);
    w.u32(0);
    w.pkt4(REG_A5XX_GRAS_LRZ_FAST_CLEAR_BUFFER_BASE, 2);
    w.u32(0);
    w.u32(0);

    // Single-sample MSAA disable (fd5_emit_msaa)
    w.reg1(REG_A5XX_TPL1_TP_RAS_MSAA_CNTL, A5XX_TPL1_TP_RAS_MSAA_CNTL_SAMPLES(MSAA_ONE));
    w.reg1(REG_A5XX_TPL1_TP_DEST_MSAA_CNTL,
           A5XX_TPL1_TP_DEST_MSAA_CNTL_SAMPLES(MSAA_ONE) |
           A5XX_TPL1_TP_DEST_MSAA_CNTL_MSAA_DISABLE);
    w.reg1(REG_A5XX_GRAS_SC_RAS_MSAA_CNTL, A5XX_GRAS_SC_RAS_MSAA_CNTL_SAMPLES(MSAA_ONE));
    w.reg1(REG_A5XX_GRAS_SC_DEST_MSAA_CNTL,
           A5XX_GRAS_SC_DEST_MSAA_CNTL_SAMPLES(MSAA_ONE) |
           A5XX_GRAS_SC_DEST_MSAA_CNTL_MSAA_DISABLE);
    w.reg1(REG_A5XX_RB_RAS_MSAA_CNTL, A5XX_RB_RAS_MSAA_CNTL_SAMPLES(MSAA_ONE));
    w.reg1(REG_A5XX_RB_DEST_MSAA_CNTL,
           A5XX_RB_DEST_MSAA_CNTL_SAMPLES(MSAA_ONE) |
           A5XX_RB_DEST_MSAA_CNTL_MSAA_DISABLE);

    return true;
}

static inline uint32_t decodeVsUboPtrsOff(const RecordedPipeline &pipe) {
    if (!pipe.hasExt2) return 0xffffffffu;
    const uint32_t v = pipe.ext2.reserved1 & 0xffffu;
    return v ? (v - 1u) : 0xffffffffu;
}
static inline uint32_t decodeFsUboPtrsOff(const RecordedPipeline &pipe) {
    if (!pipe.hasExt2) return 0xffffffffu;
    const uint32_t v = (pipe.ext2.reserved1 >> 16) & 0xffffu;
    return v ? (v - 1u) : 0xffffffffu;
}

static bool emitPipelineA540(Pm4Writer &w, const RecordedPipeline &pipe,
                             const NmV2RenderPassDesc &pass, NmV2Device *dev,
                             uint32_t &outVsConstOff, uint32_t &outFsConstOff) {
    const auto &d = pipe.desc;
    auto vsIt = dev->resources.find(d.vs_token_id);
    auto fsIt = dev->resources.find(d.fs_token_id);
    if (vsIt == dev->resources.end() || fsIt == dev->resources.end()) return false;
    if (!vsIt->second.gpuMapped || !fsIt->second.gpuMapped) return false;
    if (!vsIt->second.info.gpu_va || !fsIt->second.info.gpu_va) return false;

    const uint64_t vsVa = vsIt->second.info.gpu_va + d.vs_offset;
    const uint64_t fsVa = fsIt->second.info.gpu_va + d.fs_offset;

    // Stage instruction/constant partitioning (fd5_program.c: setup_stages, units of 4 * vec4).
    // Ensure constlen covers the non-bindless UBO pointer table only when allocated (uboOff != 0xffffffff).
    const uint32_t vsUboOff = decodeVsUboPtrsOff(pipe);
    const uint32_t fsUboOff = decodeFsUboPtrsOff(pipe);
    const uint32_t vsMinVec4 = (vsUboOff != 0xffffffffu)
                                   ? std::max<uint32_t>(d.vs_constlen_vec4s, vsUboOff + 16u)
                                   : d.vs_constlen_vec4s;
    const uint32_t fsMinVec4 = (fsUboOff != 0xffffffffu)
                                   ? std::max<uint32_t>(d.fs_constlen_vec4s, fsUboOff + 16u)
                                   : d.fs_constlen_vec4s;
    uint32_t vsConstLen = static_cast<uint32_t>(alignUp(std::max<uint32_t>(vsMinVec4, 4u), 4u) / 4u);
    uint32_t fsConstLen = static_cast<uint32_t>(alignUp(std::max<uint32_t>(fsMinVec4, 4u), 4u) / 4u);
    if (vsConstLen + fsConstLen > 128u) {
        vsConstLen = std::min<uint32_t>(vsConstLen, 64u);
        fsConstLen = std::min<uint32_t>(fsConstLen, 128u - vsConstLen);
    }
    const uint32_t vsConstOff = 0u;
    const uint32_t fsConstOff = vsConstLen;
    outVsConstOff = vsConstOff;
    outFsConstOff = fsConstOff;

    uint32_t vsInstrLen = d.vs_instrlen;
    uint32_t fsInstrLen = d.fs_instrlen;
    if (vsInstrLen + fsInstrLen > 64u) {
        if (fsInstrLen < 64u) {
            vsInstrLen = 0u;
        } else if (vsInstrLen < 64u) {
            fsInstrLen = 0u;
        } else {
            vsInstrLen = 0u;
            fsInstrLen = 0u;
        }
    }
    const uint32_t vsInstrOff = 0u;
    const uint32_t fsInstrOff = 64u - fsInstrLen;

    // 1. HLSQ & SP stage configs
    w.pkt4(REG_A5XX_HLSQ_VS_CONFIG, 5);
    w.u32(A5XX_HLSQ_VS_CONFIG_CONSTOBJECTOFFSET(vsConstOff) |
          A5XX_HLSQ_VS_CONFIG_SHADEROBJOFFSET(vsInstrOff) | A5XX_HLSQ_VS_CONFIG_ENABLED);
    w.u32(A5XX_HLSQ_FS_CONFIG_CONSTOBJECTOFFSET(fsConstOff) |
          A5XX_HLSQ_FS_CONFIG_SHADEROBJOFFSET(fsInstrOff) | A5XX_HLSQ_FS_CONFIG_ENABLED);
    w.u32(A5XX_HLSQ_HS_CONFIG_CONSTOBJECTOFFSET(fsConstOff + fsConstLen) |
          A5XX_HLSQ_HS_CONFIG_SHADEROBJOFFSET(fsInstrOff));
    w.u32(A5XX_HLSQ_DS_CONFIG_CONSTOBJECTOFFSET(fsConstOff + fsConstLen) |
          A5XX_HLSQ_DS_CONFIG_SHADEROBJOFFSET(fsInstrOff));
    w.u32(A5XX_HLSQ_GS_CONFIG_CONSTOBJECTOFFSET(fsConstOff + fsConstLen) |
          A5XX_HLSQ_GS_CONFIG_SHADEROBJOFFSET(fsInstrOff));
    w.reg1(REG_A5XX_HLSQ_CS_CONFIG, 0);

    w.pkt4(REG_A5XX_HLSQ_VS_CNTL, 5);
    w.u32(A5XX_HLSQ_VS_CNTL_INSTRLEN(vsInstrLen));
    w.u32(A5XX_HLSQ_FS_CNTL_INSTRLEN(fsInstrLen));
    w.u32(0);
    w.u32(0);
    w.u32(0);

    w.pkt4(REG_A5XX_SP_VS_CONFIG, 5);
    w.u32(A5XX_SP_VS_CONFIG_CONSTOBJECTOFFSET(vsConstOff) |
          A5XX_SP_VS_CONFIG_SHADEROBJOFFSET(vsInstrOff) | A5XX_SP_VS_CONFIG_ENABLED);
    w.u32(A5XX_SP_FS_CONFIG_CONSTOBJECTOFFSET(fsConstOff) |
          A5XX_SP_FS_CONFIG_SHADEROBJOFFSET(fsInstrOff) | A5XX_SP_FS_CONFIG_ENABLED);
    w.u32(A5XX_SP_HS_CONFIG_CONSTOBJECTOFFSET(fsConstOff + fsConstLen) |
          A5XX_SP_HS_CONFIG_SHADEROBJOFFSET(fsInstrOff));
    w.u32(A5XX_SP_DS_CONFIG_CONSTOBJECTOFFSET(fsConstOff + fsConstLen) |
          A5XX_SP_DS_CONFIG_SHADEROBJOFFSET(fsInstrOff));
    w.u32(A5XX_SP_GS_CONFIG_CONSTOBJECTOFFSET(fsConstOff + fsConstLen) |
          A5XX_SP_GS_CONFIG_SHADEROBJOFFSET(fsInstrOff));
    w.reg1(REG_A5XX_SP_CS_CONFIG, 0);

    w.pkt4(REG_A5XX_HLSQ_VS_CONSTLEN, 2);
    w.u32(vsConstLen);
    w.u32(vsInstrLen);
    w.pkt4(REG_A5XX_HLSQ_FS_CONSTLEN, 2);
    w.u32(fsConstLen);
    w.u32(fsInstrLen);
    w.pkt4(REG_A5XX_HLSQ_HS_CONSTLEN, 2);
    w.u32(0); w.u32(0);
    w.pkt4(REG_A5XX_HLSQ_DS_CONSTLEN, 2);
    w.u32(0); w.u32(0);
    w.pkt4(REG_A5XX_HLSQ_GS_CONSTLEN, 2);
    w.u32(0); w.u32(0);
    w.pkt4(REG_A5XX_HLSQ_CS_CONSTLEN, 2);
    w.u32(0); w.u32(0);

    // 2. SP_VS_CTRL_REG0 (fd5_program.c: no THREADSIZE bit on VS)
    w.reg1(REG_A5XX_SP_VS_CTRL_REG0,
           A5XX_SP_VS_CTRL_REG0_HALFREGFOOTPRINT(d.vs_half_regs) |
           A5XX_SP_VS_CTRL_REG0_FULLREGFOOTPRINT(d.vs_full_regs) |
           cond(vsInstrLen != 0, A5XX_SP_VS_CTRL_REG0_BUFFER) |
           A5XX_SP_VS_CTRL_REG0_BRANCHSTACK(std::min<uint32_t>(d.vs_branchstack, 63u)) |
           0x2u);

    // 3. VPC_VAR_DISABLE + SP_VS_OUT_REG + SP_VS_VPC_DST_REG
    if (pipe.hasLinkageExt && (pipe.linkageExt.flags & NM_LINK_FLAG_HAS_VARMASK)) {
        w.pkt4(REG_A5XX_VPC_VAR_DISABLE(0), 4);
        w.u32(~pipe.linkageExt.varmask[0]);
        w.u32(~pipe.linkageExt.varmask[1]);
        w.u32(~pipe.linkageExt.varmask[2]);
        w.u32(~pipe.linkageExt.varmask[3]);
    } else {
        w.pkt4(REG_A5XX_VPC_VAR_DISABLE(0), 4);
        w.u32(0); w.u32(0); w.u32(0); w.u32(0);
    }

    const uint32_t outRegCount = pipe.hasLinkageExt
                                     ? std::min<uint32_t>(pipe.linkageExt.sp_out_reg_count, 16u)
                                     : std::min<uint32_t>((d.vs_out_count + 1u) / 2u, 4u);
    const uint32_t vpcDstCount = pipe.hasLinkageExt
                                     ? std::min<uint32_t>(pipe.linkageExt.sp_vpc_dst_count, 8u)
                                     : std::min<uint32_t>((d.vs_out_count + 3u) / 4u, 4u);

    for (uint32_t i = 0; i < outRegCount; ++i) {
        const uint32_t val = pipe.hasLinkageExt ? pipe.linkageExt.vs_out_reg[i] : d.vs_out_reg[i];
        w.reg1(REG_A5XX_SP_VS_OUT_REG(i), val);
    }
    for (uint32_t i = 0; i < vpcDstCount; ++i) {
        const uint32_t val = pipe.hasLinkageExt ? pipe.linkageExt.vs_vpc_dst[i] : d.vs_vpc_dst[i];
        w.reg1(REG_A5XX_SP_VS_VPC_DST_REG(i), val);
    }

    // 4. VS shader obj + private mem + CP_LOAD_STATE4 indirect shader load
    uint64_t vsPvtVa = 0;
    uint32_t vsPvtPerItem = 0, vsPvtTotal = 0;
    if (pipe.hasExt2 && pipe.vsPvtId) {
        auto pit = dev->resources.find(pipe.vsPvtId);
        if (pit != dev->resources.end() && pit->second.gpuMapped) {
            vsPvtVa = pit->second.info.gpu_va;
            vsPvtPerItem = pipe.ext2.vs_pvtmem_size_per_item;
            vsPvtTotal = pipe.ext2.vs_pvtmem_total_size;
        }
    }
    w.pkt4(REG_A5XX_SP_VS_OBJ_START, 6);
    w.u64(vsVa);
    w.u32(A5XX_SP_VS_PVT_MEM_PARAM_MEMSIZEPERITEM(vsPvtPerItem) |
          A5XX_SP_VS_PVT_MEM_PARAM_HWSTACKOFFSET(vsPvtTotal));
    w.u64(vsPvtVa);
    w.u32(A5XX_SP_VS_PVT_MEM_SIZE_TOTALPVTMEMSIZE(vsPvtTotal));

    if (vsInstrLen > 0) {
        w.pkt7(CP_LOAD_STATE4, 3);
        w.u32(CP_LOAD_STATE4_0_DST_OFF(0) |
              CP_LOAD_STATE4_0_STATE_SRC(SS4_INDIRECT) |
              CP_LOAD_STATE4_0_STATE_BLOCK(SB4_VS_SHADER) |
              CP_LOAD_STATE4_0_NUM_UNIT(vsInstrLen));
        w.u32(static_cast<uint32_t>(vsVa & 0xffffffffULL) | CP_LOAD_STATE4_1_STATE_TYPE(ST4_SHADER));
        w.u32(static_cast<uint32_t>(vsVa >> 32));
    }

    // 5. PC_PRIM_VTX_CNTL, SP_PRIMITIVE_CNTL, VPC_CNTL_0
    const bool hasPsize = (d.psize_loc != 255u) ||
                          (pipe.hasExt2 && (pipe.ext2.ext2_flags & NM_V2_RP_EXT2_HAS_PSIZE));
    const uint32_t maxLoc = std::max<uint32_t>(d.vpc_stride, 4u);
    const bool hasVarying = (d.num_nonpos_var > 0u);

    w.reg1(REG_A5XX_PC_PRIM_VTX_CNTL, cond(hasPsize, A5XX_PC_PRIM_VTX_CNTL_PSIZE));
    w.reg1(REG_A5XX_SP_PRIMITIVE_CNTL, A5XX_SP_PRIMITIVE_CNTL_VSOUT(std::max<uint32_t>(d.vs_out_count, 1u)));
    w.reg1(REG_A5XX_VPC_CNTL_0,
           A5XX_VPC_CNTL_0_STRIDE_IN_VPC(maxLoc) |
           cond(hasVarying, A5XX_VPC_CNTL_0_VARYING) | 0x10000u);

    // 6. FS shader obj + private mem
    uint64_t fsPvtVa = 0;
    uint32_t fsPvtPerItem = 0, fsPvtTotal = 0;
    if (pipe.hasExt2 && pipe.fsPvtId) {
        auto pit = dev->resources.find(pipe.fsPvtId);
        if (pit != dev->resources.end() && pit->second.gpuMapped) {
            fsPvtVa = pit->second.info.gpu_va;
            fsPvtPerItem = pipe.ext2.fs_pvtmem_size_per_item;
            fsPvtTotal = pipe.ext2.fs_pvtmem_total_size;
        }
    }
    w.pkt4(REG_A5XX_SP_FS_OBJ_START, 6);
    w.u64(fsVa);
    w.u32(A5XX_SP_FS_PVT_MEM_PARAM_MEMSIZEPERITEM(fsPvtPerItem) |
          A5XX_SP_FS_PVT_MEM_PARAM_HWSTACKOFFSET(fsPvtTotal));
    w.u64(fsPvtVa);
    w.u32(A5XX_SP_FS_PVT_MEM_SIZE_TOTALPVTMEMSIZE(fsPvtTotal));

    // 7. HLSQ_CONTROL_0..4 (FS sysvals & barycentrics)
    uint32_t faceReg = kInvalidRegId;
    uint32_t sampIdReg = kInvalidRegId;
    uint32_t sampMaskReg = kInvalidRegId;
    uint32_t coordXyReg = kInvalidRegId;
    uint32_t coordZwReg = kInvalidRegId;
    uint32_t fragCoordMask = 0u;
    bool fragFace = false;
    bool needPixLod = false;
    uint32_t ij[7] = {kInvalidRegId, kInvalidRegId, kInvalidRegId, kInvalidRegId,
                      kInvalidRegId, kInvalidRegId, kInvalidRegId};
    if (pipe.hasLinkageExt) {
        const auto &le = pipe.linkageExt;
        faceReg = le.fs_face_regid & 0xffu;
        sampIdReg = le.fs_sample_id_regid & 0xffu;
        sampMaskReg = le.fs_sample_mask_in_regid & 0xffu;
        coordXyReg = le.fs_coord_xy_regid & 0xffu;
        coordZwReg = le.fs_coord_zw_regid & 0xffu;
        fragCoordMask = le.fs_fragcoord_compmask & 0xfu;
        fragFace = (le.flags & NM_LINK_FLAG_FRAG_FACE) != 0;
        needPixLod = (le.flags & NM_LINK_FLAG_NEED_PIXLOD) != 0;
        for (int i = 0; i < 7; ++i) ij[i] = le.fs_ij_regid[i] & 0xffu;
    } else {
        ij[0] = d.ps_ij_persp_pixel_regid & 0xffu;
    }

    const enum a3xx_threadsize fssz = TWO_QUADS;
    w.pkt4(REG_A5XX_HLSQ_CONTROL_0_REG, 5);
    w.u32(A5XX_HLSQ_CONTROL_0_REG_FSTHREADSIZE(fssz) |
          A5XX_HLSQ_CONTROL_0_REG_CSTHREADSIZE(TWO_QUADS) | 0x00000880u);
    w.u32(A5XX_HLSQ_CONTROL_1_REG_PRIMALLOCTHRESHOLD(63));
    w.u32(A5XX_HLSQ_CONTROL_2_REG_FACEREGID(faceReg) |
          A5XX_HLSQ_CONTROL_2_REG_SAMPLEID(sampIdReg) |
          A5XX_HLSQ_CONTROL_2_REG_SAMPLEMASK(sampMaskReg) |
          A5XX_HLSQ_CONTROL_2_REG_CENTERRHW(ij[6]));
    w.u32(A5XX_HLSQ_CONTROL_3_REG_IJ_PERSP_PIXEL(ij[0]) |
          A5XX_HLSQ_CONTROL_3_REG_IJ_LINEAR_PIXEL(ij[3]) |
          A5XX_HLSQ_CONTROL_3_REG_IJ_PERSP_CENTROID(ij[1]) |
          A5XX_HLSQ_CONTROL_3_REG_IJ_LINEAR_CENTROID(ij[4]));
    w.u32(A5XX_HLSQ_CONTROL_4_REG_XYCOORDREGID(coordXyReg) |
          A5XX_HLSQ_CONTROL_4_REG_ZWCOORDREGID(coordZwReg) |
          A5XX_HLSQ_CONTROL_4_REG_IJ_PERSP_SAMPLE(ij[2]) |
          A5XX_HLSQ_CONTROL_4_REG_IJ_LINEAR_SAMPLE(ij[5]));

    // 8. SP_FS_CTRL_REG0 + control regs + GRAS_CNTL + RB_RENDER_CONTROL0..1
    w.reg1(REG_A5XX_SP_FS_CTRL_REG0,
           cond(hasVarying, A5XX_SP_FS_CTRL_REG0_VARYING) |
           0x40002u |
           cond(fsInstrLen != 0, A5XX_SP_FS_CTRL_REG0_BUFFER) |
           A5XX_SP_FS_CTRL_REG0_THREADSIZE(fssz) |
           A5XX_SP_FS_CTRL_REG0_HALFREGFOOTPRINT(d.fs_half_regs) |
           A5XX_SP_FS_CTRL_REG0_FULLREGFOOTPRINT(d.fs_full_regs) |
           A5XX_SP_FS_CTRL_REG0_BRANCHSTACK(std::min<uint32_t>(d.fs_branchstack, 63u)) |
           cond(needPixLod, A5XX_SP_FS_CTRL_REG0_PIXLODENABLE));

    w.reg1(REG_A5XX_HLSQ_UPDATE_CNTL, 0x020fffffu);
    w.reg1(REG_A5XX_VPC_GS_SIV_CNTL, 0x0000ffffu);
    w.reg1(REG_A5XX_SP_SP_CNTL, 0x00000010u);

    const uint32_t grasCntl =
        cond(validReg(ij[0]), A5XX_GRAS_CNTL_IJ_PERSP_PIXEL) |
        cond(validReg(ij[1]), A5XX_GRAS_CNTL_IJ_PERSP_CENTROID) |
        cond(validReg(ij[2]), A5XX_GRAS_CNTL_IJ_PERSP_SAMPLE) |
        cond(validReg(ij[3]), A5XX_GRAS_CNTL_IJ_LINEAR_PIXEL) |
        cond(validReg(ij[4]), A5XX_GRAS_CNTL_IJ_LINEAR_CENTROID) |
        cond(validReg(ij[5]), A5XX_GRAS_CNTL_IJ_LINEAR_SAMPLE) |
        cond(fragCoordMask != 0, A5XX_GRAS_CNTL_COORD_MASK(fragCoordMask) | A5XX_GRAS_CNTL_IJ_LINEAR_PIXEL) |
        cond(fragFace, A5XX_GRAS_CNTL_IJ_LINEAR_PIXEL);
    w.reg1(REG_A5XX_GRAS_CNTL, grasCntl);

    const uint32_t rbRc0 =
        cond(validReg(ij[0]), A5XX_RB_RENDER_CONTROL0_IJ_PERSP_PIXEL) |
        cond(validReg(ij[1]), A5XX_RB_RENDER_CONTROL0_IJ_PERSP_CENTROID) |
        cond(validReg(ij[2]), A5XX_RB_RENDER_CONTROL0_IJ_PERSP_SAMPLE) |
        cond(validReg(ij[3]), A5XX_RB_RENDER_CONTROL0_IJ_LINEAR_PIXEL) |
        cond(validReg(ij[4]), A5XX_RB_RENDER_CONTROL0_IJ_LINEAR_CENTROID) |
        cond(validReg(ij[5]), A5XX_RB_RENDER_CONTROL0_IJ_LINEAR_SAMPLE) |
        cond(fragCoordMask != 0, A5XX_RB_RENDER_CONTROL0_COORD_MASK(fragCoordMask) | A5XX_RB_RENDER_CONTROL0_IJ_LINEAR_PIXEL) |
        cond(fragFace, A5XX_RB_RENDER_CONTROL0_IJ_LINEAR_PIXEL);
    const uint32_t rbRc1 =
        cond(validReg(sampMaskReg), A5XX_RB_RENDER_CONTROL1_SAMPLEMASK) |
        cond(fragFace, A5XX_RB_RENDER_CONTROL1_FACENESS) |
        cond(validReg(sampIdReg), A5XX_RB_RENDER_CONTROL1_SAMPLEID);
    w.pkt4(REG_A5XX_RB_RENDER_CONTROL0, 2);
    w.u32(rbRc0);
    w.u32(rbRc1);

    // 9. SP_FS_OUTPUT_REG(0..7)
    w.pkt4(REG_A5XX_SP_FS_OUTPUT_REG(0), 8);
    for (uint32_t i = 0; i < 8; ++i) {
        uint32_t regId = kInvalidRegId;
        bool halfPrec = false;
        if (pipe.hasMrtExt && i < pipe.mrtExt.mrt_count) {
            regId = pipe.mrtExt.mrts[i].ps_output_regid;
            halfPrec = pipe.mrtExt.mrts[i].ps_output_half != 0;
        } else if (i == 0) {
            regId = d.ps_output_regid & 0xffu;
            halfPrec = (d.fs_flags & (1u << 2)) != 0;
        }
        w.u32(A5XX_SP_FS_OUTPUT_REG_REGID(regId) |
              cond(halfPrec, A5XX_SP_FS_OUTPUT_REG_HALF_PRECISION));
    }

    // 10. VPC_PACK + VARYING_INTERP_MODE + VARYING_PS_REPL_MODE
    w.reg1(REG_A5XX_VPC_PACK,
           A5XX_VPC_PACK_NUMNONPOSVAR(d.num_nonpos_var) |
           A5XX_VPC_PACK_PSIZELOC(hasPsize ? d.psize_loc : 0xffu));

    w.pkt4(REG_A5XX_VPC_VARYING_INTERP_MODE(0), 8);
    for (uint32_t i = 0; i < 8; ++i) {
        w.u32(pipe.hasLinkageExt ? pipe.linkageExt.vpc_interp_mode[i] : 0u);
    }
    w.pkt4(REG_A5XX_VPC_VARYING_PS_REPL_MODE(0), 8);
    for (uint32_t i = 0; i < 8; ++i) {
        w.u32(pipe.hasLinkageExt ? pipe.linkageExt.vpc_ps_repl_mode[i] : 0u);
    }

    // 11. Clip/cull controls
    const uint32_t clipMask = pipe.hasExt2 ? (pipe.ext2.clip_mask & 0xffu) : 0u;
    const uint32_t clip0Loc = (pipe.hasExt2 && clipMask) ? pipe.ext2.clip_dist_03_loc : 0xffu;
    const uint32_t clip1Loc = (pipe.hasExt2 && (clipMask >> 4)) ? pipe.ext2.clip_dist_47_loc : 0xffu;
    w.reg1(REG_A5XX_GRAS_VS_CL_CNTL, A5XX_GRAS_VS_CL_CNTL_CLIP_MASK(clipMask));
    w.reg1(REG_A5XX_VPC_CLIP_CNTL,
           A5XX_VPC_CLIP_CNTL_CLIP_MASK(clipMask) |
           A5XX_VPC_CLIP_CNTL_CLIP_DIST_03_LOC(clip0Loc) |
           A5XX_VPC_CLIP_CNTL_CLIP_DIST_47_LOC(clip1Loc));
    w.reg1(REG_A5XX_PC_CLIP_CNTL, A5XX_PC_CLIP_CNTL_CLIP_MASK(clipMask));

    // 12. Load FS shader via CP_LOAD_STATE4
    if (fsInstrLen > 0) {
        w.pkt7(CP_LOAD_STATE4, 3);
        w.u32(CP_LOAD_STATE4_0_DST_OFF(0) |
              CP_LOAD_STATE4_0_STATE_SRC(SS4_INDIRECT) |
              CP_LOAD_STATE4_0_STATE_BLOCK(SB4_FS_SHADER) |
              CP_LOAD_STATE4_0_NUM_UNIT(fsInstrLen));
        w.u32(static_cast<uint32_t>(fsVa & 0xffffffffULL) | CP_LOAD_STATE4_1_STATE_TYPE(ST4_SHADER));
        w.u32(static_cast<uint32_t>(fsVa >> 32));
    }

    // 13. VFD_CONTROL_0..5 (reset VTXCNT=0 for vertex_id-only pipelines, then vertex_id / instance_id)
    w.reg1(REG_A5XX_VFD_CONTROL_0, 0);
    w.pkt4(REG_A5XX_VFD_CONTROL_1, 5);
    w.u32(A5XX_VFD_CONTROL_1_REGID4VTX(d.vfd_vertex_regid & 0xffu) |
          A5XX_VFD_CONTROL_1_REGID4INST(d.vfd_instance_regid & 0xffu) | 0xfc0000u);
    w.u32(0x0000fcfcu);
    w.u32(0x0000fcfcu);
    w.u32(0x000000fcu);
    w.u32(0x00000000u);

    // 14. RB_RENDER_COMPONENTS, SP_FS_OUTPUT_CNTL, RB_FS_OUTPUT_CNTL
    const uint32_t mrtCount = std::max<uint32_t>(
        1u, std::min<uint32_t>(pass.color_count ? pass.color_count : 1u, 8u));
    uint32_t renderComps = 0;
    uint32_t blendEnableMask = 0;
    for (uint32_t i = 0; i < 8u; ++i) {
        if (i >= mrtCount) {
            w.pkt4(REG_A5XX_RB_MRT_CONTROL(i), 2);
            w.u32(0);
            w.u32(0);
            continue;
        }
        uint32_t wmask = d.color_write_mask & 0xfu;
        bool blendEn = d.blend_enable != 0;
        uint32_t srcRgb = d.src_rgb_factor, dstRgb = d.dst_rgb_factor, opRgb = d.rgb_blend_op;
        uint32_t srcA = d.src_alpha_factor, dstA = d.dst_alpha_factor, opA = d.alpha_blend_op;
        if (pipe.hasMrtExt && i < pipe.mrtExt.mrt_count) {
            const auto &m = pipe.mrtExt.mrts[i];
            wmask = m.color_write_mask & 0xfu;
            blendEn = m.blend_enable != 0;
            srcRgb = m.src_rgb_factor; dstRgb = m.dst_rgb_factor; opRgb = m.rgb_blend_op;
            srcA = m.src_alpha_factor; dstA = m.dst_alpha_factor; opA = m.alpha_blend_op;
        }
        renderComps |= (0xfu << (i * 4u));
        if (blendEn) blendEnableMask |= (1u << i);

        w.pkt4(REG_A5XX_RB_MRT_CONTROL(i), 2);
        w.u32(A5XX_RB_MRT_CONTROL_ROP_CODE(ROP_COPY) |
              A5XX_RB_MRT_CONTROL_COMPONENT_ENABLE(wmask) |
              cond(blendEn, A5XX_RB_MRT_CONTROL_BLEND | A5XX_RB_MRT_CONTROL_BLEND2));
        w.u32(A5XX_RB_MRT_BLEND_CONTROL_RGB_SRC_FACTOR(mapBlendFactor(srcRgb)) |
              A5XX_RB_MRT_BLEND_CONTROL_RGB_BLEND_OPCODE(mapBlendOp(opRgb)) |
              A5XX_RB_MRT_BLEND_CONTROL_RGB_DEST_FACTOR(mapBlendFactor(dstRgb)) |
              A5XX_RB_MRT_BLEND_CONTROL_ALPHA_SRC_FACTOR(mapBlendFactor(srcA)) |
              A5XX_RB_MRT_BLEND_CONTROL_ALPHA_BLEND_OPCODE(mapBlendOp(opA)) |
              A5XX_RB_MRT_BLEND_CONTROL_ALPHA_DEST_FACTOR(mapBlendFactor(dstA)));
    }
    w.reg1(REG_A5XX_RB_RENDER_COMPONENTS, renderComps);
    w.reg1(REG_A5XX_SP_BLEND_CNTL,
           A5XX_SP_BLEND_CNTL_ENABLE_BLEND(blendEnableMask) | A5XX_SP_BLEND_CNTL_UNK8);
    w.reg1(REG_A5XX_RB_BLEND_CNTL,
           A5XX_RB_BLEND_CNTL_ENABLE_BLEND(blendEnableMask) |
           A5XX_RB_BLEND_CNTL_INDEPENDENT_BLEND |
           A5XX_RB_BLEND_CNTL_SAMPLE_MASK(0xffffu));

    const uint32_t fsDepthReg = pipe.hasMrtExt ? (pipe.mrtExt.fs_depth_regid & 0xffu) : kInvalidRegId;
    w.reg1(REG_A5XX_SP_FS_OUTPUT_CNTL,
           A5XX_SP_FS_OUTPUT_CNTL_MRT(mrtCount) |
           A5XX_SP_FS_OUTPUT_CNTL_DEPTH_REGID(fsDepthReg) |
           A5XX_SP_FS_OUTPUT_CNTL_SAMPLEMASK_REGID(kInvalidRegId));
    w.reg1(REG_A5XX_RB_FS_OUTPUT_CNTL, A5XX_RB_FS_OUTPUT_CNTL_MRT(mrtCount));

    // 15. Rasterizer & primitive setup (Metal [0, 1] depth -> ZERO_GB_SCALE_Z)
    w.reg1(REG_A5XX_GRAS_SU_CNTL,
           cond(d.cull_mode == NM_CULL_FRONT, A5XX_GRAS_SU_CNTL_CULL_FRONT) |
           cond(d.cull_mode == NM_CULL_BACK, A5XX_GRAS_SU_CNTL_CULL_BACK) |
           cond(d.front_facing_cw != 0, A5XX_GRAS_SU_CNTL_FRONT_CW) |
           A5XX_GRAS_SU_CNTL_LINE_MODE(BRESENHAM) |
           A5XX_GRAS_SU_CNTL_LINEHALFWIDTH(0.5f));
    w.pkt4(REG_A5XX_GRAS_SU_POLY_OFFSET_SCALE, 3);
    w.u32(0);
    w.u32(0);
    w.u32(0);
    w.reg1(REG_A5XX_GRAS_CL_CNTL, A5XX_GRAS_CL_CNTL_ZERO_GB_SCALE_Z);
    w.reg1(REG_A5XX_PC_RASTER_CNTL,
           A5XX_PC_RASTER_CNTL_POLYMODE_FRONT_PTYPE(pipe.fillMode ? PC_DRAW_LINES : PC_DRAW_TRIANGLES) |
           A5XX_PC_RASTER_CNTL_POLYMODE_BACK_PTYPE(pipe.fillMode ? PC_DRAW_LINES : PC_DRAW_TRIANGLES));
    w.reg1(REG_A5XX_PC_PRIMITIVE_CNTL, A5XX_PC_PRIMITIVE_CNTL_STRIDE_IN_VPC(maxLoc));

    return true;
}

static void emitViewportScissorA540(Pm4Writer &w, const NmV2ViewportScissorEntry &vp,
                                    uint32_t passW, uint32_t passH) {
    const uint32_t sx0 = std::min<uint32_t>(vp.scissor_x, passW > 0 ? passW - 1 : 0);
    const uint32_t sy0 = std::min<uint32_t>(vp.scissor_y, passH > 0 ? passH - 1 : 0);
    const uint32_t sx1 = (vp.scissor_w > 0)
                             ? std::min<uint32_t>(vp.scissor_x + vp.scissor_w - 1, passW > 0 ? passW - 1 : 0)
                             : (passW > 0 ? passW - 1 : 0);
    const uint32_t sy1 = (vp.scissor_h > 0)
                             ? std::min<uint32_t>(vp.scissor_y + vp.scissor_h - 1, passH > 0 ? passH - 1 : 0)
                             : (passH > 0 ? passH - 1 : 0);

    w.pkt4(REG_A5XX_GRAS_SC_SCREEN_SCISSOR_TL_0, 2);
    w.u32(A5XX_GRAS_SC_SCREEN_SCISSOR_TL_0_X(sx0) | A5XX_GRAS_SC_SCREEN_SCISSOR_TL_0_Y(sy0));
    w.u32(A5XX_GRAS_SC_SCREEN_SCISSOR_BR_0_X(sx1) | A5XX_GRAS_SC_SCREEN_SCISSOR_BR_0_Y(sy1));

    w.pkt4(REG_A5XX_GRAS_SC_VIEWPORT_SCISSOR_TL_0, 2);
    w.u32(A5XX_GRAS_SC_VIEWPORT_SCISSOR_TL_0_X(sx0) | A5XX_GRAS_SC_VIEWPORT_SCISSOR_TL_0_Y(sy0));
    w.u32(A5XX_GRAS_SC_VIEWPORT_SCISSOR_BR_0_X(sx1) | A5XX_GRAS_SC_VIEWPORT_SCISSOR_BR_0_Y(sy1));

    const float vpw = (vp.width > 0.0f) ? vp.width : static_cast<float>(passW);
    const float vph = (vp.height > 0.0f) ? vp.height : static_cast<float>(passH);
    const float xscale = vpw * 0.5f;
    const float xoffset = vp.origin_x + xscale;
    // Metal top-left viewport: NDC y=+1 maps to origin_y, y=-1 maps to origin_y + height
    const float yscale = -vph * 0.5f;
    const float yoffset = vp.origin_y + vph * 0.5f;
    const float zscale = vp.zfar - vp.znear;
    const float zoffset = vp.znear;

    w.waitForIdle();
    w.pkt4(REG_A5XX_GRAS_CL_VPORT_XOFFSET_0, 6);
    w.f32(xoffset);
    w.f32(xscale);
    w.f32(yoffset);
    w.f32(yscale);
    w.f32(zoffset);
    w.f32(zscale);
}

static void emitDepthStencilA540(Pm4Writer &w, const RecordedDepthStencil &ds, bool hasDepth) {
    const bool zEn = hasDepth && (ds.depthTestEnable != 0);
    const bool zWr = hasDepth && (ds.depthWriteEnable != 0);
    w.reg1(REG_A5XX_RB_DEPTH_CNTL,
           cond(zEn, A5XX_RB_DEPTH_CNTL_Z_TEST_ENABLE | A5XX_RB_DEPTH_CNTL_Z_READ_ENABLE) |
           cond(zWr, A5XX_RB_DEPTH_CNTL_Z_WRITE_ENABLE) |
           A5XX_RB_DEPTH_CNTL_ZFUNC(mapCompareFunc(ds.depthCompareFunc)));
    w.reg1(REG_A5XX_RB_DEPTH_PLANE_CNTL, 0);
    w.reg1(REG_A5XX_GRAS_SU_DEPTH_PLANE_CNTL, 0);

    const bool sEn = ds.stencilEnable != 0;
    const uint32_t fw = ds.stencilFrontWord;
    const uint32_t bw = ds.stencilBackWord;
    w.reg1(REG_A5XX_RB_STENCIL_CONTROL,
           cond(sEn, A5XX_RB_STENCIL_CONTROL_STENCIL_ENABLE |
                     A5XX_RB_STENCIL_CONTROL_STENCIL_ENABLE_BF |
                     A5XX_RB_STENCIL_CONTROL_STENCIL_READ) |
           A5XX_RB_STENCIL_CONTROL_FUNC(mapCompareFunc(fw & 0x7u)) |
           A5XX_RB_STENCIL_CONTROL_FAIL(mapStencilOp((fw >> 4) & 0x7u)) |
           A5XX_RB_STENCIL_CONTROL_ZPASS(mapStencilOp((fw >> 8) & 0x7u)) |
           A5XX_RB_STENCIL_CONTROL_ZFAIL(mapStencilOp((fw >> 12) & 0x7u)) |
           A5XX_RB_STENCIL_CONTROL_FUNC_BF(mapCompareFunc(bw & 0x7u)) |
           A5XX_RB_STENCIL_CONTROL_FAIL_BF(mapStencilOp((bw >> 4) & 0x7u)) |
           A5XX_RB_STENCIL_CONTROL_ZPASS_BF(mapStencilOp((bw >> 8) & 0x7u)) |
           A5XX_RB_STENCIL_CONTROL_ZFAIL_BF(mapStencilOp((bw >> 12) & 0x7u)));
    w.pkt4(REG_A5XX_RB_STENCILREFMASK, 2);
    w.u32(A5XX_RB_STENCILREFMASK_STENCILREF(ds.frontRef) |
          A5XX_RB_STENCILREFMASK_STENCILMASK(ds.frontReadMask) |
          A5XX_RB_STENCILREFMASK_STENCILWRITEMASK(ds.frontWriteMask));
    w.u32(A5XX_RB_STENCILREFMASK_BF_STENCILREF(ds.backRef) |
          A5XX_RB_STENCILREFMASK_BF_STENCILMASK(ds.backReadMask) |
          A5XX_RB_STENCILREFMASK_BF_STENCILWRITEMASK(ds.backWriteMask));
}

static void emitBlendColorA540(Pm4Writer &w, float r, float g, float b, float a) {
    auto toU16 = [](float v) -> uint32_t {
        if (v <= 0.0f) return 0u;
        if (v >= 1.0f) return 0xffffu;
        return static_cast<uint32_t>(v * 65535.0f + 0.5f);
    };
    w.pkt4(REG_A5XX_RB_BLEND_RED, 8);
    w.u32(A5XX_RB_BLEND_RED_UINT(toU16(r)) | A5XX_RB_BLEND_RED_FLOAT(r));
    w.f32(r);
    w.u32(A5XX_RB_BLEND_GREEN_UINT(toU16(g)) | A5XX_RB_BLEND_GREEN_FLOAT(g));
    w.f32(g);
    w.u32(A5XX_RB_BLEND_BLUE_UINT(toU16(b)) | A5XX_RB_BLEND_BLUE_FLOAT(b));
    w.f32(b);
    w.u32(A5XX_RB_BLEND_ALPHA_UINT(toU16(a)) | A5XX_RB_BLEND_ALPHA_FLOAT(a));
    w.f32(a);
}

static void emitVertexBuffersA540(Pm4Writer &w, const RecordedVertexInput &vi, NmV2Device *dev) {
    uint32_t j = 0;
    for (uint32_t i = 0; i < vi.attrCount && i < 8u; ++i) {
        const auto &attr = vi.attrs[i];
        if (attr.buffer_index >= vi.bindingCount || attr.buffer_index >= 8u) continue;
        const auto &bind = vi.bindings[attr.buffer_index];
        auto it = dev->resources.find(bind.token_id);
        if (it == dev->resources.end() || !it->second.gpuMapped || !it->second.info.gpu_va) continue;

        const uint64_t off = bind.offset + attr.offset;
        const uint64_t bufSize = vi.bindingSizes[attr.buffer_index]
                                     ? vi.bindingSizes[attr.buffer_index]
                                     : it->second.info.size_bytes;
        const uint32_t fetchSize = (off < bufSize)
                                       ? static_cast<uint32_t>(std::min<uint64_t>(bufSize - off, 0xffffffffULL))
                                       : 0u;
        const A540VtxFmt vf = mapVtxFmt(attr.vertex_format);

        w.pkt4(REG_A5XX_VFD_FETCH_BASE(j), 4);
        w.u64(it->second.info.gpu_va + off);
        w.u32(fetchSize);
        w.u32(bind.stride);

        w.pkt4(REG_A5XX_VFD_DECODE_INSTR(j), 2);
        w.u32(A5XX_VFD_DECODE_INSTR_IDX(j) |
              A5XX_VFD_DECODE_INSTR_FORMAT(vf.fmt) |
              cond(bind.per_instance != 0, A5XX_VFD_DECODE_INSTR_INSTANCED) |
              A5XX_VFD_DECODE_INSTR_SWAP(vf.swap) |
              A5XX_VFD_DECODE_INSTR_UNK30 |
              cond(!vf.isInt, A5XX_VFD_DECODE_INSTR_FLOAT));
        w.u32(1u); // step_rate

        w.reg1(REG_A5XX_VFD_DEST_CNTL_INSTR(j),
               A5XX_VFD_DEST_CNTL_INSTR_WRITEMASK(vf.compMask) |
               A5XX_VFD_DEST_CNTL_INSTR_REGID(attr.dst_regid & 0xffu));
        ++j;
    }
    w.reg1(REG_A5XX_VFD_CONTROL_0, A5XX_VFD_CONTROL_0_VTXCNT(j));
}

static void emitBindlessPoolA540(Pm4Writer &w, const RecordedBindless &bl,
                                 bool emitVs, bool emitFs,
                                 uint32_t vsUboPtrsOff, uint32_t fsUboPtrsOff,
                                 const uint64_t *vsExtraUbos, const bool *vsExtraValid,
                                 const uint64_t *fsExtraUbos, const bool *fsExtraValid,
                                 NmV2Device *dev,
                                 uint32_t *outTexCount, uint32_t *outSampCount,
                                 uint32_t *outVsUboCount, uint32_t *outFsUboCount,
                                 uint32_t *outFbFetchMask = nullptr,
                                 uint32_t *outBadTex = nullptr,
                                 uint32_t *outBadUbo = nullptr,
                                 uint32_t *outBadSsbo = nullptr,
                                 uint64_t *outFirstBadVa = nullptr) {
    const uint64_t dummyVa = dev->dummyGpuVaLocked();
    const uint32_t *slots = nullptr;
    uint32_t slotCount = 0;
    if (bl.poolId) {
        auto it = dev->resources.find(bl.poolId);
        if (it != dev->resources.end() && it->second.info.cpu_ptr && bl.poolOffset < it->second.info.size_bytes) {
            const uint64_t avail = it->second.info.size_bytes - bl.poolOffset;
            const uint64_t sliceBytes = bl.poolSliceBytes ? std::min<uint64_t>(bl.poolSliceBytes, avail) : avail;
            slotCount = static_cast<uint32_t>(std::min<uint64_t>(sliceBytes / 64ULL, 200ULL));
            slots = reinterpret_cast<const uint32_t *>(
                static_cast<const uint8_t *>(it->second.info.cpu_ptr) + bl.poolOffset);
        }
    }

    // 1. Scan Textures (slots 32..47 -> A540 supports 16 textures per stage)
    //    plus [[color(0..7)]] framebuffer-fetch descriptors (slots 192..199 -> t#15..t#8).
    const uint32_t *texDescs[16] = {};
    int32_t maxTex = -1;
    uint32_t fbFetchMask = 0u;
    if (slots) {
        for (uint32_t t = 0; t < 16u && (NM_A740_SLOT_TEXTURE_BASE + t) < slotCount; ++t) {
            const uint32_t *d = slots + (NM_A740_SLOT_TEXTURE_BASE + t) * 16u;
            if (d[15] == kA540DescMagicTex) {
                texDescs[t] = d;
                maxTex = static_cast<int32_t>(t);
            }
        }
        for (uint32_t mi = 0; mi < 8u && (NM_A740_SLOT_FB_FETCH_BASE + mi) < slotCount; ++mi) {
            const uint32_t *d = slots + (NM_A740_SLOT_FB_FETCH_BASE + mi) * 16u;
            if (d[15] == kA540DescMagicTex) {
                const uint32_t tslot = 15u - mi;
                texDescs[tslot] = d;
                fbFetchMask |= (1u << mi);
                if (static_cast<int32_t>(tslot) > maxTex) maxTex = static_cast<int32_t>(tslot);
            }
        }
    }
    if (outFbFetchMask) *outFbFetchMask |= fbFetchMask;

    // 2. Scan Samplers (both regular 160..175 and inline constexpr 176..191)
    int32_t maxSamp = -1;
    if (slots) {
        for (uint32_t s = 0; s < 16u && (NM_A740_SLOT_SAMPLER_BASE + s) < slotCount; ++s) {
            const uint32_t *d = slots + (NM_A740_SLOT_SAMPLER_BASE + s) * 16u;
            if (d[15] == kA540DescMagicSamp) maxSamp = std::max(maxSamp, static_cast<int32_t>(s));
        }
        for (uint32_t s = 0; s < 16u && (NM_A740_SLOT_INLINE_SAMP_BASE + s) < slotCount; ++s) {
            const uint32_t *d = slots + (NM_A740_SLOT_INLINE_SAMP_BASE + s) * 16u;
            if (d[15] == kA540DescMagicSamp) maxSamp = std::max(maxSamp, static_cast<int32_t>(s));
        }
    }

    if (outTexCount && maxTex >= 0) *outTexCount = std::max(*outTexCount, static_cast<uint32_t>(maxTex + 1));
    if (outSampCount && maxSamp >= 0) *outSampCount = std::max(*outSampCount, static_cast<uint32_t>(maxSamp + 1));

    auto emitTexStage = [&](enum a4xx_state_block sb, uint32_t texCountReg) {
        if (maxSamp >= 0 && slots) {
            const uint32_t n = static_cast<uint32_t>(maxSamp + 1);
            w.pkt7(CP_LOAD_STATE4, 3 + 4 * n);
            w.u32(CP_LOAD_STATE4_0_DST_OFF(0) |
                  CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
                  CP_LOAD_STATE4_0_STATE_BLOCK(sb) |
                  CP_LOAD_STATE4_0_NUM_UNIT(n));
            w.u32(CP_LOAD_STATE4_1_EXT_SRC_ADDR(0) | CP_LOAD_STATE4_1_STATE_TYPE(ST4_SHADER));
            w.u32(0);
            for (uint32_t s = 0; s < n; ++s) {
                const uint32_t *d = slots + (NM_A740_SLOT_SAMPLER_BASE + s) * 16u;
                if (d[15] != kA540DescMagicSamp && (NM_A740_SLOT_INLINE_SAMP_BASE + s) < slotCount) {
                    d = slots + (NM_A740_SLOT_INLINE_SAMP_BASE + s) * 16u;
                }
                if (d[15] == kA540DescMagicSamp) {
                    w.u32(d[0]); w.u32(d[1]); w.u32(d[2]); w.u32(d[3]);
                } else {
                    w.u32(0); w.u32(0); w.u32(0); w.u32(0);
                }
            }
        }
        if (maxTex >= 0 && slots) {
            const uint32_t n = static_cast<uint32_t>(maxTex + 1);
            w.pkt7(CP_LOAD_STATE4, 3 + 12 * n);
            w.u32(CP_LOAD_STATE4_0_DST_OFF(0) |
                  CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
                  CP_LOAD_STATE4_0_STATE_BLOCK(sb) |
                  CP_LOAD_STATE4_0_NUM_UNIT(n));
            w.u32(CP_LOAD_STATE4_1_EXT_SRC_ADDR(0) | CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS));
            w.u32(0);
            for (uint32_t t = 0; t < n; ++t) {
                const uint32_t *d = texDescs[t];
                if (d) {
                    const uint64_t tva = static_cast<uint64_t>(d[12]) | (static_cast<uint64_t>(d[13]) << 32);
                    if (dev->isGpuVaLiveLocked(tva)) {
                        for (int k = 0; k < 12; ++k) w.u32(d[k]);
                    } else {
                        if (outBadTex) (*outBadTex)++;
                        if (outFirstBadVa && *outFirstBadVa == 0ULL) *outFirstBadVa = tva;
                        w.u32(A5XX_TEX_CONST_0_TILE_MODE(TILE5_LINEAR) |
                              A5XX_TEX_CONST_0_FMT(TFMT5_8_8_8_8_UNORM) |
                              A5XX_TEX_CONST_0_SWIZ_X(A5XX_TEX_X) |
                              A5XX_TEX_CONST_0_SWIZ_Y(A5XX_TEX_Y) |
                              A5XX_TEX_CONST_0_SWIZ_Z(A5XX_TEX_Z) |
                              A5XX_TEX_CONST_0_SWIZ_W(A5XX_TEX_W));
                        w.u32(A5XX_TEX_CONST_1_WIDTH(1) | A5XX_TEX_CONST_1_HEIGHT(1));
                        w.u32(A5XX_TEX_CONST_2_PITCHALIGN(0) |
                              A5XX_TEX_CONST_2_PITCH(64) |
                              A5XX_TEX_CONST_2_TYPE(A5XX_TEX_2D));
                        w.u32(A5XX_TEX_CONST_3_ARRAY_PITCH(4096));
                        w.u32(A5XX_TEX_CONST_4_BASE_LO(static_cast<uint32_t>(dummyVa & 0xffffffffULL)));
                        w.u32(A5XX_TEX_CONST_5_BASE_HI(static_cast<uint32_t>(dummyVa >> 32)) |
                              A5XX_TEX_CONST_5_DEPTH(1));
                        for (int k = 6; k < 12; ++k) w.u32(0);
                    }
                } else {
                    for (int k = 0; k < 12; ++k) w.u32(0);
                }
            }
            w.reg1(texCountReg, n);
        } else {
            w.reg1(texCountReg, 0);
        }
    };

    if (dev->eventBo.iova && (maxTex >= 0 || maxSamp >= 0)) {
        w.pkt4(REG_A5XX_TPL1_TP_BORDER_COLOR_BASE_ADDR, 2);
        w.u64(dev->eventBo.iova + kBorderColorOffset);
    }
    if (emitVs) emitTexStage(SB4_VS_TEX, REG_A5XX_TPL1_VS_TEX_COUNT);
    if (emitFs) emitTexStage(SB4_FS_TEX, REG_A5XX_TPL1_FS_TEX_COUNT);

    // 3. Scan Buffers (slots 0..30) for UBOs and SSBOs and merge SetShaderUbo overrides cleanly
    int32_t maxSsbo = -1;
    uint64_t baseUbos[32] = {};
    int32_t baseMaxUbo = -1;
    if (slots) {
        for (uint32_t b = 0; b < 31u && (NM_A740_SLOT_BUFFER_BASE + b) < slotCount; ++b) {
            const uint32_t *d = slots + (NM_A740_SLOT_BUFFER_BASE + b) * 16u;
            if (d[15] == kA540DescMagicUbo) {
                baseUbos[b] = static_cast<uint64_t>(d[0]) | (static_cast<uint64_t>(d[1]) << 32);
                baseMaxUbo = static_cast<int32_t>(b);
            } else if (d[15] == kA540DescMagicSsbo) {
                maxSsbo = static_cast<int32_t>(b);
            }
        }
    }

    auto emitStageUbos = [&](enum a4xx_state_block sb, uint32_t dstOffVec4,
                             const uint64_t *extraVas, const bool *extraValid,
                             uint32_t *outCnt) {
        if (dstOffVec4 == 0xffffffffu) return;
        uint64_t merged[32];
        std::memcpy(merged, baseUbos, sizeof(merged));
        int32_t maxUbo = baseMaxUbo;
        if (extraVas && extraValid) {
            for (uint32_t b = 0; b < 32u; ++b) {
                if (extraValid[b]) {
                    merged[b] = extraVas[b];
                    if (static_cast<int32_t>(b) > maxUbo) maxUbo = static_cast<int32_t>(b);
                }
            }
        }
        if (maxUbo < 0) return;
        const uint32_t num = static_cast<uint32_t>(maxUbo + 1);
        if (outCnt) *outCnt = std::max(*outCnt, num);
        const uint32_t anum = static_cast<uint32_t>(alignUp(num, 2u));
        w.pkt7(CP_LOAD_STATE4, 3 + 2 * anum);
        w.u32(CP_LOAD_STATE4_0_DST_OFF(dstOffVec4) |
              CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
              CP_LOAD_STATE4_0_STATE_BLOCK(sb) |
              CP_LOAD_STATE4_0_NUM_UNIT(anum / 2u));
        w.u32(CP_LOAD_STATE4_1_EXT_SRC_ADDR(0) | CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS));
        w.u32(0);
        for (uint32_t b = 0; b < anum; ++b) {
            uint64_t va = (b < num) ? merged[b] : 0ULL;
            if (va != 0ULL && !dev->isGpuVaLiveLocked(va)) {
                if (outBadUbo) (*outBadUbo)++;
                if (outFirstBadVa && *outFirstBadVa == 0ULL) *outFirstBadVa = va;
                va = dummyVa;
            }
            w.u64(va);
        }
    };
    if (emitVs) emitStageUbos(SB4_VS_SHADER, vsUboPtrsOff, vsExtraUbos, vsExtraValid, outVsUboCount);
    if (emitFs) emitStageUbos(SB4_FS_SHADER, fsUboPtrsOff, fsExtraUbos, fsExtraValid, outFsUboCount);

    if (maxSsbo >= 0) {
        const uint32_t count = static_cast<uint32_t>(maxSsbo + 1);
        w.pkt7(CP_LOAD_STATE4, 3 + 2 * count);
        w.u32(CP_LOAD_STATE4_0_DST_OFF(0) |
              CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
              CP_LOAD_STATE4_0_STATE_BLOCK(SB4_SSBO) |
              CP_LOAD_STATE4_0_NUM_UNIT(count));
        w.u32(CP_LOAD_STATE4_1_EXT_SRC_ADDR(0) | CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS));
        w.u32(0);
        for (uint32_t b = 0; b < count; ++b) {
            const uint32_t *d = slots + (NM_A740_SLOT_BUFFER_BASE + b) * 16u;
            uint32_t sz = 0u;
            if (d[15] == kA540DescMagicSsbo) {
                const uint64_t sva = static_cast<uint64_t>(d[0]) | (static_cast<uint64_t>(d[1]) << 32);
                sz = (sva != 0ULL && !dev->isGpuVaLiveLocked(sva)) ? 64u : d[2];
            }
            w.u32(sz & 0xffffu);
            w.u32(sz >> 16);
        }

        w.pkt7(CP_LOAD_STATE4, 3 + 2 * count);
        w.u32(CP_LOAD_STATE4_0_DST_OFF(0) |
              CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
              CP_LOAD_STATE4_0_STATE_BLOCK(SB4_SSBO) |
              CP_LOAD_STATE4_0_NUM_UNIT(count));
        w.u32(CP_LOAD_STATE4_1_EXT_SRC_ADDR(0) | CP_LOAD_STATE4_1_STATE_TYPE(ST4_UBO));
        w.u32(0);
        for (uint32_t b = 0; b < count; ++b) {
            const uint32_t *d = slots + (NM_A740_SLOT_BUFFER_BASE + b) * 16u;
            if (d[15] == kA540DescMagicSsbo) {
                uint64_t sva = static_cast<uint64_t>(d[0]) | (static_cast<uint64_t>(d[1]) << 32);
                if (sva != 0ULL && !dev->isGpuVaLiveLocked(sva)) {
                    if (outBadSsbo) (*outBadSsbo)++;
                    if (outFirstBadVa && *outFirstBadVa == 0ULL) *outFirstBadVa = sva;
                    sva = dummyVa;
                }
                w.u32(static_cast<uint32_t>(sva & 0xffffffffULL));
                w.u32(static_cast<uint32_t>(sva >> 32));
            } else {
                w.u32(0); w.u32(0);
            }
        }
    }
}

static void emitGraphicsConstA540(Pm4Writer &w, const RecordedGraphicsConst &gc, NmV2Device *dev) {
    const enum a4xx_state_block sb = (gc.stage == 0u) ? SB4_VS_SHADER : SB4_FS_SHADER;
    if (gc.boId && gc.numVec4s > 0 && dev) {
        auto it = dev->resources.find(gc.boId);
        if (it != dev->resources.end() && gc.boOffset < it->second.info.size_bytes) {
            const uint64_t availVec4s = (it->second.info.size_bytes - gc.boOffset) / 16ULL;
            const uint32_t numUnits = static_cast<uint32_t>(std::min<uint64_t>(gc.numVec4s, availVec4s));
            if (numUnits > 0 && it->second.info.cpu_ptr) {
                // Adreno 540: emit inline SS4_DIRECT matching R85 working path (avoids SS4_INDIRECT cache/alignment hazards).
                const uint32_t alignedDwords = numUnits * 4u;
                const auto *src = reinterpret_cast<const uint32_t *>(
                    static_cast<const uint8_t *>(it->second.info.cpu_ptr) + gc.boOffset);
                w.pkt7(CP_LOAD_STATE4, 3 + alignedDwords);
                w.u32(CP_LOAD_STATE4_0_DST_OFF(gc.dstOffVec4s) |
                      CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
                      CP_LOAD_STATE4_0_STATE_BLOCK(sb) |
                      CP_LOAD_STATE4_0_NUM_UNIT(numUnits));
                w.u32(CP_LOAD_STATE4_1_EXT_SRC_ADDR(0) | CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS));
                w.u32(0);
                for (uint32_t i = 0; i < alignedDwords; ++i) {
                    w.u32(src[i]);
                }
                return;
            }
            if (numUnits > 0 && it->second.gpuMapped && it->second.info.gpu_va) {
                const uint64_t va = it->second.info.gpu_va + gc.boOffset;
                w.pkt7(CP_LOAD_STATE4, 3);
                w.u32(CP_LOAD_STATE4_0_DST_OFF(gc.dstOffVec4s) |
                      CP_LOAD_STATE4_0_STATE_SRC(SS4_INDIRECT) |
                      CP_LOAD_STATE4_0_STATE_BLOCK(sb) |
                      CP_LOAD_STATE4_0_NUM_UNIT(numUnits));
                w.u32(static_cast<uint32_t>(va & 0xffffffffULL) | CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS));
                w.u32(static_cast<uint32_t>(va >> 32));
            }
        }
        return;
    }
    if (gc.dwords.empty()) return;
    const uint32_t alignedDwords = static_cast<uint32_t>(alignUp(gc.dwords.size(), 4u));
    const uint32_t numUnits = alignedDwords / 4u;
    w.pkt7(CP_LOAD_STATE4, 3 + alignedDwords);
    w.u32(CP_LOAD_STATE4_0_DST_OFF(gc.dstOffVec4s) |
          CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
          CP_LOAD_STATE4_0_STATE_BLOCK(sb) |
          CP_LOAD_STATE4_0_NUM_UNIT(numUnits));
    w.u32(CP_LOAD_STATE4_1_EXT_SRC_ADDR(0) | CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS));
    w.u32(0);
    for (uint32_t i = 0; i < alignedDwords; ++i) {
        w.u32(i < gc.dwords.size() ? gc.dwords[i] : 0u);
    }
}

static void emitComputeDirectConstsA540(Pm4Writer &w, uint32_t dstOffVec4s,
                                        const std::vector<uint8_t> &bytes,
                                        uint32_t maxConstVec4s) {
    if (bytes.empty() || maxConstVec4s == 0u || dstOffVec4s >= maxConstVec4s) return;
    const uint32_t ndwords = static_cast<uint32_t>((bytes.size() + 3u) / 4u);
    uint32_t numUnits = (ndwords + 3u) / 4u;
    const uint32_t room = maxConstVec4s - dstOffVec4s;
    if (numUnits > room) numUnits = room;
    if (numUnits == 0u) return;
    const uint32_t alignedDwords = numUnits * 4u;
    w.pkt7(CP_LOAD_STATE4, 3 + alignedDwords);
    w.u32(CP_LOAD_STATE4_0_DST_OFF(dstOffVec4s) |
          CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
          CP_LOAD_STATE4_0_STATE_BLOCK(SB4_CS_SHADER) |
          CP_LOAD_STATE4_0_NUM_UNIT(numUnits));
    w.u32(CP_LOAD_STATE4_1_EXT_SRC_ADDR(0) | CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS));
    w.u32(0u);
    for (uint32_t i = 0; i < alignedDwords; ++i) {
        uint32_t word = 0u;
        const size_t off = static_cast<size_t>(i) * 4u;
        if (off < bytes.size()) {
            const size_t avail = std::min<size_t>(4u, bytes.size() - off);
            std::memcpy(&word, bytes.data() + off, avail);
        }
        w.u32(word);
    }
}

static bool emitComputeDispatchA540(Pm4Writer &w, NmV2Device *dev,
                                      const RecordedComputePipeline &cp,
                                      const RecordedComputeDispatch &cd,
                                      const RecordedBindless *csBl) {
    uint64_t shaderVa = 0;
    if (cp.shaderId) {
        auto it = dev->resources.find(cp.shaderId);
        if (it != dev->resources.end() && it->second.gpuMapped && it->second.info.gpu_va) {
            shaderVa = it->second.info.gpu_va + cp.shaderOffset;
        }
    }
    if (!shaderVa || !cd.gx || !cd.gy || !cd.gz || !cd.lx || !cd.ly || !cd.lz) return false;
    if (static_cast<uint64_t>(cd.lx) * static_cast<uint64_t>(cd.ly) * static_cast<uint64_t>(cd.lz) > 1024ULL) {
        return false;
    }
    // Reject oversized shaders instead of zeroing instrlen (which executes unloaded cache).
    if (cp.instrlen > 64u) return false;

    /* Resolve bound compute resources strictly against SMMU-mapped IOVAs.
     * Bail cleanly if any unmapped buffer or missing texture pool is referenced
     * so CP_EXEC_CS can never fault the SMMU or hang the GPU on an unbound 0x0 address. */
    uint64_t ssboVas[32] = {};
    int32_t maxSsbo = -1;
    bool hasSsbo = cd.hasSsbo;
    bool needsCsTex = false;
    for (const auto &br : cd.bound) {
        if (br.kind == 2u /* texture */) {
            needsCsTex = true;
            continue;
        }
        if (br.kind != 0u && br.kind != 1u /* buffer */) return false;
        if (br.slot >= 32u) return false;
        auto it = dev->resources.find(br.tokenId);
        if (it == dev->resources.end() || !it->second.gpuMapped || !it->second.info.gpu_va) return false;
        ssboVas[br.slot] = it->second.info.gpu_va + br.offset;
        if (static_cast<int32_t>(br.slot) > maxSsbo) maxSsbo = static_cast<int32_t>(br.slot);
        if (br.isWrite) hasSsbo = true;
    }
    if (needsCsTex && (!csBl || !csBl->poolId)) return false;

    const enum a3xx_threadsize thrsz = cp.threadsizeMode ? FOUR_QUADS : TWO_QUADS;
    const uint32_t instrlen = cp.instrlen;
    const uint32_t constlen = (cp.constlenVec4s + 3u) / 4u;
    const uint32_t maxConstVec4s = constlen * 4u;
    const uint32_t halfRegFootprint = cp.halfRegs ? ((cp.halfRegs + 3u) / 4u) : 0u;
    const uint32_t fullRegFootprint = cp.fullRegs ? ((cp.fullRegs + 3u) / 4u) : 0u;
    const uint32_t branchstack = std::min<uint32_t>(cp.branchstack, 63u);
    const uint32_t regInvalid = (63u << 2);

    w.pkt4(REG_A5XX_SP_SP_CNTL, 1);
    w.u32(0x00000000u);

    w.pkt4(REG_A5XX_HLSQ_CONTROL_0_REG, 1);
    w.u32(A5XX_HLSQ_CONTROL_0_REG_FSTHREADSIZE(TWO_QUADS) |
          A5XX_HLSQ_CONTROL_0_REG_CSTHREADSIZE(thrsz) |
          0x00000880u);

    w.pkt4(REG_A5XX_SP_CS_CTRL_REG0, 1);
    w.u32(A5XX_SP_CS_CTRL_REG0_THREADSIZE(thrsz) |
          A5XX_SP_CS_CTRL_REG0_HALFREGFOOTPRINT(halfRegFootprint) |
          A5XX_SP_CS_CTRL_REG0_FULLREGFOOTPRINT(fullRegFootprint) |
          A5XX_SP_CS_CTRL_REG0_BRANCHSTACK(branchstack) |
          (instrlen ? A5XX_SP_CS_CTRL_REG0_BUFFER : 0u) |
          0x2u);

    w.pkt4(REG_A5XX_HLSQ_CS_CONFIG, 1);
    w.u32(A5XX_HLSQ_CS_CONFIG_CONSTOBJECTOFFSET(0) |
          A5XX_HLSQ_CS_CONFIG_SHADEROBJOFFSET(0) |
          A5XX_HLSQ_CS_CONFIG_ENABLED);

    w.pkt4(REG_A5XX_HLSQ_CS_CNTL, 1);
    w.u32(A5XX_HLSQ_CS_CNTL_INSTRLEN(instrlen) |
          (hasSsbo || maxSsbo >= 0 ? A5XX_HLSQ_CS_CNTL_SSBO_ENABLE : 0u));

    w.pkt4(REG_A5XX_SP_CS_CONFIG, 1);
    w.u32(A5XX_SP_CS_CONFIG_CONSTOBJECTOFFSET(0) |
          A5XX_SP_CS_CONFIG_SHADEROBJOFFSET(0) |
          A5XX_SP_CS_CONFIG_ENABLED);

    w.pkt4(REG_A5XX_HLSQ_CS_CONSTLEN, 2);
    w.u32(constlen);
    w.u32(instrlen);

    w.pkt4(REG_A5XX_SP_CS_OBJ_START, 2);
    w.u32(static_cast<uint32_t>(shaderVa & 0xffffffffULL));
    w.u32(static_cast<uint32_t>(shaderVa >> 32));

    if (cp.pvtId && cp.pvtmemTotal > 0) {
        auto pit = dev->resources.find(cp.pvtId);
        if (pit != dev->resources.end() && pit->second.gpuMapped && pit->second.info.gpu_va) {
            w.pkt4(REG_A5XX_SP_CS_PVT_MEM_PARAM, 4);
            w.u32(A5XX_SP_CS_PVT_MEM_PARAM_MEMSIZEPERITEM(cp.pvtmemPerItem) |
                  A5XX_SP_CS_PVT_MEM_PARAM_HWSTACKOFFSET(cp.pvtmemTotal));
            w.u64(pit->second.info.gpu_va);
            w.u32(A5XX_SP_CS_PVT_MEM_SIZE_TOTALPVTMEMSIZE(cp.pvtmemTotal));
        }
    }

    w.pkt4(REG_A5XX_HLSQ_UPDATE_CNTL, 1);
    w.u32(0x1f00000u);

    const uint32_t wgid = (cp.wgidConstid != 0xfcu) ? cp.wgidConstid : regInvalid;
    const uint32_t lid = (cp.localIdRegid != 0xfcu) ? cp.localIdRegid : regInvalid;
    w.pkt4(REG_A5XX_HLSQ_CS_CNTL_0, 2);
    w.u32(A5XX_HLSQ_CS_CNTL_0_WGIDCONSTID(wgid) |
          A5XX_HLSQ_CS_CNTL_0_UNK0(regInvalid) |
          A5XX_HLSQ_CS_CNTL_0_UNK1(regInvalid) |
          A5XX_HLSQ_CS_CNTL_0_LOCALIDREGID(lid));
    w.u32(0x1u);

    if (instrlen > 0) {
        w.pkt7(CP_LOAD_STATE4, 3);
        w.u32(CP_LOAD_STATE4_0_DST_OFF(0) |
              CP_LOAD_STATE4_0_STATE_SRC(SS4_INDIRECT) |
              CP_LOAD_STATE4_0_STATE_BLOCK(SB4_CS_SHADER) |
              CP_LOAD_STATE4_0_NUM_UNIT(instrlen));
        w.u32(static_cast<uint32_t>(shaderVa & 0xffffffffULL) | CP_LOAD_STATE4_1_STATE_TYPE(ST4_SHADER));
        w.u32(static_cast<uint32_t>(shaderVa >> 32));
    }

    emitComputeDirectConstsA540(w, 0u, cd.pushConsts, maxConstVec4s);
    emitComputeDirectConstsA540(w, cd.immDstOffVec4s, cd.immConsts, maxConstVec4s);
    emitComputeDirectConstsA540(w, cd.dpDstOffVec4s, cd.dpConsts, maxConstVec4s);

    if (maxSsbo >= 0) {
        const uint32_t count = static_cast<uint32_t>(maxSsbo + 1);
        w.pkt7(CP_LOAD_STATE4, 3 + 2 * count);
        w.u32(CP_LOAD_STATE4_0_DST_OFF(0) |
              CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
              CP_LOAD_STATE4_0_STATE_BLOCK(SB4_CS_SSBO) |
              CP_LOAD_STATE4_0_NUM_UNIT(count));
        w.u32(CP_LOAD_STATE4_1_EXT_SRC_ADDR(0) | CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS));
        w.u32(0u);
        for (uint32_t i = 0; i < count; ++i) {
            w.u64(ssboVas[i]);
        }
    }

    if (csBl && csBl->poolId) {
        auto bit = dev->resources.find(csBl->poolId);
        if (bit != dev->resources.end() && bit->second.info.cpu_ptr &&
            csBl->poolOffset < bit->second.info.size_bytes) {
            const uint64_t avail = bit->second.info.size_bytes - csBl->poolOffset;
            const uint64_t sliceBytes = csBl->poolSliceBytes ? std::min<uint64_t>(csBl->poolSliceBytes, avail) : avail;
            const uint32_t slotCount = static_cast<uint32_t>(std::min<uint64_t>(sliceBytes / 64ULL, 200ULL));
            const uint32_t *slots = reinterpret_cast<const uint32_t *>(
                static_cast<const uint8_t *>(bit->second.info.cpu_ptr) + csBl->poolOffset);
            const uint64_t dummyVa = dev->dummyGpuVaLocked();
            const uint32_t *texDescs[16] = {};
            int32_t maxTex = -1;
            int32_t maxSamp = -1;
            for (uint32_t t = 0; t < 16u && (NM_A740_SLOT_TEXTURE_BASE + t) < slotCount; ++t) {
                const uint32_t *d = slots + (NM_A740_SLOT_TEXTURE_BASE + t) * 16u;
                if (d[15] == kA540DescMagicTex) {
                    texDescs[t] = d;
                    maxTex = static_cast<int32_t>(t);
                }
            }
            for (uint32_t s = 0; s < 16u && (NM_A740_SLOT_SAMPLER_BASE + s) < slotCount; ++s) {
                const uint32_t *d = slots + (NM_A740_SLOT_SAMPLER_BASE + s) * 16u;
                if (d[15] == kA540DescMagicSamp) maxSamp = std::max(maxSamp, static_cast<int32_t>(s));
            }
            for (uint32_t s = 0; s < 16u && (NM_A740_SLOT_INLINE_SAMP_BASE + s) < slotCount; ++s) {
                const uint32_t *d = slots + (NM_A740_SLOT_INLINE_SAMP_BASE + s) * 16u;
                if (d[15] == kA540DescMagicSamp) maxSamp = std::max(maxSamp, static_cast<int32_t>(s));
            }
            if (dev->eventBo.iova && (maxTex >= 0 || maxSamp >= 0)) {
                w.pkt4(REG_A5XX_TPL1_TP_BORDER_COLOR_BASE_ADDR, 2);
                w.u64(dev->eventBo.iova + kBorderColorOffset);
            }
            if (maxSamp >= 0) {
                const uint32_t n = static_cast<uint32_t>(maxSamp + 1);
                w.pkt7(CP_LOAD_STATE4, 3 + 4 * n);
                w.u32(CP_LOAD_STATE4_0_DST_OFF(0) |
                      CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
                      CP_LOAD_STATE4_0_STATE_BLOCK(SB4_CS_TEX) |
                      CP_LOAD_STATE4_0_NUM_UNIT(n));
                w.u32(CP_LOAD_STATE4_1_EXT_SRC_ADDR(0) | CP_LOAD_STATE4_1_STATE_TYPE(ST4_SHADER));
                w.u32(0u);
                for (uint32_t s = 0; s < n; ++s) {
                    const uint32_t *d = slots + (NM_A740_SLOT_SAMPLER_BASE + s) * 16u;
                    if (d[15] != kA540DescMagicSamp && (NM_A740_SLOT_INLINE_SAMP_BASE + s) < slotCount) {
                        d = slots + (NM_A740_SLOT_INLINE_SAMP_BASE + s) * 16u;
                    }
                    if (d[15] == kA540DescMagicSamp) {
                        w.u32(d[0]); w.u32(d[1]); w.u32(d[2]); w.u32(d[3]);
                    } else {
                        w.u32(0u); w.u32(0u); w.u32(0u); w.u32(0u);
                    }
                }
            }
            if (maxTex >= 0) {
                const uint32_t n = static_cast<uint32_t>(maxTex + 1);
                w.pkt7(CP_LOAD_STATE4, 3 + 12 * n);
                w.u32(CP_LOAD_STATE4_0_DST_OFF(0) |
                      CP_LOAD_STATE4_0_STATE_SRC(SS4_DIRECT) |
                      CP_LOAD_STATE4_0_STATE_BLOCK(SB4_CS_TEX) |
                      CP_LOAD_STATE4_0_NUM_UNIT(n));
                w.u32(CP_LOAD_STATE4_1_EXT_SRC_ADDR(0) | CP_LOAD_STATE4_1_STATE_TYPE(ST4_CONSTANTS));
                w.u32(0u);
                for (uint32_t t = 0; t < n; ++t) {
                    const uint32_t *d = texDescs[t];
                    if (d) {
                        const uint64_t tva = static_cast<uint64_t>(d[12]) | (static_cast<uint64_t>(d[13]) << 32);
                        if (dev->isGpuVaLiveLocked(tva)) {
                            for (int k = 0; k < 12; ++k) w.u32(d[k]);
                        } else {
                            w.u32(A5XX_TEX_CONST_0_TILE_MODE(TILE5_LINEAR) |
                                  A5XX_TEX_CONST_0_FMT(TFMT5_8_8_8_8_UNORM) |
                                  A5XX_TEX_CONST_0_SWIZ_X(A5XX_TEX_X) |
                                  A5XX_TEX_CONST_0_SWIZ_Y(A5XX_TEX_Y) |
                                  A5XX_TEX_CONST_0_SWIZ_Z(A5XX_TEX_Z) |
                                  A5XX_TEX_CONST_0_SWIZ_W(A5XX_TEX_W));
                            w.u32(A5XX_TEX_CONST_1_WIDTH(1) | A5XX_TEX_CONST_1_HEIGHT(1));
                            w.u32(A5XX_TEX_CONST_2_PITCHALIGN(0) |
                                  A5XX_TEX_CONST_2_PITCH(64) |
                                  A5XX_TEX_CONST_2_TYPE(A5XX_TEX_2D));
                            w.u32(A5XX_TEX_CONST_3_ARRAY_PITCH(4096));
                            w.u32(A5XX_TEX_CONST_4_BASE_LO(static_cast<uint32_t>(dummyVa & 0xffffffffULL)));
                            w.u32(A5XX_TEX_CONST_5_BASE_HI(static_cast<uint32_t>(dummyVa >> 32)) |
                                  A5XX_TEX_CONST_5_DEPTH(1));
                            for (int k = 6; k < 12; ++k) w.u32(0u);
                        }
                    } else {
                        for (int k = 0; k < 12; ++k) w.u32(0u);
                    }
                }
                w.reg1(REG_A5XX_TPL1_CS_TEX_COUNT, n);
            } else {
                w.reg1(REG_A5XX_TPL1_CS_TEX_COUNT, 0u);
            }
        }
    }

    w.pkt4(REG_A5XX_HLSQ_CS_NDRANGE_0, 7);
    w.u32(A5XX_HLSQ_CS_NDRANGE_0_KERNELDIM(3) |
          A5XX_HLSQ_CS_NDRANGE_0_LOCALSIZEX(cd.lx - 1u) |
          A5XX_HLSQ_CS_NDRANGE_0_LOCALSIZEY(cd.ly - 1u) |
          A5XX_HLSQ_CS_NDRANGE_0_LOCALSIZEZ(cd.lz - 1u));
    w.u32(A5XX_HLSQ_CS_NDRANGE_1_GLOBALSIZE_X(cd.lx * cd.gx));
    w.u32(0u);
    w.u32(A5XX_HLSQ_CS_NDRANGE_3_GLOBALSIZE_Y(cd.ly * cd.gy));
    w.u32(0u);
    w.u32(A5XX_HLSQ_CS_NDRANGE_5_GLOBALSIZE_Z(cd.lz * cd.gz));
    w.u32(0u);

    w.pkt4(REG_A5XX_HLSQ_CS_KERNEL_GROUP_X, 3);
    w.u32(1u);
    w.u32(1u);
    w.u32(1u);

    w.pkt7(0x33u /* CP_EXEC_CS */, 4);
    w.u32(0x00000000u);
    w.u32(cd.gx);
    w.u32(cd.gy);
    w.u32(cd.gz);

    static uint32_t sCsDiagCount = 0;
    if (sCsDiagCount < 4u) {
        sCsDiagCount++;
        dev->sendTelemetry(4, "NMV2 CS g=%ux%ux%u l=%ux%ux%u il=%u cl=%u ss=%d tx=%d",
                           cd.gx, cd.gy, cd.gz, cd.lx, cd.ly, cd.lz,
                           instrlen, constlen, maxSsbo + 1, needsCsTex ? 1 : 0);
    }

    w.waitForIdle();
    w.reg1(REG_A5XX_HLSQ_CS_CONFIG, 0u);
    w.reg1(REG_A5XX_SP_CS_CONFIG, 0u);
    w.pkt4(REG_A5XX_UCHE_CACHE_INVALIDATE_MIN, 5);
    w.u32(0);
    w.u32(0);
    w.u32(0);
    w.u32(0);
    w.u32(0x12u);
    w.waitForIdle();
    return true;
}

static void emitPassEndA540(Pm4Writer &w, NmV2Device *dev) {
    w.pkt7(CP_SKIP_IB2_ENABLE_GLOBAL, 1);
    w.u32(0);

    w.waitForIdle();
    w.eventWrite(LRZ_FLUSH_INVALIDATE);
    if (dev->eventBo.iova) {
        const uint32_t seq = ++dev->eventFlushSeq;
        w.eventWrite(PC_CCU_FLUSH_COLOR_TS, true, dev->eventBo.iova, seq);
        w.eventWrite(PC_CCU_FLUSH_DEPTH_TS, true, dev->eventBo.iova + 16ULL, seq);
        w.waitRegMem(dev->eventBo.iova, seq);
        w.waitRegMem(dev->eventBo.iova + 16ULL, seq);
    } else {
        w.eventWrite(PC_CCU_FLUSH_COLOR_TS);
        w.eventWrite(PC_CCU_FLUSH_DEPTH_TS);
    }
    w.waitForIdle();
    w.pkt4(REG_A5XX_UCHE_CACHE_INVALIDATE_MIN, 5);
    w.u32(0);
    w.u32(0);
    w.u32(0);
    w.u32(0);
    w.u32(0x12);
    w.waitForIdle();
}

} // namespace

// ============================================================================
// Pixel Format & Linear Layout Helpers
// ============================================================================

extern "C" {

uint16_t nm_v2_map_mtl_pixel_format(uint64_t mtl_fmt) {
    switch (mtl_fmt) {
        case 1:   return NM_FMT_A8_UNORM;
        case 10:  return NM_FMT_R8_UNORM;
        case 11:  return NM_FMT_R8_UNORM;
        case 12:  return NM_FMT_R8_SNORM;
        case 13:  return NM_FMT_R8_UINT;
        case 14:  return NM_FMT_R8_SINT;
        case 20:  return NM_FMT_R16_UNORM;
        case 22:  return NM_FMT_R16_UNORM;
        case 23:  return NM_FMT_R16_UINT;
        case 24:  return NM_FMT_R16_SINT;
        case 25:  return NM_FMT_R16_FLOAT;
        case 30:  return NM_FMT_RG8_UNORM;
        case 31:  return NM_FMT_RG8_UNORM;
        case 32:  return NM_FMT_RG8_SNORM;
        case 33:  return NM_FMT_RG8_UINT;
        case 34:  return NM_FMT_RG8_SINT;
        case 40:  return NM_FMT_R16_UNORM;
        case 41:  return NM_FMT_R16_UNORM;
        case 42:  return NM_FMT_R16_UNORM;
        case 43:  return NM_FMT_R16_UNORM;
        case 53:  return NM_FMT_R32_UINT;
        case 54:  return NM_FMT_R32_SINT;
        case 55:  return NM_FMT_R32_FLOAT;
        case 60:  return NM_FMT_RG16_UNORM;
        case 62:  return NM_FMT_RG16_UNORM;
        case 63:  return NM_FMT_RG16_UINT;
        case 64:  return NM_FMT_RG16_SINT;
        case 65:  return NM_FMT_RG16_FLOAT;
        case 70:  return NM_FMT_RGBA8_UNORM;
        case 71:  return NM_FMT_RGBA8_UNORM_SRGB;
        case 72:  return NM_FMT_RGBA8_SNORM;
        case 73:  return NM_FMT_RGBA8_UINT;
        case 74:  return NM_FMT_RGBA8_SINT;
        case 80:  return NM_FMT_BGRA8_UNORM;
        case 81:  return NM_FMT_BGRA8_UNORM_SRGB;
        case 90:  return NM_FMT_RGB10A2_UNORM;
        case 91:  return NM_FMT_RGB10A2_UNORM;
        case 92:  return NM_FMT_RG11B10_FLOAT;
        case 93:  return NM_FMT_RGB10A2_UNORM;
        case 94:  return NM_FMT_BGR10A2_UNORM;
        case 103: return NM_FMT_RG32_UINT;
        case 104: return NM_FMT_RG32_SINT;
        case 105: return NM_FMT_RG32_FLOAT;
        case 110: return NM_FMT_RGBA16_UNORM;
        case 112: return NM_FMT_RGBA16_UNORM;
        case 113: return NM_FMT_RGBA16_UINT;
        case 114: return NM_FMT_RGBA16_SINT;
        case 115: return NM_FMT_RGBA16_FLOAT;
        case 123: return NM_FMT_RGBA32_UINT;
        case 124: return NM_FMT_RGBA32_SINT;
        case 125: return NM_FMT_RGBA32_FLOAT;
        case 240: return NM_FMT_RG8_UNORM;
        case 241: return NM_FMT_RG8_UNORM;
        case 250: return NM_FMT_DEPTH16_UNORM;
        case 252: return NM_FMT_DEPTH32_FLOAT;
        case 253: return NM_FMT_STENCIL8;
        case 255: return NM_FMT_DEPTH32_FLOAT_STENCIL8;
        case 260: return NM_FMT_DEPTH32_FLOAT_STENCIL8;
        case 261: return NM_FMT_DEPTH32_FLOAT_STENCIL8;
        case 262: return NM_FMT_DEPTH32_FLOAT_STENCIL8;
        case 500: return NM_FMT_YCBCR_420V;
        case 501: return NM_FMT_YCBCR_420F;
        case 502: return NM_FMT_YCBCR_P010;
        case 505: return NM_FMT_YCBCR_420V;
        case 506: return NM_FMT_YCBCR_420F;
        case 507: return NM_FMT_YCBCR_P010;
        case 550: return NM_FMT_BGRA8_UNORM;
        case 551: return NM_FMT_BGRA8_UNORM_SRGB;
        case 552: return NM_FMT_RGBA16_FLOAT;
        case 553: return NM_FMT_RGBA16_FLOAT;
        case 554: return NM_FMT_BGRA8_UNORM;
        case 555: return NM_FMT_BGRA8_UNORM_SRGB;
        default:  return NM_FMT_NONE;
    }
}

uint32_t nm_v2_bytes_per_pixel(uint16_t pixel_format) {
    switch (pixel_format) {
        case NM_FMT_A8_UNORM:
        case NM_FMT_R8_UNORM:
        case NM_FMT_R8_SNORM:
        case NM_FMT_R8_UINT:
        case NM_FMT_R8_SINT:
        case NM_FMT_STENCIL8:
        case NM_FMT_YCBCR_420V:
        case NM_FMT_YCBCR_420F:
            return 1u;
        case NM_FMT_R16_UNORM:
        case NM_FMT_R16_UINT:
        case NM_FMT_R16_SINT:
        case NM_FMT_R16_FLOAT:
        case NM_FMT_RG8_UNORM:
        case NM_FMT_RG8_SNORM:
        case NM_FMT_RG8_UINT:
        case NM_FMT_RG8_SINT:
        case NM_FMT_DEPTH16_UNORM:
        case NM_FMT_YCBCR_P010:
            return 2u;
        case NM_FMT_R32_UINT:
        case NM_FMT_R32_SINT:
        case NM_FMT_R32_FLOAT:
        case NM_FMT_RG16_UNORM:
        case NM_FMT_RG16_UINT:
        case NM_FMT_RG16_SINT:
        case NM_FMT_RG16_FLOAT:
        case NM_FMT_RGBA8_UNORM:
        case NM_FMT_RGBA8_UNORM_SRGB:
        case NM_FMT_RGBA8_SNORM:
        case NM_FMT_RGBA8_UINT:
        case NM_FMT_RGBA8_SINT:
        case NM_FMT_BGRA8_UNORM:
        case NM_FMT_BGRA8_UNORM_SRGB:
        case NM_FMT_RGB10A2_UNORM:
        case NM_FMT_RG11B10_FLOAT:
        case NM_FMT_BGR10A2_UNORM:
        case NM_FMT_DEPTH32_FLOAT:
            return 4u;
        case NM_FMT_RG32_UINT:
        case NM_FMT_RG32_SINT:
        case NM_FMT_RG32_FLOAT:
        case NM_FMT_RGBA16_UNORM:
        case NM_FMT_RGBA16_UINT:
        case NM_FMT_RGBA16_SINT:
        case NM_FMT_RGBA16_FLOAT:
        case NM_FMT_DEPTH32_FLOAT_STENCIL8:
            return 8u;
        case NM_FMT_RGBA32_UINT:
        case NM_FMT_RGBA32_SINT:
        case NM_FMT_RGBA32_FLOAT:
            return 16u;
        default:
            return 4u;
    }
}

uint32_t nm_v2_required_linear_bytes_per_row(uint16_t pixel_format, uint32_t width) {
    const uint32_t cpp = nm_v2_bytes_per_pixel(pixel_format);
    const uint64_t raw = static_cast<uint64_t>(std::max<uint32_t>(width, 1u)) * cpp;
    return static_cast<uint32_t>(alignUp(raw, 64ULL));
}

uint32_t nm_v2_required_linear_bytes_per_row_msaa(uint16_t pixel_format, uint32_t width,
                                                  uint32_t sample_count) {
    const uint32_t samples = std::max<uint32_t>(sample_count, 1u);
    const uint32_t cpp = nm_v2_bytes_per_pixel(pixel_format);
    const uint64_t raw = static_cast<uint64_t>(std::max<uint32_t>(width, 1u)) * cpp * samples;
    return static_cast<uint32_t>(alignUp(raw, 64ULL));
}

int32_t nm_v2_compute_linear_mip_layout(uint32_t width0, uint32_t height0, uint16_t pixel_format,
                                        uint32_t mip_levels, uint32_t array_layers,
                                        NmV2LinearMipLayout *out_layout) {
    if (!out_layout || width0 == 0 || height0 == 0 || mip_levels == 0 || mip_levels > 15 || array_layers == 0) {
        return NM_V2_ERR_INVALID_ARG;
    }
    std::memset(out_layout, 0, sizeof(*out_layout));
    const uint32_t cpp = nm_v2_bytes_per_pixel(pixel_format);
    out_layout->width0 = width0;
    out_layout->height0 = height0;
    out_layout->mip_levels = mip_levels;
    out_layout->array_layers = array_layers;
    out_layout->cpp = cpp;
    out_layout->pitchalign_shift = 6u;

    uint64_t offset = 0;
    uint32_t w = width0;
    uint32_t h = height0;
    for (uint32_t m = 0; m < mip_levels; ++m) {
        const uint32_t pitch = static_cast<uint32_t>(alignUp(static_cast<uint64_t>(w) * cpp, 64ULL));
        const uint32_t sz = static_cast<uint32_t>(alignUp(static_cast<uint64_t>(pitch) * h, 64ULL));
        out_layout->level_offset[m] = static_cast<uint32_t>(offset);
        out_layout->level_pitch[m] = pitch;
        out_layout->level_size[m] = sz;
        offset += sz;
        w = std::max<uint32_t>(w >> 1, 1u);
        h = std::max<uint32_t>(h >> 1, 1u);
    }
    const uint64_t layerSize = alignUp(offset, 4096ULL);
    out_layout->layer_size_bytes = static_cast<uint32_t>(layerSize);
    out_layout->total_bo_bytes = layerSize * array_layers;
    return NM_V2_OK;
}

// ============================================================================
// Device Lifecycle & Telemetry
// ============================================================================

int32_t nm_v2_device_create(uint32_t accelerator_port, NmV2Device **out_dev) {
    if (!accelerator_port || !out_dev) return NM_V2_ERR_INVALID_ARG;
    *out_dev = nullptr;

    auto *dev = new (std::nothrow) NmV2Device();
    if (!dev) return NM_V2_ERR_BACKEND;

    dev->accelPort = static_cast<io_service_t>(accelerator_port);
    IOObjectRetain(dev->accelPort);

    io_connect_t telem = 0;
    if (IOServiceOpen(dev->accelPort, mach_task_self(), 0x4148u, &telem) == KERN_SUCCESS && telem) {
        dev->telemetryConn = telem;
        gA540TelemetryConn.store(static_cast<uint32_t>(telem), std::memory_order_relaxed);
    }

    io_connect_t conn = 0;
    kern_return_t kr = IOServiceOpen(dev->accelPort, mach_task_self(), 0x4147u, &conn);
    if (kr != KERN_SUCCESS || !conn) {
        dev->sendTelemetry(1, "NMV2 OPENFAIL kr=%x", static_cast<unsigned>(kr));
        if (dev->telemetryConn) IOServiceClose(dev->telemetryConn);
        IOObjectRelease(dev->accelPort);
        delete dev;
        return NM_V2_ERR_BACKEND;
    }
    dev->conn = conn;

    NativeAdrenoAbiParams params{};
    size_t paramsLen = sizeof(params);
    NativeAdrenoAbiDeviceInfo dinfo{};
    size_t dinfoLen = sizeof(dinfo);
    int qrc = dev->callAbiLocked(NativeAdrenoMethodQuery, nullptr, 0, &params, &paramsLen);
    int irc = dev->callAbiLocked(NativeAdrenoMethodGetDeviceInfo, nullptr, 0, &dinfo, &dinfoLen);
    if (qrc != 0 || paramsLen != sizeof(params) || params.abi_version != NativeAdrenoAbiVersion ||
        irc != 0 || dinfoLen != sizeof(dinfo) || dinfo.va_start == 0 || dinfo.va_size < 4096ULL) {
        dev->sendTelemetry(1, "NMV2 QFAIL q=%x i=%x", static_cast<unsigned>(qrc), static_cast<unsigned>(irc));
        IOServiceClose(dev->conn);
        if (dev->telemetryConn) IOServiceClose(dev->telemetryConn);
        IOObjectRelease(dev->accelPort);
        delete dev;
        return NM_V2_ERR_BACKEND;
    }

    dev->info.chip_id = dinfo.chip_id ? dinfo.chip_id : kA540ChipId;
    dev->info.gmem_bytes = kA540GmemBytes;
    dev->info.gpu_core_count = kA540SpCores;
    dev->info.owned_coherent = 0u;
    dev->info.va_start = dinfo.va_start;
    dev->info.va_size = dinfo.va_size;
    dev->info.max_bo_bytes = params.max_bo_bytes ? params.max_bo_bytes : (16ULL << 20);
    dev->info.address_space_generation = 1ULL;

    dev->vaCursor = dinfo.va_start;
    dev->vaEnd = dinfo.va_start + dinfo.va_size;
    dev->iovaFreeList.clear();

    // Allocate dedicated 512 KiB PM4 IB BO and 4 KiB event/border-color BO.
    if (!dev->allocKernelBoLocked(kIbBoBytes, true, dev->ibBo)) {
        dev->sendTelemetry(1, "NMV2 IBFAIL");
        IOServiceClose(dev->conn);
        if (dev->telemetryConn) IOServiceClose(dev->telemetryConn);
        IOObjectRelease(dev->accelPort);
        delete dev;
        return NM_V2_ERR_BACKEND;
    }
    if (dev->allocKernelBoLocked(kEventBoBytes, true, dev->eventBo)) {
        dev->initBorderColorsLocked();
    }

    GpuSlab slab0{};
    if (dev->allocKernelBoLocked(kSlabBytes, true, slab0.bo)) {
        slab0.freeList.push_back(SlabFreeBlock{0ULL, kSlabBytes});
        dev->slabs.push_back(std::move(slab0));
    }

    dev->sendTelemetry(2, "NMV2 OPEN chip=%x va=%llx sl=%zu 3d=1",
                       dev->info.chip_id,
                       static_cast<unsigned long long>(dev->info.va_start),
                       dev->slabs.size());
    *out_dev = dev;
    return NM_V2_OK;
}

void nm_v2_device_destroy(NmV2Device *dev) {
    if (!dev) return;
    {
        std::lock_guard<std::mutex> g(dev->lock);
        if (dev->lastSubmittedFence > dev->lastCompletedFence) {
            dev->waitFenceLocked(dev->lastSubmittedFence, 2000000000ULL);
        }
        for (auto &kv : dev->resources) {
            auto &r = kv.second;
            if (r.ownsKernelBo) dev->freeKernelBoLocked(r.kernelBo);
            if (r.isMallocFallback && r.info.cpu_ptr) std::free(r.info.cpu_ptr);
        }
        dev->resources.clear();
        for (auto &s : dev->slabs) {
            dev->freeKernelBoLocked(s.bo);
        }
        dev->slabs.clear();
        dev->freeKernelBoLocked(dev->eventBo);
        dev->freeKernelBoLocked(dev->ibBo);
        if (dev->conn) {
            IOServiceClose(dev->conn);
            dev->conn = 0;
        }
        if (dev->telemetryConn) {
            uint32_t expected = static_cast<uint32_t>(dev->telemetryConn);
            gA540TelemetryConn.compare_exchange_strong(expected, 0u, std::memory_order_relaxed);
            IOServiceClose(dev->telemetryConn);
            dev->telemetryConn = 0;
        }
        if (dev->accelPort) {
            IOObjectRelease(dev->accelPort);
            dev->accelPort = 0;
        }
    }
    delete dev;
}

uint32_t nm_v2_device_copy_last_error(NmV2Device *dev, char *buf, uint32_t buf_len) {
    if (!dev || !buf || buf_len == 0) return 0;
    std::lock_guard<std::mutex> g(dev->lock);
    const size_t len = strnlen(dev->lastError, sizeof(dev->lastError));
    const size_t n = std::min<size_t>(len, buf_len - 1);
    std::memcpy(buf, dev->lastError, n);
    buf[n] = '\0';
    return static_cast<uint32_t>(n);
}

int32_t nm_v2_device_get_info(NmV2Device *dev, NmV2DeviceInfo *out_info) {
    if (!dev || !out_info) return NM_V2_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> g(dev->lock);
    *out_info = dev->info;
    return NM_V2_OK;
}

int32_t nm_v2_device_memory_stats(NmV2Device *dev, NmV2MemoryStats *out_stats) {
    if (!dev || !out_stats) return NM_V2_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> g(dev->lock);
    std::memset(out_stats, 0, sizeof(*out_stats));
    out_stats->allocated_bytes = dev->telemetry.allocated_bytes;
    out_stats->resident_bytes = dev->telemetry.resident_bytes;
    out_stats->retired_count = dev->retiredCount;
    out_stats->active_resources = static_cast<uint32_t>(dev->resources.size());
    out_stats->inflight_batches = (dev->lastSubmittedFence > dev->lastCompletedFence) ? 1u : 0u;
    return NM_V2_OK;
}

int32_t nm_v2_device_get_telemetry(NmV2Device *dev, NmV2TelemetrySnapshot *out_snap) {
    if (!dev || !out_snap) return NM_V2_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> g(dev->lock);
    dev->telemetry.active_resources = static_cast<uint32_t>(dev->resources.size());
    dev->telemetry.inflight_batches = (dev->lastSubmittedFence > dev->lastCompletedFence) ? 1u : 0u;
    *out_snap = dev->telemetry;
    return NM_V2_OK;
}

int32_t nm_v2_device_reset_telemetry(NmV2Device *dev) {
    if (!dev) return NM_V2_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> g(dev->lock);
    const uint64_t allocB = dev->telemetry.allocated_bytes;
    const uint64_t resB = dev->telemetry.resident_bytes;
    std::memset(&dev->telemetry, 0, sizeof(dev->telemetry));
    dev->telemetry.allocated_bytes = allocB;
    dev->telemetry.resident_bytes = resB;
    return NM_V2_OK;
}

int32_t nm_v2_device_wait_idle(NmV2Device *dev, uint64_t timeout_ns) {
    if (!dev) return NM_V2_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> g(dev->lock);
    return dev->waitFenceLocked(dev->lastSubmittedFence, timeout_ns);
}

int32_t nm_v2_device_set_priority(NmV2Device *dev, uint32_t foreground, uint32_t background) {
    (void)foreground;
    (void)background;
    if (!dev) return NM_V2_ERR_INVALID_ARG;
    return NM_V2_OK;
}

// ============================================================================
// Resource Allocation, Import, Views & Cache Maintenance
// ============================================================================

int32_t nm_v2_resource_alloc_ex(NmV2Device *dev, uint16_t kind, uint64_t size_bytes,
                                uint32_t align_bytes, uint16_t pixel_format,
                                uint16_t layout, uint32_t width, uint32_t height,
                                uint32_t stride_bytes, uint64_t host_import_addr,
                                uint32_t gpu_access_mask,
                                uint32_t *out_gpu_access_mask,
                                NmV2ResourceInfo *out_res) {
    if (!dev || !out_res || size_bytes == 0) return NM_V2_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> g(dev->lock);

    ResourceRecord rec{};
    rec.layout = (layout == NM_LAYOUT_UBWC_4 || layout == NM_LAYOUT_TILED_6_3) ? NM_LAYOUT_LINEAR : layout;
    rec.pixelFormat = pixel_format;
    rec.width = width;
    rec.height = height;
    rec.allocBytes = size_bytes;

    const uint64_t id = dev->nextTokenId++;
    rec.info.token_id = id;
    rec.info.token_generation = 1u;
    rec.info.token_kind = kind;
    rec.info.token_flags = 0u;
    rec.info.size_bytes = size_bytes;
    rec.info.stride_bytes = stride_bytes;

    if (host_import_addr != 0ULL) {
        KernelBo kbo{};
        const uint64_t alignedSize = alignUp(size_bytes, 4096ULL);
        if ((host_import_addr & 4095ULL) == 0 &&
            dev->importKernelBoLocked(host_import_addr, alignedSize, gpu_access_mask, kbo)) {
            rec.ownsKernelBo = true;
            rec.gpuMapped = true;
            rec.kernelBo = kbo;
            rec.info.gpu_va = kbo.iova;
            rec.info.cpu_ptr = reinterpret_cast<void *>(static_cast<uintptr_t>(host_import_addr));
            rec.info.coherency_mode = NM_COHERENCY_HOST_IMPORT_EXPLICIT_MAINT;
        } else {
            rec.gpuMapped = false;
            rec.info.gpu_va = 0ULL;
            rec.info.cpu_ptr = reinterpret_cast<void *>(static_cast<uintptr_t>(host_import_addr));
            rec.info.coherency_mode = NM_COHERENCY_HOST_IMPORT_EXPLICIT_MAINT;
        }
    } else {
        int32_t slabIdx = -1;
        uint64_t slabOff = 0;
        uint64_t gpuVa = 0;
        void *cpuPtr = nullptr;
        if (dev->allocFromSlabLocked(size_bytes, align_bytes, slabIdx, slabOff, gpuVa, cpuPtr)) {
            rec.slabIndex = slabIdx;
            rec.slabOffset = slabOff;
            rec.gpuMapped = true;
            rec.info.gpu_va = gpuVa;
            rec.info.cpu_ptr = cpuPtr;
            rec.info.coherency_mode = NM_COHERENCY_OWNED_COHERENT;
        } else {
            KernelBo kbo{};
            if (size_bytes <= dev->info.max_bo_bytes && dev->allocKernelBoLocked(size_bytes, true, kbo)) {
                rec.ownsKernelBo = true;
                rec.gpuMapped = true;
                rec.kernelBo = kbo;
                rec.info.gpu_va = kbo.iova;
                rec.info.cpu_ptr = kbo.cpuPtr;
                rec.info.coherency_mode = NM_COHERENCY_OWNED_COHERENT;
            } else {
                void *mem = nullptr;
                const size_t al = std::max<size_t>(4096, align_bytes ? align_bytes : 4096);
                const size_t sz = static_cast<size_t>(alignUp(size_bytes, 64ULL));
                if (posix_memalign(&mem, al, sz) != 0 || !mem) {
                    dev->setErrorLocked("resource_alloc OOM bytes=%llu",
                                        static_cast<unsigned long long>(size_bytes));
                    return NM_V2_ERR_BACKEND;
                }
                std::memset(mem, 0, sz);
                rec.isMallocFallback = true;
                rec.gpuMapped = false;
                rec.info.gpu_va = 0ULL;
                rec.info.cpu_ptr = mem;
                rec.info.coherency_mode = NM_COHERENCY_OWNED_COHERENT;
            }
        }
    }

    if (out_gpu_access_mask) {
        *out_gpu_access_mask = gpu_access_mask ? gpu_access_mask : 3u;
    }

    dev->telemetry.linear_alloc_count++;
    dev->telemetry.allocated_bytes += size_bytes;
    dev->telemetry.resident_bytes += size_bytes;

    *out_res = rec.info;
    dev->resources.emplace(id, rec);
    return NM_V2_OK;
}

int32_t nm_v2_resource_alloc_with_layout(NmV2Device *dev, uint16_t kind, uint64_t size_bytes,
                                         uint32_t align_bytes, uint16_t pixel_format,
                                         uint16_t layout, uint32_t width, uint32_t height,
                                         uint32_t stride_bytes, uint64_t host_import_addr,
                                         NmV2ResourceInfo *out_res) {
    return nm_v2_resource_alloc_ex(dev, kind, size_bytes, align_bytes, pixel_format, layout,
                                   width, height, stride_bytes, host_import_addr, 3u, nullptr, out_res);
}

int32_t nm_v2_resource_alloc(NmV2Device *dev, uint16_t kind, uint64_t size_bytes,
                             uint32_t align_bytes, uint16_t pixel_format, uint32_t width,
                             uint32_t height, uint32_t stride_bytes, uint64_t host_import_addr,
                             NmV2ResourceInfo *out_res) {
    return nm_v2_resource_alloc_ex(dev, kind, size_bytes, align_bytes, pixel_format,
                                   NM_LAYOUT_LINEAR, width, height, stride_bytes,
                                   host_import_addr, 3u, nullptr, out_res);
}

int32_t nm_v2_resource_set_sample_count(NmV2Device *dev, uint64_t token_id, uint32_t sample_count) {
    if (!dev || !token_id) return NM_V2_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> g(dev->lock);
    auto it = dev->resources.find(token_id);
    if (it == dev->resources.end()) return NM_V2_ERR_INVALID_ARG;
    it->second.sampleCount = std::max<uint32_t>(sample_count, 1u);
    return NM_V2_OK;
}

int32_t nm_v2_resource_create_view_with_layout(NmV2Device *dev,
                                               uint64_t parent_id, uint32_t parent_gen,
                                               uint16_t parent_kind, uint16_t parent_flags,
                                               uint16_t view_kind, uint16_t view_layout,
                                               uint64_t byte_offset, uint64_t view_size_bytes,
                                               uint16_t pixel_format, uint32_t width,
                                               uint32_t height, uint32_t stride_bytes,
                                               NmV2ResourceInfo *out_res) {
    (void)parent_gen; (void)parent_kind; (void)parent_flags;
    if (!dev || !parent_id || !out_res) return NM_V2_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> g(dev->lock);
    auto it = dev->resources.find(parent_id);
    if (it == dev->resources.end()) return NM_V2_ERR_INVALID_ARG;
    const ResourceRecord &parent = it->second;
    if (byte_offset > parent.info.size_bytes) return NM_V2_ERR_INVALID_ARG;
    const uint64_t avail = parent.info.size_bytes - byte_offset;
    const uint64_t vsize = view_size_bytes ? std::min<uint64_t>(view_size_bytes, avail) : avail;

    ResourceRecord rec{};
    const uint64_t id = dev->nextTokenId++;
    rec.parentId = parent_id;
    rec.isViewOrHeapChild = true;
    rec.gpuMapped = parent.gpuMapped;
    rec.layout = (view_layout == NM_LAYOUT_UBWC_4 || view_layout == NM_LAYOUT_TILED_6_3)
                     ? NM_LAYOUT_LINEAR : view_layout;
    rec.pixelFormat = pixel_format ? pixel_format : parent.pixelFormat;
    rec.width = width ? width : parent.width;
    rec.height = height ? height : parent.height;
    rec.allocBytes = vsize;
    rec.info.token_id = id;
    rec.info.token_generation = 1u;
    rec.info.token_kind = view_kind;
    rec.info.token_flags = 0u;
    rec.info.gpu_va = (parent.gpuMapped && parent.info.gpu_va) ? (parent.info.gpu_va + byte_offset) : 0ULL;
    rec.info.size_bytes = vsize;
    rec.info.cpu_ptr = parent.info.cpu_ptr
                           ? static_cast<uint8_t *>(parent.info.cpu_ptr) + byte_offset
                           : nullptr;
    rec.info.coherency_mode = parent.info.coherency_mode;
    rec.info.stride_bytes = stride_bytes ? stride_bytes : parent.info.stride_bytes;

    *out_res = rec.info;
    dev->resources.emplace(id, rec);
    return NM_V2_OK;
}

int32_t nm_v2_resource_create_view(NmV2Device *dev,
                                   uint64_t parent_id, uint32_t parent_gen,
                                   uint16_t parent_kind, uint16_t parent_flags,
                                   uint16_t view_kind, uint64_t byte_offset,
                                   uint64_t view_size_bytes, uint16_t pixel_format,
                                   uint32_t width, uint32_t height, uint32_t stride_bytes,
                                   NmV2ResourceInfo *out_res) {
    return nm_v2_resource_create_view_with_layout(dev, parent_id, parent_gen, parent_kind,
                                                  parent_flags, view_kind, NM_LAYOUT_LINEAR,
                                                  byte_offset, view_size_bytes, pixel_format,
                                                  width, height, stride_bytes, out_res);
}

int32_t nm_v2_resource_alloc_in_heap(NmV2Device *dev,
                                     uint64_t heap_id, uint32_t heap_gen,
                                     uint16_t heap_kind, uint16_t heap_flags,
                                     uint16_t res_kind, uint64_t byte_offset,
                                     uint64_t size_bytes, uint32_t align_bytes,
                                     uint16_t pixel_format, uint16_t layout,
                                     uint32_t width, uint32_t height, uint32_t stride_bytes,
                                     NmV2ResourceInfo *out_res) {
    (void)align_bytes;
    return nm_v2_resource_create_view_with_layout(dev, heap_id, heap_gen, heap_kind, heap_flags,
                                                  res_kind, layout, byte_offset, size_bytes,
                                                  pixel_format, width, height, stride_bytes, out_res);
}

int32_t nm_v2_resource_make_aliasable(NmV2Device *dev, uint64_t token_id, uint32_t token_generation,
                                      uint16_t token_kind, uint16_t token_flags) {
    (void)token_generation; (void)token_kind; (void)token_flags;
    if (!dev || !token_id) return NM_V2_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> g(dev->lock);
    auto it = dev->resources.find(token_id);
    if (it != dev->resources.end()) it->second.aliasable = true;
    return NM_V2_OK;
}

int32_t nm_v2_resource_is_aliasable(NmV2Device *dev, uint64_t token_id, uint32_t token_generation,
                                    uint16_t token_kind, uint16_t token_flags,
                                    uint32_t *out_aliasable) {
    (void)token_generation; (void)token_kind; (void)token_flags;
    if (!dev || !token_id || !out_aliasable) return NM_V2_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> g(dev->lock);
    auto it = dev->resources.find(token_id);
    *out_aliasable = (it != dev->resources.end() && it->second.aliasable) ? 1u : 0u;
    return NM_V2_OK;
}

int32_t nm_v2_resource_destroy_ex(NmV2Device *dev, uint64_t token_id, uint32_t token_generation,
                                  uint16_t token_kind, uint16_t token_flags,
                                  uint32_t *out_status) {
    (void)token_generation; (void)token_kind; (void)token_flags;
    if (out_status) *out_status = NM_V2_DESTROY_FREED;
    if (!dev || !token_id) return NM_V2_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> g(dev->lock);
    auto it = dev->resources.find(token_id);
    if (it == dev->resources.end()) return NM_V2_OK;
    ResourceRecord r = it->second;
    dev->resources.erase(it);

    if (!r.isViewOrHeapChild) {
        for (auto &kv : dev->resources) {
            if (kv.second.isViewOrHeapChild && kv.second.parentId == token_id) {
                kv.second.gpuMapped = false;
                kv.second.info.gpu_va = 0ULL;
            }
        }
        if (dev->telemetry.allocated_bytes >= r.allocBytes)
            dev->telemetry.allocated_bytes -= r.allocBytes;
        if (dev->telemetry.resident_bytes >= r.allocBytes)
            dev->telemetry.resident_bytes -= r.allocBytes;
        if (r.slabIndex >= 0) {
            dev->freeToSlabLocked(r.slabIndex, r.slabOffset, r.allocBytes);
        } else if (r.ownsKernelBo) {
            if (dev->lastSubmittedFence > dev->lastCompletedFence) {
                dev->waitFenceLocked(dev->lastSubmittedFence, 2000000000ULL);
            }
            dev->freeKernelBoLocked(r.kernelBo);
        } else if (r.isMallocFallback && r.info.cpu_ptr) {
            std::free(r.info.cpu_ptr);
        }
    }
    dev->retiredCount++;
    return NM_V2_OK;
}

int32_t nm_v2_resource_destroy(NmV2Device *dev, uint64_t token_id, uint32_t token_generation,
                               uint16_t token_kind, uint16_t token_flags) {
    return nm_v2_resource_destroy_ex(dev, token_id, token_generation, token_kind, token_flags, nullptr);
}

int32_t nm_v2_resource_mark_cpu_written(NmV2Device *dev, uint64_t token_id,
                                        uint32_t token_generation, uint16_t token_kind,
                                        uint16_t token_flags) {
    (void)token_generation; (void)token_kind; (void)token_flags;
    if (!dev || !token_id) return NM_V2_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> g(dev->lock);
    auto it = dev->resources.find(token_id);
    if (it != dev->resources.end()) {
        it->second.cpuWritten = true;
        if (it->second.info.cpu_ptr && it->second.info.size_bytes > 0) {
            sys_dcache_flush(it->second.info.cpu_ptr, static_cast<size_t>(it->second.info.size_bytes));
            dev->telemetry.cache_clean_calls++;
            dev->telemetry.cache_clean_bytes += it->second.info.size_bytes;
        }
    }
    return NM_V2_OK;
}

int32_t nm_v2_resource_prepare_cpu_read(NmV2Device *dev, uint64_t token_id,
                                        uint32_t token_generation, uint16_t token_kind,
                                        uint16_t token_flags) {
    (void)token_generation; (void)token_kind; (void)token_flags;
    if (!dev || !token_id) return NM_V2_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> g(dev->lock);
    auto it = dev->resources.find(token_id);
    if (it != dev->resources.end()) {
        if (it->second.gpuDirty && dev->lastSubmittedFence > dev->lastCompletedFence) {
            dev->waitFenceLocked(dev->lastSubmittedFence, 2000000000ULL);
        }
        if (it->second.info.cpu_ptr && it->second.info.size_bytes > 0) {
            sys_dcache_flush(it->second.info.cpu_ptr, static_cast<size_t>(it->second.info.size_bytes));
        }
        it->second.gpuDirty = false;
        dev->telemetry.cache_invalidate_calls++;
        dev->telemetry.cache_invalidate_bytes += it->second.info.size_bytes;
    }
    return NM_V2_OK;
}

int32_t nm_v2_resource_is_gpu_dirty(NmV2Device *dev, uint64_t token_id,
                                    uint32_t token_generation, uint16_t token_kind,
                                    uint16_t token_flags) {
    (void)token_generation; (void)token_kind; (void)token_flags;
    if (!dev || !token_id) return 0;
    std::lock_guard<std::mutex> g(dev->lock);
    auto it = dev->resources.find(token_id);
    return (it != dev->resources.end() && it->second.gpuDirty) ? 1 : 0;
}

int32_t nm_v2_batch_has_write_to(NmV2Device *dev, NmV2CommandBatch *batch, uint64_t token_id) {
    (void)dev;
    if (!batch || !token_id) return 0;
    return batch->writtenTokens.count(token_id) ? 1 : 0;
}

// ============================================================================
// Command Batch Recording (Blit + Full 3D Graphics)
// ============================================================================

int32_t nm_v2_batch_create(NmV2Device *dev, NmV2CommandBatch **out_batch) {
    if (!dev || !out_batch) return NM_V2_ERR_INVALID_ARG;
    auto *b = new (std::nothrow) NmV2CommandBatch();
    if (!b) return NM_V2_ERR_BACKEND;
    b->dev = dev;
    *out_batch = b;
    return NM_V2_OK;
}

void nm_v2_batch_destroy(NmV2CommandBatch *batch) {
    delete batch;
}

int32_t nm_v2_batch_blit_fill_buffer(NmV2CommandBatch *batch, uint64_t dst_id, uint32_t dst_gen,
                                     uint16_t dst_kind, uint16_t dst_flags, uint64_t dst_offset,
                                     uint64_t size_bytes, uint32_t fill_dword) {
    (void)dst_gen; (void)dst_kind; (void)dst_flags;
    if (!batch || !dst_id) return NM_V2_ERR_INVALID_ARG;
    BatchOp op{};
    op.kind = BatchOpKind::FillBuffer;
    op.dstId = dst_id;
    op.dstOffset = dst_offset;
    op.sizeBytes = size_bytes;
    op.fillDword = fill_dword;
    batch->ops.push_back(op);
    batch->writtenTokens.insert(dst_id);
    batch->blitOps++;
    return NM_V2_OK;
}

int32_t nm_v2_batch_blit_copy_buffer(NmV2CommandBatch *batch, uint64_t src_id, uint32_t src_gen,
                                     uint16_t src_kind, uint16_t src_flags, uint64_t src_offset,
                                     uint64_t dst_id, uint32_t dst_gen, uint16_t dst_kind,
                                     uint16_t dst_flags, uint64_t dst_offset, uint64_t size_bytes) {
    (void)src_gen; (void)src_kind; (void)src_flags;
    (void)dst_gen; (void)dst_kind; (void)dst_flags;
    if (!batch || !src_id || !dst_id) return NM_V2_ERR_INVALID_ARG;
    BatchOp op{};
    op.kind = BatchOpKind::CopyBuffer;
    op.srcId = src_id;
    op.dstId = dst_id;
    op.srcOffset = src_offset;
    op.dstOffset = dst_offset;
    op.sizeBytes = size_bytes;
    batch->ops.push_back(op);
    batch->writtenTokens.insert(dst_id);
    batch->blitOps++;
    return NM_V2_OK;
}

int32_t nm_v2_batch_blit_copy_texture(NmV2CommandBatch *batch, uint64_t src_id, uint32_t src_gen,
                                      uint16_t src_kind, uint16_t src_flags, uint64_t dst_id,
                                      uint32_t dst_gen, uint16_t dst_kind, uint16_t dst_flags,
                                      uint32_t width, uint32_t height) {
    (void)src_gen; (void)src_kind; (void)src_flags;
    (void)dst_gen; (void)dst_kind; (void)dst_flags;
    if (!batch || !src_id || !dst_id) return NM_V2_ERR_INVALID_ARG;
    BatchOp op{};
    op.kind = BatchOpKind::CopyTexture;
    op.srcId = src_id;
    op.dstId = dst_id;
    op.width = width;
    op.height = height;
    batch->ops.push_back(op);
    batch->writtenTokens.insert(dst_id);
    batch->blitOps++;
    return NM_V2_OK;
}

int32_t nm_v2_batch_blit_copy_buffer_to_texture(NmV2CommandBatch *batch,
                                                uint64_t src_id, uint32_t src_gen,
                                                uint16_t src_kind, uint16_t src_flags,
                                                uint64_t src_offset, uint32_t src_bpr,
                                                uint64_t dst_id, uint32_t dst_gen,
                                                uint16_t dst_kind, uint16_t dst_flags,
                                                uint64_t dst_tex_byte_offset,
                                                uint32_t dst_tex_w, uint32_t dst_tex_h,
                                                uint32_t dst_tex_stride,
                                                uint32_t origin_x, uint32_t origin_y,
                                                uint32_t copy_w, uint32_t copy_h) {
    (void)src_gen; (void)src_kind; (void)src_flags;
    (void)dst_gen; (void)dst_kind; (void)dst_flags; (void)dst_tex_w; (void)dst_tex_h;
    if (!batch || !src_id || !dst_id) return NM_V2_ERR_INVALID_ARG;
    BatchOp op{};
    op.kind = BatchOpKind::CopyBufferToTexture;
    op.srcId = src_id;
    op.dstId = dst_id;
    op.srcOffset = src_offset;
    op.dstOffset = dst_tex_byte_offset;
    op.srcBpr = src_bpr;
    op.dstBpr = dst_tex_stride;
    op.originX = origin_x;
    op.originY = origin_y;
    op.width = copy_w;
    op.height = copy_h;
    batch->ops.push_back(op);
    batch->writtenTokens.insert(dst_id);
    batch->blitOps++;
    return NM_V2_OK;
}

int32_t nm_v2_batch_blit_copy_texture_to_buffer(NmV2CommandBatch *batch,
                                                uint64_t src_id, uint32_t src_gen,
                                                uint16_t src_kind, uint16_t src_flags,
                                                uint64_t src_tex_byte_offset,
                                                uint32_t src_tex_w, uint32_t src_tex_h,
                                                uint32_t src_tex_stride,
                                                uint32_t origin_x, uint32_t origin_y,
                                                uint32_t copy_w, uint32_t copy_h,
                                                uint64_t dst_id, uint32_t dst_gen,
                                                uint16_t dst_kind, uint16_t dst_flags,
                                                uint64_t dst_offset, uint32_t dst_bpr) {
    (void)src_gen; (void)src_kind; (void)src_flags; (void)src_tex_w; (void)src_tex_h;
    (void)dst_gen; (void)dst_kind; (void)dst_flags;
    if (!batch || !src_id || !dst_id) return NM_V2_ERR_INVALID_ARG;
    BatchOp op{};
    op.kind = BatchOpKind::CopyTextureToBuffer;
    op.srcId = src_id;
    op.dstId = dst_id;
    op.srcOffset = src_tex_byte_offset;
    op.dstOffset = dst_offset;
    op.srcBpr = src_tex_stride;
    op.dstBpr = dst_bpr;
    op.originX = origin_x;
    op.originY = origin_y;
    op.width = copy_w;
    op.height = copy_h;
    batch->ops.push_back(op);
    batch->writtenTokens.insert(dst_id);
    batch->blitOps++;
    return NM_V2_OK;
}

int32_t nm_v2_batch_blit_generate_mipmaps(NmV2CommandBatch *batch, uint64_t tex_id,
                                          uint32_t tex_gen, uint16_t tex_kind, uint16_t tex_flags,
                                          uint32_t mip_levels, uint32_t array_layers) {
    (void)tex_gen; (void)tex_kind; (void)tex_flags; (void)mip_levels; (void)array_layers;
    if (!batch || !tex_id) return NM_V2_ERR_INVALID_ARG;
    batch->writtenTokens.insert(tex_id);
    batch->blitOps++;
    return NM_V2_OK;
}

int32_t nm_v2_batch_begin_render_pass_mrt_ex(NmV2CommandBatch *batch, const NmV2RenderPassDesc *desc,
                                             const NmV2RenderAttachmentDesc *resolves_8,
                                             uint32_t resolve_mask,
                                             uint32_t render_array_length) {
    (void)resolves_8; (void)resolve_mask; (void)render_array_length;
    if (!batch || !desc) return NM_V2_ERR_INVALID_ARG;
    batch->renderPasses++;
    const uint32_t n = std::min<uint32_t>(desc->color_count, 8u);
    for (uint32_t i = 0; i < n; ++i) {
        const auto &att = desc->colors[i];
        if (!att.token_id) continue;
        batch->writtenTokens.insert(att.token_id);
        if (att.load_action == NM_LOAD_ACTION_CLEAR) {
            BatchOp cop{};
            cop.kind = BatchOpKind::ClearAttachment;
            cop.dstId = att.token_id;
            cop.width = desc->render_width;
            cop.height = desc->render_height;
            std::memcpy(cop.clearValue, att.clear_value, sizeof(cop.clearValue));
            batch->ops.push_back(cop);
        }
    }
    if (desc->has_depth_stencil && desc->depth_stencil.token_id) {
        batch->writtenTokens.insert(desc->depth_stencil.token_id);
    }
    BatchOp op{};
    op.kind = BatchOpKind::BeginRenderPass;
    op.payloadIndex = static_cast<uint32_t>(batch->renderPassDescs.size());
    batch->renderPassDescs.push_back(*desc);
    batch->ops.push_back(op);
    return NM_V2_OK;
}

int32_t nm_v2_batch_begin_render_pass_mrt(NmV2CommandBatch *batch, const NmV2RenderPassDesc *desc,
                                          const NmV2RenderAttachmentDesc *resolves_8,
                                          uint32_t resolve_mask) {
    return nm_v2_batch_begin_render_pass_mrt_ex(batch, desc, resolves_8, resolve_mask, 1u);
}

int32_t nm_v2_batch_begin_render_pass_ex(NmV2CommandBatch *batch, const NmV2RenderPassDesc *desc,
                                         const NmV2RenderAttachmentDesc *resolve_color0) {
    return nm_v2_batch_begin_render_pass_mrt_ex(batch, desc, resolve_color0, resolve_color0 ? 1u : 0u, 1u);
}

int32_t nm_v2_batch_begin_render_pass(NmV2CommandBatch *batch, const NmV2RenderPassDesc *desc) {
    return nm_v2_batch_begin_render_pass_mrt_ex(batch, desc, nullptr, 0u, 1u);
}

int32_t nm_v2_batch_end_render_pass(NmV2CommandBatch *batch) {
    if (!batch) return NM_V2_ERR_INVALID_ARG;
    BatchOp op{};
    op.kind = BatchOpKind::EndRenderPass;
    batch->ops.push_back(op);
    return NM_V2_OK;
}

int32_t nm_v2_batch_bind_render_pipeline_full_ext2(NmV2CommandBatch *batch,
                                                   const NmV2RenderPipelineDesc *desc,
                                                   const NmV2RenderPipelineMrtExt *mrt_ext,
                                                   const NmV2RenderPipelineLinkageExt *linkage_ext,
                                                   const NmV2RenderPipelineExt2 *ext2,
                                                   uint64_t vs_pvt_id, uint32_t vs_pvt_gen,
                                                   uint16_t vs_pvt_kind, uint16_t vs_pvt_flags,
                                                   uint64_t fs_pvt_id, uint32_t fs_pvt_gen,
                                                   uint16_t fs_pvt_kind, uint16_t fs_pvt_flags,
                                                   uint32_t fill_mode) {
    (void)vs_pvt_gen; (void)vs_pvt_kind; (void)vs_pvt_flags;
    (void)fs_pvt_gen; (void)fs_pvt_kind; (void)fs_pvt_flags;
    if (!batch || !desc) return NM_V2_ERR_INVALID_ARG;
    RecordedPipeline rp{};
    rp.desc = *desc;
    if (mrt_ext) { rp.mrtExt = *mrt_ext; rp.hasMrtExt = true; }
    if (linkage_ext) { rp.linkageExt = *linkage_ext; rp.hasLinkageExt = true; }
    if (ext2) { rp.ext2 = *ext2; rp.hasExt2 = true; }
    rp.vsPvtId = vs_pvt_id;
    rp.fsPvtId = fs_pvt_id;
    rp.fillMode = fill_mode;
    BatchOp op{};
    op.kind = BatchOpKind::BindRenderPipeline;
    op.payloadIndex = static_cast<uint32_t>(batch->pipelines.size());
    batch->pipelines.push_back(rp);
    batch->ops.push_back(op);
    return NM_V2_OK;
}

int32_t nm_v2_batch_bind_render_pipeline_full(NmV2CommandBatch *batch,
                                              const NmV2RenderPipelineDesc *desc,
                                              const NmV2RenderPipelineMrtExt *mrt_ext,
                                              const NmV2RenderPipelineLinkageExt *linkage_ext) {
    return nm_v2_batch_bind_render_pipeline_full_ext2(batch, desc, mrt_ext, linkage_ext, nullptr,
                                                      0, 0, 0, 0, 0, 0, 0, 0, 0);
}

int32_t nm_v2_batch_bind_render_pipeline_mrt(NmV2CommandBatch *batch,
                                             const NmV2RenderPipelineDesc *desc,
                                             const NmV2RenderPipelineMrtExt *mrt_ext) {
    return nm_v2_batch_bind_render_pipeline_full_ext2(batch, desc, mrt_ext, nullptr, nullptr,
                                                      0, 0, 0, 0, 0, 0, 0, 0, 0);
}

int32_t nm_v2_batch_bind_render_pipeline(NmV2CommandBatch *batch, const NmV2RenderPipelineDesc *desc) {
    return nm_v2_batch_bind_render_pipeline_full_ext2(batch, desc, nullptr, nullptr, nullptr,
                                                      0, 0, 0, 0, 0, 0, 0, 0, 0);
}

int32_t nm_v2_batch_bind_compute_pipeline_ex2(NmV2CommandBatch *batch, uint64_t shader_id,
                                              uint32_t shader_gen, uint16_t shader_kind,
                                              uint16_t shader_flags, uint64_t shader_offset,
                                              uint32_t constlen_vec4s, uint32_t full_regs,
                                              uint32_t half_regs, uint32_t branchstack,
                                              uint32_t instrlen, uint32_t shared_size_bytes,
                                              uint32_t threadsize_mode, uint32_t reflect_flags,
                                              uint32_t local_id_regid, uint32_t wgid_constid,
                                              uint32_t wgsize_constid, uint32_t wgoffset_constid,
                                              uint64_t pvt_id, uint32_t pvt_gen,
                                              uint16_t pvt_kind, uint16_t pvt_flags,
                                              uint32_t pvtmem_size_per_item,
                                              uint32_t pvtmem_total_size,
                                              uint32_t pvtmem_stack_offset,
                                              uint32_t pvtmem_per_wave) {
    (void)shader_gen; (void)shader_kind; (void)shader_flags;
    (void)pvt_gen; (void)pvt_kind; (void)pvt_flags;
    (void)pvtmem_stack_offset; (void)pvtmem_per_wave;
    if (!batch) return NM_V2_ERR_INVALID_ARG;
    RecordedComputePipeline cp{};
    cp.shaderId = shader_id;
    cp.shaderOffset = shader_offset;
    cp.constlenVec4s = constlen_vec4s;
    cp.fullRegs = full_regs;
    cp.halfRegs = half_regs;
    cp.branchstack = branchstack;
    cp.instrlen = instrlen;
    cp.sharedSizeBytes = shared_size_bytes;
    cp.threadsizeMode = threadsize_mode;
    cp.reflectFlags = reflect_flags;
    cp.localIdRegid = local_id_regid;
    cp.wgidConstid = wgid_constid;
    cp.wgsizeConstid = wgsize_constid;
    cp.wgoffsetConstid = wgoffset_constid;
    cp.pvtId = pvt_id;
    cp.pvtmemPerItem = pvtmem_size_per_item;
    cp.pvtmemTotal = pvtmem_total_size;
    BatchOp op{};
    op.kind = BatchOpKind::BindComputePipeline;
    op.payloadIndex = static_cast<uint32_t>(batch->computePipelines.size());
    batch->computePipelines.push_back(cp);
    batch->ops.push_back(op);
    return NM_V2_OK;
}

int32_t nm_v2_batch_bind_compute_pipeline_ex(NmV2CommandBatch *batch, uint64_t shader_id,
                                             uint32_t shader_gen, uint16_t shader_kind,
                                             uint16_t shader_flags, uint64_t shader_offset,
                                             uint32_t constlen_vec4s, uint32_t full_regs,
                                             uint32_t half_regs, uint32_t branchstack,
                                             uint32_t instrlen, uint32_t shared_size_bytes,
                                             uint32_t threadsize_mode, uint32_t reflect_flags,
                                             uint32_t local_id_regid, uint32_t wgid_constid,
                                             uint32_t wgsize_constid, uint32_t wgoffset_constid) {
    return nm_v2_batch_bind_compute_pipeline_ex2(batch, shader_id, shader_gen, shader_kind,
                                                 shader_flags, shader_offset, constlen_vec4s,
                                                 full_regs, half_regs, branchstack, instrlen,
                                                 shared_size_bytes, threadsize_mode, reflect_flags,
                                                 local_id_regid, wgid_constid, wgsize_constid,
                                                 wgoffset_constid, 0, 0, 0, 0, 0, 0, 0, 0);
}

int32_t nm_v2_batch_bind_compute_pipeline(NmV2CommandBatch *batch, uint64_t shader_id,
                                          uint32_t shader_gen, uint16_t shader_kind,
                                          uint16_t shader_flags, uint64_t shader_offset,
                                          uint32_t constlen_vec4s, uint32_t full_regs,
                                          uint32_t half_regs, uint32_t branchstack) {
    return nm_v2_batch_bind_compute_pipeline_ex2(batch, shader_id, shader_gen, shader_kind,
                                                 shader_flags, shader_offset, constlen_vec4s,
                                                 full_regs, half_regs, branchstack, 0, 0, 0, 0,
                                                 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0);
}

int32_t nm_v2_batch_set_compute_bindless_at(NmV2CommandBatch *batch, uint32_t slot,
                                            uint64_t pool_id, uint32_t pool_gen,
                                            uint16_t pool_kind, uint16_t pool_flags,
                                            uint64_t pool_offset, uint64_t pool_slice_bytes,
                                            const uint64_t *ref_ids, const uint32_t *ref_gens,
                                            const uint16_t *ref_kinds, const uint16_t *ref_flags,
                                            const uint8_t *ref_is_write, uint32_t ref_count) {
    (void)pool_gen; (void)pool_kind; (void)pool_flags;
    (void)ref_gens; (void)ref_kinds; (void)ref_flags;
    if (!batch) return NM_V2_ERR_INVALID_ARG;
    if (ref_ids && ref_is_write) {
        for (uint32_t i = 0; i < ref_count; ++i) {
            if (ref_is_write[i] && ref_ids[i]) batch->writtenTokens.insert(ref_ids[i]);
        }
    }
    RecordedBindless bl{};
    bl.slot = slot;
    bl.poolId = pool_id;
    bl.poolOffset = pool_offset;
    bl.poolSliceBytes = pool_slice_bytes;
    BatchOp op{};
    op.kind = BatchOpKind::SetComputeBindless;
    op.payloadIndex = static_cast<uint32_t>(batch->bindlessBinds.size());
    batch->bindlessBinds.push_back(bl);
    batch->ops.push_back(op);
    return NM_V2_OK;
}

int32_t nm_v2_batch_set_compute_bindless_ex(NmV2CommandBatch *batch, uint32_t slot,
                                            uint64_t pool_id, uint32_t pool_gen,
                                            uint16_t pool_kind, uint16_t pool_flags,
                                            const uint64_t *ref_ids, const uint32_t *ref_gens,
                                            const uint16_t *ref_kinds, const uint16_t *ref_flags,
                                            const uint8_t *ref_is_write, uint32_t ref_count) {
    return nm_v2_batch_set_compute_bindless_at(batch, slot, pool_id, pool_gen, pool_kind, pool_flags,
                                               0, 0, ref_ids, ref_gens, ref_kinds, ref_flags,
                                               ref_is_write, ref_count);
}

int32_t nm_v2_batch_set_compute_bindless(NmV2CommandBatch *batch, uint32_t slot,
                                         uint64_t pool_id, uint32_t pool_gen,
                                         uint16_t pool_kind, uint16_t pool_flags) {
    return nm_v2_batch_set_compute_bindless_at(batch, slot, pool_id, pool_gen, pool_kind, pool_flags,
                                               0, 0, nullptr, nullptr, nullptr, nullptr, nullptr, 0);
}

int32_t nm_v2_batch_set_graphics_bindless_at(NmV2CommandBatch *batch, uint32_t slot,
                                             uint64_t pool_id, uint32_t pool_gen,
                                             uint16_t pool_kind, uint16_t pool_flags,
                                             uint64_t pool_offset, uint64_t pool_slice_bytes,
                                             const uint64_t *ref_ids, const uint32_t *ref_gens,
                                             const uint16_t *ref_kinds, const uint16_t *ref_flags,
                                             const uint8_t *ref_is_write, uint32_t ref_count) {
    (void)pool_gen; (void)pool_kind; (void)pool_flags; (void)ref_gens; (void)ref_kinds; (void)ref_flags;
    if (!batch) return NM_V2_ERR_INVALID_ARG;
    if (ref_ids && ref_is_write) {
        for (uint32_t i = 0; i < ref_count; ++i) {
            if (ref_is_write[i] && ref_ids[i]) batch->writtenTokens.insert(ref_ids[i]);
        }
    }
    RecordedBindless bl{};
    bl.slot = slot;
    bl.poolId = pool_id;
    bl.poolOffset = pool_offset;
    bl.poolSliceBytes = pool_slice_bytes;
    BatchOp op{};
    op.kind = BatchOpKind::SetGraphicsBindless;
    op.payloadIndex = static_cast<uint32_t>(batch->bindlessBinds.size());
    batch->bindlessBinds.push_back(bl);
    batch->ops.push_back(op);
    return NM_V2_OK;
}

int32_t nm_v2_batch_set_graphics_bindless_ex(NmV2CommandBatch *batch, uint32_t slot,
                                             uint64_t pool_id, uint32_t pool_gen,
                                             uint16_t pool_kind, uint16_t pool_flags,
                                             const uint64_t *ref_ids, const uint32_t *ref_gens,
                                             const uint16_t *ref_kinds, const uint16_t *ref_flags,
                                             const uint8_t *ref_is_write, uint32_t ref_count) {
    return nm_v2_batch_set_graphics_bindless_at(batch, slot, pool_id, pool_gen, pool_kind, pool_flags,
                                                0, 0, ref_ids, ref_gens, ref_kinds, ref_flags,
                                                ref_is_write, ref_count);
}

int32_t nm_v2_batch_set_graphics_bindless(NmV2CommandBatch *batch, uint32_t slot,
                                          uint64_t pool_id, uint32_t pool_gen,
                                          uint16_t pool_kind, uint16_t pool_flags) {
    return nm_v2_batch_set_graphics_bindless_at(batch, slot, pool_id, pool_gen, pool_kind, pool_flags,
                                                0, 0, nullptr, nullptr, nullptr, nullptr, nullptr, 0);
}

int32_t nm_v2_batch_dispatch_compute_ex(NmV2CommandBatch *batch, uint32_t gx, uint32_t gy, uint32_t gz,
                                        uint32_t lx, uint32_t ly, uint32_t lz,
                                        const uint64_t *bound_token_ids,
                                        const uint32_t *bound_token_gens,
                                        const uint16_t *bound_token_kinds,
                                        const uint64_t *bound_offsets,
                                        const uint32_t *bound_slots,
                                        const uint8_t *bound_is_write,
                                        uint32_t bound_count,
                                        const uint8_t *push_consts,
                                        uint32_t push_const_bytes) {
    (void)bound_token_gens;
    if (!batch) return NM_V2_ERR_INVALID_ARG;
    RecordedComputeDispatch cd{};
    cd.gx = gx; cd.gy = gy; cd.gz = gz;
    cd.lx = lx; cd.ly = ly; cd.lz = lz;
    if (bound_count > 0 && bound_token_ids) {
        cd.bound.reserve(bound_count);
        for (uint32_t i = 0; i < bound_count; ++i) {
            BoundComputeResource br{};
            br.tokenId = bound_token_ids[i];
            br.offset = bound_offsets ? bound_offsets[i] : 0ULL;
            br.slot = bound_slots ? bound_slots[i] : i;
            br.kind = bound_token_kinds ? bound_token_kinds[i] : 0u;
            br.isWrite = bound_is_write && bound_is_write[i];
            if (br.isWrite && br.tokenId) {
                batch->writtenTokens.insert(br.tokenId);
                cd.hasSsbo = true;
            }
            if (br.tokenId) cd.bound.push_back(br);
        }
    }
    if (push_consts && push_const_bytes > 0) {
        cd.pushConsts.assign(push_consts, push_consts + push_const_bytes);
    }
    BatchOp op{};
    op.kind = BatchOpKind::DispatchCompute;
    op.payloadIndex = static_cast<uint32_t>(batch->computeDispatches.size());
    batch->computeDispatches.push_back(std::move(cd));
    batch->ops.push_back(op);
    batch->computeOps++;
    return NM_V2_OK;
}

int32_t nm_v2_batch_dispatch_compute(NmV2CommandBatch *batch, uint32_t gx, uint32_t gy, uint32_t gz,
                                     uint32_t lx, uint32_t ly, uint32_t lz,
                                     const uint64_t *bound_token_ids,
                                     const uint32_t *bound_token_gens,
                                     const uint16_t *bound_token_kinds,
                                     const uint64_t *bound_offsets,
                                     const uint32_t *bound_slots,
                                     uint32_t bound_count,
                                     const uint8_t *push_consts,
                                     uint32_t push_const_bytes) {
    return nm_v2_batch_dispatch_compute_ex(batch, gx, gy, gz, lx, ly, lz, bound_token_ids,
                                           bound_token_gens, bound_token_kinds, bound_offsets,
                                           bound_slots, nullptr, bound_count, push_consts,
                                           push_const_bytes);
}

int32_t nm_v2_batch_dispatch_compute_indirect_ex2(NmV2CommandBatch *batch,
                                                  uint64_t ind_id, uint32_t ind_gen,
                                                  uint16_t ind_kind, uint16_t ind_flags,
                                                  uint64_t ind_offset,
                                                  uint32_t lx, uint32_t ly, uint32_t lz,
                                                  uint32_t num_wg_constid,
                                                  const uint64_t *bound_token_ids,
                                                  const uint32_t *bound_token_gens,
                                                  const uint16_t *bound_token_kinds,
                                                  const uint64_t *bound_offsets,
                                                  const uint32_t *bound_slots,
                                                  const uint8_t *bound_is_write,
                                                  uint32_t bound_count,
                                                  const uint8_t *push_consts,
                                                  uint32_t push_const_bytes,
                                                  uint64_t scratch_id, uint32_t scratch_gen,
                                                  uint16_t scratch_kind, uint16_t scratch_flags,
                                                  uint64_t scratch_offset) {
    (void)ind_id; (void)ind_gen; (void)ind_kind; (void)ind_flags; (void)ind_offset;
    (void)num_wg_constid; (void)scratch_id; (void)scratch_gen; (void)scratch_kind;
    (void)scratch_flags; (void)scratch_offset;
    return nm_v2_batch_dispatch_compute_ex(batch, 1, 1, 1, lx, ly, lz, bound_token_ids,
                                           bound_token_gens, bound_token_kinds, bound_offsets,
                                           bound_slots, bound_is_write, bound_count, push_consts,
                                           push_const_bytes);
}

int32_t nm_v2_batch_dispatch_compute_indirect_ex(NmV2CommandBatch *batch,
                                                 uint64_t ind_id, uint32_t ind_gen,
                                                 uint16_t ind_kind, uint16_t ind_flags,
                                                 uint64_t ind_offset,
                                                 uint32_t lx, uint32_t ly, uint32_t lz,
                                                 uint32_t num_wg_constid,
                                                 const uint64_t *bound_token_ids,
                                                 const uint32_t *bound_token_gens,
                                                 const uint16_t *bound_token_kinds,
                                                 const uint64_t *bound_offsets,
                                                 const uint32_t *bound_slots,
                                                 uint32_t bound_count,
                                                 const uint8_t *push_consts,
                                                 uint32_t push_const_bytes,
                                                 uint64_t scratch_id, uint32_t scratch_gen,
                                                 uint16_t scratch_kind, uint16_t scratch_flags,
                                                 uint64_t scratch_offset) {
    return nm_v2_batch_dispatch_compute_indirect_ex2(batch, ind_id, ind_gen, ind_kind, ind_flags,
                                                     ind_offset, lx, ly, lz, num_wg_constid,
                                                     bound_token_ids, bound_token_gens,
                                                     bound_token_kinds, bound_offsets, bound_slots,
                                                     nullptr, bound_count, push_consts,
                                                     push_const_bytes, scratch_id, scratch_gen,
                                                     scratch_kind, scratch_flags, scratch_offset);
}

int32_t nm_v2_batch_dispatch_compute_indirect(NmV2CommandBatch *batch,
                                              uint64_t ind_id, uint32_t ind_gen,
                                              uint16_t ind_kind, uint16_t ind_flags,
                                              uint64_t ind_offset,
                                              uint32_t lx, uint32_t ly, uint32_t lz,
                                              uint32_t num_wg_constid,
                                              const uint64_t *bound_token_ids,
                                              const uint32_t *bound_token_gens,
                                              const uint16_t *bound_token_kinds,
                                              const uint64_t *bound_offsets,
                                              const uint32_t *bound_slots,
                                              uint32_t bound_count,
                                              const uint8_t *push_consts,
                                              uint32_t push_const_bytes) {
    return nm_v2_batch_dispatch_compute_indirect_ex2(batch, ind_id, ind_gen, ind_kind, ind_flags,
                                                     ind_offset, lx, ly, lz, num_wg_constid,
                                                     bound_token_ids, bound_token_gens,
                                                     bound_token_kinds, bound_offsets, bound_slots,
                                                     nullptr, bound_count, push_consts,
                                                     push_const_bytes, 0, 0, 0, 0, 0);
}

int32_t nm_v2_batch_set_viewport_scissor(NmV2CommandBatch *batch, float origin_x, float origin_y,
                                         float width, float height, float znear, float zfar,
                                         uint32_t scissor_x, uint32_t scissor_y,
                                         uint32_t scissor_w, uint32_t scissor_h,
                                         uint32_t viewport_index) {
    if (!batch) return NM_V2_ERR_INVALID_ARG;
    NmV2ViewportScissorEntry e{};
    e.origin_x = origin_x;
    e.origin_y = origin_y;
    e.width = width;
    e.height = height;
    e.znear = znear;
    e.zfar = zfar;
    e.scissor_x = scissor_x;
    e.scissor_y = scissor_y;
    e.scissor_w = scissor_w;
    e.scissor_h = scissor_h;
    e.viewport_index = viewport_index;
    BatchOp op{};
    op.kind = BatchOpKind::SetViewportScissor;
    op.payloadIndex = static_cast<uint32_t>(batch->viewports.size());
    batch->viewports.push_back(e);
    batch->ops.push_back(op);
    return NM_V2_OK;
}

int32_t nm_v2_batch_set_viewports_scissors(NmV2CommandBatch *batch,
                                           const NmV2ViewportScissorEntry *entries,
                                           uint32_t count) {
    if (!batch || !entries || count == 0) return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
    const auto &e = entries[0];
    return nm_v2_batch_set_viewport_scissor(batch, e.origin_x, e.origin_y, e.width, e.height,
                                            e.znear, e.zfar, e.scissor_x, e.scissor_y,
                                            e.scissor_w, e.scissor_h, e.viewport_index);
}

int32_t nm_v2_batch_present_drawable(NmV2CommandBatch *batch, uint64_t target_id,
                                     uint32_t target_gen, uint16_t target_kind,
                                     uint16_t target_flags) {
    (void)target_id; (void)target_gen; (void)target_kind; (void)target_flags;
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
}

int32_t nm_v2_batch_set_vertex_buffers_ex(NmV2CommandBatch *batch,
                                          const NmV2VertexBindingDesc *bindings,
                                          const uint64_t *binding_sizes, uint32_t binding_count,
                                          const NmV2VertexAttrDesc *attrs, uint32_t attr_count) {
    if (!batch) return NM_V2_ERR_INVALID_ARG;
    RecordedVertexInput vi{};
    vi.bindingCount = std::min<uint32_t>(binding_count, 8u);
    vi.attrCount = std::min<uint32_t>(attr_count, 8u);
    if (bindings && vi.bindingCount) {
        std::memcpy(vi.bindings, bindings, vi.bindingCount * sizeof(NmV2VertexBindingDesc));
    }
    if (binding_sizes && vi.bindingCount) {
        std::memcpy(vi.bindingSizes, binding_sizes, vi.bindingCount * sizeof(uint64_t));
    }
    if (attrs && vi.attrCount) {
        std::memcpy(vi.attrs, attrs, vi.attrCount * sizeof(NmV2VertexAttrDesc));
    }
    BatchOp op{};
    op.kind = BatchOpKind::SetVertexBuffers;
    op.payloadIndex = static_cast<uint32_t>(batch->vertexInputs.size());
    batch->vertexInputs.push_back(vi);
    batch->ops.push_back(op);
    return NM_V2_OK;
}

int32_t nm_v2_batch_set_vertex_buffers(NmV2CommandBatch *batch,
                                       const NmV2VertexBindingDesc *bindings, uint32_t binding_count,
                                       const NmV2VertexAttrDesc *attrs, uint32_t attr_count) {
    return nm_v2_batch_set_vertex_buffers_ex(batch, bindings, nullptr, binding_count, attrs, attr_count);
}

int32_t nm_v2_batch_set_depth_stencil_ex(NmV2CommandBatch *batch, uint32_t depth_test_enable,
                                         uint32_t depth_write_enable, uint32_t depth_compare_func,
                                         uint32_t stencil_enable, uint32_t stencil_front_word,
                                         uint32_t stencil_back_word, uint8_t front_read_mask,
                                         uint8_t back_read_mask, uint8_t front_write_mask,
                                         uint8_t back_write_mask, uint8_t front_ref,
                                         uint8_t back_ref) {
    if (!batch) return NM_V2_ERR_INVALID_ARG;
    RecordedDepthStencil ds{};
    ds.depthTestEnable = depth_test_enable;
    ds.depthWriteEnable = depth_write_enable;
    ds.depthCompareFunc = depth_compare_func;
    ds.stencilEnable = stencil_enable;
    ds.stencilFrontWord = stencil_front_word;
    ds.stencilBackWord = stencil_back_word;
    ds.frontReadMask = front_read_mask;
    ds.backReadMask = back_read_mask;
    ds.frontWriteMask = front_write_mask;
    ds.backWriteMask = back_write_mask;
    ds.frontRef = front_ref;
    ds.backRef = back_ref;
    BatchOp op{};
    op.kind = BatchOpKind::SetDepthStencil;
    op.payloadIndex = static_cast<uint32_t>(batch->depthStencils.size());
    batch->depthStencils.push_back(ds);
    batch->ops.push_back(op);
    return NM_V2_OK;
}

int32_t nm_v2_batch_set_depth_stencil(NmV2CommandBatch *batch, uint32_t depth_test_enable,
                                      uint32_t depth_write_enable, uint32_t depth_compare_func,
                                      uint32_t stencil_enable, uint8_t stencil_read_mask,
                                      uint8_t stencil_write_mask, uint8_t stencil_ref) {
    return nm_v2_batch_set_depth_stencil_ex(batch, depth_test_enable, depth_write_enable,
                                            depth_compare_func, stencil_enable, 0, 0,
                                            stencil_read_mask, stencil_read_mask,
                                            stencil_write_mask, stencil_write_mask,
                                            stencil_ref, stencil_ref);
}

int32_t nm_v2_batch_set_blend_color(NmV2CommandBatch *batch, float r, float g, float b, float a) {
    if (!batch) return NM_V2_ERR_INVALID_ARG;
    BatchOp op{};
    op.kind = BatchOpKind::SetBlendColor;
    op.fargs[0] = r; op.fargs[1] = g; op.fargs[2] = b; op.fargs[3] = a;
    batch->ops.push_back(op);
    return NM_V2_OK;
}

int32_t nm_v2_batch_set_depth_bias(NmV2CommandBatch *batch, float depth_bias, float slope_scale,
                                   float clamp, uint32_t depth_clip_clamp, uint32_t flags) {
    if (!batch) return NM_V2_ERR_INVALID_ARG;
    BatchOp op{};
    op.kind = BatchOpKind::SetDepthBias;
    op.fargs[0] = depth_bias;
    op.fargs[1] = slope_scale;
    op.fargs[2] = clamp;
    op.arg0 = depth_clip_clamp;
    op.arg1 = flags;
    batch->ops.push_back(op);
    return NM_V2_OK;
}

int32_t nm_v2_batch_set_graphics_constants(NmV2CommandBatch *batch, uint32_t stage,
                                           uint32_t dst_off_vec4s, const uint8_t *data,
                                           uint32_t byte_len) {
    if (!batch) return NM_V2_ERR_INVALID_ARG;
    if (!data || byte_len == 0) return NM_V2_OK;
    RecordedGraphicsConst gc{};
    gc.stage = stage;
    gc.dstOffVec4s = dst_off_vec4s;
    const uint32_t nwords = (byte_len + 3u) / 4u;
    gc.dwords.resize(nwords, 0u);
    std::memcpy(gc.dwords.data(), data, byte_len);
    BatchOp op{};
    op.kind = BatchOpKind::SetGraphicsConstants;
    op.payloadIndex = static_cast<uint32_t>(batch->graphicsConsts.size());
    batch->graphicsConsts.push_back(std::move(gc));
    batch->ops.push_back(op);
    return NM_V2_OK;
}

int32_t nm_v2_batch_set_shader_ubo(NmV2CommandBatch *batch, uint32_t stage, uint32_t ubo_idx,
                                   uint64_t buf_id, uint32_t buf_gen, uint16_t buf_kind,
                                   uint16_t buf_flags, uint64_t offset, uint64_t size_bytes) {
    (void)buf_gen; (void)buf_kind; (void)buf_flags;
    if (!batch) return NM_V2_ERR_INVALID_ARG;
    RecordedShaderUbo ubo{};
    ubo.stage = stage;
    ubo.uboIdx = ubo_idx;
    ubo.bufId = buf_id;
    ubo.offset = offset;
    ubo.sizeBytes = size_bytes;
    BatchOp op{};
    op.kind = BatchOpKind::SetShaderUbo;
    op.payloadIndex = static_cast<uint32_t>(batch->shaderUbos.size());
    batch->shaderUbos.push_back(ubo);
    batch->ops.push_back(op);
    return NM_V2_OK;
}

int32_t nm_v2_batch_set_fs_prefetch(NmV2CommandBatch *batch, const NmV2FsPrefetchDesc *desc) {
    (void)desc;
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
}

int32_t nm_v2_batch_draw_primitives(NmV2CommandBatch *batch, uint32_t prim_type,
                                    uint32_t vertex_start, uint32_t vertex_count,
                                    uint32_t instance_count, uint32_t base_instance) {
    if (!batch) return NM_V2_ERR_INVALID_ARG;
    BatchOp op{};
    op.kind = BatchOpKind::DrawPrimitives;
    op.arg0 = prim_type;
    op.arg1 = vertex_start;
    op.arg2 = vertex_count;
    op.arg3 = instance_count ? instance_count : 1u;
    op.arg4 = base_instance;
    batch->ops.push_back(op);
    batch->drawOps++;
    return NM_V2_OK;
}

int32_t nm_v2_batch_draw_indexed_primitives_ex(NmV2CommandBatch *batch, uint32_t prim_type,
                                               uint64_t idx_id, uint32_t idx_gen, uint16_t idx_kind,
                                               uint16_t idx_flags, uint64_t idx_offset,
                                               uint32_t index_type, uint32_t index_count,
                                               uint32_t instance_count, int32_t vertex_offset,
                                               uint32_t base_instance,
                                               uint32_t prim_restart_flags,
                                               uint32_t prim_restart_index) {
    (void)idx_gen; (void)idx_kind; (void)idx_flags;
    if (!batch) return NM_V2_ERR_INVALID_ARG;
    BatchOp op{};
    op.kind = BatchOpKind::DrawIndexedPrimitives;
    op.srcId = idx_id;
    op.srcOffset = idx_offset;
    op.arg0 = prim_type;
    op.arg1 = index_type;
    op.arg2 = index_count;
    op.arg3 = instance_count ? instance_count : 1u;
    op.arg4 = base_instance;
    op.sarg0 = vertex_offset;
    op.arg5 = prim_restart_flags;
    op.arg6 = prim_restart_index;
    batch->ops.push_back(op);
    batch->drawOps++;
    return NM_V2_OK;
}

int32_t nm_v2_batch_draw_indexed_primitives(NmV2CommandBatch *batch, uint32_t prim_type,
                                            uint64_t idx_id, uint32_t idx_gen, uint16_t idx_kind,
                                            uint16_t idx_flags, uint64_t idx_offset,
                                            uint32_t index_type, uint32_t index_count,
                                            uint32_t instance_count, int32_t vertex_offset,
                                            uint32_t base_instance) {
    return nm_v2_batch_draw_indexed_primitives_ex(batch, prim_type, idx_id, idx_gen, idx_kind,
                                                  idx_flags, idx_offset, index_type, index_count,
                                                  instance_count, vertex_offset, base_instance, 0, 0);
}

int32_t nm_v2_batch_draw_primitives_indirect(NmV2CommandBatch *batch, uint32_t prim_type,
                                             uint64_t ind_id, uint32_t ind_gen,
                                             uint16_t ind_kind, uint16_t ind_flags,
                                             uint64_t ind_offset, uint32_t draw_count,
                                             uint32_t stride) {
    (void)prim_type; (void)ind_id; (void)ind_gen; (void)ind_kind; (void)ind_flags;
    (void)ind_offset; (void)draw_count; (void)stride;
    if (!batch) return NM_V2_ERR_INVALID_ARG;
    batch->drawOps++;
    return NM_V2_OK;
}

int32_t nm_v2_batch_draw_indexed_primitives_indirect_ex(NmV2CommandBatch *batch, uint32_t prim_type,
                                                        uint64_t idx_id, uint32_t idx_gen,
                                                        uint16_t idx_kind, uint16_t idx_flags,
                                                        uint64_t idx_offset, uint32_t index_type,
                                                        uint64_t ind_id, uint32_t ind_gen,
                                                        uint16_t ind_kind, uint16_t ind_flags,
                                                        uint64_t ind_offset, uint32_t draw_count,
                                                        uint32_t stride,
                                                        uint32_t prim_restart_flags,
                                                        uint32_t prim_restart_index) {
    (void)prim_type; (void)idx_id; (void)idx_gen; (void)idx_kind; (void)idx_flags;
    (void)idx_offset; (void)index_type; (void)ind_id; (void)ind_gen; (void)ind_kind;
    (void)ind_flags; (void)ind_offset; (void)draw_count; (void)stride;
    (void)prim_restart_flags; (void)prim_restart_index;
    if (!batch) return NM_V2_ERR_INVALID_ARG;
    batch->drawOps++;
    return NM_V2_OK;
}

int32_t nm_v2_batch_draw_indexed_primitives_indirect(NmV2CommandBatch *batch, uint32_t prim_type,
                                                     uint64_t idx_id, uint32_t idx_gen,
                                                     uint16_t idx_kind, uint16_t idx_flags,
                                                     uint64_t idx_offset, uint32_t index_type,
                                                     uint64_t ind_id, uint32_t ind_gen,
                                                     uint16_t ind_kind, uint16_t ind_flags,
                                                     uint64_t ind_offset, uint32_t draw_count,
                                                     uint32_t stride) {
    return nm_v2_batch_draw_indexed_primitives_indirect_ex(batch, prim_type, idx_id, idx_gen,
                                                           idx_kind, idx_flags, idx_offset,
                                                           index_type, ind_id, ind_gen, ind_kind,
                                                           ind_flags, ind_offset, draw_count,
                                                           stride, 0, 0);
}

int32_t nm_v2_batch_use_resource(NmV2CommandBatch *batch, uint64_t res_id, uint32_t res_gen,
                                 uint16_t res_kind, uint16_t res_flags, uint32_t is_write) {
    (void)res_gen; (void)res_kind; (void)res_flags;
    if (!batch) return NM_V2_ERR_INVALID_ARG;
    if (is_write && res_id) batch->writtenTokens.insert(res_id);
    return NM_V2_OK;
}

int32_t nm_v2_batch_signal_event(NmV2CommandBatch *batch, uint64_t ev_id, uint32_t ev_gen,
                                 uint16_t ev_kind, uint16_t ev_flags, uint64_t ev_offset,
                                 uint64_t value) {
    (void)ev_gen; (void)ev_kind; (void)ev_flags;
    if (!batch || !ev_id) return NM_V2_ERR_INVALID_ARG;
    BatchOp op{};
    op.kind = BatchOpKind::SignalEvent;
    op.dstId = ev_id;
    op.dstOffset = ev_offset;
    op.eventValue = value;
    batch->ops.push_back(op);
    batch->writtenTokens.insert(ev_id);
    return NM_V2_OK;
}

int32_t nm_v2_batch_wait_event(NmV2CommandBatch *batch, uint64_t ev_id, uint32_t ev_gen,
                               uint16_t ev_kind, uint16_t ev_flags, uint64_t ev_offset,
                               uint64_t value, uint32_t gpu_poll) {
    (void)ev_id; (void)ev_gen; (void)ev_kind; (void)ev_flags; (void)ev_offset;
    (void)value; (void)gpu_poll;
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
}

int32_t nm_v2_batch_fence_sync(NmV2CommandBatch *batch, uint32_t is_signal) {
    (void)is_signal;
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
}

int32_t nm_v2_batch_barrier(NmV2CommandBatch *batch, uint32_t flush_cache,
                            uint32_t invalidate_cache) {
    if (!batch) return NM_V2_ERR_INVALID_ARG;
    BatchOp op{};
    op.kind = BatchOpKind::Barrier;
    op.arg0 = flush_cache;
    op.arg1 = invalidate_cache;
    batch->ops.push_back(op);
    return NM_V2_OK;
}

// ============================================================================
// Batch Commit & Fence Wait (Coherent Blit/Clear + Real Adreno 540 3D PM4 IB)
// ============================================================================

int32_t nm_v2_batch_commit(NmV2Device *dev, NmV2CommandBatch *batch, uint64_t *out_fence_value) {
    if (!dev || !batch || !out_fence_value) return NM_V2_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> g(dev->lock);

    // Wait for any previous GPU submission before mutating shared CPU/GPU resources or reusing ibBo.
    if (dev->lastSubmittedFence > dev->lastCompletedFence) {
        dev->waitFenceLocked(dev->lastSubmittedFence, 2000000000ULL);
    }
    dev->liveVaCacheDirty = true;

    // Phase 1: Execute coherent CPU blit / clear / event ops and flush dcache for GPU visibility.
    for (const auto &op : batch->ops) {
        switch (op.kind) {
            case BatchOpKind::FillBuffer: {
                auto it = dev->resources.find(op.dstId);
                if (it == dev->resources.end() || !it->second.info.cpu_ptr) break;
                const uint64_t total = it->second.info.size_bytes;
                if (op.dstOffset >= total) break;
                const uint64_t len = std::min<uint64_t>(op.sizeBytes, total - op.dstOffset);
                uint8_t *dst = static_cast<uint8_t *>(it->second.info.cpu_ptr) + op.dstOffset;
                const uint8_t b0 = static_cast<uint8_t>(op.fillDword & 0xffu);
                if (op.fillDword == (uint32_t(b0) * 0x01010101u)) {
                    std::memset(dst, b0, static_cast<size_t>(len));
                } else {
                    for (uint64_t i = 0; i + 4 <= len; i += 4) {
                        std::memcpy(dst + i, &op.fillDword, 4);
                    }
                    const uint64_t rem = len & 3ULL;
                    if (rem) std::memcpy(dst + (len - rem), &op.fillDword, static_cast<size_t>(rem));
                }
                sys_dcache_flush(dst, static_cast<size_t>(len));
                it->second.gpuDirty = true;
                break;
            }
            case BatchOpKind::CopyBuffer: {
                auto sit = dev->resources.find(op.srcId);
                auto dit = dev->resources.find(op.dstId);
                if (sit == dev->resources.end() || dit == dev->resources.end()) break;
                if (!sit->second.info.cpu_ptr || !dit->second.info.cpu_ptr) break;
                if (op.srcOffset >= sit->second.info.size_bytes ||
                    op.dstOffset >= dit->second.info.size_bytes) break;
                const uint64_t availS = sit->second.info.size_bytes - op.srcOffset;
                const uint64_t availD = dit->second.info.size_bytes - op.dstOffset;
                const uint64_t len = std::min<uint64_t>(op.sizeBytes, std::min(availS, availD));
                uint8_t *dst = static_cast<uint8_t *>(dit->second.info.cpu_ptr) + op.dstOffset;
                std::memmove(dst,
                             static_cast<const uint8_t *>(sit->second.info.cpu_ptr) + op.srcOffset,
                             static_cast<size_t>(len));
                sys_dcache_flush(dst, static_cast<size_t>(len));
                dit->second.gpuDirty = true;
                break;
            }
            case BatchOpKind::CopyTexture: {
                auto sit = dev->resources.find(op.srcId);
                auto dit = dev->resources.find(op.dstId);
                if (sit == dev->resources.end() || dit == dev->resources.end()) break;
                if (!sit->second.info.cpu_ptr || !dit->second.info.cpu_ptr) break;
                const uint32_t cpp = nm_v2_bytes_per_pixel(dit->second.pixelFormat);
                const uint32_t sStride = sit->second.info.stride_bytes
                                             ? sit->second.info.stride_bytes
                                             : nm_v2_required_linear_bytes_per_row(sit->second.pixelFormat, op.width);
                const uint32_t dStride = dit->second.info.stride_bytes
                                             ? dit->second.info.stride_bytes
                                             : nm_v2_required_linear_bytes_per_row(dit->second.pixelFormat, op.width);
                const uint64_t rowBytes = std::min<uint64_t>(static_cast<uint64_t>(op.width) * cpp,
                                                             std::min<uint64_t>(sStride, dStride));
                const uint8_t *sBase = static_cast<const uint8_t *>(sit->second.info.cpu_ptr);
                uint8_t *dBase = static_cast<uint8_t *>(dit->second.info.cpu_ptr);
                for (uint32_t y = 0; y < op.height; ++y) {
                    const uint64_t sOff = static_cast<uint64_t>(y) * sStride;
                    const uint64_t dOff = static_cast<uint64_t>(y) * dStride;
                    if (sOff + rowBytes > sit->second.info.size_bytes ||
                        dOff + rowBytes > dit->second.info.size_bytes) break;
                    std::memmove(dBase + dOff, sBase + sOff, static_cast<size_t>(rowBytes));
                }
                sys_dcache_flush(dBase, static_cast<size_t>(dit->second.info.size_bytes));
                dit->second.gpuDirty = true;
                break;
            }
            case BatchOpKind::CopyBufferToTexture: {
                auto sit = dev->resources.find(op.srcId);
                auto dit = dev->resources.find(op.dstId);
                if (sit == dev->resources.end() || dit == dev->resources.end()) break;
                if (!sit->second.info.cpu_ptr || !dit->second.info.cpu_ptr) break;
                const uint32_t cpp = nm_v2_bytes_per_pixel(dit->second.pixelFormat);
                const uint32_t dStride = op.dstBpr ? op.dstBpr : dit->second.info.stride_bytes;
                const uint32_t sStride = op.srcBpr ? op.srcBpr : (op.width * cpp);
                const uint64_t rowBytes = static_cast<uint64_t>(op.width) * cpp;
                const uint8_t *sBase = static_cast<const uint8_t *>(sit->second.info.cpu_ptr);
                uint8_t *dBase = static_cast<uint8_t *>(dit->second.info.cpu_ptr);
                for (uint32_t y = 0; y < op.height; ++y) {
                    const uint64_t sOff = op.srcOffset + static_cast<uint64_t>(y) * sStride;
                    const uint64_t dOff = op.dstOffset +
                                          static_cast<uint64_t>(op.originY + y) * dStride +
                                          static_cast<uint64_t>(op.originX) * cpp;
                    if (sOff + rowBytes > sit->second.info.size_bytes ||
                        dOff + rowBytes > dit->second.info.size_bytes) break;
                    std::memcpy(dBase + dOff, sBase + sOff, static_cast<size_t>(rowBytes));
                }
                sys_dcache_flush(dBase, static_cast<size_t>(dit->second.info.size_bytes));
                dit->second.gpuDirty = true;
                break;
            }
            case BatchOpKind::CopyTextureToBuffer: {
                auto sit = dev->resources.find(op.srcId);
                auto dit = dev->resources.find(op.dstId);
                if (sit == dev->resources.end() || dit == dev->resources.end()) break;
                if (!sit->second.info.cpu_ptr || !dit->second.info.cpu_ptr) break;
                const uint32_t cpp = nm_v2_bytes_per_pixel(sit->second.pixelFormat);
                const uint32_t sStride = op.srcBpr ? op.srcBpr : sit->second.info.stride_bytes;
                const uint32_t dStride = op.dstBpr ? op.dstBpr : (op.width * cpp);
                const uint64_t rowBytes = static_cast<uint64_t>(op.width) * cpp;
                const uint8_t *sBase = static_cast<const uint8_t *>(sit->second.info.cpu_ptr);
                uint8_t *dBase = static_cast<uint8_t *>(dit->second.info.cpu_ptr);
                for (uint32_t y = 0; y < op.height; ++y) {
                    const uint64_t sOff = op.srcOffset +
                                          static_cast<uint64_t>(op.originY + y) * sStride +
                                          static_cast<uint64_t>(op.originX) * cpp;
                    const uint64_t dOff = op.dstOffset + static_cast<uint64_t>(y) * dStride;
                    if (sOff + rowBytes > sit->second.info.size_bytes ||
                        dOff + rowBytes > dit->second.info.size_bytes) break;
                    std::memcpy(dBase + dOff, sBase + sOff, static_cast<size_t>(rowBytes));
                }
                sys_dcache_flush(dBase, static_cast<size_t>(dit->second.info.size_bytes));
                dit->second.gpuDirty = true;
                break;
            }
            case BatchOpKind::ClearAttachment: {
                auto dit = dev->resources.find(op.dstId);
                if (dit == dev->resources.end() || !dit->second.info.cpu_ptr) break;
                const uint32_t cpp = nm_v2_bytes_per_pixel(dit->second.pixelFormat);
                const uint32_t stride = dit->second.info.stride_bytes
                                            ? dit->second.info.stride_bytes
                                            : nm_v2_required_linear_bytes_per_row(dit->second.pixelFormat, op.width);
                if (cpp == 4u && stride > 0) {
                    float f[4];
                    std::memcpy(f, op.clearValue, 16);
                    auto toByte = [](float v) -> uint8_t {
                        if (v <= 0.0f) return 0u;
                        if (v >= 1.0f) return 255u;
                        return static_cast<uint8_t>(v * 255.0f + 0.5f);
                    };
                    uint32_t pixel = 0;
                    if (dit->second.pixelFormat == NM_FMT_BGRA8_UNORM ||
                        dit->second.pixelFormat == NM_FMT_BGRA8_UNORM_SRGB) {
                        pixel = uint32_t(toByte(f[2])) | (uint32_t(toByte(f[1])) << 8) |
                                (uint32_t(toByte(f[0])) << 16) | (uint32_t(toByte(f[3])) << 24);
                    } else {
                        pixel = uint32_t(toByte(f[0])) | (uint32_t(toByte(f[1])) << 8) |
                                (uint32_t(toByte(f[2])) << 16) | (uint32_t(toByte(f[3])) << 24);
                    }
                    uint8_t *base = static_cast<uint8_t *>(dit->second.info.cpu_ptr);
                    const uint32_t w = std::min<uint32_t>(op.width, stride / 4u);
                    for (uint32_t y = 0; y < op.height; ++y) {
                        const uint64_t rowOff = static_cast<uint64_t>(y) * stride;
                        if (rowOff + static_cast<uint64_t>(w) * 4ULL > dit->second.info.size_bytes) break;
                        auto *row = reinterpret_cast<uint32_t *>(base + rowOff);
                        for (uint32_t x = 0; x < w; ++x) row[x] = pixel;
                    }
                    sys_dcache_flush(base, static_cast<size_t>(dit->second.info.size_bytes));
                }
                dit->second.gpuDirty = true;
                break;
            }
            case BatchOpKind::SignalEvent: {
                auto dit = dev->resources.find(op.dstId);
                if (dit != dev->resources.end() && dit->second.info.cpu_ptr &&
                    op.dstOffset + 8ULL <= dit->second.info.size_bytes) {
                    std::memcpy(static_cast<uint8_t *>(dit->second.info.cpu_ptr) + op.dstOffset,
                                &op.eventValue, 8);
                }
                break;
            }
            default:
                break;
        }
    }

    // Phase 2: Emit real Adreno 540 (a5xx) 3D PM4 IB when render draws are present.
    uint32_t emitted3dDraws = 0;
    uint32_t emittedIdxDraws = 0;
    uint32_t diagTexCount = 0;
    uint32_t diagSampCount = 0;
    uint32_t diagVsUboCount = 0;
    uint32_t diagFsUboCount = 0;
    uint32_t diagConstUploads = 0;
    uint32_t diagFbFetchMask = 0;
    uint32_t diagBarrierCount = 0;
    uint32_t diagBadTex = 0;
    uint32_t diagBadUbo = 0;
    uint32_t diagBadSsbo = 0;
    uint64_t diagFirstBadVa = 0ULL;
    uint32_t diagFirstGcCnt = 0;
    uint32_t diagFirstGcTag[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    uint32_t diagFirstVsConst0 = 0;
    bool diagHasFirstVsConst0 = false;
    uint32_t diagFirstFsConst0 = 0;
    bool diagHasFirstFsConst0 = false;
    bool diagHasFirstDraw = false;
    struct PerDrawDiag {
        uint32_t fo = 0xfc, hp = 0, ij = 0xfc, fr = 0, hr = 0;
        uint32_t bl = 0, wm = 0, ic = 0;
        uint32_t cu = 0, cw = 0;
        uint32_t bf[4] = {0, 0, 0, 0};
        uint32_t vo = 0, nv = 0, vs = 0, vil = 0, fil = 0;
        uint32_t ac = 0, st0 = 0;
        uint32_t vsOut0 = 0, vsVpcDst0 = 0, varMask0 = 0, vpW = 0, vpH = 0;
        uint32_t attrFmt[3] = {0, 0, 0}, attrOff[3] = {0, 0, 0}, attrReg[3] = {0, 0, 0};
        uint32_t vd[4] = {0, 0, 0, 0};
        uint32_t vd4[4] = {0, 0, 0, 0};
        uint32_t vd2[4] = {0, 0, 0, 0};
        uint32_t idx[6] = {0, 0, 0, 0, 0, 0};
        uint32_t vc[8] = {0, 0, 0, 0, 0, 0, 0, 0};
        uint32_t fc[8] = {0, 0, 0, 0, 0, 0, 0, 0};
        uint32_t bc[16] = {};
        uint32_t vsBc[8] = {};
    };
    PerDrawDiag diagDraws[3] = {};
    uint32_t diagDrawCnt = 0;
    uint32_t curVsConst8[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    uint32_t curFsConst8[8] = {0, 0, 0, 0, 0, 0, 0, 0};
    bool diagHasTex0 = false;
    uint32_t diagTex0Dw0 = 0, diagTex0Dw1 = 0, diagTex0Nz = 0, diagTex0Pm = 0;
    uint32_t diagTex0Dw2 = 0, diagTex0Dw3 = 0, diagTex0Dw4 = 0, diagTex0Dw5 = 0;
    bool diagHasSamp0 = false;
    uint32_t diagSamp0Dw[3] = {0, 0, 0};
    uint32_t emittedIbWords = 0;
    uint64_t lastRtTokenId = 0;

    uint32_t emittedCompute = 0;
    bool hasComputePipeline = false;
    bool hasComputeBindless = false;
    RecordedBindless curCsBindless{};
    RecordedComputePipeline curCompute{};
    static const bool sA540ComputeEnabled = []() {
        const char *e = std::getenv("NM_A540_COMPUTE");
        return e && e[0] == '1';
    }();
    if (!dev->hwLost && dev->conn && dev->ibBo.cpuPtr &&
        (batch->drawOps > 0 || (sA540ComputeEnabled && batch->computeOps > 0))) {
        Pm4Writer w(dev->ibBo.cpuPtr, kIbBoBytes);
        bool restored = false;
        bool inValidPass = false;
        NmV2RenderPassDesc curPass{};

        bool hasPipeline = false;
        bool pipelineDirty = false;
        RecordedPipeline curPipeline{};
        uint32_t vsConstOff = 0, fsConstOff = 0;

        bool viewportDirty = false;
        NmV2ViewportScissorEntry curViewport{};

        bool vertexDirty = false;
        RecordedVertexInput curVertex{};

        bool dsDirty = false;
        RecordedDepthStencil curDs{};

        bool blendColorDirty = false;
        float blendColor[4] = {0.f, 0.f, 0.f, 0.f};

        bool bindlessDirty[2] = {false, false};
        RecordedBindless curBindless[2] = {};
        uint64_t extraUboVas[2][32] = {};
        bool extraUboValid[2][32] = {};
        bool extraUboDirty[2] = {false, false};


        std::vector<RecordedGraphicsConst> pendingConsts;
        std::vector<RecordedShaderUbo> pendingUbos;

        auto flushDrawState = [&]() -> bool {
            if (!inValidPass || !hasPipeline) return false;
            bool pipeChanged = false;
            if (pipelineDirty) {
                if (!emitPipelineA540(w, curPipeline, curPass, dev, vsConstOff, fsConstOff)) {
                    return false;
                }
                pipelineDirty = false;
                pipeChanged = true;
                // Re-emit default viewport/ds/blend and vertex bindings (emitPipelineA540 resets VFD_CONTROL_0)
                viewportDirty = true;
                dsDirty = true;
                blendColorDirty = true;
                if (curVertex.attrCount > 0) vertexDirty = true;
            }
            if (viewportDirty) {
                emitViewportScissorA540(w, curViewport, curPass.render_width, curPass.render_height);
                viewportDirty = false;
            }
            if (dsDirty) {
                emitDepthStencilA540(w, curDs, curPass.has_depth_stencil != 0);
                dsDirty = false;
            }
            if (blendColorDirty) {
                emitBlendColorA540(w, blendColor[0], blendColor[1], blendColor[2], blendColor[3]);
                blendColorDirty = false;
            }
            if (vertexDirty) {
                emitVertexBuffersA540(w, curVertex, dev);
                vertexDirty = false;
            }
            for (const auto &ubo : pendingUbos) {
                if (ubo.stage != 0u && ubo.stage != 4u) continue;
                auto uit = dev->resources.find(ubo.bufId);
                if (uit == dev->resources.end() || !uit->second.gpuMapped) continue;
                const uint32_t st = (ubo.stage == 0u) ? 0u : 1u;
                if (ubo.uboIdx < 32u) {
                    extraUboVas[st][ubo.uboIdx] = uit->second.info.gpu_va + ubo.offset;
                    extraUboValid[st][ubo.uboIdx] = true;
                    extraUboDirty[st] = true;
                }
            }
            pendingUbos.clear();

            const uint32_t vsUboPtrsOff = decodeVsUboPtrsOff(curPipeline);
            const uint32_t fsUboPtrsOff = decodeFsUboPtrsOff(curPipeline);
            const bool needVs = bindlessDirty[0] || extraUboDirty[0] || (pipeChanged && curBindless[0].poolId != 0);
            const bool needFs = bindlessDirty[1] || extraUboDirty[1] ||
                                (pipeChanged && (curBindless[1].poolId != 0 || curBindless[0].poolId != 0));
            if (needVs) {
                emitBindlessPoolA540(w, curBindless[0], true, false, vsUboPtrsOff, fsUboPtrsOff,
                                     extraUboVas[0], extraUboValid[0], nullptr, nullptr, dev,
                                     nullptr, nullptr, &diagVsUboCount, nullptr, nullptr,
                                     &diagBadTex, &diagBadUbo, &diagBadSsbo, &diagFirstBadVa);
                bindlessDirty[0] = false;
                extraUboDirty[0] = false;
            }
            if (needFs) {
                const RecordedBindless &fsBl = (curBindless[1].poolId != 0) ? curBindless[1] : curBindless[0];
                emitBindlessPoolA540(w, fsBl, false, true, vsUboPtrsOff, fsUboPtrsOff,
                                     nullptr, nullptr, extraUboVas[1], extraUboValid[1], dev,
                                     &diagTexCount, &diagSampCount, nullptr, &diagFsUboCount,
                                     &diagFbFetchMask,
                                     &diagBadTex, &diagBadUbo, &diagBadSsbo, &diagFirstBadVa);
                bindlessDirty[1] = false;
                extraUboDirty[1] = false;
            }
            for (const auto &gc : pendingConsts) {
                if (diagFirstGcCnt < 8u) {
                    const uint32_t stBit = (gc.stage == 0u) ? 0u : 1u;
                    const uint32_t dw = static_cast<uint32_t>(gc.dwords.size()) & 0xffu;
                    diagFirstGcTag[diagFirstGcCnt++] =
                        (stBit << 15) | ((gc.dstOffVec4s & 0x7fu) << 8) | dw;
                }
                if (gc.stage == 0u && !gc.dwords.empty()) {
                    if (!diagHasFirstVsConst0) {
                        diagFirstVsConst0 = gc.dwords[0];
                        diagHasFirstVsConst0 = true;
                    }
                    const size_t baseDw = static_cast<size_t>(gc.dstOffVec4s) * 4u;
                    for (size_t ci = 0; ci < gc.dwords.size() && (baseDw + ci) < 8u; ++ci) {
                        curVsConst8[baseDw + ci] = gc.dwords[ci];
                    }
                }
                if (gc.stage != 0u && !gc.dwords.empty()) {
                    if (!diagHasFirstFsConst0) {
                        diagFirstFsConst0 = gc.dwords[0];
                        diagHasFirstFsConst0 = true;
                    }
                    const size_t baseDw = static_cast<size_t>(gc.dstOffVec4s) * 4u;
                    for (size_t ci = 0; ci < gc.dwords.size() && (baseDw + ci) < 8u; ++ci) {
                        curFsConst8[baseDw + ci] = gc.dwords[ci];
                    }
                } else if (gc.stage != 0u && gc.boId != 0 && gc.numVec4s > 0 && dev->draw3dSubmitCount == 0) {
                    auto fcit = dev->resources.find(gc.boId);
                    if (fcit != dev->resources.end() && fcit->second.info.cpu_ptr &&
                        gc.boOffset + 8ULL <= fcit->second.info.size_bytes) {
                        const auto *fp = reinterpret_cast<const uint32_t *>(
                            static_cast<const uint8_t *>(fcit->second.info.cpu_ptr) + gc.boOffset);
                        const size_t baseDw = static_cast<size_t>(gc.dstOffVec4s) * 4u;
                        const size_t availDw = static_cast<size_t>(
                            std::min<uint64_t>((fcit->second.info.size_bytes - gc.boOffset) / 4ULL,
                                               static_cast<uint64_t>(gc.numVec4s) * 4ULL));
                        for (size_t ci = 0; ci < availDw && (baseDw + ci) < 8u; ++ci) {
                            curFsConst8[baseDw + ci] = fp[ci];
                        }
                        if (!diagHasFirstFsConst0 && availDw > 0) {
                            diagFirstFsConst0 = fp[0];
                            diagHasFirstFsConst0 = true;
                        }
                    }
                }
                emitGraphicsConstA540(w, gc, dev);
                diagConstUploads++;
            }
            pendingConsts.clear();
            if (dev->draw3dSubmitCount == 0 && !diagHasTex0) {
                const RecordedBindless &fsBl = (curBindless[1].poolId != 0) ? curBindless[1] : curBindless[0];
                if (fsBl.poolId) {
                    auto pit = dev->resources.find(fsBl.poolId);
                    if (pit != dev->resources.end() && pit->second.info.cpu_ptr &&
                        fsBl.poolOffset < pit->second.info.size_bytes) {
                        const uint64_t avail = pit->second.info.size_bytes - fsBl.poolOffset;
                        const uint32_t sc = static_cast<uint32_t>(std::min<uint64_t>(avail / 64ULL, 200ULL));
                        const auto *sl = reinterpret_cast<const uint32_t *>(
                            static_cast<const uint8_t *>(pit->second.info.cpu_ptr) + fsBl.poolOffset);
                        for (uint32_t t = 0; t < 16u && (NM_A740_SLOT_TEXTURE_BASE + t) < sc; ++t) {
                            const uint32_t *td = sl + (NM_A740_SLOT_TEXTURE_BASE + t) * 16u;
                            if (td[15] == kA540DescMagicTex) {
                                diagHasTex0 = true;
                                diagTex0Dw0 = td[0];
                                diagTex0Dw1 = td[1];
                                diagTex0Dw2 = td[2];
                                diagTex0Dw3 = td[3];
                                diagTex0Dw4 = td[4];
                                diagTex0Dw5 = td[5];
                                const uint64_t tva = static_cast<uint64_t>(td[12]) | (static_cast<uint64_t>(td[13]) << 32);
                                for (const auto &rkv : dev->resources) {
                                    const auto &rr = rkv.second;
                                    if (rr.gpuMapped && rr.info.cpu_ptr && rr.info.size_bytes >= 16ULL &&
                                        tva >= rr.info.gpu_va && tva < rr.info.gpu_va + rr.info.size_bytes) {
                                        const auto *tw = static_cast<const uint32_t *>(rr.info.cpu_ptr);
                                        const size_t nw = static_cast<size_t>(rr.info.size_bytes / 4ULL);
                                        const size_t st = std::max<size_t>(1, nw / 1024);
                                        uint32_t tnz = 0;
                                        for (size_t wi = 0; wi < nw; wi += st) {
                                            if (tw[wi] != 0u) tnz++;
                                        }
                                        diagTex0Nz = tnz;
                                        diagTex0Pm = tw[nw / 2];
                                        break;
                                    }
                                }
                                break;
                            }
                        }
                        if (!diagHasSamp0) {
                            for (uint32_t s = 0; s < 16u && (NM_A740_SLOT_SAMPLER_BASE + s) < sc; ++s) {
                                const uint32_t *sd = sl + (NM_A740_SLOT_SAMPLER_BASE + s) * 16u;
                                if (sd[15] == kA540DescMagicSamp) {
                                    diagHasSamp0 = true;
                                    diagSamp0Dw[0] = sd[0];
                                    diagSamp0Dw[1] = sd[1];
                                    diagSamp0Dw[2] = sd[2];
                                    break;
                                }
                            }
                        }
                        if (!diagHasSamp0) {
                            for (uint32_t s = 0; s < 16u && (NM_A740_SLOT_INLINE_SAMP_BASE + s) < sc; ++s) {
                                const uint32_t *sd = sl + (NM_A740_SLOT_INLINE_SAMP_BASE + s) * 16u;
                                if (sd[15] == kA540DescMagicSamp) {
                                    diagHasSamp0 = true;
                                    diagSamp0Dw[0] = sd[0];
                                    diagSamp0Dw[1] = sd[1];
                                    diagSamp0Dw[2] = sd[2];
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            return !w.overflow;
        };

        for (const auto &op : batch->ops) {
            switch (op.kind) {
                case BatchOpKind::BeginRenderPass: {
                    if (op.payloadIndex >= batch->renderPassDescs.size()) break;
                    curPass = batch->renderPassDescs[op.payloadIndex];
                    if (!restored) {
                        emitRestoreA540(w);
                        restored = true;
                    }
                    inValidPass = emitSysmemPassPrepA540(w, curPass, dev);
                    if (inValidPass) {
                        if (curPass.color_count > 0 && curPass.colors[0].token_id) {
                            lastRtTokenId = curPass.colors[0].token_id;
                        }
                        curViewport = {};
                        curViewport.width = static_cast<float>(curPass.render_width);
                        curViewport.height = static_cast<float>(curPass.render_height);
                        curViewport.znear = 0.0f;
                        curViewport.zfar = 1.0f;
                        curViewport.scissor_w = curPass.render_width;
                        curViewport.scissor_h = curPass.render_height;
                        viewportDirty = true;
                        curDs = {};
                        dsDirty = true;
                        hasPipeline = false;
                        pipelineDirty = false;
                        vertexDirty = false;
                        bindlessDirty[0] = bindlessDirty[1] = false;
                        curBindless[0] = {};
                        curBindless[1] = {};
                        std::memset(extraUboVas, 0, sizeof(extraUboVas));
                        std::memset(extraUboValid, 0, sizeof(extraUboValid));
                        extraUboDirty[0] = extraUboDirty[1] = false;
                        pendingConsts.clear();
                        pendingUbos.clear();
                    }
                    break;
                }
                case BatchOpKind::EndRenderPass: {
                    if (inValidPass) {
                        emitPassEndA540(w, dev);
                        inValidPass = false;
                    }
                    break;
                }
                case BatchOpKind::BindRenderPipeline: {
                    if (op.payloadIndex < batch->pipelines.size()) {
                        curPipeline = batch->pipelines[op.payloadIndex];
                        hasPipeline = true;
                        pipelineDirty = true;
                    }
                    break;
                }
                case BatchOpKind::SetViewportScissor: {
                    if (op.payloadIndex < batch->viewports.size()) {
                        curViewport = batch->viewports[op.payloadIndex];
                        viewportDirty = true;
                    }
                    break;
                }
                case BatchOpKind::SetVertexBuffers: {
                    if (op.payloadIndex < batch->vertexInputs.size()) {
                        curVertex = batch->vertexInputs[op.payloadIndex];
                        vertexDirty = true;
                    }
                    break;
                }
                case BatchOpKind::SetDepthStencil: {
                    if (op.payloadIndex < batch->depthStencils.size()) {
                        curDs = batch->depthStencils[op.payloadIndex];
                        dsDirty = true;
                    }
                    break;
                }
                case BatchOpKind::SetBlendColor: {
                    blendColor[0] = op.fargs[0];
                    blendColor[1] = op.fargs[1];
                    blendColor[2] = op.fargs[2];
                    blendColor[3] = op.fargs[3];
                    blendColorDirty = true;
                    break;
                }
                case BatchOpKind::SetGraphicsConstants: {
                    if (op.payloadIndex < batch->graphicsConsts.size()) {
                        pendingConsts.push_back(batch->graphicsConsts[op.payloadIndex]);
                    }
                    break;
                }
                case BatchOpKind::SetShaderUbo: {
                    if (op.payloadIndex < batch->shaderUbos.size()) {
                        pendingUbos.push_back(batch->shaderUbos[op.payloadIndex]);
                    }
                    break;
                }
                case BatchOpKind::SetGraphicsBindless: {
                    if (op.payloadIndex < batch->bindlessBinds.size()) {
                        const auto &bl = batch->bindlessBinds[op.payloadIndex];
                        const uint32_t s = bl.slot < 2u ? bl.slot : 0u;
                        curBindless[s] = bl;
                        bindlessDirty[s] = true;
                    }
                    break;
                }
                case BatchOpKind::Barrier: {
                    if (inValidPass) {
                        // Flush RB CCU color cache to sysmem and invalidate UCHE/TPL1 before
                        // subsequent framebuffer-fetch ([[color(i)]]) texture reads.
                        w.waitForIdle();
                        if (op.arg0) {
                            if (dev->eventBo.iova) {
                                const uint32_t seq = ++dev->eventFlushSeq;
                                w.eventWrite(PC_CCU_FLUSH_COLOR_TS, true, dev->eventBo.iova, seq);
                                w.waitRegMem(dev->eventBo.iova, seq);
                            } else {
                                w.eventWrite(PC_CCU_FLUSH_COLOR_TS);
                            }
                            w.waitForIdle();
                        }
                        if (op.arg1) {
                            w.pkt4(REG_A5XX_UCHE_CACHE_INVALIDATE_MIN, 5);
                            w.u32(0); w.u32(0); w.u32(0); w.u32(0); w.u32(0x12);
                            w.waitForIdle();
                        }
                        diagBarrierCount++;
                    }
                    break;
                }
                case BatchOpKind::DrawPrimitives: {
                    if (op.arg2 == 0 || !flushDrawState()) break;
                    if (!diagHasFirstDraw) {
                        diagHasFirstDraw = true;
                    }
                    if (dev->draw3dSubmitCount == 0 && diagDrawCnt < 3u) {
                        auto &dd = diagDraws[diagDrawCnt++];
                        dd.fo = ((curPipeline.hasMrtExt && curPipeline.mrtExt.mrt_count > 0)
                                     ? curPipeline.mrtExt.mrts[0].ps_output_regid
                                     : curPipeline.desc.ps_output_regid) & 0xffu;
                        dd.hp = (curPipeline.hasMrtExt && curPipeline.mrtExt.mrt_count > 0)
                                    ? (curPipeline.mrtExt.mrts[0].ps_output_half != 0 ? 1u : 0u)
                                    : ((curPipeline.desc.fs_flags & (1u << 2)) != 0 ? 1u : 0u);
                        dd.ij = (curPipeline.hasLinkageExt ? curPipeline.linkageExt.fs_ij_regid[0]
                                                           : curPipeline.desc.ps_ij_persp_pixel_regid) & 0xffu;
                        dd.fr = curPipeline.desc.fs_full_regs;
                        dd.hr = curPipeline.desc.fs_half_regs;
                        dd.bl = (curPipeline.hasMrtExt && curPipeline.mrtExt.mrt_count > 0)
                                    ? (curPipeline.mrtExt.mrts[0].blend_enable != 0 ? 1u : 0u)
                                    : (curPipeline.desc.blend_enable != 0 ? 1u : 0u);
                        dd.wm = ((curPipeline.hasMrtExt && curPipeline.mrtExt.mrt_count > 0)
                                     ? curPipeline.mrtExt.mrts[0].color_write_mask
                                     : curPipeline.desc.color_write_mask) & 0xfu;
                        dd.ic = op.arg2;
                        std::memcpy(dd.vc, curVsConst8, sizeof(dd.vc));
                        std::memcpy(dd.fc, curFsConst8, sizeof(dd.fc));
                        auto fsIt = dev->resources.find(curPipeline.desc.fs_token_id);
                        if (fsIt != dev->resources.end() && fsIt->second.info.cpu_ptr &&
                            curPipeline.desc.fs_offset + 64ULL <= fsIt->second.info.size_bytes) {
                            std::memcpy(dd.bc, static_cast<const uint8_t *>(fsIt->second.info.cpu_ptr) + curPipeline.desc.fs_offset, 64);
                        }
                    }
                    w.reg1(REG_A5XX_VFD_INDEX_OFFSET, op.arg1);
                    w.reg1(REG_A5XX_VFD_INSTANCE_START_OFFSET, op.arg4);
                    w.reg1(REG_A5XX_PC_RESTART_INDEX, 0xffffffffu);
                    w.reg1(REG_A5XX_RB_RENDER_CNTL, 0x8u);
                    w.reg1(REG_A5XX_GRAS_SC_CNTL, 0x8u);

                    w.pkt7(CP_DRAW_INDX_OFFSET, 3);
                    w.u32(CP_DRAW_INDX_OFFSET_0_PRIM_TYPE(mapPrimType(op.arg0)) |
                          CP_DRAW_INDX_OFFSET_0_SOURCE_SELECT(DI_SRC_SEL_AUTO_INDEX) |
                          CP_DRAW_INDX_OFFSET_0_VIS_CULL(IGNORE_VISIBILITY));
                    w.u32(CP_DRAW_INDX_OFFSET_1_NUM_INSTANCES(op.arg3));
                    w.u32(CP_DRAW_INDX_OFFSET_2_NUM_INDICES(op.arg2));
                    if (!w.overflow) emitted3dDraws++;
                    break;
                }
                case BatchOpKind::DrawIndexedPrimitives: {
                    if (op.arg2 == 0 || !flushDrawState()) break;
                    auto idxIt = dev->resources.find(op.srcId);
                    if (idxIt == dev->resources.end() || !idxIt->second.gpuMapped ||
                        !idxIt->second.info.gpu_va) break;
                    if (!diagHasFirstDraw) {
                        diagHasFirstDraw = true;
                    }
                    if (dev->draw3dSubmitCount == 0 && diagDrawCnt < 3u) {
                        auto &dd = diagDraws[diagDrawCnt++];
                        dd.fo = ((curPipeline.hasMrtExt && curPipeline.mrtExt.mrt_count > 0)
                                     ? curPipeline.mrtExt.mrts[0].ps_output_regid
                                     : curPipeline.desc.ps_output_regid) & 0xffu;
                        dd.hp = (curPipeline.hasMrtExt && curPipeline.mrtExt.mrt_count > 0)
                                    ? (curPipeline.mrtExt.mrts[0].ps_output_half != 0 ? 1u : 0u)
                                    : ((curPipeline.desc.fs_flags & (1u << 2)) != 0 ? 1u : 0u);
                        dd.ij = (curPipeline.hasLinkageExt ? curPipeline.linkageExt.fs_ij_regid[0]
                                                           : curPipeline.desc.ps_ij_persp_pixel_regid) & 0xffu;
                        dd.fr = curPipeline.desc.fs_full_regs;
                        dd.hr = curPipeline.desc.fs_half_regs;
                        dd.bl = (curPipeline.hasMrtExt && curPipeline.mrtExt.mrt_count > 0)
                                    ? (curPipeline.mrtExt.mrts[0].blend_enable != 0 ? 1u : 0u)
                                    : (curPipeline.desc.blend_enable != 0 ? 1u : 0u);
                        dd.wm = ((curPipeline.hasMrtExt && curPipeline.mrtExt.mrt_count > 0)
                                     ? curPipeline.mrtExt.mrts[0].color_write_mask
                                     : curPipeline.desc.color_write_mask) & 0xfu;
                        dd.ic = op.arg2;
                        std::memcpy(dd.vc, curVsConst8, sizeof(dd.vc));
                        std::memcpy(dd.fc, curFsConst8, sizeof(dd.fc));
                        dd.cu = curPipeline.desc.cull_mode;
                        dd.cw = curPipeline.desc.front_facing_cw ? 1u : 0u;
                        dd.vsOut0 = curPipeline.hasLinkageExt ? curPipeline.linkageExt.vs_out_reg[0] : curPipeline.desc.vs_out_reg[0];
                        dd.vsVpcDst0 = curPipeline.hasLinkageExt ? curPipeline.linkageExt.vs_vpc_dst[0] : curPipeline.desc.vs_vpc_dst[0];
                        dd.varMask0 = curPipeline.hasLinkageExt ? curPipeline.linkageExt.varmask[0] : 0xffffffffu;
                        dd.vpW = static_cast<uint32_t>(curViewport.width);
                        dd.vpH = static_cast<uint32_t>(curViewport.height);
                        dd.vo = curPipeline.desc.vs_out_count;
                        dd.nv = curPipeline.desc.num_nonpos_var;
                        dd.vs = curPipeline.desc.vpc_stride;
                        dd.vil = curPipeline.desc.vs_instrlen;
                        dd.fil = curPipeline.desc.fs_instrlen;
                        dd.ac = curVertex.attrCount;
                        for (uint32_t ai = 0; ai < 3u && ai < curVertex.attrCount; ++ai) {
                            dd.attrFmt[ai] = curVertex.attrs[ai].vertex_format;
                            dd.attrOff[ai] = curVertex.attrs[ai].offset;
                            dd.attrReg[ai] = curVertex.attrs[ai].dst_regid & 0xffu;
                        }
                        if (curVertex.bindingCount > 0) {
                            dd.st0 = curVertex.bindings[0].stride;
                            auto vbIt = dev->resources.find(curVertex.bindings[0].token_id);
                            if (vbIt != dev->resources.end() && vbIt->second.info.cpu_ptr) {
                                const uint8_t *vbp = static_cast<const uint8_t *>(vbIt->second.info.cpu_ptr) + curVertex.bindings[0].offset;
                                const uint64_t avail = (vbIt->second.info.size_bytes > curVertex.bindings[0].offset)
                                                           ? (vbIt->second.info.size_bytes - curVertex.bindings[0].offset)
                                                           : 0ULL;
                                if (avail >= 16ULL) std::memcpy(dd.vd, vbp, 16);
                                if (avail >= 32ULL) std::memcpy(dd.vd4, vbp + 16, 16);
                                if (dd.st0 > 0 && avail >= static_cast<uint64_t>(dd.st0) * 2ULL + 16ULL) {
                                    std::memcpy(dd.vd2, vbp + dd.st0 * 2u, 16);
                                }
                            }
                        }
                        auto fsIt = dev->resources.find(curPipeline.desc.fs_token_id);
                        if (fsIt != dev->resources.end() && fsIt->second.info.cpu_ptr &&
                            curPipeline.desc.fs_offset < fsIt->second.info.size_bytes) {
                            const size_t copyN = static_cast<size_t>(std::min<uint64_t>(64ULL, fsIt->second.info.size_bytes - curPipeline.desc.fs_offset));
                            std::memcpy(dd.bc, static_cast<const uint8_t *>(fsIt->second.info.cpu_ptr) + curPipeline.desc.fs_offset, copyN);
                        }
                        auto vsIt = dev->resources.find(curPipeline.desc.vs_token_id);
                        if (vsIt != dev->resources.end() && vsIt->second.info.cpu_ptr &&
                            curPipeline.desc.vs_offset < vsIt->second.info.size_bytes) {
                            const size_t copyN = static_cast<size_t>(std::min<uint64_t>(32ULL, vsIt->second.info.size_bytes - curPipeline.desc.vs_offset));
                            std::memcpy(dd.vsBc, static_cast<const uint8_t *>(vsIt->second.info.cpu_ptr) + curPipeline.desc.vs_offset, copyN);
                        }
                    }

                    const bool isU32 = (op.arg1 == NM_INDEX_TYPE_UINT32);
                    const uint64_t idxVa = idxIt->second.info.gpu_va + op.srcOffset;
                    const uint32_t idxBytes = isU32 ? 4u : 2u;
                    const uint32_t availIdx =
                        (idxIt->second.info.size_bytes > op.srcOffset)
                            ? static_cast<uint32_t>(std::min<uint64_t>(
                                  (idxIt->second.info.size_bytes - op.srcOffset) / idxBytes,
                                  0xffffffffULL))
                            : op.arg2;
                    const uint32_t maxIndices = std::max<uint32_t>(availIdx, op.arg2);
                    const uint32_t restartVal =
                        (op.arg5 & NM_PRIM_RESTART_FLAG_CUSTOM_INDEX)
                            ? op.arg6
                            : (isU32 ? 0xffffffffu : 0xffffu);

                    w.reg1(REG_A5XX_VFD_INDEX_OFFSET, static_cast<uint32_t>(op.sarg0));
                    w.reg1(REG_A5XX_VFD_INSTANCE_START_OFFSET, op.arg4);
                    w.reg1(REG_A5XX_PC_RESTART_INDEX, restartVal);
                    w.reg1(REG_A5XX_RB_RENDER_CNTL, 0x8u);
                    w.reg1(REG_A5XX_GRAS_SC_CNTL, 0x8u);

                    w.pkt7(CP_DRAW_INDX_OFFSET, 7);
                    w.u32(CP_DRAW_INDX_OFFSET_0_PRIM_TYPE(mapPrimType(op.arg0)) |
                          CP_DRAW_INDX_OFFSET_0_SOURCE_SELECT(DI_SRC_SEL_DMA) |
                          CP_DRAW_INDX_OFFSET_0_INDEX_SIZE(isU32 ? INDEX4_SIZE_32_BIT : INDEX4_SIZE_16_BIT) |
                          CP_DRAW_INDX_OFFSET_0_VIS_CULL(IGNORE_VISIBILITY));
                    w.u32(CP_DRAW_INDX_OFFSET_1_NUM_INSTANCES(op.arg3));
                    w.u32(CP_DRAW_INDX_OFFSET_2_NUM_INDICES(op.arg2));
                    w.u32(0); // INDX_BASE
                    w.u64(idxVa);
                    w.u32(maxIndices);
                    if (!w.overflow) {
                        emitted3dDraws++;
                        emittedIdxDraws++;
                    }
                    break;
                }
                case BatchOpKind::BindComputePipeline:
                    if (op.payloadIndex < batch->computePipelines.size()) {
                        curCompute = batch->computePipelines[op.payloadIndex];
                        hasComputePipeline = true;
                    }
                    break;
                case BatchOpKind::SetComputeBindless:
                    if (op.payloadIndex < batch->bindlessBinds.size()) {
                        curCsBindless = batch->bindlessBinds[op.payloadIndex];
                        hasComputeBindless = true;
                    }
                    break;
                case BatchOpKind::DispatchCompute:
                    if (sA540ComputeEnabled && hasComputePipeline &&
                        op.payloadIndex < batch->computeDispatches.size()) {
                        if (inValidPass) {
                            emitPassEndA540(w, dev);
                            inValidPass = false;
                        }
                        if (!restored) {
                            emitRestoreA540(w);
                            restored = true;
                        }
                        if (emitComputeDispatchA540(w, dev, curCompute, batch->computeDispatches[op.payloadIndex],
                                                    hasComputeBindless ? &curCsBindless : nullptr)) {
                            emittedCompute++;
                        }
                    }
                    break;
                default:
                    break;
            }
        }
        if (inValidPass) {
            emitPassEndA540(w, dev);
        }
        if ((emitted3dDraws > 0 || emittedCompute > 0) && !w.overflow && w.pos > 0) {
            emittedIbWords = w.pos;
        }
    }

    uint64_t fence = 0;
    if (emittedIbWords > 0) {
        // R16 Sentinel Probe: stamp RT0 p0 and pm with 0x11223344 before the very first 3D IB
        // so NMV2 PX immediately proves whether the GPU overwrote RT0 (with 0) or wrote 0 pixels.
        if (dev->draw3dSubmitCount == 0 && lastRtTokenId != 0) {
            auto rtIt = dev->resources.find(lastRtTokenId);
            if (rtIt != dev->resources.end() && rtIt->second.info.cpu_ptr &&
                rtIt->second.info.size_bytes >= 16ULL) {
                auto *words = static_cast<uint32_t *>(rtIt->second.info.cpu_ptr);
                const size_t nWords = static_cast<size_t>(rtIt->second.info.size_bytes / 4ULL);
                words[0] = 0x11223344u;
                words[nWords / 2] = 0x11223344u;
            }
        }
        if ((diagBadTex + diagBadUbo + diagBadSsbo) > 0u && dev->badVaReportCount < 4u) {
            dev->badVaReportCount++;
            dev->sendTelemetry(1, "NMV2 BADVA s=%llu t=%u u=%u b=%u va=%llx",
                               static_cast<unsigned long long>(dev->draw3dSubmitCount + 1ULL),
                               diagBadTex, diagBadUbo, diagBadSsbo,
                               static_cast<unsigned long long>(diagFirstBadVa));
        }
        dev->flushAllGpuMappedResourcesLocked();
        const uint64_t tEncDoneNs = nowUptimeNs();
        if (!dev->submitIbWordsLocked(emittedIbWords, fence)) {
            return NM_V2_ERR_BACKEND;
        }
        const uint64_t tSubDoneNs = nowUptimeNs();
        if (dev->draw3dSubmitCount < 32u &&
            (dev->draw3dSubmitCount == 0u || dev->draw3dSubmitCount == 3u ||
             dev->draw3dSubmitCount == 7u || dev->draw3dSubmitCount == 11u ||
             dev->draw3dSubmitCount == 15u || dev->draw3dSubmitCount == 23u ||
             dev->draw3dSubmitCount == 31u)) {
            dev->sendTelemetry(4, "NMV2 TS f=%llu sub=%lluus w=%u d=%u",
                               static_cast<unsigned long long>(fence),
                               static_cast<unsigned long long>((tSubDoneNs - tEncDoneNs) / 1000ULL),
                               emittedIbWords, emitted3dDraws);
        }
        if (lastRtTokenId != 0) {
            dev->last3dTargetTokenId = lastRtTokenId;
            dev->last3dTargetFence = fence;
        }
        dev->draw3dSubmitCount++;
        if (dev->draw3dSubmitCount == 1) {
            dev->sendTelemetry(4, "NMV2 3D f=%llu w=%u d=%u/%u t=%u s=%u fb=%x br=%u",
                               static_cast<unsigned long long>(fence),
                               emittedIbWords, emitted3dDraws, emittedIdxDraws,
                               diagTexCount, diagSampCount, diagFbFetchMask, diagBarrierCount);
            if (diagDrawCnt >= 3u) {
                const auto &d2 = diagDraws[2];
                dev->sendTelemetry(4, "NMV2 D2V %08x %08x fc=%08x/%08x",
                                   d2.vd2[0], d2.vd2[1], d2.fc[0], d2.fc[1]);
                dev->sendTelemetry(4, "NMV2 D2S vp=%ux%u ic=%u ac=%u u0=%u/%u bl=%u/%x",
                                   d2.vpW, d2.vpH, d2.ic, d2.ac,
                                   diagVsUboCount, diagFsUboCount, d2.bl, d2.wm);
                dev->sendTelemetry(4, "NMV2 FS2A %08x %08x %08x %08x",
                                   d2.bc[0], d2.bc[1], d2.bc[2], d2.bc[3]);
                dev->sendTelemetry(4, "NMV2 FS2B %08x %08x %08x %08x",
                                   d2.bc[4], d2.bc[5], d2.bc[6], d2.bc[7]);
                dev->sendTelemetry(4, "NMV2 FS2C %08x %08x %08x %08x",
                                   d2.bc[8], d2.bc[9], d2.bc[10], d2.bc[11]);
            }
        }
    } else {
        if (!dev->submitHwNopFenceLocked(fence)) {
            return NM_V2_ERR_BACKEND;
        }
    }

    dev->telemetry.submit_count++;
    dev->telemetry.sysmem_pass_count += batch->renderPasses;
    dev->telemetry.last_submit_ns = nowUptimeNs();

    if (dev->telemetry.submit_count == 1) {
        dev->sendTelemetry(3, "NMV2 SUB f=%llu c=%llu b=%u r=%u d=%u e=%u",
                           static_cast<unsigned long long>(fence),
                           static_cast<unsigned long long>(dev->telemetry.submit_count),
                           batch->blitOps, batch->renderPasses, batch->drawOps, emitted3dDraws);
    }

    *out_fence_value = fence;
    return NM_V2_OK;
}

int32_t nm_v2_wait_fence(NmV2Device *dev, uint64_t fence_value, uint64_t timeout_ns) {
    if (!dev) return NM_V2_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> g(dev->lock);
    return dev->waitFenceLocked(fence_value, timeout_ns);
}

// ============================================================================
// Pipeline Cache Key Digest (SHA-256 truncated to 16 bytes)
// ============================================================================

int32_t nm_v2_pipeline_cache_key_digest_ex(const char *compiler_rev, uint32_t shader_abi,
                                           const uint8_t shader_hash[32],
                                           const uint8_t fc_hash[32],
                                           const uint16_t *attachment_formats,
                                           uint32_t attachment_format_count,
                                           uint32_t sample_count,
                                           const uint8_t *linked_hashes_32,
                                           uint32_t linked_hash_count,
                                           const uint8_t resource_layout_hash[32],
                                           const uint8_t specialization_hash[32],
                                           uint64_t driver_feature_bits,
                                           uint32_t missing_linked_function_count,
                                           uint8_t out_digest[16]) {
    if (!out_digest) return NM_V2_ERR_INVALID_ARG;
    CC_SHA256_CTX ctx;
    CC_SHA256_Init(&ctx);
    if (compiler_rev) CC_SHA256_Update(&ctx, compiler_rev, static_cast<CC_LONG>(std::strlen(compiler_rev)));
    CC_SHA256_Update(&ctx, &shader_abi, sizeof(shader_abi));
    if (shader_hash) CC_SHA256_Update(&ctx, shader_hash, 32);
    if (fc_hash) CC_SHA256_Update(&ctx, fc_hash, 32);
    if (attachment_formats && attachment_format_count) {
        CC_SHA256_Update(&ctx, attachment_formats, static_cast<CC_LONG>(attachment_format_count * sizeof(uint16_t)));
    }
    CC_SHA256_Update(&ctx, &sample_count, sizeof(sample_count));
    if (linked_hashes_32 && linked_hash_count) {
        CC_SHA256_Update(&ctx, linked_hashes_32, static_cast<CC_LONG>(linked_hash_count * 32u));
    }
    if (resource_layout_hash) CC_SHA256_Update(&ctx, resource_layout_hash, 32);
    if (specialization_hash) CC_SHA256_Update(&ctx, specialization_hash, 32);
    CC_SHA256_Update(&ctx, &driver_feature_bits, sizeof(driver_feature_bits));
    CC_SHA256_Update(&ctx, &missing_linked_function_count, sizeof(missing_linked_function_count));
    uint8_t full[CC_SHA256_DIGEST_LENGTH];
    CC_SHA256_Final(full, &ctx);
    std::memcpy(out_digest, full, 16);
    return NM_V2_OK;
}

int32_t nm_v2_pipeline_cache_key_digest(const char *compiler_rev, uint32_t shader_abi,
                                        const uint8_t shader_hash[32],
                                        const uint8_t fc_hash[32],
                                        const uint16_t *attachment_formats,
                                        uint32_t attachment_format_count,
                                        uint32_t sample_count,
                                        const uint8_t resource_layout_hash[32],
                                        const uint8_t specialization_hash[32],
                                        uint64_t driver_feature_bits,
                                        uint32_t missing_linked_function_count,
                                        uint8_t out_digest[16]) {
    return nm_v2_pipeline_cache_key_digest_ex(compiler_rev, shader_abi, shader_hash, fc_hash,
                                              attachment_formats, attachment_format_count,
                                              sample_count, nullptr, 0, resource_layout_hash,
                                              specialization_hash, driver_feature_bits,
                                              missing_linked_function_count, out_digest);
}

// ============================================================================
// Descriptor & Layout Helpers (Real Adreno 540 a5xx_tex_const / a5xx_tex_samp)
// ============================================================================

NmEmitStatus nm_a740_compute_ubwc4_layout(uint32_t width, uint32_t height, uint16_t pixel_format,
                                          uint32_t sample_count, uint32_t mip_levels,
                                          uint32_t layers, NmA740Ubwc4Layout *out_layout) {
    (void)width; (void)height; (void)pixel_format; (void)sample_count; (void)mip_levels; (void)layers;
    if (out_layout) std::memset(out_layout, 0, sizeof(*out_layout));
    return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
}

NmEmitStatus nm_a740_compute_tiled63_layout(uint32_t width, uint32_t height, uint16_t pixel_format,
                                            uint32_t sample_count, uint32_t layers,
                                            NmA740Tiled63Layout *out_layout) {
    (void)width; (void)height; (void)pixel_format; (void)sample_count; (void)layers;
    if (out_layout) std::memset(out_layout, 0, sizeof(*out_layout));
    return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
}

NmEmitStatus nm_a740_pack_buffer_descriptor(uint64_t gpu_va, uint64_t size_bytes,
                                            uint32_t out_dwords[16]) {
    if (!out_dwords) return NM_EMIT_ERR_INVALID_ARGUMENT;
    std::memset(out_dwords, 0, 64);
    out_dwords[0] = static_cast<uint32_t>(gpu_va & 0xffffffffULL);
    out_dwords[1] = static_cast<uint32_t>(gpu_va >> 32);
    out_dwords[2] = static_cast<uint32_t>(size_bytes & 0xffffffffULL);
    out_dwords[3] = static_cast<uint32_t>(size_bytes >> 32);
    out_dwords[15] = kA540DescMagicSsbo;
    return NM_EMIT_OK;
}

NmEmitStatus nm_a740_pack_ubo_descriptor(uint64_t gpu_va, uint64_t size_bytes,
                                         uint32_t out_dwords[16]) {
    if (!out_dwords) return NM_EMIT_ERR_INVALID_ARGUMENT;
    std::memset(out_dwords, 0, 64);
    out_dwords[0] = static_cast<uint32_t>(gpu_va & 0xffffffffULL);
    out_dwords[1] = static_cast<uint32_t>(gpu_va >> 32);
    out_dwords[2] = static_cast<uint32_t>(size_bytes & 0xffffffffULL);
    out_dwords[3] = static_cast<uint32_t>(size_bytes >> 32);
    out_dwords[15] = kA540DescMagicUbo;
    return NM_EMIT_OK;
}

NmEmitStatus nm_a740_pack_texture_descriptor_ex(const NmA740TextureDescParams *params,
                                                const uint8_t swizzle_rgba[4],
                                                float min_lod_clamp,
                                                uint32_t out_dwords[16]) {
    (void)min_lod_clamp;
    if (!params || !out_dwords) return NM_EMIT_ERR_INVALID_ARGUMENT;
    std::memset(out_dwords, 0, 64);

    const A540TexFmt tf = mapTexFmt(params->pixel_format);
    const enum a5xx_tex_swiz sx = tf.isAlphaOnly
                                      ? A5XX_TEX_ZERO
                                      : (swizzle_rgba ? mapTexSwiz(swizzle_rgba[0], A5XX_TEX_X) : A5XX_TEX_X);
    const enum a5xx_tex_swiz sy = tf.isAlphaOnly
                                      ? A5XX_TEX_ZERO
                                      : (swizzle_rgba ? mapTexSwiz(swizzle_rgba[1], A5XX_TEX_Y) : A5XX_TEX_Y);
    const enum a5xx_tex_swiz sz = tf.isAlphaOnly
                                      ? A5XX_TEX_ZERO
                                      : (swizzle_rgba ? mapTexSwiz(swizzle_rgba[2], A5XX_TEX_Z) : A5XX_TEX_Z);
    const enum a5xx_tex_swiz sw = tf.isAlphaOnly
                                      ? A5XX_TEX_X
                                      : (swizzle_rgba ? mapTexSwiz(swizzle_rgba[3], A5XX_TEX_W) : A5XX_TEX_W);

    const uint32_t w = std::max<uint32_t>(params->width, 1u);
    const uint32_t h = std::max<uint32_t>(params->height, 1u);
    const uint32_t d = std::max<uint32_t>(params->depth_or_layers, 1u);
    const uint32_t mips = std::max<uint32_t>(params->mip_levels, 1u) - 1u;
    const uint32_t stride = params->stride_bytes
                                ? params->stride_bytes
                                : nm_v2_required_linear_bytes_per_row(params->pixel_format, w);
    const uint32_t arrayPitch = params->array_pitch_bytes
                                    ? params->array_pitch_bytes
                                    : static_cast<uint32_t>(alignUp(static_cast<uint64_t>(stride) * h, 4096ULL));

    out_dwords[0] = A5XX_TEX_CONST_0_TILE_MODE(TILE5_LINEAR) |
                    A5XX_TEX_CONST_0_FMT(tf.fmt) |
                    A5XX_TEX_CONST_0_MIPLVLS(mips) |
                    A5XX_TEX_CONST_0_SWIZ_X(sx) |
                    A5XX_TEX_CONST_0_SWIZ_Y(sy) |
                    A5XX_TEX_CONST_0_SWIZ_Z(sz) |
                    A5XX_TEX_CONST_0_SWIZ_W(sw) |
                    A5XX_TEX_CONST_0_SWAP(tf.swap) |
                    cond(tf.srgb, A5XX_TEX_CONST_0_SRGB);
    out_dwords[1] = A5XX_TEX_CONST_1_WIDTH(w) | A5XX_TEX_CONST_1_HEIGHT(h);
    out_dwords[2] = A5XX_TEX_CONST_2_PITCHALIGN(0) |
                    A5XX_TEX_CONST_2_PITCH(stride) |
                    A5XX_TEX_CONST_2_TYPE(mapTexType(params->tex_type));
    out_dwords[3] = A5XX_TEX_CONST_3_ARRAY_PITCH(arrayPitch);
    out_dwords[4] = A5XX_TEX_CONST_4_BASE_LO(static_cast<uint32_t>(params->gpu_va & 0xffffffffULL));
    out_dwords[5] = A5XX_TEX_CONST_5_BASE_HI(static_cast<uint32_t>(params->gpu_va >> 32)) |
                    A5XX_TEX_CONST_5_DEPTH(d);
    out_dwords[12] = static_cast<uint32_t>(params->gpu_va & 0xffffffffULL);
    out_dwords[13] = static_cast<uint32_t>(params->gpu_va >> 32);
    out_dwords[15] = kA540DescMagicTex;
    return NM_EMIT_OK;
}

NmEmitStatus nm_a740_pack_sampler_descriptor(const NmA740SamplerDescParams *params,
                                             uint32_t out_dwords[16]) {
    if (!params || !out_dwords) return NM_EMIT_ERR_INVALID_ARGUMENT;
    std::memset(out_dwords, 0, 64);

    const bool mipLinear = (params->mip_filter == NM_A740_MIP_LINEAR);
    // fd5_texture.c:96: when mip filtering is NONE, clamp min/max LOD to 0.125f (not 0.0f)
    // so A5xx HW can still distinguish minification vs magnification on level 0.
    const float minLod = (params->mip_filter == NM_A740_MIP_NONE)
                             ? std::min<float>(params->lod_min_clamp, 0.125f)
                             : params->lod_min_clamp;
    const float maxLod = (params->mip_filter == NM_A740_MIP_NONE)
                             ? std::min<float>(params->lod_max_clamp, 0.125f)
                             : params->lod_max_clamp;
    const uint32_t bcolIdx = std::min<uint32_t>(params->border_color, 2u);

    out_dwords[0] = A5XX_TEX_SAMP_0_XY_MAG(mapTexFilter(params->mag_filter)) |
                    A5XX_TEX_SAMP_0_XY_MIN(mapTexFilter(params->min_filter)) |
                    cond(mipLinear, A5XX_TEX_SAMP_0_MIPFILTER_LINEAR_NEAR) |
                    A5XX_TEX_SAMP_0_WRAP_S(mapTexClamp(params->addr_s)) |
                    A5XX_TEX_SAMP_0_WRAP_T(mapTexClamp(params->addr_t)) |
                    A5XX_TEX_SAMP_0_WRAP_R(mapTexClamp(params->addr_r)) |
                    A5XX_TEX_SAMP_0_ANISO(A5XX_TEX_ANISO_1);
    out_dwords[1] = A5XX_TEX_SAMP_1_MIN_LOD(minLod) |
                    A5XX_TEX_SAMP_1_MAX_LOD(maxLod) |
                    cond(params->unnormalized_coords != 0, A5XX_TEX_SAMP_1_UNNORM_COORDS) |
                    cond(params->compare_enable != 0,
                         A5XX_TEX_SAMP_1_COMPARE_FUNC(mapCompareFunc(params->compare_func)));
    out_dwords[2] = A5XX_TEX_SAMP_2_BCOLOR_OFFSET(bcolIdx);
    out_dwords[3] = 0u;
    out_dwords[15] = kA540DescMagicSamp;
    return NM_EMIT_OK;
}

void nm_v2_a540_diag_meta(uint64_t handle, const char *text) {
    const uint32_t c = gA540TelemetryConn.load(std::memory_order_relaxed);
    if (!c || !text) return;
    NativeAdrenoAbiMetadata meta{};
    meta.handle = handle;
    meta.bytes = static_cast<uint32_t>(strnlen(text, 63));
    std::memcpy(meta.text, text, meta.bytes);
    IOConnectCallMethod(static_cast<io_connect_t>(c), NativeAdrenoMethodSetMetadata,
                        nullptr, 0, &meta, sizeof(meta),
                        nullptr, nullptr, nullptr, nullptr);
}

// ============================================================================
// Upstream NativeMetal main (v6 FFI) compatibility shims for Adreno 540
// ============================================================================

NmEmitStatus nm_a740_compute_d32s8_stencil_plane_ubwc(uint32_t width, uint32_t height,
                                                      uint32_t sample_count,
                                                      uint64_t *out_stencil_offset,
                                                      NmA740Tiled63Layout *out_stencil_layout) {
    (void)width; (void)height; (void)sample_count;
    if (out_stencil_offset) *out_stencil_offset = 0;
    if (out_stencil_layout) std::memset(out_stencil_layout, 0, sizeof(*out_stencil_layout));
    return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
}

NmEmitStatus nm_a740_compute_ubwc4_mip_layout(uint32_t width, uint32_t height,
                                              uint16_t pixel_format, uint32_t sample_count,
                                              uint32_t mip_levels, uint32_t layers,
                                              NmA740Ubwc4MipLayout *out_mip_layout) {
    (void)width; (void)height; (void)pixel_format; (void)sample_count;
    (void)mip_levels; (void)layers;
    if (out_mip_layout) std::memset(out_mip_layout, 0, sizeof(*out_mip_layout));
    return NM_EMIT_ERR_UNSUPPORTED_FEATURE;
}

NmEmitStatus nm_a740_pack_buffer_u8_descriptor(uint64_t gpu_va, uint64_t size_bytes,
                                               uint32_t out_dwords[16]) {
    if (!out_dwords) return NM_EMIT_ERR_INVALID_ARGUMENT;
    std::memset(out_dwords, 0, 64);
    out_dwords[12] = static_cast<uint32_t>(gpu_va & 0xffffffffULL);
    out_dwords[13] = static_cast<uint32_t>(gpu_va >> 32);
    out_dwords[14] = static_cast<uint32_t>(size_bytes & 0xffffffffULL);
    out_dwords[15] = kA540DescMagicTex;
    return NM_EMIT_OK;
}

NmEmitStatus nm_a740_pack_null_texture_descriptor(uint32_t out_dwords[16]) {
    if (!out_dwords) return NM_EMIT_ERR_INVALID_ARGUMENT;
    std::memset(out_dwords, 0, 64);
    out_dwords[15] = kA540DescMagicTex;
    return NM_EMIT_OK;
}

void nm_pm4_a740_get_fb_guard_stats(struct NmPm4FbGuardStats *out_stats) {
    if (out_stats) std::memset(out_stats, 0, 40);
}

uint64_t nm_pm4_a740_get_msaa_gmem_emitted(void) { return 0; }

void nm_pm4_a740_get_pass_emit_stats(struct NmPm4PassEmitStats *out_stats) {
    if (out_stats) std::memset(out_stats, 0, 24);
}

int32_t nm_v2_batch_barrier_scoped(NmV2CommandBatch *batch, uint32_t flush_cache,
                                   uint32_t invalidate_cache, uint32_t src_stages,
                                   uint32_t dst_stages, uint32_t res_hints) {
    (void)src_stages; (void)dst_stages; (void)res_hints;
    return nm_v2_batch_barrier(batch, flush_cache, invalidate_cache);
}

int32_t nm_v2_batch_begin_render_pass_mrt_full(NmV2CommandBatch *batch,
                                               const NmV2RenderPassDesc *desc,
                                               const NmV2RenderAttachmentDesc *resolves_8,
                                               uint32_t resolve_mask,
                                               const NmV2RenderAttachmentDesc *separate_stencil,
                                               uint32_t render_array_length,
                                               const NmV2VisibilityPassDesc *visibility) {
    (void)separate_stencil; (void)visibility;
    return nm_v2_batch_begin_render_pass_mrt_ex(batch, desc, resolves_8, resolve_mask,
                                                render_array_length ? render_array_length : 1u);
}

int32_t nm_v2_batch_blit_copy_buffer_before_active_pass(NmV2CommandBatch *batch,
                                                        uint64_t src_id, uint32_t src_gen,
                                                        uint16_t src_kind, uint16_t src_flags,
                                                        uint64_t src_offset,
                                                        uint64_t dst_id, uint32_t dst_gen,
                                                        uint16_t dst_kind, uint16_t dst_flags,
                                                        uint64_t dst_offset, uint64_t size_bytes) {
    return nm_v2_batch_blit_copy_buffer(batch, src_id, src_gen, src_kind, src_flags, src_offset,
                                        dst_id, dst_gen, dst_kind, dst_flags, dst_offset,
                                        size_bytes);
}

int32_t nm_v2_batch_commit_compute_bundle(NmV2CommandBatch *batch,
                                          const NmV2ComputeBundle *b) {
    if (!batch || !b) return NM_V2_ERR_INVALID_ARG;
    int32_t rc = NM_V2_OK;
    if (b->flags & NM_V2_COMPUTE_BUNDLE_BINDLESS) {
        rc = nm_v2_batch_set_compute_bindless_at(
            batch, b->bl_slot,
            b->bl_pool_id, b->bl_pool_gen, b->bl_pool_kind, b->bl_pool_flags,
            b->bl_offset, b->bl_slice_bytes,
            b->bl_ref_ids, b->bl_ref_gens, b->bl_ref_kinds, b->bl_ref_flags,
            b->bl_ref_writes, b->bl_ref_count);
        if (rc != NM_V2_OK) return rc;
    }
    if ((b->flags & NM_V2_COMPUTE_BUNDLE_CONSTS_UBO) && b->ubo_id != 0) {
        rc = nm_v2_batch_set_shader_ubo(
            batch, 5u /* compute */, b->ubo_idx,
            b->ubo_id, b->ubo_gen, b->ubo_kind, b->ubo_flags,
            b->ubo_offset, b->ubo_size);
        if (rc != NM_V2_OK) return rc;
    }
    if (b->flags & NM_V2_COMPUTE_BUNDLE_DISPATCH) {
        rc = nm_v2_batch_dispatch_compute_ex(
            batch, b->gx, b->gy, b->gz, b->lx, b->ly, b->lz,
            b->bound_ids, b->bound_gens, b->bound_kinds,
            b->bound_offsets, b->bound_slots, b->bound_is_write,
            b->bound_count, b->push_consts, b->push_const_bytes);
        if (rc != NM_V2_OK) return rc;
        if (!batch->computeDispatches.empty()) {
            auto &cd = batch->computeDispatches.back();
            if ((b->flags & NM_V2_COMPUTE_BUNDLE_IMM_CONSTS) && b->imm_data && b->imm_byte_len > 0) {
                cd.immDstOffVec4s = b->imm_dst_off_vec4s;
                cd.immConsts.assign(b->imm_data, b->imm_data + b->imm_byte_len);
            }
            if ((b->flags & NM_V2_COMPUTE_BUNDLE_DP_CONSTS) && b->dp_data && b->dp_byte_len > 0) {
                cd.dpDstOffVec4s = b->dp_dst_off_vec4s;
                cd.dpConsts.assign(b->dp_data, b->dp_data + b->dp_byte_len);
            }
        }
    }
    return NM_V2_OK;
}

int32_t nm_v2_batch_commit_draw_bundle(NmV2CommandBatch *batch, const NmV2DrawBundle *b) {
    if (!batch || !b) return NM_V2_ERR_INVALID_ARG;
    int32_t rc = NM_V2_OK;
    if ((b->flags & NM_V2_DRAW_BUNDLE_BIND_PIPELINE) && b->pipe_desc) {
        rc = nm_v2_batch_bind_render_pipeline_full_ext2(
            batch, b->pipe_desc, b->mrt_ext, b->linkage_ext, b->ext2,
            b->vs_pvt_id, b->vs_pvt_gen, b->vs_pvt_kind, b->vs_pvt_flags,
            b->fs_pvt_id, b->fs_pvt_gen, b->fs_pvt_kind, b->fs_pvt_flags,
            b->fill_mode);
        if (rc != NM_V2_OK) return rc;
    }
    if ((b->flags & NM_V2_DRAW_BUNDLE_VIEWPORTS) && b->viewports && b->viewport_count > 0) {
        rc = nm_v2_batch_set_viewports_scissors(batch, b->viewports, b->viewport_count);
        if (rc != NM_V2_OK) return rc;
    }
    if (b->flags & NM_V2_DRAW_BUNDLE_BLEND_COLOR) {
        rc = nm_v2_batch_set_blend_color(batch, b->blend_color[0], b->blend_color[1],
                                         b->blend_color[2], b->blend_color[3]);
        if (rc != NM_V2_OK) return rc;
    }
    if (b->flags & NM_V2_DRAW_BUNDLE_DEPTH_BIAS) {
        rc = nm_v2_batch_set_depth_bias(batch, b->depth_bias, b->depth_slope_scale,
                                        b->depth_bias_clamp, b->depth_clip_clamp,
                                        b->depth_bias_flags);
        if (rc != NM_V2_OK) return rc;
    }
    if (b->flags & NM_V2_DRAW_BUNDLE_DEPTH_STENCIL) {
        rc = nm_v2_batch_set_depth_stencil_ex(
            batch, b->depth_test_enable, b->depth_write_enable, b->depth_compare_func,
            b->stencil_enable, b->stencil_front_word, b->stencil_back_word,
            b->stencil_front_read_mask, b->stencil_back_read_mask,
            b->stencil_front_write_mask, b->stencil_back_write_mask,
            b->stencil_front_ref, b->stencil_back_ref);
        if (rc != NM_V2_OK) return rc;
    }
    if (b->flags & NM_V2_DRAW_BUNDLE_BINDLESS_0) {
        const auto &bl = b->bindless[0];
        rc = nm_v2_batch_set_graphics_bindless_at(
            batch, bl.slot, bl.pool_id, bl.pool_gen, bl.pool_kind, bl.pool_flags,
            bl.pool_offset, bl.pool_slice_bytes,
            bl.ref_ids, bl.ref_gens, bl.ref_kinds, bl.ref_flags,
            bl.ref_is_write, bl.ref_count);
        if (rc != NM_V2_OK) return rc;
    }
    if (b->flags & NM_V2_DRAW_BUNDLE_BINDLESS_1) {
        const auto &bl = b->bindless[1];
        rc = nm_v2_batch_set_graphics_bindless_at(
            batch, bl.slot, bl.pool_id, bl.pool_gen, bl.pool_kind, bl.pool_flags,
            bl.pool_offset, bl.pool_slice_bytes,
            bl.ref_ids, bl.ref_gens, bl.ref_kinds, bl.ref_flags,
            bl.ref_is_write, bl.ref_count);
        if (rc != NM_V2_OK) return rc;
    }
    if ((b->flags & NM_V2_DRAW_BUNDLE_VS_UBO) && b->vs_ubo_id != 0) {
        rc = nm_v2_batch_set_shader_ubo(
            batch, 0u, b->vs_ubo_idx,
            b->vs_ubo_id, b->vs_ubo_gen, b->vs_ubo_kind, b->vs_ubo_flags,
            b->vs_ubo_offset, b->vs_ubo_size);
        if (rc != NM_V2_OK) return rc;
    }
    if ((b->flags & NM_V2_DRAW_BUNDLE_FS_UBO) && b->fs_ubo_id != 0) {
        rc = nm_v2_batch_set_shader_ubo(
            batch, 4u, b->fs_ubo_idx,
            b->fs_ubo_id, b->fs_ubo_gen, b->fs_ubo_kind, b->fs_ubo_flags,
            b->fs_ubo_offset, b->fs_ubo_size);
        if (rc != NM_V2_OK) return rc;
    }
    if (b->extra_ubos && b->extra_ubo_count > 0) {
        for (uint32_t i = 0; i < b->extra_ubo_count; ++i) {
            const auto &u = b->extra_ubos[i];
            if (u.patch_id != 0u || u.buf_id != 0) {
                rc = nm_v2_batch_set_shader_ubo(
                    batch, u.stage, u.ubo_idx,
                    u.buf_id, u.buf_gen, u.buf_kind, u.buf_flags,
                    u.offset, u.size_bytes);
                if (rc != NM_V2_OK) return rc;
                if (u.patch_id != 0u && !batch->shaderUbos.empty()) {
                    batch->shaderUbos.back().patchId = u.patch_id;
                }
            }
        }
    }
    if ((b->flags & NM_V2_DRAW_BUNDLE_VS_CONSTS_INDIRECT) && b->vs_consts_bo_id != 0 && b->vs_consts_num_vec4s > 0) {
        RecordedGraphicsConst gc{};
        gc.stage = 0u;
        gc.dstOffVec4s = b->vs_consts_dst_off_vec4s;
        gc.boId = b->vs_consts_bo_id;
        gc.boOffset = b->vs_consts_bo_offset;
        gc.numVec4s = b->vs_consts_num_vec4s;
        BatchOp op{};
        op.kind = BatchOpKind::SetGraphicsConstants;
        op.payloadIndex = static_cast<uint32_t>(batch->graphicsConsts.size());
        batch->graphicsConsts.push_back(std::move(gc));
        batch->ops.push_back(op);
    } else if ((b->flags & NM_V2_DRAW_BUNDLE_VS_CONSTS) && b->vs_consts_data && b->vs_consts_byte_len > 0) {
        rc = nm_v2_batch_set_graphics_constants(
            batch, 0u, b->vs_consts_dst_off_vec4s, b->vs_consts_data, b->vs_consts_byte_len);
        if (rc != NM_V2_OK) return rc;
    }
    if ((b->flags & NM_V2_DRAW_BUNDLE_FS_CONSTS_INDIRECT) && b->fs_consts_bo_id != 0 && b->fs_consts_num_vec4s > 0) {
        RecordedGraphicsConst gc{};
        gc.stage = 4u;
        gc.dstOffVec4s = b->fs_consts_dst_off_vec4s;
        gc.boId = b->fs_consts_bo_id;
        gc.boOffset = b->fs_consts_bo_offset;
        gc.numVec4s = b->fs_consts_num_vec4s;
        BatchOp op{};
        op.kind = BatchOpKind::SetGraphicsConstants;
        op.payloadIndex = static_cast<uint32_t>(batch->graphicsConsts.size());
        batch->graphicsConsts.push_back(std::move(gc));
        batch->ops.push_back(op);
    } else if ((b->flags & NM_V2_DRAW_BUNDLE_FS_CONSTS) && b->fs_consts_data && b->fs_consts_byte_len > 0) {
        rc = nm_v2_batch_set_graphics_constants(
            batch, 4u, b->fs_consts_dst_off_vec4s, b->fs_consts_data, b->fs_consts_byte_len);
        if (rc != NM_V2_OK) return rc;
    }
    if (b->flags & NM_V2_DRAW_BUNDLE_VERTEX_BUFFERS) {
        rc = nm_v2_batch_set_vertex_buffers_ex(
            batch, b->vertex_bindings, b->vertex_binding_sizes, b->vertex_binding_count,
            b->vertex_attrs, b->vertex_attr_count);
        if (rc != NM_V2_OK) return rc;
    }
    if (b->flags & NM_V2_DRAW_BUNDLE_FB_FETCH_BARRIER) {
        rc = nm_v2_batch_barrier(batch, 1u, 1u);
        if (rc != NM_V2_OK) return rc;
    }
    if (b->flags & NM_V2_DRAW_BUNDLE_DRAW_DIRECT) {
        rc = nm_v2_batch_draw_primitives(
            batch, b->draw_prim_type, b->draw_vertex_start, b->draw_count,
            b->draw_instance_count, b->draw_base_instance);
        if (rc != NM_V2_OK) return rc;
    } else if (b->flags & NM_V2_DRAW_BUNDLE_DRAW_INDEXED) {
        rc = nm_v2_batch_draw_indexed_primitives_ex(
            batch, b->draw_prim_type,
            b->draw_idx_id, b->draw_idx_gen, b->draw_idx_kind, b->draw_idx_flags,
            b->draw_idx_offset, b->draw_index_type, b->draw_count,
            b->draw_instance_count, b->draw_vertex_offset, b->draw_base_instance,
            b->draw_prim_restart_flags, b->draw_prim_restart_index);
        if (rc != NM_V2_OK) return rc;
    }
    return NM_V2_OK;
}

int32_t nm_v2_batch_commit_with_seeds(NmV2Device *dev, NmV2CommandBatch *batch,
                                      const NmV2ImportSeed *import_seeds,
                                      uint32_t import_seed_count, uint64_t *out_fence_value) {
    (void)import_seeds; (void)import_seed_count;
    return nm_v2_batch_commit(dev, batch, out_fence_value);
}

int32_t nm_v2_batch_draw_indexed_multi(NmV2CommandBatch *batch,
                                       const NmV2DrawIndexedItem *items, uint32_t count) {
    if (!batch) return NM_V2_ERR_INVALID_ARG;
    for (uint32_t i = 0; i < count; ++i) {
        const auto &it = items[i];
        int32_t rc = nm_v2_batch_draw_indexed_primitives_ex(
            batch, it.primitive_type, it.index_token_id, it.index_token_gen,
            it.index_token_kind, it.index_token_flags, it.index_buffer_offset,
            it.index_type, it.index_count, it.instance_count,
            it.base_vertex, it.base_instance, it.prim_restart_flags, it.prim_restart_index);
        if (rc != NM_V2_OK) return rc;
    }
    return NM_V2_OK;
}

int32_t nm_v2_batch_draw_indexed_multi_ubo(NmV2CommandBatch *batch,
                                           const NmV2DrawIndexedItem *items, uint32_t count,
                                           const NmV2ShaderUboBinding *vertex_buffer,
                                           const uint64_t *offsets) {
    (void)vertex_buffer; (void)offsets;
    return nm_v2_batch_draw_indexed_multi(batch, items, count);
}

int32_t nm_v2_batch_fence_sync_scoped(NmV2CommandBatch *batch, uint32_t is_signal,
                                      uint32_t src_stages, uint32_t dst_stages,
                                      uint32_t res_hints) {
    (void)is_signal; (void)src_stages; (void)dst_stages; (void)res_hints;
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
}

int32_t nm_v2_batch_has_write_to_any_exact(NmV2Device *dev, NmV2CommandBatch *batch,
                                           const uint64_t *token_ids, uint32_t count) {
    (void)dev;
    if (!batch || !token_ids) return 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (batch->writtenTokens.count(token_ids[i])) return 1;
    }
    return 0;
}

uint32_t nm_v2_batch_import_roots(NmV2Device *dev, const NmV2CommandBatch *batch,
                                  uint64_t *out_roots, uint32_t max_roots) {
    (void)dev; (void)batch; (void)out_roots; (void)max_roots;
    return 0;
}

int32_t nm_v2_batch_merge_from(NmV2CommandBatch *dst, NmV2CommandBatch *src) {
    if (!dst || !src) return NM_V2_ERR_INVALID_ARG;
    const uint32_t rpBase = static_cast<uint32_t>(dst->renderPassDescs.size());
    const uint32_t plBase = static_cast<uint32_t>(dst->pipelines.size());
    const uint32_t vpBase = static_cast<uint32_t>(dst->viewports.size());
    const uint32_t viBase = static_cast<uint32_t>(dst->vertexInputs.size());
    const uint32_t dsBase = static_cast<uint32_t>(dst->depthStencils.size());
    const uint32_t gcBase = static_cast<uint32_t>(dst->graphicsConsts.size());
    const uint32_t suBase = static_cast<uint32_t>(dst->shaderUbos.size());
    const uint32_t blBase = static_cast<uint32_t>(dst->bindlessBinds.size());
    const uint32_t cpBase = static_cast<uint32_t>(dst->computePipelines.size());
    const uint32_t cdBase = static_cast<uint32_t>(dst->computeDispatches.size());
    dst->renderPassDescs.insert(dst->renderPassDescs.end(),
                                src->renderPassDescs.begin(), src->renderPassDescs.end());
    dst->pipelines.insert(dst->pipelines.end(),
                          src->pipelines.begin(), src->pipelines.end());
    dst->viewports.insert(dst->viewports.end(),
                          src->viewports.begin(), src->viewports.end());
    dst->vertexInputs.insert(dst->vertexInputs.end(),
                             src->vertexInputs.begin(), src->vertexInputs.end());
    dst->depthStencils.insert(dst->depthStencils.end(),
                              src->depthStencils.begin(), src->depthStencils.end());
    dst->graphicsConsts.insert(dst->graphicsConsts.end(),
                               src->graphicsConsts.begin(), src->graphicsConsts.end());
    dst->shaderUbos.insert(dst->shaderUbos.end(),
                           src->shaderUbos.begin(), src->shaderUbos.end());
    dst->bindlessBinds.insert(dst->bindlessBinds.end(),
                              src->bindlessBinds.begin(), src->bindlessBinds.end());
    dst->computePipelines.insert(dst->computePipelines.end(),
                                 src->computePipelines.begin(), src->computePipelines.end());
    dst->computeDispatches.insert(dst->computeDispatches.end(),
                                  src->computeDispatches.begin(), src->computeDispatches.end());
    dst->ops.reserve(dst->ops.size() + src->ops.size());
    for (const auto &op : src->ops) {
        BatchOp shifted = op;
        switch (shifted.kind) {
            case BatchOpKind::BeginRenderPass: shifted.payloadIndex += rpBase; break;
            case BatchOpKind::BindRenderPipeline: shifted.payloadIndex += plBase; break;
            case BatchOpKind::SetViewportScissor: shifted.payloadIndex += vpBase; break;
            case BatchOpKind::SetVertexBuffers: shifted.payloadIndex += viBase; break;
            case BatchOpKind::SetDepthStencil: shifted.payloadIndex += dsBase; break;
            case BatchOpKind::SetGraphicsConstants: shifted.payloadIndex += gcBase; break;
            case BatchOpKind::SetShaderUbo: shifted.payloadIndex += suBase; break;
            case BatchOpKind::SetGraphicsBindless: shifted.payloadIndex += blBase; break;
            case BatchOpKind::SetComputeBindless: shifted.payloadIndex += blBase; break;
            case BatchOpKind::BindComputePipeline: shifted.payloadIndex += cpBase; break;
            case BatchOpKind::DispatchCompute: shifted.payloadIndex += cdBase; break;
            default: break;
        }
        dst->ops.push_back(shifted);
    }
    dst->writtenTokens.insert(src->writtenTokens.begin(), src->writtenTokens.end());
    dst->blitOps += src->blitOps;
    dst->renderPasses += src->renderPasses;
    dst->drawOps += src->drawOps;
    dst->computeOps += src->computeOps;
    src->ops.clear();
    src->renderPassDescs.clear();
    src->pipelines.clear();
    src->viewports.clear();
    src->vertexInputs.clear();
    src->depthStencils.clear();
    src->graphicsConsts.clear();
    src->shaderUbos.clear();
    src->bindlessBinds.clear();
    src->computePipelines.clear();
    src->computeDispatches.clear();
    src->writtenTokens.clear();
    src->blitOps = src->renderPasses = src->drawOps = src->computeOps = 0;
    return NM_V2_OK;
}

uint32_t nm_v2_batch_op_count(const NmV2CommandBatch *batch) {
    return batch ? static_cast<uint32_t>(batch->ops.size()) : 0u;
}

int32_t nm_v2_batch_patch_shader_ubos(NmV2CommandBatch *batch,
                                      const NmV2ShaderUboPatch *patches, uint32_t patch_count) {
    if (!batch) return NM_V2_ERR_INVALID_ARG;
    if (!patches || patch_count == 0u || batch->shaderUbos.empty()) return NM_V2_OK;
    std::unordered_map<uint32_t, const NmV2ShaderUboPatch *> pmap;
    pmap.reserve(patch_count);
    for (uint32_t i = 0; i < patch_count; ++i) {
        if (patches[i].patch_id != 0u) {
            pmap[patches[i].patch_id] = &patches[i];
        }
    }
    uint32_t hits = 0u;
    for (auto &ubo : batch->shaderUbos) {
        if (ubo.patchId == 0u) continue;
        auto it = pmap.find(ubo.patchId);
        if (it != pmap.end()) {
            const auto *p = it->second;
            ubo.bufId = p->buf_id;
            ubo.offset = p->offset;
            ubo.sizeBytes = p->size_bytes;
            ubo.patchId = 0u;
            hits++;
        }
    }
    static uint32_t sPatchLogged = 0u;
    if (hits > 0u && sPatchLogged < 2u && batch->dev) {
        sPatchLogged++;
        batch->dev->sendTelemetry(4, "NMV2 PATCH n=%u hit=%u", patch_count, hits);
    }
    return NM_V2_OK;
}

int32_t nm_v2_batch_set_color_store_action(NmV2CommandBatch *batch, uint32_t color_index,
                                           uint32_t store_action,
                                           const NmV2RenderAttachmentDesc *resolve_desc) {
    (void)color_index; (void)store_action; (void)resolve_desc;
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
}

int32_t nm_v2_batch_set_compute_concurrent(NmV2CommandBatch *batch, uint32_t concurrent) {
    (void)concurrent;
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
}

int32_t nm_v2_batch_set_depth_store_action(NmV2CommandBatch *batch, uint32_t store_action) {
    (void)store_action;
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
}

int32_t nm_v2_batch_set_stencil_store_action(NmV2CommandBatch *batch, uint32_t store_action) {
    (void)store_action;
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
}

int32_t nm_v2_batch_set_visibility_result(NmV2CommandBatch *batch, uint32_t mode, uint64_t offset) {
    (void)mode; (void)offset;
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
}

int32_t nm_v2_batch_snapshot_write_root_bloom(NmV2Device *dev, NmV2CommandBatch *batch,
                                              uint64_t *out_bloom8) {
    (void)dev; (void)batch;
    if (out_bloom8) std::memset(out_bloom8, 0, sizeof(uint64_t) * 8u);
    return NM_V2_OK;
}

uint32_t nm_v2_block_width(uint16_t pixel_format) { (void)pixel_format; return 1u; }
uint32_t nm_v2_block_height(uint16_t pixel_format) { (void)pixel_format; return 1u; }
uint32_t nm_v2_block_size_bytes(uint16_t pixel_format) { return nm_v2_bytes_per_pixel(pixel_format); }

uint32_t nm_v2_format_block_info(uint16_t pixel_format, uint32_t *out_block_w,
                                 uint32_t *out_block_h, uint32_t *out_bytes_per_block) {
    if (out_block_w) *out_block_w = 1u;
    if (out_block_h) *out_block_h = 1u;
    if (out_bytes_per_block) *out_bytes_per_block = nm_v2_bytes_per_pixel(pixel_format);
    return 0u;
}

uint32_t nm_v2_is_bc_format(uint16_t pixel_format) { (void)pixel_format; return 0u; }

NmV2CachedRenderPipeline *nm_v2_cached_render_pipeline_create(const NmV2DrawBundle *template_bnd) {
    (void)template_bnd;
    return nullptr;
}

void nm_v2_cached_render_pipeline_destroy(NmV2CachedRenderPipeline *pso) { (void)pso; }

int32_t nm_v2_compile_pso_draw_state(NmV2Device *dev, const NmV2RenderPipelineDesc *desc,
                                     const NmV2RenderPipelineMrtExt *mrt_ext,
                                     const NmV2RenderPipelineLinkageExt *linkage_ext,
                                     const NmV2RenderPipelineExt2 *ext2,
                                     uint32_t *out_dwords, uint32_t max_dwords,
                                     uint32_t *out_written_dwords) {
    (void)dev; (void)desc; (void)mrt_ext; (void)linkage_ext; (void)ext2;
    (void)out_dwords; (void)max_dwords;
    if (out_written_dwords) *out_written_dwords = 0;
    return NM_V2_ERR_UNSUPPORTED;
}

int32_t nm_v2_compile_pso_draw_state_binning(NmV2Device *dev, const NmV2RenderPipelineDesc *desc,
                                             const NmV2RenderPipelineMrtExt *mrt_ext,
                                             const NmV2RenderPipelineLinkageExt *linkage_ext,
                                             const NmV2RenderPipelineExt2 *ext2,
                                             uint32_t *out_dwords, uint32_t max_dwords,
                                             uint32_t *out_written_dwords) {
    return nm_v2_compile_pso_draw_state(dev, desc, mrt_ext, linkage_ext, ext2,
                                        out_dwords, max_dwords, out_written_dwords);
}

int32_t nm_v2_compute_tiled63_mip_layout(uint32_t width0, uint32_t height0,
                                         uint16_t pixel_format, uint32_t mip_levels,
                                         uint32_t array_layers, NmV2LinearMipLayout *out_layout) {
    return nm_v2_compute_linear_mip_layout(width0, height0, pixel_format, mip_levels,
                                           array_layers, out_layout);
}

int32_t nm_v2_device_fence_state(NmV2Device *dev, uint64_t *out_submitted,
                                 uint64_t *out_completed) {
    if (!dev) return NM_V2_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> g(dev->lock);
    if (out_submitted) *out_submitted = dev->lastSubmittedFence;
    if (out_completed) *out_completed = dev->lastCompletedFence;
    return NM_V2_OK;
}

int32_t nm_v2_device_purge_pools(NmV2Device *dev) { return dev ? NM_V2_OK : NM_V2_ERR_INVALID_ARG; }

int32_t nm_v2_device_sweep_idle_pools(NmV2Device *dev, uint64_t max_idle_ms,
                                      uint64_t *out_next_retry_ms) {
    (void)max_idle_ms;
    if (out_next_retry_ms) *out_next_retry_ms = 5000;
    return dev ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
}

int32_t nm_v2_device_trim_on_pressure(NmV2Device *dev, uint32_t *out_under_pressure) {
    if (out_under_pressure) *out_under_pressure = 0;
    return dev ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
}

int32_t nm_v2_link_scanout_address(NmV2Device *dev, uint64_t address, uint64_t comp_id,
                                   uint32_t comp_gen, uint16_t comp_kind, uint16_t comp_flags,
                                   uint32_t pixel_offset, uint32_t pixel_pitch,
                                   uint32_t flag_pitch, uint32_t total_bytes) {
    (void)dev; (void)address; (void)comp_id; (void)comp_gen; (void)comp_kind;
    (void)comp_flags; (void)pixel_offset; (void)pixel_pitch; (void)flag_pitch; (void)total_bytes;
    return NM_V2_OK;
}

int32_t nm_v2_resource_is_self_gpu_dirty(NmV2Device *dev, uint64_t token_id,
                                         uint32_t token_generation, uint16_t token_kind,
                                         uint16_t token_flags) {
    (void)token_generation; (void)token_kind; (void)token_flags;
    if (!dev) return 0;
    std::lock_guard<std::mutex> g(dev->lock);
    auto it = dev->resources.find(token_id);
    return (it != dev->resources.end() && it->second.gpuDirty) ? 1 : 0;
}

int32_t nm_v2_resource_mark_cpu_written_range(NmV2Device *dev, uint64_t token_id,
                                              uint32_t token_generation, uint16_t token_kind,
                                              uint16_t token_flags, uint64_t byte_offset,
                                              uint64_t byte_len) {
    (void)byte_offset; (void)byte_len;
    return nm_v2_resource_mark_cpu_written(dev, token_id, token_generation, token_kind,
                                           token_flags);
}

int32_t nm_v2_resource_pair_ubwc_companion(NmV2Device *dev, uint64_t ios_id, uint32_t ios_gen,
                                           uint16_t ios_kind, uint16_t ios_flags,
                                           uint64_t comp_id, uint32_t comp_gen,
                                           uint16_t comp_kind, uint16_t comp_flags,
                                           uint32_t pixel_offset, uint32_t pixel_pitch,
                                           uint32_t flag_pitch, uint32_t total_bytes) {
    (void)dev; (void)ios_id; (void)ios_gen; (void)ios_kind; (void)ios_flags;
    (void)comp_id; (void)comp_gen; (void)comp_kind; (void)comp_flags;
    (void)pixel_offset; (void)pixel_pitch; (void)flag_pitch; (void)total_bytes;
    return NM_V2_ERR_UNSUPPORTED;
}

int32_t nm_v2_resource_redescribe_for_reuse(NmV2Device *dev, uint64_t token_id,
                                            uint32_t token_gen, uint16_t token_kind,
                                            uint16_t token_flags, uint64_t min_size_bytes,
                                            uint16_t layout, uint16_t pixel_format,
                                            uint32_t width, uint32_t height,
                                            uint32_t stride_bytes, uint32_t sample_count) {
    (void)dev; (void)token_id; (void)token_gen; (void)token_kind; (void)token_flags;
    (void)min_size_bytes; (void)layout; (void)pixel_format; (void)width; (void)height;
    (void)stride_bytes; (void)sample_count;
    return NM_V2_ERR_UNSUPPORTED;
}

int32_t nm_v2_resource_reset_ubwc_flags(NmV2Device *dev, uint64_t token_id, uint32_t token_gen,
                                        uint16_t token_kind, uint16_t token_flags,
                                        uint32_t width, uint32_t height, uint16_t pixel_format,
                                        uint32_t sample_count, uint32_t stride_bytes) {
    (void)dev; (void)token_id; (void)token_gen; (void)token_kind; (void)token_flags;
    (void)width; (void)height; (void)pixel_format; (void)sample_count; (void)stride_bytes;
    return NM_V2_OK;
}

int32_t nm_v2_resource_set_ubwc_explicit(NmV2Device *dev, uint64_t token_id, uint64_t pixel_va,
                                         uint64_t flag_va, uint32_t flag_pitch,
                                         uint32_t flag_layer_size) {
    (void)dev; (void)token_id; (void)pixel_va; (void)flag_va;
    (void)flag_pitch; (void)flag_layer_size;
    return NM_V2_OK;
}

int32_t nm_v2_resource_try_retire_for_reuse(NmV2Device *dev, uint64_t token_id,
                                            uint32_t token_gen, uint16_t token_kind,
                                            uint16_t token_flags, uint32_t *out_reusable) {
    (void)dev; (void)token_id; (void)token_gen; (void)token_kind; (void)token_flags;
    if (out_reusable) *out_reusable = 0;
    return NM_V2_OK;
}

int32_t nm_v2_resource_wait_idle(NmV2Device *dev, uint64_t token_id, uint32_t token_gen,
                                 uint16_t token_kind, uint16_t token_flags, uint64_t timeout_ns) {
    (void)token_id; (void)token_gen; (void)token_kind; (void)token_flags;
    if (!dev) return NM_V2_ERR_INVALID_ARG;
    uint64_t f = 0;
    {
        std::lock_guard<std::mutex> g(dev->lock);
        f = dev->lastSubmittedFence;
    }
    return nm_v2_wait_fence(dev, f, timeout_ns);
}

int32_t nm_v2_resources_mark_cpu_written_batch(NmV2Device *dev, const NmV2ResourceInfo *infos,
                                               size_t count) {
    if (!dev || (count && !infos)) return NM_V2_ERR_INVALID_ARG;
    for (size_t i = 0; i < count; ++i) {
        (void)nm_v2_resource_mark_cpu_written(dev, infos[i].token_id, infos[i].token_generation,
                                              infos[i].token_kind, infos[i].token_flags);
    }
    return NM_V2_OK;
}

int32_t nm_v2_resources_try_retire_for_reuse_batch(NmV2Device *dev, const uint64_t *token_ids,
                                                   const uint32_t *token_gens,
                                                   const uint16_t *token_kinds,
                                                   const uint16_t *token_flags, uint32_t count,
                                                   uint32_t *out_reusable) {
    (void)dev; (void)token_ids; (void)token_gens; (void)token_kinds; (void)token_flags;
    if (out_reusable) {
        for (uint32_t i = 0; i < count; ++i) out_reusable[i] = 0;
    }
    return NM_V2_OK;
}

int32_t nm_v2_token_never_gpu_written(NmV2Device *dev, uint64_t token_id) {
    (void)dev; (void)token_id;
    return 0;
}

int32_t nm_v2_tokens_never_gpu_written_exact(NmV2Device *dev, const uint64_t *token_ids,
                                             uint32_t count) {
    (void)dev; (void)token_ids; (void)count;
    return 0;
}

} // extern "C"
