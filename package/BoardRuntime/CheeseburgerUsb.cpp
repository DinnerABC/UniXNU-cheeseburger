// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native MSM8998 Synopsys DWC3 USB 2.0 High-Speed CDC-ACM device driver for OnePlus 5 (cheeseburger).
// Bypasses AppleUSBXDCI (absent in iOS 16.7.16 20H392 iPhone X kernelcache) and uses direct physical DMA
// (ssusb@a800000 has no SMMU stream on MSM8998).
//
// Boot-arg: cb-usb=1 (enables DWC3 CDC-ACM console; VID=0x1209 PID=0x0001 Serial=CB8998USB1).
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <pexpert/pexpert.h>
#include <string.h>

extern "C" {
volatile uint64_t cb_usb[128];
char cheeseburger_usb_row[160];
char cheeseburger_usb_diag[224];
extern volatile uint64_t cb_gpu[80];
extern volatile uint64_t cb_cp[128];
extern volatile int native_gpu_addon_files, native_gpu_addon_written, native_gpu_addon_same;
extern volatile int native_gpu_addon_stage, native_gpu_addon_status;
extern volatile int native_gpu_addon2_stage, native_gpu_addon2_status;
extern int PE_halt_restart(unsigned int type);
}

namespace {

// Hardware base addresses from Android-cheeseburger.dtb & mainline Linux gcc-msm8998.c
constexpr uint64_t kGccBase      = 0x00100000ULL;
constexpr uint32_t kGccSize      = 0x00090000U;
constexpr uint64_t kDwc3Base     = 0x0a800000ULL;
constexpr uint32_t kDwc3Size     = 0x00010000U;
constexpr uint64_t kQscratchBase = 0x0a8f8800ULL;
constexpr uint32_t kQscratchSize = 0x00001000U;
constexpr uint64_t kQusb2Base    = 0x0c012000ULL;
constexpr uint32_t kQusb2Size    = 0x00001000U;
constexpr uint64_t kTcsrBase     = 0x01fcb000ULL;
constexpr uint32_t kTcsrSize     = 0x00001000U;

// DWC3 register offsets
constexpr uint32_t kGSBUSCFG0     = 0xc100;
constexpr uint32_t kGCTL          = 0xc110;
constexpr uint32_t kGUCTL1        = 0xc11c;
constexpr uint32_t kGSNPSID       = 0xc120;
constexpr uint32_t kGUSB2PHYCFG0  = 0xc200;
constexpr uint32_t kGUSB3PIPECTL0 = 0xc2c0;
constexpr uint32_t kGEVNTADRLO0   = 0xc400;
constexpr uint32_t kGEVNTADRHI0   = 0xc404;
constexpr uint32_t kGEVNTSIZ0     = 0xc408;
constexpr uint32_t kGEVNTCOUNT0   = 0xc40c;
constexpr uint32_t kDCFG          = 0xc700;
constexpr uint32_t kDCTL          = 0xc704;
constexpr uint32_t kDEVTEN        = 0xc708;
constexpr uint32_t kDSTS          = 0xc70c;
constexpr uint32_t kDALEPENA      = 0xc720;
constexpr uint32_t kDEPCMDPAR2_0  = 0xc800; // + ep * 0x10
constexpr uint32_t kDEPCMDPAR1_0  = 0xc804;
constexpr uint32_t kDEPCMDPAR0_0  = 0xc808;
constexpr uint32_t kDEPCMD_0      = 0xc80c;

// DWC3 endpoint commands
constexpr uint32_t kCmdDepCfg       = 1;
constexpr uint32_t kCmdDepXferCfg   = 2;
constexpr uint32_t kCmdDepSetStall  = 4;
constexpr uint32_t kCmdDepClearStall= 5;
constexpr uint32_t kCmdDepStartXfer = 6;
constexpr uint32_t kCmdDepEndXfer   = 8;
constexpr uint32_t kCmdDepStartCfg  = 9;
constexpr uint32_t kCmdAct          = (1u << 10);

// DWC3 TRB control types
constexpr uint32_t kTrbHwo          = (1u << 0);
constexpr uint32_t kTrbLst          = (1u << 1);
constexpr uint32_t kTrbIsp          = (1u << 10);
constexpr uint32_t kTrbIoc          = (1u << 11);
constexpr uint32_t kTrbCtlNormal    = (1u << 4);
constexpr uint32_t kTrbCtlSetup     = (2u << 4);
constexpr uint32_t kTrbCtlStatus2   = (3u << 4);
constexpr uint32_t kTrbCtlStatus3   = (4u << 4);
constexpr uint32_t kTrbCtlData      = (5u << 4);

struct Trb {
    uint32_t bpl;
    uint32_t bph;
    uint32_t size;
    uint32_t ctrl;
};

struct SetupPkt {
    uint8_t  bmRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
} __attribute__((packed));

// USB 2.0 High-Speed CDC-ACM Descriptors (VID=0x1209 PID=0x0001)
static const uint8_t kDevDesc[18] = {
    18, 0x01, 0x00, 0x02,       // bLength, DEVICE, bcdUSB 2.00
    0x02, 0x00, 0x00, 64,       // CDC class, sub 0, proto 0, EP0 max 64
    0x09, 0x12, 0x01, 0x00,     // idVendor 0x1209, idProduct 0x0001
    0x00, 0x01,                 // bcdDevice 1.00
    1, 2, 3,                    // iManufacturer, iProduct, iSerialNumber
    1                           // bNumConfigurations
};

static const uint8_t kDevQualDesc[10] = {
    10, 0x06, 0x00, 0x02, 0x02, 0x00, 0x00, 64, 1, 0
};

static const uint8_t kCfgDesc[67] = {
    // Configuration descriptor (9)
    9, 0x02, 67, 0, 2, 1, 0, 0xC0, 250,
    // Interface 0: CDC Communication (9)
    9, 0x04, 0, 0, 1, 0x02, 0x02, 0x01, 0,
    // CDC Header Functional Descriptor (5)
    5, 0x24, 0x00, 0x10, 0x01,
    // CDC Call Management Functional Descriptor (5)
    5, 0x24, 0x01, 0x00, 1,
    // CDC ACM Functional Descriptor (4)
    4, 0x24, 0x02, 0x02,
    // CDC Union Functional Descriptor (5)
    5, 0x24, 0x06, 0, 1,
    // Endpoint 2 IN (Interrupt, 16 B) (7)
    7, 0x05, 0x82, 0x03, 16, 0, 9,
    // Interface 1: CDC Data (9)
    9, 0x04, 1, 0, 2, 0x0A, 0x00, 0x00, 0,
    // Endpoint 1 OUT (Bulk, 512 B) (7)
    7, 0x05, 0x01, 0x02, 0x00, 0x02, 0,
    // Endpoint 1 IN (Bulk, 512 B) (7)
    7, 0x05, 0x81, 0x02, 0x00, 0x02, 0
};

struct RegWin {
    IOMemoryMap *map = nullptr;
    volatile uint32_t *va = nullptr;
};

static bool mapWin(RegWin &w, uint64_t pa, uint32_t sz) {
    IODeviceMemory *m = IODeviceMemory::withRange(pa, sz);
    w.map = m ? m->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(m);
    w.va = w.map ? reinterpret_cast<volatile uint32_t *>(w.map->getVirtualAddress()) : nullptr;
    return w.va != nullptr;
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

// DMA offsets within 64 KiB cache-inhibited contiguous buffer
constexpr uint32_t kDmaSize       = 65536;
constexpr uint32_t kEvtBufOff     = 0x0000; // 4096 B (1024 entries)
constexpr uint32_t kEvtBufBytes   = 4096;
constexpr uint32_t kSetupBufOff   = 0x1000; // 64 B
constexpr uint32_t kEp0DataOff    = 0x1040; // 512 B
constexpr uint32_t kTrbEp0OutOff  = 0x1240;
constexpr uint32_t kTrbEp0InOff   = 0x1280;
constexpr uint32_t kTrbEp0StatOff = 0x12C0;
constexpr uint32_t kTrbBulkOutOff = 0x1300;
constexpr uint32_t kTrbBulkInOff  = 0x1340;
constexpr uint32_t kBulkRxBufOff  = 0x2000; // 512 B
constexpr uint32_t kBulkTxBufOff  = 0x3000; // 4096 B

enum Ep0State {
    kEp0Setup = 0,
    kEp0DataIn,
    kEp0DataOut,
    kEp0WaitStatusIn2,
    kEp0WaitStatusIn3,
    kEp0WaitStatusOut3,
    kEp0StatusIn,
    kEp0StatusOut
};

struct UsbDev {
    RegWin gcc, dwc3, qscratch, qusb2, tcsr;
    IOBufferMemoryDescriptor *dmaDesc = nullptr;
    IOMemoryMap *dmaMap = nullptr;
    uint8_t *dmaVa = nullptr;
    uint64_t dmaPa = 0;

    uint32_t evtPos = 0;
    uint32_t gsnpsid = 0;
    uint32_t pllStat = 0;
    uint32_t phy2Cfg = 0;
    uint32_t stage = 0;
    uint32_t resets = 0;
    uint32_t events = 0;
    uint32_t rxPkts = 0;
    uint32_t txPkts = 0;
    uint32_t ep0Reqs = 0;
    uint32_t ep0StartCmd = 0;
    uint32_t masterCfgPre = 0;
    uint32_t masterCfgPost = 0;
    uint32_t mockCfgPre = 0;
    uint32_t masterCbcr = 0;
    uint32_t cmdRes[5] = {0, 0, 0, 0, 0};
    uint32_t cdCmd0 = 0;
    uint32_t cdCmd1 = 0;
    uint32_t devEvMask = 0;
    uint32_t epEvCnt = 0;
    uint32_t lastEpEv = 0;
    uint8_t  configured = 0;
    uint8_t  dtr = 0;
    uint8_t  ep0OutActive = 0;
    uint8_t  bulkInBusy = 0;
    uint8_t  bulkOutArmed = 0;
    uint8_t  ep1OutRsc = 0;
    uint8_t  ep1InRsc = 0;
    Ep0State ep0State = kEp0Setup;
    uint8_t  lineCoding[7] = {0x00, 0xC2, 0x01, 0x00, 0x00, 0x00, 0x08}; // 115200 8N1

    // Line-buffered command RX + TX ring
    char     cmdBuf[256];
    uint32_t cmdLen = 0;
    char     txRing[8192];
    uint32_t txHead = 0;
    uint32_t txTail = 0;
};

static UsbDev gUsb;

static void updateRow() {
    uint32_t dsts   = gUsb.dwc3.va ? rd32(gUsb.dwc3, kDSTS) : 0;
    uint32_t gctl   = gUsb.dwc3.va ? rd32(gUsb.dwc3, kGCTL) : 0;
    uint32_t gsbus0 = gUsb.dwc3.va ? rd32(gUsb.dwc3, kGSBUSCFG0) : 0;
    uint32_t dcfg   = gUsb.dwc3.va ? rd32(gUsb.dwc3, kDCFG) : 0;
    uint32_t dctl   = gUsb.dwc3.va ? rd32(gUsb.dwc3, kDCTL) : 0;
    uint32_t epena  = gUsb.dwc3.va ? rd32(gUsb.dwc3, kDALEPENA) : 0;
    uint32_t trbSz = 0, trbCt = 0;
    if (gUsb.dmaVa) {
        Trb *t = reinterpret_cast<Trb *>(gUsb.dmaVa + kTrbEp0OutOff);
        trbSz = t->size;
        trbCt = t->ctrl;
    }
    snprintf(cheeseburger_usb_row, sizeof(cheeseburger_usb_row),
             "USB stg=%u id=%x pll=%x phy2=%x cfg=%u rst=%u ep0=%u ev=%u rx=%u tx=%u dsts=%x",
             gUsb.stage, gUsb.gsnpsid, gUsb.pllStat, gUsb.phy2Cfg, gUsb.configured,
             gUsb.resets, gUsb.ep0Reqs, gUsb.events, gUsb.rxPkts, gUsb.txPkts, dsts);
    uint32_t q08 = gUsb.qscratch.va ? rd32(gUsb.qscratch, 0x08) : 0;
    uint32_t q10 = gUsb.qscratch.va ? rd32(gUsb.qscratch, 0x10) : 0;
    snprintf(cheeseburger_usb_diag, sizeof(cheeseburger_usb_diag),
             "USB2 bcr=1 clk=%x/%x g=%x b=%x q=%x/%x dc=%x/%x e=%x pa=%llx cmd=%x/%x/%x cd=%x/%x trb=%x/%x dm=%x ee=%u/%x",
             gUsb.masterCfgPost, gUsb.masterCbcr, gctl, gsbus0, q08, q10,
             dcfg, dctl, epena, (unsigned long long)gUsb.dmaPa,
             gUsb.cmdRes[1], gUsb.cmdRes[3], gUsb.ep0StartCmd, gUsb.cdCmd0, gUsb.cdCmd1,
             trbSz, trbCt, gUsb.devEvMask, gUsb.epEvCnt, gUsb.lastEpEv);
    cb_usb[0] = gUsb.stage;
    cb_usb[1] = gUsb.gsnpsid;
    cb_usb[2] = gUsb.configured;
    cb_usb[3] = gUsb.resets;
    cb_usb[4] = gUsb.events;
    cb_usb[5] = gUsb.rxPkts;
    cb_usb[6] = gUsb.txPkts;
    cb_usb[7] = dsts;
    cb_usb[112] = 1;
}

static bool depCmd(uint8_t ep, uint32_t cmd, uint32_t p0, uint32_t p1, uint32_t p2, uint32_t *outCmd = nullptr) {
    uint32_t base = ep * 0x10;
    wr32(gUsb.dwc3, kDEPCMDPAR2_0 + base, p2);
    wr32(gUsb.dwc3, kDEPCMDPAR1_0 + base, p1);
    wr32(gUsb.dwc3, kDEPCMDPAR0_0 + base, p0);
    wr32(gUsb.dwc3, kDEPCMD_0 + base, cmd | kCmdAct);
    for (unsigned i = 0; i < 5000; ++i) {
        uint32_t v = rd32(gUsb.dwc3, kDEPCMD_0 + base);
        if (!(v & kCmdAct)) {
            if (outCmd) *outCmd = v;
            return ((v >> 12) & 0xF) == 0;
        }
        IODelay(2);
    }
    return false;
}

static void queueTrb(uint8_t ep, uint32_t trbOff, uint64_t bufPa, uint32_t len, uint32_t ctl, uint8_t *rscOut = nullptr) {
    Trb *t = reinterpret_cast<Trb *>(gUsb.dmaVa + trbOff);
    t->bpl  = static_cast<uint32_t>(bufPa & 0xffffffffu);
    t->bph  = static_cast<uint32_t>(bufPa >> 32);
    t->size = len & 0x00ffffffu;
    __asm__ volatile("dsb sy" ::: "memory");
    t->ctrl = ctl | kTrbHwo | kTrbLst | kTrbIoc;
    __asm__ volatile("dsb sy" ::: "memory");
    uint64_t trbPa = gUsb.dmaPa + trbOff;
    uint32_t res = 0;
    depCmd(ep, kCmdDepStartXfer, static_cast<uint32_t>(trbPa >> 32), static_cast<uint32_t>(trbPa & 0xffffffffu), 0, &res);
    if (rscOut) *rscOut = static_cast<uint8_t>((res >> 16) & 0x7F);
}

static void armEp0Setup() {
    if (gUsb.ep0OutActive) return;
    gUsb.ep0OutActive = 1;
    gUsb.ep0State = kEp0Setup;
    Trb *t = reinterpret_cast<Trb *>(gUsb.dmaVa + kTrbEp0OutOff);
    uint64_t bufPa = gUsb.dmaPa + kSetupBufOff;
    t->bpl  = static_cast<uint32_t>(bufPa & 0xffffffffu);
    t->bph  = static_cast<uint32_t>(bufPa >> 32);
    t->size = 8;
    __asm__ volatile("dsb sy" ::: "memory");
    t->ctrl = kTrbCtlSetup | kTrbHwo | kTrbLst | kTrbIsp | kTrbIoc;
    __asm__ volatile("dsb sy" ::: "memory");
    uint64_t trbPa = gUsb.dmaPa + kTrbEp0OutOff;
    depCmd(0, kCmdDepStartXfer, static_cast<uint32_t>(trbPa >> 32), static_cast<uint32_t>(trbPa & 0xffffffffu), 0, &gUsb.ep0StartCmd);
}

static void armBulkOut() {
    if (!gUsb.configured || gUsb.bulkOutArmed) return;
    gUsb.bulkOutArmed = 1;
    queueTrb(2, kTrbBulkOutOff, gUsb.dmaPa + kBulkRxBufOff, 512, kTrbCtlNormal, &gUsb.ep1OutRsc);
}

static void txEnqueue(const char *s, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        uint32_t next = (gUsb.txHead + 1) % sizeof(gUsb.txRing);
        if (next == gUsb.txTail) break;
        gUsb.txRing[gUsb.txHead] = s[i];
        gUsb.txHead = next;
    }
}

static void txEnqueueStr(const char *s) {
    txEnqueue(s, strlen(s));
}

static void pumpBulkIn() {
    if (!gUsb.configured || gUsb.bulkInBusy || gUsb.txHead == gUsb.txTail) return;
    uint32_t n = 0;
    uint8_t *dst = gUsb.dmaVa + kBulkTxBufOff;
    while (n < 512 && gUsb.txHead != gUsb.txTail) {
        dst[n++] = static_cast<uint8_t>(gUsb.txRing[gUsb.txTail]);
        gUsb.txTail = (gUsb.txTail + 1) % sizeof(gUsb.txRing);
    }
    if (n > 0) {
        gUsb.bulkInBusy = 1;
        queueTrb(3, kTrbBulkInOff, gUsb.dmaPa + kBulkTxBufOff, n, kTrbCtlNormal, &gUsb.ep1InRsc);
    }
}

static void handleConsoleCmd(const char *line) {
    char out[512];
    if (strcmp(line, "ping") == 0) {
        txEnqueueStr("pong\r\n");
    } else if (strcmp(line, "help") == 0) {
        txEnqueueStr("Commands: ping | status | gpu | reboot | help\r\n");
    } else if (strcmp(line, "status") == 0) {
        updateRow();
        snprintf(out, sizeof(out), "%s\r\nGADDON files=%d written=%d same=%d ext=%d/%d daem=%d/%d\r\n",
                 cheeseburger_usb_row, native_gpu_addon_files, native_gpu_addon_written,
                 native_gpu_addon_same, native_gpu_addon_stage, native_gpu_addon_status,
                 native_gpu_addon2_stage, native_gpu_addon2_status);
        txEnqueueStr(out);
    } else if (strcmp(line, "gpu") == 0) {
        snprintf(out, sizeof(out), "GPU cp_stage=%llu cp_rc=%lld fence=%llu\r\n",
                 cb_cp[38], (long long)(int64_t)cb_cp[39], cb_cp[30]);
        txEnqueueStr(out);
    } else if (strcmp(line, "reboot") == 0) {
        txEnqueueStr("Rebooting...\r\n");
        pumpBulkIn();
        IOSleep(100);
        PE_halt_restart(1);
    } else if (line[0] != 0) {
        snprintf(out, sizeof(out), "unknown: %s (try 'help')\r\n", line);
        txEnqueueStr(out);
    }
}

static uint32_t buildStringDesc(uint8_t idx, uint8_t *dst) {
    if (idx == 0) {
        dst[0] = 4; dst[1] = 0x03; dst[2] = 0x09; dst[3] = 0x04;
        return 4;
    }
    const char *s = (idx == 1) ? "UniXNU" :
                    (idx == 2) ? "OnePlus 5 Cheeseburger USB" :
                    (idx == 3) ? "CB8998USB1" : "UniXNU";
    size_t len = strlen(s);
    if (len > 60) len = 60;
    dst[0] = static_cast<uint8_t>(2 + len * 2);
    dst[1] = 0x03;
    for (size_t i = 0; i < len; ++i) {
        dst[2 + i * 2] = static_cast<uint8_t>(s[i]);
        dst[3 + i * 2] = 0;
    }
    return dst[0];
}

static void configureBulkEps() {
    // DEPSTARTCFG with XferRscIdx = 2 for non-EP0 endpoints
    depCmd(0, kCmdDepStartCfg | (2u << 16), 0, 0, 0);
    // EP1 OUT (phys 2): Bulk, MPS=512, USB EP num = 2 (EP1 OUT)
    depCmd(2, kCmdDepCfg, (2u << 1) | (512u << 3), (1u << 8) | (1u << 10) | (2u << 25), 0);
    depCmd(2, kCmdDepXferCfg, 1, 0, 0);
    // EP1 IN (phys 3): Bulk, MPS=512, FIFO=1, USB EP num = 3 (EP1 IN)
    depCmd(3, kCmdDepCfg, (2u << 1) | (512u << 3) | (1u << 17), (1u << 8) | (1u << 10) | (3u << 25), 0);
    depCmd(3, kCmdDepXferCfg, 1, 0, 0);
    // EP2 IN (phys 5): Interrupt, MPS=16, FIFO=2, USB EP num = 5 (EP2 IN)
    depCmd(5, kCmdDepCfg, (3u << 1) | (16u << 3) | (2u << 17), (1u << 8) | (1u << 10) | (5u << 25), 0);
    depCmd(5, kCmdDepXferCfg, 1, 0, 0);

    uint32_t ena = rd32(gUsb.dwc3, kDALEPENA);
    wr32(gUsb.dwc3, kDALEPENA, ena | (1u << 2) | (1u << 3) | (1u << 5));
    gUsb.configured = 1;
    gUsb.bulkInBusy = 0;
    gUsb.bulkOutArmed = 0;
    armBulkOut();
}

static void handleSetup() {
    SetupPkt sp;
    memcpy(&sp, gUsb.dmaVa + kSetupBufOff, sizeof(sp));
    gUsb.ep0Reqs++;

    uint8_t *ep0Buf = gUsb.dmaVa + kEp0DataOff;
    uint32_t sendLen = 0;
    bool handled = false;
    bool dataIn = false;
    bool dataOut = false;

    if ((sp.bmRequestType & 0x60) == 0x00) { // Standard
        switch (sp.bRequest) {
            case 0x00: // GET_STATUS
                ep0Buf[0] = (sp.bmRequestType == 0x80) ? 1 : 0;
                ep0Buf[1] = 0;
                sendLen = 2; dataIn = true; handled = true;
                break;
            case 0x05: { // SET_ADDRESS
                uint32_t dcfg = rd32(gUsb.dwc3, kDCFG);
                dcfg = (dcfg & ~(0x7fu << 3)) | ((static_cast<uint32_t>(sp.wValue & 0x7f)) << 3);
                wr32(gUsb.dwc3, kDCFG, dcfg);
                handled = true;
                break;
            }
            case 0x06: { // GET_DESCRIPTOR
                uint8_t dtype = sp.wValue >> 8;
                uint8_t didx  = sp.wValue & 0xff;
                if (dtype == 0x01) {
                    memcpy(ep0Buf, kDevDesc, sizeof(kDevDesc));
                    sendLen = sizeof(kDevDesc); dataIn = true; handled = true;
                } else if (dtype == 0x02) {
                    memcpy(ep0Buf, kCfgDesc, sizeof(kCfgDesc));
                    sendLen = sizeof(kCfgDesc); dataIn = true; handled = true;
                } else if (dtype == 0x06) {
                    memcpy(ep0Buf, kDevQualDesc, sizeof(kDevQualDesc));
                    sendLen = sizeof(kDevQualDesc); dataIn = true; handled = true;
                } else if (dtype == 0x03) {
                    sendLen = buildStringDesc(didx, ep0Buf);
                    dataIn = true; handled = true;
                }
                break;
            }
            case 0x08: // GET_CONFIGURATION
                ep0Buf[0] = gUsb.configured;
                sendLen = 1; dataIn = true; handled = true;
                break;
            case 0x09: // SET_CONFIGURATION
                if ((sp.wValue & 0xff) == 1) configureBulkEps();
                else gUsb.configured = 0;
                handled = true;
                break;
            case 0x0B: // SET_INTERFACE
                handled = true;
                break;
        }
    } else if ((sp.bmRequestType & 0x60) == 0x20) { // CDC Class
        switch (sp.bRequest) {
            case 0x20: // SET_LINE_CODING
                dataOut = true; handled = true;
                break;
            case 0x21: // GET_LINE_CODING
                memcpy(ep0Buf, gUsb.lineCoding, 7);
                sendLen = 7; dataIn = true; handled = true;
                break;
            case 0x22: // SET_CONTROL_LINE_STATE
                gUsb.dtr = (sp.wValue & 1) ? 1 : 0;
                handled = true;
                break;
        }
    }

    if (!handled) {
        depCmd(0, kCmdDepSetStall, 0, 0, 0);
        armEp0Setup();
        return;
    }

    if (dataIn) {
        if (sendLen > sp.wLength) sendLen = sp.wLength;
        gUsb.ep0State = kEp0DataIn;
        queueTrb(1, kTrbEp0InOff, gUsb.dmaPa + kEp0DataOff, sendLen, kTrbCtlData);
    } else if (dataOut) {
        uint32_t rlen = sp.wLength <= 512 ? sp.wLength : 512;
        gUsb.ep0State = kEp0DataOut;
        queueTrb(0, kTrbEp0OutOff, gUsb.dmaPa + kEp0DataOff, rlen, kTrbCtlData);
    } else {
        gUsb.ep0State = kEp0WaitStatusIn2;
    }
}

static void handleReset() {
    gUsb.resets++;
    gUsb.configured = 0;
    gUsb.bulkInBusy = 0;
    gUsb.bulkOutArmed = 0;
    uint32_t dcfg = rd32(gUsb.dwc3, kDCFG);
    wr32(gUsb.dwc3, kDCFG, dcfg & ~(0x7fu << 3)); // Address = 0
    wr32(gUsb.dwc3, kDALEPENA, 0x3);              // EP0 OUT + EP0 IN only
    armEp0Setup();
}

static void handleConnectDone() {
    uint32_t dsts = rd32(gUsb.dwc3, kDSTS);
    uint32_t spd = dsts & 7u;
    uint32_t mps = (spd == 4) ? 512u : 64u;
    // Reconfigure EP0 OUT (EPNumber=0) & EP0 IN (EPNumber=1) with negotiated MPS (action = MODIFY = 2)
    depCmd(0, kCmdDepCfg, (0u << 1) | (mps << 3) | (2u << 30), (1u << 8) | (1u << 10) | (0u << 25), 0, &gUsb.cdCmd0);
    depCmd(1, kCmdDepCfg, (0u << 1) | (mps << 3) | (2u << 30), (1u << 8) | (1u << 10) | (1u << 25), 0, &gUsb.cdCmd1);
}

static void processEvent(uint32_t ev) {
    gUsb.events++;
    if (ev & 1u) { // Device-specific event
        uint32_t type = (ev >> 8) & 0xF;
        gUsb.devEvMask |= (1u << type);
        if (type == 1) handleReset();
        else if (type == 2) handleConnectDone();
        else if (type == 0) { gUsb.configured = 0; gUsb.dtr = 0; }
        return;
    }
    // Endpoint event
    gUsb.epEvCnt++;
    gUsb.lastEpEv = ev;
    uint8_t ep = static_cast<uint8_t>((ev >> 1) & 0x1F);
    uint8_t evType = static_cast<uint8_t>((ev >> 6) & 0xF);

    if (evType == 3) { // XferNotReady drives DWC3 EP0 status stage
        if (ep == 1 && gUsb.ep0State == kEp0WaitStatusIn2) {
            gUsb.ep0State = kEp0StatusIn;
            queueTrb(1, kTrbEp0StatOff, gUsb.dmaPa + kSetupBufOff, 0, kTrbCtlStatus2);
        } else if (ep == 1 && gUsb.ep0State == kEp0WaitStatusIn3) {
            gUsb.ep0State = kEp0StatusIn;
            queueTrb(1, kTrbEp0StatOff, gUsb.dmaPa + kSetupBufOff, 0, kTrbCtlStatus3);
        } else if (ep == 0 && gUsb.ep0State == kEp0WaitStatusOut3) {
            gUsb.ep0State = kEp0StatusOut;
            queueTrb(0, kTrbEp0StatOff, gUsb.dmaPa + kSetupBufOff, 0, kTrbCtlStatus3);
        }
        return;
    }

    if (evType != 1) return; // XferComplete

    if (ep == 0) {
        if (gUsb.ep0State == kEp0Setup) {
            gUsb.ep0OutActive = 0;
            handleSetup();
        } else if (gUsb.ep0State == kEp0DataOut) {
            memcpy(gUsb.lineCoding, gUsb.dmaVa + kEp0DataOff, 7);
            gUsb.ep0State = kEp0WaitStatusIn3;
        } else if (gUsb.ep0State == kEp0StatusOut) {
            armEp0Setup();
        }
    } else if (ep == 1) {
        if (gUsb.ep0State == kEp0DataIn) {
            gUsb.ep0State = kEp0WaitStatusOut3;
        } else if (gUsb.ep0State == kEp0StatusIn) {
            armEp0Setup();
        }
    } else if (ep == 2) { // EP1 OUT Bulk RX complete
        gUsb.bulkOutArmed = 0;
        Trb *t = reinterpret_cast<Trb *>(gUsb.dmaVa + kTrbBulkOutOff);
        uint32_t rem = t->size & 0x00ffffffu;
        uint32_t got = (rem <= 512) ? (512 - rem) : 0;
        gUsb.rxPkts++;
        const char *rx = reinterpret_cast<const char *>(gUsb.dmaVa + kBulkRxBufOff);
        for (uint32_t i = 0; i < got; ++i) {
            char c = rx[i];
            if (c == '\r' || c == '\n') {
                gUsb.cmdBuf[gUsb.cmdLen] = 0;
                if (gUsb.cmdLen > 0) handleConsoleCmd(gUsb.cmdBuf);
                gUsb.cmdLen = 0;
            } else if (gUsb.cmdLen + 1 < sizeof(gUsb.cmdBuf)) {
                gUsb.cmdBuf[gUsb.cmdLen++] = c;
            }
        }
        armBulkOut();
        pumpBulkIn();
    } else if (ep == 3) { // EP1 IN Bulk TX complete
        gUsb.bulkInBusy = 0;
        gUsb.txPkts++;
        pumpBulkIn();
    }
}

static bool enableGccClocks() {
    // 1. Power on USB30 GDSC (0x0f004)
    wr32(gUsb.gcc, 0x0f004, rd32(gUsb.gcc, 0x0f004) & ~1u);
    for (unsigned i = 0; i < 1000 && !(rd32(gUsb.gcc, 0x0f004) & 0x80000000u); ++i) IODelay(10);
    if (!(rd32(gUsb.gcc, 0x0f004) & 0x80000000u)) return false;

    // 2. Program USB30 master RCG to 120 MHz (GPLL0 600 MHz / 5: src=1, hid_div=9 -> 0x109)
    //    and mock UTMI RCG to 19.2 MHz XO (src=0, hid_div=1 -> 0x001), per ios_sagit GCCRegisters.h
    gUsb.masterCfgPre = rd32(gUsb.gcc, 0x0f018);
    gUsb.mockCfgPre   = rd32(gUsb.gcc, 0x0f02c);
    wr32(gUsb.gcc, 0x0f018, 0x109u);
    wr32(gUsb.gcc, 0x0f014, rd32(gUsb.gcc, 0x0f014) | 1u);
    for (unsigned i = 0; i < 1000 && (rd32(gUsb.gcc, 0x0f014) & 1u); ++i) IODelay(10);
    wr32(gUsb.gcc, 0x0f02c, 0x001u);
    wr32(gUsb.gcc, 0x0f028, rd32(gUsb.gcc, 0x0f028) | 1u);
    for (unsigned i = 0; i < 1000 && (rd32(gUsb.gcc, 0x0f028) & 1u); ++i) IODelay(10);
    gUsb.masterCfgPost = rd32(gUsb.gcc, 0x0f018);

    // 3. Enable all USB30 + QUSB2 branch clocks (verified from mainline gcc-msm8998.c)
    static const uint32_t kBranches[] = {
        0x05018, // GCC_CFG_NOC_USB3_AXI_CBCR
        0x82024, // GCC_AGGRE1_USB3_AXI_CBCR
        0x0f008, // GCC_USB30_MASTER_CBCR
        0x0f00c, // GCC_USB30_SLEEP_CBCR
        0x0f010, // GCC_USB30_MOCK_UTMI_CBCR
        0x6a004, // GCC_USB_PHY_CFG_AHB2PHY_CBCR
        0x88008, // GCC_USB3_CLKREF_EN
        0x88014, // GCC_RX1_USB2_CLKREF_EN
    };
    for (unsigned i = 0; i < sizeof(kBranches) / sizeof(kBranches[0]); ++i) {
        wr32(gUsb.gcc, kBranches[i], rd32(gUsb.gcc, kBranches[i]) | 1u);
    }
    for (unsigned i = 0; i < 1000 && (rd32(gUsb.gcc, 0x0f008) & 0x80000000u); ++i) IODelay(10);
    gUsb.masterCbcr = rd32(gUsb.gcc, 0x0f008);
    IODelay(200);
    return (gUsb.masterCbcr & 1u) != 0;
}

static void initQusb2Phy() {
    // Release TCSR QUSB2 digital clamp (0x01fcb24c)
    if (gUsb.tcsr.va) wr32(gUsb.tcsr, 0x24c, rd32(gUsb.tcsr, 0x24c) & ~1u);

    // Reset QUSB2 PHY via GCC_QUSB2PHY_PRIM_BCR (0x12000)
    wr32(gUsb.gcc, 0x12000, 1u); IODelay(150);
    wr32(gUsb.gcc, 0x12000, 0u); IODelay(150);

    // Per Linux phy-qcom-qusb2.c msm8998_phy_cfg: ONLY BIT(0) is POWER_DOWN;
    // BIT(5) is active-low CLAMP_N_EN and must NOT be cleared!
    wr32(gUsb.qusb2, 0x210, rd32(gUsb.qusb2, 0x210) | 1u);
    IODelay(20);

    // Program QUSB2 PHY v2 init sequence (Android-cheeseburger.dtb + Linux msm8998_init_tbl 0xb4)
    static const struct { uint32_t off; uint32_t val; } kQusb2Seq[] = {
        {0x000, 0x80}, {0x004, 0x13}, {0x18c, 0x7c}, {0x02c, 0x80},
        {0x184, 0x0a}, {0x0b4, 0x19}, {0x21c, 0x9c}, {0x23c, 0xf0}, {0x240, 0x0f},
    };
    for (unsigned i = 0; i < sizeof(kQusb2Seq) / sizeof(kQusb2Seq[0]); ++i) {
        wr32(gUsb.qusb2, kQusb2Seq[i].off, kQusb2Seq[i].val);
    }

    // Clear ONLY POWER_DOWN (BIT(0)) and wait for CORE_READY_STATUS (BIT(0) at 0x1a0)
    wr32(gUsb.qusb2, 0x210, rd32(gUsb.qusb2, 0x210) & ~1u);
    IODelay(200);
    for (unsigned i = 0; i < 100; ++i) {
        gUsb.pllStat = rd32(gUsb.qusb2, 0x1a0);
        if (gUsb.pllStat & 1u) break;
        IODelay(50);
    }
}

static void configureQscratch() {
    // Per ios_sagit DWC3Core.h setPipeClock/setVbusOverride (called after DWC3 reset/halt)
    uint32_t gen = rd32(gUsb.qscratch, 0x08);
    wr32(gUsb.qscratch, 0x08, gen | (1u << 8)); IODelay(100); // PIPE_UTMI_CLK_DIS
    gen = (rd32(gUsb.qscratch, 0x08) & ~((1u << 0) | (1u << 3))) | (1u << 0) | (1u << 3);
    wr32(gUsb.qscratch, 0x08, gen); IODelay(100);
    wr32(gUsb.qscratch, 0x08, rd32(gUsb.qscratch, 0x08) & ~(1u << 8)); IODelay(100);

    uint32_t hs = rd32(gUsb.qscratch, 0x10);
    hs |= (1u << 20) | (1u << 28); // UTMI_OTG_VBUS_VALID | SW_SESSVLD_SEL
    hs &= ~(1u << 17);             // clear FREECLK_SEL
    wr32(gUsb.qscratch, 0x10, hs);

    uint32_t ss = rd32(gUsb.qscratch, 0x30);
    wr32(gUsb.qscratch, 0x30, ss | (1u << 24)); // SSControl.PowerPresent
    IODelay(100);
}

static bool bringUpDwc3() {
    gUsb.stage = 1;
    if (!mapWin(gUsb.gcc, kGccBase, kGccSize) ||
        !mapWin(gUsb.dwc3, kDwc3Base, kDwc3Size) ||
        !mapWin(gUsb.qscratch, kQscratchBase, kQscratchSize) ||
        !mapWin(gUsb.qusb2, kQusb2Base, kQusb2Size)) {
        gUsb.stage = 101;
        return false;
    }
    mapWin(gUsb.tcsr, kTcsrBase, kTcsrSize);

    gUsb.stage = 2;
    if (!enableGccClocks()) {
        gUsb.stage = 102;
        return false;
    }

    // Halt any inherited firmware DMA before asserting GCC_USB_30_BCR (0x0f000)
    gUsb.stage = 3;
    wr32(gUsb.dwc3, kDEVTEN, 0);
    wr32(gUsb.dwc3, kDCTL, rd32(gUsb.dwc3, kDCTL) & ~(1u << 31));
    for (unsigned i = 0; i < 1000 && !(rd32(gUsb.dwc3, kDSTS) & (1u << 22)); ++i) IODelay(10);

    // Full USB30 controller BCR reset + QUSB2 PHY init + BCR release (per ios_sagit USBControllerResources.h)
    gUsb.stage = 4;
    wr32(gUsb.gcc, 0x0f000, 1u);
    IODelay(200);
    initQusb2Phy();
    wr32(gUsb.gcc, 0x0f000, 0u);
    IODelay(200);
    // Re-confirm master clock is running after BCR release
    for (unsigned i = 0; i < 1000 && (rd32(gUsb.gcc, 0x0f008) & 0x80000000u); ++i) IODelay(10);
    gUsb.masterCbcr = rd32(gUsb.gcc, 0x0f008);

    gUsb.gsnpsid = rd32(gUsb.dwc3, kGSNPSID);
    if ((gUsb.gsnpsid >> 16) != 0x5533u) {
        gUsb.stage = 103;
        return false;
    }

    // Switch PIPE clock to UTMI & assert VBUS override right after BCR release (before DCTL.CSFTRST)
    configureQscratch();

    // Allocate 64 KiB physically contiguous, cache-inhibited DMA buffer below 4 GiB
    gUsb.stage = 5;
    gUsb.dmaDesc = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
        kernel_task, kIODirectionInOut | kIOMemoryPhysicallyContiguous, kDmaSize, 0xFFFFF000ULL);
    if (!gUsb.dmaDesc || gUsb.dmaDesc->prepare() != kIOReturnSuccess) {
        gUsb.stage = 105;
        return false;
    }
    // Flush any dirty zero lines from XNU's cacheable linear map before using the NC alias
    if (void *cachedVa = gUsb.dmaDesc->getBytesNoCopy()) {
        uintptr_t p = reinterpret_cast<uintptr_t>(cachedVa);
        for (uint32_t off = 0; off < kDmaSize; off += 64) {
            __asm__ volatile("dc civac, %0" :: "r"(p + off) : "memory");
        }
        __asm__ volatile("dsb sy" ::: "memory");
    }
    gUsb.dmaMap = gUsb.dmaDesc->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapInhibitCache);
    if (!gUsb.dmaMap) {
        gUsb.stage = 106;
        return false;
    }
    gUsb.dmaVa = reinterpret_cast<uint8_t *>(gUsb.dmaMap->getVirtualAddress());
    IOByteCount segLen = 0;
    gUsb.dmaPa = gUsb.dmaDesc->getPhysicalSegment(0, &segLen);
    if (!gUsb.dmaVa || !gUsb.dmaPa || segLen < kDmaSize) {
        gUsb.stage = 107;
        return false;
    }
    bzero(gUsb.dmaVa, kDmaSize);

    // Configure GCTL (Device mode), GUSB2PHYCFG0 (8-bit UTMI TRDTIM=9), GUSB3PIPECTL0, GUCTL1
    gUsb.stage = 6;
    wr32(gUsb.dwc3, kDEVTEN, 0);
    wr32(gUsb.dwc3, kDCTL, rd32(gUsb.dwc3, kDCTL) & ~(1u << 31));
    uint32_t gctl = rd32(gUsb.dwc3, kGCTL);
    gctl &= ~((3u << 12) | (3u << 4) | (1u << 1));
    gctl |= (2u << 12);
    wr32(gUsb.dwc3, kGCTL, gctl);

    uint32_t phy2 = rd32(gUsb.dwc3, kGUSB2PHYCFG0);
    phy2 &= ~((1u << 3) | (1u << 6) | (1u << 8) | (0xfu << 10)); // 8-bit UTMI, clear SUSPHY/ENBLSLPM
    phy2 |= (9u << 10);                                          // USBTRDTIM=9 for 8-bit UTMI
    wr32(gUsb.dwc3, kGUSB2PHYCFG0, phy2);
    gUsb.phy2Cfg = rd32(gUsb.dwc3, kGUSB2PHYCFG0);

    wr32(gUsb.dwc3, kGUSB3PIPECTL0, rd32(gUsb.dwc3, kGUSB3PIPECTL0) & ~(1u << 17));
    wr32(gUsb.dwc3, kGUCTL1, rd32(gUsb.dwc3, kGUCTL1) | (1u << 17)); // disable SS park mode

    // DWC3 Device Soft Reset and wait for Halted
    wr32(gUsb.dwc3, kDCTL, (rd32(gUsb.dwc3, kDCTL) & ~(1u << 31)) | (1u << 30));
    for (unsigned i = 0; i < 5000 && (rd32(gUsb.dwc3, kDCTL) & (1u << 30)); ++i) IODelay(10);
    if (rd32(gUsb.dwc3, kDCTL) & (1u << 30)) {
        gUsb.stage = 108;
        return false;
    }
    for (unsigned i = 0; i < 1000 && !(rd32(gUsb.dwc3, kDSTS) & (1u << 22)); ++i) IODelay(10);

    // Configure EP0 OUT (phys 0) & EP0 IN (phys 1) before installing events/starting (per ios_sagit)
    gUsb.stage = 7;
    depCmd(0, kCmdDepStartCfg, 0, 0, 0, &gUsb.cmdRes[0]);
    depCmd(0, kCmdDepCfg, (0u << 1) | (64u << 3), (1u << 8) | (1u << 10) | (0u << 25), 0, &gUsb.cmdRes[1]);
    depCmd(0, kCmdDepXferCfg, 1, 0, 0, &gUsb.cmdRes[2]);
    depCmd(1, kCmdDepCfg, (0u << 1) | (64u << 3), (1u << 8) | (1u << 10) | (1u << 25), 0, &gUsb.cmdRes[3]);
    depCmd(1, kCmdDepXferCfg, 1, 0, 0, &gUsb.cmdRes[4]);
    wr32(gUsb.dwc3, kDALEPENA, 0x3);

    // Configure Event Buffer 0 (mask GIC IRQ bit 31 since we poll)
    uint64_t evtPa = gUsb.dmaPa + kEvtBufOff;
    wr32(gUsb.dwc3, kGEVNTADRLO0, static_cast<uint32_t>(evtPa & 0xffffffffu));
    wr32(gUsb.dwc3, kGEVNTADRHI0, static_cast<uint32_t>(evtPa >> 32));
    wr32(gUsb.dwc3, kGEVNTSIZ0, kEvtBufBytes | (1u << 31));
    wr32(gUsb.dwc3, kGEVNTCOUNT0, 0);
    gUsb.evtPos = 0;

    // Arm initial EP0 SETUP TRB before RUN_STOP
    armEp0Setup();

    // Configure DCFG: High-Speed (0), Address 0, LPM disabled (MSM8998 LPM erratum)
    uint32_t dcfg = rd32(gUsb.dwc3, kDCFG);
    dcfg &= ~(7u | (0x7fu << 3) | (1u << 22));
    wr32(gUsb.dwc3, kDCFG, dcfg);

    // Enable Device Events (per ios_sagit DWC3Core.h)
    wr32(gUsb.dwc3, kDEVTEN, (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 6) | (1u << 9) | (1u << 11));

    // Start controller (DCTL.RUN_STOP) and wait for DEVCTRLHLT to clear
    wr32(gUsb.dwc3, kDCTL, rd32(gUsb.dwc3, kDCTL) | (1u << 31));
    for (unsigned i = 0; i < 1000 && (rd32(gUsb.dwc3, kDSTS) & (1u << 22)); ++i) IODelay(10);
    gUsb.stage = 9;
    return true;
}

static void usbWorker(void *, wait_result_t) {
    IOSleep(2000);
    bool ok = bringUpDwc3();
    updateRow();
    IOLog("CB %s (ok=%d)\n", cheeseburger_usb_row, ok ? 1 : 0);
    IOLog("CB %s\n", cheeseburger_usb_diag);
    if (!ok) {
        thread_terminate(current_thread());
        return;
    }

    uint32_t tick = 0;
    constexpr uint32_t kEnumTimeoutTicks = 300000; // 5 minutes (1 ms per tick)
    for (;;) {
        uint32_t cnt = rd32(gUsb.dwc3, kGEVNTCOUNT0) & 0xfffcu;
        if (cnt > 0) {
            uint32_t *evBuf = reinterpret_cast<uint32_t *>(gUsb.dmaVa + kEvtBufOff);
            for (uint32_t off = 0; off < cnt; off += 4) {
                uint32_t idx = (gUsb.evtPos / 4) % (kEvtBufBytes / 4);
                uint32_t ev = evBuf[idx];
                gUsb.evtPos = (gUsb.evtPos + 4) % kEvtBufBytes;
                processEvent(ev);
            }
            wr32(gUsb.dwc3, kGEVNTCOUNT0, cnt);
            pumpBulkIn();
        }
        if ((++tick % 500) == 0) updateRow();
        if (!gUsb.configured && tick >= kEnumTimeoutTicks) {
            gUsb.stage = 99;
            wr32(gUsb.dwc3, kDCTL, rd32(gUsb.dwc3, kDCTL) & ~(1u << 31));
            updateRow();
            IOLog("CB USB enum timeout (300s); stopping worker (%s)\n", cheeseburger_usb_row);
            thread_terminate(current_thread());
            return;
        }
        IOSleep(1);
    }
}

} // namespace

extern "C" void cheeseburger_usb_probe(void) {
    unsigned en = 0;
    if (!PE_parse_boot_argn("cb-usb", &en, sizeof(en)) || !en) return;
    thread_t t = nullptr;
    if (kernel_thread_start(usbWorker, nullptr, &t) == KERN_SUCCESS) {
        thread_deallocate(t);
    }
}
