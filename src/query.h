// Volundex - query language for `find` and GET /api/v1/scans/{id}/find
// SPDX-License-Identifier: Apache-2.0
//
// GRAMMAR
// -------
//   query     := or_expr
//   or_expr   := and_expr (',' and_expr)*          ',' is OR, binds loosest
//   and_expr  := term (SP+ term)*                 a space is AND, binds tightest
//   term      := '(' or_expr ')' | comparison
//   comparison:= property ':' operator ':' value
//   value     := ( '\' any | [^ ',' '(' ')' SP] )*  backslash escapes any char
//
// Shorthand: a symbol operator may follow the property name directly, so
// `author~anna` and `size>=1G` mean `author:~:anna` and `size:>=1G`. A word
// operator (contains/starts/ends/regex/glob) still needs its colons.
//
// So `size:>1G ext:.jpg, ext:.png` reads as
//   (size > 1G AND ext = .jpg) OR (ext = .png)
// and parentheses override: `size:>1G, (ext:.jpg ext:.png)`.
//
// Inside a value every character is literal until an unescaped ' ', ',', '('
// or ')' ends it. A backslash escapes the next character, which is how a
// literal space (`name:contains:a\ b`), comma, parenthesis or backslash
// (`path:starts:C:\\Users`) is written.
//
// PROPERTIES
//   name   file/folder name (UTF-16 text, compared case-insensitively for
//          = != < <= > >=, case-sensitively for contains starts ends regex)
//   path   full path of the node, same rules as name
//   ext    extension including the dot, canonical lowercase, "(none)" when
//          the name has no usable suffix; the value is folded, so .JPG works
//   group  file-type group mapped from the extension (TreeSize's "File Type"
//          filter): Video files, Audio files, Image files, Archive files,
//          Document files, Executable files, Email files. Short names and
//          common synonyms work case-insensitively (video, music, pictures,
//          docs, apps, mail...). Operators = and != (a set membership test);
//          directories never match either form. The TreeSize spelling
//          `group:Video files` is accepted: '=' is implicit for group and a
//          known group name may contain spaces (longest name match wins, so
//          `group:Video files size:>1G` still ANDs size:>1G).
//   size   logical bytes (subtree bytes on a directory)
//   alloc  bytes on disk
//   files  files in the subtree
//   dirs   directories in the subtree (excluding self)
//   mtime  modification time. A value with a d/w/m/y unit is relative to
//          now (now - value): `mtime:>30d` = modified in the last 30 days.
//          A bare number is a Unix timestamp in seconds.
//   age    seconds since mtime, always given with units (bare digits mean
//          seconds): `age:>30d` = older than 30 days. mtime <= 0 (unknown)
//          fails every age comparison.
//   owner  "DOMAIN\user" as resolved by GetNamedSecurityInfoW; "" when the
//          owner cannot be resolved. Every match costs one security-API call
//          (cached per node id), so owner queries are I/O bound and are not
//          covered by the in-memory timings.
//   attrs  comma list of letters, matched case-insensitively:
//            h hidden   s system   r readonly   a archive
//            c compressed  e encrypted  p reparse point
//          `attrs:h,s` = all of the listed bits are set; `attrs:!=h` = none
//          of them is. h s c p come from the node flags both engines set;
//          r a e are not currently carried by the engines, so those letters
//          resolve through GetFileAttributesW with a bounded cache (I/O
//          bound like owner).
//   depth  tree depth of the node, 0 = scan root, plain digits only
//   kind   file | dir (compatibility target for the legacy --kind flag)
//   pathlen  length of the full path in UTF-16 code units - what MAX_PATH
//          counts. A node is evaluated without a trailing separator, so
//          `pathlen:>260` finds the entries Windows may refuse to open.
//          Plain digits only, same operators as depth (0-32767, the Win32
//          long-path ceiling). Needs the path: the sweep runs the allocating
//          DFS walk.
//   shortcut  valid | invalid for .lnk shell links. The file head is parsed
//          per [MS-SHLLINK] (header GUID, target ID list, LinkInfo) and a
//          LinkInfo LocalBasePath target is checked for existence - no COM,
//          matching this build's no-COM posture (IShellLink would need it).
//          Only .lnk files ever match; every other node fails every
//          comparison. A malformed header, a broken IDList/LinkInfo, no
//          target of any kind, a dead local target, or an unreadable file is
//          "invalid"; an IDList-only or network-only link is judged
//          structurally, because resolving either without COM is impossible.
//          Needs the path (one bounded 64 KiB read per candidate, cached per
//          node id like owner).
//   author title company camera software
//          document/camera metadata extracted from the file itself (see
//          metadata.h): OOXML core/app properties, the PDF /Info dictionary,
//          EXIF IFD0/Exif-IFD tags and ID3v2 text frames. camera is
//          "Make Model" folded the way writers produce it; software carries
//          the OOXML Application, the PDF Producer or the EXIF Software tag.
//          Like owner these are I/O bound: every candidate node costs one
//          bounded file read (files above 32 MB, empty files, directories,
//          reparse points and metadata-incapable extensions are skipped with
//          a per-node reason, cached per node id for the life of the query).
//          Empty extracted fields fail every comparison, so `author:=x`
//          never matches a file whose format carries no author.
//
// OPERATORS
//   = != < <= > >=   comparisons. Strings fold case (Windows names are
//                    case-insensitive); numerics are unsigned.
//   contains         exact substring (case-sensitive)
//   starts ends      exact prefix / suffix (case-sensitive)
//   regex            ECMAScript regular expression, case-sensitive, matched
//                    with std::regex. See the safety note in query.cpp.
//   ~                case-insensitive substring (the "basic search box" op)
//   glob             case-insensitive wildcard, '*' and '?' (legacy --name)
//
// Size values accept K/M/G/T (binary, via the same parser as --min-size,
// including fractional values like 1.5G). Age values accept d/w/m/y
// (m = 30 days, y = 365 days) and may be composed, e.g. 1y6m.
//
// ERROR REPORTING
//   Every parse failure reports the 0-based byte offset inside the query
//   text and a message naming what was expected, so a caller can underline
//   the exact character. Compile never throws: it returns nullptr on error.
#pragma once
#include "common.h"
#include "metadata.h"

#include <memory>
#include <string>
#include <vector>

namespace volundex {

struct QueryError {
    size_t offset = 0;      // 0-based byte offset into the query text
    std::string message;
};

struct FindHit {
    uint32_t id = 0;
    std::string name;
    std::string path;       // filled only when the query needs paths
    std::string ext;
    uint64_t size = 0, alloc = 0;
    int64_t mtime = 0;
    bool is_dir = false;
};

// The document `find --json` prints, the same shape as the HTTP /search answer.
// After a scan of several folders it lists them and names one per hit.
std::string find_result_json(const Tree& tree, const std::string& query_label,
                             const std::vector<FindHit>& hits, bool truncated);

class Query {
public:
    // Compiles `text`. Returns nullptr on failure and fills `err` with the
    // byte offset and a message; never throws.
    static std::unique_ptr<Query> compile(const std::string& text, QueryError& err);

    // The legacy CLI flags folded into one predicate, so the old switches and
    // the query language cannot drift apart:
    //   --name GLOB         name:glob:GLOB
    //   --min-size N        size:>=N
    //   --older-than DAYS   age:>DAYSd      (DAYS > 0)
    //   --kind dir|file     kind:=dir|file
    // Empty/zero components are skipped. Returns nullptr when every component
    // is empty (nothing to query) and on a malformed glob (which the engine
    // never produces, but a caller-provided pattern can).
    static std::unique_ptr<Query> from_legacy(const std::string& name_glob,
                                              uint64_t min_size,
                                              long long older_than_days,
                                              const std::string& kind,
                                              QueryError& err);

    // True when matching a node needs its full path (path/owner properties,
    // or attrs r/a/e that the engines do not carry). find_by_query uses this
    // to pick the arena sweep (fast) or the DFS-with-buffer walk (allocating
    // no per-node path string either way).
    bool needs_path() const;

    // True when any attrs letter is r, a or e (filesystem fallback needed).
    bool needs_fs_attrs() const;

    // True when a document-metadata property (author/title/company/camera/
    // software) is referenced: matching then needs the node path so the file
    // can be opened read-only under the caps in metadata.h.
    bool needs_meta() const;

    // Everything the predicate needs for one node. The caller fills the first
    // five members per node; the engine fills the rest lazily and caches
    // owner/attribute lookups across calls.
    struct NodeView {
        const Tree* t = nullptr;
        uint32_t id = 0;
        const Node* node = nullptr;
        const wchar_t* name = nullptr;   // points into t->names
        size_t name_len = 0;
        const std::wstring* wpath = nullptr;  // set when the query needs paths
        std::string u8name;              // lazily built UTF-8 name (regex)
        std::string u8path;              // lazily built UTF-8 path (regex/owner)
        std::string ext;                 // lazily lowered extension
        uint32_t fs_attrs = 0;           // lazily fetched FILE_ATTRIBUTE_* bits
        bool fs_attrs_known = false;
        MetaProps meta;                  // lazily extracted document metadata
        bool meta_known = false;         // false until the engine filled `meta`
    };
    // Evaluates the compiled predicate for one node. `view` must be filled by
    // the caller per node (see find_by_query for the reference usage); the
    // query caches owner/attribute lookups across calls.
    bool matches(NodeView& view) const;

    // Drop the per-node I/O caches (owner, fs attrs, metadata, .lnk). Used by
    // the walker when it evaluates a node, rejects it and removes it again:
    // the node id will be reused by the next entry, so a cached answer keyed
    // by that id must not leak across.
    void reset_caches();

    friend bool find_by_query(const Tree& t, const Query& q, size_t limit,
                              std::vector<FindHit>& out, bool& truncated);

    const std::string& text() const { return text_; }

    // internal
    struct Impl;
    ~Query();
    Query(const Query&) = delete;
    Query& operator=(const Query&) = delete;

private:
    Query() = default;
    std::string text_;
    std::unique_ptr<Impl> impl_;
};

// Sweeps the whole tree and returns every node (except the scan root) the
// query accepts, in arena order. `limit` caps the output; when more nodes
// would match, `truncated` is set and the sweep stops early. Returns false
// only for a caller error (null query).
bool find_by_query(const Tree& t, const Query& q, size_t limit,
                   std::vector<FindHit>& out, bool& truncated);

// Applies typed exclusion rules (the query language) to a finished tree: a
// node matching the predicate is removed together with its subtree, the arena
// is compacted and re-aggregated, and the removed counts are reflected in
// *stats. Used for engines that cannot evaluate the predicate while walking
// (MFT, zip, VHD) and as a safety net after the walker's pre-traversal skip.
bool tree_apply_exclude_query(Tree& t, const Query& q, ScanStats* stats);

// Reads the local target path of a Windows .lnk shortcut, UTF-8. Empty when
// the file is not a shortcut, its head is malformed or it has no local target
// (IDList-only / network-only links cannot be resolved without COM). Bounded
// to one 64 KiB read; used by the report's Link target column and the
// shortcut: query property shares the same [MS-SHLLINK] parser.
std::string lnk_target_of_path(const std::string& utf8_path);

// Pure-function tests for the parser and predicate (valid/invalid queries,
// precedence, escaping, unit and big-number parsing, regex guards, include
// filters). Appends PASS/FAIL lines in the suite format and returns true
// when every check passed.
bool query_selftest(std::string& report);

} // namespace volundex
