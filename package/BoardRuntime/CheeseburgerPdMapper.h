// SPDX-License-Identifier: BSD-2-Clause-Patent
// Minimal in-kernel Qualcomm QRTR PD-Mapper (QMI_SERVREG_LOC = 64 / 0x40, v257, inst 0)
// aligned with upstream linux-msm/pd-mapper (pd-mapper.c / servreg_loc.c) for OnePlus 5 MSM8998.
#pragma once
#include <IOKit/IOLib.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

namespace CbPdMapper {

constexpr uint32_t kLocalNode     = 1u;
constexpr uint32_t kQrtrPortCtrl  = 0xfffffffeu;
constexpr uint32_t kPdService     = 64u;     // SERVREG_QMI_SERVICE (0x40)
constexpr uint32_t kPdInstance    = 257u;    // (0 << 8) | 257 (SERVREG_QMI_VERSION=257, INSTANCE=0)
constexpr uint32_t kPdPort        = 0x5020u;

constexpr uint32_t kQrtrTypeData      = 1u;
constexpr uint32_t kQrtrTypeHello     = 2u;
constexpr uint32_t kQrtrTypeNewServer = 4u;
constexpr uint32_t kQrtrTypeResumeTx  = 7u;
constexpr uint32_t kQrtrTypePing      = 9u;
constexpr uint32_t kQrtrTypeNewLookup = 10u;

constexpr uint8_t  kQmiReq  = 0u;
constexpr uint8_t  kQmiResp = 2u;
constexpr uint16_t kMsgGetDomainList = 33u; // 0x21
constexpr uint16_t kMsgPfr           = 36u; // 0x24

struct MapEntry {
    const char *service;
    const char *domain;
    uint32_t instanceId;
};

// Entries from OnePlus 5 /dev/block/sde10 image/modemr.jsn & image/modemuw.jsn
static const MapEntry kMaps[] = {
    { "kernel/elf_loader", "msm/modem/wlan_pd", 180u },
    { "tms/servreg",       "msm/modem/wlan_pd", 180u },
    { "wlan/fw",           "msm/modem/wlan_pd", 180u },
    { "tms/servreg",       "msm/modem/root_pd", 180u },
    { "kernel/elf_loader", "msm/modem/root_pd", 180u },
};

struct Server {
    int (*glinkTx)(const void *pkt, size_t len) = nullptr;
    void (*logf)(int lvl, const char *fmt, ...) = nullptr;
    bool published = false;
    uint32_t reqCnt = 0;

    static inline uint16_t rd16le(const uint8_t *p) { return uint16_t(p[0]) | (uint16_t(p[1]) << 8); }
    static inline uint32_t rd32le(const uint8_t *p) {
        return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
    }
    static inline void put16le(uint8_t *p, uint16_t v) { p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); }
    static inline void put32le(uint8_t *p, uint32_t v) {
        p[0] = uint8_t(v); p[1] = uint8_t(v >> 8); p[2] = uint8_t(v >> 16); p[3] = uint8_t(v >> 24);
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
        put32le(ctrl + 4, kPdService);
        put32le(ctrl + 8, kPdInstance);
        put32le(ctrl + 12, kLocalNode);
        put32le(ctrl + 16, kPdPort);
        sendQrtrV1(kQrtrTypeNewServer, kLocalNode, kQrtrPortCtrl,
                   dstNode, kQrtrPortCtrl, ctrl, sizeof(ctrl));
        if (logf) logf(6, "pd-mapper: published svc=64 inst=0x%x port=0x%x -> node %u", kPdInstance, kPdPort, dstNode);
    }

    void handleGetDomainList(uint32_t sn, uint32_t sp, uint16_t txn, const uint8_t *tlv, size_t tlvLen) {
        char svc[128] = {};
        size_t pos = 0;
        while (pos + 3 <= tlvLen) {
            uint8_t tag = tlv[pos];
            uint16_t l = rd16le(tlv + pos + 1);
            pos += 3;
            if (pos + l > tlvLen) break;
            if (tag == 1u) {
                size_t cp = l < sizeof(svc) - 1 ? l : sizeof(svc) - 1;
                memcpy(svc, tlv + pos, cp);
                svc[cp] = 0;
            }
            pos += l;
        }
        uint8_t out[256] = {};
        size_t p = 7;
        // TLV 2: qmi_result (0, 0)
        out[p++] = 2u; put16le(out + p, 4u); p += 2;
        put16le(out + p, 0u); p += 2;
        put16le(out + p, 0u); p += 2;

        // Collect matching domains
        uint8_t domBuf[192] = {};
        size_t dp = 1; // domBuf[0] = count
        uint16_t cnt = 0;
        for (const auto &m : kMaps) {
            if (strcmp(m.service, svc) == 0) {
                size_t nlen = strlen(m.domain);
                if (dp + 1 + nlen + 9 <= sizeof(domBuf)) {
                    domBuf[dp++] = uint8_t(nlen);
                    memcpy(domBuf + dp, m.domain, nlen); dp += nlen;
                    put32le(domBuf + dp, m.instanceId); dp += 4;
                    domBuf[dp++] = 0u; // service_data_valid
                    put32le(domBuf + dp, 0u); dp += 4; // service_data
                    cnt++;
                }
            }
        }
        domBuf[0] = uint8_t(cnt);

        // TLV 16: total_domains (u16)
        out[p++] = 16u; put16le(out + p, 2u); p += 2;
        put16le(out + p, cnt); p += 2;
        // TLV 17: db_revision (u16 = 1)
        out[p++] = 17u; put16le(out + p, 2u); p += 2;
        put16le(out + p, 1u); p += 2;
        // TLV 18: domain_list (if cnt > 0)
        if (cnt > 0 && p + 3 + dp <= sizeof(out)) {
            out[p++] = 18u; put16le(out + p, uint16_t(dp)); p += 2;
            memcpy(out + p, domBuf, dp); p += dp;
        }

        out[0] = kQmiResp;
        put16le(out + 1, txn);
        put16le(out + 3, kMsgGetDomainList);
        put16le(out + 5, uint16_t(p - 7));
        if (logf) logf(6, "pd-mapper: GET_DOMAIN_LIST '%s' -> %u domains", svc, cnt);
        sendQrtrV1(kQrtrTypeData, kLocalNode, kPdPort, sn, sp, out, p);
    }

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
        if (type != kQrtrTypeData || dp != kPdPort)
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
        if (qmi[0] != kQmiReq) return true;
        uint16_t txn = rd16le(qmi + 1);
        uint16_t msgId = rd16le(qmi + 3);
        uint16_t tlen = rd16le(qmi + 5);
        if (7u + tlen > psz) return true;
        reqCnt++;
        if (msgId == kMsgGetDomainList) {
            handleGetDomainList(sn, sp, txn, qmi + 7, tlen);
        } else {
            // Generic OK response (e.g. PFR msg_id=36)
            uint8_t out[14] = {};
            out[0] = kQmiResp; put16le(out + 1, txn); put16le(out + 3, msgId); put16le(out + 5, 7u);
            out[7] = 2u; put16le(out + 8, 4u); put16le(out + 10, 0u); put16le(out + 12, 0u);
            if (logf) logf(6, "pd-mapper: msg 0x%x -> ok", msgId);
            sendQrtrV1(kQrtrTypeData, kLocalNode, kPdPort, sn, sp, out, sizeof(out));
        }
        return true;
    }
};

} // namespace CbPdMapper
