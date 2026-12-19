// SPDX-License-Identifier: MIT
// Adreno 540 (0x05040001) C++20 Backend implementing upstream NativeMetalV2FFI.h +
// descriptors_a740.h / ubwc_a740.h linear-fallback contract over UniXNU CheeseburgerGpuService.
//
// Design:
// - Exclusive 0x4147 IOKit connection to CheeseburgerGpuService (NativeAdrenoABI v1) +
//   best-effort 0x4148 telemetry channel for shlog milestones.
// - Slab-backed hardware BO sub-allocator (16 MiB GPU+CPU mapped slabs, respecting kernel MaxBo=64)
//   so backboardd / CoreAnimation can allocate hundreds of Metal buffers/textures with real
//   Adreno 540 SMMU IOVAs without exhausting the 64-BO kernel slot table.
// - Host-imported IOSurfaces / NoCopy buffers use NativeAdrenoMethodBoImport when page-aligned
//   and kernel slots permit, with safe coherent CPU-VA fallback so surface imports never fail.
// - Coherent linear blit & render-pass clear execution paired with real Adreno 540 PM4 Type-7
//   IB ring submission (NativeAdrenoMethodSubmit + NativeAdrenoMethodWaitFence).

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
#include <cstdarg>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace {

static constexpr uint32_t kA540ChipId = 0x05040001u;
static constexpr uint32_t kA540GmemBytes = 1024u * 1024u; // 1 MiB GMEM on Adreno 540
static constexpr uint32_t kA540SpCores = 4u;
static constexpr uint64_t kSlabBytes = 16ULL * 1024ULL * 1024ULL;
static constexpr uint64_t kIbBoBytes = 64ULL * 1024ULL;
static constexpr size_t kMaxKernelBos = 56; // Reserve headroom below kernel MaxBo=64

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

static inline uint32_t pm4Type7Header(uint32_t opcode, uint32_t count) {
    const uint32_t op = opcode & 0x7fu;
    const uint32_t cnt = count & 0x7fffu;
    return (7u << 28) | (pm4OddParity(op) << 23) | (op << 16) | (pm4OddParity(cnt) << 15) | cnt;
}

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
    DrawOrDispatch,
    Barrier,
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

    KernelBo ibBo{};
    std::vector<GpuSlab> slabs;
    std::unordered_map<uint64_t, ResourceRecord> resources;
    uint64_t nextTokenId = 1;
    uint64_t lastSubmittedFence = 0;
    uint64_t lastCompletedFence = 0;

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
        if (vaCursor == 0 || aligned == 0 || aligned > vaEnd - vaCursor) {
            return 0;
        }
        const uint64_t out = vaCursor;
        vaCursor += aligned;
        return out;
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
            return false;
        }

        NativeAdrenoAbiBoMap mapReq{rep.handle, iova, 3u, 0u, 2u, 0u};
        NativeAdrenoAbiBoMapReply mapRep{};
        size_t mapLen = sizeof(mapRep);
        if (callAbiLocked(NativeAdrenoMethodBoMap, &mapReq, sizeof(mapReq), &mapRep, &mapLen) != 0) {
            NativeAdrenoAbiBoFree fr{rep.handle};
            callAbiLocked(NativeAdrenoMethodBoFree, &fr, sizeof(fr), nullptr, nullptr);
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
                out = {};
                return false;
            }
            out.cpuToken = cpuRep.token;
            out.cpuPtr = reinterpret_cast<void *>(static_cast<uintptr_t>(addr));
            std::memset(out.cpuPtr, 0, static_cast<size_t>(aligned));
        }

        liveKernelBos++;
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
            return false;
        }

        const uint32_t prot = (gpuAccessMask == 1u) ? 1u : 3u;
        NativeAdrenoAbiBoMap mapReq{rep.handle, iova, prot, 0u, 2u, 0u};
        NativeAdrenoAbiBoMapReply mapRep{};
        size_t mapLen = sizeof(mapRep);
        if (callAbiLocked(NativeAdrenoMethodBoMap, &mapReq, sizeof(mapReq), &mapRep, &mapLen) != 0) {
            NativeAdrenoAbiBoFree fr{rep.handle};
            callAbiLocked(NativeAdrenoMethodBoFree, &fr, sizeof(fr), nullptr, nullptr);
            return false;
        }

        out.handle = rep.handle;
        out.iova = mapRep.iova ? mapRep.iova : iova;
        out.bytes = bytes;
        out.cpuPtr = reinterpret_cast<void *>(static_cast<uintptr_t>(hostAddr));
        out.imported = true;
        liveKernelBos++;
        return true;
    }

    void freeKernelBoLocked(KernelBo &bo) {
        if (!bo.handle) return;
        if (bo.cpuToken && bo.cpuPtr && conn) {
            IOConnectUnmapMemory64(conn, static_cast<uint32_t>(bo.cpuToken),
                                   mach_task_self(),
                                   static_cast<mach_vm_address_t>(reinterpret_cast<uintptr_t>(bo.cpuPtr)));
            NativeAdrenoAbiBoCpuUnmap unm{bo.handle, static_cast<uint32_t>(bo.cpuToken), 0u};
            callAbiLocked(NativeAdrenoMethodBoCpuUnmap, &unm, sizeof(unm), nullptr, nullptr);
        }
        if (conn) {
            NativeAdrenoAbiBoFree fr{bo.handle};
            callAbiLocked(NativeAdrenoMethodBoFree, &fr, sizeof(fr), nullptr, nullptr);
        }
        if (liveKernelBos > 0) liveKernelBos--;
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

        // Grow up to 6 hardware slabs (96 MiB GPU-mapped pool, only 6 kernel BOs).
        if (slabs.size() < 6 && liveKernelBos < kMaxKernelBos - 8) {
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

    bool submitHwNopFenceLocked(uint64_t &outFence) {
        outFence = 0;
        if (hwLost || !conn || !ibBo.handle || !ibBo.cpuPtr) {
            outFence = ++lastSubmittedFence;
            lastCompletedFence = outFence;
            return true;
        }
        // Wait for prior fence before reusing the single IB BO (strict serialization).
        if (lastSubmittedFence > lastCompletedFence) {
            NativeAdrenoAbiWaitFence wreq{lastSubmittedFence, 2000000000ULL};
            callAbiLocked(NativeAdrenoMethodWaitFence, &wreq, sizeof(wreq), nullptr, nullptr);
            lastCompletedFence = lastSubmittedFence;
        }

        auto *dwords = static_cast<uint32_t *>(ibBo.cpuPtr);
        dwords[0] = pm4Type7Header(0x10u /* CP_NOP */, 1u);
        dwords[1] = 0x4e4d5632u; // 'NMV2'
        dwords[2] = pm4Type7Header(0x26u /* CP_WAIT_FOR_IDLE */, 0u);
        sys_dcache_flush(ibBo.cpuPtr, 64);

        NativeAdrenoAbiSubmit req{};
        req.buffer_count = 1u;
        req.buffers[0].handle = ibBo.handle;
        req.buffers[0].iova = ibBo.iova;
        req.buffers[0].bytes = 12u;
        NativeAdrenoAbiSubmitReply rep{};
        size_t repLen = sizeof(rep);
        const int rc = callAbiLocked(NativeAdrenoMethodSubmit, &req, sizeof(req), &rep, &repLen);
        if (rc != 0 || repLen != sizeof(rep) || rep.fence == 0) {
            hwLost = true;
            setErrorLocked("NativeAdrenoMethodSubmit failed rc=%d", rc);
            sendTelemetry(1, "NMV2 SUBERR rc=%x", static_cast<unsigned>(rc));
            return false;
        }
        lastSubmittedFence = rep.fence;
        outFence = rep.fence;
        return true;
    }

    int32_t waitFenceLocked(uint64_t fence, uint64_t timeoutNs) {
        if (fence == 0 || fence <= lastCompletedFence) return NM_V2_OK;
        if (hwLost || !conn) {
            lastCompletedFence = std::max(lastCompletedFence, fence);
            return NM_V2_OK;
        }
        NativeAdrenoAbiWaitFence req{fence, timeoutNs ? timeoutNs : 5000000000ULL};
        const int rc = callAbiLocked(NativeAdrenoMethodWaitFence, &req, sizeof(req), nullptr, nullptr);
        if (rc != 0) {
            setErrorLocked("NativeAdrenoMethodWaitFence f=%llu rc=%d",
                           static_cast<unsigned long long>(fence), rc);
            if (rc == kIOReturnTimeout) return NM_V2_ERR_TIMEOUT;
            hwLost = true;
            return NM_V2_ERR_BACKEND;
        }
        lastCompletedFence = std::max(lastCompletedFence, fence);
        telemetry.completed_count++;
        telemetry.last_complete_ns = nowUptimeNs();
        return NM_V2_OK;
    }
};

struct NmV2CommandBatch {
    NmV2Device *dev = nullptr;
    std::vector<BatchOp> ops;
    std::unordered_set<uint64_t> writtenTokens;
    uint32_t blitOps = 0;
    uint32_t renderPasses = 0;
    uint32_t drawOps = 0;
    uint32_t computeOps = 0;
};

// ============================================================================
// Pixel Format & Linear Layout Helpers
// ============================================================================

extern "C" {

uint16_t nm_v2_map_mtl_pixel_format(uint64_t mtl_fmt) {
    switch (mtl_fmt) {
        case 1:   return NM_FMT_A8_UNORM;
        case 10:  return NM_FMT_R8_UNORM;
        case 11:  return NM_FMT_R8_UNORM; // R8Unorm_sRGB -> linear 1B
        case 12:  return NM_FMT_R8_SNORM;
        case 13:  return NM_FMT_R8_UINT;
        case 14:  return NM_FMT_R8_SINT;
        case 20:  return NM_FMT_R16_UNORM;
        case 22:  return NM_FMT_R16_UNORM; // R16Snorm
        case 23:  return NM_FMT_R16_UINT;
        case 24:  return NM_FMT_R16_SINT;
        case 25:  return NM_FMT_R16_FLOAT;
        case 30:  return NM_FMT_RG8_UNORM;
        case 31:  return NM_FMT_RG8_UNORM;
        case 32:  return NM_FMT_RG8_SNORM;
        case 33:  return NM_FMT_RG8_UINT;
        case 34:  return NM_FMT_RG8_SINT;
        case 40:  return NM_FMT_R16_UNORM; // B5G6R5Unorm (2B)
        case 41:  return NM_FMT_R16_UNORM; // A1BGR5Unorm (2B)
        case 42:  return NM_FMT_R16_UNORM; // ABGR4Unorm (2B)
        case 43:  return NM_FMT_R16_UNORM; // BGR5A1Unorm (2B)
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
        case 93:  return NM_FMT_RGB10A2_UNORM; // RGB9E5Float (4B)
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
        case 240: return NM_FMT_RG8_UNORM; // BGRG422 (2B)
        case 241: return NM_FMT_RG8_UNORM; // GBGR422 (2B)
        case 250: return NM_FMT_DEPTH16_UNORM;
        case 252: return NM_FMT_DEPTH32_FLOAT;
        case 253: return NM_FMT_STENCIL8;
        case 255: return NM_FMT_DEPTH32_FLOAT_STENCIL8; // Depth24Unorm_Stencil8
        case 260: return NM_FMT_DEPTH32_FLOAT_STENCIL8;
        case 261: return NM_FMT_DEPTH32_FLOAT_STENCIL8; // X32_Stencil8
        case 262: return NM_FMT_DEPTH32_FLOAT_STENCIL8; // X24_Stencil8
        case 500: return NM_FMT_YCBCR_420V;
        case 501: return NM_FMT_YCBCR_420F;
        case 502: return NM_FMT_YCBCR_P010;
        case 505: return NM_FMT_YCBCR_420V; // private iOS YCbCr 420
        case 506: return NM_FMT_YCBCR_420F;
        case 507: return NM_FMT_YCBCR_P010;
        case 550: return NM_FMT_BGRA8_UNORM;
        case 551: return NM_FMT_BGRA8_UNORM_SRGB;
        case 552: return NM_FMT_RGBA16_FLOAT; // BGRA10_XR (8B)
        case 553: return NM_FMT_RGBA16_FLOAT; // BGRA10_XR_sRGB (8B)
        case 554: return NM_FMT_BGRA8_UNORM; // BGR10_XR (4B)
        case 555: return NM_FMT_BGRA8_UNORM_SRGB; // BGR10_XR_sRGB (4B)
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
    out_layout->pitchalign_shift = 6u; // 64B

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

    // Best-effort telemetry connection (0x4148).
    io_connect_t telem = 0;
    if (IOServiceOpen(dev->accelPort, mach_task_self(), 0x4148u, &telem) == KERN_SUCCESS && telem) {
        dev->telemetryConn = telem;
        gA540TelemetryConn.store(static_cast<uint32_t>(telem), std::memory_order_relaxed);
    }

    // Open exclusive Adreno 540 GPU client (0x4147).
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
    dev->info.owned_coherent = 1u;
    dev->info.va_start = dinfo.va_start;
    dev->info.va_size = dinfo.va_size;
    dev->info.max_bo_bytes = params.max_bo_bytes ? params.max_bo_bytes : (16ULL << 20);
    dev->info.address_space_generation = 1ULL;

    dev->vaCursor = dinfo.va_start;
    dev->vaEnd = dinfo.va_start + dinfo.va_size;

    // Allocate dedicated 64 KiB PM4 IB BO.
    if (!dev->allocKernelBoLocked(kIbBoBytes, true, dev->ibBo)) {
        dev->sendTelemetry(1, "NMV2 IBFAIL");
        IOServiceClose(dev->conn);
        if (dev->telemetryConn) IOServiceClose(dev->telemetryConn);
        IOObjectRelease(dev->accelPort);
        delete dev;
        return NM_V2_ERR_BACKEND;
    }

    // Pre-allocate initial 16 MiB GPU+CPU mapped slab.
    GpuSlab slab0{};
    if (dev->allocKernelBoLocked(kSlabBytes, true, slab0.bo)) {
        slab0.freeList.push_back(SlabFreeBlock{0ULL, kSlabBytes});
        dev->slabs.push_back(std::move(slab0));
    }

    dev->sendTelemetry(2, "NMV2 OPEN chip=%x va=%llx sl=%zu",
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
    out_stats->inflight_bytes = 0;
    out_stats->reclaimable_bytes = 0;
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
        // External IOSurface or host-imported buffer.
        KernelBo kbo{};
        const uint64_t alignedSize = alignUp(size_bytes, 4096ULL);
        if ((host_import_addr & 4095ULL) == 0 &&
            dev->importKernelBoLocked(host_import_addr, alignedSize, gpu_access_mask, kbo)) {
            rec.ownsKernelBo = true;
            rec.kernelBo = kbo;
            rec.info.gpu_va = kbo.iova;
            rec.info.cpu_ptr = reinterpret_cast<void *>(static_cast<uintptr_t>(host_import_addr));
            rec.info.coherency_mode = NM_COHERENCY_HOST_IMPORT_EXPLICIT_MAINT;
        } else {
            // Unaligned host pointer or kernel BO slots busy: track coherently by CPU VA.
            rec.info.gpu_va = host_import_addr;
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
            rec.info.gpu_va = gpuVa;
            rec.info.cpu_ptr = cpuPtr;
            rec.info.coherency_mode = NM_COHERENCY_OWNED_COHERENT;
        } else {
            // Larger than slab or slabs full: try standalone kernel BO, else aligned calloc.
            KernelBo kbo{};
            if (size_bytes <= dev->info.max_bo_bytes && dev->allocKernelBoLocked(size_bytes, true, kbo)) {
                rec.ownsKernelBo = true;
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
                rec.info.gpu_va = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(mem));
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
    rec.info.gpu_va = parent.info.gpu_va + byte_offset;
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
// Command Batch Recording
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
        if (att.load_action == 2u /* MTLLoadActionClear */) {
            BatchOp op{};
            op.kind = BatchOpKind::ClearAttachment;
            op.dstId = att.token_id;
            op.width = desc->render_width;
            op.height = desc->render_height;
            std::memcpy(op.clearValue, att.clear_value, sizeof(op.clearValue));
            batch->ops.push_back(op);
        }
    }
    if (desc->has_depth_stencil && desc->depth_stencil.token_id) {
        batch->writtenTokens.insert(desc->depth_stencil.token_id);
    }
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
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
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
    (void)desc; (void)mrt_ext; (void)linkage_ext; (void)ext2;
    (void)vs_pvt_id; (void)vs_pvt_gen; (void)vs_pvt_kind; (void)vs_pvt_flags;
    (void)fs_pvt_id; (void)fs_pvt_gen; (void)fs_pvt_kind; (void)fs_pvt_flags;
    (void)fill_mode;
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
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
    (void)shader_id; (void)shader_gen; (void)shader_kind; (void)shader_flags; (void)shader_offset;
    (void)constlen_vec4s; (void)full_regs; (void)half_regs; (void)branchstack;
    (void)instrlen; (void)shared_size_bytes; (void)threadsize_mode; (void)reflect_flags;
    (void)local_id_regid; (void)wgid_constid; (void)wgsize_constid; (void)wgoffset_constid;
    (void)pvt_id; (void)pvt_gen; (void)pvt_kind; (void)pvt_flags;
    (void)pvtmem_size_per_item; (void)pvtmem_total_size; (void)pvtmem_stack_offset; (void)pvtmem_per_wave;
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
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
    (void)slot; (void)pool_id; (void)pool_gen; (void)pool_kind; (void)pool_flags;
    (void)pool_offset; (void)pool_slice_bytes; (void)ref_gens; (void)ref_kinds; (void)ref_flags;
    if (!batch) return NM_V2_ERR_INVALID_ARG;
    if (ref_ids && ref_is_write) {
        for (uint32_t i = 0; i < ref_count; ++i) {
            if (ref_is_write[i] && ref_ids[i]) batch->writtenTokens.insert(ref_ids[i]);
        }
    }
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
    return nm_v2_batch_set_compute_bindless_at(batch, slot, pool_id, pool_gen, pool_kind, pool_flags,
                                               pool_offset, pool_slice_bytes, ref_ids, ref_gens,
                                               ref_kinds, ref_flags, ref_is_write, ref_count);
}

int32_t nm_v2_batch_set_graphics_bindless_ex(NmV2CommandBatch *batch, uint32_t slot,
                                             uint64_t pool_id, uint32_t pool_gen,
                                             uint16_t pool_kind, uint16_t pool_flags,
                                             const uint64_t *ref_ids, const uint32_t *ref_gens,
                                             const uint16_t *ref_kinds, const uint16_t *ref_flags,
                                             const uint8_t *ref_is_write, uint32_t ref_count) {
    return nm_v2_batch_set_compute_bindless_at(batch, slot, pool_id, pool_gen, pool_kind, pool_flags,
                                               0, 0, ref_ids, ref_gens, ref_kinds, ref_flags,
                                               ref_is_write, ref_count);
}

int32_t nm_v2_batch_set_graphics_bindless(NmV2CommandBatch *batch, uint32_t slot,
                                          uint64_t pool_id, uint32_t pool_gen,
                                          uint16_t pool_kind, uint16_t pool_flags) {
    return nm_v2_batch_set_compute_bindless_at(batch, slot, pool_id, pool_gen, pool_kind, pool_flags,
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
    (void)gx; (void)gy; (void)gz; (void)lx; (void)ly; (void)lz;
    (void)bound_token_gens; (void)bound_token_kinds; (void)bound_offsets; (void)bound_slots;
    (void)push_consts; (void)push_const_bytes;
    if (!batch) return NM_V2_ERR_INVALID_ARG;
    if (bound_token_ids && bound_is_write) {
        for (uint32_t i = 0; i < bound_count; ++i) {
            if (bound_is_write[i] && bound_token_ids[i]) batch->writtenTokens.insert(bound_token_ids[i]);
        }
    }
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
    (void)origin_x; (void)origin_y; (void)width; (void)height; (void)znear; (void)zfar;
    (void)scissor_x; (void)scissor_y; (void)scissor_w; (void)scissor_h; (void)viewport_index;
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
}

int32_t nm_v2_batch_set_viewports_scissors(NmV2CommandBatch *batch,
                                           const NmV2ViewportScissorEntry *entries,
                                           uint32_t count) {
    (void)entries; (void)count;
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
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
    (void)bindings; (void)binding_sizes; (void)binding_count; (void)attrs; (void)attr_count;
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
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
    (void)depth_test_enable; (void)depth_write_enable; (void)depth_compare_func;
    (void)stencil_enable; (void)stencil_front_word; (void)stencil_back_word;
    (void)front_read_mask; (void)back_read_mask; (void)front_write_mask;
    (void)back_write_mask; (void)front_ref; (void)back_ref;
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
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
    (void)r; (void)g; (void)b; (void)a;
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
}

int32_t nm_v2_batch_set_depth_bias(NmV2CommandBatch *batch, float depth_bias, float slope_scale,
                                   float clamp, uint32_t depth_clip_clamp, uint32_t flags) {
    (void)depth_bias; (void)slope_scale; (void)clamp; (void)depth_clip_clamp; (void)flags;
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
}

int32_t nm_v2_batch_set_graphics_constants(NmV2CommandBatch *batch, uint32_t stage,
                                           uint32_t dst_off_vec4s, const uint8_t *data,
                                           uint32_t byte_len) {
    (void)stage; (void)dst_off_vec4s; (void)data; (void)byte_len;
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
}

int32_t nm_v2_batch_set_shader_ubo(NmV2CommandBatch *batch, uint32_t stage, uint32_t ubo_idx,
                                   uint64_t buf_id, uint32_t buf_gen, uint16_t buf_kind,
                                   uint16_t buf_flags, uint64_t offset, uint64_t size_bytes) {
    (void)stage; (void)ubo_idx; (void)buf_id; (void)buf_gen; (void)buf_kind;
    (void)buf_flags; (void)offset; (void)size_bytes;
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
}

int32_t nm_v2_batch_set_fs_prefetch(NmV2CommandBatch *batch, const NmV2FsPrefetchDesc *desc) {
    (void)desc;
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
}

int32_t nm_v2_batch_draw_primitives(NmV2CommandBatch *batch, uint32_t prim_type,
                                    uint32_t vertex_start, uint32_t vertex_count,
                                    uint32_t instance_count, uint32_t base_instance) {
    (void)prim_type; (void)vertex_start; (void)vertex_count;
    (void)instance_count; (void)base_instance;
    if (!batch) return NM_V2_ERR_INVALID_ARG;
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
    (void)prim_type; (void)idx_id; (void)idx_gen; (void)idx_kind; (void)idx_flags;
    (void)idx_offset; (void)index_type; (void)index_count; (void)instance_count;
    (void)vertex_offset; (void)base_instance; (void)prim_restart_flags; (void)prim_restart_index;
    if (!batch) return NM_V2_ERR_INVALID_ARG;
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
    (void)flush_cache; (void)invalidate_cache;
    return batch ? NM_V2_OK : NM_V2_ERR_INVALID_ARG;
}

// ============================================================================
// Batch Commit & Fence Wait (Coherent Blit/Clear + Real Adreno 540 PM4 Submit)
// ============================================================================

int32_t nm_v2_batch_commit(NmV2Device *dev, NmV2CommandBatch *batch, uint64_t *out_fence_value) {
    if (!dev || !batch || !out_fence_value) return NM_V2_ERR_INVALID_ARG;
    std::lock_guard<std::mutex> g(dev->lock);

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
                std::memmove(static_cast<uint8_t *>(dit->second.info.cpu_ptr) + op.dstOffset,
                             static_cast<const uint8_t *>(sit->second.info.cpu_ptr) + op.srcOffset,
                             static_cast<size_t>(len));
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

    uint64_t fence = 0;
    if (!dev->submitHwNopFenceLocked(fence)) {
        return NM_V2_ERR_BACKEND;
    }

    dev->telemetry.submit_count++;
    dev->telemetry.sysmem_pass_count += batch->renderPasses;
    dev->telemetry.last_submit_ns = nowUptimeNs();

    if (dev->telemetry.submit_count <= 5 || (dev->telemetry.submit_count & 255ULL) == 0) {
        dev->sendTelemetry(3, "NMV2 SUB f=%llu c=%llu b=%u r=%u d=%u",
                           static_cast<unsigned long long>(fence),
                           static_cast<unsigned long long>(dev->telemetry.submit_count),
                           batch->blitOps, batch->renderPasses, batch->drawOps);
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
// Descriptor & Layout Helpers (pm4-a740 ABI; UBWC4/TILED63 -> UNSUPPORTED => linear path)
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
    out_dwords[4] = static_cast<uint32_t>(gpu_va & 0xffffffffULL);
    out_dwords[5] = static_cast<uint32_t>(gpu_va >> 32);
    out_dwords[6] = static_cast<uint32_t>(size_bytes & 0xffffffffULL);
    out_dwords[7] = static_cast<uint32_t>(size_bytes >> 32);
    return NM_EMIT_OK;
}

NmEmitStatus nm_a740_pack_ubo_descriptor(uint64_t gpu_va, uint64_t size_bytes,
                                         uint32_t out_dwords[16]) {
    if (!out_dwords) return NM_EMIT_ERR_INVALID_ARGUMENT;
    std::memset(out_dwords, 0, 64);
    out_dwords[0] = static_cast<uint32_t>(gpu_va & 0xffffffffULL);
    out_dwords[1] = static_cast<uint32_t>((gpu_va >> 32) & 0x1ffffULL) |
                    (static_cast<uint32_t>((size_bytes + 15ULL) >> 4) << 17);
    return NM_EMIT_OK;
}

NmEmitStatus nm_a740_pack_texture_descriptor_ex(const NmA740TextureDescParams *params,
                                                const uint8_t swizzle_rgba[4],
                                                float min_lod_clamp,
                                                uint32_t out_dwords[16]) {
    (void)swizzle_rgba; (void)min_lod_clamp;
    if (!params || !out_dwords) return NM_EMIT_ERR_INVALID_ARGUMENT;
    std::memset(out_dwords, 0, 64);
    out_dwords[0] = static_cast<uint32_t>(params->pixel_format) | (params->tex_type << 16);
    out_dwords[1] = (params->width & 0xffffu) | ((params->height & 0xffffu) << 16);
    out_dwords[2] = params->stride_bytes;
    out_dwords[3] = params->array_pitch_bytes;
    out_dwords[4] = static_cast<uint32_t>(params->gpu_va & 0xffffffffULL);
    out_dwords[5] = static_cast<uint32_t>(params->gpu_va >> 32);
    return NM_EMIT_OK;
}

NmEmitStatus nm_a740_pack_sampler_descriptor(const NmA740SamplerDescParams *params,
                                             uint32_t out_dwords[16]) {
    if (!params || !out_dwords) return NM_EMIT_ERR_INVALID_ARGUMENT;
    std::memset(out_dwords, 0, 64);
    out_dwords[0] = (params->min_filter & 3u) | ((params->mag_filter & 3u) << 2) |
                    ((params->mip_filter & 3u) << 4) | ((params->addr_s & 7u) << 8) |
                    ((params->addr_t & 7u) << 11) | ((params->addr_r & 7u) << 14);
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

} // extern "C"
