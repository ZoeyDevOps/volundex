// Volundex - read-only VHD / VHDX disk-image reader
// SPDX-License-Identifier: Apache-2.0
//
// vhd.cpp - open a disk image as a scan target without mounting it.
//
// Two format families, both parsed from the file bytes only:
//
//   VHD ("Virtual Hard Disk Image Format Specification", 10/18/2006).
//   All multi-byte values are big-endian.
//     Footer (512 bytes, at the end of the file):
//       0x00 cookie 'conectix'      0x0C data offset (8)
//       0x2C current size (8)       0x38 disk type (2 fixed, 3 dynamic, 4 diff)
//       0x3C checksum (4)
//     Checksum: one's complement of the byte sum with the checksum field
//     zeroed. A fixed VHD is the raw guest disk followed by that footer; a
//     dynamic VHD carries a dynamic disk header at data_offset:
//       0x00 cookie 'cxsparse'      0x08 table offset (8)
//       0x14 max table entries (4)  0x18 block size (4)   0x1C checksum (4)
//     and a block allocation table of 4-byte entries (big-endian): 0xFFFFFFFF
//     means unallocated (the guest reads zeros), otherwise the entry is an
//     absolute file-sector number that locates one or more sectors of block
//     bitmap followed by the block data. The bitmap has one bit per 512-byte
//     sector of the block; a clear bit is a zeroed sector.
//
//   VHDX ([MS-VHDX]). Little-endian, CRC-32C checksums.
//     'vhdxfile' identifier at 0; 4-KB headers at 64 KB and 128 KB (signature
//     'head', checksum at 0x04 over the whole 4-KB structure, sequence number
//     at 0x08 - the current header is the valid one with the higher sequence
//     number); 64-KB region tables at 192 KB and 256 KB (signature 'regi',
//     checksum over the whole 64-KB table, entries of 32 bytes: GUID, file
//     offset, length, required flag). Two regions: the BAT
//     (2DC27766-F623-4200-9D64-115E9BFD4A08) and the metadata region
//     (8B7CA206-4790-4B9A-B8FE-575F050F886E). The metadata region holds a
//     'metadata' table whose items carry the block size, virtual disk size
//     and logical sector size. Every BAT entry is 64 bits: bits 0-2 state,
//     bits 20-63 FileOffsetMB; the entries are interleaved so that after
//     chunk_ratio payload-block entries comes the sector-bitmap entry of the
//     chunk. For fixed and dynamic VHDX every payload block is either
//     unallocated (states 0-3: the guest reads zeros) or fully present
//     (state 6) - state 7 (partially present, per-sector bitmap) exists only
//     in differencing disks, which this reader refuses.
//
// The reader never writes and never mounts: it opens the image file
// GENERIC_READ, shares it with other readers and maps guest-disk offsets onto
// file offsets through the structures above. A differencing disk needs its
// parent image and is refused up front; a VHDX with a non-empty log would need
// log replay (unclean shutdown or a live Hyper-V disk) and is refused with
// that message instead of silently returning stale bytes.
//
// scan_mft() (mft.cpp) consumes this through the volundex::vhd::VolumeReader
// seam and then parses the NTFS boot sector and $MFT of the partition found
// inside - the same code path a live volume takes.
#include "vhd.h"
#include "common.h"   // wide_to_utf8

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

namespace volundex {
namespace vhd {
namespace {

// ------------------------------------------------------------- byte helpers
inline uint16_t rd16(const void* p) { uint16_t v; std::memcpy(&v, p, sizeof v); return v; }
inline uint32_t rd32(const void* p) { uint32_t v; std::memcpy(&v, p, sizeof v); return v; }
inline uint64_t rd64(const void* p) { uint64_t v; std::memcpy(&v, p, sizeof v); return v; }
inline uint32_t be32(const void* p) {
    const uint8_t* b = (const uint8_t*)p;
    return ((uint32_t)b[0] << 24) | ((uint32_t)b[1] << 16) | ((uint32_t)b[2] << 8) | b[3];
}
inline uint64_t be64(const void* p) {
    const uint8_t* b = (const uint8_t*)p;
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v = (v << 8) | b[i];
    return v;
}

std::string fmt(const char* f, unsigned long long a, unsigned long long b = 0,
                unsigned long long c = 0) {
    char buf[288];
    std::snprintf(buf, sizeof buf, f, a, b, c);
    return std::string(buf);
}

bool is_pow2(uint64_t v) { return v != 0 && (v & (v - 1)) == 0; }

// ------------------------------------------------------------------ checksums
// VHD footer / dynamic-header checksum: one's complement of the byte sum with
// the 4-byte checksum field zeroed during the computation.
uint32_t vhd_checksum(const uint8_t* p, size_t len, size_t ck_off) {
    uint32_t sum = 0;
    for (size_t i = 0; i < len; ++i)
        if (i < ck_off || i >= ck_off + 4) sum += p[i];
    return ~sum;
}

// CRC-32C (Castagnoli, reflected polynomial 0x82F63B78), init 0xffffffff,
// no final complement - the variant real [MS-VHDX] files carry (qemu's
// block/vhdx.c and Hyper-V agree on it).
uint32_t crc32c_of(const uint8_t* p, size_t n) {
    static uint32_t table[256];
    static bool ready = false;
    if (!ready) {
        for (uint32_t i = 0; i < 256; ++i) {
            uint32_t r = i;
            for (int k = 0; k < 8; ++k)
                r = (r & 1) ? (r >> 1) ^ 0x82F63B78u : (r >> 1);
            table[i] = r;
        }
        ready = true;
    }
    uint32_t crc = 0xffffffffu;
    for (size_t i = 0; i < n; ++i)
        crc = table[(crc ^ p[i]) & 0xFFu] ^ (crc >> 8);
    return ~crc;
}

// VHDX checksum: CRC-32C over the whole structure with the checksum field
// zeroed, stored little-endian.
uint32_t vhdx_checksum(const uint8_t* p, size_t len, size_t ck_off) {
    std::vector<uint8_t> tmp(p, p + len);
    std::memset(tmp.data() + ck_off, 0, 4);
    return crc32c_of(tmp.data(), len);
}

bool vhdx_checksum_ok(const uint8_t* p, size_t len, size_t ck_off) {
    uint32_t stored;
    std::memcpy(&stored, p + ck_off, 4);
    return stored == vhdx_checksum(p, len, ck_off);
}

// -------------------------------------------------------------- GUID matching
// GUIDs live on disk in the standard mixed-endian form: the first three
// fields little-endian, the rest as raw bytes. guid_is() compares against the
// hex text form of the last two fields.
bool guid_is(const uint8_t* g, uint32_t d1, uint16_t d2, uint16_t d3, const char* d4hex) {
    if (rd32(g) != d1 || rd16(g + 4) != d2 || rd16(g + 6) != d3) return false;
    const auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        return -1;
    };
    for (int i = 0; i < 8; ++i) {
        const int hi = nib(d4hex[i * 2]);
        const int lo = nib(d4hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        if (g[8 + i] != (uint8_t)((hi << 4) | lo)) return false;
    }
    return true;
}

constexpr uint32_t kBatRegionD1       = 0x2DC27766u;   // 2DC27766-F623-4200-9D64-115E9BFD4A08
constexpr uint32_t kMetadataRegionD1  = 0x8B7CA206u;   // 8B7CA206-4790-4B9A-B8FE-575F050F886E
constexpr uint32_t kFileParametersD1  = 0xCAA16737u;   // CAA16737-FA36-4D43-B3B6-33F0AA44E76B
constexpr uint32_t kVirtualDiskSizeD1 = 0x2FA54224u;   // 2FA54224-CD1B-4876-B211-5DBED83BF4B8
constexpr uint32_t kLogicalSectorD1   = 0x8141BF1Du;   // 8141BF1D-A96F-4709-BA47-F233A8FAAB5F

// GPT "basic data partition" = where an NTFS volume lives on a GPT disk.
bool is_gpt_basic_data(const uint8_t* g) {
    return guid_is(g, 0xEBD0A0A2u, 0xB9E5, 0x4433, "87c068b6b72699c7");
}

// ----------------------------------------------------------------- container
// The image file itself: read-only byte ranges, either from a real file or
// from in-memory bytes (the self-test fixtures).
class Container {
public:
    virtual ~Container() = default;
    virtual bool read(uint64_t off, uint32_t len, uint8_t* buf, std::string& err) = 0;
    virtual uint64_t size() const = 0;
};

class FileContainer : public Container {
public:
    ~FileContainer() override {
        if (h_ != INVALID_HANDLE_VALUE) CloseHandle(h_);
    }
    bool open(const std::wstring& path, std::string& err) {
        h_ = CreateFileW(path.c_str(), GENERIC_READ,
                         FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
        if (h_ == INVALID_HANDLE_VALUE) {
            const DWORD e = GetLastError();
            err = (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND)
                      ? "file does not exist"
                      : "cannot open the file (Win32 " + std::to_string((long long)e) + ")";
            return false;
        }
        LARGE_INTEGER li;
        if (!GetFileSizeEx(h_, &li) || li.QuadPart < 0) {
            err = "cannot determine the file size";
            return false;
        }
        size_ = (uint64_t)li.QuadPart;
        return true;
    }
    bool read(uint64_t off, uint32_t len, uint8_t* buf, std::string& err) override {
        if (off > size_ || len > size_ - off) {
            err = fmt("read outside the image (offset %llu + %llu bytes)",
                      (unsigned long long)off, (unsigned long long)len);
            return false;
        }
        LARGE_INTEGER li;
        li.QuadPart = (LONGLONG)off;
        if (!SetFilePointerEx(h_, li, nullptr, FILE_BEGIN)) {
            err = "seek failed (Win32 " + std::to_string((long long)GetLastError()) + ")";
            return false;
        }
        DWORD got = 0;
        if (!ReadFile(h_, buf, len, &got, nullptr)) {
            err = "read failed (Win32 " + std::to_string((long long)GetLastError()) + ")";
            return false;
        }
        if (got != len) {
            err = fmt("short read (%llu of %llu bytes)", (unsigned long long)got,
                      (unsigned long long)len);
            return false;
        }
        return true;
    }
    uint64_t size() const override { return size_; }

private:
    HANDLE h_ = INVALID_HANDLE_VALUE;
    uint64_t size_ = 0;
};

class MemContainer : public Container {
public:
    explicit MemContainer(std::vector<uint8_t> bytes) : data_(std::move(bytes)) {}
    bool read(uint64_t off, uint32_t len, uint8_t* buf, std::string& err) override {
        if (off > data_.size() || len > data_.size() - off) {
            err = fmt("read outside the image (offset %llu + %llu bytes)",
                      (unsigned long long)off, (unsigned long long)len);
            return false;
        }
        std::memcpy(buf, data_.data() + off, len);
        return true;
    }
    uint64_t size() const override { return data_.size(); }

private:
    std::vector<uint8_t> data_;
};

// ------------------------------------------------------------------- layout
constexpr size_t   kVhdFooterSize     = 512;
constexpr size_t   kVhdDynHdrSize     = 1024;
constexpr size_t   kVhdxHeaderSize    = 4096;
constexpr size_t   kRegionTableSize   = 65536;    // checksummed region-table block
constexpr size_t   kMetadataTableSize = 65536;
constexpr uint64_t kMaxDiskSize       = 64ull << 40;          // 64 TiB, the format ceiling
constexpr uint64_t kMaxVhdxBatBytes   = 513ull << 20;         // the BAT ceiling (openvmm)
constexpr uint32_t kMaxVhdEntries     = 0x800000u;            // 8M BAT entries

// ------------------------------------------------------------ the reader
class ImageReader : public VolumeReader {
public:
    Kind kind = Kind::none;
    uint64_t virtual_size = 0;
    uint64_t part_off = 0;        // guest-disk byte offset of the scanned volume
    uint64_t part_size = 0;
    bool ntfs_partition = false;

    // VHD dynamic state
    uint32_t block_size = 0;
    uint32_t bitmap_sectors = 0;
    std::vector<uint32_t> vhd_bat;    // big-endian-decoded BAT entries

    // VHDX state
    uint32_t logical_sector = 0;
    uint64_t vhdx_block_size = 0;
    uint64_t chunk_ratio = 0;
    uint64_t data_blocks = 0;
    std::vector<uint64_t> vhdx_bat;   // decoded entries (state | offsetMB<<20)

    bool read(uint64_t off, uint32_t len, uint8_t* buf, std::string& err) override {
        if (off > part_size || len > part_size - off) {
            err = fmt("read outside the volume (offset %llu + %llu beyond %llu bytes)",
                      (unsigned long long)off, (unsigned long long)len,
                      (unsigned long long)part_size);
            return false;
        }
        const uint64_t virt = part_off + off;   // guest-disk offset
        switch (kind) {
        case Kind::vhd_fixed:
            return c_->read(virt, len, buf, err);
        case Kind::vhd_dynamic:
        case Kind::vhd_differencing:
            return read_vhd_dynamic(virt, len, buf, err);
        case Kind::vhdx:
        case Kind::vhdx_differencing:
            return read_vhdx(virt, len, buf, err);
        default:
            err = "internal: image kind not set";
            return false;
        }
    }
    uint64_t size() const override { return part_size; }

    bool read_raw(uint64_t off, uint32_t len, uint8_t* buf, std::string& err) const {
        return c_->read(off, len, buf, err);
    }
    uint64_t raw_size() const { return c_->size(); }
    void set_container(std::unique_ptr<Container> c) { c_ = std::move(c); }
    Container& container() { return *c_; }

private:
    std::unique_ptr<Container> c_;

    // ---- dynamic VHD: block by block, unallocated blocks read as zeros ----
    bool read_vhd_dynamic(uint64_t virt, uint64_t len, uint8_t* buf, std::string& err) {
        if (virt > virtual_size || len > virtual_size - virt) {
            err = "read outside the virtual disk";
            return false;
        }
        while (len != 0) {
            const uint64_t blk = virt / block_size;
            const uint64_t in_blk = virt % block_size;
            const uint64_t take = std::min<uint64_t>(block_size - in_blk, len);
            if (blk >= vhd_bat.size()) {
                err = fmt("block %llu lies beyond the BAT", (unsigned long long)blk);
                return false;
            }
            const uint32_t e = vhd_bat[(size_t)blk];
            if (e == 0xFFFFFFFFu) {
                std::memset(buf, 0, (size_t)take);
            } else {
                const uint64_t bmp_off = (uint64_t)e * 512;
                const uint64_t data_off = bmp_off + (uint64_t)bitmap_sectors * 512;
                if (data_off + in_blk + take > raw_size()) {
                    err = fmt("block %llu data lies past the end of the image",
                              (unsigned long long)blk);
                    return false;
                }
                // The bitmap bits for the sectors we need, read in one go.
                const uint64_t first_bit = in_blk / 512;
                const uint64_t end_bit = (in_blk + take + 511) / 512;
                const uint64_t byte0 = first_bit / 8;
                const uint64_t byte1 = (end_bit - 1) / 8 + 1;
                if (byte1 > (block_size / 512 + 7) / 8) {
                    err = "block bitmap is shorter than the block";
                    return false;
                }
                std::vector<uint8_t> bm((size_t)(byte1 - byte0));
                if (!c_->read(bmp_off + byte0, (uint32_t)bm.size(), bm.data(), err))
                    return false;
                const auto bit_set = [&](uint64_t b) {
                    // The first sector is the HIGHEST bit of the first byte.
                    return (bm[(size_t)(b / 8 - byte0)] >> (7 - (b & 7))) & 1;
                };
                // Coalesce runs of same-state sectors into single reads.
                uint64_t b = first_bit;
                while (b < end_bit) {
                    const bool set = bit_set(b) != 0;
                    uint64_t q = b;
                    while (q < end_bit && (bit_set(q) != 0) == set) ++q;
                    const uint64_t lo = std::max<uint64_t>(b * 512, in_blk);
                    const uint64_t hi = std::min<uint64_t>(q * 512, in_blk + take);
                    const uint64_t n = hi - lo;
                    uint8_t* dst = buf + (lo - in_blk);
                    if (set) {
                        if (!c_->read(data_off + lo, (uint32_t)n, dst, err)) return false;
                    } else {
                        std::memset(dst, 0, (size_t)n);
                    }
                    b = q;
                }
            }
            buf += take;
            virt += take;
            len -= take;
        }
        return true;
    }

    // ---- VHDX: chunk-sized payload blocks addressed through the BAT -------
    bool read_vhdx(uint64_t virt, uint64_t len, uint8_t* buf, std::string& err) {
        if (virt > virtual_size || len > virtual_size - virt) {
            err = "read outside the virtual disk";
            return false;
        }
        while (len != 0) {
            const uint64_t blk = virt / vhdx_block_size;
            const uint64_t in_blk = virt % vhdx_block_size;
            const uint64_t take = std::min<uint64_t>(vhdx_block_size - in_blk, len);
            if (blk >= data_blocks) {
                err = fmt("payload block %llu lies beyond the virtual disk",
                          (unsigned long long)blk);
                return false;
            }
            const uint64_t chunk = blk / chunk_ratio;
            const uint64_t slot = blk % chunk_ratio;
            const uint64_t idx = chunk * (chunk_ratio + 1) + slot;
            if (idx >= vhdx_bat.size()) {
                err = fmt("BAT entry %llu for payload block %llu is missing",
                          (unsigned long long)idx, (unsigned long long)blk);
                return false;
            }
            const uint64_t e = vhdx_bat[(size_t)idx];
            const uint64_t state = e & 7;
            const uint64_t off_mb = e >> 20;
            if (state <= 3) {
                // NOT_PRESENT / UNDEFINED / ZERO / UNMAPPED: zeros.
                std::memset(buf, 0, (size_t)take);
            } else if (state == 6) {   // FULLY_PRESENT
                if (off_mb == 0 || ((off_mb << 20) + in_blk + take) > raw_size()) {
                    err = fmt("BAT entry %llu points outside the image",
                              (unsigned long long)idx);
                    return false;
                }
                if (!c_->read((off_mb << 20) + in_blk, (uint32_t)take, buf, err))
                    return false;
            } else {
                err = fmt("payload block %llu carries BAT state %llu (partially "
                          "present or reserved); only differencing disks use it "
                          "and they need the parent disk",
                          (unsigned long long)blk, (unsigned long long)state);
                return false;
            }
            buf += take;
            virt += take;
            len -= take;
        }
        return true;
    }
};

// ------------------------------------------------- NTFS partition detection
// Finds the partition holding an NTFS volume inside the guest disk and scopes
// the reader to it: MBR first (skipped when a protective GPT entry is
// present), then the GPT partition list, then a whole-disk NTFS image without
// a partition table. Offsets are guest-disk byte offsets, read through the
// reader (a dynamic VHD/VHDX maps them onto file offsets via its BAT).
void find_ntfs_volume(uint64_t disk_size, ImageReader& r) {
    r.part_off = 0;
    r.part_size = disk_size;
    r.ntfs_partition = false;

    struct cand { uint64_t off; uint64_t size; bool basic; };
    std::vector<cand> list;

    auto boot_is_ntfs = [&](uint64_t off, uint64_t& volume_bytes) {
        uint8_t boot[512] = {};
        if (off + sizeof boot > disk_size) return false;
        std::string e;
        if (!r.read(off, sizeof boot, boot, e)) return false;
        if (std::memcmp(boot + 3, "NTFS", 4) != 0) return false;
        if (rd16(boot + 510) != 0xAA55) return false;   // bytes 510/511 are 55 AA
        const uint32_t bps = rd16(boot + 0x0B);
        if (!is_pow2(bps) || bps < 512 || bps > 65536) return false;
        const uint8_t spc = boot[0x0D];
        if (!is_pow2(spc) || spc == 0) return false;
        const uint64_t total = rd64(boot + 0x28);
        volume_bytes = total * bps;
        return true;
    };

    if (disk_size >= 512) {
        std::vector<uint8_t> head((size_t)std::min<uint64_t>(disk_size, 1ull << 20));
        std::string e;
        if (r.read(0, (uint32_t)head.size(), head.data(), e)) {
            // ---- MBR
            if (head.size() >= 512 && rd16(head.data() + 510) == 0xAA55) {
                bool protective = false;
                for (int i = 0; i < 4; ++i)
                    if (head[0x1BE + 16 * i + 4] == 0xEE) protective = true;
                if (!protective) {
                    for (int i = 0; i < 4; ++i) {
                        const uint8_t* ent = head.data() + 0x1BE + 16 * i;
                        const uint8_t type = ent[4];
                        const uint64_t lba = rd32(ent + 8);
                        const uint64_t cnt = rd32(ent + 12);
                        if (type == 0x00 || type == 0x05 || type == 0x0F) continue;
                        const uint64_t off = lba * 512;
                        if (lba == 0 || off >= disk_size) continue;
                        cand cd;
                        cd.off = off;
                        cd.size = std::min<uint64_t>(cnt * 512, disk_size - off);
                        cd.basic = false;
                        list.push_back(cd);
                    }
                }
            }
            // ---- GPT (the header sits at LBA 1; the sector size decides where)
            for (const uint32_t ss : {512u, 4096u}) {
                if ((uint64_t)ss * 2 + 92 > head.size()) break;
                if (std::memcmp(head.data() + ss, "EFI PART", 8) != 0) continue;
                const uint8_t* h = head.data() + ss;
                const uint32_t num = rd32(h + 0x50);
                const uint32_t esz = rd32(h + 0x54);
                const uint64_t plba = rd64(h + 0x48);
                if (num == 0 || num > 128 || esz < 128 || esz > 1024) break;
                for (uint32_t i = 0; i < num; ++i) {
                    uint8_t ent[128] = {};
                    if (!r.read(plba * ss + (uint64_t)i * esz, sizeof ent, ent, e)) break;
                    static const uint8_t zero[16] = {};
                    if (std::memcmp(ent, zero, 16) == 0) continue;
                    const uint64_t first = rd64(ent + 0x20);
                    const uint64_t last = rd64(ent + 0x28);
                    if (last < first || first * ss >= disk_size) continue;
                    cand cd;
                    cd.off = first * ss;
                    cd.size = std::min<uint64_t>((last - first + 1) * ss, disk_size - cd.off);
                    cd.basic = is_gpt_basic_data(ent);
                    list.push_back(cd);
                }
                break;
            }
        }
    }

    // Basic-data (GPT) candidates first, then everything else.
    std::stable_sort(list.begin(), list.end(),
                     [](const cand& a, const cand& b) { return a.basic > b.basic; });
    for (const cand& cd : list) {
        uint64_t vol = 0;
        if (boot_is_ntfs(cd.off, vol)) {
            r.part_off = cd.off;
            r.part_size = vol != 0 ? std::min<uint64_t>(cd.size, vol) : cd.size;
            r.ntfs_partition = true;
            return;
        }
    }
    // A raw partition image without a partition table: NTFS at guest offset 0.
    uint64_t vol = 0;
    if (boot_is_ntfs(0, vol)) {
        r.part_off = 0;
        r.part_size = vol != 0 ? std::min<uint64_t>(disk_size, vol) : disk_size;
        r.ntfs_partition = true;
        return;
    }
    // No NTFS found: leave the reader scoped to the whole disk. The boot
    // sector parse in mft.cpp will then explain exactly what is missing.
}

// ------------------------------------------------------------------- VHD
bool parse_vhd_footer(ImageReader& r, const uint8_t* f, Info& info, std::string& err) {
    if (std::memcmp(f, "conectix", 8) != 0) {
        err = "VHD footer cookie is not 'conectix'";
        return false;
    }
    const uint32_t type = be32(f + 0x3C);
    const uint32_t stored = be32(f + 0x40);
    const uint32_t calc = vhd_checksum(f, kVhdFooterSize, 0x40);
    if (stored != calc) {
        err = fmt("VHD footer checksum mismatch (stored 0x%llx, computed 0x%llx)",
                  (unsigned long long)stored, (unsigned long long)calc);
        return false;
    }
    if (type != 2 && type != 3 && type != 4) {
        err = fmt("VHD disk type %llu is unknown (expected 2 fixed, 3 dynamic, 4 differencing)",
                  (unsigned long long)type);
        return false;
    }
    const uint64_t current = be64(f + 0x30);
    if (current == 0 || current > kMaxDiskSize) {
        err = fmt("VHD virtual size %llu bytes is implausible", (unsigned long long)current);
        return false;
    }
    if (type == 4) {
        err = "differencing VHD: reading it needs the parent disk image, which is "
              "not part of this file";
        return false;
    }
    if (type == 2) {
        r.kind = Kind::vhd_fixed;
        r.virtual_size = current;
        if (r.raw_size() < current + kVhdFooterSize) {
            err = fmt("fixed VHD truncated: %llu bytes of data expected, the file holds %llu",
                      (unsigned long long)current, (unsigned long long)r.raw_size());
            return false;
        }
        info.kind_name = "fixed VHD";
        return true;
    }
    r.kind = Kind::vhd_dynamic;
    info.kind_name = "dynamic VHD";

    // ---- dynamic disk header
    const uint64_t dho = be64(f + 0x10);
    if (dho == 0xFFFFFFFFFFFFFFFFull || dho + kVhdDynHdrSize > r.raw_size()) {
        err = "dynamic VHD header is missing or truncated";
        return false;
    }
    std::vector<uint8_t> dh(kVhdDynHdrSize);
    if (!r.read_raw(dho, (uint32_t)dh.size(), dh.data(), err)) return false;
    if (std::memcmp(dh.data(), "cxsparse", 8) != 0) {
        err = "dynamic disk header cookie is not 'cxsparse'";
        return false;
    }
    const uint32_t dck_stored = be32(dh.data() + 0x24);
    const uint32_t dck_calc = vhd_checksum(dh.data(), kVhdDynHdrSize, 0x24);
    if (dck_stored != dck_calc) {
        err = fmt("dynamic disk header checksum mismatch (stored 0x%llx, computed 0x%llx)",
                  (unsigned long long)dck_stored, (unsigned long long)dck_calc);
        return false;
    }
    const uint64_t table_off = be64(dh.data() + 0x10);
    const uint32_t max_entries = be32(dh.data() + 0x1C);
    const uint32_t block_size = be32(dh.data() + 0x20);
    if (!is_pow2(block_size) || block_size < 512 || block_size > (256u << 20)) {
        err = fmt("dynamic VHD block size %llu is not a power of two between 512 and 256 MiB",
                  (unsigned long long)block_size);
        return false;
    }
    if (max_entries == 0 || max_entries > kMaxVhdEntries) {
        err = fmt("dynamic VHD BAT declares %llu entries, above the %llu cap",
                  (unsigned long long)max_entries, (unsigned long long)kMaxVhdEntries);
        return false;
    }
    if ((uint64_t)max_entries * block_size < current) {
        err = fmt("BAT (%llu blocks of %llu bytes) cannot cover the virtual size %llu",
                  (unsigned long long)max_entries, (unsigned long long)block_size,
                  (unsigned long long)current);
        return false;
    }
    if (table_off + (uint64_t)max_entries * 4 > r.raw_size()) {
        err = fmt("BAT needs %llu bytes at offset %llu but the file ends at %llu (truncated)",
                  (unsigned long long)max_entries * 4, (unsigned long long)table_off,
                  (unsigned long long)r.raw_size());
        return false;
    }
    std::vector<uint8_t> bat((size_t)max_entries * 4);
    if (!r.read_raw(table_off, (uint32_t)bat.size(), bat.data(), err)) return false;

    // One or more sectors of bitmap sit ahead of every block: one bit per
    // 512-byte sector of the block.
    const uint64_t sectors_per_block = block_size / 512;
    const uint64_t bmp_bytes = (sectors_per_block + 7) / 8;
    r.bitmap_sectors = (uint32_t)((bmp_bytes + 511) / 512);

    r.vhd_bat.resize(max_entries);
    uint64_t allocated = 0;
    for (uint32_t i = 0; i < max_entries; ++i) {
        const uint32_t e = be32(bat.data() + (size_t)i * 4);
        r.vhd_bat[i] = e;
        if (e == 0xFFFFFFFFu) continue;
        const uint64_t data_off = ((uint64_t)e + r.bitmap_sectors) * 512;
        if ((uint64_t)e * 512 >= r.raw_size() || data_off + block_size > r.raw_size()) {
            err = fmt("BAT entry %llu points to sector %llu whose block data lies "
                      "past the end of the image (truncated or corrupt)",
                      (unsigned long long)i, (unsigned long long)e);
            return false;
        }
        ++allocated;
    }
    r.block_size = block_size;
    r.virtual_size = current;
    info.block_count = allocated;
    info.block_size = block_size;
    return true;
}

// ------------------------------------------------------------------- VHDX
bool parse_vhdx(ImageReader& r, Info& info, std::string& err) {
    Container& c = r.container();
    const uint64_t sz = r.raw_size();

    // ---- headers (two copies; the valid one with the higher sequence wins)
    if (sz < 128ull * 1024 + kVhdxHeaderSize) {
        err = "VHDX truncated: the header section needs at least 132 KiB";
        return false;
    }
    std::vector<uint8_t> h1(kVhdxHeaderSize), h2(kVhdxHeaderSize);
    if (!c.read(64 * 1024, (uint32_t)h1.size(), h1.data(), err) ||
        !c.read(128 * 1024, (uint32_t)h2.size(), h2.data(), err))
        return false;
    const uint8_t* cur = nullptr;
    if (std::memcmp(h1.data(), "head", 4) == 0 && vhdx_checksum_ok(h1.data(), h1.size(), 4))
        cur = h1.data();
    if (std::memcmp(h2.data(), "head", 4) == 0 && vhdx_checksum_ok(h2.data(), h2.size(), 4) &&
        (cur == nullptr || rd64(h2.data() + 8) > rd64(cur + 8)))
        cur = h2.data();
    if (cur == nullptr) {
        err = "VHDX: neither header validates (signature or CRC-32C checksum corrupt)";
        return false;
    }
    const uint16_t version = rd16(cur + 0x42);
    if (version != 1) {
        err = fmt("VHDX format version %llu is not supported (expected 1)",
                  (unsigned long long)version);
        return false;
    }
    static const uint8_t zero_guid[16] = {};
    if (std::memcmp(cur + 0x30, zero_guid, 16) != 0) {
        err = "VHDX: the log is not empty (unclean shutdown or a live Hyper-V disk); "
              "log replay is not supported, so the data cannot be trusted - "
              "dismount the disk first";
        return false;
    }

    // ---- region table (two copies at 192 KB and 256 KB, 64 KB checksummed)
    std::vector<uint8_t> rt(kRegionTableSize);
    bool have_rt = false;
    for (const uint64_t off : {192ull * 1024, 256ull * 1024}) {
        if (off + rt.size() > sz) break;
        if (!c.read(off, (uint32_t)rt.size(), rt.data(), err)) return false;
        if (std::memcmp(rt.data(), "regi", 4) == 0 && vhdx_checksum_ok(rt.data(), rt.size(), 4)) {
            have_rt = true;
            break;
        }
    }
    if (!have_rt) {
        err = "VHDX: neither region table validates (signature or CRC-32C checksum corrupt)";
        return false;
    }
    const uint32_t nentries = rd16(rt.data() + 8);
    if (nentries == 0 || nentries > 2047) {
        err = fmt("VHDX region table declares %llu entries, out of range",
                  (unsigned long long)nentries);
        return false;
    }
    uint64_t bat_off = 0, bat_len = 0, meta_off = 0, meta_len = 0;
    for (uint32_t i = 0; i < nentries; ++i) {
        const uint8_t* e = rt.data() + 0x10 + (size_t)i * 32;
        const uint64_t off = rd64(e + 16);
        const uint32_t len = rd32(e + 24);
        const uint32_t flags = rd32(e + 28);
        if ((flags & 1u) != 0 && rd32(e) != kBatRegionD1 && rd32(e) != kMetadataRegionD1) {
            err = "VHDX: the region table lists a required region this reader does "
                  "not know; the file may use a newer format";
            return false;
        }
        if (rd32(e) == kBatRegionD1) { bat_off = off; bat_len = len; }
        if (rd32(e) == kMetadataRegionD1) { meta_off = off; meta_len = len; }
    }
    if (bat_len == 0 || meta_len == 0) {
        err = "VHDX: the region table does not list the BAT and metadata regions";
        return false;
    }

    // ---- metadata region: table + items
    if (meta_off + kMetadataTableSize > sz) {
        err = "VHDX: metadata table lies past the end of the image";
        return false;
    }
    std::vector<uint8_t> mt(kMetadataTableSize);
    if (!c.read(meta_off, (uint32_t)mt.size(), mt.data(), err)) return false;
    if (std::memcmp(mt.data(), "metadata", 8) != 0) {
        err = "VHDX: metadata table signature is not 'metadata'";
        return false;
    }
    // [MS-VHDX] 2.6.1.1: signature, 2 reserved bytes, EntryCount (u16). Unlike
    // the headers and the region table it has no checksum; looking for one here
    // refused every real VHDX file.
    const uint32_t mitems = rd16(mt.data() + 10);
    if (mitems > 2047) {
        err = fmt("VHDX metadata table declares %llu entries, above the 2047 it can hold",
                  (unsigned long long)mitems);
        return false;
    }
    uint64_t disk_size = 0, block_size = 0;
    uint32_t logical_sector = 0;
    uint32_t file_flags = 0;
    for (uint32_t i = 0; i < mitems; ++i) {
        const uint8_t* e = mt.data() + 0x20 + (size_t)i * 32;
        const uint32_t off = rd32(e + 16);
        const uint32_t len = rd32(e + 20);
        if (len == 0 || len > (1u << 20) || (uint64_t)off + len > meta_len ||
            meta_off + off + len > sz) {
            err = fmt("VHDX metadata item %llu lies outside the metadata region",
                      (unsigned long long)i);
            return false;
        }
        std::vector<uint8_t> val(len);
        if (!c.read(meta_off + off, len, val.data(), err)) return false;
        if (rd32(e) == kFileParametersD1 && len >= 8) {
            block_size = rd32(val.data());                // BlockSize, then the flags
            file_flags = rd32(val.data() + 4);
        } else if (rd32(e) == kVirtualDiskSizeD1 && len >= 8) {
            disk_size = rd64(val.data());
        } else if (rd32(e) == kLogicalSectorD1 && len >= 4) {
            logical_sector = rd32(val.data());
        }
    }
    if (disk_size == 0 || disk_size > kMaxDiskSize) {
        err = fmt("VHDX virtual disk size %llu bytes is implausible",
                  (unsigned long long)disk_size);
        return false;
    }
    if ((file_flags & 2u) != 0) {
        err = "VHDX: this is a differencing disk (it has a parent); reading it needs "
              "the parent image, which is not part of this file";
        return false;
    }
    if (!is_pow2(block_size) || block_size < (1ull << 20) || block_size > (256ull << 20)) {
        err = fmt("VHDX block size %llu is not a power of two between 1 and 256 MiB",
                  (unsigned long long)block_size);
        return false;
    }
    if (logical_sector != 512 && logical_sector != 4096) {
        err = fmt("VHDX logical sector size %llu is implausible",
                  (unsigned long long)logical_sector);
        return false;
    }

    // ---- BAT
    if (bat_off + bat_len > sz || bat_len % 8 != 0) {
        err = "VHDX: the BAT region lies past the end of the image or is misaligned";
        return false;
    }
    if (bat_len > kMaxVhdxBatBytes) {
        err = fmt("VHDX BAT is %llu bytes, above the 513 MiB format ceiling",
                  (unsigned long long)bat_len);
        return false;
    }
    std::vector<uint8_t> batb((size_t)bat_len);
    if (!c.read(bat_off, (uint32_t)batb.size(), batb.data(), err)) return false;
    r.vhdx_bat.resize((size_t)(bat_len / 8));
    for (size_t i = 0; i < r.vhdx_bat.size(); ++i)
        r.vhdx_bat[i] = rd64(batb.data() + i * 8);

    const uint64_t data_blocks = (disk_size + block_size - 1) / block_size;
    // chunk_ratio: payload blocks per sector-bitmap block. One bitmap block
    // describes 2^23 sectors (a 1 MiB bitmap of 512-byte sectors).
    const uint64_t sectors_per_block = block_size / logical_sector;
    const uint64_t chunk_ratio = (1ull << 23) / sectors_per_block;
    if (chunk_ratio == 0) {
        err = "VHDX: the block size exceeds one sector bitmap's coverage";
        return false;
    }
    const uint64_t need = data_blocks + (data_blocks ? (data_blocks - 1) / chunk_ratio : 0);
    if (r.vhdx_bat.size() < need) {
        err = fmt("VHDX BAT holds %llu entries but the disk needs %llu (truncated)",
                  (unsigned long long)r.vhdx_bat.size(), (unsigned long long)need);
        return false;
    }

    uint64_t allocated = 0;
    for (uint64_t i = 0; i < data_blocks; ++i) {
        const uint64_t chunk = i / chunk_ratio;
        const uint64_t slot = i % chunk_ratio;
        const uint64_t idx = chunk * (chunk_ratio + 1) + slot;
        const uint64_t e = r.vhdx_bat[(size_t)idx];
        const uint64_t state = e & 7;
        const uint64_t off_mb = e >> 20;
        if (state == 7) {
            err = "VHDX: payload blocks in the partially-present state belong to "
                  "differencing disks, which need the parent image";
            return false;
        }
        if (state == 6) {
            if (off_mb == 0 || ((off_mb << 20) + block_size > sz)) {
                err = fmt("BAT entry %llu points outside the image", (unsigned long long)idx);
                return false;
            }
            ++allocated;
        } else if (state > 3) {
            err = fmt("BAT entry %llu carries the reserved state %llu",
                      (unsigned long long)idx, (unsigned long long)state);
            return false;
        }
    }

    r.kind = Kind::vhdx;
    r.virtual_size = disk_size;
    r.vhdx_block_size = block_size;
    r.logical_sector = logical_sector;
    r.chunk_ratio = chunk_ratio;
    r.data_blocks = data_blocks;
    info.kind_name = "VHDX (dynamic)";
    info.block_count = allocated;
    info.block_size = block_size;
    return true;
}

// --------------------------------------------------------------- open/probe
std::unique_ptr<ImageReader> open_container(std::unique_ptr<Container> c, Info& info,
                                            std::string& err) {
    auto r = std::make_unique<ImageReader>();
    r->set_container(std::move(c));
    const uint64_t sz = r->raw_size();

    uint8_t first[8] = {};
    bool looks_vhdx = false;
    if (sz >= sizeof first && r->read_raw(0, sizeof first, first, err) &&
        std::memcmp(first, "vhdxfile", 8) == 0)
        looks_vhdx = true;

    bool done = false;
    if (looks_vhdx) {
        if (!parse_vhdx(*r, info, err)) return nullptr;
        done = true;
    } else if (sz >= kVhdFooterSize) {
        std::vector<uint8_t> foot(kVhdFooterSize);
        if (!r->read_raw(sz - kVhdFooterSize, kVhdFooterSize, foot.data(), err))
            return nullptr;
        if (std::memcmp(foot.data(), "conectix", 8) == 0) {
            if (!parse_vhd_footer(*r, foot.data(), info, err)) return nullptr;
            done = true;
        } else {
            // Tolerate a front-footer-only variant (the footer copy at the start).
            if (!r->read_raw(0, kVhdFooterSize, foot.data(), err)) return nullptr;
            if (std::memcmp(foot.data(), "conectix", 8) == 0) {
                if (!parse_vhd_footer(*r, foot.data(), info, err)) return nullptr;
                done = true;
            }
        }
    }
    if (!done) {
        err = "not a VHD or VHDX image: no 'conectix' footer and no 'vhdxfile' identifier";
        return nullptr;
    }

    info.kind = r->kind;
    info.virtual_size = r->virtual_size;
    info.container_size = sz;

    // Scope the reader to the NTFS volume inside the guest disk.
    find_ntfs_volume(r->virtual_size, *r);
    if (r->part_off + r->part_size > r->virtual_size) {
        err = "the partition table points outside the virtual disk";
        return nullptr;
    }
    info.partition_offset = r->part_off;
    info.partition_size = r->part_size;
    info.ntfs_partition = r->ntfs_partition;
    return r;
}

} // namespace

// ------------------------------------------------------------------ open()
std::unique_ptr<VolumeReader> open(const std::wstring& path, Info& info, std::string& err) {
    info = Info{};
    auto fc = std::make_unique<FileContainer>();
    if (!fc->open(path, err)) return nullptr;

    // Extension hint: it only sharpens the refusal message - the footer /
    // header check is always the authority.
    bool ext_hint = false;
    {
        const size_t dot = path.find_last_of(L'.');
        if (dot != std::wstring::npos) {
            const std::wstring ext = path.substr(dot + 1);
            ext_hint = _wcsicmp(ext.c_str(), L"vhd") == 0 || _wcsicmp(ext.c_str(), L"vhdx") == 0;
        }
    }

    std::string ierr;
    std::unique_ptr<ImageReader> r = open_container(std::move(fc), info, ierr);
    if (!r) {
        err = ext_hint ? ("\"" + wide_to_utf8(path) + "\" does not carry a valid "
                          "VHD/VHDX structure - " + ierr)
                       : ierr;
        info = Info{};
        return nullptr;
    }
    return r;
}

bool probe(const std::wstring& path, Info& info, std::string& err) {
    info = Info{};
    try {
        std::unique_ptr<VolumeReader> r = open(path, info, err);
        return r != nullptr;
    } catch (const std::exception& e) {
        err = e.what();
        info = Info{};
        return false;
    } catch (...) {
        err = "unknown error while probing the image";
        info = Info{};
        return false;
    }
}

} // namespace vhd

// ===========================================================================
// vhd_selftest - in-memory fixtures through the real parse and read paths
// ===========================================================================
namespace vhd {
namespace {

void w16(std::vector<uint8_t>& v, size_t at, uint16_t x) {
    v[at] = (uint8_t)(x & 0xFF);
    v[at + 1] = (uint8_t)(x >> 8);
}
void w32(std::vector<uint8_t>& v, size_t at, uint32_t x) {
    for (int i = 0; i < 4; ++i) v[at + i] = (uint8_t)(x >> (8 * i));
}
void w64(std::vector<uint8_t>& v, size_t at, uint64_t x) {
    for (int i = 0; i < 8; ++i) v[at + i] = (uint8_t)(x >> (8 * i));
}
void wb32(std::vector<uint8_t>& v, size_t at, uint32_t x) {
    for (int i = 0; i < 4; ++i) v[at + i] = (uint8_t)(x >> (8 * (3 - i)));
}
void wb64(std::vector<uint8_t>& v, size_t at, uint64_t x) {
    for (int i = 0; i < 8; ++i) v[at + i] = (uint8_t)(x >> (8 * (7 - i)));
}

struct tcheck {
    std::string out;
    bool all = true;
    void add(bool ok, const char* name, const std::string& detail) {
        out += ok ? "PASS " : "FAIL ";
        out += name;
        if (!detail.empty()) { out += "  (" + detail + ")"; }
        out += '\n';
        if (!ok) all = false;
    }
};

std::vector<uint8_t> pattern(uint64_t size, uint8_t seed) {
    std::vector<uint8_t> v((size_t)size);
    for (size_t i = 0; i < v.size(); ++i) v[i] = (uint8_t)(seed + i * 7);
    return v;
}

// VHD footer: big-endian, checksum computed here (or corrupted on request).
std::vector<uint8_t> vhd_footer(uint32_t type, uint64_t current, uint64_t data_off,
                                bool corrupt) {
    std::vector<uint8_t> f(kVhdFooterSize, 0);
    std::memcpy(f.data(), "conectix", 8);
    w32(f, 0x08, 0);                  // features
    wb32(f, 0x0C, 0x00010000);        // format version
    wb64(f, 0x10, data_off);
    w32(f, 0x18, 0);                  // timestamp
    std::memcpy(f.data() + 0x1C, "dndr", 4);
    w32(f, 0x20, 0x00010000);
    std::memcpy(f.data() + 0x24, "Wi2k", 4);
    wb64(f, 0x28, current);
    wb64(f, 0x30, current);
    wb32(f, 0x3C, type);
    const uint32_t ck = vhd_checksum(f.data(), f.size(), 0x40);
    wb32(f, 0x40, corrupt ? ck ^ 0xFFFFFFFFu : ck);
    return f;
}

// ---- fixed VHD: pattern + footer at the end
std::vector<uint8_t> fixed_vhd(uint64_t data_size, bool corrupt) {
    std::vector<uint8_t> img = pattern(data_size, 0x40);
    const std::vector<uint8_t> f = vhd_footer(2, data_size, 0xFFFFFFFFFFFFFFFFull, corrupt);
    img.insert(img.end(), f.begin(), f.end());
    return img;
}

// ---- dynamic VHD: footer / dyn header / BAT / blocks / footer
constexpr uint64_t kDynBlockSize  = 65536;                       // 64 KiB
constexpr uint64_t kDynEntries    = 2;
constexpr uint64_t kDynVirtual    = kDynBlockSize * kDynEntries; // 128 KiB
constexpr uint64_t kDynHeaderOff  = 512;
constexpr uint64_t kDynBatOff     = 2048;
constexpr uint64_t kDynBlock0Off  = 4096;                        // bitmap sector + data

std::vector<uint8_t> dynamic_vhd(bool corrupt_footer_cksum, bool bad_bat_entry,
                                 uint64_t truncate_at, uint32_t bad_bat_index) {
    std::vector<uint8_t> img;
    const uint64_t bmp_sectors = 1;   // 64 KiB block = 512 bits = 64 bytes
    const uint64_t block_span = (bmp_sectors + kDynBlockSize / 512) * 512;

    const std::vector<uint8_t> f =
        vhd_footer(3, kDynVirtual, kDynHeaderOff, corrupt_footer_cksum);
    img.insert(img.end(), f.begin(), f.end());

    img.resize((size_t)kDynHeaderOff);
    std::vector<uint8_t> dh(kVhdDynHdrSize, 0);
    std::memcpy(dh.data(), "cxsparse", 8);
    wb64(dh, 0x08, 0xFFFFFFFFFFFFFFFFull);           // next data offset
    wb64(dh, 0x10, kDynBatOff);
    wb32(dh, 0x18, 1);                               // header version
    wb32(dh, 0x1C, (uint32_t)kDynEntries);
    wb32(dh, 0x20, (uint32_t)kDynBlockSize);
    const uint32_t dck = vhd_checksum(dh.data(), dh.size(), 0x24);
    wb32(dh, 0x24, dck);
    img.insert(img.end(), dh.begin(), dh.end());

    img.resize((size_t)kDynBatOff + (size_t)kDynEntries * 4);
    for (uint64_t i = 0; i < kDynEntries; ++i) {
        // Block 0 unallocated; block 1 allocated (and out-of-range on request).
        uint32_t e = 0xFFFFFFFFu;
        if (i == bad_bat_index && bad_bat_entry) e = 0x7FFFFFFFu;
        else if (i != 0) e = (uint32_t)((kDynBlock0Off + i * block_span) / 512);
        wb32(img, (size_t)(kDynBatOff + i * 4), e);
    }
    // Blocks: 0 unallocated, 1 pattern.
    const uint64_t blk1_off = kDynBlock0Off + block_span;
    img.resize((size_t)(blk1_off + bmp_sectors * 512 + kDynBlockSize));
    std::memset(img.data() + kDynBlock0Off, 0, (size_t)(bmp_sectors * 512));
    std::memset(img.data() + blk1_off, 0xFF, (size_t)(bmp_sectors * 512));
    const std::vector<uint8_t> pat = pattern(kDynBlockSize, 0x77);
    std::memcpy(img.data() + blk1_off + bmp_sectors * 512, pat.data(), pat.size());

    const std::vector<uint8_t> f2 =
        vhd_footer(3, kDynVirtual, kDynHeaderOff, corrupt_footer_cksum);
    img.insert(img.end(), f2.begin(), f2.end());

    if (truncate_at != 0 && truncate_at < img.size()) img.resize((size_t)truncate_at);
    return img;
}

// ---- VHDX: full dynamic image, 2 x 1 MiB payload blocks
constexpr uint64_t kVhdxBlockSize = 1ull << 20;
constexpr uint64_t kVhdxVirtual   = 2 * kVhdxBlockSize;
constexpr uint64_t kVhdxMetaOff   = 1ull << 20;
constexpr uint64_t kVhdxBatOff    = 2ull << 20;
constexpr uint64_t kVhdxPayload0  = 3ull << 20;

std::vector<uint8_t> vhdx_image(bool corrupt_headers, bool corrupt_region) {
    std::vector<uint8_t> img((size_t)(kVhdxPayload0 + 2 * kVhdxBlockSize), 0);
    std::memcpy(img.data(), "vhdxfile", 8);

    auto write_header = [&](uint64_t seq) {
        std::vector<uint8_t> h(kVhdxHeaderSize, 0);
        std::memcpy(h.data(), "head", 4);
        w64(h, 0x08, seq);
        w16(h, 0x42, 1);                  // format version
        w32(h, 0x44, 0);                  // log length: empty
        const uint32_t ck = vhdx_checksum(h.data(), h.size(), 4);
        w32(h, 0x04, ck);
        return h;
    };
    std::vector<uint8_t> h = write_header(1);
    if (corrupt_headers) w32(h, 0x04, 0);   // zero checksum -> invalid
    std::memcpy(img.data() + 64 * 1024, h.data(), h.size());
    std::vector<uint8_t> h0 = write_header(0);
    if (corrupt_headers) w32(h0, 0x04, 0);
    std::memcpy(img.data() + 128 * 1024, h0.data(), h0.size());

    auto write_region = [&](uint64_t file_off) {
        std::vector<uint8_t> rt(kRegionTableSize, 0);
        std::memcpy(rt.data(), "regi", 4);
        w16(rt, 8, 2);
        // BAT region GUID 2DC27766-F623-4200-9D64-115E9BFD4A08 (mixed endian)
        static const uint8_t g_bat[16] = {0x66, 0x77, 0xc2, 0x2d, 0x23, 0xf6, 0x00, 0x42,
                                          0x9d, 0x64, 0x11, 0x5e, 0x9b, 0xfd, 0x4a, 0x08};
        // Metadata region GUID 8B7CA206-4790-4B9A-B8FE-575F050F886E
        static const uint8_t g_meta[16] = {0x06, 0xa2, 0x7c, 0x8b, 0x90, 0x47, 0x9a, 0x4b,
                                           0xb8, 0xfe, 0x57, 0x5f, 0x05, 0x0f, 0x88, 0x6e};
        std::memcpy(rt.data() + 0x10, g_bat, 16);
        w64(rt, 0x20, kVhdxBatOff);
        w32(rt, 0x28, 16);
        w32(rt, 0x2C, 1);                 // required
        std::memcpy(rt.data() + 0x30, g_meta, 16);
        w64(rt, 0x40, kVhdxMetaOff);
        w32(rt, 0x48, 1u << 20);
        w32(rt, 0x4C, 1);
        const uint32_t ck = vhdx_checksum(rt.data(), rt.size(), 4);
        w32(rt, 0x04, corrupt_region ? ck ^ 0xFFFFu : ck);
        std::memcpy(img.data() + file_off, rt.data(), rt.size());
    };
    write_region(192 * 1024);
    write_region(256 * 1024);

    // Metadata table + items (GUIDs mixed-endian as on disk).
    {
        static const uint8_t g_fileparam[16] = {0x37, 0x67, 0xa1, 0xca, 0x36, 0xfa, 0x43, 0x4d,
                                                0xb3, 0xb6, 0x33, 0xf0, 0xaa, 0x44, 0xe7, 0x6b};
        static const uint8_t g_disksize[16] = {0x24, 0x42, 0xa5, 0x2f, 0x1b, 0xcd, 0x76, 0x48,
                                               0xb2, 0x11, 0x5d, 0xbe, 0xd8, 0x3b, 0xf4, 0xb8};
        static const uint8_t g_logsect[16] = {0x1d, 0xbf, 0x41, 0x81, 0x6f, 0xa9, 0x09, 0x47,
                                              0xba, 0x47, 0xf2, 0x33, 0xa8, 0xfa, 0xab, 0x5f};
        std::vector<uint8_t> mt(kMetadataTableSize, 0);
        std::memcpy(mt.data(), "metadata", 8);
        w16(mt, 10, 3);
        auto item = [&](size_t at, const uint8_t* guid, uint32_t off, uint32_t len) {
            std::memcpy(mt.data() + at, guid, 16);
            w32(mt, at + 16, off);
            w32(mt, at + 20, len);
        };
        item(0x20, g_fileparam, 0x10000, 8);
        item(0x40, g_disksize, 0x10008, 8);
        item(0x60, g_logsect, 0x10010, 4);
        std::memcpy(img.data() + kVhdxMetaOff, mt.data(), mt.size());
        w32(img, (size_t)(kVhdxMetaOff + 0x10000), (uint32_t)kVhdxBlockSize);   // flags stay 0
        w64(img, (size_t)(kVhdxMetaOff + 0x10008), kVhdxVirtual);
        w32(img, (size_t)(kVhdxMetaOff + 0x10010), 512);
    }
    // BAT: both payload blocks fully present
    w64(img, (size_t)kVhdxBatOff, 6ull | ((kVhdxPayload0 >> 20) << 20));
    w64(img, (size_t)(kVhdxBatOff + 8), 6ull | (((kVhdxPayload0 + kVhdxBlockSize) >> 20) << 20));
    const std::vector<uint8_t> a = pattern(kVhdxBlockSize, 0xA0);
    const std::vector<uint8_t> b = pattern(kVhdxBlockSize, 0xB0);
    std::memcpy(img.data() + kVhdxPayload0, a.data(), a.size());
    std::memcpy(img.data() + kVhdxPayload0 + kVhdxBlockSize, b.data(), b.size());
    return img;
}

std::unique_ptr<ImageReader> open_mem(std::vector<uint8_t> bytes, Info& info, std::string& err) {
    auto c = std::make_unique<MemContainer>(std::move(bytes));
    return open_container(std::move(c), info, err);
}

} // namespace

std::vector<uint8_t> test_fixed_footer(uint64_t size) {
    return vhd_footer(2, size, 0xFFFFFFFFFFFFFFFFull, false);
}

bool selftest(std::string& report) {
    tcheck rep;

    // ---- 1. fixed VHD: footer at the end, raw data before it
    {
        const uint64_t dsz = 4096;
        Info info;
        std::string err;
        std::unique_ptr<ImageReader> r = open_mem(fixed_vhd(dsz, false), info, err);
        bool ok = r != nullptr && info.kind == Kind::vhd_fixed &&
                  info.virtual_size == dsz && info.kind_name == "fixed VHD";
        rep.add(ok, "vhd/fixed-open",
                ok ? "kind=fixed size=4096" : (r ? "info mismatch" : err));
        if (ok) {
            std::vector<uint8_t> buf((size_t)dsz);
            const std::vector<uint8_t> want = pattern(dsz, 0x40);
            ok = r->read(0, (uint32_t)dsz, buf.data(), err) &&
                 std::memcmp(buf.data(), want.data(), (size_t)dsz) == 0;
            rep.add(ok, "vhd/fixed-read", ok ? "4096 bytes match" : err);
            std::vector<uint8_t> one(1);
            ok = !r->read(dsz, 1, one.data(), err);
            rep.add(ok, "vhd/fixed-bounds",
                    ok ? "read past the volume refused" : "read accepted");
        }
    }

    // ---- which end of a bitmap byte comes first, and the VHDX limits that a
    // crafted file used to walk past (a heap over-read and a division by zero)
    {
        std::vector<uint8_t> img = dynamic_vhd(false, false, 0, 0);
        const uint64_t blk1 = kDynBlock0Off + 512 + kDynBlockSize;
        img[(size_t)blk1] = 0x80;                 // only the first sector is present
        Info info;
        std::string err;
        auto r = open_mem(img, info, err);
        std::vector<uint8_t> two(1024, 1);
        const bool got = r && r->part_size != 0 && r->read(kDynBlockSize, 1024, two.data(), err);
        const std::vector<uint8_t> pat = pattern(kDynBlockSize, 0x77);
        bool zero = true;
        for (size_t i = 512; i < 1024; ++i) zero = zero && two[i] == 0;
        rep.add(got && std::memcmp(two.data(), pat.data(), 512) == 0 && zero, "vhd/bitmap-bit-order", err);

        std::vector<uint8_t> x = vhdx_image(false, false);
        w16(x, (size_t)kVhdxMetaOff + 10, 0xFFFF);
        rep.add(!open_mem(x, info, err) && err.find("2047") != std::string::npos, "vhdx/metadata-count-refused", err);
        x = vhdx_image(false, false);
        w32(x, (size_t)(kVhdxMetaOff + 0x10000), 512);
        w32(x, (size_t)(kVhdxMetaOff + 0x10010), 4096);
        rep.add(!open_mem(x, info, err) && err.find("block size") != std::string::npos, "vhdx/small-block-refused", err);
    }

    // ---- 2. dynamic VHD: unallocated block reads zeros, allocated via BAT+bitmap
    {
        Info info;
        std::string err;
        std::unique_ptr<ImageReader> r = open_mem(dynamic_vhd(false, false, 0, 0), info, err);
        bool ok = r != nullptr && info.kind == Kind::vhd_dynamic &&
                  info.virtual_size == kDynVirtual && info.block_size == kDynBlockSize &&
                  info.block_count == 1;
        rep.add(ok, "vhd/dynamic-open",
                ok ? "blocks=1/2 block_size=64K" : (r ? "info mismatch" : err));
        if (ok) {
            std::vector<uint8_t> buf(4096, 0xAA);
            ok = r->read(0, 4096, buf.data(), err);
            bool zeroed = true;
            for (const uint8_t x : buf) if (x != 0) zeroed = false;
            rep.add(ok && zeroed, "vhd/dynamic-unallocated",
                    ok && zeroed ? "unallocated block 0 reads zeros" : err);
            const std::vector<uint8_t> want = pattern(kDynBlockSize, 0x77);
            std::vector<uint8_t> cross(1024);
            // The read spans block 0 (unallocated: the tail reads zeros) and
            // the start of block 1 (allocated through the BAT and bitmap).
            std::vector<uint8_t> zero(512, 0);
            ok = r->read(kDynBlockSize - 512, 1024, cross.data(), err) &&
                 std::memcmp(cross.data(), zero.data(), 512) == 0 &&
                 std::memcmp(cross.data() + 512, want.data(), 512) == 0;
            rep.add(ok, "vhd/dynamic-bat-read",
                    ok ? "block 1 matches through the BAT and bitmap" : err);
            std::vector<uint8_t> one(1);
            ok = !r->read(kDynVirtual, 1, one.data(), err);
            rep.add(ok, "vhd/dynamic-bounds",
                    ok ? "read past the virtual size refused" : "read accepted");
        }
    }

    // ---- 3. corrupt checksums (VHD footer, VHDX headers, VHDX region table)
    {
        Info info;
        std::string err;
        std::unique_ptr<ImageReader> r = open_mem(fixed_vhd(4096, true), info, err);
        rep.add(r == nullptr, "vhd/corrupt-footer-checksum",
                r == nullptr ? "refused: " + err : "accepted a corrupt footer");
        info = Info{};
        err.clear();
        r = open_mem(vhdx_image(true, false), info, err);
        rep.add(r == nullptr, "vhd/corrupt-vhdx-headers",
                r == nullptr ? "refused: " + err : "accepted corrupt headers");
        info = Info{};
        err.clear();
        r = open_mem(vhdx_image(false, true), info, err);
        rep.add(r == nullptr, "vhd/corrupt-region-table",
                r == nullptr ? "refused: " + err : "accepted a corrupt region table");
    }

    // ---- 4. out-of-range BAT entry
    {
        Info info;
        std::string err;
        std::unique_ptr<ImageReader> r = open_mem(dynamic_vhd(false, true, 0, 1), info, err);
        rep.add(r == nullptr, "vhd/bat-out-of-range",
                r == nullptr ? "refused: " + err : "accepted an out-of-range BAT entry");
    }

    // ---- 5. truncated file (footer survives at the front, the BAT check fails)
    {
        Info info;
        std::string err;
        std::unique_ptr<ImageReader> r = open_mem(dynamic_vhd(false, false, 2100, 0), info, err);
        rep.add(r == nullptr, "vhd/truncated",
                r == nullptr ? "refused: " + err : "accepted a truncated image");
    }

    // ---- 6. VHDX: full dynamic image through region table, metadata and BAT
    {
        Info info;
        std::string err;
        std::unique_ptr<ImageReader> r = open_mem(vhdx_image(false, false), info, err);
        bool ok = r != nullptr && info.kind == Kind::vhdx &&
                  info.virtual_size == kVhdxVirtual && info.block_size == kVhdxBlockSize &&
                  info.block_count == 2;
        rep.add(ok, "vhd/vhdx-open",
                ok ? "blocks=2 block_size=1M" : (r ? "info mismatch" : err));
        if (ok) {
            std::vector<uint8_t> cross(1024);
            const std::vector<uint8_t> a = pattern(kVhdxBlockSize, 0xA0);
            const std::vector<uint8_t> b = pattern(kVhdxBlockSize, 0xB0);
            ok = r->read(0, 1024, cross.data(), err) &&
                 std::memcmp(cross.data(), a.data(), 1024) == 0;
            rep.add(ok, "vhd/vhdx-block0", ok ? "block 0 matches" : err);
            ok = r->read(kVhdxBlockSize - 512, 1024, cross.data(), err) &&
                 std::memcmp(cross.data(), a.data() + kVhdxBlockSize - 512, 512) == 0 &&
                 std::memcmp(cross.data() + 512, b.data(), 512) == 0;
            rep.add(ok, "vhd/vhdx-cross-block",
                    ok ? "read crossing the block boundary matches" : err);
            std::vector<uint8_t> one(1);
            ok = !r->read(kVhdxVirtual, 1, one.data(), err);
            rep.add(ok, "vhd/vhdx-bounds",
                    ok ? "read past the virtual size refused" : "read accepted");
        }
    }

    // ---- 7. a file that is not a disk image must be refused
    {
        Info info;
        std::string err;
        std::unique_ptr<ImageReader> r = open_mem(pattern(8192, 0x01), info, err);
        rep.add(r == nullptr, "vhd/non-image-refused",
                r == nullptr ? "refused: " + err : "accepted random bytes");
    }

    report += rep.out;
    return rep.all;
}

} // namespace vhd

// cmd_selftest() entry (main.cpp, the `vhd` suite).
bool vhd_selftest(std::string& report) { return vhd::selftest(report); }

} // namespace volundex
