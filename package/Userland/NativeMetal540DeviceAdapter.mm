// SPDX-License-Identifier: GPL-2.0-only
#include "NativeMetal540DeviceAdapter.h"
#include "NativeMetal540Capabilities.h"
#include "NativeMetal540ProtocolAudit.h"
#import <dlfcn.h>
#include "NativeMetal540UnknownSelector.h"
#include <atomic>
static NSMethodSignature *cbFallbackSignatureForSelector(SEL selector) {
    const char *name = selector ? sel_getName(selector) : "";
    size_t colons = 0;
    for (const char *p = name; p && *p; ++p) {
        if (*p == ':') ++colons;
    }
    if (colons > 12) colons = 12;
    char types[20];
    types[0] = 'q';
    types[1] = '@';
    types[2] = ':';
    for (size_t i = 0; i < colons; ++i) types[3 + i] = '@';
    types[3 + colons] = '\0';
    return [NSMethodSignature signatureWithObjCTypes:types];
}
static NSMethodSignature *adapterSignatureFallback(id self,SEL _cmd,SEL selector) {
    (void)_cmd;
    if(NSMethodSignature *signature=[(id)class_getSuperclass(object_getClass(self)) instanceMethodSignatureForSelector:selector])return signature;
    return cbFallbackSignatureForSelector(selector);
}
static void adapterForwardFallback(id self,SEL _cmd,NSInvocation *invocation) {
    (void)self;(void)_cmd;
    CBMetalRecordUnknownSelectorName(sel_getName(invocation.selector));
    if(invocation.methodSignature.methodReturnLength>0){
        uint64_t zero[4]={0,0,0,0};
        if(invocation.methodSignature.methodReturnLength<=sizeof(zero))[invocation setReturnValue:zero];
    }
}
#import "NativeMetal540Objects.h"
#import <objc/runtime.h>
#import <IOKit/IOKitLib.h>
#include <stddef.h>
#include <string.h>
#include <limits.h>
#include <sys/sysctl.h>
#include <mutex>
@interface _MTLDevice : NSObject
- (void)initFeatureQueries;
- (void)initWorkarounds;
@end
namespace {
struct Limits {
    uint32_t maxFramebufferStorageBits,linearTextureArrayAlignmentBytes,linearTextureArrayAlignmentSlice;
    uint32_t maxTileBuffers,maxTileTextures,maxTileSamplers,maxTileInlineDataSize,minTilePixels;
    uint32_t maxColorAttachments,maxVertexAttributes,maxVertexBuffers,maxVertexTextures,maxVertexSamplers,maxVertexInlineDataSize,maxInterpolants;
    uint32_t maxFragmentBuffers,maxFragmentTextures,maxFragmentSamplers,maxFragmentInlineDataSize;
    uint32_t maxComputeBuffers,maxComputeTextures,maxComputeSamplers,maxComputeInlineDataSize,maxComputeLocalMemorySizes;
    uint32_t maxTotalComputeThreadsPerThreadgroup,maxComputeThreadgroupMemory;float maxLineWidth,maxPointSize;
    uint32_t maxVisibilityQueryOffset,padmaxBufferLength,minConstantBufferAlignmentBytes,minBufferNoCopyAlignmentBytes;
    uint32_t maxTextureWidth1D,maxTextureWidth2D,maxTextureHeight2D,maxTextureWidth3D,maxTextureHeight3D,maxTextureDepth3D,maxTextureDimensionCube,maxTextureLayers;
    uint32_t linearTextureAlignmentBytes,iosurfaceTextureAlignmentBytes,iosurfaceReadOnlyTextureAlignmentBytes,deviceLinearTextureAlignmentBytes,deviceLinearReadOnlyTextureAlignmentBytes;
    uint32_t maxFunctionConstantIndices,maxComputeThreadgroupMemoryAlignmentBytes,maxInterpolatedComponents,maxTessellationFactor;
    uint32_t maxIndirectBuffers,maxIndirectTextures,maxIndirectSamplers,maxIndirectSamplersPerDevice,maxFenceInstances,maxViewportCount,maxCustomSamplePositions;
    uint32_t maxVertexAmplificationFactor,maxVertexAmplificationCount,maxTextureBufferWidth,maxComputeAttributes,maxIOCommandsInFlight,maxPredicatedNestingDepth;
    uint32_t maxAccelerationStructureLevels,maxConstantBufferArguments;uint64_t maxBufferLength;
};
static_assert(sizeof(Limits)==264&&offsetof(Limits,maxBufferLength)==256&&offsetof(Limits,maxTextureWidth2D)==132,"original21H461limits");
const char *limitsType="r^{?=IIIIIIIIIIIIIIIIIIIIIIIIIIffIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIQ}16@0:8";
const char *limitsType16="r^{?=IIIIIIIIIIIIIIIIIIIIIIIIIIffIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIIQ}16@0:8";
char contextKey;
Class adapterClass=nullptr;
std::mutex classLock;
}
#ifdef NATIVE540_IOS16_ADAPTER
#define Native540AdapterContext Native540AdapterContext16
#define Native540AdapterMethods Native540AdapterMethods16
#define CB_TRACE16_ONCE(tag) do { static std::atomic<bool> _cb_t_once{false}; if (!_cb_t_once.exchange(true)) CBMetalRecordUnknownSelectorName(tag); } while (0)

@interface Native540QueueProxy16 : NSObject {
    id _backend;
    __weak id _device;
    dispatch_queue_t _submissionQueue;
    dispatch_queue_t _completionQueue;
    dispatch_queue_t _defaultSubmitQueue;
    dispatch_queue_t _defaultCompletionQueue;
    NSUInteger _maxCommandBufferCount;
    NSString *_label;
    int _backgroundTrackingPID;
    BOOL _profilingEnabled;
    BOOL _statEnabled;
    BOOL _executionEnabled;
    BOOL _skipRender;
    uint64_t _statOptions;
    uint64_t _statLocations;
    NSUInteger _numInternalSampleCounters;
    NSUInteger _numRequestedCounters;
    id _counterInfo;
    NSUInteger _gpuPriority;
    NSUInteger _bgGpuPriority;
    unsigned short _gpuPriorityOffset;
    unsigned short _bgGpuPriorityOffset;
}
- (instancetype)initWithBackend:(id)backend device:(id)device maxCommandBufferCount:(NSUInteger)maxCount;
@end

@implementation Native540QueueProxy16
+ (void)initialize {
    if (self == [Native540QueueProxy16 class]) {
        Protocol *p = objc_getProtocol("MTLCommandQueue");
        Protocol *spi = objc_getProtocol("MTLCommandQueueSPI");
        if (p && !class_conformsToProtocol(self, p)) class_addProtocol(self, p);
        if (spi && !class_conformsToProtocol(self, spi)) class_addProtocol(self, spi);
    }
}
- (instancetype)initWithBackend:(id)backend device:(id)device maxCommandBufferCount:(NSUInteger)maxCount {
    if (!backend) return nil;
    if ((self = [super init])) {
        _backend = backend;
        _device = device;
        _maxCommandBufferCount = maxCount ? maxCount : 64;
        _defaultSubmitQueue = dispatch_queue_create("cb.metal16.submit", DISPATCH_QUEUE_SERIAL);
        _defaultCompletionQueue = dispatch_queue_create("cb.metal16.complete", DISPATCH_QUEUE_SERIAL);
        _executionEnabled = YES;
        _gpuPriority = 1;
        _bgGpuPriority = 1;
    }
    return self;
}
- (id)device { return _device ?: ([_backend respondsToSelector:@selector(device)] ? [_backend device] : nil); }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label {
    _label = [label copy];
    if ([_backend respondsToSelector:@selector(setLabel:)]) [_backend setLabel:_label];
}
- (NSUInteger)maxCommandBufferCount { return _maxCommandBufferCount ? _maxCommandBufferCount : 64; }
- (void)setSubmissionQueue:(dispatch_queue_t)queue {
    @synchronized(self) { _submissionQueue = queue; }
    CB_TRACE16_ONCE("TR:Q:setSubQ");
}
- (dispatch_queue_t)submissionQueue {
    @synchronized(self) { return _submissionQueue ?: _defaultSubmitQueue; }
}
- (dispatch_queue_t)commitQueue {
    @synchronized(self) { return _submissionQueue ?: _defaultSubmitQueue; }
}
- (void)setCompletionQueue:(dispatch_queue_t)queue {
    @synchronized(self) { _completionQueue = queue; }
    CB_TRACE16_ONCE("TR:Q:setCompQ");
}
- (dispatch_queue_t)completionQueue {
    @synchronized(self) { return _completionQueue ?: _defaultCompletionQueue; }
}
- (id)commandBuffer {
    CB_TRACE16_ONCE("TR:Q:cb");
    return [_backend respondsToSelector:@selector(commandBuffer)] ? [_backend commandBuffer] : nil;
}
- (id)commandBufferWithUnretainedReferences {
    CB_TRACE16_ONCE("TR:Q:cbU");
    return [_backend respondsToSelector:@selector(commandBuffer)] ? [_backend commandBuffer] : nil;
}
- (id)commandBufferWithDescriptor:(id)desc {
    (void)desc;
    CB_TRACE16_ONCE("TR:Q:cbD");
    return [_backend respondsToSelector:@selector(commandBuffer)] ? [_backend commandBuffer] : nil;
}
- (void)insertDebugCaptureBoundary {}
- (void)finish {}
- (BOOL)setGPUPriority:(NSUInteger)priority { _gpuPriority = priority; return YES; }
- (BOOL)setGPUPriority:(NSUInteger)priority offset:(unsigned short)offset { _gpuPriority = priority; _gpuPriorityOffset = offset; return YES; }
- (NSUInteger)getGPUPriority { return _gpuPriority; }
- (unsigned short)getGPUPriorityOffset { return _gpuPriorityOffset; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority { _bgGpuPriority = priority; return YES; }
- (BOOL)setBackgroundGPUPriority:(NSUInteger)priority offset:(unsigned short)offset { _bgGpuPriority = priority; _bgGpuPriorityOffset = offset; return YES; }
- (NSUInteger)getBackgroundGPUPriority { return _bgGpuPriority; }
- (int)backgroundTrackingPID { return _backgroundTrackingPID; }
- (void)setBackgroundTrackingPID:(int)pid { _backgroundTrackingPID = pid; }
- (BOOL)isOpenGLQueue { return NO; }
- (BOOL)isProfilingEnabled { return _profilingEnabled; }
- (void)setProfilingEnabled:(BOOL)enabled { _profilingEnabled = enabled; }
- (BOOL)isStatEnabled { return _statEnabled; }
- (void)setStatEnabled:(BOOL)enabled { _statEnabled = enabled; }
- (uint64_t)getStatOptions { return _statOptions; }
- (uint64_t)StatOptions { return _statOptions; }
- (void)setStatOptions:(uint64_t)opts { _statOptions = opts; }
- (uint64_t)getStatLocations { return _statLocations; }
- (uint64_t)StatLocations { return _statLocations; }
- (void)setStatLocations:(uint64_t)locs { _statLocations = locs; }
- (NSUInteger)numInternalSampleCounters { return _numInternalSampleCounters; }
- (void)setNumInternalSampleCounters:(NSUInteger)n { _numInternalSampleCounters = n; }
- (NSUInteger)numRequestedCounters { return _numRequestedCounters; }
- (void)setNumRequestedCounters:(NSUInteger)n { _numRequestedCounters = n; }
- (id)counterInfo { return _counterInfo; }
- (void)setCounterInfo:(id)info { _counterInfo = info; }
- (NSArray *)availableCounters { return @[]; }
- (NSArray *)availableCountersAndDict { return @[]; }
- (NSArray *)getRequestedCounters { return @[]; }
- (NSArray *)subdivideCounterList:(NSArray *)list { (void)list; return @[]; }
- (int)requestCounters:(NSArray *)counters { (void)counters; return 0; }
- (int)requestCounters:(NSArray *)counters withIndex:(NSUInteger)idx { (void)counters; (void)idx; return 0; }
- (void)addPerfSampleHandler:(id)handler { (void)handler; }
- (BOOL)executionEnabled { return _executionEnabled; }
- (void)setExecutionEnabled:(BOOL)enabled { _executionEnabled = enabled; }
- (BOOL)skipRender { return _skipRender; }
- (void)setSkipRender:(BOOL)skip { _skipRender = skip; }
- (BOOL)commitSynchronously { return NO; }
- (BOOL)commitsWithQoS { return NO; }
- (BOOL)disableCrossQueueHazardTracking { return NO; }
- (NSUInteger)qosLevel { return 0; }
- (BOOL)supportsBackgroundAppRole { return NO; }
- (NSMethodSignature *)methodSignatureForSelector:(SEL)selector {
    if (NSMethodSignature *sig = [super methodSignatureForSelector:selector]) return sig;
    if (_backend && [_backend respondsToSelector:selector]) {
        if (NSMethodSignature *sig = [_backend methodSignatureForSelector:selector]) return sig;
    }
    return cbFallbackSignatureForSelector(selector);
}
- (void)forwardInvocation:(NSInvocation *)invocation {
    if (_backend && [_backend respondsToSelector:invocation.selector]) {
        [invocation invokeWithTarget:_backend];
        return;
    }
    CBMetalRecordUnknownSelectorName(sel_getName(invocation.selector));
    if (invocation.methodSignature.methodReturnLength > 0) {
        uint64_t zero[4] = {0, 0, 0, 0};
        if (invocation.methodSignature.methodReturnLength <= sizeof(zero)) [invocation setReturnValue:zero];
    }
}
@end

@interface Native540Event16 : NSObject {
    __weak id _device;
    NSString *_label;
}
- (instancetype)initWithDevice:(id)device;
@end
@implementation Native540Event16
+ (void)initialize {
    if (self == [Native540Event16 class]) {
        Protocol *p = objc_getProtocol("MTLEvent");
        if (p && !class_conformsToProtocol(self, p)) class_addProtocol(self, p);
    }
}
- (instancetype)initWithDevice:(id)device {
    if ((self = [super init])) { _device = device; }
    return self;
}
- (id)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (NSMethodSignature *)methodSignatureForSelector:(SEL)selector {
    if (NSMethodSignature *sig = [super methodSignatureForSelector:selector]) return sig;
    return cbFallbackSignatureForSelector(selector);
}
- (void)forwardInvocation:(NSInvocation *)invocation {
    CBMetalRecordUnknownSelectorName(sel_getName(invocation.selector));
    if (invocation.methodSignature.methodReturnLength > 0) {
        uint64_t zero[4] = {0, 0, 0, 0};
        if (invocation.methodSignature.methodReturnLength <= sizeof(zero)) [invocation setReturnValue:zero];
    }
}
@end

@interface Native540SharedEvent16 : Native540Event16 {
    std::atomic<uint64_t> _signaledValue;
}
@end
@implementation Native540SharedEvent16
+ (void)initialize {
    if (self == [Native540SharedEvent16 class]) {
        Protocol *p = objc_getProtocol("MTLSharedEvent");
        Protocol *spi = objc_getProtocol("MTLSharedEventSPI");
        if (p && !class_conformsToProtocol(self, p)) class_addProtocol(self, p);
        if (spi && !class_conformsToProtocol(self, spi)) class_addProtocol(self, spi);
    }
}
- (uint64_t)signaledValue { return _signaledValue.load(std::memory_order_acquire); }
- (void)setSignaledValue:(uint64_t)value { _signaledValue.store(value, std::memory_order_release); }
- (id)newSharedEventHandle { return nil; }
- (void)notifyListener:(id)listener atValue:(uint64_t)value block:(void (^)(id, uint64_t))block {
    (void)listener;
    if (block) {
        dispatch_async(dispatch_get_global_queue(QOS_CLASS_DEFAULT, 0), ^{ block(self, value); });
    }
}
- (BOOL)waitUntilSignaledValue:(uint64_t)value timeoutMS:(uint64_t)timeoutMS {
    (void)value; (void)timeoutMS; return YES;
}
@end

@interface Native540Fence16 : NSObject {
    __weak id _device;
    NSString *_label;
}
- (instancetype)initWithDevice:(id)device;
@end
@implementation Native540Fence16
+ (void)initialize {
    if (self == [Native540Fence16 class]) {
        Protocol *p = objc_getProtocol("MTLFence");
        if (p && !class_conformsToProtocol(self, p)) class_addProtocol(self, p);
    }
}
- (instancetype)initWithDevice:(id)device {
    if ((self = [super init])) { _device = device; }
    return self;
}
- (id)device { return _device; }
- (NSString *)label { return _label; }
- (void)setLabel:(NSString *)label { _label = [label copy]; }
- (NSMethodSignature *)methodSignatureForSelector:(SEL)selector {
    if (NSMethodSignature *sig = [super methodSignatureForSelector:selector]) return sig;
    return cbFallbackSignatureForSelector(selector);
}
- (void)forwardInvocation:(NSInvocation *)invocation {
    CBMetalRecordUnknownSelectorName(sel_getName(invocation.selector));
    if (invocation.methodSignature.methodReturnLength > 0) {
        uint64_t zero[4] = {0, 0, 0, 0};
        if (invocation.methodSignature.methodReturnLength <= sizeof(zero)) [invocation setReturnValue:zero];
    }
}
@end
#else
#define CB_TRACE16_ONCE(tag) do {} while (0)
#endif
@interface Native540AdapterContext : NSObject { @public Native540Device *backend;bool desktop;Limits limits;bool featuresInitialized;io_service_t service;uint64_t registryID; }
@end
@implementation Native540AdapterContext
- (instancetype)init {if((self=[super init])){limits={};desktop=false;featuresInitialized=false;service=0;registryID=0;}return self;}
- (void)dealloc {if(service)IOObjectRelease(service);}
@end
static Native540AdapterContext *context(id self){return objc_getAssociatedObject(self,&contextKey);}
@interface Native540AdapterMethods : NSObject
- (NSUInteger)featureProfile;
- (const Limits *)limits;
- (void)initLimits;
- (void)initFeatureQueries;
- (NSString *)name;
- (uint64_t)registryID;
- (uint32_t)acceleratorPort;
- (BOOL)hasUnifiedMemory;
- (BOOL)isHeadless;
- (BOOL)isRemovable;
- (BOOL)isLowPower;
- (uint64_t)recommendedMaxWorkingSetSize;
- (BOOL)supportsSampleCount:(NSUInteger)count;
- (id)newBufferWithBytes:(const void*)bytes length:(NSUInteger)length options:(MTLResourceOptions)options;
- (NSUInteger)maxBufferLength;
- (NSUInteger)currentAllocatedSize;
- (MTLSize)maxThreadsPerThreadgroup;
- (NSUInteger)maxThreadgroupMemoryLength;
- (BOOL)supportsFamily:(NSInteger)family;
- (BOOL)supportsFeatureSet:(MTLFeatureSet)set;
- (id)newBufferWithLength:(NSUInteger)length options:(MTLResourceOptions)options;
- (id)newTextureWithDescriptor:(MTLTextureDescriptor*)descriptor;
- (id)newTextureWithDescriptor:(MTLTextureDescriptor*)descriptor iosurface:(IOSurfaceRef)surface plane:(NSUInteger)plane;
- (id)newLibraryWithData:(dispatch_data_t)data error:(NSError**)error;
- (id)newLibraryWithFile:(NSString*)path error:(NSError**)error;
- (id)newLibraryWithURL:(NSURL*)url error:(NSError**)error;
- (id)newDefaultLibrary;
- (id)newDefaultLibraryWithBundle:(NSBundle*)bundle error:(NSError**)error;
- (id)newLibraryWithSource:(NSString*)source options:(MTLCompileOptions*)options error:(NSError**)error;
- (void)newLibraryWithSource:(NSString*)source options:(MTLCompileOptions*)options completionHandler:(void (^)(id,NSError*))handler;
- (id)newComputePipelineStateWithFunction:(id)function error:(NSError**)error;
- (id)newComputePipelineStateWithFunction:(id)function options:(MTLPipelineOption)options reflection:(MTLComputePipelineReflection**)reflection error:(NSError**)error;
- (id)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor*)descriptor options:(MTLPipelineOption)options reflection:(MTLComputePipelineReflection**)reflection error:(NSError**)error;
- (void)newComputePipelineStateWithFunction:(id)function completionHandler:(void (^)(id,NSError*))handler;
- (void)newComputePipelineStateWithFunction:(id)function options:(MTLPipelineOption)options completionHandler:(void (^)(id,MTLComputePipelineReflection*,NSError*))handler;
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor*)descriptor options:(MTLPipelineOption)options completionHandler:(void (^)(id,MTLComputePipelineReflection*,NSError*))handler;
- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor*)descriptor error:(NSError**)error;
- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor*)descriptor options:(MTLPipelineOption)options reflection:(MTLRenderPipelineReflection**)reflection error:(NSError**)error;
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor*)descriptor completionHandler:(void (^)(id,NSError*))handler;
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor*)descriptor options:(MTLPipelineOption)options completionHandler:(void (^)(id,MTLRenderPipelineReflection*,NSError*))handler;
- (id)newCommandQueue;
- (id)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count;
- (id)newCommandQueueWithDescriptor:(id)descriptor;
- (BOOL)supportsTextureSampleCount:(NSUInteger)count;
- (int)retireResources;
- (NativeMetal540SessionRetirement::Record)retirementResult;
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)count;
- (id)newIndirectCommandBufferWithDescriptor:(id)descriptor maxCommandCount:(NSUInteger)count options:(NSUInteger)options;
- (id)newIndirectCommandBufferWithDescriptor:(id)descriptor maxCount:(NSUInteger)count options:(NSUInteger)options;
- (id)newEvent;
- (id)newEventWithOptions:(NSInteger)options;
- (id)newSharedEvent;
- (id)newSharedEventWithOptions:(NSInteger)options;
- (id)newFence;
- (BOOL)respondsToSelector:(SEL)selector;
- (NSString *)productName;
- (NSString *)vendorName;
- (NSString *)familyName;
- (NSUInteger)gpuCoreCount;
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes;
- (NSUInteger)iosurfaceTextureAlignmentBytes;
- (NSUInteger)linearTextureAlignmentBytes;
- (NSUInteger)deviceLinearTextureAlignmentBytes;
- (NSUInteger)deviceLinearReadOnlyTextureAlignmentBytes;
- (NSUInteger)minLinearTextureAlignmentForPixelFormat:(NSUInteger)format;
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(NSUInteger)format;
- (id)newBufferWithBytesNoCopy:(void*)bytes length:(NSUInteger)length options:(NSUInteger)options deallocator:(void (^)(void*,NSUInteger))deallocator;
- (id)newDepthStencilStateWithDescriptor:(id)descriptor;
- (id)newSamplerStateWithDescriptor:(id)descriptor;
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)length options:(NSUInteger)options;
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(id)descriptor;
- (BOOL)isDepth24Stencil8PixelFormatSupported;
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(NSUInteger)format;
- (id)newHeapWithDescriptor:(id)descriptor;
- (MTLSize)sparseTileSizeWithTextureType:(NSUInteger)type pixelFormat:(NSUInteger)format sampleCount:(NSUInteger)samples;
- (MTLSize)sparseTileSizeWithTextureType:(NSUInteger)type pixelFormat:(NSUInteger)format sampleCount:(NSUInteger)samples sparsePageSize:(NSInteger)size;
- (BOOL)supportPriorityBand;
- (id)newIndirectArgumentBufferLayoutWithStructType:(id)type;
- (id)newIntersectionFunctionTableWithDescriptor:(id)descriptor;
- (NSUInteger)dedicatedMemorySize;
- (NSUInteger)sharedMemorySize;
- (id)newBufferWithIOSurface:(IOSurfaceRef)surface;
- (NSUInteger)doubleFPConfig;
- (NSUInteger)halfFPConfig;
- (NSUInteger)singleFPConfig;
- (BOOL)metalAssertionsEnabled;
- (void)setMetalAssertionsEnabled:(BOOL)enabled;
- (id)newIndirectComputeCommandEncoderWithBuffer:(id)buffer;
- (id)newIndirectRenderCommandEncoderWithBuffer:(id)buffer;
- (id)newVisibleFunctionTableWithDescriptor:(id)descriptor;
@end
@implementation Native540AdapterMethods
- (NSUInteger)featureProfile{return NSUIntegerMax;}
- (const Limits *)limits{static const Limits zero{};auto c=context(self);return c?&c->limits:&zero;}
- (void)initLimits {
    auto c=context(self);if(!c)return;
    Limits v{};v.maxFramebufferStorageBits=32;v.maxColorAttachments=1;
    v.maxVertexBuffers=v.maxFragmentBuffers=1;v.maxComputeBuffers=3;
    v.maxTotalComputeThreadsPerThreadgroup=64;v.maxTextureWidth2D=v.maxTextureHeight2D=64;v.maxTextureLayers=1;
    v.maxLineWidth=v.maxPointSize=1;v.minConstantBufferAlignmentBytes=4;v.maxViewportCount=1;
    v.maxVertexAmplificationFactor=v.maxVertexAmplificationCount=1;
    v.maxBufferLength=16384;
    if(c->desktop){v.maxColorAttachments=8;v.maxVertexAttributes=16;v.maxVertexBuffers=v.maxFragmentBuffers=8;
        v.maxVertexTextures=v.maxFragmentTextures=v.maxVertexSamplers=v.maxFragmentSamplers=8;
        v.maxComputeBuffers=8;v.maxComputeTextures=8;v.maxComputeSamplers=8;
        v.maxTotalComputeThreadsPerThreadgroup=512;v.maxComputeThreadgroupMemory=32768;
        v.maxComputeThreadgroupMemoryAlignmentBytes=16;
        v.maxInterpolants=16;v.maxInterpolatedComponents=64;
        v.maxTextureWidth1D=16384;v.maxTextureWidth2D=v.maxTextureHeight2D=16384;
        v.maxTextureWidth3D=v.maxTextureHeight3D=v.maxTextureDepth3D=2048;
        v.maxTextureDimensionCube=16384;v.maxTextureLayers=2048;
        v.maxBufferLength=16u*1024*1024;v.maxIOCommandsInFlight=1;
        v.minConstantBufferAlignmentBytes=64;v.minBufferNoCopyAlignmentBytes=4096;
        v.linearTextureAlignmentBytes=v.iosurfaceTextureAlignmentBytes=64;
        v.iosurfaceReadOnlyTextureAlignmentBytes=64;
        v.deviceLinearTextureAlignmentBytes=v.deviceLinearReadOnlyTextureAlignmentBytes=64;
        v.linearTextureArrayAlignmentBytes=v.linearTextureArrayAlignmentSlice=64;}
    c->limits=v;
}
- (void)initFeatureQueries {
    auto c=context(self);if(!c||c->featuresInitialized)return;
    c->featuresInitialized=true;
    IMP imp=class_getMethodImplementation(class_getSuperclass(object_getClass(self)),@selector(initFeatureQueries));
    ((void(*)(id,SEL))imp)(self,@selector(initFeatureQueries));
}
- (BOOL)respondsToSelector:(SEL)selector {
    if(selector==sel_registerName("targetDeviceInfo")){CB_TRACE16_ONCE("TR:D:hideTDI");return NO;}
    IMP superImp=class_getMethodImplementation(class_getSuperclass(object_getClass(self)),@selector(respondsToSelector:));
    return ((BOOL(*)(id,SEL,SEL))superImp)(self,@selector(respondsToSelector:),selector);
}
- (NSString*)name{return @"Adreno 540 (bounded native backend)";}
- (NSString*)productName{return @"Adreno 540";}
- (NSString*)vendorName{return @"Qualcomm";}
- (NSString*)familyName{return @"Adreno540";}
- (NSUInteger)gpuCoreCount{return 4;}
- (NSUInteger)iosurfaceReadOnlyTextureAlignmentBytes{return 64;}
- (NSUInteger)iosurfaceTextureAlignmentBytes{return 64;}
- (NSUInteger)linearTextureAlignmentBytes{return 64;}
- (NSUInteger)deviceLinearTextureAlignmentBytes{return 64;}
- (NSUInteger)deviceLinearReadOnlyTextureAlignmentBytes{return 64;}
- (NSUInteger)minLinearTextureAlignmentForPixelFormat:(NSUInteger)format{(void)format;return 64;}
- (NSUInteger)minimumLinearTextureAlignmentForPixelFormat:(NSUInteger)format{(void)format;return 64;}
- (uint64_t)registryID{auto c=context(self);return c?c->registryID:0;}
- (uint32_t)acceleratorPort{auto c=context(self);return c?c->service:0;}
- (BOOL)hasUnifiedMemory{return YES;}
- (BOOL)isHeadless{return NO;}
- (BOOL)isRemovable{return NO;}
- (BOOL)isLowPower{return NO;}
- (uint64_t)recommendedMaxWorkingSetSize{return 2ull<<30;}
- (BOOL)supportsSampleCount:(NSUInteger)count{return count==1;}
- (id)newBufferWithBytes:(const void*)bytes length:(NSUInteger)n options:(MTLResourceOptions)o {
    auto c=context(self);id r=(c&&c->backend&&bytes&&n&&n<=[self maxBufferLength])?[c->backend newBufferWithBytes:bytes length:n options:o]:nil;
    if(!r)CB_TRACE16_ONCE("TR:D:bufBytesNil");
    return r;
}
- (NSUInteger)maxBufferLength{auto c=context(self);return (c&&c->desktop)?16u*1024*1024:16384;}
- (NSUInteger)currentAllocatedSize{auto c=context(self);return (c&&c->backend)?[c->backend currentAllocatedSize]:0;}
- (MTLSize)maxThreadsPerThreadgroup{return MTLSizeMake(64,1,1);}
- (NSUInteger)maxThreadgroupMemoryLength{return 0;}
- (BOOL)supportsFamily:(NSInteger)family{(void)family;return NO;}
- (BOOL)supportsFeatureSet:(MTLFeatureSet)set{(void)set;return NO;}
- (id)newBufferWithLength:(NSUInteger)n options:(MTLResourceOptions)o{auto c=context(self);id r=(c&&c->backend&&n<=[self maxBufferLength])?[c->backend newBufferWithLength:n options:o]:nil;if(!r)CB_TRACE16_ONCE("TR:D:bufNil");return r;}
- (id)newTextureWithDescriptor:(MTLTextureDescriptor*)d{auto c=context(self);id r=(c&&c->backend)?[c->backend newTextureWithDescriptor:d]:nil;if(!r)CB_TRACE16_ONCE("TR:D:texNil");return r;}
- (id)newTextureWithDescriptor:(MTLTextureDescriptor*)d iosurface:(IOSurfaceRef)s plane:(NSUInteger)p{auto c=context(self);id r=(c&&c->backend)?[c->backend newTextureWithDescriptor:d iosurface:s plane:p]:nil;if(!r)CB_TRACE16_ONCE("TR:D:iosTexNil");return r;}
- (id)newLibraryWithData:(dispatch_data_t)d error:(NSError**)e{auto c=context(self);id r=(c&&c->backend)?[c->backend newLibraryWithData:d error:e]:nil;if(!r)CB_TRACE16_ONCE("TR:D:libDataNil");return r;}
- (id)newLibraryWithFile:(NSString*)p error:(NSError**)e{auto c=context(self);id r=(c&&c->backend)?[c->backend newLibraryWithFile:p error:e]:nil;if(!r)CB_TRACE16_ONCE("TR:D:libFileNil");return r;}
- (id)newLibraryWithURL:(NSURL*)u error:(NSError**)e{auto c=context(self);id r=(c&&c->backend)?[c->backend newLibraryWithURL:u error:e]:nil;if(!r)CB_TRACE16_ONCE("TR:D:libUrlNil");return r;}
- (id)newDefaultLibrary{auto c=context(self);id r=(c&&c->backend)?[c->backend newDefaultLibrary]:nil;if(!r)CB_TRACE16_ONCE("TR:D:defLibNil");return r;}
- (id)newDefaultLibraryWithBundle:(NSBundle*)b error:(NSError**)e{auto c=context(self);id r=(c&&c->backend)?[c->backend newDefaultLibraryWithBundle:b error:e]:nil;if(!r)CB_TRACE16_ONCE("TR:D:bndlLibNil");return r;}
- (id)newLibraryWithSource:(NSString*)s options:(MTLCompileOptions*)o error:(NSError**)e{auto c=context(self);id r=(c&&c->backend)?[c->backend newLibraryWithSource:s options:o error:e]:nil;if(!r)CB_TRACE16_ONCE("TR:D:srcLibNil");return r;}
- (void)newLibraryWithSource:(NSString*)s options:(MTLCompileOptions*)o completionHandler:(void (^)(id,NSError*))h {
    auto c=context(self);if(!h)return;if(!c||!c->backend){h(nil,nil);return;}id owner=self;[c->backend newLibraryWithSource:s options:o completionHandler:^(Native540Library *p,NSError *e){(void)owner;h(p,e);}];
}
- (id)newComputePipelineStateWithFunction:(id)f error:(NSError**)e{auto c=context(self);id r=(c&&c->backend)?[c->backend newComputePipelineStateWithFunction:f error:e]:nil;if(!r)CB_TRACE16_ONCE("TR:D:cpsNil");return r;}
- (id)newComputePipelineStateWithFunction:(id)f options:(MTLPipelineOption)o reflection:(MTLComputePipelineReflection**)r error:(NSError**)e{auto c=context(self);return (c&&c->backend)?[c->backend newComputePipelineStateWithFunction:f options:o reflection:r error:e]:nil;}
- (id)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor*)d options:(MTLPipelineOption)o reflection:(MTLComputePipelineReflection**)r error:(NSError**)e{auto c=context(self);return (c&&c->backend)?[c->backend newComputePipelineStateWithDescriptor:d options:o reflection:r error:e]:nil;}
- (void)newComputePipelineStateWithFunction:(id)f completionHandler:(void (^)(id,NSError*))h {
    auto c=context(self);if(!h)return;if(!c||!c->backend){h(nil,nil);return;}id owner=self;[c->backend newComputePipelineStateWithFunction:f completionHandler:^(Native540ComputePipeline *p,NSError *e){(void)owner;h(p,e);}];
}
- (void)newComputePipelineStateWithFunction:(id)f options:(MTLPipelineOption)o completionHandler:(void (^)(id,MTLComputePipelineReflection*,NSError*))h {
    auto c=context(self);if(!h)return;if(!c||!c->backend){h(nil,nil,nil);return;}id owner=self;[c->backend newComputePipelineStateWithFunction:f options:o completionHandler:^(Native540ComputePipeline *p,MTLComputePipelineReflection *r,NSError *e){(void)owner;h(p,r,e);}];
}
- (void)newComputePipelineStateWithDescriptor:(MTLComputePipelineDescriptor*)d options:(MTLPipelineOption)o completionHandler:(void (^)(id,MTLComputePipelineReflection*,NSError*))h {
    auto c=context(self);if(!h)return;if(!c||!c->backend){h(nil,nil,nil);return;}id owner=self;[c->backend newComputePipelineStateWithDescriptor:d options:o completionHandler:^(Native540ComputePipeline *p,MTLComputePipelineReflection *r,NSError *e){(void)owner;h(p,r,e);}];
}
- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor*)d error:(NSError**)e{auto c=context(self);id r=(c&&c->backend)?[c->backend newRenderPipelineStateWithDescriptor:d error:e]:nil;if(!r)CB_TRACE16_ONCE("TR:D:rpsNil");return r;}
- (id)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor*)d options:(MTLPipelineOption)o reflection:(MTLRenderPipelineReflection**)r error:(NSError**)e{auto c=context(self);return (c&&c->backend)?[c->backend newRenderPipelineStateWithDescriptor:d options:o reflection:r error:e]:nil;}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor*)d completionHandler:(void (^)(id,NSError*))h {
    auto c=context(self);if(!h)return;if(!c||!c->backend){h(nil,nil);return;}id owner=self;[c->backend newRenderPipelineStateWithDescriptor:d completionHandler:^(Native540RenderPipeline *p,NSError *e){(void)owner;h(p,e);}];
}
- (void)newRenderPipelineStateWithDescriptor:(MTLRenderPipelineDescriptor*)d options:(MTLPipelineOption)o completionHandler:(void (^)(id,MTLRenderPipelineReflection*,NSError*))h {
    auto c=context(self);if(!h)return;if(!c||!c->backend){h(nil,nil,nil);return;}id owner=self;[c->backend newRenderPipelineStateWithDescriptor:d options:o completionHandler:^(Native540RenderPipeline *p,MTLRenderPipelineReflection *r,NSError *e){(void)owner;h(p,r,e);}];
}
- (id)newCommandQueue{
    auto c=context(self);if(!c||!c->backend)return nil;
    id q=[c->backend newCommandQueue];
#ifdef NATIVE540_IOS16_ADAPTER
    if(!q){CB_TRACE16_ONCE("TR:Q:newNil");return nil;}
    CB_TRACE16_ONCE("TR:Q:new");
    return [[Native540QueueProxy16 alloc] initWithBackend:q device:self maxCommandBufferCount:16];
#else
    return q;
#endif
}
- (id)newCommandQueueWithMaxCommandBufferCount:(NSUInteger)count {
    auto c=context(self);SEL selector=_cmd;
    if(!c||!c->desktop||![c->backend respondsToSelector:selector])return nil;
#ifdef NATIVE540_IOS16_ADAPTER
    NSUInteger clamped=(count==0||count>64)?64:count;
    id q=((id(*)(id,SEL,NSUInteger))[c->backend methodForSelector:selector])(c->backend,selector,clamped);
    if(!q){CB_TRACE16_ONCE("TR:Q:newMaxNil");return nil;}
    CB_TRACE16_ONCE("TR:Q:newMax");
    return [[Native540QueueProxy16 alloc] initWithBackend:q device:self maxCommandBufferCount:clamped];
#else
    return ((id(*)(id,SEL,NSUInteger))[c->backend methodForSelector:selector])(c->backend,selector,count);
#endif
}
- (id)newCommandQueueWithDescriptor:(id)descriptor {
    NSUInteger maxCount=64;
    if(descriptor&&[descriptor respondsToSelector:@selector(maxCommandBufferCount)]){
        NSUInteger v=((NSUInteger(*)(id,SEL))[descriptor methodForSelector:@selector(maxCommandBufferCount)])(descriptor,@selector(maxCommandBufferCount));
        if(v>0&&v<=64)maxCount=v;
    }
    return [self newCommandQueueWithMaxCommandBufferCount:maxCount];
}
- (BOOL)supportsTextureSampleCount:(NSUInteger)count{return count==1;}
- (int)retireResources{auto c=context(self);return (c&&c->backend)?[c->backend retireResources]:0;}
- (NativeMetal540SessionRetirement::Record)retirementResult{auto c=context(self);return (c&&c->backend)?[c->backend retirementResult]:NativeMetal540SessionRetirement::Record{};}
// Unsupported creation APIs fail explicitly; no dummy resource or Apple tier.
- (BOOL)supportsVertexAmplificationCount:(NSUInteger)n{return n==1;}
- (id)newIndirectCommandBufferWithDescriptor:(id)d maxCommandCount:(NSUInteger)n options:(NSUInteger)o{(void)d;(void)n;(void)o;return nil;}
- (id)newIndirectCommandBufferWithDescriptor:(id)d maxCount:(NSUInteger)n options:(NSUInteger)o{(void)d;(void)n;(void)o;return nil;}
- (id)newEvent{
#ifdef NATIVE540_IOS16_ADAPTER
    CB_TRACE16_ONCE("TR:D:newEvent");
    return [[Native540Event16 alloc] initWithDevice:self];
#else
    return nil;
#endif
}
- (id)newEventWithOptions:(NSInteger)options{(void)options;return [self newEvent];}
- (id)newSharedEvent{
#ifdef NATIVE540_IOS16_ADAPTER
    CB_TRACE16_ONCE("TR:D:newShEvent");
    return [[Native540SharedEvent16 alloc] initWithDevice:self];
#else
    return nil;
#endif
}
- (id)newSharedEventWithOptions:(NSInteger)options{(void)options;return [self newSharedEvent];}
- (id)newFence{
#ifdef NATIVE540_IOS16_ADAPTER
    CB_TRACE16_ONCE("TR:D:newFence");
    return [[Native540Fence16 alloc] initWithDevice:self];
#else
    return nil;
#endif
}
- (id)newBufferWithBytesNoCopy:(void*)p length:(NSUInteger)n options:(NSUInteger)o deallocator:(void (^)(void*,NSUInteger))deallocator{(void)p;(void)n;(void)o;(void)deallocator;return nil;}
- (id)newDepthStencilStateWithDescriptor:(id)d {
    auto c=context(self);if(!c||!c->desktop||![c->backend respondsToSelector:_cmd]){CB_TRACE16_ONCE("TR:D:dssNil");return nil;}
    id r=((id(*)(id,SEL,id))[c->backend methodForSelector:_cmd])(c->backend,_cmd,d);
    if(!r)CB_TRACE16_ONCE("TR:D:dssNil");
    return r;
}
- (id)newSamplerStateWithDescriptor:(id)d {
    auto c=context(self);if(!c||!c->desktop||![c->backend respondsToSelector:_cmd]){CB_TRACE16_ONCE("TR:D:smpNil");return nil;}
    id r=((id(*)(id,SEL,id))[c->backend methodForSelector:_cmd])(c->backend,_cmd,d);
    if(!r)CB_TRACE16_ONCE("TR:D:smpNil");
    return r;
}
- (MTLSizeAndAlign)heapBufferSizeAndAlignWithLength:(NSUInteger)n options:(NSUInteger)o{(void)n;(void)o;return {0,0};}
- (MTLSizeAndAlign)heapTextureSizeAndAlignWithDescriptor:(id)d{(void)d;return {0,0};}
- (BOOL)isDepth24Stencil8PixelFormatSupported{return NO;}
- (NSUInteger)minimumTextureBufferAlignmentForPixelFormat:(NSUInteger)f{(void)f;return 16;}
- (id)newHeapWithDescriptor:(id)d{(void)d;return nil;}
- (MTLSize)sparseTileSizeWithTextureType:(NSUInteger)t pixelFormat:(NSUInteger)f sampleCount:(NSUInteger)n{(void)t;(void)f;(void)n;return {0,0,0};}
- (MTLSize)sparseTileSizeWithTextureType:(NSUInteger)t pixelFormat:(NSUInteger)f sampleCount:(NSUInteger)n sparsePageSize:(NSInteger)s{(void)t;(void)f;(void)n;(void)s;return {0,0,0};}
- (BOOL)supportPriorityBand{return NO;}
- (id)newIndirectArgumentBufferLayoutWithStructType:(id)t{(void)t;return nil;}
- (id)newIntersectionFunctionTableWithDescriptor:(id)d{(void)d;return nil;}
- (NSUInteger)dedicatedMemorySize{return 0;}
- (NSUInteger)sharedMemorySize{uint64_t bytes=0;size_t n=sizeof bytes;return sysctlbyname("hw.memsize",&bytes,&n,nullptr,0)==0&&n==sizeof bytes?NSUInteger(bytes):0;}
- (id)newBufferWithIOSurface:(IOSurfaceRef)s{(void)s;return nil;}
- (NSUInteger)doubleFPConfig{return 0;}
- (NSUInteger)halfFPConfig{return 0;}
- (NSUInteger)singleFPConfig{return 0;}
- (BOOL)metalAssertionsEnabled{return NO;}
- (void)setMetalAssertionsEnabled:(BOOL)enabled{(void)enabled;}
- (id)newIndirectComputeCommandEncoderWithBuffer:(id)b{(void)b;return nil;}
- (id)newIndirectRenderCommandEncoderWithBuffer:(id)b{(void)b;return nil;}
- (id)newVisibleFunctionTableWithDescriptor:(id)d{(void)d;return nil;}
@end
static id createInitializedBackend(id ownedBackend,uint32_t service,bool desktop,NSError **error){
    Native540Device *backend=(Native540Device*)ownedBackend;
    if(error)*error=nil;
    auto fail=[&](NSString *why)->id{if(error)*error=[NSError errorWithDomain:@"Native540DeviceAdapter" code:-5500 userInfo:@{NSLocalizedDescriptionKey:why}];return nil;};
    if(!backend||!service)return fail(@"Missing owned native backend or accelerator");
    Class base=objc_lookUpClass("_MTLDevice");
    const char *activeLimitsType=limitsType;
    const char *adapterClassName="NativeMetal540InitializedDevice21H461";
#ifndef NATIVE540_DESKTOP_HOST_MODEL
    Method lm=base?class_getInstanceMethod(base,sel_registerName("limits")):nullptr;
    NSOperatingSystemVersion version=NSProcessInfo.processInfo.operatingSystemVersion;
    const bool isIOS16=(version.majorVersion==16&&version.minorVersion==7);
    const bool isIOS17=(version.majorVersion==17&&version.minorVersion==7);
    if(!isIOS16&&!isIOS17)return fail(@"Only qualified 16.7 or 17.7 target is admitted");
    const size_t expectedSize=isIOS16?528u:536u;
    activeLimitsType=isIOS16?limitsType16:limitsType;
    adapterClassName=isIOS16?"NativeMetal540InitializedDevice20H392":"NativeMetal540InitializedDevice21H461";
    if(!base||class_getInstanceSize(base)!=expectedSize||!lm||strcmp(method_getTypeEncoding(lm),activeLimitsType))return fail(@"Target Metal layout/encoding mismatch");
    const struct {const char *name,*type;} required[]={
        {"initFeatureQueries","v16@0:8"},{"initGPUFamilySupport","v16@0:8"}};
    for(const auto &q:required){Method m=class_getInstanceMethod(base,sel_registerName(q.name));
        if(!m||strcmp(method_getTypeEncoding(m),q.type))return fail(@"Target Metal initializer ABI mismatch");}
#endif
    {
        std::lock_guard<std::mutex> guard(classLock);
        if(!adapterClass){
            Class cls=objc_allocateClassPair(base,adapterClassName,0);if(!cls)return fail(@"Adapter class allocation failed");
#ifndef NATIVE540_DESKTOP_HOST_MODEL
            NativeMetal540Capabilities::Report report{};
            NativeMetal540Capabilities::Evidence evidence(NativeMetal540Capabilities::LinearRGBA8RasterCode|
                NativeMetal540Capabilities::LinearRGBA8DevicePixels|NativeMetal540Capabilities::RestrictedDescriptorAdmission);
            if(!NativeMetal540InstallQueries(cls,base,evidence,report)){objc_disposeClassPair(cls);return fail(@"Target capability-query preflight rejected");}
#endif
            unsigned count=0;Method *methods=class_copyMethodList(Native540AdapterMethods.class,&count);bool ok=true;
            for(unsigned i=0;i<count&&ok;++i){SEL s=method_getName(methods[i]);const char *types=method_getTypeEncoding(methods[i]);
                if(s==sel_registerName("limits"))types=activeLimitsType;
                ok=class_addMethod(cls,s,method_getImplementation(methods[i]),types);}
            free(methods);if(!ok){objc_disposeClassPair(cls);return fail(@"Adapter method installation failed");}
            // Unknown selectors on the system device must never escape into a
            // QuartzCore dispatch block (boot 0x3e0635af sig6: objc_terminate
            // from QuartzCore via libdispatch). Record and return without
            // success. The recorder lives in the desktop objects; legacy
            // plugin builds that do not link them keep a NULL pointer.
            if(!class_addMethod(cls,@selector(methodSignatureForSelector:),(IMP)adapterSignatureFallback,"@@:@:")||
               !class_addMethod(cls,@selector(forwardInvocation:),(IMP)adapterForwardFallback,"v@:@")){
                objc_disposeClassPair(cls);return fail(@"Adapter forwarding installation failed");}
            objc_registerClassPair(cls);adapterClass=cls;
        }
    }
    auto c=[Native540AdapterContext new];c->backend=backend;c->desktop=desktop;
#ifndef NATIVE540_DESKTOP_HOST_MODEL
    if(IOObjectRetain(service)!=KERN_SUCCESS)return fail(@"Accelerator retain failed");c->service=service;
    if(IORegistryEntryGetRegistryEntryID(service,&c->registryID)!=KERN_SUCCESS||!c->registryID)return fail(@"Accelerator registry identity failed");
#endif
    id allocated=[adapterClass alloc];if(!allocated)return fail(@"Metal subclass allocation failed");
    objc_setAssociatedObject(allocated,&contextKey,c,OBJC_ASSOCIATION_RETAIN_NONATOMIC);
    id device=[allocated init];if(!device)return fail(@"Metal superclass initialization failed");
    @try {[(Native540AdapterMethods*)device initLimits];[(Native540AdapterMethods*)device initFeatureQueries];}
    @catch(NSException *e){return fail([NSString stringWithFormat:@"Metal device initialization exception: %@",e.reason]);}
    if([backend respondsToSelector:@selector(setPublicDeviceIdentity:)])[backend setPublicDeviceIdentity:device];
    if(desktop){
        // Full protocol/signature audit gates desktop registration. Only on
        // the qualified target is a gap fatal; the host model records it.
        auto audit=NativeMetal540AuditDeviceProtocols(device);
#ifdef NATIVE540_TARGET_METAL
        if(audit.missing||audit.mismatched)return fail([NSString stringWithFormat:@"Protocol audit: %u missing %u mismatched %.48s",audit.missing,audit.mismatched,audit.first]);
#else
        (void)audit;
#endif
        // Adopt the framework's own registered protocols after the audit:
        // the same route sagit uses. No duplicate protocol is invented.
        Protocol *deviceProtocol=objc_getProtocol("MTLDevice"),*spi=objc_getProtocol("MTLDeviceSPI");
        Class cls=object_getClass(device);
        if(deviceProtocol&&!class_conformsToProtocol(cls,deviceProtocol))class_addProtocol(cls,deviceProtocol);
        if(spi&&!class_conformsToProtocol(cls,spi))class_addProtocol(cls,spi);
        if((deviceProtocol&&!class_conformsToProtocol(cls,deviceProtocol))||(spi&&!class_conformsToProtocol(cls,spi)))
            return fail(@"Framework protocol adoption failed after audit");
    }
    return device;
}
id NativeMetal540CreateInitializedDevice(Native540Device *backend,uint32_t service,NSError **error){
    return createInitializedBackend(backend,service,false,error);
}
id NativeMetal540CreateInitializedDesktopDevice(id backend,uint32_t service,NSError **error){
    if(![backend respondsToSelector:@selector(newCommandQueueWithMaxCommandBufferCount:)]){
        if(error)*error=[NSError errorWithDomain:@"Native540DeviceAdapter" code:-5503 userInfo:@{NSLocalizedDescriptionKey:@"Concrete desktop backend required"}];return nil;
    }
    return createInitializedBackend(backend,service,true,error);
}
