// SPDX-License-Identifier: BSD-2-Clause-Patent
// Minimal in-kernel Qualcomm QRTR TFTP server (tqftpserv, service 4096) for MSM8998 MPSS.
// Serves firmware files (notably image/wlanmdsp.mbn, 3.2 MiB) from UFS LUN 4 "modem" FAT16
// over the live APSS<->MPSS SMEM GLINK "IPCRTR" channel so MPSS boots WCN3990 WLAN User PD
// and advertises WLFW QMI service (0x45).
#pragma once
#include <IOKit/IOLib.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include "CheeseburgerModemFat.h"

namespace CbTqftp {

constexpr uint32_t kLocalNode     = 1u;
constexpr uint32_t kModemNode     = 0u;
constexpr uint32_t kQrtrNodeBcast = 0xffffffffu;
constexpr uint32_t kQrtrPortCtrl  = 0xfffffffeu;
constexpr uint32_t kTqftpService  = 4096u; // 0x1000
constexpr uint32_t kTqftpPort     = 0x5000u;
constexpr uint32_t kTqftpXferPort = 0x5001u;

constexpr uint32_t kQrtrTypeData      = 1u;
constexpr uint32_t kQrtrTypeHello     = 2u;
constexpr uint32_t kQrtrTypeNewServer = 4u;
constexpr uint32_t kQrtrTypeDelClient = 6u;
constexpr uint32_t kQrtrTypeResumeTx  = 7u;
constexpr uint32_t kQrtrTypePing      = 9u;
constexpr uint32_t kQrtrTypeNewLookup = 10u;

struct Server {
    int (*glinkTx)(const void *pkt, size_t len) = nullptr;
    void (*logf)(int lvl, const char *fmt, ...) = nullptr;

    CbModemFat::Reader *fat = nullptr;
    bool fatMounted = false;
    bool published = false;

    // Concurrent TFTP read sessions (MPSS WLAN PD loader and MCFG thread overlap!)
    static constexpr int kMaxSessions = 4;
    struct Session {
        bool active = false;
        uint8_t *fileBuf = nullptr;
        size_t fileBufCap = 0;
        size_t fileSz = 0;
        uint32_t peerNode = 0;
        uint32_t peerPort = 0;
        uint32_t localPort = 0;
        uint32_t blkSize = 512;
        uint16_t curBlock = 0;
        uint32_t seq = 0;
        char curName[64] = {};
    };
    Session sessions[kMaxSessions] = {};
    uint32_t sessionSeq = 0;

    bool hasActiveSession() const {
        for (int i = 0; i < kMaxSessions; ++i) {
            if (sessions[i].active) return true;
        }
        return false;
    }

    // In-memory /readwrite/ store (so WRQ->RRQ round-trips like server_check.txt & mcfg.tmp succeed)
    struct RwFile {
        bool used = false;
        char path[96] = {};
        uint8_t data[4096] = {};
        size_t len = 0;
    };
    RwFile rwFiles[4] = {};
    int wrqSlot = -1;
    uint32_t wrqNode = 0;
    uint32_t wrqPort = 0;
    uint32_t wrqBlk = 512;

    // Telemetry counters
    uint32_t pubCnt = 0;
    uint32_t rrqCnt = 0;
    uint32_t doneCnt = 0;
    uint32_t errCnt = 0;

    int findRwFile(const char *path) const {
        for (int i = 0; i < 4; ++i) {
            if (rwFiles[i].used && strcmp(rwFiles[i].path, path) == 0) return i;
        }
        return -1;
    }

    int allocRwFile(const char *path) {
        int idx = findRwFile(path);
        if (idx >= 0) { rwFiles[idx].len = 0; return idx; }
        for (int i = 0; i < 4; ++i) {
            if (!rwFiles[i].used) {
                rwFiles[i].used = true;
                snprintf(rwFiles[i].path, sizeof(rwFiles[i].path), "%s", path);
                rwFiles[i].len = 0;
                return i;
            }
        }
        // Overwrite oldest slot 0 if full
        rwFiles[0].used = true;
        snprintf(rwFiles[0].path, sizeof(rwFiles[0].path), "%s", path);
        rwFiles[0].len = 0;
        return 0;
    }

    static const char *stripReadonlyPrefix(const char *path) {
        static const char *const kPrefixes[] = {
            "/readonly/firmware/",
            "/readonly/vendor/firmware_mnt/",
            "/readonly/vendor/firmware/",
            "/readonly/",
        };
        for (const char *pfx : kPrefixes) {
            size_t n = strlen(pfx);
            if (strncmp(path, pfx, n) == 0) return path + n;
        }
        return nullptr;
    }

    static inline uint16_t rd16le(const uint8_t *p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }
    static inline uint32_t rd32le(const uint8_t *p) {
        return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
    }
    static inline uint16_t rd16be(const uint8_t *p) { return (uint16_t(p[0]) << 8) | uint16_t(p[1]); }
    static inline void put32le(uint8_t *p, uint32_t v) {
        p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
    }
    static inline void put16be(uint8_t *p, uint16_t v) { p[0] = uint8_t(v >> 8); p[1] = uint8_t(v); }

    bool sendQrtrV1(uint32_t type, uint32_t sn, uint32_t sp, uint32_t dn, uint32_t dp,
                    const void *payload, size_t len) {
        if (!glinkTx) return false;
        size_t padded = (len + 3u) & ~size_t(3u);
        size_t total = 32u + padded;
        uint8_t *buf = static_cast<uint8_t *>(IOMalloc(total));
        if (!buf) return false;
        memset(buf, 0, total);
        put32le(buf + 0, 1u); // QRTR_PROTO_VER_1
        put32le(buf + 4, type);
        put32le(buf + 8, sn);
        put32le(buf + 12, sp);
        put32le(buf + 16, 0u); // confirm_rx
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
        pubCnt++;
        // Announce tqftpserv (service=4096, instance=1) directly to peer node control port on HELLO
        uint8_t ctrl[20] = {};
        put32le(ctrl + 0, kQrtrTypeNewServer);
        put32le(ctrl + 4, kTqftpService);
        put32le(ctrl + 8, 1u);
        put32le(ctrl + 12, kLocalNode);
        put32le(ctrl + 16, kTqftpPort);
        sendQrtrV1(kQrtrTypeNewServer, kLocalNode, kQrtrPortCtrl,
                   dstNode, kQrtrPortCtrl, ctrl, sizeof(ctrl));
        if (logf) logf(6, "tqftp: published svc=4096 port=0x%x -> node %u (pub#%u)", kTqftpPort, dstNode, pubCnt);
    }

    void closeSession(Session &s) {
        if (s.fileBuf) {
            IOFree(s.fileBuf, s.fileBufCap);
            s.fileBuf = nullptr;
            s.fileBufCap = 0;
        }
        s.fileSz = 0;
        s.active = false;
        s.curBlock = 0;
        s.peerNode = 0;
        s.peerPort = 0;
    }

    Session *findSession(uint32_t sn, uint32_t sp, uint32_t dp) {
        for (int i = 0; i < kMaxSessions; ++i) {
            Session &s = sessions[i];
            if (s.active && s.peerNode == sn && s.peerPort == sp &&
                (dp == 0u || s.localPort == dp)) {
                return &s;
            }
        }
        return nullptr;
    }

    Session &allocSession(uint32_t sn, uint32_t sp) {
        if (Session *existing = findSession(sn, sp, 0u)) {
            closeSession(*existing);
            return *existing;
        }
        int pick = -1;
        uint32_t oldestSeq = 0xffffffffu;
        for (int i = 0; i < kMaxSessions; ++i) {
            if (!sessions[i].active) { pick = i; break; }
            if (sessions[i].seq < oldestSeq) { oldestSeq = sessions[i].seq; pick = i; }
        }
        if (pick < 0) pick = 0;
        closeSession(sessions[pick]);
        sessions[pick].localPort = kTqftpXferPort + uint32_t(pick);
        sessions[pick].seq = ++sessionSeq;
        return sessions[pick];
    }

    void sendError(uint32_t dn, uint32_t dp, uint32_t sp, uint16_t code, const char *msg) {
        uint8_t pkt[96] = {};
        put16be(pkt + 0, 5u); // TFTP ERROR
        put16be(pkt + 2, code);
        size_t mlen = msg ? strlen(msg) : 0;
        if (mlen > sizeof(pkt) - 5) mlen = sizeof(pkt) - 5;
        if (mlen) memcpy(pkt + 4, msg, mlen);
        pkt[4 + mlen] = 0;
        sendQrtrV1(kQrtrTypeData, kLocalNode, sp, dn, dp, pkt, 5u + mlen);
        errCnt++;
    }

    void sendDataBlock(Session &s, uint16_t blk) {
        if (!s.active || !s.fileBuf) return;
        size_t off = size_t(blk - 1u) * s.blkSize;
        size_t rem = (off < s.fileSz) ? (s.fileSz - off) : 0;
        size_t chunk = rem > s.blkSize ? s.blkSize : rem;
        size_t pktLen = 4u + chunk;
        uint8_t *pkt = static_cast<uint8_t *>(IOMalloc(pktLen));
        if (!pkt) return;
        put16be(pkt + 0, 3u); // TFTP DATA
        put16be(pkt + 2, blk);
        if (chunk) memcpy(pkt + 4, s.fileBuf + off, chunk);
        s.curBlock = blk;
        sendQrtrV1(kQrtrTypeData, kLocalNode, s.localPort, s.peerNode, s.peerPort, pkt, pktLen);
        IOFree(pkt, pktLen);
    }

    bool ensureFat() {
        if (fatMounted) return true;
        if (!fat) {
            fat = static_cast<CbModemFat::Reader *>(IOMalloc(sizeof(CbModemFat::Reader)));
            if (!fat) return false;
            memset(fat, 0, sizeof(CbModemFat::Reader));
        }
        fatMounted = fat->mount(4);
        return fatMounted;
    }

    static bool eqNoCase(const char *a, const char *b) {
        while (*a && *b) {
            char ca = (*a >= 'A' && *a <= 'Z') ? char(*a + 32) : *a;
            char cb = (*b >= 'A' && *b <= 'Z') ? char(*b + 32) : *b;
            if (ca != cb) return false;
            ++a; ++b;
        }
        return *a == 0 && *b == 0;
    }

    static uint32_t parseU32(const char *s) {
        uint32_t v = 0;
        while (*s >= '0' && *s <= '9') { v = v * 10u + uint32_t(*s - '0'); ++s; }
        return v;
    }

    void handleRrq(uint32_t sn, uint32_t sp, const uint8_t *pl, size_t len) {
        rrqCnt++;
        // Parse filename\0mode\0[opt\0val\0...]
        size_t pos = 2;
        if (pos >= len) { sendError(sn, sp, kTqftpPort, 4, "bad rrq"); return; }
        const char *path = reinterpret_cast<const char *>(pl + pos);
        size_t plen = strnlen(path, len - pos);
        pos += plen + 1;
        if (pos >= len) { sendError(sn, sp, kTqftpPort, 4, "no mode"); return; }
        const char *mode = reinterpret_cast<const char *>(pl + pos);
        pos += strnlen(mode, len - pos) + 1;

        // Parse optional RFC 2347 + linux-msm/tqftpserv options
        uint32_t reqBlk = 512, reqTimeout = 1000, reqRsize = 0, reqSeek = 0;
        bool wantBlk = false, wantTsize = false, wantWsize = false;
        bool wantTimeout = false, wantRsize = false, wantSeek = false;
        while (pos < len) {
            const char *opt = reinterpret_cast<const char *>(pl + pos);
            size_t olen = strnlen(opt, len - pos);
            pos += olen + 1;
            if (!olen || pos >= len) break;
            const char *val = reinterpret_cast<const char *>(pl + pos);
            size_t vlen = strnlen(val, len - pos);
            pos += vlen + 1;
            if (eqNoCase(opt, "blksize")) {
                uint32_t b = parseU32(val);
                if (b >= 64) { reqBlk = b > 4096u ? 4096u : b; wantBlk = true; }
            } else if (eqNoCase(opt, "tsize")) {
                wantTsize = true;
            } else if (eqNoCase(opt, "wsize")) {
                wantWsize = true;
            } else if (eqNoCase(opt, "timeoutms")) {
                reqTimeout = parseU32(val);
                wantTimeout = true;
            } else if (eqNoCase(opt, "rsize")) {
                reqRsize = parseU32(val);
                wantRsize = true;
            } else if (eqNoCase(opt, "seek")) {
                reqSeek = parseU32(val);
                wantSeek = true;
            }
        }

        const char *base = strrchr(path, '/');
        base = base ? base + 1 : path;
        if (logf) logf(6, "tqftp: RRQ '%s' blk=%u from %u:%x", path, reqBlk, sn, sp);

        // Single 4 MiB scratch buffer (wlanmdsp.mbn is 3.2 MiB); shrink small files after read
        constexpr size_t kMaxFile = 4u * 1024u * 1024u;
        uint8_t *tmp = static_cast<uint8_t *>(IOMalloc(kMaxFile));
        if (!tmp) { sendError(sn, sp, kTqftpPort, 3, "oom"); return; }
        size_t got = 0;
        bool ok = false;
        // 1. Check in-memory /readwrite/ store first
        int rwIdx = findRwFile(path);
        if (rwIdx >= 0) {
            got = rwFiles[rwIdx].len;
            if (got) memcpy(tmp, rwFiles[rwIdx].data, got);
            ok = true;
        } else if (ensureFat()) {
            // 2. Translate /readonly/... path and walk FAT16 subdirectories (e.g. image/modem_pr/...)
            const char *rel = stripReadonlyPrefix(path);
            if (rel && rel[0]) {
                ok = fat->readPath(rel, tmp, kMaxFile, &got);
                if (!ok && strncmp(rel, "image/", 6) != 0) {
                    char alt[160];
                    snprintf(alt, sizeof(alt), "image/%s", rel);
                    ok = fat->readPath(alt, tmp, kMaxFile, &got);
                }
            }
            if (!ok) {
                ok = fat->readFile("image", base, tmp, kMaxFile, &got);
            }
        }
        if (!ok) {
            IOFree(tmp, kMaxFile);
            if (logf) logf(4, "tqftp: not found '%s'", path);
            sendError(sn, sp, kTqftpPort, 1, "File not found");
            return;
        }
        // Apply optional seek/rsize slice in-place
        size_t sliceOff = (wantSeek && reqSeek < got) ? size_t(reqSeek) : (wantSeek ? got : 0);
        size_t sliceLen = got - sliceOff;
        if (wantRsize && reqRsize < sliceLen) sliceLen = size_t(reqRsize);
        if (sliceOff && sliceLen) memmove(tmp, tmp + sliceOff, sliceLen);

        size_t bufCap = kMaxFile;
        if (sliceLen <= 65536u) {
            size_t smallCap = sliceLen ? sliceLen : 16u;
            uint8_t *small = static_cast<uint8_t *>(IOMalloc(smallCap));
            if (small) {
                if (sliceLen) memcpy(small, tmp, sliceLen);
                IOFree(tmp, kMaxFile);
                tmp = small;
                bufCap = smallCap;
            }
        }

        Session &s = allocSession(sn, sp);
        s.fileBuf = tmp;
        s.fileBufCap = bufCap;
        s.fileSz = sliceLen;
        s.peerNode = sn;
        s.peerPort = sp;
        s.blkSize = reqBlk;
        s.active = true;
        snprintf(s.curName, sizeof(s.curName), "%s", base);
        if (logf) logf(6, "tqftp: loaded '%s' (%zu B, slice=%zu@%zu), blk=%u port=0x%x",
                       base, got, sliceLen, sliceOff, s.blkSize, s.localPort);

        if (wantBlk || wantTsize || wantWsize || wantTimeout || wantRsize || wantSeek) {
            uint8_t oack[192] = {};
            put16be(oack + 0, 6u); // TFTP OACK
            size_t o = 2;
            auto addOpt = [&](const char *k, uint32_t v) {
                char num[16];
                snprintf(num, sizeof(num), "%u", v);
                size_t kl = strlen(k) + 1, vl = strlen(num) + 1;
                if (o + kl + vl <= sizeof(oack)) {
                    memcpy(oack + o, k, kl); o += kl;
                    memcpy(oack + o, num, vl); o += vl;
                }
            };
            if (wantBlk) addOpt("blksize", s.blkSize);
            if (wantTimeout) addOpt("timeoutms", reqTimeout);
            if (wantTsize) addOpt("tsize", uint32_t(s.fileSz));
            if (wantWsize) addOpt("wsize", 1u);
            if (wantRsize) addOpt("rsize", uint32_t(s.fileSz));
            if (wantSeek) addOpt("seek", uint32_t(sliceOff));
            s.curBlock = 0;
            sendQrtrV1(kQrtrTypeData, kLocalNode, s.localPort, sn, sp, oack, o);
        } else {
            sendDataBlock(s, 1u);
        }
    }

    // Returns true if this QRTR packet was handled by tqftpserv (do not forward to nw_qrtr_rx)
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
        // Re-announce tqftpserv whenever remote node sends HELLO, PING, or NEW_LOOKUP.
        // Return false so ath10k / nw_qrtr_rx still receives these control packets too!
        if (type == kQrtrTypeHello || type == kQrtrTypePing || type == kQrtrTypeNewLookup) {
            if (type == kQrtrTypeNewLookup && hl + 12 <= len && logf) {
                uint32_t lsvc = rd32le(b + hl + 4);
                uint32_t linst = rd32le(b + hl + 8);
                logf(6, "tqftp: peer NEW_LOOKUP svc=0x%x inst=0x%x from %u:%x", lsvc, linst, sn, sp);
            }
            publish(sn, true);
            return false;
        }
        bool isTqftpPort = (dp == kTqftpPort) ||
                           (dp >= kTqftpXferPort && dp < kTqftpXferPort + uint32_t(kMaxSessions)) ||
                           (dp == kTqftpXferPort + uint32_t(kMaxSessions)); // WRQ port
        if (type != kQrtrTypeData || !isTqftpPort)
            return false;
        if (hl + psz > len || psz < 2)
            return true;

        if (confirm) {
            uint8_t r[20] = {};
            put32le(r + 0, kQrtrTypeResumeTx);
            put32le(r + 4, dn);
            put32le(r + 8, dp);
            sendQrtrV1(kQrtrTypeResumeTx, kLocalNode, kQrtrPortCtrl, sn, kQrtrPortCtrl, r, sizeof(r));
        }

        const uint32_t wrqLocalPort = kTqftpXferPort + uint32_t(kMaxSessions);
        const uint8_t *pl = b + hl;
        uint16_t op = rd16be(pl);
        if (op == 1u) { // RRQ
            handleRrq(sn, sp, pl, psz);
        } else if (op == 2u) { // WRQ: accept in-memory sink (required for /readwrite/server_check.txt!)
            size_t pos = 2;
            const char *path = (pos < psz) ? reinterpret_cast<const char *>(pl + pos) : "";
            size_t plen = (pos < psz) ? strnlen(path, psz - pos) : 0;
            pos += plen + 1;
            if (pos < psz) pos += strnlen(reinterpret_cast<const char *>(pl + pos), psz - pos) + 1;

            uint32_t reqBlk = 512, reqTimeout = 1000, reqTsize = 0;
            bool wantBlk = false, wantTimeout = false, wantTsize = false, wantWsize = false;
            while (pos < psz) {
                const char *opt = reinterpret_cast<const char *>(pl + pos);
                size_t olen = strnlen(opt, psz - pos);
                pos += olen + 1;
                if (!olen || pos >= psz) break;
                const char *val = reinterpret_cast<const char *>(pl + pos);
                size_t vlen = strnlen(val, psz - pos);
                pos += vlen + 1;
                if (eqNoCase(opt, "blksize")) {
                    uint32_t b = parseU32(val);
                    if (b >= 64) { reqBlk = b > 4096u ? 4096u : b; wantBlk = true; }
                } else if (eqNoCase(opt, "timeoutms")) {
                    reqTimeout = parseU32(val); wantTimeout = true;
                } else if (eqNoCase(opt, "tsize")) {
                    reqTsize = parseU32(val); wantTsize = true;
                } else if (eqNoCase(opt, "wsize")) {
                    wantWsize = true;
                }
            }
            wrqSlot = allocRwFile(path);
            wrqNode = sn;
            wrqPort = sp;
            wrqBlk = reqBlk;
            if (logf) logf(6, "tqftp: WRQ '%s' accepted (ram#%d) blk=%u from %u:%x", path, wrqSlot, reqBlk, sn, sp);
            if (wantBlk || wantTimeout || wantTsize || wantWsize) {
                uint8_t oack[160] = {};
                put16be(oack + 0, 6u); // TFTP OACK
                size_t o = 2;
                auto addOpt = [&](const char *k, uint32_t v) {
                    char num[16];
                    snprintf(num, sizeof(num), "%u", v);
                    size_t kl = strlen(k) + 1, vl = strlen(num) + 1;
                    if (o + kl + vl <= sizeof(oack)) {
                        memcpy(oack + o, k, kl); o += kl;
                        memcpy(oack + o, num, vl); o += vl;
                    }
                };
                if (wantBlk) addOpt("blksize", reqBlk);
                if (wantTimeout) addOpt("timeoutms", reqTimeout);
                if (wantTsize) addOpt("tsize", reqTsize);
                if (wantWsize) addOpt("wsize", 1u);
                sendQrtrV1(kQrtrTypeData, kLocalNode, wrqLocalPort, sn, sp, oack, o);
            } else {
                uint8_t ack[4] = {};
                put16be(ack + 0, 4u); // TFTP ACK
                put16be(ack + 2, 0u); // block 0
                sendQrtrV1(kQrtrTypeData, kLocalNode, wrqLocalPort, sn, sp, ack, sizeof(ack));
            }
        } else if (op == 3u && psz >= 4) { // DATA (for WRQ): store in RAM slot and ACK
            uint16_t blk = rd16be(pl + 2);
            size_t dlen = psz - 4u;
            if (wrqSlot >= 0 && sn == wrqNode && sp == wrqPort && blk >= 1u) {
                size_t off = size_t(blk - 1u) * wrqBlk;
                if (off < sizeof(rwFiles[wrqSlot].data)) {
                    size_t cp = dlen;
                    if (off + cp > sizeof(rwFiles[wrqSlot].data)) cp = sizeof(rwFiles[wrqSlot].data) - off;
                    if (cp) memcpy(rwFiles[wrqSlot].data + off, pl + 4, cp);
                    if (off + cp > rwFiles[wrqSlot].len) rwFiles[wrqSlot].len = off + cp;
                }
            }
            uint8_t ack[4] = {};
            put16be(ack + 0, 4u); // TFTP ACK
            put16be(ack + 2, blk);
            sendQrtrV1(kQrtrTypeData, kLocalNode, wrqLocalPort, sn, sp, ack, sizeof(ack));
            if (dlen < wrqBlk) {
                doneCnt++;
                wrqSlot = -1;
            }
        } else if (op == 4u && psz >= 4) { // ACK
            uint16_t ackBlk = rd16be(pl + 2);
            Session *s = findSession(sn, sp, dp);
            if (s) {
                size_t sentBytes = size_t(ackBlk) * s->blkSize;
                if (ackBlk > 0 && sentBytes >= s->fileSz &&
                    ((s->fileSz % s->blkSize) != 0 || sentBytes > s->fileSz)) {
                    doneCnt++;
                    if (logf) logf(6, "tqftp: DONE %s (%zu B, %u blks)", s->curName, s->fileSz, ackBlk);
                    closeSession(*s);
                } else {
                    sendDataBlock(*s, uint16_t(ackBlk + 1u));
                }
            }
        } else if (op == 5u) { // ERROR
            if (logf) logf(4, "tqftp: peer ERROR from %u:%x", sn, sp);
            if (Session *s = findSession(sn, sp, dp)) {
                closeSession(*s);
            }
        }
        return true;
    }
};

} // namespace CbTqftp
