// SPDX-License-Identifier: MIT
// Port of UniXNU-sheng's exact GPU scanout hand-off loop (GpuScanoutClient.h +
// GpuScanoutPresenter.h + NativeMetalBridgePhase.h) for OnePlus 5 (cheeseburger)
// iOS 16.7.16 (NGP_BGRX8888). Uses the hand-off-only 0x4148 connection, the
// 'NTNL' tunnel selector with methods 0x7000..0x7003, and scanout memory type
// 0x5343 (flags 0x101: kIOMapAnywhere | kIOMapInhibitCache).
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <atomic>
#include "NativeAdrenoABI.h"
#include "NativeGOPWire.h"

namespace {

constexpr uint32_t kOpenTypeHandoff = 0x4148u;
constexpr uint32_t kTunnelMagic = 0x4e544e4cu;
constexpr uint32_t kTunnelProbe = 0xffffffffu;
constexpr uint32_t kHandoffBase = 0x7000u;
constexpr uint32_t kScanoutMemType = 0x5343u;
constexpr uint32_t kScanoutMapFlags = 0x401u; // kIOMapAnywhere | kIOMapWriteCombineCache

struct ScanoutContext {
    io_connect_t conn = 0;
    uint32_t tunnelSelector = 1;
    uint64_t metaSeq = 0;
};

static void cb_scanout_meta(ScanoutContext *ctx, const char *text) {
    if (!ctx || !ctx->conn || !text) return;
    NativeAdrenoAbiMetadata m{};
    m.handle = 12u; // Dedicated slot for scanout diagnostics
    size_t n = strlen(text);
    if (n >= sizeof(m.text)) n = sizeof(m.text) - 1;
    m.bytes = static_cast<uint32_t>(n);
    memcpy(m.text, text, n);
    IOConnectCallMethod(ctx->conn, NativeAdrenoMethodSetMetadata,
                        nullptr, 0, &m, sizeof(m),
                        nullptr, nullptr, nullptr, nullptr);
}

static bool cb_probe_tunnel(ScanoutContext *ctx) {
    uint32_t probe[2] = {kTunnelMagic, kTunnelProbe};
    // Match sheng: try selector 1 first, then a short range of selectors.
    for (uint32_t sel = 1; sel <= 16; ++sel) {
        size_t outSize = 0;
        kern_return_t kr = IOConnectCallStructMethod(ctx->conn, sel, probe, sizeof(probe), nullptr, &outSize);
        if (kr == KERN_SUCCESS) {
            ctx->tunnelSelector = sel;
            return true;
        }
    }
    return false;
}

static int cb_transport_call(void *context, uint32_t method, const void *in, size_t inSize, void *out, size_t outSize) {
    auto *ctx = static_cast<ScanoutContext *>(context);
    if (!ctx || !ctx->conn) return kIOReturnNotReady;
    uint8_t buf[8 + 128];
    if (inSize > sizeof(buf) - 8) return kIOReturnBadArgument;
    uint32_t *hdr = reinterpret_cast<uint32_t *>(buf);
    hdr[0] = kTunnelMagic;
    hdr[1] = kHandoffBase + method;
    if (in && inSize) memcpy(buf + 8, in, inSize);
    size_t actualOut = outSize;
    return IOConnectCallStructMethod(ctx->conn, ctx->tunnelSelector, buf, 8 + inSize, out, out ? &actualOut : nullptr);
}

static int cb_transport_map_scanout(void *context, uint64_t *address, uint64_t *length) {
    auto *ctx = static_cast<ScanoutContext *>(context);
    if (!ctx || !ctx->conn || !address || !length) return kIOReturnBadArgument;
    mach_vm_address_t addr = 0;
    mach_vm_size_t len = 0;
    kern_return_t kr = IOConnectMapMemory64(ctx->conn, kScanoutMemType, mach_task_self(), &addr, &len, kScanoutMapFlags);
    if (kr == KERN_SUCCESS) {
        *address = static_cast<uint64_t>(addr);
        *length = static_cast<uint64_t>(len);
    }
    return kr;
}

struct ScanoutBuf {
    void *base = nullptr;
    size_t bytes = 0;
    size_t stride = 0;
    uint32_t width = 0, height = 0;
};

struct FrameDesc {
    const void *base = nullptr;
    size_t bytes = 0;
    size_t stride = 0;
    uint32_t width = 0, height = 0;
    uint32_t mapping = 0;
    uint32_t format = 0;
};

enum PresentResult { kOk = 0, kBadFrame, kBadScanout, kNoResource, kGpuFailed };

class ScanoutPresenter {
public:
    ScanoutPresenter(id<MTLDevice> device, const ScanoutBuf &scanout) : device_(device), scanout_(scanout) {
        (void)device_;
        (void)queue_;
        ready_ = validScanout();
    }

    bool ready() const { return ready_; }

    PresentResult present(const FrameDesc &frame) {
        if (!ready()) return kBadScanout;
        if (frame.format != NGP_BGRX8888) return kBadFrame;
        const size_t page = static_cast<size_t>(getpagesize());
        const size_t row = static_cast<size_t>(frame.width) * 4;
        if (!frame.base || (reinterpret_cast<uintptr_t>(frame.base) & (page - 1)) ||
            !frame.bytes || (frame.bytes & (page - 1)) ||
            frame.width != scanout_.width || frame.height != scanout_.height ||
            frame.stride < row ||
            static_cast<size_t>(frame.height) > frame.bytes / frame.stride ||
            frame.stride * (frame.height - 1) + row > frame.bytes) {
            return kBadFrame;
        }
        // cheeseburger A540 backend currently executes CopyBuffer /
        // CopyTextureToBuffer synchronously on CPU under dev->lock and calls
        // sys_dcache_flush() on the destination. Importing the uncached 0x5343
        // firmware scanout as a GPU BO caused 1.7s/frame contention and 66 MiB/
        // submit GICACHE overhead in R37 (stuck on Apple logo). Keep sheng's
        // exact 0x4148 / 'NTNL' / 0x7000..0x7003 / 0x5343 hand-off loop, and
        // copy directly into the uncached scanout mapping outside dev->lock
        // until A540 hardware GPU blit/compute scanout is implemented.
        uint8_t *dst = static_cast<uint8_t *>(scanout_.base);
        const uint8_t *src = static_cast<const uint8_t *>(frame.base);
        const size_t shadowBytes = static_cast<size_t>(frame.height) * row;
        bool fullCopy = false;
        if (!shadow_ || shadowBytes_ != shadowBytes || shadowScanout_ != scanout_.base) {
            free(shadow_);
            shadow_ = static_cast<uint8_t *>(malloc(shadowBytes));
            shadowBytes_ = shadow_ ? shadowBytes : 0;
            shadowScanout_ = scanout_.base;
            fullCopy = true;
        }
        uint32_t dirtyRows = 0;
        if (!shadow_ || fullCopy) {
            for (uint32_t y = 0; y < frame.height; ++y) {
                const uint8_t *sr = src + static_cast<size_t>(y) * frame.stride;
                uint8_t *dr = dst + static_cast<size_t>(y) * scanout_.stride;
                memcpy(dr, sr, row);
                if (shadow_) memcpy(shadow_ + static_cast<size_t>(y) * row, sr, row);
            }
            dirtyRows = frame.height;
        } else {
            for (uint32_t y = 0; y < frame.height; ++y) {
                const uint8_t *sr = src + static_cast<size_t>(y) * frame.stride;
                uint8_t *sh = shadow_ + static_cast<size_t>(y) * row;
                if (memcmp(sh, sr, row) == 0) continue;
                // Narrow to the tight 16-byte-aligned dirty span within the row.
                size_t first = 0;
                while (first + 16 <= row && memcmp(sh + first, sr + first, 16) == 0) first += 16;
                size_t last = row;
                while (last >= first + 16 && memcmp(sh + last - 16, sr + last - 16, 16) == 0) last -= 16;
                if (last > first) {
                    uint8_t *dr = dst + static_cast<size_t>(y) * scanout_.stride;
                    memcpy(dr + first, sr + first, last - first);
                    memcpy(sh + first, sr + first, last - first);
                    ++dirtyRows;
                }
            }
        }
        lastDirtyRows_ = dirtyRows;
        __asm__ volatile("dsb sy" ::: "memory");
        return kOk;
    }

private:
    static constexpr unsigned kSources = 4;
    struct Source {
        uint32_t mapping = 0;
        const void *base = nullptr;
        size_t bytes = 0;
        uint64_t used = 0;
        id<MTLBuffer> buffer = nil;
    };

    id<MTLBuffer> sourceFor(const FrameDesc &frame) {
        if (!frame.mapping) {
            return [device_ newBufferWithBytesNoCopy:const_cast<void *>(frame.base)
                                              length:frame.bytes
                                             options:MTLResourceStorageModeShared
                                         deallocator:nil];
        }
        unsigned victim = 0;
        for (unsigned i = 0; i < kSources; ++i) {
            Source &s = sources_[i];
            if (s.buffer && s.mapping == frame.mapping && s.base == frame.base && s.bytes == frame.bytes) {
                s.used = ++uses_;
                return s.buffer;
            }
            if (!sources_[i].buffer || sources_[i].used < sources_[victim].used) victim = i;
        }
        id<MTLBuffer> buffer = [device_ newBufferWithBytesNoCopy:const_cast<void *>(frame.base)
                                                        length:frame.bytes
                                                       options:MTLResourceStorageModeShared
                                                   deallocator:nil];
        if (buffer) sources_[victim] = {frame.mapping, frame.base, frame.bytes, ++uses_, buffer};
        return buffer;
    }

    bool validScanout() const {
        const size_t page = static_cast<size_t>(getpagesize());
        return scanout_.base && !(reinterpret_cast<uintptr_t>(scanout_.base) & (page - 1)) &&
               scanout_.bytes && !(scanout_.bytes & (page - 1)) &&
               scanout_.width && scanout_.height &&
               scanout_.stride >= static_cast<size_t>(scanout_.width) * 4 &&
               scanout_.stride * scanout_.height <= scanout_.bytes;
    }

    id<MTLDevice> device_;
    ScanoutBuf scanout_;
    id<MTLCommandQueue> queue_ = nil;
    id<MTLBuffer> target_ = nil;
    bool ready_ = false;
    Source sources_[kSources] = {};
    uint64_t uses_ = 0;
    uint8_t *shadow_ = nullptr;
    size_t shadowBytes_ = 0;
    void *shadowScanout_ = nullptr;
    uint32_t lastDirtyRows_ = 0;
public:
    uint32_t lastDirtyRows() const { return lastDirtyRows_; }
};

struct WorkerArgs {
    __strong id<MTLDevice> device;
    io_service_t port;
};

static void *cb_scanout_thread(void *raw) {
    @autoreleasepool {
        WorkerArgs *args = static_cast<WorkerArgs *>(raw);
        id<MTLDevice> device = args->device;
        io_service_t port = args->port;
        delete args;

        ScanoutContext ctx{};
        if (IOServiceOpen(port, mach_task_self(), kOpenTypeHandoff, &ctx.conn) != KERN_SUCCESS || !ctx.conn) {
            IOObjectRelease(port);
            return nullptr;
        }
        if (!cb_probe_tunnel(&ctx)) {
            cb_scanout_meta(&ctx, "SF_GO P1 no-tunnel");
            IOServiceClose(ctx.conn);
            IOObjectRelease(port);
            return nullptr;
        }

        NGPMode mode{};
        int st = cb_transport_call(&ctx, NGP_METHOD_MODE, nullptr, 0, &mode, sizeof(mode));
        if (st || mode.version != NGP_VERSION || mode.format != NGP_BGRX8888 ||
            !mode.width || !mode.height || mode.stride < mode.width * 4 ||
            mode.bytes < mode.stride * mode.height) {
            char msg[64];
            snprintf(msg, sizeof(msg), "SF_GO P2 mode=%x fmt=%u", (unsigned)st, mode.format);
            cb_scanout_meta(&ctx, msg);
            IOServiceClose(ctx.conn);
            IOObjectRelease(port);
            return nullptr;
        }

        uint64_t address = 0, length = 0;
        st = cb_transport_map_scanout(&ctx, &address, &length);
        if (st || !address || length < mode.bytes) {
            char msg[64];
            snprintf(msg, sizeof(msg), "SF_GO P3 map=%x len=%llu", (unsigned)st, (unsigned long long)length);
            cb_scanout_meta(&ctx, msg);
            IOServiceClose(ctx.conn);
            IOObjectRelease(port);
            return nullptr;
        }

        const size_t page = static_cast<size_t>(getpagesize());
        ScanoutBuf scanout{
            reinterpret_cast<void *>(static_cast<uintptr_t>(address)),
            static_cast<size_t>((mode.bytes + page - 1) & ~(page - 1)),
            static_cast<size_t>(mode.stride),
            static_cast<uint32_t>(mode.width),
            static_cast<uint32_t>(mode.height),
        };
        ScanoutPresenter presenter(device, scanout);
        if (!presenter.ready()) {
            cb_scanout_meta(&ctx, "SF_GO P3 import-fail");
            IOServiceClose(ctx.conn);
            IOObjectRelease(port);
            return nullptr;
        }

        {
            char msg[64];
            snprintf(msg, sizeof(msg), "SF_GO P4 %ux%u s=%llu", scanout.width, scanout.height,
                     (unsigned long long)scanout.stride);
            cb_scanout_meta(&ctx, msg);
        }

        uint64_t frames = 0, failures = 0, totalMs = 0;
        mach_timebase_info_data_t tb{};
        mach_timebase_info(&tb);

        for (;;) {
            @autoreleasepool {
                NGPWait wait{500};
                NGPSwap swap{};
                const int wrc = cb_transport_call(&ctx, NGP_METHOD_WAIT_SWAP, &wait, sizeof(wait), &swap, sizeof(swap));
                if (wrc) {
                    if (static_cast<unsigned>(wrc) == 0xe00002d6u /* kIOReturnTimeout */) continue;
                    char msg[64];
                    snprintf(msg, sizeof(msg), "SF_GO PX wait=%x f=%llu", (unsigned)wrc, (unsigned long long)frames);
                    cb_scanout_meta(&ctx, msg);
                    break;
                }
                const uint64_t t0 = mach_absolute_time();
                const PresentResult r = presenter.present({
                    reinterpret_cast<const void *>(static_cast<uintptr_t>(swap.address)),
                    static_cast<size_t>((swap.bytes + page - 1) & ~(page - 1)),
                    static_cast<size_t>(swap.stride),
                    swap.width,
                    swap.height,
                    swap.reserved,
                    swap.format,
                });
                const uint64_t t1 = mach_absolute_time();
                if (tb.denom) totalMs += ((t1 - t0) * tb.numer / tb.denom) / 1000000ull;

                NGPComplete done{swap.sequence, r == kOk ? 0u : 0xe00002bcu, 0};
                const int crc = cb_transport_call(&ctx, NGP_METHOD_COMPLETE_SWAP, &done, sizeof(done), nullptr, 0);
                if (crc) {
                    char msg[64];
                    snprintf(msg, sizeof(msg), "SF_GO PX done=%x f=%llu", (unsigned)crc, (unsigned long long)frames);
                    cb_scanout_meta(&ctx, msg);
                    break;
                }
                if (r == kOk) ++frames;
                else ++failures;

                if ((frames >= 1 && frames <= 4) || (frames > 0 && (frames % 10) == 0) || (r != kOk && failures <= 4)) {
                    char msg[64];
                    snprintf(msg, sizeof(msg), "SF_GO PF f=%llu r=%d d=%u/%u avg=%llums",
                             (unsigned long long)frames, static_cast<int>(r),
                             presenter.lastDirtyRows(), scanout.height,
                             (unsigned long long)((frames + failures) ? totalMs / (frames + failures) : 0));
                    cb_scanout_meta(&ctx, msg);
                }
            }
        }

        IOServiceClose(ctx.conn);
        IOObjectRelease(port);
    }
    return nullptr;
}

} // namespace

extern "C" void nm_v2_a540_start_scanout(id device, uint32_t accelerator_port) {
    static std::atomic<bool> sStarted{false};
    if (!device || !accelerator_port) return;
    const char *prog = getprogname();
    const char *force = getenv("NATIVE_ADRENO_SCANOUT_FORCE");
    const bool isBackboard = (prog && strcmp(prog, "backboardd") == 0) || (force && force[0] == '1');
    if (!isBackboard) return;
    if (sStarted.exchange(true, std::memory_order_acq_rel)) return;

    IOObjectRetain(accelerator_port);
    auto *args = new WorkerArgs{(id<MTLDevice>)device, static_cast<io_service_t>(accelerator_port)};
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    pthread_attr_set_qos_class_np(&attr, QOS_CLASS_USER_INTERACTIVE, 0);
    pthread_t th = nullptr;
    if (pthread_create(&th, &attr, cb_scanout_thread, args) != 0) {
        IOObjectRelease(accelerator_port);
        delete args;
        sStarted.store(false, std::memory_order_release);
    }
    pthread_attr_destroy(&attr);
}
