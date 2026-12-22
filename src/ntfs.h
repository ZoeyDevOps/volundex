// Volundex - open-source disk space intelligence
// SPDX-License-Identifier: Apache-2.0
//
// ntfs.h - raw NTFS volume structures and the pure byte-level helpers the
// $MFT scanner is built from.
//
// Everything below is a byte-for-byte mirror of the NTFS on-disk format, laid
// out with pack(1) so the offsets in the comments can be checked against the
// linux-ntfs / Microsoft "NTFS Documentation" tables. No Windows SDK headers
// are used: the kernel happens to hand the same bytes back from
// FSCTL_GET_NTFS_FILE_RECORD, and keeping the layout here means the parser and
// its self-test see exactly the same definitions.
//
// Offsets the code below refers to (record relative unless stated):
//
//   MFT FILE record header .................................................
//     0x00 char[4]  signature "FILE"
//     0x04 uint16   usa_offset        offset of the update sequence array
//     0x06 uint16   usa_count         entries in the USA (1 + sector count)
//     0x08 uint64   lsn               $LogFile sequence number
//     0x10 uint16   sequence          record sequence number
//     0x12 uint16   link_count        hard link count
//     0x14 uint16   attrs_offset      first attribute
//     0x16 uint16   flags             0x01 in use, 0x02 directory
//     0x18 uint32   bytes_in_use      attributes end here
//     0x1C uint32   bytes_allocated   record stride
//     0x20 uint64   base_file_ref     non-zero on extension records
//     0x28 uint16   next_attr_id
//     0x2A uint16   padding (NTFS 1.x ended the header here)
//     0x2C uint32   record_number     MFT index, NTFS 3.1+
//     0x30          update sequence array (usa_count * uint16)
//
//   Attribute header ......................................................
//     0x00 uint32   type             0x10 SI, 0x20 list, 0x30 FILE_NAME,
//                                    0x80 $DATA, 0xFFFFFFFF = end marker
//     0x04 uint32   length           whole attribute, 8-byte aligned
//     0x08 uint8    non_resident
//     0x09 uint8    name_length      UTF-16 code units
//     0x0A uint16   name_offset
//     0x0C uint16   flags            0x0001 compressed, 0x8000 sparse
//     0x0E uint16   attribute_id
//   resident tail
//     0x10 uint32   value_length
//     0x14 uint16   value_offset
//   non-resident tail
//     0x10 uint64   lowest_vcn
//     0x18 uint64   highest_vcn
//     0x20 uint16   runlist_offset
//     0x22 uint16   compression_unit
//     0x28 uint64   allocated_size
//     0x30 uint64   data_size
//     0x38 uint64   initialized_size
//
//   $STANDARD_INFORMATION (attribute value) ...............................
//     0x00 uint64   ctime           creation time
//     0x08 uint64   mtime           last data modification
//     0x10 uint64   mft_mtime       last MFT change
//     0x18 uint64   atime
//     0x20 uint32   file attributes (FILE_ATTRIBUTE_*)
//
//   FILE_NAME (attribute value) ...........................................
//     0x00 uint64   parent_ref      low 48 bits = parent record number
//     0x08 uint64   ctime
//     0x10 uint64   mtime
//     0x18 uint64   mft_mtime
//     0x20 uint64   atime
//     0x28 uint64   allocated_size
//     0x30 uint64   real_size
//     0x38 uint32   file attributes (0x10000000 marks a directory here)
//     0x3C uint32   reparse / EA size
//     0x40 uint8    name_length     characters
//     0x41 uint8    namespace       0 POSIX, 1 Win32, 2 DOS, 3 Win32&DOS
//     0x42          UTF-16LE name, name_length code units
//
//   Runlist (mapping pairs, non-resident attributes) ......................
//     Each entry starts with a header byte: low nibble = byte count of the
//     run length field, high nibble = byte count of the LCN delta field.
//     The length is unsigned little-endian; the delta is signed little-endian
//     (sign-extended from its top byte) and is added to the previous LCN.
//     A header byte of 0x00 terminates the list. A zero high nibble with a
//     non-zero length nibble encodes a sparse run: there are no LCN bytes and
//     the LCN does not move. (The low nibble is never zero for a real run -
//     a 0x00 header is the terminator, not a sparse encoding.)
//
// <string> is pulled in only because the required self-test signature takes a
// std::string& report; nothing else outside <cstdint> is needed here.
#pragma once
#include <cstdint>
#include <string>

namespace ntfs {

// Low 48 bits of a file reference number are the record number, the high 16
// bits are the sequence number used to tell reused records apart.
constexpr uint64_t kFrnMask = 0x0000FFFFFFFFFFFFull;

// ------------------------------------------------------------ ioctl payloads
// FSCTL_GET_NTFS_VOLUME_DATA output. Same layout as NTFS_VOLUME_DATA_BUFFER:
// five LARGE_INTEGERs, four DWORDs, five LARGE_INTEGERs = 0x60 bytes.
struct volume_data {
    int64_t  volume_serial;             // 0x00
    int64_t  number_sectors;            // 0x08
    int64_t  total_clusters;            // 0x10
    int64_t  free_clusters;             // 0x18
    int64_t  total_reserved;            // 0x20
    uint32_t bytes_per_sector;          // 0x28
    uint32_t bytes_per_cluster;         // 0x2C
    uint32_t bytes_per_record;          // 0x30 BytesPerFileRecordSegment
    uint32_t clusters_per_record;       // 0x34
    int64_t  mft_valid_data_length;     // 0x38
    int64_t  mft_start_lcn;             // 0x40
    int64_t  mft2_start_lcn;            // 0x48
    int64_t  mft_zone_start;            // 0x50
    int64_t  mft_zone_end;              // 0x58
};

// FSCTL_GET_NTFS_FILE_RECORD input: just the reference number.
struct file_record_input {
    int64_t file_ref;                   // 0x00
};

// FSCTL_GET_NTFS_FILE_RECORD output header. The SDK declares the payload as
// BYTE FileRecordBuffer[1] straight after FileRecordLength, so the record
// starts at byte offset 12 - not at sizeof(), which is padded to 16.
struct file_record_output {
    int64_t  file_ref;                  // 0x00
    uint32_t record_len;                // 0x08
};
constexpr uint32_t kFileRecordDataOffset = 12;

// No NTFS record may describe more than a volume can hold: 256 TiB is the
// format's ceiling. Records that claim more are corrupt or only partially
// mapped, and summing them produced exabyte totals. Pure so the boundary is
// covered by `volundex selftest` rather than only by an elevated run.
inline bool plausible_record_size(uint64_t size, uint64_t alloc) noexcept {
    constexpr uint64_t kMax = 1ull << 48;   // 256 TiB
    return size <= kMax && alloc <= kMax;
}

// M4: did the record sweep stop before the end of $MFT? True only when the
// safety cap was reached with records still unread; hitting the cap exactly
// when the table ends is a complete scan.
inline bool mft_scan_truncated(uint64_t processed, uint32_t rec_size,
                               uint64_t mft_bytes, uint64_t cap) noexcept {
    return processed >= cap && processed * (uint64_t)rec_size < mft_bytes;
}

// M4: do the decoded $MFT extents cover the whole table? Sparse holes count
// towards coverage: they hold no data, but the records inside them still
// belong to the table. A shortfall is also how "$MFT's runlist continues in
// an extension record" is detected: a $DATA attribute split by $ATTRIBUTE_LIST
// has its size fields repeated in every part, but record 0's runlist then
// maps only its own VCN range.
inline bool mft_extents_cover(uint64_t total_clusters, uint32_t cluster_bytes,
                              uint64_t valid_len) noexcept {
    if (cluster_bytes == 0) return false;
    const uint64_t need = valid_len / cluster_bytes + (valid_len % cluster_bytes ? 1u : 0u);
    return total_clusters >= need;
}

// A FILE record's own length field is untrusted input. Clamp it to the smallest
// of: the configured record size, the bytes this buffer can hold past the IOCTL
// header, and the bytes the driver actually wrote. Pure, so the boundary cases
// are testable without an elevated volume formatted with 64 KiB records.
inline uint32_t clamp_record_len(uint32_t declared, uint32_t rec_size,
                                 uint32_t owned, uint32_t written) noexcept {
    uint32_t cap = rec_size < owned ? rec_size : owned;
    if (written < cap) cap = written;
    return declared < cap ? declared : cap;
}

// --------------------------------------------------------- on-disk structures
#pragma pack(push, 1)

struct record_header {
    char     magic[4];                  // 0x00 "FILE"
    uint16_t usa_offset;                // 0x04
    uint16_t usa_count;                 // 0x06
    uint64_t lsn;                       // 0x08
    uint16_t sequence;                  // 0x10
    uint16_t link_count;                // 0x12
    uint16_t attrs_offset;              // 0x14
    uint16_t flags;                     // 0x16
    uint32_t bytes_in_use;              // 0x18
    uint32_t bytes_allocated;           // 0x1C
    uint64_t base_file_ref;             // 0x20
    uint16_t next_attr_id;              // 0x28
    uint16_t header_pad;                // 0x2A
    uint32_t record_number;             // 0x2C
};                                      // 0x30

struct attr_header {
    uint32_t type;                      // 0x00
    uint32_t length;                    // 0x04
    uint8_t  non_resident;              // 0x08
    uint8_t  name_len;                  // 0x09
    uint16_t name_off;                  // 0x0A
    uint16_t flags;                     // 0x0C
    uint16_t attr_id;                   // 0x0E
};

struct attr_resident_tail {
    uint32_t value_len;                 // 0x10
    uint16_t value_off;                 // 0x14
    uint8_t  indexed;                   // 0x16
    uint8_t  pad;                       // 0x17
};

// Starts at attribute offset 0x10; the comments give the absolute offsets.
// sizeof() includes the optional trailing compressed_size field - the
// mandatory non-resident part is 0x40 bytes from the attribute start.
struct attr_nonresident_tail {
    uint64_t lowest_vcn;                // 0x10
    uint64_t highest_vcn;               // 0x18
    uint16_t runlist_off;               // 0x20
    uint16_t compression_unit;          // 0x22
    uint32_t pad;                       // 0x24
    uint64_t alloc_size;                // 0x28
    uint64_t data_size;                 // 0x30
    uint64_t init_size;                 // 0x38
    uint64_t compressed_size;           // 0x40, only when compressed
};

struct file_name {
    uint64_t parent_ref;                // 0x00
    uint64_t ctime;                     // 0x08
    uint64_t mtime;                     // 0x10
    uint64_t mft_mtime;                 // 0x18
    uint64_t atime;                     // 0x20
    uint64_t alloc_size;                // 0x28
    uint64_t real_size;                 // 0x30
    uint32_t file_flags;                // 0x38
    uint32_t reparse_or_ea;             // 0x3C
    uint8_t  name_len;                  // 0x40
    uint8_t  name_space;                // 0x41
    // uint16_t name[name_len]          // 0x42, UTF-16LE
};

// First 0x24 bytes of $STANDARD_INFORMATION - everything the scanner needs.
// (v3 continues with owner_id 0x30, security_id 0x34, quota 0x38, usn 0x40.)
struct std_info_head {
    uint64_t ctime;                     // 0x00
    uint64_t mtime;                     // 0x08
    uint64_t mft_mtime;                 // 0x10
    uint64_t atime;                     // 0x18
    uint32_t file_flags;                // 0x20
};

#pragma pack(pop)

// Layout guards: compile-time proof that the pack(1) declarations match the
// offsets quoted above. Uses the compiler builtin so <cstddef> is not needed.
#if defined(__clang__) || defined(__GNUC__)
static_assert(sizeof(record_header) == 0x30, "MFT record header must be 0x30 bytes");
static_assert(__builtin_offsetof(record_header, attrs_offset) == 0x14, "attrs_offset");
static_assert(__builtin_offsetof(record_header, flags) == 0x16, "flags");
static_assert(__builtin_offsetof(record_header, bytes_in_use) == 0x18, "bytes_in_use");
static_assert(__builtin_offsetof(record_header, base_file_ref) == 0x20, "base_file_ref");
static_assert(sizeof(attr_header) == 0x10, "attribute header must be 0x10 bytes");
// attr_nonresident_tail starts at attribute offset 0x10, so its own member
// offsets are the absolute ones minus 0x10.
static_assert(__builtin_offsetof(attr_nonresident_tail, runlist_off) == 0x10, "runlist_off");
static_assert(__builtin_offsetof(attr_nonresident_tail, data_size) == 0x20, "data_size");
static_assert(__builtin_offsetof(file_name, real_size) == 0x30, "FILE_NAME real_size");
static_assert(__builtin_offsetof(file_name, file_flags) == 0x38, "FILE_NAME flags");
static_assert(__builtin_offsetof(file_name, name_len) == 0x40, "FILE_NAME name_len");
static_assert(__builtin_offsetof(file_name, name_space) == 0x41, "FILE_NAME namespace");
static_assert(sizeof(file_name) == 0x42, "FILE_NAME fixed part ends at the name");
static_assert(sizeof(std_info_head) == 0x24, "STANDARD_INFORMATION head");
static_assert(sizeof(volume_data) == 0x60, "NTFS_VOLUME_DATA_BUFFER is 0x60 bytes");
#endif

// ------------------------------------------------------------------ constants
enum attr_type : uint32_t {
    kAttrStandardInformation  = 0x10,
    kAttrAttributeList        = 0x20,
    kAttrFileName             = 0x30,
    kAttrObjectId             = 0x40,
    kAttrSecurityDescriptor   = 0x50,
    kAttrVolumeName           = 0x60,
    kAttrVolumeInformation    = 0x70,
    kAttrData                 = 0x80,
    kAttrIndexRoot            = 0x90,
    kAttrIndexAllocation      = 0xA0,
    kAttrBitmap               = 0xB0,
    kAttrReparsePoint         = 0xC0,
    kAttrEaInformation        = 0xD0,
    kAttrEa                   = 0xE0,
    kAttrPropertySet          = 0xF0,
    kAttrLoggedUtilityStream  = 0x100,
    kAttrEnd                  = 0xFFFFFFFFu     // end marker in the record
};

enum attr_flags : uint16_t {
    kAttrFlagCompressed = 0x0001,
    kAttrFlagEncrypted  = 0x4000,
    kAttrFlagSparse     = 0x8000
};

// FILE_ATTRIBUTE_* bits as they appear in FILE_NAME and $STANDARD_INFORMATION.
// NTFS stores 0x10000000 for directories in FILE_NAME / index entries, while
// the Win32 API uses 0x10; both are accepted as "this is a directory".
enum file_attr : uint32_t {
    kFileReadOnly     = 0x00000001,
    kFileHidden       = 0x00000002,
    kFileSystem       = 0x00000004,
    kFileDirectory    = 0x00000010,
    kFileArchive      = 0x00000020,
    kFileSparse       = 0x00000200,
    kFileReparsePoint = 0x00000400,
    kFileCompressed   = 0x00000800,
    kFileOffline      = 0x00001000,   // data moved to offline storage
    kFileEncrypted    = 0x00004000,
    kFileRecallOnOpen = 0x00040000,   // content recalled when the file is opened
    kFileRecallOnDataAccess = 0x00400000,  // content recalled when data is read
    kFileDirOnDisk    = 0x10000000     // directory bit used inside FILE_NAME
};

// Cloud-tiered files: Windows sets these on OneDrive / Azure File Sync / HSM
// placeholders, where the bytes live in the cloud and *any* read pulls them
// back down. A content scan that opens such a file triggers the download (the
// "recall storm" TreeSize's file-search options let you switch off), so the
// scanners mark them and the hashing paths skip them.
constexpr uint32_t kFileCloudPlaceholder = kFileRecallOnOpen | kFileRecallOnDataAccess;

inline bool attrs_are_cloud_placeholder(uint32_t file_attributes) noexcept {
    return (file_attributes & kFileCloudPlaceholder) != 0;
}

enum name_space : uint8_t {
    kNsPosix    = 0,
    kNsWin32    = 1,
    kNsDos      = 2,
    kNsWin32Dos = 3
};

enum record_flags : uint16_t {
    kRecordInUse   = 0x0001,
    kRecordDirectory = 0x0002
};

// Minimum attribute record lengths, measured from the first byte of the
// attribute header (0x10 header + resident tail, or + the 0x30 non-resident
// tail that ends at initialized_size).
constexpr uint32_t kResidentAttrMin    = 0x18;
constexpr uint32_t kNonResidentAttrMin = 0x40;

// ------------------------------------------------------------------- helpers
// FILETIME (100 ns ticks since 1601-01-01 UTC) -> unix seconds. Signed math so
// pre-1970 timestamps come out negative instead of wrapping.
int64_t filetime_to_unix(uint64_t ft);

// Verify and apply the update sequence array of a record of rec_len bytes:
//   0x04 usa_offset, 0x06 usa_count, USA[0] is the update sequence number and
//   USA[1..] are the saved last-two-bytes of each stride. The stride is
//   rec_len / (usa_count - 1) - deriving it from the record itself is the only
//   correct source, because on 4K-native volumes bytes_per_sector is 4096
//   while every MFT record keeps its 512-byte fixup strides (M5). Every
//   stride tail must equal the USN; on success each tail is restored to its
//   saved value. All tails are verified before any byte is written, so a
//   rejected record is left untouched. Returns false on any mismatch or
//   out-of-range field.
bool apply_fixup(uint8_t* rec, uint32_t rec_len);

// One decoded run. lcn is -1 for a sparse hole (clusters were allocated
// logically but hold no data on disk).
struct run {
    int64_t  lcn;
    uint64_t clusters;
    bool     sparse;
};

enum run_error : uint32_t {
    kRunOk        = 0,
    kRunTruncated = 1,   // ran off the end before the 0x00 terminator
    kRunBadHeader = 2,   // nibble sizes out of range
    kRunZeroLength = 3,  // a run of zero clusters is invalid
    kRunNegativeLcn = 4, // delta drove the LCN below zero
    kRunOverflow  = 5    // cluster count or LCN overflow
};

struct runlist_iter {
    const uint8_t* data = nullptr;
    uint32_t len = 0;
    uint32_t pos = 0;
    int64_t  lcn = 0;
    uint64_t total_clusters = 0;
    uint32_t error = kRunOk;
    bool     done = false;
};

void runlist_init(runlist_iter* it, const uint8_t* data, uint32_t len);
bool runlist_next(runlist_iter* it, run* out);

// Decoded view of one attribute inside a record. Only the fields that belong to
// the attribute's residency form are set.
struct attr_view {
    uint32_t type = 0;
    uint32_t length = 0;
    uint32_t offset = 0;       // attribute offset inside the record
    uint8_t  non_resident = 0;
    uint8_t  name_len = 0;
    uint16_t name_off = 0;
    uint16_t flags = 0;
    // resident
    uint32_t value_len = 0;
    uint16_t value_off = 0;
    // non-resident
    uint64_t lowest_vcn = 0;
    uint64_t highest_vcn = 0;
    uint64_t alloc_size = 0;
    uint64_t data_size = 0;
    uint64_t init_size = 0;
    // 0x30 past the non-resident tail, only when the attribute is compressed
    // or sparse: the real on-disk footprint (0 for a fully sparse stream).
    // Zero when the field is absent.
    uint64_t compressed_size = 0;
    uint16_t runlist_off = 0;
    uint32_t runlist_len = 0;  // bytes from runlist_off to the attribute end
};

struct attr_iter {
    const uint8_t* rec = nullptr;
    uint32_t used = 0;
    uint32_t pos = 0;
    bool malformed = false;   // walk stopped on bad data, not on the end marker
};

// Offset of the non-resident tail (lowest_vcn) inside a non-resident
// attribute: immediately after the 0x10-byte header for unnamed attributes,
// otherwise after the name, 8-byte aligned (the tail is full of u64 fields).
inline uint32_t attr_nonresident_tail_off(const attr_view& av) noexcept {
    if (av.name_len == 0) return 0x10;
    return ((uint32_t)av.name_off + (uint32_t)av.name_len * 2u + 7u) & ~7u;
}

// True when the optional compressed_size field (0x30 past the tail) is inside
// the attribute. The field exists only for compressed or sparse attributes;
// for those, allocated_size (0x28 past the tail - 0x28 in the unnamed case)
// is the logical allocation and compressed_size is the real on-disk footprint.
inline bool attr_has_compressed_size(const attr_view& av) noexcept {
    return (av.flags & (kAttrFlagCompressed | kAttrFlagSparse)) != 0 &&
           av.length >= attr_nonresident_tail_off(av) + 0x38u;
}

void attr_iter_init(attr_iter* it, const uint8_t* rec, uint32_t used, uint16_t attrs_off);
bool attr_iter_next(attr_iter* it, attr_view* out);

// ---------------------------------------------------------------- self test
// Exercises runlist decoding (sparse hole, negative delta, 3-byte fields),
// USA fixup (valid + corrupted sector), attribute iteration (resident and
// non-resident) and FILETIME conversion on synthetic byte buffers.
// Appends one "PASS name detail" / "FAIL name detail" line per case to report
// and returns true only when every case passed.
bool ntfs_self_test(std::string& report);

} // namespace ntfs
