// SPDX-License-Identifier: BSD-2-Clause-Patent
// Bounded offline original lifecycle instrument; no desktop claim.
#include <IOKit/IOPlatformExpert.h>
#include "P21SwapDebug.h"
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOUserClient.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSSerialize.h>
#include <libkern/c++/OSData.h>
#include <kern/task.h>
#include <sys/proc.h>
#include <pexpert/pexpert.h>
#include <mach/kmod.h>
#include <machine/machine_routines.h>
extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" void native_legacy_display_static_init(void) __asm__("__GLOBAL__sub_I_NativeLegacyDisplay.cpp");
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" void native_gop_presenter_static_init(void) __asm__("__GLOBAL__sub_I_NativeGOPPresenter.cpp");
extern "C" IOService *native_gop_presenter_create(void);
static IOService *pendingLegacyDisplay;
static IOService *activeGOPPresenter,*activeGOPNub;
// GPU hand-off presenter (sheng-fb-gpu=1, phase 4): lives beside the display driver, which offers it frames instead of copying them.
static IOService *gpuHandoffPresenter;
extern "C" bool native_gop_gpu_offer(IOService *,void *display,IOMemoryDescriptor *,uint64_t stride,uint32_t width,uint32_t height);
extern "C" void native_gop_presenter_set_source(IOService *presenter,IOService *nub);
extern "C" void cheeseburger_bootlog_step(const char *) __attribute__((weak_import));
volatile uint32_t native_legacy_gpu_fallbacks,native_legacy_gpu_last_status;
static IOService *activeLegacyDisplay;
// Keep one diagnostic mapping alive until reboot, even after backend stop.
// The pulse is permanently closed before any system-frame copy.
static IOMemoryMap *diagnosticAnchorMapping;
extern "C" int boot_progress_pulse_anchor(uintptr_t,uint64_t,unsigned,unsigned,unsigned) __attribute__((weak_import));
static IORegistryEntry *unitScaleChosen;
static bool unitScaleAdded,unitRotationAdded;
static void finishUnitScalePolicy(bool keep) {
    if(unitScaleChosen && !keep) {
        if(unitScaleAdded)unitScaleChosen->removeProperty("display-scale");
        if(unitRotationAdded)unitScaleChosen->removeProperty("display-rotation");
    }
    OSSafeReleaseNULL(unitScaleChosen);unitScaleAdded=false;unitRotationAdded=false;
}
static bool publishOrMatchWord(IORegistryEntry *entry,const char *key,uint32_t value,bool &added) {
    OSObject *previous=entry->getProperty(key);
    if(previous) {
        OSData *data=OSDynamicCast(OSData,previous);uint32_t word=0;
        if(!data || data->getLength()!=sizeof(word))return false;
        memcpy(&word,data->getBytesNoCopy(),sizeof(word));return word==value;
    }
    OSData *data=OSData::withBytes(&value,sizeof(value));
    bool result=data && entry->setProperty(key,data);OSSafeReleaseNULL(data);added=result;return result;
}
extern "C" {
volatile uint32_t native_legacy_stage;
volatile int native_legacy_meta_status=-1;
volatile uint32_t native_legacy_init_result,native_legacy_start_result,native_legacy_probe_match;
volatile uint32_t native_legacy_parent_match,native_legacy_object_size,native_legacy_released;
volatile uint64_t native_legacy_object,native_legacy_nub,native_legacy_workloop;
volatile uint32_t native_legacy_guard_slot;
volatile uint64_t native_legacy_guard_object,native_legacy_guard_caller;
volatile int native_legacy_surface_status=-1;
volatile uint32_t native_legacy_surface_found;
volatile uint64_t native_legacy_video_base,native_legacy_video_bytes;
volatile uint64_t native_legacy_gop_map,native_legacy_gop_virtual,native_legacy_gop_physical,native_legacy_gop_bytes;
volatile uint32_t native_legacy_gop_width,native_legacy_gop_height;
volatile uint32_t native_legacy_registration_calls,native_legacy_properties_length;
volatile uint32_t native_legacy_dt_attached;
volatile int native_legacy_unit_scale_status=-1;
volatile uint32_t native_legacy_unit_scale_calls,native_legacy_chosen_scale,native_legacy_chosen_rotation;
volatile uint32_t native_legacy_pm_stage,native_legacy_pm_calls,native_legacy_pm_callbacks,native_legacy_pm_ordinal;
volatile int native_legacy_pm_status=-1;
volatile uint32_t native_legacy_swap_validation_calls,native_legacy_swap_validation_result,native_legacy_swap_validation_reason;
volatile uint64_t native_legacy_swap_request,native_legacy_swap_surface;
volatile uint32_t native_legacy_transfer_calls;
volatile int native_legacy_transfer_status=-1;
volatile uint64_t native_legacy_transfer_bytes,native_legacy_transfer_request;
volatile uint32_t native_legacy_retirement_calls,native_legacy_retired_generation,native_legacy_presented_generation,native_legacy_retired_frames;
volatile uint64_t native_legacy_retired_current,native_legacy_retired_pending;
char native_legacy_properties[4096];
volatile uint32_t native_legacy_client_calls,native_legacy_client_type;
volatile int native_legacy_client_pid,native_legacy_client_status=-1;
volatile uint64_t native_legacy_client_task,native_legacy_client_object;
char native_legacy_client_class[64];
extern kern_return_t OSKextLoadKextWithIdentifier(const char *);
extern int boot_progress_prepare_scanout(void) __attribute__((weak_import));
extern void boot_progress_cancel_scanout(void) __attribute__((weak_import));
extern void boot_progress_stage(const char *) __attribute__((weak_import));
volatile uint32_t native_legacy_prepare_calls,native_legacy_prepare_reason,native_legacy_prepare_attempts;
volatile uint32_t native_legacy_prepare_failures,native_legacy_prepare_retried,native_legacy_prepare_max_attempts;
volatile uint64_t native_legacy_prepare_wait_us;
static uint64_t probeNowUs(void) {uint64_t ns;absolutetime_to_nanoseconds(mach_absolute_time(),&ns);return ns/1000;}
bool native_legacy_prepare_scanout(void) {
    native_legacy_prepare_calls=native_legacy_prepare_calls+1;native_legacy_prepare_reason=0;native_legacy_prepare_attempts=0;
    if (!boot_progress_prepare_scanout) return true;
    if (ml_at_interrupt_context()) {native_legacy_prepare_reason=1;return false;}
    if (!ml_get_interrupts_enabled()) {native_legacy_prepare_reason=2;return false;}
    // Yield to any in-flight diagnostic writer; never spin on a preempted
    // holder or claim a frame that the console can still overwrite.
    const uint64_t began=probeNowUs();
    for (unsigned attempt=0;attempt<100;++attempt) {
        native_legacy_prepare_attempts=attempt+1;
        if (boot_progress_prepare_scanout()) {
            if(attempt) {
                native_legacy_prepare_retried=native_legacy_prepare_retried+1;native_legacy_prepare_wait_us=native_legacy_prepare_wait_us+(probeNowUs()-began);
                if(attempt+1>native_legacy_prepare_max_attempts)native_legacy_prepare_max_attempts=attempt+1;
            }
            return true;
        }
        IOSleep(1);
    }
    native_legacy_prepare_failures=native_legacy_prepare_failures+1;native_legacy_prepare_wait_us=native_legacy_prepare_wait_us+(probeNowUs()-began);
    native_legacy_prepare_reason=3;
    if(boot_progress_cancel_scanout)boot_progress_cancel_scanout();
    return false;
}
__attribute__((noinline)) void native_legacy_display_checkpoint(void) {__asm__ volatile("" ::: "memory");}
__attribute__((noinline)) void native_legacy_gop_mapping_checkpoint(void) {__asm__ volatile("" ::: "memory");}
__attribute__((noinline)) void native_legacy_client_checkpoint(void) {__asm__ volatile("" ::: "memory");}
void native_legacy_pm_observed(unsigned stage,IOReturn status,unsigned long ordinal) {
    native_legacy_pm_stage=stage;native_legacy_pm_status=status;native_legacy_pm_ordinal=(uint32_t)ordinal;
    native_legacy_pm_calls=native_legacy_pm_calls+1;
    if(stage==3)native_legacy_pm_callbacks=native_legacy_pm_callbacks+1;
}
__attribute__((noinline)) void native_legacy_swap_validation_checkpoint(bool,unsigned,const void *,const void *) {__asm__ volatile("" ::: "memory");}
// Last rejected swap request, copied from the original request layout the validator reads (offsets
// qualified in NativeLegacyDisplay::validateSwap). Observation only; nothing here changes the verdict.
volatile uint32_t native_legacy_swap_accepted_count,native_legacy_swap_rejected_count,native_legacy_rej_reason;
volatile uint64_t native_legacy_rej_surfaces[4];
volatile uint32_t native_legacy_rej_state[3],native_legacy_rej_options[3],native_legacy_rej_size[2],native_legacy_rej_rects[2][4];
char native_legacy_rej_class[32];
volatile uint64_t native_legacy_rej_surface[7];   // width, height, format, planes, stride, allocation, descriptor bytes of the last rejected surface
void native_legacy_surface_rejected(uint64_t width,uint64_t height,uint32_t format,uint32_t planes,uint64_t stride,uint64_t allocation,uint64_t bytes) {
    native_legacy_rej_surface[0]=width;native_legacy_rej_surface[1]=height;native_legacy_rej_surface[2]=format;native_legacy_rej_surface[3]=planes;
    native_legacy_rej_surface[4]=stride;native_legacy_rej_surface[5]=allocation;native_legacy_rej_surface[6]=bytes;
}
// CPU1-only coherent samples from the actual failed validation invocation.
static P21SwapSample p21_swap_first,p21_swap_latest;
static uint32_t p21_swap_serial;
void p21_swap_debug_observed(bool accepted,unsigned reason,const void *display,const void *request) {
 if(accepted || reason!=3 || !display || !request)return;
 P21SwapSample sample={};
 const unsigned char *q=static_cast<const unsigned char *>(request);
 const unsigned char *d=static_cast<const unsigned char *>(display);
 memcpy(sample.src,q+17,16);memcpy(sample.dst,q+81,16);
 memcpy(&sample.swap_id,q+788,4);
 memcpy(&sample.raw804,q+804,4);memcpy(&sample.raw808,q+808,4);memcpy(&sample.dummy,q+812,4);
 memcpy(&sample.request_w,q+816,4);memcpy(&sample.request_h,q+820,4);
#ifdef UNIXNU_OS_IOS16
 memcpy(&sample.display_w,d+5208,4);memcpy(&sample.display_h,d+5212,4);
#else
 memcpy(&sample.display_w,d+5808,4);memcpy(&sample.display_h,d+5812,4);
#endif
 sample.gop_w=native_legacy_gop_width;sample.gop_h=native_legacy_gop_height;
 sample.self=(uintptr_t)display;sample.request=(uintptr_t)request;
 sample.mask=p21_swap_failed_fields(&sample);
 boolean_t irq=ml_set_interrupts_enabled(FALSE);
 sample.serial=++p21_swap_serial;
 if(!p21_swap_first.serial)p21_swap_first=sample;
 p21_swap_latest=sample;
 ml_set_interrupts_enabled(irq);
 // Bounded console message; never print once per rejected frame.
 if(sample.serial==1)IOLog("P21 SWAP3 first id=%u mask=%x req=%ux%u drv=%ux%u raw804=%x raw808=%x dummy=%x\n",
  sample.swap_id,sample.mask,sample.request_w,sample.request_h,sample.display_w,sample.display_h,
  sample.raw804,sample.raw808,sample.dummy);
}
void p21_swap_debug_snapshot(P21SwapSample *first,P21SwapSample *latest) {
 boolean_t irq=ml_set_interrupts_enabled(FALSE);
 *first=p21_swap_first;*latest=p21_swap_latest;
 ml_set_interrupts_enabled(irq);
}

static void recordRejectedSwap(unsigned reason,const void *request,const void *surface) {
    const unsigned char *bytes=reinterpret_cast<const unsigned char *>(request);
    if(!bytes)return;
    native_legacy_rej_reason=reason;
    uint64_t surfaces[4]={};
#ifdef UNIXNU_OS_IOS16
    memcpy(surfaces,bytes+2184,sizeof(surfaces));
#else
    memcpy(surfaces,bytes+2624,sizeof(surfaces));
#endif
    for(unsigned i=0;i<4;++i)native_legacy_rej_surfaces[i]=surfaces[i];
    const unsigned stateOffsets[3]={792,796,800},optionOffsets[3]={804,808,812};
    for(unsigned i=0;i<3;++i){uint32_t a=0,b=0;memcpy(&a,bytes+stateOffsets[i],4);memcpy(&b,bytes+optionOffsets[i],4);
        native_legacy_rej_state[i]=a;native_legacy_rej_options[i]=b;}
    uint32_t w=0,h=0;memcpy(&w,bytes+816,4);memcpy(&h,bytes+820,4);native_legacy_rej_size[0]=w;native_legacy_rej_size[1]=h;
    const unsigned rectOffsets[2]={17,81};
    for(unsigned r=0;r<2;++r){uint32_t rect[4]={};memcpy(rect,bytes+rectOffsets[r],sizeof(rect));
        for(unsigned i=0;i<4;++i)native_legacy_rej_rects[r][i]=rect[i];}
    char name[32]={};
    if(surface){const OSObject *object=reinterpret_cast<const OSObject *>(surface);
        const OSMetaClass *meta=object->getMetaClass();const char *cls=meta?meta->getClassName():nullptr;
        if(cls)strlcpy(name,cls,sizeof(name));}
    memcpy(native_legacy_rej_class,name,sizeof(name));
}
// Content statistics of presented frames (copy = kind 0, blank fill = kind 1): the first 32 are kept, with the time
// in seconds since the first frame. A per-frame record shows the animation cadence and when the OS blanks the panel.
#define NATIVE_LEGACY_FRAMES 32
volatile uint32_t native_legacy_frame_count;
volatile uint32_t native_legacy_frame_kind[NATIVE_LEGACY_FRAMES];
volatile uint32_t native_legacy_frame_time[NATIVE_LEGACY_FRAMES];
volatile uint64_t native_legacy_frame_stats[NATIVE_LEGACY_FRAMES][5];
static uint64_t frameEpoch;
void native_legacy_frame_observed(unsigned kind,uint64_t count,uint64_t minx,uint64_t miny,uint64_t maxx,uint64_t maxy) {
    uint32_t n=native_legacy_frame_count;
    uint64_t now,frequency;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(now));__asm__ volatile("mrs %0, cntfrq_el0":"=r"(frequency));
    if(!frameEpoch)frameEpoch=now;
    if(n<NATIVE_LEGACY_FRAMES) {
        native_legacy_frame_kind[n]=kind;
        native_legacy_frame_time[n]=frequency?(uint32_t)((now-frameEpoch)/frequency):0;
        native_legacy_frame_stats[n][0]=count;native_legacy_frame_stats[n][1]=minx;native_legacy_frame_stats[n][2]=miny;
        native_legacy_frame_stats[n][3]=maxx;native_legacy_frame_stats[n][4]=maxy;
    }
    native_legacy_frame_count=n+1;
}
volatile uint32_t native_legacy_frame_colors[8][4];
volatile uint64_t native_legacy_frame_color_counts[8][4],native_legacy_frame_color_other[8];
// Called right after the matching native_legacy_frame_observed(); fills slot count-1 (or the blank slot).
void native_legacy_frame_colors_observed(const uint32_t *colors,const uint64_t *counts,uint64_t other) {
    uint32_t n=native_legacy_frame_count;
    if(!n || n>8)return;   // dominant colours are kept for the first eight frames only
    n-=1;
    for(unsigned i=0;i<4;++i){native_legacy_frame_colors[n][i]=colors[i];native_legacy_frame_color_counts[n][i]=counts[i];}
    native_legacy_frame_color_other[n]=other;
}
// The life of every accepted swap, from the kernel's side: validated (the client submitted it), offered to the GPU copy (or started on the CPU),
// and retired. Times are microseconds since boot; the last 64 are kept.
struct SwapEvent {uint64_t submitted,offered,done;uint32_t number;};
static SwapEvent swapEvents[64];static uint32_t swapEventCount;
extern "C" void native_legacy_swap_stage(unsigned stage) {
    const uint64_t now=probeNowUs();
    uint32_t total=swapEventCount;
    if(stage==0) {
        SwapEvent &e=swapEvents[total%64];e={now,0,0,total+1};swapEventCount=total+1;return;
    }
    uint32_t first=total>64?total-64:0;
    for(uint32_t i=first;i<total;++i) {
        SwapEvent &e=swapEvents[i%64];
        if(stage==1 && !e.offered && !e.done){e.offered=now;return;}
        if(stage==2 && !e.done){e.done=now;if(!e.offered)e.offered=now;return;}
    }
}
extern "C" unsigned native_legacy_swap_timeline(char *out,unsigned cap) {
    unsigned at=0;out[0]=0;
    uint32_t total=swapEventCount,first=total>40?total-40:0;
    for(uint32_t i=first;i<total && at+90<cap;++i) {
        const SwapEvent &e=swapEvents[i%64];
        uint64_t previous=i>first?swapEvents[(i-1)%64].submitted:e.submitted;
        at+=snprintf(out+at,cap-at,"W%u t=%llu.%03llus +%llums offer=%lldms done=%lldms\n",e.number,(unsigned long long)(e.submitted/1000000),
            (unsigned long long)((e.submitted/1000)%1000),(unsigned long long)((e.submitted-previous)/1000),
            e.offered?(long long)((e.offered-e.submitted)/1000):-1LL,e.done?(long long)((e.done-e.submitted)/1000):-1LL);
    }
    return at;
}
// The display refresh tick (NativeLegacyDisplay, sheng-vsync): vsync messages sent, arms, idle stops, late ticks, starts, refresh
// properties reported at that rate, and the rate.
static volatile uint64_t vsyncEvents[6];
static volatile unsigned vsyncHz;
void native_legacy_vsync_observed(unsigned event,unsigned hz) {
    if(event<6)vsyncEvents[event]=vsyncEvents[event]+1;
    vsyncHz=hz;
}
extern "C" unsigned native_legacy_prepare_report(char *out,unsigned cap) {
    return snprintf(out,cap,"prepare calls=%u failures=%u retried=%u max_attempts=%u waited_ms=%llu vsync hz=%u sent=%llu arms=%llu idle=%llu late=%llu start=%llu refresh=%llu",
        native_legacy_prepare_calls,native_legacy_prepare_failures,native_legacy_prepare_retried,native_legacy_prepare_max_attempts,
        (unsigned long long)(native_legacy_prepare_wait_us/1000),vsyncHz,(unsigned long long)vsyncEvents[1],(unsigned long long)vsyncEvents[0],
        (unsigned long long)vsyncEvents[2],(unsigned long long)vsyncEvents[3],(unsigned long long)vsyncEvents[4],(unsigned long long)vsyncEvents[5]);
}
void native_legacy_swap_validation_observed(bool accepted,unsigned reason,const void *request,const void *surface) {
    if(accepted)native_legacy_swap_stage(0);
    if(accepted)native_legacy_swap_accepted_count=native_legacy_swap_accepted_count+1;
    else {native_legacy_swap_rejected_count=native_legacy_swap_rejected_count+1;recordRejectedSwap(reason,request,surface);}
    native_legacy_swap_validation_calls=native_legacy_swap_validation_calls+1;
    native_legacy_swap_validation_result=accepted;native_legacy_swap_validation_reason=reason;
    native_legacy_swap_request=(uintptr_t)request;native_legacy_swap_surface=(uintptr_t)surface;
    native_legacy_swap_validation_checkpoint(accepted,reason,request,surface);
}
// Time of the pixel copy into the scanout buffer (counter ticks): swaps completed, last/maximum/sum, for the banner.
volatile uint64_t native_legacy_copy_n,native_legacy_copy_last,native_legacy_copy_max,native_legacy_copy_sum,native_legacy_copy_bytes_last,native_legacy_copy_bytes_sum;
void native_legacy_copy_timing_observed(uint64_t ticks,uint64_t bytes) {
    native_legacy_copy_bytes_last=bytes;native_legacy_copy_bytes_sum=native_legacy_copy_bytes_sum+bytes;
    native_legacy_copy_n=native_legacy_copy_n+1;native_legacy_copy_last=ticks;native_legacy_copy_sum=native_legacy_copy_sum+ticks;
    if(ticks>native_legacy_copy_max)native_legacy_copy_max=ticks;
}
extern "C" void p21_scanout_complete(void);
__attribute__((noinline)) void native_legacy_transfer_observed(IOReturn status,const void *request,uint64_t bytes) {
    native_legacy_transfer_calls=native_legacy_transfer_calls+1;
    if(status==kIOReturnSuccess)native_legacy_swap_stage(2);
    native_legacy_transfer_status=status;native_legacy_transfer_request=(uintptr_t)request;native_legacy_transfer_bytes=bytes;
    p21_scanout_complete();
    if(status!=kIOReturnSuccess && boot_progress_stage) {
        char message[120];snprintf(message,sizeof(message),"DISPLAY COPY FAILED status=%08x prepare=%u tries=%u",
          (unsigned)status,native_legacy_prepare_reason,native_legacy_prepare_attempts);
        boot_progress_stage(message);
    }
}
bool native_legacy_gpu_offer(void *display,IOMemoryDescriptor *memory,uint64_t stride,uint32_t width,uint32_t height) {
    return gpuHandoffPresenter && native_gop_gpu_offer(gpuHandoffPresenter,display,memory,stride,width,height);
}
void native_legacy_gpu_fallback_observed(int status) {
    native_legacy_gpu_last_status=(uint32_t)status;native_legacy_gpu_fallbacks=native_legacy_gpu_fallbacks+1;
}
__attribute__((noinline)) void native_legacy_retirement_observed(IOService *display) {
    const unsigned char *bytes=reinterpret_cast<const unsigned char *>(display);
    uint64_t current=0,pending=0;uint32_t completed=0,presented=0,frames=0;
#ifdef UNIXNU_OS_IOS16
    memcpy(&current,bytes+4872,8);memcpy(&pending,bytes+4880,8);
    memcpy(&completed,bytes+5220,4);memcpy(&presented,bytes+5224,4);memcpy(&frames,bytes+252,4);
#else
    memcpy(&current,bytes+5472,8);memcpy(&pending,bytes+5480,8);
    memcpy(&completed,bytes+5820,4);memcpy(&presented,bytes+5824,4);memcpy(&frames,bytes+252,4);
#endif
    native_legacy_retired_current=current;native_legacy_retired_pending=pending;
    native_legacy_retired_generation=completed;native_legacy_presented_generation=presented;native_legacy_retired_frames=frames;
    native_legacy_retirement_calls=native_legacy_retirement_calls+1;
}
// The display object's properties as they are now (the registration copy above predates setDisplayRefreshProperties and the rest): for the
// UFS log. Returns the bytes written (NUL-terminated).
extern "C" unsigned native_legacy_properties_now(char *out,unsigned cap) {
    if(!out || !cap)return 0;
    out[0]=0;
    IOService *display=reinterpret_cast<IOService *>(native_legacy_object);
    if(!display)return 0;
    OSSerialize *xml=OSSerialize::withCapacity(8192);
    unsigned size=0;
    if(xml && display->serializeProperties(xml)) {
        size=xml->getLength();if(size>=cap)size=cap-1;
        memcpy(out,xml->text(),size);out[size]=0;
    }
    OSSafeReleaseNULL(xml);
    return size;
}
void native_legacy_registration_observed(IOService *display) {
    native_legacy_registration_calls=native_legacy_registration_calls+1;
    OSSerialize *xml=OSSerialize::withCapacity(2048);
    if(xml && display->serializeProperties(xml)) {
        unsigned size=xml->getLength();if(size>=sizeof(native_legacy_properties))size=sizeof(native_legacy_properties)-1;
        memcpy(native_legacy_properties,xml->text(),size);native_legacy_properties[size]=0;native_legacy_properties_length=size;
    }
    OSSafeReleaseNULL(xml);
}
static uint32_t stepOpenLogged=0,stepRcLogged=0;
void native_legacy_client_enter(task_t task,uint32_t type) {
    native_legacy_client_calls=native_legacy_client_calls+1;native_legacy_client_task=(uintptr_t)task;
    native_legacy_client_type=type;native_legacy_client_pid=task?proc_pid((proc_t)get_bsdtask_info(task)):0;
    if(&cheeseburger_bootlog_step && native_legacy_client_pid) {
        char pname[24]={};proc_name(native_legacy_client_pid,pname,sizeof pname);
        if(strcmp(pname,"IOMFB_FDR_Loader") && strcmp(pname,"IOMFB_bics_daemon") && strncmp(pname,"MobileGestalt",13)) {
            if(__atomic_fetch_add(&stepOpenLogged,1,__ATOMIC_RELAXED)<4) {
                char tag[48];snprintf(tag,sizeof tag,"fb_op_%.12s_p%d_t%u",pname,native_legacy_client_pid,type);
                cheeseburger_bootlog_step(tag);
            }
        }
    }
}
// Every framebuffer user client seen (object, pid), with what it does: the original client's vtable is copied and two entries (externalMethod, slot 168,
// and registerNotificationPort(port,type,refCon), slot 175) are pointed at wrappers that count and forward to the original function. The original code
// is not touched; only this object's vptr names the copy. XNU's ARM64 vptr points at slot 0 (the original code dispatches with ldr x8,[vptr,#slot*8]).
enum {kSeenClients=16,kSelectors=96,kRegEvents=8,kVtableSlots=256};
// Bounded event ring for the selectors that decide whether the render server
// ever configures the display. Read-only: wrappers never change a return value.
// The ring records ticks, pid, client generation, selector, up to four scalar
// inputs and outputs (bounded copies), and the original return.
enum {kEventSlots=32,kEventWords=4};
struct FbEvent {uint64_t ticks;int32_t pid;uint16_t gen;uint8_t sel,inN,outN,valid,pad;uint64_t in[kEventWords],out[kEventWords];int32_t rc;uint32_t pad2;};
static FbEvent fbEvents[kEventSlots];
static volatile uint32_t fbEventNext,fbEventDropped;
static unsigned fbGeneration;
static bool fbEventWanted(uint32_t selector){return selector==4||selector==5||selector==6||selector==8||selector==15||selector==50;}
struct ClientStat {
    uintptr_t object;int pid;unsigned gen;uint32_t calls,fails;uint32_t selector_calls[kSelectors],selector_fails[kSelectors],selector_status[kSelectors];
    unsigned regs;struct {uint32_t type;uint64_t port;uint32_t ref,status;} reg[kRegEvents];
    uint64_t sel6_first[3],sel6_last[3];uint32_t sel6_distinct;uint64_t sel6_seen[8][3];uint32_t sel6_calls[8],sel6_fails[8],sel6_status[8];
    uint32_t seq_count;struct {uint32_t a,b,c,status,done,presented;} seq[24];
    char name[24];uint32_t entries,exits,active,last_enter,last_leave,last_rc;
    uintptr_t original_external,original_register;
    uintptr_t *vtable_copy;
};
static ClientStat seenClients[kSeenClients];
static unsigned seenClientCount;
static volatile uint32_t seenClientsLock;
static inline void lockSeen(void) {
    while(__atomic_exchange_n(&seenClientsLock,1u,__ATOMIC_ACQUIRE)){}
}
static inline void unlockSeen(void) {
    __atomic_store_n(&seenClientsLock,0u,__ATOMIC_RELEASE);
}
typedef IOReturn (*ExternalFn)(IOUserClient *,uint32_t,IOExternalMethodArguments *,IOExternalMethodDispatch *,OSObject *,void *);
typedef IOReturn (*RegisterFn)(IOUserClient *,mach_port_t,UInt32,UInt32);
static ClientStat *statFor(IOUserClient *client) {
    ClientStat *found=nullptr;
    lockSeen();
    for(unsigned i=0;i<seenClientCount;++i) {
        if(seenClients[i].object==(uintptr_t)client){found=&seenClients[i];break;}
    }
    unlockSeen();
    return found;
}
static uint64_t fbTicks(void){uint64_t v;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(v));return v;}
static void fbRecord(int pid,unsigned gen,uint32_t selector,const IOExternalMethodArguments *args,IOReturn status){
    if(!fbEventWanted(selector))return;
    uint32_t slot=__atomic_fetch_add(&fbEventNext,1,__ATOMIC_RELAXED);
    if(slot>=kEventSlots){__atomic_add_fetch(&fbEventDropped,1,__ATOMIC_RELAXED);return;}
    FbEvent &e=fbEvents[slot];
    e.ticks=fbTicks();e.pid=pid;e.gen=(uint16_t)gen;e.sel=(uint8_t)selector;e.rc=(int32_t)status;e.pad=0;e.pad2=0;
    e.inN=e.outN=0;
    for(unsigned i=0;i<kEventWords;++i){e.in[i]=e.out[i]=0;}
    if(args){
        if(args->scalarInput && args->scalarInputCount){unsigned n=args->scalarInputCount;if(n>kEventWords)n=kEventWords;e.inN=(uint8_t)n;for(unsigned i=0;i<n;++i)e.in[i]=args->scalarInput[i];}
        if(args->scalarOutput && args->scalarOutputCount){unsigned n=args->scalarOutputCount;if(n>kEventWords)n=kEventWords;e.outN=(uint8_t)n;for(unsigned i=0;i<n;++i)e.out[i]=args->scalarOutput[i];}
    }
    __atomic_store_n(&e.valid,1,__ATOMIC_RELEASE);
}
static IOReturn wrappedExternal(IOUserClient *client,uint32_t selector,IOExternalMethodArguments *args,IOExternalMethodDispatch *dispatch,OSObject *target,void *ref) {
    ClientStat *stat=statFor(client);
    uintptr_t origExt=0;
    int pid=0;unsigned gen=0;char pname[24]={};
    if(stat){
        __atomic_add_fetch(&stat->entries,1,__ATOMIC_RELAXED);
        __atomic_add_fetch(&stat->active,1,__ATOMIC_RELAXED);
        stat->last_enter=selector;
        origExt=__atomic_load_n(&stat->original_external,__ATOMIC_ACQUIRE);
        pid=stat->pid;gen=stat->gen;memcpy(pname,stat->name,sizeof pname);
    }
    static uint32_t stepExtLogged=0,stepSwapSelLogged=0;
    if(&cheeseburger_bootlog_step && stat && strncmp(pname,"MobileGestalt",13) && __atomic_fetch_add(&stepExtLogged,1,__ATOMIC_RELAXED)<2) {
        char tag[48];snprintf(tag,sizeof tag,"fb_ex_p%d_s%u",pid,selector);
        cheeseburger_bootlog_step(tag);
    }
    if(&cheeseburger_bootlog_step && (selector==4||selector==5||selector==6) && !__atomic_exchange_n(&stepSwapSelLogged,1,__ATOMIC_ACQ_REL)) {
        char tag[48];snprintf(tag,sizeof tag,"fb_swsel_%u",selector);
        cheeseburger_bootlog_step(tag);
    }
    IOReturn status=origExt?reinterpret_cast<ExternalFn>(origExt)(client,selector,args,dispatch,target,ref):kIOReturnNotAttached;
    if(stat)fbRecord(pid,gen,selector,args,status);
    if(stat) {
        stat->last_leave=selector;stat->last_rc=(uint32_t)status;
        __atomic_add_fetch(&stat->exits,1,__ATOMIC_RELAXED);
        __atomic_sub_fetch(&stat->active,1,__ATOMIC_RELAXED);
        if(selector==6 && args && args->scalarInput && args->scalarInputCount>=3) {
            const uint64_t *in=args->scalarInput;
            if(!stat->sel6_distinct && !stat->sel6_first[0] && !stat->sel6_first[1])memcpy(stat->sel6_first,in,sizeof stat->sel6_first);
            memcpy(stat->sel6_last,in,sizeof stat->sel6_last);
            int at=-1;
            for(unsigned k=0;k<stat->sel6_distinct && k<8;++k)if(!memcmp(stat->sel6_seen[k],in,24))at=(int)k;
            if(at<0 && stat->sel6_distinct<8){at=(int)stat->sel6_distinct++;memcpy(stat->sel6_seen[at],in,24);}
            if(stat->seq_count<24){
                auto &e=stat->seq[stat->seq_count++];e.a=(uint32_t)in[0];e.b=(uint32_t)in[1];e.c=(uint32_t)in[2];e.status=(uint32_t)status;
                const unsigned char *object=reinterpret_cast<const unsigned char *>(native_legacy_object);
                e.done=e.presented=0;
#ifdef UNIXNU_OS_IOS16
                if(object){memcpy(&e.done,object+5220,4);memcpy(&e.presented,object+5224,4);}
#else
                if(object){memcpy(&e.done,object+5820,4);memcpy(&e.presented,object+5824,4);}
#endif
            }
            if(at>=0){++stat->sel6_calls[at];if(status)++stat->sel6_fails[at];stat->sel6_status[at]=(uint32_t)status;}
        }
        ++stat->calls;if(status)++stat->fails;
        if(selector<kSelectors){++stat->selector_calls[selector];if(status)++stat->selector_fails[selector];stat->selector_status[selector]=(uint32_t)status;}
    }
    return status;
}
static IOReturn wrappedRegister(IOUserClient *client,mach_port_t port,UInt32 type,UInt32 refCon) {
    ClientStat *stat=statFor(client);
    uintptr_t origReg=stat?__atomic_load_n(&stat->original_register,__ATOMIC_ACQUIRE):0;
    IOReturn status=origReg?reinterpret_cast<RegisterFn>(origReg)(client,port,type,refCon):kIOReturnNotAttached;
    if(stat && stat->regs<kRegEvents){auto &e=stat->reg[stat->regs++];e.type=type;e.port=(uint64_t)(uintptr_t)port;e.ref=refCon;e.status=(uint32_t)status;}
    return status;
}
static void interpose(IOUserClient *client,int pid) {
    unsigned enable=1;
    PE_parse_boot_argn("cb-fb-interpose",&enable,sizeof(enable));
    if(!enable || !client)return;
    uintptr_t *vtable=*reinterpret_cast<uintptr_t **>(client);
    if(!vtable)return;
    lockSeen();
    ClientStat *slot=nullptr;
    for(unsigned i=0;i<seenClientCount;++i) {
        if(seenClients[i].object==(uintptr_t)client){slot=&seenClients[i];break;}
    }
    if(slot) {
        uintptr_t *copy=slot->vtable_copy;
        if(copy && vtable==copy) {
            slot->pid=pid;slot->gen=++fbGeneration;proc_name(pid,slot->name,sizeof slot->name);
            unlockSeen();return;
        }
        uintptr_t origExt=vtable[168],origReg=vtable[175];
        if(origExt==(uintptr_t)&wrappedExternal || origReg==(uintptr_t)&wrappedRegister) {
            unlockSeen();return;
        }
        if(!copy) {
            unlockSeen();
            copy=static_cast<uintptr_t *>(IOMalloc(kVtableSlots*sizeof(uintptr_t)));
            if(!copy)return;
            lockSeen();
            slot->vtable_copy=copy;
        }
        memcpy(copy,vtable,kVtableSlots*sizeof(uintptr_t));
        uintptr_t savedExt=slot->original_external,savedReg=slot->original_register;
        memset(slot,0,sizeof(*slot));
        slot->vtable_copy=copy;
        slot->object=(uintptr_t)client;slot->pid=pid;slot->gen=++fbGeneration;
        proc_name(pid,slot->name,sizeof slot->name);
        slot->original_external=origExt?origExt:savedExt;
        slot->original_register=origReg?origReg:savedReg;
        copy[168]=(uintptr_t)&wrappedExternal;
        copy[175]=(uintptr_t)&wrappedRegister;
        __atomic_store_n(reinterpret_cast<uintptr_t **>(client),copy,__ATOMIC_RELEASE);
        unlockSeen();
        return;
    }
    if(seenClientCount>=kSeenClients){unlockSeen();return;}
    uintptr_t origExt=vtable[168],origReg=vtable[175];
    if(origExt==(uintptr_t)&wrappedExternal || origReg==(uintptr_t)&wrappedRegister){unlockSeen();return;}
    unlockSeen();
    uintptr_t *copy=static_cast<uintptr_t *>(IOMalloc(kVtableSlots*sizeof(uintptr_t)));
    if(!copy)return;
    memcpy(copy,vtable,kVtableSlots*sizeof(uintptr_t));
    copy[168]=(uintptr_t)&wrappedExternal;
    copy[175]=(uintptr_t)&wrappedRegister;
    lockSeen();
    for(unsigned i=0;i<seenClientCount;++i) {
        if(seenClients[i].object==(uintptr_t)client){unlockSeen();IOFree(copy,kVtableSlots*sizeof(uintptr_t));return;}
    }
    if(seenClientCount>=kSeenClients){unlockSeen();IOFree(copy,kVtableSlots*sizeof(uintptr_t));return;}
    unsigned idx=seenClientCount;
    ClientStat &stat=seenClients[idx];
    memset(&stat,0,sizeof stat);
    stat.object=(uintptr_t)client;stat.pid=pid;stat.gen=++fbGeneration;
    proc_name(pid,stat.name,sizeof stat.name);
    stat.original_external=origExt;stat.original_register=origReg;
    stat.vtable_copy=copy;
    __atomic_store_n(&seenClientCount,idx+1,__ATOMIC_RELEASE);
    __atomic_store_n(reinterpret_cast<uintptr_t **>(client),copy,__ATOMIC_RELEASE);
    unlockSeen();
}
// The display object's state words the original wait selector tests (offsets 5832..5864, as dwords), for the log.
extern "C" unsigned native_legacy_state_words(char *out,unsigned cap) {
    out[0]=0;
    const unsigned char *object=reinterpret_cast<const unsigned char *>(native_legacy_object);
    if(!object)return 0;
#ifdef UNIXNU_OS_IOS16
    unsigned at=snprintf(out,cap,"d+5208:");
    for(unsigned o=5208;o<5272 && at+16<cap;o+=4){uint32_t v;memcpy(&v,object+o,4);at+=snprintf(out+at,cap-at," %x",v);}
#else
    unsigned at=snprintf(out,cap,"d+5808:");
    for(unsigned o=5808;o<5872 && at+16<cap;o+=4){uint32_t v;memcpy(&v,object+o,4);at+=snprintf(out+at,cap-at," %x",v);}
#endif
    return at;
}
// One row per recorded framebuffer selector event, oldest first. The tick column
// is cntpct_el0 divided by cntfrq_el0, so it shares the persistent log's clock.
extern "C" unsigned native_legacy_event_rows(char *out,unsigned cap) {
    if(!out||!cap)return 0;
    unsigned at=0;out[0]=0;
    uint64_t f=0;__asm__ volatile("mrs %0, cntfrq_el0":"=r"(f));if(!f)f=19200000;
    uint32_t next=__atomic_load_n(&fbEventNext,__ATOMIC_ACQUIRE);
    if(next>kEventSlots)next=kEventSlots;
    for(uint32_t i=0;i<next && at+120<cap;++i){
        if(!__atomic_load_n(&fbEvents[i].valid,__ATOMIC_ACQUIRE))continue;
        FbEvent &e=fbEvents[i];
        at+=snprintf(out+at,cap-at,"E%02u t=%llu.%02llu p%d g%u s%u",i,
            (unsigned long long)(e.ticks/f),(unsigned long long)((e.ticks%f)*100/f),
            (int)e.pid,(unsigned)e.gen,(unsigned)e.sel);
        if(e.inN){at+=snprintf(out+at,cap-at," in%u=",(unsigned)e.inN);for(unsigned k=0;k<e.inN && at+20<cap;++k)at+=snprintf(out+at,cap-at,"%s%llx",k?"/":"",(unsigned long long)e.in[k]);}
        if(e.outN){at+=snprintf(out+at,cap-at," out%u=",(unsigned)e.outN);for(unsigned k=0;k<e.outN && at+20<cap;++k)at+=snprintf(out+at,cap-at,"%s%llx",k?"/":"",(unsigned long long)e.out[k]);}
        at+=snprintf(out+at,cap-at," rc=%x\n",(unsigned)e.rc);
    }
    at+=snprintf(out+at,cap-at,"E dropped=%u limit=%u\n",(unsigned)__atomic_load_n(&fbEventDropped,__ATOMIC_RELAXED),(unsigned)kEventSlots);
    return at;
}
extern "C" unsigned native_legacy_clients_dump(char *out,unsigned cap) {
    unsigned at=0;out[0]=0;
    for(unsigned c=0;c<seenClientCount && at+120<cap;++c) {
        const ClientStat &s=seenClients[c];
        at+=snprintf(out+at,cap-at,"C%u pid=%d calls=%u fails=%u regs=%u",c,s.pid,s.calls,s.fails,s.regs);
        for(unsigned r=0;r<s.regs && r<kRegEvents && at+60<cap;++r)
            at+=snprintf(out+at,cap-at," reg(t%u,p%llx,r%x)=%x",s.reg[r].type,(unsigned long long)s.reg[r].port,s.reg[r].ref,s.reg[r].status);
        at+=snprintf(out+at,cap-at,"\n");
        for(unsigned k=0;k<s.sel6_distinct && k<8 && at+100<cap;++k)
            at+=snprintf(out+at,cap-at,"  sel6 args %llx %llx %llx: %u calls %u fails last %x\n",(unsigned long long)s.sel6_seen[k][0],(unsigned long long)s.sel6_seen[k][1],(unsigned long long)s.sel6_seen[k][2],s.sel6_calls[k],s.sel6_fails[k],s.sel6_status[k]);
        for(unsigned k=0;k<s.seq_count && at+90<cap;++k)
            at+=snprintf(out+at,cap-at,"  s6#%u %x %x %x -> %x [5820]=%x [5824]=%x\n",k,s.seq[k].a,s.seq[k].b,s.seq[k].c,s.seq[k].status,s.seq[k].done,s.seq[k].presented);
        unsigned n=0;
        for(unsigned sel=0;sel<kSelectors && at+40<cap;++sel) {
            if(!s.selector_calls[sel])continue;
            if(!n)at+=snprintf(out+at,cap-at,"  sel");
            at+=snprintf(out+at,cap-at," %u:%u/%u/%x",sel,s.selector_calls[sel],s.selector_fails[sel],s.selector_status[sel]);
            if(++n%6==0)at+=snprintf(out+at,cap-at,"\n  sel");
        }
        if(n)at+=snprintf(out+at,cap-at,"\n");
    }
    return at;
}
void native_legacy_client_observed(IOReturn status,IOUserClient *client) {
    int pid=proc_selfpid();
    if(client && !status)interpose(client,pid);
    native_legacy_client_status=status;native_legacy_client_object=(uintptr_t)client;
    if(client)strlcpy(native_legacy_client_class,client->getMetaClass()->getClassName(),sizeof(native_legacy_client_class));
    if(&cheeseburger_bootlog_step && pid) {
        char pname[24]={};proc_name(pid,pname,sizeof pname);
        if(strcmp(pname,"IOMFB_FDR_Loader") && strcmp(pname,"IOMFB_bics_daemon") && strncmp(pname,"MobileGestalt",13)) {
            if(__atomic_fetch_add(&stepRcLogged,1,__ATOMIC_RELAXED)<4) {
                char tag[48];snprintf(tag,sizeof tag,"fb_rc_p%d_%x",pid,(unsigned)status);
                cheeseburger_bootlog_step(tag);
            }
        }
    }
    native_legacy_client_checkpoint();
}
__attribute__((noinline)) bool native_legacy_gop_mapping_observed(IOService *object,IOMemoryMap *mapping,uint32_t width,uint32_t height) {
    if((uintptr_t)object!=native_legacy_object)panic("NativeLegacyDisplay: wrong mapping owner");
    native_legacy_gop_map=(uintptr_t)mapping;native_legacy_gop_virtual=mapping->getVirtualAddress();
    native_legacy_gop_physical=mapping->getPhysicalAddress();native_legacy_gop_bytes=mapping->getLength();
    native_legacy_gop_width=width;native_legacy_gop_height=height;
    if(boot_progress_pulse_anchor && !diagnosticAnchorMapping) {
        PE_Video anchorVideo={};
        if(!PE_current_console(&anchorVideo) && anchorVideo.v_depth==32 &&
           anchorVideo.v_rowBytes<=65536 &&
           anchorVideo.v_width==width && anchorVideo.v_height==height &&
           anchorVideo.v_baseAddr==mapping->getPhysicalAddress() && !anchorVideo.v_rotate) {
            mapping->retain();
            if(boot_progress_pulse_anchor(mapping->getVirtualAddress(),mapping->getLength(),width,height,
                (unsigned)anchorVideo.v_rowBytes))diagnosticAnchorMapping=mapping;
            else mapping->release();
        }
    }
    native_legacy_gop_mapping_checkpoint();
    unsigned enabled=0;PE_parse_boot_argn("offline-legacy-unit-scale",&enabled,sizeof(enabled));
    if(!enabled)return true;
    native_legacy_unit_scale_calls=native_legacy_unit_scale_calls+1;native_legacy_unit_scale_status=1;
    unsigned phase=0;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
    PE_Video video={};
    // The value is the UI scale: logical points = actual scanout pixels / scale (1..3). It changes
    // only the published display-scale; the scanout copy still moves one actual pixel per pixel.
    if(enabled<1 || enabled>3 || phase!=4 || unitScaleChosen || PE_current_console(&video) ||
       video.v_width!=width || video.v_height!=height || video.v_rotate ||
       mapping->getPhysicalAddress()!=video.v_baseAddr)return false;
    // Explicit offline UI policy: `enabled` actual GOP scanout pixels per logical
    // point in each direction (1 = native pixels). This is not physical pixel density,
    // panel timing, an Apple device identity or a synthesized mode list.
    unitScaleChosen=IORegistryEntry::fromPath("/chosen",gIODTPlane);
    if(!unitScaleChosen || !publishOrMatchWord(unitScaleChosen,"display-scale",enabled,unitScaleAdded) ||
       !publishOrMatchWord(unitScaleChosen,"display-rotation",video.v_rotate,unitRotationAdded)) {
        finishUnitScalePolicy(false);return false;
    }
    OSData *scale=OSDynamicCast(OSData,unitScaleChosen->getProperty("display-scale"));
    OSData *rotation=OSDynamicCast(OSData,unitScaleChosen->getProperty("display-rotation"));
    uint32_t actualScale=0,actualRotation=0;
    if(!scale || !rotation || scale->getLength()!=4 || rotation->getLength()!=4) {
        finishUnitScalePolicy(false);return false;
    }
    memcpy(&actualScale,scale->getBytesNoCopy(),4);memcpy(&actualRotation,rotation->getBytesNoCopy(),4);
    native_legacy_chosen_scale=actualScale;native_legacy_chosen_rotation=actualRotation;
    native_legacy_unit_scale_status=actualScale==enabled && actualRotation==video.v_rotate?0:2;
    if(native_legacy_unit_scale_status){finishUnitScalePolicy(false);return false;}
    return true;
}
__attribute__((noreturn,noinline)) void native_legacy_backend_guard(unsigned slot,void *object,void *caller) {
    native_legacy_guard_slot=slot;native_legacy_guard_object=(uintptr_t)object;native_legacy_guard_caller=(uintptr_t)caller;
    if(&cheeseburger_bootlog_step) {
        char tag[64];snprintf(tag,sizeof tag,"fb_leaf_%u_%llx",slot,(unsigned long long)((uintptr_t)caller - vm_kernel_slide));
        cheeseburger_bootlog_step(tag);
    }
    panic("NativeLegacyDisplay: leaf=%u caller=%llx stage=%u PM=%u swap=%u/%u copy=%08x bytes=%llu retire=%u handoff=%u/%u",
      slot,(uint64_t)(uintptr_t)caller,native_legacy_stage,native_legacy_pm_stage,
      native_legacy_swap_validation_result,native_legacy_swap_validation_reason,
      (unsigned)native_legacy_transfer_status,native_legacy_transfer_bytes,native_legacy_retirement_calls,
      native_legacy_prepare_reason,native_legacy_prepare_attempts);
}
void native_legacy_display_probe(void);
void native_legacy_display_probe(void) {
    // The registration path and optional original-userclient inspection both
    // reach this boot-thread entry. Run class constructors only once; a second
    // postModLoad would attempt to register the same metaclasses again.
    if(native_legacy_stage)return;
    // R10 bsd_autoconf invokes this before the original display family is loaded.
    // Restore its OSKext lifecycle prerequisite before registering subclasses.
    native_legacy_stage=1;
    kern_return_t familyStatus=OSKextLoadKextWithIdentifier("com.apple.iokit.IOMobileGraphicsFamily");
    if(familyStatus){native_legacy_meta_status=familyStatus;native_legacy_display_checkpoint();return;}
    void *handle=OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if(!handle){native_legacy_display_checkpoint();return;}
    native_legacy_display_static_init();native_gop_presenter_static_init();native_legacy_meta_status=OSMetaClass::postModLoad(handle);
    if(native_legacy_meta_status){native_legacy_display_checkpoint();return;}
    PE_Video video={};native_legacy_stage=2;
    if(PE_current_console(&video) || !video.v_baseAddr || !video.v_width || !video.v_height || video.v_depth!=32
        || video.v_rotate || video.v_width>16384 || video.v_height>16384 || video.v_rowBytes<video.v_width*4
        || video.v_rowBytes>UINT64_MAX/video.v_height){native_legacy_display_checkpoint();return;}
    IOService *display=native_legacy_display_allocate();native_legacy_object=(uintptr_t)display;
    if(!display){native_legacy_display_checkpoint();return;}
    native_legacy_object_size=display->getMetaClass()->getClassSize();
    native_legacy_parent_match=(display->metaCast("IOMobileFramebufferLegacy") && display->metaCast("IOMobileFramebuffer") && display->metaCast("IOService"));
    native_legacy_stage=3;native_legacy_init_result=display->init();
    unsigned phase=1;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
    if(native_legacy_init_result && (phase==2 || phase==3 || phase==4)) {
        // IOSurface matches the real IOBSD resource, published by bsd_autoconf.
        // Retain this actual object until that normal lifecycle boundary.
        pendingLegacyDisplay=display;return;
    }
    native_legacy_stage=7;display->release();native_legacy_released=1;native_legacy_stage=8;
    native_legacy_display_checkpoint();
}
void native_legacy_display_late_probe(void);
extern void native_hid_input_probe(void);
extern void native_keystore_probe(void);
extern void native_touch_probe(void);
extern void sheng_cpufreq_probe(void);
extern void sheng_gpu_power_probe(void);
extern void sheng_wifi_probe(void);
extern void sheng_buttons_probe(void);
extern void sheng_backlight_probe(void);
extern "C" void cheeseburger_buttons_probe(void);
extern "C" void cheeseburger_touch_probe(void);
extern "C" void cheeseburger_usb_probe(void) __attribute__((weak_import));
extern "C" void cheeseburger_wifi_probe(void) __attribute__((weak_import));
extern "C" void cheeseburger_disp_probe(void);
extern "C" void cheeseburger_gpu_probe(void);
extern "C" void cheeseburger_cpufreq_probe(void);
extern "C" void cheeseburger_auto_reset_start(void);
void native_legacy_display_late_probe(void) {
    // Mature startup order aligned with upstream sheng-unixnu:
    //   Phase 1: Security (AKS/KeyStore) + CPUFreq + AutoReset (boosts all later init)
    //   Phase 2: GPU (publish AGXAccelerator / SMMU / CP before backboardd & peripherals)
    //   Phase 3: Input & async connectivity peripherals (weak-import optional modules)
    //   Phase 4: Buttons / Display scanout / HID / IOSurface & NativeLegacyDisplay
    native_keystore_probe();
    cheeseburger_cpufreq_probe();
    cheeseburger_auto_reset_start();
    cheeseburger_gpu_probe();
    cheeseburger_touch_probe();
    if (&cheeseburger_wifi_probe) cheeseburger_wifi_probe();
    if (&cheeseburger_usb_probe) cheeseburger_usb_probe();
    cheeseburger_buttons_probe();
    cheeseburger_disp_probe();
    native_hid_input_probe();
    /* Unselected board peripheral; no MSM8998 provider qualified. */
    /* Unselected board peripheral; no MSM8998 provider qualified. */
    /* Unselected board peripheral; no MSM8998 provider qualified. */
    /* Unselected board peripheral; no MSM8998 provider qualified. */
    /* Unselected board peripheral; no MSM8998 provider qualified. */
    /* Unselected board peripheral; no MSM8998 provider qualified. */
    /* Unselected board peripheral; no MSM8998 provider qualified. */
    IOService *display=pendingLegacyDisplay;if(!display)return;pendingLegacyDisplay=nullptr;
    native_legacy_surface_status=OSKextLoadKextWithIdentifier("com.apple.iokit.IOSurface");
    OSDictionary *matching=IOService::nameMatching("IOCoreSurfaceRoot");
    IOService *surface=matching?IOService::waitForMatchingService(matching,5000000000ULL):nullptr;
    native_legacy_surface_found=surface!=nullptr;OSSafeReleaseNULL(surface);OSSafeReleaseNULL(matching);
    PE_Video video={};
    if(!native_legacy_surface_status && native_legacy_surface_found && !PE_current_console(&video)
        && video.v_baseAddr && video.v_width && video.v_height && video.v_depth==32
        && !video.v_rotate && video.v_width<=16384 && video.v_height<=16384
        && video.v_rowBytes>=video.v_width*4 && video.v_rowBytes<=UINT64_MAX/video.v_height) {
        native_legacy_video_base=video.v_baseAddr;native_legacy_video_bytes=video.v_rowBytes*video.v_height;
        // A real firmware framebuffer resource, with addresses and extent
        // obtained from the actual GOP handoff. It has no invented compatible,
        // display list, panel timing, GPU/fence completion or vendor registers.
        native_legacy_stage=4;IOPlatformDevice *nub=new IOPlatformDevice;
        native_legacy_nub=(uintptr_t)nub;bool nubAttached=false,nubStarted=false,attached=false,started=false;
        IORegistryEntry *displayTreeParent=nullptr;bool dtAttached=false;
        IOService *parent=IOService::getResourceService();
        IODeviceMemory *memory=IODeviceMemory::withRange(video.v_baseAddr,video.v_rowBytes*video.v_height);
        OSArray *ranges=OSArray::withCapacity(1);
        if(nub && memory && ranges && parent && nub->init()) {
            ranges->setObject(memory);nub->setDeviceMemory(ranges);nub->setName("NativeGOPFramebuffer");
            nubAttached=nub->attach(parent);if(nubAttached)nubStarted=nub->start(parent);
            if(nubStarted) {
                unsigned phase=0;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
                if(phase==4) {
                    // This is the actually implemented GOP display subsystem,
                    // attached to its real IOPlatformDevice memory resource.
                    // No Apple/vendor compatible or panel timing is supplied.
                    displayTreeParent=IORegistryEntry::fromPath("/arm-io",gIODTPlane);
                    const char type[]="display-subsystem";OSData *data=OSData::withBytes(type,sizeof(type));
                    if(displayTreeParent && data && nub->setProperty("device_type",data)) {
                        nub->setName("gop-display",gIODTPlane);dtAttached=nub->attachToParent(displayTreeParent,gIODTPlane);
#ifdef UNIXNU_OS_IOS16
                        // Publish dot-pitch (OnePlus 5 5.5" 1080x1920 = 401 ppi) and canvas dimensions
                        // so IOMobileFramebufferUserClient sel 28 (GetDotPitch) and IOMobileFramebuffer.framework
                        // succeed on iOS 16.7.16 (20H392) without affecting iPadOS 17.
                        const uint32_t dotPitch=401,canvasW=(uint32_t)video.v_width,canvasH=(uint32_t)video.v_height;
                        if(OSData *d=OSData::withBytes(&dotPitch,sizeof(dotPitch))){nub->setProperty("dot-pitch",d);d->release();}
                        if(OSData *d=OSData::withBytes(&canvasW,sizeof(canvasW))){nub->setProperty("canvas-width",d);d->release();}
                        if(OSData *d=OSData::withBytes(&canvasH,sizeof(canvasH))){nub->setProperty("canvas-height",d);d->release();}
#endif
                    }
                    OSSafeReleaseNULL(data);native_legacy_dt_attached=dtAttached;
                }
                if(phase==3) {
                    IOService *presenter=native_gop_presenter_create();bool presenterAttached=false;
                    if(presenter && presenter->init() && (presenterAttached=presenter->attach(nub)) && presenter->start(nub)) {
                        // Explicit own transport service only. The incomplete
                        // original framebuffer backend is never published.
                        activeGOPPresenter=presenter;activeGOPNub=nub;nub=nullptr;nubAttached=false;nubStarted=false;
                    } else {if(presenterAttached)presenter->detach(nub);OSSafeReleaseNULL(presenter);}
                } else {
                    SInt32 score=0;native_legacy_probe_match=(phase!=4 || dtAttached) && display->probe(nub,&score)==display;
                    if(native_legacy_probe_match)attached=display->attach(nub);
                    if(attached){native_legacy_stage=5;started=display->start(nub);native_legacy_start_result=started;}
                    if(started && phase==4) {
                        activeLegacyDisplay=display;activeGOPNub=nub;native_legacy_stage=10;
                        {
                            unsigned gpu=0;PE_parse_boot_argn("sheng-fb-gpu",&gpu,sizeof gpu);
                            if(gpu==1) {
                                IOService *handoff=native_gop_presenter_create();
                                // Not a child of the display subsystem's node: the original display code enumerates that node's children (int-075/077:
                                // SpringBoard found no display and crashed with the presenter attached there, registered or not).
                                IOService *home=IOService::getResourceService();
                                bool handoffAttached=false;
                                if(handoff && home)native_gop_presenter_set_source(handoff,nub);
                                if(handoff && home && handoff->init() && (handoffAttached=handoff->attach(home)) && handoff->start(home))gpuHandoffPresenter=handoff;
                                else {if(handoffAttached)handoff->detach(home);OSSafeReleaseNULL(handoff);}
                            }
                        }
                        finishUnitScalePolicy(true);
                        OSSafeReleaseNULL(displayTreeParent);
                        native_legacy_display_checkpoint();return;
                    }
                }
            }
        }
        native_legacy_stage=6;finishUnitScalePolicy(false);
        if(started)display->stop(nub);if(attached)display->detach(nub);
        if(dtAttached)nub->detachFromParent(displayTreeParent,gIODTPlane);
        if(nubStarted)nub->stop(parent);if(nubAttached)nub->detach(parent);
        OSSafeReleaseNULL(ranges);OSSafeReleaseNULL(memory);OSSafeReleaseNULL(nub);
        OSSafeReleaseNULL(displayTreeParent);
    }
    native_legacy_stage=7;display->release();native_legacy_released=1;native_legacy_stage=8;
    native_legacy_display_checkpoint();
}
}

// Approximate live counts, not a stopped-client snapshot. No original return is changed.
extern "C" void p21_client_rows(char rows[6][91]) {
    memset(rows,0,6*91);unsigned used=0;
    unsigned chosen=0;
    for(unsigned slot=0;slot<3;++slot){int best=-1;uint64_t score=0;
        for(unsigned c=0;c<seenClientCount && c<kSeenClients;++c){if(chosen&(1u<<c))continue;const ClientStat &v=seenClients[c];
            uint64_t rank=1+v.entries+(v.active?1000000000ull:0)+(!strcmp(v.name,"backboardd")?200000000ull:0)+(!strcmp(v.name,"SpringBoard")?100000000ull:0);
            if(rank>score){best=(int)c;score=rank;}}
        if(best<0)break;chosen|=1u<<best;const ClientStat &v=seenClients[best];
        snprintf(rows[used*2],91,"FB%d %.14s p%d in/out=%u/%u act=%u enter/leave=%u/%u rc=%x",best,v.name,v.pid,v.entries,v.exits,v.active,v.last_enter,v.last_leave,v.last_rc);
        snprintf(rows[used*2+1],91,"  sel4/5/6=%u/%u/%u notify72=%u err72=%x ports=%u",v.selector_calls[4],v.selector_calls[5],v.selector_calls[6],v.selector_calls[72],v.selector_status[72],v.regs);++used;
    }
    if(!used)strlcpy(rows[0],"FB: no completed/entered instrumented display calls yet",91);
}
extern "C" void p21_vsync_row(char *out,unsigned cap) {
    snprintf(out,cap,"VS hz=%u start=%llu arm=%llu sent=%llu idle=%llu late=%llu PM=%u",vsyncHz,vsyncEvents[4],vsyncEvents[0],vsyncEvents[1],vsyncEvents[2],vsyncEvents[3],native_legacy_pm_ordinal);
}
