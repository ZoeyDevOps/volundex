// Volundex - minimal SQLite 3 file writer, from scratch (no dependency)
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "common.h"
#include <cstdint>
#include <string>
#include <vector>

namespace volundex {

// ---------------------------------------------------------------------------
// A single-file SQLite 3 database builder, implementing just enough of the
// documented file format (https://www.sqlite.org/fileformat2.html) to emit a
// valid, read-only database without linking or bundling SQLite:
//
//   * one 4 KiB page store, pages allocated sequentially, no freelist,
//   * one table b-tree per table (rows appended in order, rowids 1..n),
//   * optional single-column INTEGER index b-trees, bulk-built bottom-up,
//   * the sqlite_master schema page rooted at page 1 (a leaf; the handful of
//     short CREATE rows always fit, and the builder refuses to emit a file
//     where they would not),
//   * overflow pages for payloads too large for one cell.
//
// Deliberately NOT implemented (documented gaps, all irrelevant for a
// read-only export): WAL, journal files, incremental blob I/O, freelist /
// auto-vacuum, WITHOUT ROWID tables, multi-column or covering indexes, views,
// triggers, UTF-16 databases and schema pages that need interior pages.
//
// ReportOptions scope note: `columns=` (when non-empty) selects which columns
// the table gets, in canonical order; depth/min_size/elements filter rows in
// the writer that uses this class, the same way they filter CSV rows.
// ---------------------------------------------------------------------------
// Reader (sqlite_read): parses a SQLite 3 file written by report_sqlite()
// back into a Tree so an exported index is reloadable and comparable, the
// same way an XML export is. Requires the `nodes` table to carry a `path`
// column (the default schema always does); `name`, `type`, `size`, `alloc`,
// `files`, `dirs`, `mtime` and `attrs` are read when present. Handles table
// b-trees (leaf + interior), overflow payload chains, and the record format
// (varint header, serial types 0-9 and text). Refuses malformed files with a
// message instead of guessing.
bool sqlite_read(const std::string& bytes, Tree& out, std::string& err);

// ---------------------------------------------------------------------------
struct SqlValue {
    enum class Kind { Null, Int, Real, Text };
    Kind kind = Kind::Null;
    long long i = 0;     // Kind::Int
    double d = 0.0;      // Kind::Real
    std::string text;    // Kind::Text, UTF-8 (the file header declares UTF-8)

    static SqlValue null_() { return SqlValue{}; }
    static SqlValue int_(long long v) { SqlValue x; x.kind = Kind::Int; x.i = v; return x; }
    static SqlValue real_(double v) { SqlValue x; x.kind = Kind::Real; x.d = v; return x; }
    static SqlValue text_(std::string v) {
        SqlValue x;
        x.kind = Kind::Text;
        x.text = std::move(v);
        return x;
    }
};

struct SqlColumn {
    const char* name;   // SQL identifier, ASCII
    const char* type;   // "TEXT" | "INTEGER" | "REAL"
};

class SqliteFile {
public:
    explicit SqliteFile(uint32_t page_size = 4096);

    // Declares a table; returns its ordinal for add_index(). Must be called
    // before any add_row() for that table.
    int add_table(const char* name, const std::vector<SqlColumn>& columns);
    // Appends one row to the most recently declared table. values.size() must
    // match that table's column count.
    void add_row(const std::vector<SqlValue>& values);
    // Declares a non-unique index over one INTEGER column of a declared table.
    // Keys are collected while rows are appended; finish() builds the b-tree.
    void add_index(const char* name, int table, int column);
    // Packs every b-tree, writes the schema page and returns the whole file.
    // Returns an empty string when the schema cannot fit page 1 (an internal
    // bound; the report writers produce two short schema rows).
    std::string finish();

private:
    struct Table {
        std::string name;
        std::vector<SqlColumn> columns;
        std::vector<std::string> payloads;   // encoded record per row
    };

    uint32_t page_size_ = 4096;
    std::vector<Table> tables_;

    // The pending index, declared with add_index() before its table's rows.
    int index_table_ = -1;    // tables_ ordinal
    int index_col_ = -1;      // column ordinal in that table
    std::string index_name_;
    std::vector<std::pair<long long, uint64_t>> index_keys_;   // (value, rowid)
    std::vector<std::string> index_payloads_;                  // key records
};

} // namespace volundex
