// SPDX-License-Identifier: BSD-2-Clause-Patent
// Minimal in-kernel Qualcomm QRTR RMTFS service (QMI_RMTFS_SERVICE_ID = 14, v1/0)
// aligned with upstream linux-msm/rmtfs wire protocol (qmi_rmtfs.qmi / rmtfs.c / storage.c).
// Serves OnePlus 5 (cheeseburger) modem EFS partitions (modemst1, modemst2, fsg, fsc on UFS LUN 5;
// oem_stanvbk, oem_dycnvbk on UFS LUN 0) read-only from flash so MPSS finishes EFS init and boots
// the WCN3990 WLAN User PD (advertising WLFW 0x45).
#pragma once
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

extern "C" int native_ufs_read_lun_4k(uint8_t lun, uint64_t lba, uint32_t blocks, void *dst);
extern "C" void cheeseburger_bootlog_step(const char *) __attribute__((weak_import));

namespace CbRmtfs {

constexpr uint32_t kLocalNode     = 1u;
constexpr uint32_t kQrtrNodeBcast = 0xffffffffu;
constexpr uint32_t kQrtrPortCtrl  = 0xfffffffeu;
constexpr uint32_t kRmtfsService  = 14u;   // QMI_RMTFS_SERVICE_ID (0x0e)
constexpr uint32_t kRmtfsInstance = 1u;    // version=1, instance=0 -> (0 << 8) | 1
constexpr uint32_t kRmtfsPort     = 0x5010u;

constexpr uint32_t kQrtrTypeData      = 1u;
constexpr uint32_t kQrtrTypeHello     = 2u;
constexpr uint32_t kQrtrTypeNewServer = 4u;
constexpr uint32_t kQrtrTypeDelClient = 6u;
constexpr uint32_t kQrtrTypeResumeTx  = 7u;
constexpr uint32_t kQrtrTypePing      = 9u;
constexpr uint32_t kQrtrTypeNewLookup = 10u;

constexpr uint8_t  kQmiReq  = 0u;
constexpr uint8_t  kQmiResp = 2u;

constexpr uint16_t kMsgOpen        = 1u;
constexpr uint16_t kMsgClose       = 2u;
constexpr uint16_t kMsgRwIovec     = 3u;
constexpr uint16_t kMsgAllocBuff   = 4u;
constexpr uint16_t kMsgGetDevError = 5u;

constexpr uint64_t kRmtfsPhys      = 0x94800000ULL; // 2 MiB-aligned no-map slot in unused pil_slpi_region (0x94700000..0x95600000)
constexpr size_t   kRmtfsMemSize   = 2u * 1024u * 1024u; // 2 MiB contiguous no-map DMA window
constexpr uint32_t kSectorSize     = 512u;

struct Caller {
    bool     used;
    uint32_t id;
    uint8_t  lun;
    uint64_t startByte;
    uint64_t sizeBytes;
    char     label[24];
};

struct Server {
    int (*glinkTx)(const void *pkt, size_t len) = nullptr;
    int (*scmAssign)(uint64_t pa, size_t sz, uint64_t *srcvm,
                     const int *dstVmids, const int *dstPerms, unsigned int dstCnt) = nullptr;
    void (*logf)(int lvl, const char *fmt, ...) = nullptr;

    IOMemoryMap *dmaMap = nullptr;
    uint8_t *dmaVa = nullptr;
    uint64_t dmaPa = 0;
    uint64_t dmaOwner = 0;
    bool     dmaAssigned = false;

    Caller callers[10] = {};
    uint32_t nextCallerId = 1;
    bool published = false;

    // Telemetry counters
    uint32_t openCnt = 0;
    uint32_t allocCnt = 0;
    uint32_t iovecCnt = 0;
    uint32_t errCnt = 0;

    static inline uint16_t rd16le(const uint8_t *p) {
        return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
    }
    static inline uint32_t rd32le(const uint8_t *p) {
        return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
    }
    static inline uint64_t rd64le(const uint8_t *p) {
        return uint64_t(rd32le(p)) | (uint64_t(rd32le(p + 4)) << 32);
    }
    static inline void put16le(uint8_t *p, uint16_t v) {
        p[0] = uint8_t(v); p[1] = uint8_t(v >> 8);
    }
    static inline void put32le(uint8_t *p, uint32_t v) {
        p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
    }
    static inline void put64le(uint8_t *p, uint64_t v) {
        put32le(p, uint32_t(v)); put32le(p + 4, uint32_t(v >> 32));
    }

    bool sendQrtrV1(uint32_t type, uint32_t sn, uint32_t sp, uint32_t dn, uint32_t dp,
                    const void *payload, size_t len) {
        if (!glinkTx) return false;
        size_t padded = (len + 3u) & ~size_t(3u);
        size_t total = 32u + padded;
        uint8_t *buf = static_cast<uint8_t *>(IOMalloc(total));
        if (!buf) return false;
        memset(buf, 0, total);
        put32le(buf + 0, 1u);
        put32le(buf + 4, type);
        put32le(buf + 8, sn);
        put32le(buf + 12, sp);
        put32le(buf + 16, 0u);
        put32le(buf + 20, uint32_t(len));
        put32le(buf + 24, dn);
        put32le(buf + 28, dp);
        if (payload && len) memcpy(buf + 32, payload, len);
        int rc = glinkTx(buf, total);
        IOFree(buf, total);
        return rc == 0;
    }

    void publish(uint32_t dstNode = 0u, bool force = false) {
        if ((!force && published) || !glinkTx) return;
        published = true;
        uint8_t ctrl[20] = {};
        put32le(ctrl + 0, kQrtrTypeNewServer);
        put32le(ctrl + 4, kRmtfsService);
        put32le(ctrl + 8, kRmtfsInstance);
        put32le(ctrl + 12, kLocalNode);
        put32le(ctrl + 16, kRmtfsPort);
        sendQrtrV1(kQrtrTypeNewServer, kLocalNode, kQrtrPortCtrl,
                   dstNode, kQrtrPortCtrl, ctrl, sizeof(ctrl));
        if (logf) logf(6, "rmtfs: published svc=14 inst=1 port=0x%x -> node %u", kRmtfsPort, dstNode);
    }

    bool ensureDma() {
        if (dmaVa && dmaPa && dmaAssigned) return true;
        if (!dmaMap) {
            IODeviceMemory *m = IODeviceMemory::withRange(kRmtfsPhys, kRmtfsMemSize);
            dmaMap = m ? m->map(kIOMapAnywhere | kIOMapWriteCombineCache) : nullptr;
            OSSafeReleaseNULL(m);
            if (!dmaMap) {
                if (logf) logf(3, "rmtfs: no-map DMA window 0x%llx map failed", kRmtfsPhys);
                return false;
            }
            dmaVa = reinterpret_cast<uint8_t *>(dmaMap->getVirtualAddress());
            dmaPa = kRmtfsPhys;
            if (!dmaVa) return false;
            memset(dmaVa, 0, kRmtfsMemSize);
            __asm__ volatile("dsb sy" ::: "memory");
            dmaOwner = (1ULL << 3); // VMID_HLOS
        }
        if (!dmaAssigned && scmAssign) {
            const int dstVmids[2] = { 3, 15 }; // VMID_HLOS, VMID_MSS_MSA
            const int dstPerms[2] = { 6, 6 };  // RW | RW
            int rc = scmAssign(dmaPa, kRmtfsMemSize, &dmaOwner, dstVmids, dstPerms, 2);
            if (rc != 0) {
                if (logf) logf(3, "rmtfs: SCM assign pa=0x%llx failed rc=%d", dmaPa, rc);
                return false;
            }
            dmaAssigned = true;
            if (logf) logf(6, "rmtfs: DMA ready pa=0x%llx sz=0x%zx (no-map WC)", dmaPa, kRmtfsMemSize);
        }
        return dmaVa && dmaPa && dmaAssigned;
    }

    static bool matchPartName(const uint8_t *utf16le, const char *ascii) {
        size_t i = 0;
        for (; i < 36 && ascii[i]; ++i) {
            uint16_t ch = rd16le(utf16le + i * 2);
            if (ch != uint16_t(uint8_t(ascii[i]))) return false;
        }
        return rd16le(utf16le + i * 2) == 0;
    }

    bool findGptPartition(uint8_t lun, const char *label, uint64_t *outStartByte, uint64_t *outSizeBytes) {
        uint8_t *blk = static_cast<uint8_t *>(IOMalloc(4096));
        if (!blk) return false;
        bool found = false;
        if (native_ufs_read_lun_4k(lun, 1, 1, blk) != 0 && memcmp(blk, "EFI PART", 8) == 0) {
            uint64_t entLba = rd64le(blk + 72);
            uint32_t numEnt = rd32le(blk + 80);
            uint32_t entSz  = rd32le(blk + 84);
            if (entSz >= 128 && entSz <= 512 && numEnt <= 256) {
                uint32_t perBlk = 4096u / entSz;
                uint32_t blks = (numEnt + perBlk - 1u) / perBlk;
                for (uint32_t b = 0; b < blks && !found; ++b) {
                    if (native_ufs_read_lun_4k(lun, entLba + b, 1, blk) == 0) break;
                    for (uint32_t e = 0; e < perBlk && (b * perBlk + e) < numEnt; ++e) {
                        const uint8_t *ent = blk + e * entSz;
                        uint64_t firstLba = rd64le(ent + 32);
                        uint64_t lastLba  = rd64le(ent + 40);
                        if (!firstLba || lastLba < firstLba) continue;
                        if (matchPartName(ent + 56, label)) {
                            *outStartByte = firstLba * 4096ULL;
                            *outSizeBytes = (lastLba - firstLba + 1ULL) * 4096ULL;
                            found = true;
                            break;
                        }
                    }
                }
            }
        }
        IOFree(blk, 4096);
        return found;
    }

    static void mapPathToPartition(const char *path, const char **outLabel, uint8_t *outLun) {
        if (strcmp(path, "/boot/modem_fs1") == 0)         { *outLabel = "modemst1";    *outLun = 5; return; }
        if (strcmp(path, "/boot/modem_fs2") == 0)         { *outLabel = "modemst2";    *outLun = 5; return; }
        if (strcmp(path, "/boot/modem_fsg") == 0)         { *outLabel = "fsg";         *outLun = 5; return; }
        if (strcmp(path, "/boot/modem_fsc") == 0)         { *outLabel = "fsc";         *outLun = 5; return; }
        if (strcmp(path, "/oem/nvbk/static") == 0 ||
            strcmp(path, "/oppo/oem_partion") == 0)       { *outLabel = "oem_stanvbk"; *outLun = 0; return; }
        if (strcmp(path, "/oem/nvbk/dynamic") == 0)       { *outLabel = "oem_dycnvbk"; *outLun = 0; return; }
        *outLabel = nullptr;
        *outLun = 0;
    }

    Caller *findCaller(uint32_t id) {
        for (int i = 0; i < 10; ++i) {
            if (callers[i].used && callers[i].id == id) return &callers[i];
        }
        return nullptr;
    }

    void sendQmiResp(uint32_t dn, uint32_t dp, uint16_t txn, uint16_t msgId,
                     uint16_t res, uint16_t err, const uint8_t *optTlv, size_t optLen) {
        uint8_t msg[64] = {};
        size_t tlvLen = 7u + optLen; // TLV 2 (3B hdr + 4B qmi_result) + optional TLV
        msg[0] = kQmiResp;
        put16le(msg + 1, txn);
        put16le(msg + 3, msgId);
        put16le(msg + 5, uint16_t(tlvLen));
        // TLV 2: qmi_result
        msg[7] = 2u;
        put16le(msg + 8, 4u);
        put16le(msg + 10, res);
        put16le(msg + 12, err);
        if (optTlv && optLen && 14u + optLen <= sizeof(msg)) {
            memcpy(msg + 14, optTlv, optLen);
        }
        sendQrtrV1(kQrtrTypeData, kLocalNode, kRmtfsPort, dn, dp, msg, 7u + tlvLen);
    }

    void handleOpen(uint32_t sn, uint32_t sp, uint16_t txn, const uint8_t *tlv, size_t tlvLen) {
        char path[128] = {};
        size_t pos = 0;
        while (pos + 3 <= tlvLen) {
            uint8_t tag = tlv[pos];
            uint16_t l = rd16le(tlv + pos + 1);
            pos += 3;
            if (pos + l > tlvLen) break;
            if (tag == 1u) {
                size_t cp = l < sizeof(path) - 1 ? l : sizeof(path) - 1;
                memcpy(path, tlv + pos, cp);
                path[cp] = 0;
            }
            pos += l;
        }
        const char *label = nullptr;
        uint8_t lun = 5;
        mapPathToPartition(path, &label, &lun);
        uint64_t startB = 0, sizeB = 0;
        bool ok = label && findGptPartition(lun, label, &startB, &sizeB);
        Caller *slot = nullptr;
        if (ok) {
            for (int i = 0; i < 10; ++i) {
                if (!callers[i].used) { slot = &callers[i]; break; }
            }
        }
        if (!ok || !slot) {
            errCnt++;
            if (logf) logf(4, "rmtfs: OPEN '%s' -> NOT FOUND", path);
            sendQmiResp(sn, sp, txn, kMsgOpen, 1u, 1u, nullptr, 0);
            return;
        }
        slot->used = true;
        slot->id = nextCallerId++;
        slot->lun = lun;
        slot->startByte = startB;
        slot->sizeBytes = sizeB;
        snprintf(slot->label, sizeof(slot->label), "%s", label);
        openCnt++;
        if (logf) logf(6, "rmtfs: OPEN '%s' -> id=%u (%s lun=%u sz=%llu)", path, slot->id, label, lun, sizeB);
        uint8_t opt[7] = {};
        opt[0] = 0x10u;
        put16le(opt + 1, 4u);
        put32le(opt + 3, slot->id);
        sendQmiResp(sn, sp, txn, kMsgOpen, 0u, 0u, opt, sizeof(opt));
    }

    void handleClose(uint32_t sn, uint32_t sp, uint16_t txn, const uint8_t *tlv, size_t tlvLen) {
        uint32_t cid = 0;
        size_t pos = 0;
        while (pos + 3 <= tlvLen) {
            uint8_t tag = tlv[pos];
            uint16_t l = rd16le(tlv + pos + 1);
            pos += 3;
            if (pos + l > tlvLen) break;
            if (tag == 1u && l >= 4) cid = rd32le(tlv + pos);
            pos += l;
        }
        if (Caller *c = findCaller(cid)) c->used = false;
        sendQmiResp(sn, sp, txn, kMsgClose, 0u, 0u, nullptr, 0);
    }

    void handleAlloc(uint32_t sn, uint32_t sp, uint16_t txn, const uint8_t *tlv, size_t tlvLen) {
        uint32_t cid = 0, reqSz = 0;
        size_t pos = 0;
        while (pos + 3 <= tlvLen) {
            uint8_t tag = tlv[pos];
            uint16_t l = rd16le(tlv + pos + 1);
            pos += 3;
            if (pos + l > tlvLen) break;
            if (tag == 1u && l >= 4) cid = rd32le(tlv + pos);
            else if (tag == 2u && l >= 4) reqSz = rd32le(tlv + pos);
            pos += l;
        }
        if (reqSz > kRmtfsMemSize || !ensureDma()) {
            errCnt++;
            if (logf) logf(4, "rmtfs: ALLOC cid=%u sz=%u FAILED", cid, reqSz);
            sendQmiResp(sn, sp, txn, kMsgAllocBuff, 1u, 1u, nullptr, 0);
            return;
        }
        allocCnt++;
        if (logf) logf(6, "rmtfs: ALLOC cid=%u sz=%u -> pa=0x%llx", cid, reqSz, dmaPa);
        uint8_t opt[11] = {};
        opt[0] = 0x10u;
        put16le(opt + 1, 8u);
        put64le(opt + 3, dmaPa);
        sendQmiResp(sn, sp, txn, kMsgAllocBuff, 0u, 0u, opt, sizeof(opt));
    }

    void handleDevError(uint32_t sn, uint32_t sp, uint16_t txn) {
        uint8_t opt[4] = {};
        opt[0] = 0x10u;
        put16le(opt + 1, 1u);
        opt[3] = 0u;
        sendQmiResp(sn, sp, txn, kMsgGetDevError, 0u, 0u, opt, sizeof(opt));
    }

    void handleIovec(uint32_t sn, uint32_t sp, uint16_t txn, const uint8_t *tlv, size_t tlvLen) {
        uint32_t cid = 0;
        uint8_t dir = 0;
        const uint8_t *ioPtr = nullptr;
        uint8_t ioCnt = 0;
        size_t pos = 0;
        while (pos + 3 <= tlvLen) {
            uint8_t tag = tlv[pos];
            uint16_t l = rd16le(tlv + pos + 1);
            pos += 3;
            if (pos + l > tlvLen) break;
            if (tag == 1u && l >= 4) cid = rd32le(tlv + pos);
            else if (tag == 2u && l >= 1) dir = tlv[pos];
            else if (tag == 3u && l >= 1) {
                ioCnt = tlv[pos];
                if (1u + size_t(ioCnt) * 12u <= l) ioPtr = tlv + pos + 1;
            }
            pos += l;
        }
        Caller *c = findCaller(cid);
        if (!c || !ioPtr || !ensureDma()) {
            errCnt++;
            sendQmiResp(sn, sp, txn, kMsgRwIovec, 1u, 1u, nullptr, 0);
            return;
        }
        bool ok = true;
        if (dir == 0u) {
            // Read from UFS LUN into rmtfs DMA buffer
            uint8_t *blk = static_cast<uint8_t *>(IOMalloc(4096));
            if (!blk) {
                ok = false;
            } else {
                uint64_t cachedLba = UINT64_MAX;
                for (uint8_t i = 0; i < ioCnt && ok; ++i) {
                    uint32_t secAddr = rd32le(ioPtr + i * 12 + 0);
                    uint32_t physOff = rd32le(ioPtr + i * 12 + 4);
                    uint32_t numSec  = rd32le(ioPtr + i * 12 + 8);
                    uint64_t relBase = (uint64_t(physOff) >= dmaPa) ? (uint64_t(physOff) - dmaPa) : uint64_t(physOff);
                    for (uint32_t s = 0; s < numSec; ++s) {
                        uint64_t byteOff = uint64_t(secAddr + s) * kSectorSize;
                        uint64_t dstOff  = relBase + uint64_t(s) * kSectorSize;
                        if (dstOff + kSectorSize > kRmtfsMemSize) { ok = false; break; }
                        if (byteOff + kSectorSize > c->sizeBytes) {
                            memset(dmaVa + dstOff, 0, kSectorSize);
                            continue;
                        }
                        uint64_t absByte = c->startByte + byteOff;
                        uint64_t lba4k = absByte / 4096ULL;
                        uint32_t inBlk = uint32_t(absByte % 4096ULL);
                        if (lba4k != cachedLba) {
                            if (native_ufs_read_lun_4k(c->lun, lba4k, 1, blk) == 0) { ok = false; break; }
                            cachedLba = lba4k;
                        }
                        memcpy(dmaVa + dstOff, blk + inBlk, kSectorSize);
                    }
                }
                IOFree(blk, 4096);
                __asm__ volatile("dsb sy" ::: "memory");
            }
        }
        // dir == 1 (write): acknowledge cleanly without modifying flash (read-only EFS protection)
        iovecCnt++;
        if (iovecCnt <= 8 && logf) {
            logf(6, "rmtfs: IOVEC cid=%u (%s) dir=%u cnt=%u ok=%d", cid, c->label, dir, ioCnt, ok ? 1 : 0);
        }
        if (!ok) errCnt++;
        sendQmiResp(sn, sp, txn, kMsgRwIovec, ok ? 0u : 1u, ok ? 0u : 1u, nullptr, 0);
    }

    // Returns true if consumed (do not forward to nw_qrtr_rx)
    bool interceptRx(const void *pkt, size_t len) {
        const uint8_t *b = static_cast<const uint8_t *>(pkt);
        if (!b || len < 16) return false;
        uint32_t ver = b[0], type = 0, sn = 0, sp = 0, dn = 0, dp = 0, psz = 0, confirm = 0;
        size_t hl = 0;
        if (ver == 1 && len >= 32) {
            hl = 32;
            type = rd32le(b + 4); sn = rd32le(b + 8); sp = rd32le(b + 12);
            confirm = rd32le(b + 16); psz = rd32le(b + 20);
            dn = rd32le(b + 24); dp = rd32le(b + 28);
        } else if (ver == 3 && len >= 16) {
            hl = 16 + b[3];
            type = b[1]; confirm = b[2] & 1u; psz = rd32le(b + 4);
            sn = rd16le(b + 8); sp = rd16le(b + 10);
            dn = rd16le(b + 12); dp = rd16le(b + 14);
        } else {
            return false;
        }
        if (type == kQrtrTypeHello || type == kQrtrTypePing || type == kQrtrTypeNewLookup) {
            publish(sn, true);
            return false;
        }
        if (type != kQrtrTypeData || dp != kRmtfsPort)
            return false;
        if (hl + psz > len || psz < 7)
            return true;

        if (confirm) {
            uint8_t r[20] = {};
            put32le(r + 0, kQrtrTypeResumeTx);
            put32le(r + 4, dn);
            put32le(r + 8, dp);
            sendQrtrV1(kQrtrTypeResumeTx, kLocalNode, kQrtrPortCtrl, sn, kQrtrPortCtrl, r, sizeof(r));
        }

        const uint8_t *qmi = b + hl;
        uint8_t  qtype = qmi[0];
        uint16_t txn   = rd16le(qmi + 1);
        uint16_t msgId = rd16le(qmi + 3);
        uint16_t tlen  = rd16le(qmi + 5);
        if (logf && (msgId != kMsgRwIovec || iovecCnt < 4)) {
            logf(6, "rmtfs: rx qt=%u id=%u txn=%u len=%u cfm=%u from %u:%x", qtype, msgId, txn, tlen, confirm, sn, sp);
        }
        if (qtype != kQmiReq || 7u + tlen > psz)
            return true;

        const uint8_t *tlv = qmi + 7;
        switch (msgId) {
        case kMsgOpen:
            if (&cheeseburger_bootlog_step) cheeseburger_bootlog_step("rmt-rx-open");
            handleOpen(sn, sp, txn, tlv, tlen);
            break;
        case kMsgClose:
            handleClose(sn, sp, txn, tlv, tlen);
            break;
        case kMsgRwIovec:
            if (iovecCnt == 0 && &cheeseburger_bootlog_step) cheeseburger_bootlog_step("rmt-rx-io");
            handleIovec(sn, sp, txn, tlv, tlen);
            break;
        case kMsgAllocBuff:
            if (&cheeseburger_bootlog_step) cheeseburger_bootlog_step("rmt-rx-alloc");
            handleAlloc(sn, sp, txn, tlv, tlen);
            break;
        case kMsgGetDevError:
            handleDevError(sn, sp, txn);
            break;
        default:
            errCnt++;
            sendQmiResp(sn, sp, txn, msgId, 1u, 2u, nullptr, 0);
            break;
        }
        return true;
    }
};

} // namespace CbRmtfs
