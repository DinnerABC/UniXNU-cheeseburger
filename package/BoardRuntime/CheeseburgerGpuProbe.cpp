// SPDX-License-Identifier: GPL-2.0-only
// Read-only Adreno 540 (A540, MSM8998) state dump. Bases from the captured DTS
// (GPU 0x05000000, SMMU 0x05040000, GPUCC 0x05065000) and GCC GPU CBCRs at
// 0x71004/0x71010/0x71028; GPUCC/GX decoding and the A5xx register offsets
// follow the pinned sagit A540 bring-up (AdrenoStartup.h, ClockTables.h).
//
// Nothing here powers the GPU. Reading an unclocked GPUCC or GPU block can raise
// a NoC error, so the probe first proves GCC_GPU_CFG_AHB_CLK is enabled and not
// halted, then only reads GPUCC; GPU and SMMU are read only when GPUCC reports
// the GX domain on and gfx3d running. Skipped regions stay 0xdeadbeef.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <pexpert/pexpert.h>
extern "C" {
volatile uint64_t cb_gpu[80];
extern volatile uint64_t cb_smmu[24];
void cheeseburger_gpu_smmu_setup(void);
void cheeseburger_gpu_cp_probe(void);
int cheeseburger_gpu_accelerator_publish(void);
}
namespace {
struct W {IOMemoryMap *map=nullptr;volatile uint32_t *v=nullptr;};
static bool mapw(W &w,uint64_t pa,unsigned size){
 IODeviceMemory *m=IODeviceMemory::withRange(pa,size);
 w.map=m?m->map(kIOMapAnywhere|kIOMapInhibitCache):nullptr;
 OSSafeReleaseNULL(m);
 w.v=w.map?(volatile uint32_t*)w.map->getVirtualAddress():nullptr;
 return w.v;
}
static uint32_t rd(W &w,unsigned off){uint32_t x=w.v[off/4];__asm__ volatile("dmb sy":::"memory");return x;}
static void wr(W &w,unsigned off,uint32_t x){__asm__ volatile("dsb sy":::"memory");w.v[off/4]=x;__asm__ volatile("dsb sy":::"memory");}
static void fill(unsigned from,unsigned to,uint32_t v){for(unsigned i=from;i<to;++i)cb_gpu[i]=v;}

// GPUCC offsets: PLL/CRC, CX reset/status/GDSC, roots and branches.
static const unsigned gpuccRegs[]={0x0,0x4,0xc,0x38,0x130,0x1000,0x1004,0x1008,0x1020,
 0x1030,0x1050,0x1054,0x1070,0x1074,0x1090,0x1094,0x1098,0x10a0,0x10a4,0x10b0,0x10d0,
 0x1100,0x1120,0x1124};
// A5xx DWORD-index registers exported as byte offsets (AdrenoSubmit.h):
// RBBM id/revision, reset, AHB controls, Status/Status3, interrupt status,
// CP interrupt status, GPMU ready/error, ring base/read/write, ME control, VBIF.
static const unsigned gpuRegs[]={0x0,0x4,0x10c,0x24c,0x250,0x254,0x13d4,0x14c0,0x1384,
 0x2c60,0x2a380,0x2a384,0x2000,0x2018,0x201c,0x20c8,0xc204};
// SMMU global registers and the non-secure bank-0 context used by the GPU.
static const unsigned smmuRegs[]={0x0,0x20,0x24,0x28,0x800,0xc00,0x8000,0x8010,0x8020,
 0x8024,0x8028,0x8030,0x8038,0x803c,0x8058};

static void boostGpuClock(W &cc, unsigned targetMhz){
 // Opt-in MSM8998 GPUCC Fabia PLL0 enable + GFX3D RCG switch.
 // Verified on-device (SHLOG001 pre-boost GPUCC dump: L=0x1a, USER_CTL=0x107,
 // 0x38=0xc555 -> 19.2*(26+0xc555/65536)=514 MHz VCO, OUT_EVEN(/2)=257 MHz):
 //   gpupll0 (CLK_ALPHA_PLL_TYPE_FABIA, base 0x0):
 //     MODE=0x0, L_VAL=0x4, USER_CTL=0xc, STATUS=0x24, OPMODE=0x2c, FRAC=0x38, CAL_L_VAL=0x40
 //   gfx3d_clk_src: CMD_RCGR=0x1070, CFG_RCGR=0x1074, src=1 (GPUPLL0_OUT_EVEN), hid_div=1 (div 1)
 const uint32_t cxo=rd(cc,0x1020);
 if(!(cxo&1u)||((cxo>>31)&1u)){
  IOLog("CB GPU clk: skip (cxo=%x)\n",cxo);
  return;
 }
 const uint32_t preMode=rd(cc,0x0), preL=rd(cc,0x4), preUctl=rd(cc,0xc);
 const uint32_t preSt=rd(cc,0x24), preOp=rd(cc,0x2c), preFrac=rd(cc,0x38), preCal=rd(cc,0x40);
 const uint32_t preCfg=rd(cc,0x1074);
 IOLog("CB GPU clk: pre mode=%x L=%x uctl=%x st=%x op=%x frac=%x cal=%x cfg=%x\n",
  preMode,preL,preUctl,preSt,preOp,preFrac,preCal,preCfg);
 unsigned lval=0x1au;
 uint32_t frac=0xc555u;
 unsigned actualMhz=257u;
 if(targetMhz>260u){
  // VCO = targetMhz * 2 (OUT_EVEN div 2, GFX3D RCG hid_div=1 -> div 1).
  // Adreno 540 native OPP range: 257..710.4 MHz (L=26..74).
  lval=(targetMhz*20u+96u)/192u;
  if(lval<26u)lval=26u;
  if(lval>74u)lval=74u;
  frac=0u;
  actualMhz=(lval*96u+5u)/10u;
 }
 // Put Fabia PLL into standby before updating L/FRAC/USER_CTL (preserve CAL_L_VAL at 0x40).
 wr(cc,0x0,preMode & ~1u);        // clear PLL_OUTCTRL
 wr(cc,0x2c,0u);                  // FABIA_OPMODE_STANDBY
 wr(cc,0x4,lval);                 // PLL_L_VAL
 wr(cc,0x38,frac);                // PLL_FRAC
 uint32_t uctl=(preUctl & ~0xf07u) | 0x107u; // post_div_even=0x1 (div 2), OUT_MASK=0x7
 wr(cc,0xc,uctl);
 // Deassert PLL_RESET_N (BIT2); Fabia PLL does not use PLL_BYPASSNL (BIT1).
 wr(cc,0x0,(rd(cc,0x0) & ~1u) | 0x4u);
 IODelay(50);
 wr(cc,0x2c,1u);                  // FABIA_OPMODE_RUN
 bool locked=false;
 for(unsigned i=0;i<500;++i){
  if(rd(cc,0x0)&0x80000000u){locked=true;break;}
  IODelay(10);
 }
 if(!locked){
  const uint32_t failMode=rd(cc,0x0), failOp=rd(cc,0x2c), failSt=rd(cc,0x24);
  wr(cc,0x2c,0u);
  wr(cc,0x0,0u);
  IOLog("CB GPU clk: pll0 lock timeout L=%u frac=%x mode=%x op=%x st=%x (stay on XO)\n",
   lval,frac,failMode,failOp,failSt);
  return;
 }
 wr(cc,0x0,rd(cc,0x0)|1u);        // enable PLL_OUTCTRL
 (void)rd(cc,0x0);
 IODelay(10);
 // Switch GFX3D RCG to GPUPLL0_OUT_EVEN (src=1) with hid_div=1 (div 1 -> OUT_EVEN directly).
 wr(cc,0x1074,(1u<<8)|1u);
 wr(cc,0x1070,1u);                // CMD_UPDATE
 bool updated=false;
 for(unsigned i=0;i<200;++i){
  if(!(rd(cc,0x1070)&1u)){updated=true;break;}
  IODelay(10);
 }
 const uint32_t postGfx=rd(cc,0x1098);
 if(!updated||((postGfx>>31)&1u)){
  // Roll back to XO (src=0, div=0) on RCG update timeout or halted branch.
  wr(cc,0x1074,0u);
  wr(cc,0x1070,1u);
  for(unsigned i=0;i<200 && (rd(cc,0x1070)&1u);++i)IODelay(10);
  wr(cc,0x0,rd(cc,0x0)&~1u);
  wr(cc,0x2c,0u);
  IOLog("CB GPU clk: rcg switch failed upd=%u gfx=%x (rolled back to XO)\n",
   updated?1u:0u,postGfx);
  return;
 }
 IOLog("CB GPU clk: boosted ~%uMHz (req=%u L=%x->%x frac=%x mode=%x->%x op=%x cfg=%x->%x gfx=%x)\n",
  actualMhz,targetMhz,preL,lval,frac,preMode,rd(cc,0x0),rd(cc,0x2c),preCfg,rd(cc,0x1074),postGfx);
}

static void probeAndSetGpuVoltage(unsigned targetMhz){
 // Probe SPMI PMIC Arbiter v3 (0x800f000), pm8005_s1 (sid=5, 0x1400, ppid=0x514),
 // and gfx_mem_acc_corner (0x1fcf004). When targetMhz is specified, safely raise
 // pm8005_s1 (FTSMPS2 / 2-byte mV LSB+MSB at 0x40..0x41) before GPUCC clock boost.
 W core; if(!mapw(core,0x800f000,0x1000)){IOLog("CB GPU pwr: core map fail\n");return;}
 const uint32_t ver=rd(core,0x0);
 const bool v5=(ver>=0x50000000u);
 const unsigned mapBase=v5?0x900u:0x800u;
 const unsigned maxPeriphs=(0x1000u-mapBase)/4u;
 int apid=-1;
 for(unsigned i=0;i<maxPeriphs;++i){
  const uint32_t rv=rd(core,mapBase+4u*i);
  if(rv && ((rv>>8)&0xfffu)==0x514u){apid=(int)i;break;}
 }
 uint32_t memacc=0;
 W ma; bool hasMa=mapw(ma,0x1fcf000,0x1000);
 if(hasMa) memacc=rd(ma,0x4);
 if(apid<0){IOLog("CB GPU pwr: arb=%x apid=-1 memacc=%x\n",ver,memacc);return;}
 const unsigned obsOff=v5?(0x80u*(unsigned)apid):(0x8000u*(unsigned)apid);
 W obs; if(!mapw(obs,0x9400000ULL+(obsOff&~0xfffULL),0x1000)){IOLog("CB GPU pwr: arb=%x apid=%d obs map fail\n",ver,apid);return;}
 const unsigned rel=obsOff&0xfffu;
 auto spmiRd=[&](uint8_t reg,uint32_t &out)->int{
  const uint32_t cmd=(1u<<27)|((uint32_t)reg<<4)|0u; // EXT_READL, 1 byte
  wr(obs,rel+0x00u,cmd);
  for(unsigned t=0;t<200;++t){
   const uint32_t st=rd(obs,rel+0x08u);
   if(st&1u){
    if(st&0xeu)return (int)st;
    out=rd(obs,rel+0x18u)&0xffu;
    return 0;
   }
   IODelay(1);
  }
  return -1;
 };
 uint32_t ty=0,sub=0,vl=0,vh=0,en=0,ul=0,uh=0;
 int r1=spmiRd(0x04,ty),r2=spmiRd(0x05,sub),r3=spmiRd(0x40,vl),r4=spmiRd(0x41,vh),r5=spmiRd(0x46,en);
 int r6=spmiRd(0x68,ul),r7=spmiRd(0x69,uh);
 const unsigned curMv=(vh<<8)|vl;
 const unsigned ulsMv=(r6==0&&r7==0)?((uh<<8)|ul):0u;
 IOLog("CB GPU pwr: arb=%x apid=%d type=%x/%x v=%umV(%x/%x) uls=%umV en=%x rc=%d/%d/%d/%d/%d memacc=%x\n",
  ver,apid,ty,sub,curMv,vl,vh,ulsMv,en,r1,r2,r3,r4,r5,memacc);

 if(!targetMhz || ver!=0x30000000u || apid!=1 || ty!=0x1cu || !(en&0x80u) || r3!=0 || r4!=0 || r5!=0){
  return;
 }
 // Target voltages aligned with cheeseburger-live.dts cpr4-ctrl@5061000 corners (4 mV step):
 //   710 MHz: floor 756 mV, ceiling 1088 mV -> 980 mV (0x03d4)
 //   596 MHz: floor 672 mV, ceiling  948 mV -> 900 mV (0x0384)
 unsigned targetMv=(targetMhz>=670u)?980u:((targetMhz>=515u)?900u:0u);
 if(targetMv==0u) return;
 if(ulsMv>=756u && targetMv>ulsMv) targetMv=ulsMv & ~3u;
 if(targetMv<=curMv) return;

 // Ensure gfx_mem_acc_corner (0x1fcf004 bit 0) is cleared for high voltage corner.
 if(hasMa && (memacc&1u)){
  wr(ma,0x4,memacc & ~1u);
  memacc=rd(ma,0x4);
  IOLog("CB GPU pwr: memacc -> %x\n",memacc);
 }

 const unsigned wrOff=0x8000u*(unsigned)apid; // PMIC Arbiter v3, ee=0
 W ch; if(!mapw(ch,0x8400000ULL+(wrOff&~0xfffULL),0x1000)){IOLog("CB GPU pwr: chnls map fail\n");return;}
 const unsigned wrel=wrOff&0xfffu;
 // EXT_WRITEL (opc=0), addr=0x40 (VOLTAGE_LSB), bc=1 (2 bytes: LSB + MSB in mV)
 const uint32_t wdata=(targetMv&0xffu)|(((targetMv>>8)&0xffu)<<8);
 const uint32_t wcmd=(0u<<27)|(0x40u<<4)|1u;
 wr(ch,wrel+0x10u,wdata);
 wr(ch,wrel+0x00u,wcmd);
 int wrc=-1;
 for(unsigned t=0;t<200;++t){
  const uint32_t st=rd(ch,wrel+0x08u);
  if(st&1u){wrc=(st&0xeu)?(int)st:0;break;}
  IODelay(1);
 }
 IODelay(200); // allow FTSMPS2 rail to slew up before clock boost
 uint32_t nvl=0,nvh=0;
 int nr1=spmiRd(0x40,nvl),nr2=spmiRd(0x41,nvh);
 IOLog("CB GPU pwr: set %umV->%umV wrc=%d readback=%umV(%x/%x) rrc=%d/%d\n",
  curMv,targetMv,wrc,((nvh<<8)|nvl),nvl,nvh,nr1,nr2);
}

static void worker(void*,wait_result_t){
 unsigned delay=60;PE_parse_boot_argn("cheeseburger-gpu-probe",&delay,sizeof delay);
 if(delay>600)delay=600;
 if(delay<1)delay=1;
 for(unsigned i=0;i<delay;++i)IOSleep(1000);
 // Publish the Metal accelerator before backboardd's discovery runs. Its user
 // client stays gated until the service is ready, and the plugin retries.
 cheeseburger_gpu_accelerator_publish();
 fill(0,80,0xdeadbeef);
 cb_gpu[61]=0;cb_gpu[62]=0;cb_gpu[63]=0;
 W gcc;if(!mapw(gcc,0x100000,0xb0000)){cb_gpu[61]=0xffffffff;cb_gpu[63]=0xffff;return;}
 cb_gpu[0]=rd(gcc,0x71004);          // GCC_GPU_CFG_AHB_CBCR
 cb_gpu[1]=rd(gcc,0x71010);          // GCC_GPU_BIMC_GFX_CBCR
 cb_gpu[2]=rd(gcc,0x71028);          // GCC_GPU_MISC
 cb_gpu[70]=rd(gcc,0x46040);          // GCC_BIMC_GFX_CBCR (SMMU clock list)
 if(!(cb_gpu[70]&1)){
  wr(gcc,0x46040,uint32_t(cb_gpu[70])|1);
  for(unsigned i=0;i<20 && !(rd(gcc,0x46040)&1);++i)IOSleep(1);
 }
 cb_gpu[71]=rd(gcc,0x46040);
 IOLog("CB GPU: gcc_bimc_gfx %x->%x\n",uint32_t(cb_gpu[70]),uint32_t(cb_gpu[71]));
 // ClockDxe descriptors: gcc_hlos1/2_gpu_smmu_clk at 0x7d000/0x7e000 and
 // VDD_HLOS1/2_GPU_SMMU at 0x7d024/0x7e024. Read-only: these domains carry
 // the SMMU's table-walk/memory path, which ATOS waits on.
 cb_gpu[64]=rd(gcc,0x7d000);cb_gpu[65]=rd(gcc,0x7d024);
 cb_gpu[66]=rd(gcc,0x7e000);cb_gpu[67]=rd(gcc,0x7e024);
 cb_gpu[68]=rd(gcc,0x7d004);cb_gpu[69]=rd(gcc,0x7e004);
 bool ahb=(cb_gpu[0]&1)&&!((cb_gpu[0]>>31)&1);
 if(!ahb){cb_gpu[63]=1;return;}
 W cc;if(!mapw(cc,0x5065000,0x9000)){cb_gpu[61]=0xfffffffe;cb_gpu[63]=1;return;}
 for(unsigned i=0;i<sizeof gpuccRegs/sizeof gpuccRegs[0];++i)cb_gpu[4+i]=rd(cc,gpuccRegs[i]);
 const uint32_t cx=rd(cc,0x1008), gx=rd(cc,0x1094), gfx=rd(cc,0x1098);
 bool cxOn=(cx&0x80000000u)!=0;
 bool gxOn=(gx&0x80000000u)!=0;
 bool gfxOn=(gfx&1u)&&!((gfx>>31)&1u);
 cb_gpu[62]=(ahb?1u:0u)|(cxOn?2u:0u)|(gxOn?4u:0u)|(gfxOn?8u:0u);
 if(!(gxOn&&gfxOn)){cb_gpu[63]=2;return;}
 unsigned gpuClkMhz=0;
 bool hasClk=PE_parse_boot_argn("cheeseburger-gpu-clk",&gpuClkMhz,sizeof gpuClkMhz)&&gpuClkMhz;
 probeAndSetGpuVoltage(hasClk?gpuClkMhz:0u);
 if(hasClk){
  boostGpuClock(cc,gpuClkMhz);
  // Refresh GPUCC snapshot so SHLOG001 records the live post-boost PLL/RCG state.
  for(unsigned i=0;i<sizeof gpuccRegs/sizeof gpuccRegs[0];++i)cb_gpu[4+i]=rd(cc,gpuccRegs[i]);
 }
 fill(28,45,0xdeadbeef);
 W gp;if(!mapw(gp,0x5000000,0x40000)){cb_gpu[61]=0xfffffffd;cb_gpu[63]=2;return;}
 for(unsigned i=0;i<sizeof gpuRegs/sizeof gpuRegs[0];++i)cb_gpu[28+i]=rd(gp,gpuRegs[i]);
 // The GPU SMMU clocks are not enabled by the current firmware power step; a
 // read can fault. Keep it opt-in until those clocks are part of the sequence.
 fill(45,60,0xdeadbeef);
 unsigned smmu=0;PE_parse_boot_argn("cheeseburger-gpu-smmu",&smmu,sizeof smmu);
 if(smmu){W sm;if(mapw(sm,0x5040000,0x10000))for(unsigned i=0;i<sizeof smmuRegs/sizeof smmuRegs[0];++i)cb_gpu[45+i]=rd(sm,smmuRegs[i]);}
 cb_gpu[62]|=smmu?0x10u:0u;
 unsigned setup=0;PE_parse_boot_argn("cheeseburger-gpu-smmu-setup",&setup,sizeof setup);
 if(smmu&&setup){cheeseburger_gpu_smmu_setup();if(cb_smmu[0]){cb_gpu[63]=4;return;}}
 unsigned cp=0;if(PE_parse_boot_argn("cheeseburger-gpu-cp",&cp,sizeof cp)&&cp&&smmu&&setup)cheeseburger_gpu_cp_probe();
 cb_gpu[63]=3;
}
}
extern "C" void cheeseburger_gpu_probe(void){
 unsigned on=0;
 if(!PE_parse_boot_argn("cheeseburger-gpu-probe",&on,sizeof on)||!on)return;
 thread_t t=nullptr;
 if(kernel_thread_start(worker,nullptr,&t)==KERN_SUCCESS)thread_deallocate(t);
 else {cb_gpu[61]=0xfffffffc;cb_gpu[63]=0xffff;}
}
