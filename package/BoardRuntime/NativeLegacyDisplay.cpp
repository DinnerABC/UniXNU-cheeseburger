#include "NativeLegacyRequest.h"
// SPDX-License-Identifier: BSD-2-Clause-Patent
// Reuse the unchanged original generic framebuffer implementation. Unknown
// backend leaves stop; this class is not yet a published system display.
#include "OriginalLegacyFramebufferABI.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <kern/clock.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMpowerState.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
extern "C" __attribute__((noreturn)) void native_legacy_backend_guard(unsigned,void *,void *);
extern "C" void cheeseburger_bootlog_step(const char *) __attribute__((weak_import));
extern "C" void p8_fb_checkpoint_square(unsigned int, uint32_t) __attribute__((weak_import));
extern "C" void p8_fb_ui_takeover(void) __attribute__((weak_import));
extern "C" IOService *native_legacy_display_allocate(void);
extern "C" bool native_legacy_gop_mapping_observed(IOService *,IOMemoryMap *,uint32_t,uint32_t);
extern "C" void native_legacy_registration_observed(IOService *);
extern "C" void native_legacy_swap_stage(unsigned);
extern "C" void native_legacy_client_enter(task_t,uint32_t);
extern "C" void native_legacy_client_observed(IOReturn,IOUserClient *);
extern "C" void native_legacy_pm_observed(unsigned,IOReturn,unsigned long);
extern "C" IOMemoryDescriptor *native_legacy_surface_descriptor(OSObject *);
extern "C" int cheeseburger_gpu_paint_surface(IOMemoryDescriptor *,uint64_t,uint32_t,uint32_t,uint32_t);
extern "C" uint64_t native_legacy_surface_width(OSObject *),native_legacy_surface_height(OSObject *);
extern "C" uint64_t native_legacy_surface_stride(OSObject *),native_legacy_surface_allocation(OSObject *);
extern "C" uint32_t native_legacy_surface_format(OSObject *),native_legacy_surface_planes(OSObject *);
extern "C" void native_legacy_frame_observed(unsigned kind,uint64_t count,uint64_t minx,uint64_t miny,uint64_t maxx,uint64_t maxy);
extern "C" void native_legacy_frame_colors_observed(const uint32_t *colors,const uint64_t *counts,uint64_t other);
extern "C" void native_legacy_swap_validation_observed(bool,unsigned,const void *,const void *);
// The surface of a rejected swap, as the validator read it: width, height, format, planes, stride, allocation, descriptor length.
extern "C" void native_legacy_surface_rejected(uint64_t,uint64_t,uint32_t,uint32_t,uint64_t,uint64_t,uint64_t);
extern "C" bool native_legacy_prepare_scanout(void);
extern "C" void p21_scanout_complete_handoff(void);
extern "C" void native_legacy_transfer_observed(IOReturn,const void *,uint64_t);
extern "C" void native_legacy_copy_timing_observed(uint64_t ticks,uint64_t bytes);
extern "C" void native_legacy_retirement_observed(IOService *);
// Display-bank SMMU migration step (CheeseburgerDpuScanout.cpp): identity-map
// the firmware buffer through the MMSS SMMU's MDP context, then restore.
extern "C" int cheeseburger_dpu_smmu_identity(uint64_t,uint32_t);
extern "C" int cheeseburger_dpu_smmu_enable_persistent(uint64_t,uint32_t);
extern "C" bool cheeseburger_dpu_smmu_is_persistent(void);
extern "C" void cheeseburger_dpu_smmu_disable_persistent(void);
extern "C" void cheeseburger_dpu_smmu_diag(uint32_t *out);
extern "C" void cheeseburger_dpu_smmu_cache_stats(uint64_t *hits,uint64_t *misses);
extern "C" uint32_t cheeseburger_dpu_smmu_map_surface(IOMemoryDescriptor *,uint64_t,uint32_t *);
extern volatile uint32_t native_adreno_dpu[16];
extern "C" volatile uint64_t native_adreno_service_stats[20] __attribute__((weak_import));
// Scanout writes go through a cacheable mapping and are cleaned once per frame:
// the write-combining mapping costs about 0.9 s per 1080x1920 frame on this
// board because every 64-bit store is a separate uncached transaction.
extern "C" void flush_dcache(vm_offset_t,unsigned,boolean_t);
// GPU hand-off (boot-arg sheng-fb-gpu=1): the frame is offered to the privileged GPU client instead of being copied; the swap retires when the
// client reports the GPU copy done (native_legacy_gpu_complete). A refused offer or a failed copy uses the CPU copy below and is counted.
extern "C" bool native_legacy_gpu_offer(void *display,IOMemoryDescriptor *,uint64_t stride,uint32_t width,uint32_t height);
extern "C" void native_legacy_gpu_fallback_observed(int status);
// MDP5 direct scanout (zero-copy page flip). The firmware GOP scans one buffer
// through a VIG/RGB pipe into LM0; instead of copying the next IOSurface into
// that GOP buffer, point the same pipe at the surface and flush the CTL, as the
// Linux mdp5 commit sequence does. Register offsets are the msm8998 MDP5
// catalog: MDSS 0xc900000, MDP 0xc901000, CTL 0x1000+0x200*i, VIG 0x4000+0x2000*i,
// RGB 0x14000+0x2000*i, DMA 0x24000+0x2000*i; PIPE_SRC0_ADDR +0x14,
// PIPE_SRC_STRIDE_A +0x24, PIPE_CURRENT_SRC0_ADDR +0xa4, CTL_FLUSH +0x18,
// CTL_START +0x1c. Gated by cheeseburger-fb-flip=1; any mismatch falls back to
// the CPU copy, so a wrong pipe or a non-contiguous surface cannot black the
// panel by itself.
extern "C" { extern volatile uint64_t cb_disp[128] __attribute__((weak_import)); }
namespace flippath {
struct Win {IOMemoryMap *map=nullptr;volatile uint32_t *v=nullptr;};
static Win mdp;
static bool ready,found;
static int ctl=-1;
static uint32_t pipeOff,pipeBit,gopStride;
static uint32_t gopAddr,lastAddr,pinnedAddr;
static bool attach(){
 IODeviceMemory *m=IODeviceMemory::withRange(0xc900000,0x100000);
 mdp.map=m?m->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;OSSafeReleaseNULL(m);
 mdp.v=mdp.map?(volatile uint32_t*)mdp.map->getVirtualAddress():nullptr;
 return mdp.v;
}
static uint32_t rd(uint32_t off){uint32_t x=mdp.v[off/4];__asm__ volatile("dmb sy":::"memory");return x;}
static void wr(uint32_t off,uint32_t x){mdp.v[off/4]=x;__asm__ volatile("dsb sy":::"memory");}
static const uint32_t kPipes[8]={0x5000,0x7000,0x9000,0xb000,0x15000,0x17000,0x25000,0x27000};
static const uint32_t kBits[8]={0x1,0x2,0x4,0x8,0x10,0x20,0x800,0x1000};
// Find the pipe the firmware scans the GOP buffer with; remember its original
// stride so a failed flip can put the pipe back exactly where it was.
static bool prepare(uint32_t gop){
 if(!ready){ready=true;found=false;if(!attach())return false;
  for(unsigned i=0;i<8;++i){if(rd(kPipes[i]+0x14)==gop){pipeOff=kPipes[i];pipeBit=kBits[i];gopAddr=gop;
   gopStride=rd(pipeOff+0x24);lastAddr=gop;found=true;if(&cb_disp[0])cb_disp[123]|=0x10000u;break;}}
  if(!found)return false;}
 const uint32_t expect=lastAddr?lastAddr:gop;
 return found && gopAddr==gop && rd(pipeOff+0x14)==expect;
}
static void restore(uint32_t addr,uint32_t stride){
 wr(pipeOff+0x14,addr);wr(pipeOff+0x24,stride);
 if(ctl>=0){
  uint32_t b=0x2000+0x200u*unsigned(ctl);
  wr(b+0x18,pipeBit|0x40u);
  if(!(rd(0x71030)&0x80000000u)) wr(b+0x1c,1);
 }
 if(addr==gopAddr)lastAddr=gopAddr;
}
static void ensureGop(){
 if(found && lastAddr && lastAddr!=gopAddr && lastAddr!=pinnedAddr){restore(gopAddr,gopStride);}
}
static bool commit(uint32_t addr,uint32_t stride){
 uint32_t mask=pipeBit|0x40u;           // pipe + LM0
 const bool autoRef=(rd(0x71030)&0x80000000u)!=0;
 if(ctl<0){
  for(int c=0;c<5;++c){uint32_t b=0x2000+0x200u*unsigned(c);
   wr(pipeOff+0x14,addr);wr(pipeOff+0x24,stride);wr(b+0x18,mask);
   if(!autoRef) wr(b+0x1c,1);
   for(unsigned i=0;i<200;++i){if(rd(pipeOff+0xa4)==addr){ctl=c;return true;}IODelay(250);}
  }
  restore(gopAddr,gopStride);return false;
 }
 uint32_t b=0x2000+0x200u*unsigned(ctl);
 wr(pipeOff+0x14,addr);wr(pipeOff+0x24,stride);wr(b+0x18,mask);
 if(autoRef){
  // PP0_AUTOREFRESH latches pipe/LM updates automatically on the next frame boundary;
  // avoid stalling the compositor thread for up to a full 16.6 ms VSync period.
  return true;
 }
 wr(b+0x1c,1);
 for(unsigned i=0;i<200;++i){if(rd(pipeOff+0xa4)==addr)return true;IODelay(250);}
 restore(gopAddr,gopStride);return false;
}
// Same commit with the latch time in microseconds. The display-bank SMMU
// hand-off needs to know that the pipe actually fetched through the new
// translation, not only that the register write returned.
static bool commitTimed(uint32_t addr,uint32_t stride,uint32_t *latchUs){
 if(latchUs)*latchUs=0xffffffffu;
 uint32_t mask=pipeBit|0x40u;
 const bool autoRef=(rd(0x71030)&0x80000000u)!=0;
 if(ctl<0){
  for(int c=0;c<5;++c){uint32_t b=0x2000+0x200u*unsigned(c);
   wr(pipeOff+0x14,addr);wr(pipeOff+0x24,stride);wr(b+0x18,mask);
   if(!autoRef) wr(b+0x1c,1);
   for(unsigned i=0;i<2000;++i){if(rd(pipeOff+0xa4)==addr){ctl=c;if(latchUs)*latchUs=i*50;return true;}IODelay(50);}
  }
  restore(gopAddr,gopStride);return false;
 }
 uint32_t b=0x2000+0x200u*unsigned(ctl);
 wr(pipeOff+0x14,addr);wr(pipeOff+0x24,stride);wr(b+0x18,mask);
 if(!autoRef) wr(b+0x1c,1);
 for(unsigned i=0;i<2000;++i){if(rd(pipeOff+0xa4)==addr){if(latchUs)*latchUs=i*50;return true;}IODelay(50);}
 restore(gopAddr,gopStride);return false;
}
// Present a contiguous surface directly, or a scattered IOSurface through the
// persistent dpu-smmu=2 IOVA slot ring; false means "use the copy".
static bool present(IOMemoryDescriptor *memory,uint64_t stride,uint32_t width,uint32_t height,uint32_t gop){
 if(!memory||!stride||!width||!height)return false;
 if(!prepare(gop))return false;
 const uint64_t active=stride*(uint64_t)height;
 if(active>(uint64_t)memory->getLength()||stride>0xffffu)return false;
 static uint64_t cntFreq=0;
 if(!cntFreq){__asm__ volatile("mrs %0, cntfrq_el0":"=r"(cntFreq));if(!cntFreq)cntFreq=19200000ull;}
 uint64_t t0=0,t1=0,t2=0,t3=0;
 __asm__ volatile("mrs %0, cntpct_el0":"=r"(t0));
 IOByteCount len=0;IOPhysicalAddress pa=memory->getPhysicalSegment(0,&len,kIOMemoryMapperNone);
 uint32_t addr=0;
 bool viaSmmu=false;
 if(pa&&!(pa>>32)&&len>=active){
  addr=(uint32_t)pa;
 }else if(cheeseburger_dpu_smmu_is_persistent()){
  uint32_t slot=0;
  addr=cheeseburger_dpu_smmu_map_surface(memory,active,&slot);
  if(!addr)return false;
  viaSmmu=true;
 }else{
  return false;
 }
 __asm__ volatile("mrs %0, cntpct_el0":"=r"(t1));
 static uint32_t flipSeq=0;
 const uint32_t fno=++flipSeq;
 const uint64_t gpuSubs=(&native_adreno_service_stats[0])?native_adreno_service_stats[6]:0;
 // GPU frames already maintain DRAM coherency through GICACHE; only flush CPU-rendered early frames.
 const bool needFlush=!(viaSmmu && gpuSubs>0);
 const bool samplePx=(fno==8 || fno==24 || fno==48 || fno==96);
 if(needFlush || samplePx){
  if(IOMemoryMap *m=memory->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapCopybackCache)){
   if(m->getVirtualAddress()){
    if(samplePx){
     const uint32_t *px=reinterpret_cast<const uint32_t*>(m->getVirtualAddress());
     const uint64_t rowW=stride/4;
     const uint32_t p0=px[0];
     const uint32_t pu=px[(height/4)*rowW+(width/2)];
     const uint32_t pm=px[(height/2)*rowW+(width/2)];
     const uint32_t pl=px[(height*3/4)*rowW+(width/2)];
     IOLog("CB DISP px f=%u p0=%08x pu=%08x pm=%08x pl=%08x sub=%llu\n",fno,p0,pu,pm,pl,(unsigned long long)gpuSubs);
    }
    if(needFlush){
     const unsigned flushLen=(unsigned)(active<m->getLength()?active:m->getLength());
     flush_dcache((vm_offset_t)m->getVirtualAddress(),flushLen,FALSE);
     __asm__ volatile("dsb sy" ::: "memory");
    }
   }
   m->release();
  }
 }
 __asm__ volatile("mrs %0, cntpct_el0":"=r"(t2));
 if(!viaSmmu&&addr==lastAddr)return true;
 if(!commit(addr,(uint32_t)stride))return false;
 __asm__ volatile("mrs %0, cntpct_el0":"=r"(t3));
 if(fno<=4 || (fno%32)==0){
  uint64_t hits=0,misses=0;
  cheeseburger_dpu_smmu_cache_stats(&hits,&misses);
  const uint64_t mapUs=((t1-t0)*1000000ull)/cntFreq;
  const uint64_t flushUs=((t2-t1)*1000000ull)/cntFreq;
  const uint64_t comUs=((t3-t2)*1000000ull)/cntFreq;
  IOLog("CB DISP flip perf n=%u map=%llu flush=%llu commit=%llu hit=%llu miss=%llu sub=%llu\n",
      fno,(unsigned long long)mapUs,(unsigned long long)flushUs,(unsigned long long)comUs,
      (unsigned long long)hits,(unsigned long long)misses,(unsigned long long)gpuSubs);
 }
 lastAddr=addr;return true;
}
}
// Display-bank SMMU hand-off hook: re-commit the pipe that already scans the
// firmware buffer and report the latched address plus the latch time. The
// caller changes only the SMMU context, never the pipe address, so a failure
// leaves the same pixels on the panel.
extern "C" int native_legacy_mdp_flush_latch(uint32_t *addr,uint32_t *latchUs){
 if(!addr||!latchUs)return -1;
 PE_Video v={};
 if(PE_current_console(&v)||!v.v_baseAddr||(v.v_baseAddr>>32))return -2;
 if(!flippath::prepare(uint32_t(v.v_baseAddr)))return -3;
 const bool ok=flippath::commitTimed(uint32_t(v.v_baseAddr),flippath::gopStride,latchUs);
 *addr=flippath::rd(flippath::pipeOff+0xa4);
 return ok?0:-4;
}
// Kernel-only test hook for the GPU scanout handoff. The A5xx 2D/3D engines
// need a 64-byte destination pitch, while the firmware GOP here scans 1080
// pixels at 4320 bytes (not a multiple of 64). A GPU-rendered full frame with
// an aligned stride (1088x1920 at 4352) can still be scanned by the same MDP
// pipe, so this points the pipe at it for hold_ms and then puts the firmware
// buffer back. Any failure leaves the pipe untouched or restores it via the
// same validated commit/restore sequence the client path uses.
extern "C" int native_legacy_scanout_flip(uint64_t pa,uint32_t stride,uint32_t width,
    uint32_t height,uint32_t hold_ms,volatile uint64_t *out){
 if(out)for(unsigned i=0;i<4;++i)out[i]=0;
 PE_Video v={};
 if(PE_current_console(&v)||!v.v_baseAddr||(v.v_baseAddr>>32))return -1;
 if(!pa||(pa>>32)||!stride||!width||!height||stride<uint64_t(width)*4)return -2;
 if(!flippath::prepare(uint32_t(v.v_baseAddr)))return -3;
 if(out){out[0]=flippath::pipeOff;out[1]=flippath::gopAddr;out[2]=flippath::gopStride;
  out[3]=flippath::ctl>=0?uint32_t(flippath::ctl):0xffffffffu;}
 if(!flippath::commit(uint32_t(pa),stride))return -4;
 IOSleep(hold_ms?hold_ms:1);
 flippath::restore(flippath::gopAddr,flippath::gopStride);
 return 0;
}
extern "C" int native_legacy_flip_commit(uint64_t pa,uint32_t stride,uint32_t width,uint32_t height){
 PE_Video v={};
 if(PE_current_console(&v)||!v.v_baseAddr||(v.v_baseAddr>>32))return -1;
 if(!pa||(pa>>32)||!stride||!width||!height||stride<uint64_t(width)*4)return -2;
 if(!flippath::prepare(uint32_t(v.v_baseAddr)))return -3;
 if((uint32_t)pa==flippath::lastAddr){flippath::pinnedAddr=(uint32_t)pa;return 0;}
 if(!flippath::commit(uint32_t(pa),stride))return -4;
 flippath::lastAddr=(uint32_t)pa;
 flippath::pinnedAddr=(uint32_t)pa;
 return 0;
}
// Swaps retired when the GPU client took the frame (before its copy finished), and copies that then failed after such a retirement.
extern "C" {volatile uint64_t native_legacy_early_retires,native_legacy_early_failures;}
// Display refresh tick (boot-arg sheng-vsync=<Hz>, 0 or absent: off). The original family sends the compositor's vsync message (type 5)
// through native_legacy_vsync_notify, the unchanged original sender, but only a platform subclass calls it from the panel's vblank and
// that subclass is not part of this port: without it the render server never saw a vsync. The GOP scanout has no vblank interrupt, so a
// work-loop timer stands in for it while at least one client has vsync notifications enabled. Events: 0 armed, 1 sent, 2 idle (no client),
// 3 late (deadline passed, cadence restarted), 4 started, 5 refresh properties reported at that rate.
extern "C" void native_legacy_vsync_notify(void *display,uint64_t timestamp,uint64_t continuousTime,uint64_t interval);
// The unchanged original setDisplayRefreshProperties: publishes IOMFBDisplayRefresh from slot 301 (getRefreshAttributes below).
extern "C" bool native_legacy_set_refresh_properties(void *display);
extern "C" void native_legacy_vsync_observed(unsigned event,unsigned hz);
extern "C" uint64_t mach_continuous_time(void);
// 32-bit BGRA, plain ('BGRA') or in Apple's lossless-compressed spelling ('&BGA', one plane): the GPU that renders the surface here writes plain rows
// either way (no compression is implemented), so the bytes are the same.
static inline bool nativeBgra(uint32_t format,uint32_t planes) {
    return (format==0x42475241 && !planes) || (format==0x26424741 && planes<=1);
}
extern "C" {volatile uint64_t p21_scale_count=0,p21_scale_ticks=0,p21_scale_stride=0;}
extern "C" void p21_swap_debug_observed(bool,unsigned,const void *,const void *);
class NativeLegacyDisplay : public IOMobileFramebufferLegacy {
    OSDeclareDefaultStructors(NativeLegacyDisplay)
    IOMemoryMap *bootMapping=nullptr;
    uint32_t scanBudget=4;
    unsigned char *scaleRow=nullptr; uint64_t scaleRowBytes=0;
    void *shadow=nullptr;uint64_t shadowBytes=0;bool shadowValid=false;
    bool primary=false;
    bool logicalPM=false;
    bool transferred=false;
    // Every request the validator accepted and the family has not retired yet. A client may submit swap N+1 while swap N is still on the GPU
    // (int-131: swap 3 was validated during swap 2's GPU copy and one remembered pointer lost swap 2, which then never retired and left
    // every wait on it busy), so more than one can be pending.
    const OriginalLegacySwapRequest *validated[8]={};
    bool isValidated(const OriginalLegacySwapRequest *request) const {
        if(!request)return false;
        for(auto entry: validated)if(entry==request)return true;
        return false;
    }
    void removeValidated(const OriginalLegacySwapRequest *request) {for(auto &entry: validated)if(entry==request)entry=nullptr;}
    void addValidated(const OriginalLegacySwapRequest *request) {
        if(isValidated(request))return;
        for(auto &entry: validated)if(!entry){entry=request;return;}
        validated[0]=request;
    }
    const OriginalLegacySwapRequest *gpuRequest=nullptr;
    uint64_t gpuLength=0;
    bool gpuBypass=false;
    // The swap of the frame the GPU client is copying already retired (boot-arg sheng-early-retire, default 1).
    bool gpuRetired=false;
    // The refresh tick runs on the family's work loop, the loop of the command gate that registers and removes the vsync clients, so the
    // client queue at +5592 never changes while the sender walks it.
    IOTimerEventSource *vsyncTimer=nullptr;
    uint64_t vsyncInterval=0,vsyncNext=0;
    unsigned vsyncHz=0;
    bool vsyncArmed=false;
#ifdef UNIXNU_OS_IOS16
    static constexpr size_t kVsyncQueueOff = 4992;
    static constexpr unsigned kStateSetterSlot = 336;
    static constexpr size_t kReqSurfacesOff = 2184;
#else
    static constexpr size_t kVsyncQueueOff = 5592;
    static constexpr unsigned kStateSetterSlot = 354;
    static constexpr size_t kReqSurfacesOff = 2624;
#endif
    bool vsyncWanted() const {
        const unsigned char *base=reinterpret_cast<const unsigned char *>(this);
#ifdef UNIXNU_OS_IOS16
        const size_t offs[]={4960,4976,4992,5040};
        for(size_t off:offs){
            const void *head=nullptr;
            memcpy(&head,base+off,sizeof(head));
            if(head)return true;
        }
        return false;
#else
        const void *head=nullptr;memcpy(&head,base+kVsyncQueueOff,sizeof(head));return head;
#endif
    }
    // Selector 72's registration of a vsync client ends in kickSwapQueue (slot 290), which arms the tick; the tick stops by itself once
    // the last client is removed.
    void armVsync() {
        static unsigned armDiag=0;
        if(!vsyncTimer || vsyncArmed)return;
        if(!vsyncWanted()){
            if(armDiag<5){
                ++armDiag;
#ifdef UNIXNU_OS_IOS16
                const unsigned char *base=reinterpret_cast<const unsigned char *>(this);
                uint64_t q0=0,q1=0,q2=0,q3=0;
                memcpy(&q0,base+4960,8);memcpy(&q1,base+4976,8);memcpy(&q2,base+4992,8);memcpy(&q3,base+5040,8);
                IOLog("CB DISP vsync: arm skip q4960=%llx q4976=%llx q4992=%llx q5040=%llx\n",q0,q1,q2,q3);
#else
                IOLog("CB DISP vsync: arm skip off=%zu head=0\n",kVsyncQueueOff);
#endif
            }
            return;
        }
        if(armDiag<5){++armDiag;IOLog("CB DISP vsync: armed hz=%u\n",vsyncHz);}
        vsyncArmed=true;vsyncNext=mach_absolute_time()+vsyncInterval;
        vsyncTimer->wakeAtTime(vsyncNext);native_legacy_vsync_observed(0,vsyncHz);
    }
    static void vsyncFired(OSObject *owner,IOTimerEventSource *) {static_cast<NativeLegacyDisplay *>(owner)->vsyncTick();}
    void vsyncTick() {
        vsyncArmed=false;
        if(!vsyncTimer)return;
        if(!vsyncWanted()){native_legacy_vsync_observed(2,vsyncHz);return;}
        const uint64_t now=mach_absolute_time();
        native_legacy_vsync_notify(this,now,mach_continuous_time(),vsyncInterval);
        native_legacy_vsync_observed(1,vsyncHz);
        vsyncNext+=vsyncInterval;
        if(vsyncNext<=now){vsyncNext=now+vsyncInterval;native_legacy_vsync_observed(3,vsyncHz);}
        vsyncArmed=true;vsyncTimer->wakeAtTime(vsyncNext);
    }
    void startVsync() {
        unsigned hz=0;PE_parse_boot_argn("sheng-vsync",&hz,sizeof(hz));
        if(!hz || hz>240 || !primary || !bootMapping || vsyncTimer)return;
        IOWorkLoop *loop=getWorkLoop();
        if(!loop)return;
        IOTimerEventSource *timer=IOTimerEventSource::timerEventSource(this,&NativeLegacyDisplay::vsyncFired);
        if(!timer)return;
        if(loop->addEventSource(timer)!=kIOReturnSuccess){timer->release();return;}
        nanoseconds_to_absolutetime(1000000000ull/hz,&vsyncInterval);
        vsyncHz=hz;vsyncTimer=timer;native_legacy_vsync_observed(4,hz);
        // A client may already have registered: arm under the gate, like the registration does.
        loop->runAction([](OSObject *owner,void *,void *,void *,void *)->IOReturn {
            static_cast<NativeLegacyDisplay *>(owner)->armVsync();return kIOReturnSuccess;
        },this);
    }
    void stopVsync() {
        if(!vsyncTimer)return;
        vsyncTimer->cancelTimeout();
        if(IOWorkLoop *loop=getWorkLoop())loop->removeEventSource(vsyncTimer);
        OSSafeReleaseNULL(vsyncTimer);vsyncArmed=false;
    }
public:
    // Called by the GPU client's completion (any thread): the swap is finished on the framebuffer's work loop.
    void gpuComplete(int status) {
        struct Args {NativeLegacyDisplay *display;int status;} args={this,status};
        IOWorkLoop *loop=getWorkLoop();
        auto action=[](OSObject *,void *a0,void *,void *,void *)->IOReturn {
            Args *a=static_cast<Args *>(a0);a->display->finishGpuSwap(a->status);return kIOReturnSuccess;
        };
        if(loop)loop->runAction(action,this,&args);else finishGpuSwap(status);
    }
    void free() override {if(scaleRow){IOFreeAligned(scaleRow,(vm_size_t)scaleRowBytes);scaleRow=nullptr;}stopVsync();if(logicalPM){PMstop();logicalPM=false;}primary=false;OSSafeReleaseNULL(bootMapping);IOMobileFramebufferLegacy::free();}
    void stop(IOService *provider) override {
        stopVsync();
        transferred=false;for(auto &entry: validated)entry=nullptr;gpuRequest=nullptr;gpuRetired=false;
        if(logicalPM){PMstop();logicalPM=false;}
        primary=false;IOMobileFramebufferLegacy::stop(provider);OSSafeReleaseNULL(bootMapping);
    }
    // The panel is already lit by the firmware's GOP framebuffer, which is the one thing the original code's power-state word (display+5840,
    // the "powered" half of the state pair next to +5836) is meant to say; the platform subclass that normally writes it is not part of this
    // port, so without it the user client's wait (selector 6) answers kIOReturnBusy forever and the compositor never presents. This is the
    // original state setter (virtual 354, the one the original code calls with this same request shape) with only the powered word named.
    void announcePoweredByFirmware() {
        struct StateRequest {uint32_t skipRequested,requested,skipPowered,powered;uint8_t changed;uint8_t pad[11];} request={1,0,0,1,1,{}};
        typedef int (*Setter)(void *,StateRequest *,bool);
        Setter setter=reinterpret_cast<Setter *>(*reinterpret_cast<void **>(this))[kStateSetterSlot];
        setter(this,&request,false);
    }
    bool start(IOService *provider) override {
        if(!startDisplay(provider))return false;
        startVsync();return true;
    }
    bool startDisplay(IOService *provider) {
        if(!IOMobileFramebufferLegacy::start(provider))return false;
#ifdef UNIXNU_OS_IOS16
        setProperty("external",kOSBooleanFalse);
        setProperty("DisplayPipePlaneBaseAlignment",64ULL,32);
#endif
        if(primary && bootMapping)announcePoweredByFirmware();
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-pm",&enabled,sizeof(enabled));
        if(!enabled)return true;
        unsigned phase=0;PE_parse_boot_argn("offline-legacy-phase",&phase,sizeof(phase));
        if(enabled!=1 || phase!=4 || !provider || !bootMapping || !primary) {
            native_legacy_pm_observed(1,kIOReturnNotReady,0);IOMobileFramebufferLegacy::stop(provider);return false;
        }
        // Actual IOKit PM lifecycle for logical scanout scheduling only. GOP
        // provides no panel power switch: neither state advertises physical
        // power output, power control or a hardware power transition.
        static IOPMPowerState states[2]={};
        states[0].version=states[1].version=1;
        states[1].capabilityFlags=kIOPMDeviceUsable;
        PMinit();logicalPM=initialized;
        if(!logicalPM){native_legacy_pm_observed(1,kIOReturnNotReady,0);IOMobileFramebufferLegacy::stop(provider);return false;}
        provider->joinPMtree(this);
        IOReturn status=registerPowerDriver(this,states,2);native_legacy_pm_observed(1,status,0);
        if(status==kIOReturnSuccess){status=changePowerStateToPriv(1);native_legacy_pm_observed(2,status,1);}
        if(status!=kIOReturnSuccess){PMstop();logicalPM=false;IOMobileFramebufferLegacy::stop(provider);return false;}
        return true;
    }
    IOReturn setPowerState(unsigned long ordinal,IOService *device) override {
        if(!logicalPM)return IOMobileFramebufferLegacy::setPowerState(ordinal,device);
        if(ordinal>1 || !bootMapping){native_legacy_pm_observed(3,kIOReturnUnsupported,ordinal);return kIOReturnUnsupported;}
        native_legacy_pm_observed(3,kIOReturnSuccess,ordinal);
        IOReturn status=IOMobileFramebufferLegacy::setPowerState(ordinal,device);
        native_legacy_pm_observed(4,status,ordinal);return status;
    }
    // The explicit offline system-client experiment publishes only the real
    // GOP mode. Unknown backend calls retain their stop-with-caller guards.
    void registerService(IOOptionBits options=0) override {
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-register",&enabled,sizeof(enabled));
        if(enabled!=1)native_legacy_backend_guard(84,this,__builtin_return_address(0));
        // Nothing in the family publishes IOMFBDisplayRefresh (its platform subclass does), and without it the render server keeps its own
        // 1/60 s heartbeat (int-210: refresh=0). Publish it before any client can find the display, only when sheng-vsync asks for more.
        unsigned hz=0;PE_parse_boot_argn("sheng-vsync",&hz,sizeof(hz));
        if(primary && hz>=60 && hz<=240)native_legacy_set_refresh_properties(this);
        IOService::registerService(options);native_legacy_registration_observed(this);
    }
    bool isMainDisplay() override {return primary;}
    // The render server paces its display timer by the minimum refresh interval in IOMFBDisplayRefresh (int-209: no vsync client ever
    // registered, frames came every 16.7 ms), and the generic slot 301 fixes it at 1/60 s. With sheng-vsync=<Hz> it reports the panel's
    // own rate instead; the maximum interval and the step keep the original values. Words in 32.32 seconds, then their mach times.
    // The original maximum interval is 1/24 s (int-240), which offers the render server a 24 to sheng-vsync Hz range. The panel has no
    // variable refresh, so sheng-vsync-fixed=1 reports the maximum interval equal to the minimum: one fixed rate.
    bool getRefreshAttributes(uint64_t *words,bool fixed) override {
        if(!IOMobileFramebufferLegacy::getRefreshAttributes(words,fixed) || !words)return false;
        unsigned hz=0;PE_parse_boot_argn("sheng-vsync",&hz,sizeof(hz));
        if(hz<60 || hz>240)return true;
        unsigned locked=0;PE_parse_boot_argn("sheng-vsync-fixed",&locked,sizeof(locked));
        const uint64_t interval=(1ull<<32)/hz;
        uint64_t machTime=0;nanoseconds_to_absolutetime(interval*1000000000ull>>32,&machTime);
        words[0]=interval;words[1]=machTime;
        if(fixed || locked==1){words[2]=interval;words[3]=machTime;}
        native_legacy_vsync_observed(5,hz);
        return true;
    }
    // A swap the client submitted while the previous one was still on its way (transferred) is not kicked by the family again: without the
    // re-kick after each retirement it waited for the next submission (int-143: every offer came one frame late, a still screen showed the
    // previous frame until the user touched it again). A retirement inside a kick only asks the running kick to loop.
    bool kicking=false,rekick=false;
    void kickSwapQueue() override {
        armVsync();
        if(kicking){rekick=true;return;}
        kicking=true;
        do {
            rekick=false;
            kickOnce();
            gpuBypass=false;
        } while(rekick && !transferred);
        kicking=false;
    }
    void kickOnce() {
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-transfer",&enabled,sizeof(enabled));
        if(enabled!=1 || transferred || !logicalPM || !bootMapping || !primary)return;
        const OriginalLegacySwapRequest *request=pendingSwapRequest();
        if(!request || !isValidated(request))return;
        static uint32_t stepKickLogged=0;
        if(&cheeseburger_bootlog_step && !__atomic_exchange_n(&stepKickLogged,1,__ATOMIC_ACQ_REL))
            cheeseburger_bootlog_step("fb_kick_in");
        // This bounded first-frame transfer preserves the original queue's
        // resource ownership. Separately gated retirement follows the copy;
        // neither path signals a hardware fence, announces a vblank or
        // claims general producer synchronization.
        // The owned GPU instrument completes its work before submission.
        // The separate original software-renderer experiment uses completed
        // synchronous CPU surfaces, with no GPU or display fence fabricated.
        OSObject *surface=nullptr;
        memcpy(&surface,reinterpret_cast<const unsigned char *>(request)+kReqSurfacesOff,sizeof(surface));
        if(!surface) {
            // Validated blank swap (all layers disabled over black): solid-fill the actual GOP.
            PE_Video blank={};
            uint32_t bw=0,bh=0;getDisplayDimensions(&bw,&bh);
            uint64_t blankLength=(uint64_t)bw*bh*4;
            if(PE_current_console(&blank) || blank.v_baseAddr!=bootMapping->getPhysicalAddress() ||
               blank.v_width!=bw || blank.v_height!=bh || blank.v_depth!=32 || blank.v_rotate ||
               !native_legacy_surface_bounds(bw,bh,blank.v_rowBytes,bootMapping->getLength(),bootMapping->getLength())) {
                native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
            }
            if(!native_legacy_prepare_scanout()) {native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}
            flippath::ensureGop();
            if(!native_legacy_fill_pixels(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                bootMapping->getLength(),blank.v_rowBytes,bw,bh,0xff000000U)) {
                native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
            }
            __asm__ volatile("dsb sy" ::: "memory");
            flush_dcache((vm_offset_t)bootMapping->getVirtualAddress(),(unsigned)bootMapping->getLength(),FALSE);
            shadowValid=false;
            transferred=true;
            native_legacy_frame_observed(1,0,0,0,0,0);
            {const uint32_t colors[4]={0xff000000U,0,0,0};const uint64_t counts[4]={(uint64_t)bw*bh,0,0,0};native_legacy_frame_colors_observed(colors,counts,0);}
            native_legacy_transfer_observed(kIOReturnSuccess,request,blankLength);
            finishTransfer(request);
            return;
        }
        if(!surface->metaCast("IOSurface"))return;
        IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
        PE_Video video={};
        uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
        uint64_t length=(uint64_t)width*height*4;
        uint64_t sourceStride=native_legacy_surface_stride(surface);
        uint64_t allocation=native_legacy_surface_allocation(surface);
        if(!memory || !memory->metaCast("IOMemoryDescriptor") || !native_legacy_surface_bounds(width,height,sourceStride,allocation,memory->getLength()) ||
           native_legacy_surface_width(surface)<width || native_legacy_surface_height(surface)<height ||
           !nativeBgra(native_legacy_surface_format(surface),native_legacy_surface_planes(surface)) ||
           PE_current_console(&video) || video.v_baseAddr!=bootMapping->getPhysicalAddress() ||
           video.v_width!=width || video.v_height!=height || video.v_depth!=32 || video.v_rotate ||
           !native_legacy_surface_bounds(width,height,video.v_rowBytes,bootMapping->getLength(),bootMapping->getLength())) {
            native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
        }
        // Display-bank SMMU migration, step 1 (sheng sheng-dpu-scanout): take
        // over the MMSS SMMU's MDP context, identity-map the firmware buffer
        // and re-commit the pipe through that translation, then restore. The
        // pipe address never changes, so a failure cannot alter the picture.
        { static bool dpuTried=false;
          if(!dpuTried){dpuTried=true;
            unsigned on=1;PE_parse_boot_argn("cheeseburger-dpu-smmu",&on,sizeof on);
            if(on==1){
              const int drc=cheeseburger_dpu_smmu_identity(uint32_t(video.v_baseAddr),
                  uint32_t(uint64_t(video.v_rowBytes)*video.v_height));
              IOLog("CB DISP dpu smmu rc=%d stage=%u sctlr=%x/%x smr=%x/%x s2cr=%x/%x latch=%uus restore=%u\n",
                  drc,native_adreno_dpu[1],native_adreno_dpu[2],native_adreno_dpu[13],
                  native_adreno_dpu[3],native_adreno_dpu[14],native_adreno_dpu[4],native_adreno_dpu[15],
                  native_adreno_dpu[6],native_adreno_dpu[12]);
            }else if(on==2){
              const int drc=cheeseburger_dpu_smmu_enable_persistent(uint32_t(video.v_baseAddr),
                  uint32_t(uint64_t(video.v_rowBytes)*video.v_height));
              IOLog("CB DISP dpu smmu2 rc=%d stage=%u sctlr=%x/%x smr=%x/%x s2cr=%x/%x latched=%x latch=%uus fsr=%x restore=%u\n",
                  drc,native_adreno_dpu[1],native_adreno_dpu[2],native_adreno_dpu[13],
                  native_adreno_dpu[3],native_adreno_dpu[14],native_adreno_dpu[4],native_adreno_dpu[15],
                  native_adreno_dpu[7],native_adreno_dpu[8],native_adreno_dpu[9],native_adreno_dpu[12]);
            }
          } }
        // Optional diagnostic GPU->compositor marker hook (opt-in via cheeseburger-gpu-paint=1).
        { static int paintOn=-1;
          if(paintOn<0){unsigned v=0;PE_parse_boot_argn("cheeseburger-gpu-paint",&v,sizeof v);paintOn=(v==1);}
          if(paintOn){
            static unsigned logs=0;
            const int prc=cheeseburger_gpu_paint_surface(memory,sourceStride,width,height,
                native_legacy_surface_format(surface));
            if(logs<6){++logs;
              IOLog("CB DISP surface paint rc=%d stride=%llu w=%u h=%u fmt=%x\n",prc,
                  (unsigned long long)sourceStride,width,height,native_legacy_surface_format(surface));
            }
          } }
        uint32_t sourceWidth=0,sourceHeight=0;
        if(!p21_scale_geometry(reinterpret_cast<const unsigned char *>(request),width,height,&sourceWidth,&sourceHeight)) {
            native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
        }
        if(sourceWidth!=width || sourceHeight!=height) {
            // Revalidate source extent independently of physical scanout. No GPU offer for resampling.
            const unsigned char *rb=reinterpret_cast<const unsigned char *>(request);
            uint32_t opts[5];memcpy(opts,rb+804,sizeof(opts));
            if(opts[0] || opts[1] || opts[2] || opts[3]!=width || opts[4]!=height ||
               native_legacy_surface_format(surface)!=0x42475241U || native_legacy_surface_planes(surface) ||
               native_legacy_surface_width(surface)<sourceWidth || native_legacy_surface_height(surface)<sourceHeight ||
               !native_legacy_surface_bounds(sourceWidth,sourceHeight,sourceStride,allocation,memory->getLength())) {
                native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
            }
            uint64_t rowNeed=(uint64_t)width*4;
            if(!scaleRow){scaleRow=(unsigned char *)IOMallocAligned((vm_size_t)rowNeed,16);if(scaleRow)scaleRowBytes=rowNeed;}
            IOMemoryMap *source=memory->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapCopybackCache);
            if(!scaleRow || scaleRowBytes<rowNeed || !source || !source->getVirtualAddress() || source->getLength()<allocation) {
                OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNoMemory,request,0);return;
            }
            if(!native_legacy_prepare_scanout()){OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}
            flippath::ensureGop();
            uint64_t begin;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(begin));
            if(&native_adreno_service_stats[0] && native_adreno_service_stats[6]) {
                const uint64_t activeSrc=(uint64_t)sourceHeight*sourceStride;
                const unsigned flushSrcLen=(unsigned)(activeSrc<source->getLength()?activeSrc:source->getLength());
                flush_dcache((vm_offset_t)source->getVirtualAddress(),flushSrcLen,FALSE);
                __asm__ volatile("dsb sy" ::: "memory");
            }
            bool copied=p21_scale_pixels(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),
                source->getLength(),sourceStride,sourceWidth,sourceHeight,width,height,scaleRow,scaleRowBytes);
            flush_dcache((vm_offset_t)bootMapping->getVirtualAddress(),(unsigned)bootMapping->getLength(),FALSE);
            __asm__ volatile("dsb sy" ::: "memory");
            uint64_t end;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(end));
            if(copied){native_legacy_copy_timing_observed(end-begin,length);p21_scale_ticks=end-begin;p21_scale_stride=sourceStride;++p21_scale_count;}
            OSSafeReleaseNULL(source);shadowValid=false;
            if(!copied){native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;}
            static unsigned scaleLogs=0;if(scaleLogs<3){++scaleLogs;IOLog("P21 SCALE %ux%u -> %ux%u stride=%llu ticks=%llu\n",sourceWidth,sourceHeight,width,height,sourceStride,end-begin);}
            transferred=true;native_legacy_transfer_observed(kIOReturnSuccess,request,length);finishTransfer(request);return;
        }
        // The diagnostic renderer repaints the page over the scanout until it is told the system owns the display; the GPU path needs that as much
        // as the CPU copy (int-093: accepted swaps were GPU-copied under a page that kept drawing).
        if(!gpuBypass) {
            if(!native_legacy_prepare_scanout()) {native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;}
        }
        {
            static int flipOn=-1;
            if(flipOn<0){unsigned v=0;PE_parse_boot_argn("cheeseburger-fb-flip",&v,sizeof v);flipOn=(v==1);}
            if(!flippath::pinnedAddr && flipOn && !gpuBypass && flippath::present(memory,sourceStride,width,height,(uint32_t)video.v_baseAddr)) {
                static unsigned flipHitLogs=0;
                if(flipHitLogs<4){++flipHitLogs;
                    IOLog("CB DISP flip HIT pipe=%x ctl=%d gop=%x last=%x stride=%llu\n",
                          flippath::pipeOff,flippath::ctl,flippath::gopAddr,flippath::lastAddr,(unsigned long long)sourceStride);
                    if(cheeseburger_dpu_smmu_is_persistent()){
                        IOSleep(100);
                        uint32_t dg[24]={};
                        cheeseburger_dpu_smmu_diag(dg);
                        const uint32_t cur=flippath::rd(flippath::pipeOff+0xa4);
                        const uint32_t sz=flippath::rd(flippath::pipeOff+0x0);
                        const uint32_t fmt=flippath::rd(flippath::pipeOff+0x30);
                        const uint32_t st=flippath::rd(flippath::pipeOff+0x24);
                        const uint32_t ctlTop=flippath::rd(0x2014);
                        const uint32_t ctlFl=flippath::rd(0x2018);
                        const uint32_t ctlSt=flippath::rd(0x201c);
                        IOLog("CB DISP smmu2 diag fsr=%x far=%x/%x fsynr=%x gfsr=%x gfar=%x/%x gsyn=%x cb=%x ttbr=%x l1=%x l2=%x l3=%x/%x cur=%x sz=%x fmt=%x st=%x\n",
                              dg[0],dg[1],dg[2],dg[3],dg[10],dg[11],dg[12],dg[13],dg[4],dg[5],dg[6],dg[7],dg[8],dg[9],cur,sz,fmt,st);
                        IOLog("CB DISP smmu2 mode bank=%u cbar=%x cba2r=%x tcr2=%x tcr=%x mair=%x top=%x fl=%x ctl_st=%x\n",
                              dg[19],dg[14],dg[15],dg[16],dg[17],dg[18],ctlTop,ctlFl,ctlSt);
                        if((dg[0]&0xc00001feu)||dg[10]){
                            IOLog("CB DISP smmu2 FAULT -> disable & restore GOP\n");
                            cheeseburger_dpu_smmu_disable_persistent();
                            flippath::restore(flippath::gopAddr,flippath::gopStride);
                        }
                    }
                }
                if(&cb_disp[0])++cb_disp[126];
                static uint32_t stepFlipDone=0;
                if(!__atomic_exchange_n(&stepFlipDone,1,__ATOMIC_ACQ_REL)){
                    if(&p8_fb_checkpoint_square)p8_fb_checkpoint_square(4,0xffffffffU);
                    if(&p8_fb_ui_takeover)p8_fb_ui_takeover();
                    if(&cheeseburger_bootlog_step)cheeseburger_bootlog_step("fb_kick_done");
                }
                shadowValid=false;transferred=true;native_legacy_transfer_observed(kIOReturnSuccess,request,length);finishTransfer(request);return;
            }
            if(!flippath::pinnedAddr) {
                flippath::ensureGop();
                if(flipOn){
                    static unsigned flipMissLogs=0;
                    if(flipMissLogs<4){++flipMissLogs;
                        IOByteCount segLen=0;IOPhysicalAddress segPa=memory->getPhysicalSegment(0,&segLen,kIOMemoryMapperNone);
                        IOLog("CB DISP flip MISS found=%u pipe=%x ctl=%d pa=%llx segLen=%llu need=%llu stride=%llu\n",
                              flippath::found?1u:0u,flippath::pipeOff,flippath::ctl,(unsigned long long)segPa,
                              (unsigned long long)segLen,(unsigned long long)(sourceStride*(uint64_t)height),(unsigned long long)sourceStride);
                    }
                    if(&cb_disp[0])++cb_disp[127];
                }
            }
        }
        if(!gpuBypass && native_legacy_gpu_offer(this,memory,sourceStride,width,height)) {
            // The GPU writes the scanout memory behind the CPU's back: the differential copy's picture of it is stale from now on.
            native_legacy_swap_stage(1);
            shadowValid=false;gpuRequest=request;gpuLength=length;transferred=true;
            // The compositor renders the next frame only after this swap retires, so retiring at the end of the copy serialized render and
            // copy (int-243: about 4.4 ms render then about 3 ms copy per frame). Retire now: the presenter holds its own reference to this
            // frame's memory, the previous frame's copy has finished (transferred held this one back), and the next swap still waits for
            // the copy because transferred stays set until finishGpuSwap.
            unsigned early=1;PE_parse_boot_argn("sheng-early-retire",&early,sizeof(early));
            if(early==1 && retireSwap(request,true)) {
                gpuRetired=true;native_legacy_early_retires=native_legacy_early_retires+1;
            }
            return;
        }
        IOMemoryMap *source=memory->map(kIOMapAnywhere|kIOMapReadOnly|kIOMapCopybackCache);
        if(!source || !source->getVirtualAddress() || source->getLength()<allocation) {
            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNoMemory,request,0);return;
        }
        if(&native_adreno_service_stats[0] && native_adreno_service_stats[6]) {
            flush_dcache((vm_offset_t)source->getVirtualAddress(),(unsigned)source->getLength(),FALSE);
            __asm__ volatile("dsb sy" ::: "memory");
        }
        if(!native_legacy_copy_layout(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
            bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),
            source->getLength(),sourceStride,width,height)) {
            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
        }
        // The two content scans read every pixel again; they only describe the first frames (the probe keeps 32).
        if(scanBudget) {
            --scanBudget;
            uint64_t scan[5];
            if(native_legacy_frame_scan(reinterpret_cast<const void *>(source->getVirtualAddress()),source->getLength(),sourceStride,width,height,scan))
                native_legacy_frame_observed(0,scan[0],scan[1],scan[2],scan[3],scan[4]);
            uint32_t colors[4];uint64_t counts[4],other=0;
            if(native_legacy_frame_colors(reinterpret_cast<const void *>(source->getVirtualAddress()),source->getLength(),sourceStride,width,height,colors,counts,&other))
                native_legacy_frame_colors_observed(colors,counts,other);
        }
        if(!native_legacy_prepare_scanout()) {
            OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnNotReady,request,0);return;
        }
        uint64_t copyStart;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyStart));
        uint64_t stored=UINT64_MAX;
        {
            // Store only what changed since the previous frame in Normal non-cacheable scanout memory.
            uint64_t need=(uint64_t)width*height*4;
            // Differential copy is opt-in (sheng-fb-diff=1): on hardware it reads the whole source every frame and was not faster
            // than the plain copy (143-285 ms per swap either way), and the first boots with it were followed by an unresponsive
            // lock screen that disappeared with the plain copy (int-005).
            static int diffOff=-1;
            if(diffOff<0){unsigned v=0;PE_parse_boot_argn("sheng-fb-diff",&v,sizeof v);diffOff=(v!=1);}
            if(!diffOff && !shadow && need<=(64ull<<20)){shadow=IOMallocAligned((vm_size_t)need,16384);if(shadow){shadowBytes=need;shadowValid=false;}}
            if(!diffOff && shadow && shadowBytes>=need)
                stored=native_legacy_copy_diff(reinterpret_cast<volatile void *>(bootMapping->getVirtualAddress()),
                    bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),
                    source->getLength(),sourceStride,width,height,shadow,shadowValid);
            if(stored!=UINT64_MAX)shadowValid=true;
        }
        if(stored==UINT64_MAX) {
            shadowValid=false;
            if(!native_legacy_copy_pixels_cached(reinterpret_cast<void *>(bootMapping->getVirtualAddress()),
                bootMapping->getLength(),video.v_rowBytes,reinterpret_cast<const void *>(source->getVirtualAddress()),
                source->getLength(),sourceStride,width,height)) {
                OSSafeReleaseNULL(source);native_legacy_transfer_observed(kIOReturnBadArgument,request,0);return;
            }
            stored=length;
        }
        flush_dcache((vm_offset_t)bootMapping->getVirtualAddress(),(unsigned)bootMapping->getLength(),FALSE);
        __asm__ volatile("dsb sy" ::: "memory");
        {uint64_t copyEnd;__asm__ volatile("isb\n\tmrs %0, cntpct_el0":"=r"(copyEnd));native_legacy_copy_timing_observed(copyEnd-copyStart,stored);}
        OSSafeReleaseNULL(source);transferred=true;
        static uint32_t stepKickDone=0;
        if(!__atomic_exchange_n(&stepKickDone,1,__ATOMIC_ACQ_REL)) {
            if(&p8_fb_checkpoint_square)p8_fb_checkpoint_square(4,0xffffffffU);
            if(&p8_fb_ui_takeover)p8_fb_ui_takeover();
            if(&cheeseburger_bootlog_step)cheeseburger_bootlog_step("fb_kick_done");
        }
        native_legacy_transfer_observed(kIOReturnSuccess,request,length);
        finishTransfer(request);
    }
    // The GPU client reported its copy (status 0) or lost it. Success retires the swap like a finished copy; anything else uses the CPU copy.
    void finishGpuSwap(int status) {
        const OriginalLegacySwapRequest *request=gpuRequest;
        if(!request)return;
        gpuRequest=nullptr;
        p21_scanout_complete_handoff();
        if(gpuRetired) {
            // The swap retired when the client took it; its copy ending only releases the next frame. A failed copy loses this frame
            // (the next one takes the CPU copy).
            gpuRetired=false;
            if(status==0)native_legacy_transfer_observed(kIOReturnSuccess,request,gpuLength);
            else {native_legacy_early_failures=native_legacy_early_failures+1;native_legacy_gpu_fallback_observed(status);gpuBypass=true;}
            transferred=false;kickSwapQueue();return;
        }
        if(status==0) {
            native_legacy_transfer_observed(kIOReturnSuccess,request,gpuLength);
            finishTransfer(request,true);return;
        }
        native_legacy_gpu_fallback_observed(status);
        transferred=false;gpuBypass=true;kickSwapQueue();
    }
    // Hands the pending head to the unchanged family's completion. Leaves transferred alone: the callers decide when the next frame may go.
    bool retireSwap(const OriginalLegacySwapRequest *request,bool force) {
        unsigned retire=0,cpuPresent=0;
        PE_parse_boot_argn("offline-legacy-retire",&retire,sizeof(retire));
        PE_parse_boot_argn("offline-legacy-cpu-present",&cpuPresent,sizeof(cpuPresent));
        if(!(retire==1 || cpuPresent==1 || force))return false;
        if(!activateOnlyPendingSwap(request))return false;
        removeValidated(request);
        IOMobileFramebufferLegacy::completeCurrentSwap();
        native_legacy_retirement_observed(this);
        return true;
    }
    // Separately gated retirement after a real scanout store, shared by copied and blank frames.
    void finishTransfer(const OriginalLegacySwapRequest *request,bool force=false) {
        // Only after the real copy and store barrier: select the actual pending head and let the unchanged family release it and wake
        // waiters. This reports memory scanout completion, not a panel vblank or hardware fence.
        if(!retireSwap(request,force))return;
        // The unchanged family has retired this generation and released its current reference. Permit the next independently validated
        // single pending frame. Keep the latch set while completion can reenter this method, and whenever retirement remains disabled.
        transferred=false;
        kickSwapQueue();
    }
    IOReturn collectCompletionReports(uint32_t,void *,uint32_t *count,uint32_t) override {
        // The original completion helper passes null optional outputs and
        // ignores this IOReturn. GOP exposes no hardware completion telemetry.
        if(count)*count=0;
        return kIOReturnUnsupported;
    }
    bool validateSwap(const OriginalLegacySwapRequest *request) override {
        // Qualified original request fields are packed; use memcpy for each
        // access. Accept only one full-frame, untransformed, nonplanar BGRA
        // surface with real original backing memory. No generic capability
        // or success is supplied for other layer/format/geometry contracts.
        auto bytes=reinterpret_cast<const unsigned char *>(request);
        auto word=[&](unsigned offset){uint32_t value=0;memcpy(&value,bytes+offset,4);return value;};
        OSObject *surface=nullptr;unsigned reason=1;bool accepted=false;
        unsigned enabled=0;PE_parse_boot_argn("offline-legacy-validate",&enabled,sizeof(enabled));
        if(enabled==1 && logicalPM && primary && bootMapping && request) {
            reason=2;OSObject *surfaces[4]={};memcpy(surfaces,bytes+kReqSurfacesOff,sizeof(surfaces));surface=surfaces[0];
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            if(surface && surface->metaCast("IOSurface") && !surfaces[1] && !surfaces[2] && !surfaces[3] &&
               native_legacy_single_layer_state(word(792),word(796),word(800))) {
                reason=3;bool rectangles=true;
                uint32_t sourceWidth=0,sourceHeight=0;
                rectangles=p21_scale_geometry(bytes,width,height,&sourceWidth,&sourceHeight);
                const bool scaled=sourceWidth!=width || sourceHeight!=height;
                bool options=true;for(unsigned offset=804;offset<=812;offset+=4)options=options && word(offset)==0;
                if(width && height && rectangles && options && word(816)==width && word(820)==height) {
                    reason=4;
                    IOMemoryDescriptor *memory=native_legacy_surface_descriptor(surface);
                    // A surface larger than the display (rows or lines padded to the GPU's alignment) is accepted: only the visible rectangle,
                    // which the request's rectangles already name as the whole display, is copied.
                    if(native_legacy_surface_width(surface)>=sourceWidth && native_legacy_surface_height(surface)>=sourceHeight &&
                       (!scaled || native_legacy_surface_format(surface)==0x42475241U) &&
                       nativeBgra(native_legacy_surface_format(surface),native_legacy_surface_planes(surface)) &&
                       memory && memory->metaCast("IOMemoryDescriptor") &&
                       native_legacy_surface_bounds(sourceWidth,sourceHeight,native_legacy_surface_stride(surface),
                           native_legacy_surface_allocation(surface),memory->getLength())) {
                        reason=0;accepted=true;
                    } else {
                        native_legacy_surface_rejected(native_legacy_surface_width(surface),native_legacy_surface_height(surface),
                            native_legacy_surface_format(surface),native_legacy_surface_planes(surface),native_legacy_surface_stride(surface),
                            native_legacy_surface_allocation(surface),memory?memory->getLength():0);
                    }
                }
            }
        }
        if(!accepted && reason==2 && !surface && enabled==1) {
            // No surface in any slot and every updated layer disabled over black: present a blank screen.
            OSObject *none[4]={};memcpy(none,bytes+kReqSurfacesOff,sizeof(none));
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            bool options=true;for(unsigned offset=804;offset<=812;offset+=4)options=options && word(offset)==0;
            if(!none[0] && !none[1] && !none[2] && !none[3] && width && height && options &&
               word(816)==width && word(820)==height && native_legacy_blank_state(word(792),word(796),word(800))) {
                reason=5;accepted=true;
            }
        }
        if(accepted)addValidated(request);else removeValidated(request);
        static uint32_t stepValLogged=0;
        if(&cheeseburger_bootlog_step && !__atomic_exchange_n(&stepValLogged,1,__ATOMIC_ACQ_REL)) {
            char tag[48];snprintf(tag,sizeof tag,"fb_val_%u_r%u",accepted?1u:0u,reason);
            cheeseburger_bootlog_step(tag);
        }
        p21_swap_debug_observed(accepted,reason,this,request);
        native_legacy_swap_validation_observed(accepted,reason,request,surface);return accepted;
    }
    // The original slot-188 caller passes a uint32_t output and consumes an
    // IOReturn. Its implementation assumes an AppleARMIODevice provider.
    // Query our actual generic provider instead; GOP supplies no dot pitch.
    IOReturn getDotPitch(uint32_t *pitch) override {
        if(!pitch)return kIOReturnBadArgument;
        *pitch=0;IOService *provider=getProvider();if(!provider)return kIOReturnNotReady;
        OSObject *property=provider->getProperty("dot-pitch");
        if(!property)return kIOReturnNotFound;
        OSData *data=OSDynamicCast(OSData,property);
        if(!data || data->getLength()!=sizeof(*pitch))return kIOReturnBadArgument;
        memcpy(pitch,data->getBytesNoCopy(),sizeof(*pitch));return kIOReturnSuccess;
    }
    // Selector 74 enumerates optional frame-info trace keys, not display
    // modes. This backend implements no trace-key subscription contract.
#ifdef UNIXNU_OS_IOS16
    IOReturn supportedFrameInfo(uint32_t,uint32_t *count,char *key) override {
        if(!count || !key)return kIOReturnBadArgument;
        *count=0;bzero(key,64);return kIOReturnUnsupported;
    }
#else
    IOReturn supportedFrameInfo(uint32_t,uint32_t *count,char *key,uint32_t *mask) override {
        if(!count || !key || !mask)return kIOReturnBadArgument;
        *count=0;*mask=0;bzero(key,64);return kIOReturnUnsupported;
    }
#endif
    IOReturn newUserClient(task_t task,void *security,UInt32 type,IOUserClient **client) override {
        native_legacy_client_enter(task,type);
        IOReturn status=IOMobileFramebufferLegacy::newUserClient(task,security,type,client);
        native_legacy_client_observed(status,status==kIOReturnSuccess && client?*client:nullptr);return status;
    }
    bool startHardware() override {
        unsigned enabled=0;
        PE_parse_boot_argn("offline-legacy-gop",&enabled,sizeof(enabled));
        if(enabled!=1)return false;
        PE_Video video={};IOService *provider=getProvider();
        if(!provider || PE_current_console(&video) || !video.v_baseAddr ||
           !video.v_width || !video.v_height || video.v_depth!=32 || video.v_rotate ||
           video.v_width>16384 || video.v_height>16384 || video.v_rowBytes<video.v_width*4 ||
           video.v_rowBytes>UINT64_MAX/video.v_height)return false;
        // Map the DRAM GOP scanout buffer cacheable (WBWA) and clean dcache once per frame.
        IOMemoryMap *mapping=provider->mapDeviceMemoryWithIndex(0,kIOMapCopybackCache);
        if(!mapping)return false;
        bool valid=mapping->getVirtualAddress() && mapping->getPhysicalAddress()==video.v_baseAddr &&
                   mapping->getLength()==video.v_rowBytes*video.v_height;
        if(valid) {
            installBootDimensions((uint32_t)video.v_width,(uint32_t)video.v_height);
            uint32_t width=0,height=0;getDisplayDimensions(&width,&height);
            valid=width==video.v_width && height==video.v_height;
            if(valid) {
                OSSafeReleaseNULL(bootMapping);bootMapping=mapping;mapping=nullptr;primary=video.v_display==1;
                valid=native_legacy_gop_mapping_observed(this,bootMapping,width,height);
            }
        }
        OSSafeReleaseNULL(mapping);return valid;
    }
#define LEAF(n) __attribute__((noreturn,noinline)) void opaque##n() override { native_legacy_backend_guard(n,this,__builtin_return_address(0)); }
#ifdef UNIXNU_OS_IOS16
    LEAF(211)
    LEAF(242)
    LEAF(243)
    LEAF(292)
    LEAF(293)
    LEAF(322)
    LEAF(329)
#else
    LEAF(211)
    LEAF(245)
    LEAF(246)
    LEAF(306)
    LEAF(307)
    LEAF(338)
    LEAF(345)
#endif
#undef LEAF
};
OSDefineMetaClassAndStructors(NativeLegacyDisplay,IOMobileFramebufferLegacy)
IOService *native_legacy_display_allocate(void) {return new NativeLegacyDisplay;}
extern "C" void native_legacy_gpu_complete(void *display,int status) {if(display)static_cast<NativeLegacyDisplay *>(display)->gpuComplete(status);}
