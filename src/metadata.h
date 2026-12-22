// Volundex - document/camera metadata extraction (OOXML, PDF, EXIF, ID3v2)
// SPDX-License-Identifier: Apache-2.0
//
// The "metadata filters" parity row (parity D): a sysadmin
// wants to find documents by author, title, company or camera model. This
// module reads that metadata out of the files a finished scan already knows
// about; query.cpp exposes it as five new query properties and api.cpp as
// GET /api/v1/scans/{id}/meta.
//
// Contract, in one place (same posture as content.cpp):
//   - Read-only. Nothing here opens a file for write, launches a process or
//     touches the network, and the in-memory suite never touches the disk.
//   - Bounded. A file larger than kMetaMaxFileBytes is skipped unread; the
//     whole file (or its head, for JPEG/ID3/PDF tail work) is read under the
//     same cap, so a 40 GB video can never turn one query into an outage.
//   - Format detection is by extension first and magic second: a .docx whose
//     bytes are not a ZIP container is skipped with a reason, never parsed as
//     best-effort garbage, and an unrecognised extension is "unsupported".
//   - Reparse points are the caller's gate: the query engine and the API route
//     refuse to extract from a node with NF_REPARSE, so a symlink can never
//     point an extraction outside the scanned root.
//   - Every failure is a per-file skip reason on MetaProps::skipped, never an
//     exception and never a failed query.
//
// Formats, cheapest first, with the fields each contributes:
//   OOXML  docx/xlsx/pptx  docProps/core.xml + docProps/app.xml read out of the
//          ZIP container: dc:title, dc:creator, cp:lastModifiedBy, Company,
//          Application, dcterms:created/modified.
//   PDF    the /Info dictionary found through the trailer (with a bounded
//          last-megabyte fallback): /Title /Author /Producer (software, with
//          /Creator as fallback) /Company /Subject /CreationDate /ModDate.
//          Literal and hex strings, UTF-16 payloads decoded.
//   JPEG   the first Exif APP1: IFD0 Make/Model/Software/Artist/DateTime/
//          ImageDescription plus the Exif sub-IFD's DateTimeOriginal and
//          DateTimeDigitized. 64 KiB EXIF bound, one APP1 only.
//   MP3    an ID3v2.3/v2.4 tag: TIT2 (title), TPE1 (author). v2.2 and
//          encrypted/compressed frames are skipped with a reason.
#pragma once
#include "common.h"

#include <string>

namespace volundex {

// Files above this are skipped without being opened. ~32 MB, as documented.
constexpr uint64_t kMetaMaxFileBytes = 32ull << 20;

// Extracted properties for one file. A field is empty exactly when the format
// did not carry it (or it was unparseable); `skipped` is empty exactly when
// extraction ran and produced whatever the file offered.
struct MetaProps {
    std::string author;            // dc:creator | /Author | Artist | TPE1
    std::string title;             // dc:title   | /Title  | TIT2
    std::string company;           // app.xml <Company> (OOXML only)
    std::string camera;            // EXIF Make + Model ("Canon Canon EOS R5" folds to "Canon EOS R5")
    std::string software;          // app.xml <Application> | /Producer | EXIF Software
    std::string last_modified_by;  // cp:lastModifiedBy (OOXML only)
    std::string created;           // dcterms:created | /CreationDate (normalised)
    std::string modified;          // dcterms:modified
    std::string skipped;           // "" = extracted; otherwise the honest reason
};

// True when the extension (without the dot, lowercase, e.g. "docx") can carry
// any of the fields above. The query engine uses this to decide which nodes a
// metadata property is worth opening a file for, and the API to decide which
// extensions a metadata-less query sweeps.
bool meta_ext_supported(const std::string& ext_no_dot);

// Extraction from bytes the caller already holds. `path` supplies only the
// extension and the skip messages; no I/O happens here. This is also what the
// selftest drives, so the suite stays off the disk.
MetaProps meta_from_buffer(const std::string& path, const std::string& bytes);

// Read-only extraction straight from a file. `size` is the node size the scan
// already recorded: above the cap the file is skipped unread, and a size of 0
// is treated as "nothing to extract". Fillures land in MetaProps::skipped.
MetaProps meta_extract_file(const std::string& path, uint64_t size);

// In-memory test suite: a synthetic docx built in memory (core.xml with a
// creator), a JPEG APP1 block with Make/Model, a PDF /Info dictionary, an
// unsupported binary that is skipped, an ID3v2 tag, and one `author~` query
// through the predicate engine. Never touches the disk. One PASS/FAIL line
// per case in the suite format; true when every check passed.
bool metadata_selftest(std::string& report);

} // namespace volundex
