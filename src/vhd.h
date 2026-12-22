// Volundex - read-only VHD / VHDX disk-image reader
// SPDX-License-Identifier: Apache-2.0
//
// vhd.h - public interface of the disk-image target.
//
// An admin who keeps a backup image or a Hyper-V disk wants to know what is
// inside it without mounting it (mounting needs administrator rights and
// changes the image). This module detects and opens a VHD/VHDX file, validates
// every on-disk structure it relies on and serves byte ranges of the NTFS
// volume found inside it through VolumeReader - the byte-range seam the $MFT
// engine reads through (scan_mft in mft.cpp).
//
// Formats (see vhd.cpp for the structure tables):
//   * fixed VHD      - raw image with a 512-byte 'conectix' footer at the end
//   * dynamic VHD    - footer + dynamic disk header + block allocation table
//   * VHDX           - 'vhdxfile' identifier, 4-KB headers, region table,
//                      metadata region and BAT (dynamic/fixed; a differencing
//                      VHDX is refused - it needs its parent disk)
//   * differencing VHD is likewise refused.
//
// The reader is strictly read-only: it opens the image with GENERIC_READ and
// FILE_SHARE_* read shares, never writes, never mounts, and refuses reads
// outside the file. Every structure is checksummed or bounds-checked before
// use, so a corrupt image fails with a named defect instead of returning
// garbage that would then be parsed as an NTFS volume.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace volundex {
namespace vhd {

enum class Kind { none, vhd_fixed, vhd_dynamic, vhd_differencing, vhdx, vhdx_differencing };

// What was detected and opened. Reported by `volundex scan <image> --vhd`.
struct Info {
    Kind kind = Kind::none;
    std::string kind_name;          // "fixed VHD", "dynamic VHD", "VHDX (dynamic)", ...
    uint64_t virtual_size = 0;      // bytes the guest disk reports
    uint64_t container_size = 0;    // size of the image file itself
    uint64_t block_count = 0;       // allocated data blocks (0 for a fixed VHD)
    uint64_t block_size = 0;        // dynamic block size, 0 for a fixed VHD
    // The partition the reader is scoped to (guest-disk byte offsets). When no
    // partition table or NTFS boot sector could be found the reader falls back
    // to the whole disk and ntfs_partition is false; the boot-sector parse in
    // mft.cpp then produces the actual refusal.
    uint64_t partition_offset = 0;
    uint64_t partition_size = 0;
    bool ntfs_partition = false;
};

// Read-only byte-range reader over the volume found inside the image. All
// offsets are volume-relative (partition-relative when a partition was found);
// size() is the volume size in bytes. The MFT engine reads boot sector, $MFT
// record 0 and the record sweep through exactly this interface.
class VolumeReader {
public:
    virtual ~VolumeReader() = default;
    // Reads len bytes at off. Returns false (err set) when the range leaves
    // the volume/image or the file read fails. Never writes anything.
    virtual bool read(uint64_t off, uint32_t len, uint8_t* buf, std::string& err) = 0;
    virtual uint64_t size() const = 0;
};

// Detects the format from the extension AND by reading the footer/header of
// the file, validates the structures and returns a reader scoped to the NTFS
// partition inside. Returns nullptr with err set for anything that is not a
// VHD/VHDX image, carries a corrupt structure, or needs features this reader
// does not implement (differencing disks, a VHDX with a non-empty log).
std::unique_ptr<VolumeReader> open(const std::wstring& path, Info& info, std::string& err);

// The same detection and validation as open(), used by the CLI banner before
// the scan starts. Cheap: the file is opened, the structures read and the
// handle closed again.
bool probe(const std::wstring& path, Info& info, std::string& err);

// In-memory self-test: fixed footer, dynamic footer+BAT, corrupt checksum,
// out-of-range BAT entry, truncated file, non-image refusal and reads that
// cross block boundaries. Appends one PASS/FAIL line per case to report and
// returns true only when every case passed.
bool selftest(std::string& report);

// For self-tests elsewhere: the 512-byte footer of a fixed VHD of `size` bytes.
std::vector<uint8_t> test_fixed_footer(uint64_t size);

} // namespace vhd

// cmd_selftest() entry: the `vhd` suite (implemented in vhd.cpp).
bool vhd_selftest(std::string& report);

} // namespace volundex
