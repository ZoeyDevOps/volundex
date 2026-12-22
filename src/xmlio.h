// Volundex - XML snapshot I/O: write the report XML schema, read it back
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "common.h"
#include "report.h"
#include <cstdint>
#include <string>

namespace volundex {

// ---------------------------------------------------------------------------
// Writing
// ---------------------------------------------------------------------------
// A saved scan in XML is exactly the document report_xml() emits:
//
//   <?xml version="1.0" encoding="UTF-8"?>
//   <volundex product="Volundex" version="1.0.0">
//     <meta root="C:\" engine="mft" host="pc" scanned="..." elapsed_s="1.2"
//           size="..." allocated="..." files="..." folders="..." [scope="..."]/>
//     <root>
//       <folder name="Windows" size="..." allocated="..." files="..." folders="..."
//               modified="2024-01-02 03:04:05" [truncated="true"]>
//         <file name="a.txt" size="..." allocated="..." modified="..."/>
//       </folder>
//     </root>
//   </volundex>
//
// xml_write() delegates to report_xml() rather than duplicating the emitter, so
// the two can never drift: a file written here is byte-identical to the one
// the /export path produces for the same options. XmlWriteOptions carries the
// same ReportMeta/ReportOptions pair the report writers take.
struct XmlWriteOptions {
    ReportMeta    meta;
    ReportOptions opts;
};

bool xml_write(const Tree& t, const XmlWriteOptions& o, std::string& out, std::string& err);

// ---------------------------------------------------------------------------
// Reading
// ---------------------------------------------------------------------------
// The <meta> attributes of a saved scan, surfaced so a caller can show where a
// reloaded tree came from (and so two saved scans can be compared by scan
// date). Every field keeps its writer spelling; parsed, not copied.
struct XmlMeta {
    std::string root;          // scan root path, UTF-8
    std::string engine;
    std::string host;
    int64_t     scanned_unix = 0;
    double      elapsed_s    = 0;
    uint64_t    size         = 0;
    uint64_t    alloc        = 0;
    uint64_t    files        = 0;
    uint64_t    dirs         = 0;
    std::string scope;         // present only on scoped exports
};

// Reads report_xml() output back into a Tree: parent/child links, names,
// sizes/allocations, mtime and flags (dir/hidden/system/... from the `attrs`
// attribute when the export carried it, dir-ness always). The tree is
// re-aggregated on load, so rollups are self-consistent even for documents
// that were written scoped or truncated at the writer's 12-folder depth cut.
//
// The parser is a hand-written scanner over the bytes - no library. It is
// tolerant of attribute order, quoting style, whitespace and comments, but
// strict about structure: only the schema above, only <volundex> at the top,
// <meta> before <root>, folders/files only inside <root> or <folder>, and
// whitespace-only text. Hostile input rules:
//
//   - DTDs, DOCTYPEs and entity declarations are refused outright (XXE and
//     billion-laughs); only the five predefined entities and numeric
//     character references are decoded.
//   - Nesting deeper than 4096 elements is refused.
//   - More than 20,000,000 elements is refused.
//   - Every error names the byte offset where parsing stopped.
//
// `meta` may be null; when given it receives the parsed <meta> block. The
// loaded tree's root node takes the scan root path as its name, so path_of()
// and the diff engine see the same paths the original scan produced.
bool xml_read(const std::string& xml, Tree& out, std::string& err, XmlMeta* meta = nullptr);

// Round-trip, entity/DOCTYPE refusal, depth cap, truncated document and
// shuffled attribute order. Appends "PASS name detail" / "FAIL name detail"
// lines to `report`; returns true when every case passed. Touches no files.
bool xmlio_selftest(std::string& report);

} // namespace volundex
