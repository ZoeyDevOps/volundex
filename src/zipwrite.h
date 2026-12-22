// Volundex - streaming ZIP writer + paths-list reader (TreeSize parity rows 196/197)
// SPDX-License-Identifier: Apache-2.0
//
// Row 196 "Zip the results / archive found files" needs a writer; row 197
// "Paths-only list export and re-import" needs the import half. Both live here
// so main.cpp can wire `volundex zip <snapshot> --out a.zip` and `--paths-from
// FILE` without a new dependency: the format is written by hand (local file
// headers as entries are added, central directory + EOCD at finish), CRC-32 is
// snapshot.cpp's snapshot_crc32() (same reflected 0xEDB88320 polynomial the
// reader in zip.cpp verifies against), and entries are STORED, not deflated -
// the reader already inflates, the writer needs no compressor yet.
//
// Two formats per entry, both standard zip:
//   * zip_add_bytes  knows the payload upfront, so the local header carries
//                    the real CRC and sizes (flag 0x0800 = UTF-8 name).
//   * zip_add_file   streams the disk file through in 1 MiB chunks, so the
//                    local header carries zeros with flag bit 3 set and the
//                    CRC/sizes land in a data descriptor after the payload;
//                    the central directory (authoritative either way) carries
//                    the real values. Memory stays bounded for a 4 GiB file.
//
// ZIP64 is refused, not emulated: past 4 GiB of archive, past 65,535 entries
// or past a 4 GiB entry the caller gets a clear error instead of a truncated
// archive. A disk analyser can always split an archive; it cannot repair one.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace volundex {

// An archive being written. `bytes` is the archive length so far; the rest is
// writer state that callers should leave alone (it is public so the struct
// stays plain, like ZipArchive in zip.h).
struct ZipWrite {
    std::string path;    // target file; empty for the in-memory form
    uint64_t entries = 0;
    uint64_t bytes = 0;  // archive bytes appended so far
    bool closed = false;

    void* handle = nullptr;   // file-backed: the HANDLE, cast
    std::string mem;          // in-memory archive
    std::string pending;      // buffered writes for the file-backed form
    bool failed = false;      // latched: one hard write error poisons the file
    std::string why;          // the first hard error, re-reported at finish

    struct Rec {              // one central-directory record, built per entry
        std::string name;
        uint32_t crc = 0;
        uint64_t size = 0;        // uncompressed
        uint64_t csize = 0;       // == size: entries are stored
        uint64_t local_off = 0;
        uint16_t dos_time = 0;
        uint16_t dos_date = 0;
        uint16_t flags = 0x0800;  // UTF-8 name; streamed entries also set bit 3
    };
    std::vector<Rec> recs;
};

// Opens (and truncates) the archive file. Refuses to overwrite a file it
// cannot open for writing; reports the Windows error.
bool zip_write_create(const std::string& path, ZipWrite& zw, std::string& err);

// Opens an archive that accumulates in memory (the selftest's form; callers
// that already hold a file handle of their own could write zw.mem afterwards).
bool zip_write_create_mem(ZipWrite& zw, std::string& err);

// Streams the file at `disk_path` into the archive as `archive_name`.
bool zip_add_file(ZipWrite& zw, const std::string& disk_path,
                  const std::string& archive_name, std::string& err);

// Adds an in-memory payload as `archive_name`.
bool zip_add_bytes(ZipWrite& zw, const std::string& data,
                   const std::string& archive_name, std::string& err);

// Writes the central directory and the end-of-central-directory record. Any
// earlier hard error surfaces here; on failure the partial file is deleted, so
// a refused archive never stays behind half-written.
bool zip_write_finish(ZipWrite& zw, std::string& err);

// Gives up: closes the handle and deletes the partial file (no-op in memory).
void zip_write_abort(ZipWrite& zw);

// Row 196's "archive the found files" half: maps a scanned path onto the entry
// name used inside the zip ("files/<relative path>"). Returns "" when the path
// is outside `root` or contains an unsafe component, so a caller refuses it
// instead of writing a traversing name. Case-insensitive root prefix, like the
// scanner.
std::string zip_source_entry_name(const std::string& root, const std::string& path);

// Row 197's import half. `text` is a paths-only list: one path per line, '#'
// comments (whole-line only - '#' is legal inside a Windows path), blank lines
// skipped, a UTF-8/UTF-16LE/UTF-16BE BOM honoured, surrounding double quotes
// stripped for paths with spaces. Every accepted line must name an existing
// file or directory; the first that does not fails with its line number in
// `err` and nothing is returned. Returns false with `err` set on any failure.
bool paths_list_read(const std::string& text, std::vector<std::string>& paths,
                     std::string& err);

// Proves the writer (both entry forms, the CRC chunk arithmetic, the ZIP64
// refusals, the name guards) and the paths-list reader on scratch files under
// the temp directory. One PASS/FAIL line per case, like the other suites.
bool zipwrite_selftest(std::string& report);

} // namespace volundex
