// SPDX-License-Identifier: GPL-2.0-only
// iOS 16.7.16 (20H392) Metal plugin entry point.
//
// Loaded by Metal.framework inside backboardd via IOAcceleratorES ->
// MetalPluginName -> NativeAdrenoMetal.bundle -> NSPrincipalClass
// (NativeAdrenoMetalDevice16) -> initWithAcceleratorPort:.
// Dynamically loads the companion NativeAdrenoMetalBackend (which links
// QcomGPUCompiler.dylib -> libLLVM16Compat.dylib) to instantiate CBMetalDevice,
// then wraps it with the iOS 16.7.16-qualified NativeMetal540DeviceAdapter.
// Any failure returns nil cleanly so CPU fallback continues uninterrupted.
#import <Foundation/Foundation.h>
#import <IOKit/IOKitLib.h>
#include <mach/mach.h>
#include <mach-o/dyld.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <libgen.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <atomic>
#include "NativeAdrenoABI.h"
#include "NativeMetal540DeviceAdapter.h"
#include "NativeMetal540UnknownSelector.h"

namespace {
io_connect_t gDesktopConn = 0;

void consoleLine(const char *fmt, ...) {
    char text[192];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    int fd = open("/dev/console", O_WRONLY | O_NOCTTY | O_CLOEXEC);
    if (fd >= 0) {
        write(fd, text, strlen(text));
        write(fd, "\n", 1);
        close(fd);
    }
}

void sendMeta(uint64_t handle, const char *fmt, ...) {
    if (!gDesktopConn) return;
    NativeAdrenoAbiMetadata meta = {};
    meta.handle = handle;
    char text[64] = {};
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(text, sizeof text, fmt, ap);
    va_end(ap);
    meta.bytes = (uint32_t)strnlen(text, 63);
    memcpy(meta.text, text, meta.bytes);
    IOConnectCallMethod(gDesktopConn, NativeAdrenoMethodSetMetadata, nullptr, 0,
        &meta, sizeof meta, nullptr, nullptr, nullptr, nullptr);
}

void marker(unsigned port, unsigned value) {
    io_connect_t connection = 0;
    if (IOServiceOpen((io_service_t)port, mach_task_self(), 0x41470000u | (value & 0xffff),
            &connection) == KERN_SUCCESS && connection) {
        IOServiceClose(connection);
    }
}

void desktopUncaughtHandler(NSException *exception) {
    NSString *reason = exception.reason ?: exception.name;
    const char *msg = reason.UTF8String ?: "unknown";
    sendMeta(1, "MA UNC16 %.48s", msg);
    consoleLine("P21PLUGIN16 uncaught %.52s", msg);
}

using CreateNativeDeviceFn = id (*)(uint32_t, NSError **);
using LastDesktopConnFn = io_connect_t (*)(void);
using SetReportSendFn = void (*)(void (*)(const char *), void *);
}  // namespace

@interface _MTLDevice : NSObject
@end

@interface NativeAdrenoMetalDevice16 : _MTLDevice
@end

@implementation NativeAdrenoMetalDevice16

- (id)createDesktopDevice16:(unsigned)port {
    static std::atomic<bool> attempted{false};
    if (attempted.exchange(true)) return nil;
    marker(port, 0x100);

    io_connect_t telemetry = 0;
    if (IOServiceOpen((io_service_t)port, mach_task_self(), 0x4148u, &telemetry) == KERN_SUCCESS && telemetry) {
        gDesktopConn = telemetry;
    }

    Dl_info selfInfo{};
    if (!dladdr((void *)(uintptr_t)&desktopUncaughtHandler, &selfInfo) || !selfInfo.dli_fname) {
        marker(port, 0x10f);
        sendMeta(1, "MA D16 dladdr failed");
        consoleLine("P21PLUGIN16 dladdr failed");
        return nil;
    }

    char pathBuf[512];
    snprintf(pathBuf, sizeof pathBuf, "%s", selfInfo.dli_fname);
    char *dir = dirname(pathBuf);
    char backendPath[512];
    snprintf(backendPath, sizeof backendPath, "%s/NativeAdrenoMetalBackend", dir ? dir : ".");

    void *handle = dlopen(backendPath, RTLD_NOW | RTLD_LOCAL);
    if (!handle) {
        const char *err = dlerror();
        marker(port, 0x10e);
        sendMeta(1, "MA D16 dlopen %.44s", err ? err : "unknown");
        consoleLine("P21PLUGIN16 dlopen failed: %.120s", err ? err : "unknown");
        return nil;
    }
    marker(port, 0x105);

    auto createBackend = reinterpret_cast<CreateNativeDeviceFn>(
        dlsym(handle, "_Z25CBMetalCreateNativeDevicejPU15__autoreleasingP7NSError"));
    auto lastConn = reinterpret_cast<LastDesktopConnFn>(
        dlsym(handle, "_Z28CBMetalLastDesktopConnectionv"));
    auto setReportSend = reinterpret_cast<SetReportSendFn>(
        dlsym(handle, "_Z20CBMetalSetReportSendPFvPKcEPv"));
    if (!createBackend) {
        marker(port, 0x10d);
        sendMeta(1, "MA D16 missing CBMetalCreateNativeDevice");
        consoleLine("P21PLUGIN16 missing CBMetalCreateNativeDevice symbol");
        return nil;
    }

    NSSetUncaughtExceptionHandler(desktopUncaughtHandler);
    auto reportSink = [](const char *text) {
        sendMeta(13, "%.60s", text ? text : "");
    };
    CBMetalSetReportSend(reportSink, (void *)(uintptr_t)gDesktopConn);
    if (setReportSend) setReportSend(reportSink, (void *)(uintptr_t)gDesktopConn);

    NSError *error = nil;
    id backend = createBackend(port, &error);
    if (!gDesktopConn && lastConn) gDesktopConn = lastConn();
    if (!backend) {
        marker(port, 0x10c);
        const char *why = error.localizedDescription.UTF8String ?: "unknown";
        sendMeta(1, "MA B16 e%x %.44s", error ? (unsigned)error.code : 0u, why);
        consoleLine("P21PLUGIN16 stage=desktop-backend e%x %.80s",
                    error ? (unsigned)error.code : 0u, why);
        return nil;
    }
    marker(port, 0x101);

    id device = NativeMetal540CreateInitializedDesktopDevice(backend, port, &error);
    if (!device) {
        marker(port, 0x10b);
        const char *why = error.localizedDescription.UTF8String ?: "unknown";
        sendMeta(1, "MA A16 e%x %.44s", error ? (unsigned)error.code : 0u, why);
        consoleLine("P21PLUGIN16 stage=desktop-adapter e%x %.80s",
                    error ? (unsigned)error.code : 0u, why);
        return nil;
    }
    marker(port, 0x102);
    consoleLine("P21PLUGIN16 stage=desktop-device pid=%d", (int)getpid());
    if (selfInfo.dli_fbase) {
        sendMeta(2, "MA PBASE %llx", (unsigned long long)(uintptr_t)selfInfo.dli_fbase);
    }
    for (uint32_t i = 0, n = _dyld_image_count(); i < n; ++i) {
        const char *nm = _dyld_get_image_name(i);
        if (nm && strstr(nm, "/QuartzCore")) {
            intptr_t slide = _dyld_get_image_vmaddr_slide(i);
            Dl_info d0{}, d1{};
            if (dladdr((void *)(0x181a3f660ull + (uintptr_t)slide), &d0)) {
                const char *f0 = d0.dli_fname ? strrchr(d0.dli_fname, '/') : nullptr;
                sendMeta(3, "MA S0 %.18s %.28s", f0 ? f0 + 1 : "?", d0.dli_sname ? d0.dli_sname : "?");
            }
            if (dladdr((void *)(0x188488538ull + (uintptr_t)slide), &d1)) {
                const char *f1 = d1.dli_fname ? strrchr(d1.dli_fname, '/') : nullptr;
                sendMeta(4, "MA S1 %.18s %.28s", f1 ? f1 + 1 : "?", d1.dli_sname ? d1.dli_sname : "?");
            }
            break;
        }
    }
    return device;
}

- (id)initWithAcceleratorPort:(unsigned)port {
    self = [super init];
    if (!self || !port) return nil;
    const char *host = getprogname();
    if (host && !strcmp(host, "backboardd")) {
        @try {
            return [self createDesktopDevice16:port];
        } @catch (NSException *exception) {
            const char *msg = (exception.reason ?: exception.name).UTF8String ?: "unknown";
            sendMeta(1, "MA EXC16 %.48s", msg);
            consoleLine("P21PLUGIN16 stage=desktop-exception %.80s", msg);
            return nil;
        }
    }
    return nil;
}

@end
