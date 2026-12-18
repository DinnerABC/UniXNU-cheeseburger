// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only GPT + FAT16/FAT32 loader for MSM8998 UFS LUN 4 "modem" partition.
#pragma once
#include <IOKit/IOLib.h>
#include <stdint.h>
#include <stddef.h>
#include <string.h>

extern "C" {
int native_ufs_read_lun_4k(uint8_t lun, uint64_t lba, uint32_t blocks, void *out);
uint64_t native_ufs_lun_last_block(uint8_t lun);
}

namespace CbModemFat {

static inline uint16_t rd16(const uint8_t *p) {
    return uint16_t(p[0]) | (uint16_t(p[1]) << 8);
}
static inline uint32_t rd32(const uint8_t *p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
static inline uint64_t rd64(const uint8_t *p) {
    return uint64_t(rd32(p)) | (uint64_t(rd32(p + 4)) << 32);
}
static inline char up(char c) { return (c >= 'a' && c <= 'z') ? char(c - 32) : c; }

class Reader {
    uint8_t lun = 4;
    uint64_t partFirstLba = 0;
    uint64_t partLastLba = 0;
    uint32_t bps = 0;       // bytes per FAT sector (512 or 4096)
    uint32_t spc = 0;       // sectors per cluster
    uint32_t rsvdSec = 0;
    uint32_t numFats = 0;
    uint32_t rootEntCnt = 0;
    uint32_t fatSzSec = 0;
    uint32_t rootDirSec = 0;
    uint32_t firstDataSec = 0;
    uint32_t rootClus = 0;
    bool isFat32 = false;
    bool ready = false;

    uint64_t cachedLba = ~uint64_t(0);
    uint8_t cache[4096] = {};

    bool readBlock4k(uint64_t lba, const uint8_t **out) {
        if (cachedLba != lba) {
            if (!native_ufs_read_lun_4k(lun, lba, 1, cache)) return false;
            cachedLba = lba;
        }
        *out = cache;
        return true;
    }

    bool readPartBytes(uint64_t byteOff, void *dst, size_t len) {
        uint8_t *out = static_cast<uint8_t *>(dst);
        while (len) {
            uint64_t lba = partFirstLba + (byteOff >> 12);
            if (lba > partLastLba) return false;
            size_t inBlk = size_t(byteOff & 4095u);
            size_t chunk = 4096u - inBlk;
            if (chunk > len) chunk = len;
            // Fast path: aligned multi-block read directly into dst
            if (inBlk == 0 && len >= 4096u) {
                uint32_t blks = uint32_t(len >> 12);
                if (blks > 64) blks = 64;
                if (lba + blks - 1 > partLastLba) blks = uint32_t(partLastLba - lba + 1);
                if (!native_ufs_read_lun_4k(lun, lba, blks, out)) return false;
                size_t moved = size_t(blks) << 12;
                out += moved;
                byteOff += moved;
                len -= moved;
                continue;
            }
            const uint8_t *blk = nullptr;
            if (!readBlock4k(lba, &blk)) return false;
            memcpy(out, blk + inBlk, chunk);
            out += chunk;
            byteOff += chunk;
            len -= chunk;
        }
        return true;
    }

    bool nextCluster(uint32_t clus, uint32_t &next) {
        uint64_t fatOff = uint64_t(rsvdSec) * bps;
        if (isFat32) {
            uint8_t b[4];
            if (!readPartBytes(fatOff + uint64_t(clus) * 4u, b, 4)) return false;
            next = rd32(b) & 0x0fffffffu;
            return true;
        } else {
            uint8_t b[2];
            if (!readPartBytes(fatOff + uint64_t(clus) * 2u, b, 2)) return false;
            next = rd16(b);
            return true;
        }
    }

    bool isEoc(uint32_t clus) const {
        return isFat32 ? (clus >= 0x0ffffff8u) : (clus >= 0xfff8u);
    }

    static void make83(const char *name, char out[11]) {
        memset(out, ' ', 11);
        const char *dot = strchr(name, '.');
        size_t baseLen = dot ? size_t(dot - name) : strlen(name);
        if (baseLen > 8) baseLen = 8;
        for (size_t i = 0; i < baseLen; ++i) out[i] = up(name[i]);
        if (dot) {
            const char *ext = dot + 1;
            size_t extLen = strlen(ext);
            if (extLen > 3) extLen = 3;
            for (size_t i = 0; i < extLen; ++i) out[8 + i] = up(ext[i]);
        }
    }

    bool findInDir(uint32_t dirClus, bool isRoot16, const char *name, uint32_t &outClus, uint32_t &outSize, bool &outIsDir) {
        char target[11];
        make83(name, target);
        uint8_t ent[32];
        if (isRoot16) {
            uint64_t base = uint64_t(rsvdSec + numFats * fatSzSec) * bps;
            for (uint32_t i = 0; i < rootEntCnt; ++i) {
                if (!readPartBytes(base + uint64_t(i) * 32u, ent, 32)) return false;
                if (ent[0] == 0x00) return false;
                if (ent[0] == 0xe5 || (ent[11] & 0x08)) continue;
                if (memcmp(ent, target, 11) == 0) {
                    outClus = uint32_t(rd16(ent + 26)) | (uint32_t(rd16(ent + 20)) << 16);
                    outSize = rd32(ent + 28);
                    outIsDir = (ent[11] & 0x10) != 0;
                    return true;
                }
            }
            return false;
        }
        uint32_t clusBytes = spc * bps;
        uint32_t c = dirClus;
        for (unsigned guard = 0; guard < 1024 && c >= 2 && !isEoc(c); ++guard) {
            uint64_t base = uint64_t(firstDataSec + (c - 2) * spc) * bps;
            for (uint32_t off = 0; off + 32 <= clusBytes; off += 32) {
                if (!readPartBytes(base + off, ent, 32)) return false;
                if (ent[0] == 0x00) return false;
                if (ent[0] == 0xe5 || (ent[11] & 0x08)) continue;
                if (memcmp(ent, target, 11) == 0) {
                    outClus = uint32_t(rd16(ent + 26)) | (uint32_t(rd16(ent + 20)) << 16);
                    outSize = rd32(ent + 28);
                    outIsDir = (ent[11] & 0x10) != 0;
                    return true;
                }
            }
            if (!nextCluster(c, c)) return false;
        }
        return false;
    }

public:
    bool mount(uint8_t targetLun = 4) {
        ready = false;
        lun = targetLun;
        cachedLba = ~uint64_t(0);
        if (!native_ufs_lun_last_block(lun)) return false;

        // Read GPT header at LBA 1
        const uint8_t *hdr = nullptr;
        if (!readBlock4k(1, &hdr)) return false;
        if (memcmp(hdr, "EFI PART", 8) != 0) return false;
        uint64_t entLba = rd64(hdr + 72);
        uint32_t numEnt = rd32(hdr + 80);
        uint32_t entSz  = rd32(hdr + 84);
        if (entSz < 128 || entSz > 512 || numEnt > 256) return false;

        // Search GPT entries for "modem"
        bool found = false;
        uint32_t entsPerBlk = 4096u / entSz;
        for (uint32_t i = 0; i < numEnt && !found; ++i) {
            const uint8_t *blk = nullptr;
            if (!readBlock4k(entLba + (i / entsPerBlk), &blk)) return false;
            const uint8_t *e = blk + (i % entsPerBlk) * entSz;
            uint64_t first = rd64(e + 32);
            uint64_t last  = rd64(e + 40);
            if (!first || last < first) continue;
            // Compare UTF-16LE name against "modem"
            static const char kName[] = "modem";
            bool match = true;
            for (size_t k = 0; k <= 5; ++k) {
                uint16_t ch = rd16(e + 56 + k * 2);
                if (ch != uint16_t(kName[k])) { match = false; break; }
            }
            if (match) {
                partFirstLba = first;
                partLastLba = last;
                found = true;
            }
        }
        if (!found) return false;

        // Parse FAT BPB at byte 0 of modem partition
        uint8_t bpb[512];
        if (!readPartBytes(0, bpb, 512)) return false;
        if (bpb[510] != 0x55 || bpb[511] != 0xaa) return false;
        bps = rd16(bpb + 11);
        spc = bpb[13];
        rsvdSec = rd16(bpb + 14);
        numFats = bpb[16];
        rootEntCnt = rd16(bpb + 17);
        uint32_t fat16Sz = rd16(bpb + 22);
        uint32_t fat32Sz = rd32(bpb + 36);
        fatSzSec = fat16Sz ? fat16Sz : fat32Sz;
        if ((bps != 512 && bps != 1024 && bps != 2048 && bps != 4096) || !spc || !numFats || !fatSzSec)
            return false;
        rootDirSec = ((rootEntCnt * 32u) + (bps - 1u)) / bps;
        firstDataSec = rsvdSec + (numFats * fatSzSec) + rootDirSec;
        isFat32 = (fat16Sz == 0 && rootEntCnt == 0);
        rootClus = isFat32 ? rd32(bpb + 44) : 0;
        ready = true;
        return true;
    }

    bool readFile(const char *subdir, const char *filename, void *dst, size_t maxBytes, size_t *outBytes) {
        if (!ready || !filename || !dst) return false;
        uint32_t dirClus = rootClus;
        bool dirRoot16 = !isFat32;
        if (subdir && subdir[0]) {
            uint32_t subClus = 0, subSz = 0;
            bool isDir = false;
            if (!findInDir(dirClus, dirRoot16, subdir, subClus, subSz, isDir) || !isDir)
                return false;
            dirClus = subClus;
            dirRoot16 = false;
        }
        uint32_t fileClus = 0, fileSz = 0;
        bool isDir = false;
        if (!findInDir(dirClus, dirRoot16, filename, fileClus, fileSz, isDir) || isDir)
            return false;
        if (outBytes) *outBytes = fileSz;
        if (fileSz > maxBytes) return false;
        return readClusterChain(fileClus, fileSz, dst);
    }

    // Multi-level subdirectory path reader (e.g. "image/modem_pr/mcfg/configs/mcfg_hw/mbn_hw.dig")
    bool readPath(const char *relPath, void *dst, size_t maxBytes, size_t *outBytes) {
        if (!ready || !relPath || !relPath[0] || !dst) return false;
        while (*relPath == '/') ++relPath;
        if (!*relPath) return false;
        uint32_t dirClus = rootClus;
        bool dirRoot16 = !isFat32;
        const char *p = relPath;
        for (unsigned depth = 0; depth < 16 && *p; ++depth) {
            const char *slash = strchr(p, '/');
            char seg[64] = {};
            size_t slen = slash ? size_t(slash - p) : strlen(p);
            if (!slen || slen >= sizeof(seg)) return false;
            memcpy(seg, p, slen);
            seg[slen] = 0;
            uint32_t clus = 0, sz = 0;
            bool isDir = false;
            if (!findInDir(dirClus, dirRoot16, seg, clus, sz, isDir))
                return false;
            if (slash) {
                if (!isDir) return false;
                dirClus = clus;
                dirRoot16 = false;
                p = slash + 1;
                while (*p == '/') ++p;
                if (!*p) return false;
            } else {
                if (isDir) return false;
                if (outBytes) *outBytes = sz;
                if (sz > maxBytes) return false;
                return readClusterChain(clus, sz, dst);
            }
        }
        return false;
    }

private:
    bool readClusterChain(uint32_t fileClus, uint32_t fileSz, void *dst) {
        if (fileSz == 0) return true;
        uint32_t clusBytes = spc * bps;
        uint8_t *out = static_cast<uint8_t *>(dst);
        size_t rem = fileSz;
        uint32_t c = fileClus;
        for (unsigned guard = 0; guard < 65536 && rem > 0; ++guard) {
            if (c < 2 || isEoc(c)) return false;
            size_t chunk = rem < clusBytes ? rem : clusBytes;
            uint64_t off = uint64_t(firstDataSec + (c - 2) * spc) * bps;
            if (!readPartBytes(off, out, chunk)) return false;
            out += chunk;
            rem -= chunk;
            if (rem > 0 && !nextCluster(c, c)) return false;
        }
        return rem == 0;
    }
};

} // namespace CbModemFat
