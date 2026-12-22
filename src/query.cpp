// Volundex - query language parser and predicate engine
// SPDX-License-Identifier: Apache-2.0
//
// The grammar and the property/operator contract are documented in query.h.
//
// Regex safety (documented limit): std::regex has no evaluation timeout, so
// parsing rejects the known exponential families instead of racing them:
//   - the pattern is capped at 256 characters,
//   - group nesting is capped at 8,
//   - a quantifier applied to a group that itself contains a quantifier
//     (the (a+)+b family) is rejected,
//   - repetition counts above 1000 are rejected,
//   - runs of more than four consecutive quantified atoms are rejected.
// Patterns past these guards still run on std::regex, but the subject is at
// most the node name or the first 4096 characters of the path, so the worst
// case is bounded work per node rather than unbounded backtracking. A
// pathological pattern that slips through the guards may therefore be slow;
// it cannot hang on unbounded input.
//
// Content search (documented limit): the `content` property reads the first
// 64 KiB of each candidate file, so matching is byte-exact over that window
// and never over the whole file. A sweep's reads are capped by two hard
// budgets - total bytes read (default 512 MiB, VOLUNDEX_CONTENT_BUDGET_MB)
// and files opened (default 65536, VOLUNDEX_CONTENT_MAX_FILES). Once either
// budget is gone the sweep stops opening files: later content comparisons
// simply do not match, the sweep still finishes, and the API surfaces the
// latch (see query_content_budget_state below). A NUL byte in the first
// 1 KiB marks a file binary: it is skipped, not scanned.
#include "query.h"
#include "dupfolders.h"

#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <regex>
#include <unordered_map>

namespace volundex {

// ------------------------------------------------------------------ folding
// ASCII-only, which is exactly what towlower() maps in the "C" locale this
// process never leaves (nothing calls setlocale). Narrow folding never
// touches UTF-8 continuation bytes, so multi-byte names compare byte-exactly.
static inline wchar_t fold_w(wchar_t c) {
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + (L'a' - L'A')) : c;
}
static inline char fold_c(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

static std::wstring fold_ws(const std::wstring& s) {
    std::wstring o;
    o.reserve(s.size());
    for (wchar_t c : s) o.push_back(fold_w(c));
    return o;
}

static std::string fold_s(const std::string& s) {
    std::string o;
    o.reserve(s.size());
    for (char c : s) o.push_back(fold_c(c));
    return o;
}

// ------------------------------------------------------- blob text matching
// The name lives in Tree::names as UTF-16; comparisons read it in place and
// never allocate. Per the contract in query.h: = != and the relational
// operators fold case (Windows names are case-insensitive), while contains /
// starts / ends / regex are case-sensitive and `~` is the case-insensitive
// contains.
static bool w_eq(const wchar_t* hay, size_t hl, const std::wstring& nee, bool fold) {
    if (hl != nee.size()) return false;
    for (size_t i = 0; i < hl; ++i) {
        const wchar_t a = fold ? fold_w(hay[i]) : hay[i];
        if (a != nee[i]) return false;
    }
    return true;
}

static int w_rel(const wchar_t* hay, size_t hl, const std::wstring& nee, bool fold) {
    const size_t n = hl < nee.size() ? hl : nee.size();
    for (size_t i = 0; i < n; ++i) {
        const wchar_t a = fold ? fold_w(hay[i]) : hay[i];
        if (a != nee[i]) return a < nee[i] ? -1 : 1;
    }
    if (hl == nee.size()) return 0;
    return hl < nee.size() ? -1 : 1;
}

// Case-insensitive contains over the blob; the needle arrives pre-folded.
static bool w_icontains(const wchar_t* hay, size_t hl, const std::wstring& nee) {
    const size_t nl = nee.size();
    if (nl == 0) return true;
    if (nl > hl) return false;
    const wchar_t first = nee[0];
    const size_t last = hl - nl;
    for (size_t i = 0; i <= last; ++i) {
        if (fold_w(hay[i]) != first) continue;   // the common case, one compare
        size_t j = 1;
        while (j < nl && fold_w(hay[i + j]) == nee[j]) ++j;
        if (j == nl) return true;
    }
    return false;
}

static bool w_contains(const wchar_t* hay, size_t hl, const std::wstring& nee) {
    const size_t nl = nee.size();
    if (nl == 0) return true;
    if (nl > hl) return false;
    for (size_t i = 0; i + nl <= hl; ++i) {
        size_t j = 0;
        while (j < nl && hay[i + j] == nee[j]) ++j;
        if (j == nl) return true;
    }
    return false;
}

static bool w_starts(const wchar_t* hay, size_t hl, const std::wstring& nee, bool fold) {
    if (nee.size() > hl) return false;
    for (size_t i = 0; i < nee.size(); ++i) {
        const wchar_t a = fold ? fold_w(hay[i]) : hay[i];
        if (a != nee[i]) return false;
    }
    return true;
}

static bool w_ends(const wchar_t* hay, size_t hl, const std::wstring& nee, bool fold) {
    const size_t nl = nee.size();
    if (nl > hl) return false;
    for (size_t i = 0; i < nl; ++i) {
        const wchar_t a = fold ? fold_w(hay[hl - nl + i]) : hay[hl - nl + i];
        if (a != nee[i]) return false;
    }
    return true;
}

// Same family for narrow text (owner and extension strings).
static bool s_eq(const std::string& hay, const std::string& nee, bool fold) {
    if (hay.size() != nee.size()) return false;
    for (size_t i = 0; i < hay.size(); ++i) {
        const char a = fold ? fold_c(hay[i]) : hay[i];
        if (a != (fold ? fold_c(nee[i]) : nee[i])) return false;
    }
    return true;
}

static int s_rel(const std::string& hay, const std::string& nee, bool fold) {
    const size_t n = hay.size() < nee.size() ? hay.size() : nee.size();
    for (size_t i = 0; i < n; ++i) {
        const char a = fold ? fold_c(hay[i]) : hay[i];
        const char b = fold ? fold_c(nee[i]) : nee[i];
        if (a != b) return a < b ? -1 : 1;
    }
    if (hay.size() == nee.size()) return 0;
    return hay.size() < nee.size() ? -1 : 1;
}

static bool s_contains(const std::string& hay, const std::string& nee, bool fold) {
    if (nee.empty()) return true;
    if (!fold) return hay.find(nee) != std::string::npos;
    return fold_s(hay).find(fold_s(nee)) != std::string::npos;
}

static bool s_starts(const std::string& hay, const std::string& nee, bool fold) {
    if (nee.size() > hay.size()) return false;
    for (size_t i = 0; i < nee.size(); ++i) {
        const char a = fold ? fold_c(hay[i]) : hay[i];
        if (a != (fold ? fold_c(nee[i]) : nee[i])) return false;
    }
    return true;
}

static bool s_ends(const std::string& hay, const std::string& nee, bool fold) {
    if (nee.size() > hay.size()) return false;
    const size_t off = hay.size() - nee.size();
    for (size_t i = 0; i < nee.size(); ++i) {
        const char a = fold ? fold_c(hay[off + i]) : hay[off + i];
        if (a != (fold ? fold_c(nee[i]) : nee[i])) return false;
    }
    return true;
}

// -------------------------------------------------------------- AST + types
enum class Prop {
    Name, Path, Ext, Size, Alloc, Files, Dirs, Mtime, Age, Owner, Attrs, Depth, Kind,
    Pathlen, Shortcut,
    Author, Title, Company, Camera, Software, Content, Subject, Group
};

enum class Op { Eq, Ne, Lt, Le, Gt, Ge, Contains, Starts, Ends, Regex, IContains, Glob };

struct PropDef { const char* name; Prop prop; };
static const PropDef kProps[] = {
    {"name", Prop::Name},   {"path", Prop::Path},   {"ext", Prop::Ext},
    {"size", Prop::Size},   {"alloc", Prop::Alloc}, {"files", Prop::Files},
    {"dirs", Prop::Dirs},   {"mtime", Prop::Mtime}, {"age", Prop::Age},
    {"owner", Prop::Owner}, {"attrs", Prop::Attrs}, {"depth", Prop::Depth},
    {"kind", Prop::Kind},   {"group", Prop::Group},
    {"pathlen", Prop::Pathlen}, {"shortcut", Prop::Shortcut},
    {"author", Prop::Author},   {"title", Prop::Title},
    {"company", Prop::Company}, {"camera", Prop::Camera},
    {"software", Prop::Software},
    {"content", Prop::Content}, {"subject", Prop::Subject},
};

// ------------------------------------------------------------ file-type groups
// File-type filter groups, mapped from lowercase extensions
// including the dot. Aliases are comma-separated lowercase labels; matching
// collapses runs of spaces/hyphens/underscores to one space, so "Video files",
// "video-files" and "VideoFiles"? (the last one only via the "video" alias).
struct FileGroup {
    const char* name;
    const char* aliases;
    const char* exts;
};
static const FileGroup kGroups[] = {
    {"Video files",
     "video,videos,video file,video files,film,films,movie,movies",
     ".mp4 .m4v .mkv .avi .mov .wmv .flv .webm .mpg .mpeg .mp2 .mpe .mts .m2ts "
     ".ts .3gp .3g2 .vob .ogv .rm .rmvb .asf .divx .f4v .mxf .avchd"},
    {"Audio files",
     "audio,audios,audio file,audio files,music,sound,sounds,song,songs",
     ".mp3 .wav .flac .aac .ogg .oga .opus .wma .m4a .m4b .m4p .aiff .aif .aifc "
     ".ape .alac .amr .mid .midi .mka .ac3 .dts .wv .ra .au .snd"},
    {"Image files",
     "image,images,image file,image files,picture,pictures,pic,pics,photo,photos,graphic,graphics",
     ".jpg .jpeg .jpe .jfif .png .gif .bmp .dib .tif .tiff .webp .ico .svg .svgz "
     ".heic .heif .avif .raw .psd .psb .ai .eps .cr2 .cr3 .nef .nrw .arw .srf "
     ".dng .orf .rw2 .raf .pef .x3f .tga .pcx .ppm .pgm .pbm .xbm .xpm .icns "
     ".jp2 .j2k .jxl"},
    {"Archive files",
     "archive,archives,archive file,archive files,compressed,compressed files,zip,zip files",
     ".zip .zipx .rar .r00 .7z .tar .gz .tgz .gzip .bz2 .tbz2 .bzip2 .xz .txz .zst "
     ".lz .lzma .lzo .cab .iso .arj .ace .lzh .lha .zz .wim .esd .xar .pkg .deb "
     ".rpm .cpio .sit .sitx .sea .zoo .jar .war .ear .apk .xpi .nupkg"},
    {"Document files",
     "document,documents,doc,docs,document file,document files,office,office files,text,text files,word,excel,spreadsheet,presentation",
     ".doc .docx .docm .dot .dotx .xls .xlsx .xlsm .xlsb .xlt .xltx .ppt .pptx "
     ".pptm .pot .potx .pdf .rtf .txt .text .md .markdown .odt .ods .odp .odg "
     ".odf .csv .tsv .log .html .htm .xhtml .xml .json .yaml .yml .tex .epub "
     ".mobi .azw .azw3 .pages .numbers .key .wps .wpd .vsd .vsdx .mpp .one "
     ".chm .djvu .fb2 .rst .ini .cfg"},
    {"Executable files",
     "executable,executables,executable file,executable files,program,programs,application,applications,app,apps,binary,binaries",
     ".exe .com .bat .cmd .msi .msp .mst .dll .sys .drv .ocx .cpl .scr .pif .ps1 "
     ".psm1 .vbs .vbe .js .jse .wsf .wsh .hta .jar .war .app .appx .msix .sh "
     ".bash .run .bin .elf .so .dylib .class .py .pl .rb .php .lua .ps .vb"},
    {"Email files",
     "email,emails,e-mail,e-mails,email file,email files,mail,mails,mail files,outlook",
     ".eml .msg .pst .ost .mbox .olm .emlx .nsf .dbx"},
};
static constexpr int kGroupCount = (int)(sizeof kGroups / sizeof kGroups[0]);

std::string fold_group_text(const std::string& in) {
    std::string out;
    bool space = false;
    for (char ch : in) {
        char c = fold_c(ch);
        if (c == ' ' || c == '\t' || c == '-' || c == '_') {
            if (!out.empty()) space = true;
            continue;
        }
        if (space) { out.push_back(' '); space = false; }
        out.push_back(c);
    }
    return out;
}

// Resolve a user-supplied group name/alias to a kGroups index. Empty/unknown
// returns false.
bool resolve_group_name(const std::string& raw, int& gid) {
    const std::string want = fold_group_text(raw);
    if (want.empty()) return false;
    for (int g = 0; g < kGroupCount; ++g) {
        if (fold_group_text(kGroups[g].name) == want) { gid = g; return true; }
        // Split aliases on ','.
        const std::string a = kGroups[g].aliases;
        size_t pos = 0;
        while (pos <= a.size()) {
            size_t c = a.find(',', pos);
            if (c == std::string::npos) c = a.size();
            if (fold_group_text(a.substr(pos, c - pos)) == want) { gid = g; return true; }
            if (c == a.size()) break;
            pos = c + 1;
        }
    }
    return false;
}

bool ext_in_group(int gid, const std::string& ext) {
    if (gid < 0 || gid >= kGroupCount || ext.empty() || ext == "(none)") return false;
    const std::string list = std::string(" ") + kGroups[gid].exts + " ";
    const std::string needle = " " + ext + " ";
    return list.find(needle) != std::string::npos;
}

struct OpDef { const char* name; size_t len; Op op; };
static const OpDef kWordOps[] = {
    {"contains", 8, Op::Contains}, {"starts", 6, Op::Starts}, {"ends", 4, Op::Ends},
    {"regex", 5, Op::Regex},       {"glob", 4, Op::Glob},
};

struct Cmp {
    Prop prop = Prop::Name;
    Op op = Op::Eq;
    std::string sval;              // raw value text (escapes decoded)
    std::wstring wraw;             // same, wide, for raw (case-sensitive) matching
    std::wstring wfold;            // folded wide value for insensitive matching
    uint64_t nval = 0;             // numeric value (size/alloc/files/dirs/depth)
    int64_t tval = 0;              // mtime/age threshold in seconds
    bool dur_units = false;        // mtime value carried d/w/m/y units
    uint32_t attr_mask = 0;        // attrs: NF_* bits
    std::unique_ptr<std::regex> re; // compiled when op == Regex
    std::string nfold;             // content ~: needle pre-folded for byte matching
};

struct Ast {
    enum Kind { Or, And, Leaf } kind = Leaf;
    std::vector<Ast> kids;
    Cmp c;
};

// ------------------------------------------------------------------- parser
namespace {

struct Parser {
    const std::string& s;
    QueryError* err;
    size_t i = 0;
    // Recursion guard. "((((...))))" used to overflow the stack at ~800 levels
    // and take the process down (STATUS_STACK_OVERFLOW) before any scan ran.
    // 64 is far more nesting than a human writes and nowhere near the limit.
    int nest = 0;
    static constexpr int kMaxNest = 64;
    int64_t now = 0;
    bool needs_path = false;
    bool needs_fs_attrs = false;
    bool needs_meta = false;

    Parser(const std::string& text, QueryError* e) : s(text), err(e) {
        now = (int64_t)time(nullptr);
    }

    bool fail(size_t off, const std::string& msg) {
        if (err && err->message.empty()) {
            err->offset = off;
            err->message = msg;
        }
        return false;
    }

    static bool is_space(char c) { return c == ' ' || c == '\t'; }
    void skip_ws() { while (i < s.size() && is_space(s[i])) ++i; }

    static bool name_start(char c) {
        return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
    }
    static bool name_char(char c) {
        return name_start(c) || (c >= '0' && c <= '9');
    }

    bool ci_word(size_t begin, size_t len, const char* word) const {
        if (begin + len > s.size()) return false;
        for (size_t k = 0; k < len; ++k)
            if (fold_c(s[begin + k]) != fold_c(word[k])) return false;
        return true;
    }

    // Reads a value token: backslash escapes the next character; an unescaped
    // ' ', ',', '(' or ')' ends it (and is left for the caller). `allow_comma`
    // keeps ',' inside the value - used by attrs, whose value is a comma list
    // (OR is expressed with ',' everywhere else, so plain values end at it).
    void parse_value(std::string& out, bool allow_comma = false) {
        out.clear();
        while (i < s.size()) {
            const char c = s[i];
            if (c == '\\' && i + 1 < s.size()) {
                out.push_back(s[i + 1]);
                i += 2;
                continue;
            }
            if (c == ' ' || c == '(' || c == ')' || (c == ',' && !allow_comma)) break;
            out.push_back(c);
            ++i;
        }
    }

    // Group values may contain spaces ("Video files"). Try the longest known
    // canonical name or alias at the current position, requiring a value
    // boundary after it; otherwise fall back to a single token so an unknown
    // group still reports the normal unknown-group error at the right offset.
    void parse_group_value(std::string& out) {
        out.clear();
        auto matches_ci = [&](const std::string& cand, size_t at) {
            if (at + cand.size() > s.size()) return false;
            for (size_t k = 0; k < cand.size(); ++k)
                if (fold_c(s[at + k]) != fold_c(cand[k])) return false;
            return true;
        };
        auto boundary_ok = [&](size_t at) {
            if (at >= s.size()) return true;
            const char c = s[at];
            return c == ' ' || c == '\t' || c == ',' || c == '(' || c == ')';
        };
        size_t best = 0;
        for (int g = 0; g < kGroupCount; ++g) {
            const std::string name = kGroups[g].name;
            if (name.size() > best && matches_ci(name, i) && boundary_ok(i + name.size()))
                best = name.size();
            const std::string a = kGroups[g].aliases;
            size_t pos = 0;
            while (pos <= a.size()) {
                size_t c = a.find(',', pos);
                if (c == std::string::npos) c = a.size();
                const std::string alias = a.substr(pos, c - pos);
                if (!alias.empty() && alias.size() > best && matches_ci(alias, i) &&
                    boundary_ok(i + alias.size()))
                    best = alias.size();
                if (c == a.size()) break;
                pos = c + 1;
            }
        }
        if (best > 0) {
            out.assign(s, i, best);
            i += best;
            return;
        }
        parse_value(out, false);
    }

    bool parse_query(Ast& out) {
        skip_ws();
        if (i >= s.size())
            return fail(i, "empty query: expected a comparison such as \"ext:.jpg\" or \"size:>1G\"");
        if (!parse_or(out)) return false;
        skip_ws();
        if (i < s.size())
            return fail(i, "unexpected \"" + std::string(1, s[i]) +
                           "\" after the end of the query (use ',' for OR, a space for AND)");
        return true;
    }

    bool parse_or(Ast& out) {
        Ast first;
        if (!parse_and(first)) return false;
        skip_ws();
        if (i >= s.size() || s[i] != ',') {
            out = std::move(first);
            return true;
        }
        out.kind = Ast::Or;
        out.kids.push_back(std::move(first));
        while (i < s.size() && s[i] == ',') {
            ++i;
            skip_ws();
            Ast kid;
            if (!parse_and(kid)) return false;
            out.kids.push_back(std::move(kid));
            skip_ws();
        }
        return true;
    }

    bool parse_and(Ast& out) {
        Ast first;
        if (!parse_term(first)) return false;
        skip_ws();
        if (i >= s.size() || s[i] == ',' || s[i] == ')') {
            out = std::move(first);
            return true;
        }
        out.kind = Ast::And;
        out.kids.push_back(std::move(first));
        for (;;) {
            Ast kid;
            if (!parse_term(kid)) return false;
            out.kids.push_back(std::move(kid));
            skip_ws();
            if (i >= s.size() || s[i] == ',' || s[i] == ')') return true;
        }
    }

    bool parse_term(Ast& out) {
        skip_ws();
        if (i >= s.size())
            return fail(i, "expected a comparison such as \"ext:.jpg\" or '('");
        if (s[i] == '(') {
            const size_t open = i;
            if (++nest > kMaxNest) {
                --nest;
                return fail(i, "groups nested too deeply (max " + std::to_string(kMaxNest) +
                                   "); flatten the expression");
            }
            ++i;
            Ast inner;
            const bool ok = parse_or(inner);
            --nest;
            if (!ok) return false;
            skip_ws();
            if (i >= s.size() || s[i] != ')')
                return fail(i, "unbalanced '(': missing a closing ')' for the '(' at offset " +
                                   std::to_string(open));
            ++i;
            out = std::move(inner);
            return true;
        }
        if (name_start(s[i])) return parse_cmp(out);
        return fail(i, "expected a property name or '(', found \"" + std::string(1, s[i]) + '"');
    }

    bool parse_cmp(Ast& out) {
        Cmp c;
        if (!parse_cmp_fill(c)) return false;
        out.kind = Ast::Leaf;
        out.c = std::move(c);
        return true;
    }

    bool parse_cmp_fill(Cmp& c) {
        const size_t pbegin = i;
        while (i < s.size() && name_char(s[i])) ++i;
        const std::string pname = s.substr(pbegin, i - pbegin);

        Prop prop{};
        bool found = false;
        for (const PropDef& p : kProps) {
            if (i - pbegin == std::strlen(p.name) && ci_word(pbegin, std::strlen(p.name), p.name)) {
                prop = p.prop;
                found = true;
                break;
            }
        }
        if (!found)
            return fail(pbegin, "unknown property \"" + pname +
                                "\" (expected name, path, ext, group, size, alloc, files, dirs, "
                                "mtime, age, owner, attrs, depth, kind, pathlen, shortcut, "
                                "author, title, "
                                "company, camera, software, content)");
        // A symbol operator may follow the property name directly (the
        // shorthand this grammar shares with the CLI examples:
        // `author~anna`, `company:=Contoso`); a word operator still needs
        // its own colon (`company:contains:onto`).
        // The file-type filter is written `group:Video files` with an
        // implicit '='. For group only, a ':' followed by anything other than
        // an operator symbol means "equality, value starts here" (spaces are
        // part of a known group name; see parse_group_value).
        bool group_implicit_eq = false;
        if (prop == Prop::Group && i < s.size() && s[i] == ':') {
            const char nxt = i + 1 < s.size() ? s[i + 1] : '\0';
            const bool next_is_symbol =
                nxt == '~' || nxt == '=' || nxt == '!' || nxt == '<' || nxt == '>';
            if (!next_is_symbol) {
                ++i;
                group_implicit_eq = true;
            }
        }
        Op op{};
        bool have_sym = false;
        if (group_implicit_eq) {
            op = Op::Eq;
        } else {
        const bool symbol_next = i < s.size() &&
                                 (s[i] == '~' || s[i] == '=' || s[i] == '!' ||
                                  s[i] == '<' || s[i] == '>');
        if (!symbol_next && (i >= s.size() || s[i] != ':'))
            return fail(i, "expected ':' after the property \"" + pname + '"');
        if (!symbol_next) ++i;

        if (i >= s.size())
            return fail(i, "expected ':' then an operator after the property \"" + pname + '"');
        {
            // Symbol operators first so "!=" is not read as "!" then "=".
            const char c = s[i];
            if (c == '!' || c == '<' || c == '>' || c == '=' || c == '~') {
                size_t len = 1;
                if (c != '=' && c != '~' && i + 1 < s.size() && s[i + 1] == '=') len = 2;
                if (c == '!' && len == 1)
                    return fail(i, "unknown operator \"!\" (did you mean !=)");
                op = c == '!' ? Op::Ne
                   : c == '~' ? Op::IContains
                   : len == 2 ? (c == '<' ? Op::Le : Op::Ge)
                   : c == '<' ? Op::Lt
                   : c == '>' ? Op::Gt
                              : Op::Eq;
                i += len;
                have_sym = true;
            }
        }
        if (!have_sym) {
            // Word operator: contains / starts / ends / regex / glob.
            const size_t obegin = i;
            while (i < s.size() && name_char(s[i])) ++i;
            const std::string ow = s.substr(obegin, i - obegin);
            bool ok = false;
            for (const OpDef& o : kWordOps) {
                if (i - obegin == o.len && ci_word(obegin, o.len, o.name)) {
                    op = o.op;
                    ok = true;
                    break;
                }
            }
            if (!ok)
                return fail(obegin, "unknown operator \"" + ow +
                                    "\" (expected =, !=, <, <=, >, >=, contains, starts, "
                                    "ends, regex, ~)");
        }
        // A symbol operator is followed directly by the value (size:>1G); a
        // word operator needs its own colon (size:contains:1G). A second
        // colon after a symbol operator is tolerated (name:~:needle).
        if (have_sym) {
            if (i < s.size() && s[i] == ':') ++i;
        } else {
            if (i >= s.size() || s[i] != ':')
                return fail(i, "expected ':' after the operator (syntax is property:operator:value)");
            ++i;
        }
        }   // !group_implicit_eq
        const size_t val_off = i;

        std::string vraw;
        if (prop == Prop::Group) parse_group_value(vraw);
        else parse_value(vraw, prop == Prop::Attrs);
        if (vraw.empty())
            return fail(val_off, "missing value for the property \"" + pname + '"');

        c.prop = prop;
        c.op = op;
        c.sval = vraw;
        c.wraw = utf8_to_wide(vraw);

        // Per-property value parsing and operator checks. Every failure names
        // the offset of the offending byte so the caller can underline it.
        switch (prop) {
            case Prop::Name:
            case Prop::Path:
            case Prop::Ext:
            case Prop::Owner:
            case Prop::Author:
            case Prop::Title:
            case Prop::Company:
            case Prop::Camera:
            case Prop::Software: {
                c.wfold = fold_ws(c.wraw);
                if (prop == Prop::Path || prop == Prop::Owner) needs_path = true;
                if (prop == Prop::Author || prop == Prop::Title ||
                    prop == Prop::Company || prop == Prop::Camera ||
                    prop == Prop::Software) {
                    // Document metadata: matching opens the file, so the path
                    // is needed and the sweep must run the allocating DFS.
                    needs_path = true;
                    needs_meta = true;
                }
                if (op == Op::Regex) return compile_regex(c, val_off);
                return true;
            }
            case Prop::Content: {
                // Raw file bytes: only substring matching is defined. The
                // case-sensitive form is contains, the folded form ~. The
                // value compares byte-exactly against the file's bytes (a
                // UTF-8 needle against UTF-8 text is exact; an ASCII needle
                // is exact everywhere), so =, relational, starts/ends,
                // regex and glob have no honest meaning over raw bytes and
                // are refused with this message instead.
                if (op != Op::Contains && op != Op::IContains)
                    return fail(val_off, "the property \"content\" takes contains (case-"
                                         "sensitive) and ~ (case-insensitive) over the "
                                         "file's raw bytes; =, !=, <, <=, >, >=, starts, "
                                         "ends, regex and glob are not defined for it");
                // Matching opens the file, so the path is needed: the sweep
                // must run the allocating DFS that builds NodeView::wpath.
                needs_path = true;
                if (op == Op::IContains) c.nfold = fold_s(c.sval);
                return true;
            }
            case Prop::Subject:
                // Recognised (not "unknown property") so the error can
                // explain itself. The shell exposes its Summary
                // Information through the COM property system
                // (IPropertyStore over shell item paths), which this build
                // deliberately does not depend on: ole32/shell32 appear only
                // in the toolchain's default link list and nothing here
                // initialises COM. Volundex's own extractors (metadata.h)
                // carry author/title/company/camera/software from the file
                // bytes but no subject field, and metadata.h is outside the
                // query cluster's ownership.
                return fail(val_off, "the property \"subject\" is unsupported here: the shell "
                                     "Summary Information needs the COM property system, "
                                     "which is out of scope (author and title are available "
                                     "through file extraction)");
            case Prop::Size:
            case Prop::Alloc:
            case Prop::Files:
            case Prop::Dirs: {
                if (!numeric_op(op))
                    return fail(val_off, "the property \"" + pname +
                                         "\" takes =, !=, <, <=, >, >= (not a text operator)");
                bool ok = false;
                c.nval = parse_size(vraw, &ok);
                if (!ok)
                    return fail(val_off, "\"" + vraw +
                                         "\" is not a size (expected digits, optionally with "
                                         "K/M/G/T, e.g. 1.5G)");
                return true;
            }
            case Prop::Depth: {
                if (!numeric_op(op))
                    return fail(val_off, "the property \"depth\" takes =, !=, <, <=, >, >=");
                uint64_t v = 0;
                for (size_t k = 0; k < vraw.size(); ++k) {
                    const char ch = vraw[k];
                    if (ch < '0' || ch > '9')
                        return fail(val_off + k, "depth takes plain digits (0-65535), not \"" +
                                                     vraw + '"');
                    v = v * 10 + (uint64_t)(ch - '0');
                    if (v > 65535)
                        return fail(val_off + k, "depth cannot exceed 65535");
                }
                c.nval = v;
                return true;
            }
            case Prop::Pathlen: {
                // Length of the full path, in UTF-16 code units - what
                // MAX_PATH counts. Plain digits like depth, with the same
                // ceiling as Win32 itself (32767): nothing longer can be a
                // real path, so a bigger value is a mistake, not a filter.
                if (!numeric_op(op))
                    return fail(val_off, "the property \"pathlen\" takes =, !=, <, <=, >, >=");
                uint64_t v = 0;
                for (size_t k = 0; k < vraw.size(); ++k) {
                    const char ch = vraw[k];
                    if (ch < '0' || ch > '9')
                        return fail(val_off + k, "pathlen takes plain digits (0-32767), not \"" +
                                                     vraw + '"');
                    v = v * 10 + (uint64_t)(ch - '0');
                    if (v > 32767)
                        return fail(val_off + k, "pathlen cannot exceed 32767");
                }
                c.nval = v;
                // Matching needs the full path, so the sweep must run the
                // allocating DFS that fills NodeView::wpath.
                needs_path = true;
                return true;
            }
            case Prop::Shortcut: {
                // .lnk target resolution. IShellLink would need COM
                // (CoInitialize + CoCreateInstance), which this build
                // deliberately does not depend on (see the `subject` case
                // below); the head of the file is parsed per [MS-SHLLINK]
                // instead - see parse_lnk_head below.
                if (op != Op::Eq && op != Op::Ne)
                    return fail(val_off, "the property \"shortcut\" takes = and != (a shortcut "
                                         "either resolves or it does not)");
                const std::string k = fold_s(vraw);
                if (k != "valid" && k != "invalid")
                    return fail(val_off, "shortcut takes \"valid\" or \"invalid\", not \"" +
                                             vraw + '"');
                c.sval = k;
                // Classification reads the .lnk file head, so the path is
                // needed exactly like owner/content.
                needs_path = true;
                return true;
            }
            case Prop::Mtime:
            case Prop::Age: {
                if (!numeric_op(op))
                    return fail(val_off, "the property \"" + pname +
                                         "\" takes =, !=, <, <=, >, >=");
                bool units = false;
                int64_t secs = 0;
                if (!parse_duration(vraw, units, secs, val_off)) return false;
                c.dur_units = units;
                if (prop == Prop::Age) {
                    c.tval = secs;               // seconds since modification
                } else if (units) {
                    c.tval = now - secs;         // "30d" as a timestamp: 30 days ago
                } else {
                    // A bare number is an absolute Unix timestamp, capped so a
                    // giant value cannot wrap during comparisons.
                    if (secs > 1099511627776ll)   // 2^40 s: far past any real clock
                        return fail(val_off, "timestamp is out of range (seconds since epoch)");
                    c.tval = secs;
                }
                return true;
            }
            case Prop::Attrs: {
                if (op != Op::Eq && op != Op::Ne)
                    return fail(val_off, "the property \"attrs\" takes = and != (it is a set of flags)");
                uint32_t mask = 0;
                for (size_t k = 0; k < vraw.size(); ++k) {
                    const char ch = fold_c(vraw[k]);
                    uint32_t bit = 0;
                    switch (ch) {
                        case 'h': bit = NF_HIDDEN; break;
                        case 's': bit = NF_SYSTEM; break;
                        case 'r': bit = NF_READONLY; needs_fs_attrs = true; break;
                        case 'a': bit = NF_ARCHIVE; needs_fs_attrs = true; break;
                        case 'c': bit = NF_COMPRESSED; break;
                        case 'e': bit = NF_ENCRYPTED; needs_fs_attrs = true; break;
                        case 'p': bit = NF_REPARSE; break;
                        case ',': continue;
                        default:
                            return fail(val_off + k,
                                        "unknown attribute letter \"" + std::string(1, vraw[k]) +
                                        "\" (expected h, s, r, a, c, e, p in any case, "
                                        "comma-separated)");
                    }
                    mask |= bit;
                }
                if (mask == 0)
                    return fail(val_off, "attrs needs at least one letter (h s r a c e p)");
                c.attr_mask = mask;
                return true;
            }
            case Prop::Kind: {
                if (op != Op::Eq && op != Op::Ne)
                    return fail(val_off, "the property \"kind\" takes = and != (file or dir)");
                const std::string k = fold_s(vraw);
                if (k != "file" && k != "dir")
                    return fail(val_off, "kind takes \"file\" or \"dir\", not \"" + vraw + '"');
                c.sval = k;
                return true;
            }
            case Prop::Group: {
                if (op != Op::Eq && op != Op::Ne)
                    return fail(val_off, "the property \"group\" takes = and != (a file-type group name)");
                int gid = -1;
                if (!resolve_group_name(vraw, gid))
                    return fail(val_off,
                                "unknown file-type group \"" + vraw +
                                    "\" (expected Video files, Audio files, Image files, "
                                    "Archive files, Document files, Executable files or Email files)");
                c.nval = (uint64_t)gid;
                return true;
            }
        }
        return fail(val_off, "internal: unhandled property");
    }

    static bool numeric_op(Op op) {
        return op == Op::Eq || op == Op::Ne || op == Op::Lt || op == Op::Le ||
               op == Op::Gt || op == Op::Ge;
    }

    // Ages: one or more digit+unit groups (d w m y, any case), or bare digits
    // meaning seconds. m = 30 days, y = 365 days; documented in query.h.
    bool parse_duration(const std::string& v, bool& units, int64_t& secs, size_t off) {
        units = false;
        secs = 0;
        size_t k = 0;
        int64_t total = 0;
        while (k < v.size()) {
            int64_t num = 0;
            size_t digits = 0;
            while (k < v.size() && v[k] >= '0' && v[k] <= '9') {
                num = num * 10 + (v[k] - '0');
                if (num > (1ll << 50)) return fail(off + k, "duration is too large");
                ++k;
                ++digits;
            }
            if (digits == 0)
                return fail(off + k, "duration takes digits followed by d, w, m or y, e.g. 30d");
            int64_t unit = 1;
            if (k < v.size() && name_char(v[k]) && v[k] != '_') {
                switch (fold_c(v[k])) {
                    case 'd': unit = 86400; break;
                    case 'w': unit = 604800; break;
                    case 'm': unit = 2592000; break;      // 30 days
                    case 'y': unit = 31536000; break;     // 365 days
                    default:
                        return fail(off + k, "unknown duration unit \"" + std::string(1, v[k]) +
                                             "\" (expected d, w, m, y)");
                }
                units = true;
                ++k;
            }
            if (num > ((1ll << 50) - total) / unit) return fail(off + k, "duration is too large");
            total += num * unit;
        }
        secs = total;
        return true;
    }

    // std::regex with the guards described in the file header comment.
    bool compile_regex(Cmp& c, size_t off) {
        const std::string& pat = c.sval;
        if (pat.size() > 256)
            return fail(off, "regex pattern is longer than the 256-character limit");
        std::string why;
        if (!regex_pattern_ok(pat, why)) return fail(off, "regex rejected: " + why);
        try {
            c.re = std::make_unique<std::regex>(pat, std::regex::ECMAScript);
        } catch (const std::regex_error&) {
            return fail(off, "invalid regular expression \"" + pat + '"');
        }
        return true;
    }

    // Guard scan: returns false with a reason when the pattern belongs to a
    // family std::regex would backtrack exponentially on.
    static bool regex_pattern_ok(const std::string& p, std::string& why) {
        int depth = 0;
        int quantified_run = 0;      // consecutive quantified atoms
        bool last_quant = false;     // previous token was a quantifier
        for (size_t k = 0; k < p.size(); ++k) {
            const char ch = p[k];
            if (ch == '\\' && k + 1 < p.size()) { ++k; last_quant = false; continue; }
            if (ch == '(') {
                // Escape-aware scan for the matching ')'; nested groups count.
                int d = 1;
                bool inner_quant = false;
                size_t j = k;
                while (j + 1 < p.size()) {
                    ++j;
                    const char cj = p[j];
                    if (cj == '\\' && j + 1 < p.size()) { ++j; continue; }
                    if (cj == '(') ++d;
                    else if (cj == ')') {
                        --d;
                        if (d == 0) break;    // j is the matching ')'
                    } else if (cj == '+' || cj == '*' || cj == '?') inner_quant = true;
                    else if (cj == '{') {
                        // {n} counts as a quantifier for the inner check
                        size_t q = j + 1;
                        while (q < p.size() && p[q] >= '0' && p[q] <= '9') ++q;
                        if (q > j + 1) inner_quant = true;
                    }
                }
                ++depth;
                if (depth > 8) { why = "more than 8 nested groups"; return false; }
                if (j >= p.size() || p[j] != ')') return true;  // unbalanced: std::regex will reject
                k = j;                            // continue at the ')'
                const char next = k + 1 < p.size() ? p[k + 1] : 0;
                const bool quant_next = next == '+' || next == '*' || next == '?';
                if (quant_next && inner_quant) {
                    why = "quantifier applied to a group that already contains a "
                          "quantifier (catastrophic backtracking)";
                    return false;
                }
                if (quant_next) {
                    if (!last_quant) ++quantified_run;
                    if (quantified_run > 4) {
                        why = "more than 4 consecutive quantified atoms";
                        return false;
                    }
                    last_quant = true;
                } else {
                    last_quant = false;
                }
                continue;
            }
            if (ch == '{') {
                // Bounded repetition {n} / {n,m}; a huge n is itself a hang.
                int64_t n = 0;
                size_t j = k + 1;
                bool any = false;
                while (j < p.size() && p[j] >= '0' && p[j] <= '9') {
                    n = n * 10 + (p[j] - '0');
                    if (n > 1000) { why = "repetition count above 1000"; return false; }
                    ++j;
                    any = true;
                }
                if (!any) { last_quant = false; continue; }   // literal '{' in ECMAScript
                if (j >= p.size() || (p[j] != '}' && p[j] != ',')) { last_quant = false; continue; }
                const char next = p[j] == '}' && j + 1 < p.size() ? p[j + 1] : 0;
                if (next == '+' || next == '*' || next == '?') {
                    why = "quantifier applied to a bounded repetition";
                    return false;
                }
                k = j;                 // skip past the digits
                if (!last_quant) ++quantified_run;
                if (quantified_run > 4) {
                    why = "more than 4 consecutive quantified atoms";
                    return false;
                }
                last_quant = true;
                continue;
            }
            if (ch == '+' || ch == '*' || ch == '?') {
                if (!last_quant) ++quantified_run;
                if (quantified_run > 4) {
                    why = "more than 4 consecutive quantified atoms";
                    return false;
                }
                last_quant = true;
                continue;
            }
            // plain atom (including stray ')' and '}')
            last_quant = false;
        }
        return true;
    }
};

} // namespace

// ------------------------------------------------- content search support
// The `content` property reads the head of a real file, so matching is I/O
// bound like owner/metadata and needs budgets a sweep cannot exceed:
//   - at most kContentWindow bytes are read per file (the "first 64 KiB"),
//   - a sweep's total reads are capped at content_byte_budget bytes and
//     content_file_cap file opens; both are per compiled query, read once
//     from the environment at compile time,
//   - the counters and the exhausted latch live in thread-local storage: a
//     sweep owns the thread it runs on, find_by_query resets them at entry,
//     and api.cpp reads them right after a sweep on the same thread.
namespace {

constexpr size_t kContentWindow = 64 * 1024;         // bytes scanned per file
constexpr size_t kContentBinaryProbe = 1024;         // NUL in here -> binary
constexpr uint64_t kContentDefaultBudget = 512ull << 20;   // bytes per sweep
constexpr uint64_t kContentDefaultFiles = 65536;           // opens per sweep

struct ContentSweep {
    uint64_t bytes = 0;        // bytes actually read this sweep
    uint64_t files = 0;        // files opened (attempted) this sweep
    bool exhausted = false;    // latch: budget gone, no further reads
};
thread_local ContentSweep t_content_sweep;

// Byte budget from the environment. Unset or unparseable keeps the 512 MiB
// default; a value above 4096 clamps to 4 GiB, so no configuration can turn
// a query into an unbounded read.
uint64_t content_budget_from_env() {
    const char* v = std::getenv("VOLUNDEX_CONTENT_BUDGET_MB");
    if (!v || !*v) return kContentDefaultBudget;
    char* end = nullptr;
    const unsigned long long n = std::strtoull(v, &end, 10);
    if (end == v || n == 0) return kContentDefaultBudget;
    return (n > 4096 ? 4096ull : n) << 20;
}

// File-open cap from the environment, same shape.
uint64_t content_files_from_env() {
    const char* v = std::getenv("VOLUNDEX_CONTENT_MAX_FILES");
    if (!v || !*v) return kContentDefaultFiles;
    char* end = nullptr;
    const unsigned long long n = std::strtoull(v, &end, 10);
    if (end == v || n == 0) return kContentDefaultFiles;
    return n > (1ull << 24) ? (1ull << 24) : n;
}

// Opens `path` read-only and reads at most `want` bytes from the head with
// one ReadFile call. Same share/flag posture as api.cpp's /grep reader:
// other writers are not blocked, and an offline (cloud-placeholder) file is
// not recalled just for a content probe. `want` is at most 64 KiB here.
size_t read_file_head(const std::string& path, char* buf, size_t want) {
    if (want == 0) return 0;
    HANDLE h = CreateFileW(scanned_file(path).c_str(), GENERIC_READ,
                           FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING,
                           FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_NO_RECALL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return 0;
    DWORD got = 0;
    const BOOL ok = ReadFile(h, buf, (DWORD)want, &got, nullptr);
    CloseHandle(h);
    return ok ? (size_t)got : 0;
}

// Raw substring over the window. The needle is byte-exact: UTF-8 in the
// query, UTF-8 (or plain ASCII) on disk, so a multi-byte needle compares
// byte-for-byte exactly like every other narrow matcher in this file.
bool bytes_contains(const char* hay, size_t hl, const std::string& nee) {
    const size_t nl = nee.size();
    if (nl == 0) return true;
    if (nl > hl) return false;
    for (size_t i = 0; i + nl <= hl; ++i) {
        size_t j = 0;
        while (j < nl && hay[i + j] == nee[j]) ++j;
        if (j == nl) return true;
    }
    return false;
}

// ASCII-insensitive substring; the needle arrives pre-folded (Cmp::nfold).
// Narrow folding never touches UTF-8 continuation bytes (see fold_c above),
// so multi-byte sequences still compare byte-exactly.
bool bytes_icontains(const char* hay, size_t hl, const std::string& nee) {
    const size_t nl = nee.size();
    if (nl == 0) return true;
    if (nl > hl) return false;
    const char first = fold_c(nee[0]);
    const size_t last = hl - nl;
    for (size_t i = 0; i <= last; ++i) {
        if (fold_c(hay[i]) != first) continue;   // the common case, one compare
        size_t j = 1;
        while (j < nl && fold_c(hay[i + j]) == nee[j]) ++j;
        if (j == nl) return true;
    }
    return false;
}

} // namespace

// -------------------------------------------------- shortcut (.lnk) support
// The `shortcut` property classifies .lnk files. IShellLink would resolve the
// target through COM (CoInitialize + CoCreateInstance), which this build
// deliberately does not depend on - ole32 never appears on the link line and
// nothing here initialises COM (the same posture as the `subject` refusal).
// So the file head is parsed directly per [MS-SHLLINK]: header GUID and
// LinkFlags, the target ID list's item walk, and the LinkInfo structure's
// LocalBasePath. What the header check can and cannot say:
//   - a malformed header, a broken IDList/LinkInfo, or no target of any kind
//     is "invalid" - so is a local target that no longer exists;
//   - a link whose target is only an ID list or a UNC/network path is judged
//     structurally: resolving either without COM is not possible, so a
//     well-formed link of that shape reports "valid";
//   - LocalBasePath is ANSI in the writer's codepage; it is widened with
//     CP_ACP, so a non-ASCII path written under another codepage may
//     misresolve (reported invalid). ASCII - the overwhelming case for
//     shortcut targets - is exact.
namespace {

constexpr size_t kLnkWindow = 64 * 1024;   // head read per .lnk file

inline uint16_t le16(const char* p) {
    uint16_t v;
    std::memcpy(&v, p, 2);
    return v;
}
inline uint32_t le32(const char* p) {
    uint32_t v;
    std::memcpy(&v, p, 4);
    return v;
}

struct LnkHead {
    bool ok = false;         // header + target structures parse cleanly
    bool has_local = false;  // LinkInfo carries a LocalBasePath to check
    std::string local;       // the ANSI LocalBasePath bytes
};

// Pure function of the file head: true when the bytes form a shell link whose
// target structures are intact. Never touches the disk beyond the caller's
// read, never initialises COM.
bool parse_lnk_head(const char* b, size_t n, LnkHead& out) {
    out = LnkHead{};
    if (n < 0x4C) return false;
    if (le32(b) != 0x4C) return false;   // HeaderSize
    static const unsigned char kClsid[16] = {0x01, 0x14, 0x02, 0x00, 0x00, 0x00,
                                             0x00, 0x00, 0xC0, 0x00, 0x00, 0x00,
                                             0x00, 0x00, 0x00, 0x46};
    if (std::memcmp(b + 4, kClsid, 16) != 0) return false;
    const uint32_t flags = le32(b + 0x14);
    if (!(flags & 0x3)) return false;    // no target of any kind: broken shortcut
    size_t off = 0x4C;
    if (flags & 0x1) {                   // HasLinkTargetIDList
        if (off + 2 > n) return false;
        const uint16_t idsize = le16(b + off);
        if (off + 2 + (size_t)idsize > n) return false;
        // Walk the items: each is a u16 length (own bytes included), the list
        // ends with a zero-length terminator inside the declared size.
        size_t p = off + 2, end = off + 2 + idsize;
        while (p + 2 <= end) {
            const uint16_t ilen = le16(b + p);
            if (ilen == 0) break;
            if (p + ilen > end) return false;   // item runs past the list
            p += ilen;
        }
        if (p + 2 > end) return false;          // ran out before a terminator
        off = end;
    }
    if (flags & 0x2) {                   // HasLinkInfo
        if (off + 0x14 > n) return false;
        const uint32_t lisize = le32(b + off);
        const uint32_t lhdr = le32(b + off + 4);
        const uint32_t liflags = le32(b + off + 8);
        const uint32_t voloff = le32(b + off + 0xC);
        const uint32_t lbpoff = le32(b + off + 0x10);
        if (lhdr < 0x10 || lisize < lhdr || off + lisize > n) return false;
        if (liflags & 0x1) {             // VolumeIDAndLocalBasePath
            // Both offsets are relative to the start of the LinkInfo block.
            if (voloff < lhdr || voloff >= lisize) return false;
            if (lbpoff < lhdr || lbpoff >= lisize) return false;
            const char* p = b + off + lbpoff;
            const char* end = b + off + lisize;
            const char* q =
                (const char*)std::memchr(p, 0, (size_t)(end - p));
            if (!q || q == p) return false;   // empty or unterminated path
            out.local.assign(p, (size_t)(q - p));
            out.has_local = true;
        }
        off += lisize;
    }
    out.ok = true;
    return true;
}

} // namespace

// ------------------------------------------------------------------- engine
struct Query::Impl {
    Ast root;
    int64_t now = 0;
    bool needs_path = false;
    bool needs_fs_attrs = false;
    bool needs_meta = false;

    // Content-search budgets for this compiled query (see the content-search
    // support block above): a hard cap on bytes read and files opened per
    // sweep, with the counters themselves in the thread-local ContentSweep.
    uint64_t content_byte_budget = kContentDefaultBudget;
    uint64_t content_file_cap = kContentDefaultFiles;
    // One shared read window, reused across nodes; never larger than 64 KiB.
    std::vector<char> content_buf;

    // Owner and attribute lookups are filesystem calls; both are cached per
    // node id for the life of the query. The caps keep a query over a
    // multi-million-node tree from growing the maps without bound: past the
    // cap the cache is cleared (never filled with wrong data).
    std::unordered_map<uint32_t, std::string> owner_cache;
    std::unordered_map<uint32_t, uint32_t> attrs_cache;
    // Document metadata is the third I/O-bound family (one bounded read per
    // candidate node, see metadata.h); cached per node id like owner.
    std::unordered_map<uint32_t, MetaProps> meta_cache;
    static constexpr size_t kCacheMax = 65536;
    // .lnk classification is one bounded read per file, cached per node id
    // like owner: the value is "this shortcut's target does not resolve".
    std::unordered_map<uint32_t, bool> lnk_cache;
    std::vector<char> lnk_buf;   // one shared 64 KiB read window, reused

    bool eval(const Ast& a, NodeView& v) {
        switch (a.kind) {
            case Ast::Or: {
                for (const Ast& k : a.kids)
                    if (eval(k, v)) return true;
                return false;
            }
            case Ast::And: {
                for (const Ast& k : a.kids)
                    if (!eval(k, v)) return false;
                return true;
            }
            default:
                return eval_cmp(a.c, v);
        }
    }

    // The name blob for the node, with the same bounds checks as Tree::name_of.
    static void name_of(const NodeView& v, const wchar_t*& p, size_t& n) {
        const Tree& t = *v.t;
        const size_t off = v.node->name_off, len = v.node->name_len;
        if (off <= t.names.size() && len <= t.names.size() - off) {
            p = t.names.data() + off;
            n = len;
            return;
        }
        p = L"";
        n = 0;
    }

    std::string& u8name_of(NodeView& v) const {
        if (v.u8name.empty()) v.u8name = v.t->utf8_name(v.id);
        return v.u8name;
    }

    std::string& u8path_of(NodeView& v) const {
        if (v.u8path.empty() && v.wpath) v.u8path = wide_to_utf8(*v.wpath);
        return v.u8path;
    }

    std::string& ext_of(NodeView& v) const {
        if (v.ext.empty()) node_extension(*v.t, v.id, v.ext);
        return v.ext;
    }

    // FILE_ATTRIBUTE_* bits for the r/a/e letters, fetched on demand. The
    // engines do not record those flags in node->flags today (see common.h),
    // so this is the honest fallback; it is cached and only paid when a query
    // actually references r, a or e.
    uint32_t& fs_attrs(NodeView& v) {
        if (v.fs_attrs_known) return v.fs_attrs;
        auto it = attrs_cache.find(v.id);
        if (it != attrs_cache.end()) {
            v.fs_attrs = it->second;
            v.fs_attrs_known = true;
            return v.fs_attrs;
        }
        DWORD at = 0;
        const std::string& p = u8path_of(v);
        if (!p.empty()) at = GetFileAttributesW(scanned_file(p).c_str());
        if (at == INVALID_FILE_ATTRIBUTES) at = 0;
        uint32_t bits = 0;
        if (at & FILE_ATTRIBUTE_READONLY) bits |= NF_READONLY;
        if (at & FILE_ATTRIBUTE_ARCHIVE) bits |= NF_ARCHIVE;
        if (at & FILE_ATTRIBUTE_ENCRYPTED) bits |= NF_ENCRYPTED;
        if (attrs_cache.size() >= kCacheMax) attrs_cache.clear();
        attrs_cache.emplace(v.id, bits);
        v.fs_attrs = bits;
        v.fs_attrs_known = true;
        return v.fs_attrs;
    }

    const std::string& owner_of(NodeView& v) {
        auto it = owner_cache.find(v.id);
        if (it != owner_cache.end()) return it->second;
        if (owner_cache.size() >= kCacheMax) owner_cache.clear();
        std::string o = owner_of_path(u8path_of(v));
        return owner_cache.emplace(v.id, std::move(o)).first->second;
    }

    // Document metadata for one node, extracted lazily and cached per node id
    // (the "cached per file" contract). Nodes that can never carry metadata
    // are refused before a file is opened: directories, reparse points (a
    // symlink could point outside the scanned root), empty files, files above
    // the 32 MB cap and every extension no supported format parses.
    MetaProps& meta_of(NodeView& v) {
        if (v.meta_known) return v.meta;
        auto it = meta_cache.find(v.id);
        if (it != meta_cache.end()) {
            v.meta = it->second;
            v.meta_known = true;
            return v.meta;
        }
        MetaProps mp;
        std::string reason;
        if (v.node->is_dir()) {
            reason = "directory";
        } else if (v.node->flags & NF_REPARSE) {
            reason = "reparse point skipped";
        } else if (v.node->size == 0) {
            reason = "empty file";
        } else if (v.node->size > kMetaMaxFileBytes) {
            reason = "too big: " + human_bytes(v.node->size) + " above the " +
                     human_bytes(kMetaMaxFileBytes) + " cap";
        } else if (!v.wpath) {
            reason = "no path available";
        } else {
            // Extension gate first: the common case on any volume is a file
            // type that cannot carry metadata, and those are never opened.
            std::string e = ext_of(v);
            if (e.size() > 1 && e[0] == '.') e.erase(0, 1);
            else if (e == "(none)") e.clear();
            if (!meta_ext_supported(e)) {
                reason = e.empty() ? "unsupported format (no extension)"
                                   : "unsupported format for ." + e;
            }
        }
        if (!reason.empty()) {
            mp.skipped = reason;
        } else {
            mp = meta_extract_file(u8path_of(v), v.node->size);
        }
        if (meta_cache.size() >= kCacheMax) meta_cache.clear();
        meta_cache.emplace(v.id, mp);
        v.meta = std::move(mp);
        v.meta_known = true;
        return v.meta;
    }

    // The `content` property: does the file's first 64 KiB contain the
    // needle? Guards, cheapest first: the sweep latch (a latched sweep never
    // opens another file), non-files (directories; reparse points, because a
    // symlink could point outside the scanned root), empty files, then the
    // per-sweep file cap and byte budget. The room is computed BEFORE the
    // read and the read is capped to it, so a content sweep can never read
    // more than the declared budget in total. A NUL in the first 1 KiB marks
    // the file binary and it is skipped, not scanned.
    // The `shortcut` property: does this .lnk's target resolve? Guards first:
    // only .lnk files participate (the eval path also gates on the canonical
    // extension), then one bounded read of the head, parsed by parse_lnk_head
    // above. Unreadable or malformed means invalid; a LocalBasePath target is
    // checked for existence; an IDList-only or network-only link is judged
    // structurally (no COM to resolve it with). Cached per node id like owner.
    bool& shortcut_invalid(NodeView& v) {
        auto it = lnk_cache.find(v.id);
        if (it != lnk_cache.end()) return it->second;
        if (lnk_cache.size() >= kCacheMax) lnk_cache.clear();
        bool invalid = true;
        const std::string& p = u8path_of(v);
        if (!p.empty()) {
            lnk_buf.resize(kLnkWindow);
            const size_t got = read_file_head(p, lnk_buf.data(), kLnkWindow);
            LnkHead h;
            if (got >= 0x4C && parse_lnk_head(lnk_buf.data(), got, h)) {
                if (!h.has_local) {
                    invalid = false;   // PIDL/network target: structurally intact
                } else {
                    // ANSI in the writer's codepage, widened the same way.
                    const int wlen = MultiByteToWideChar(
                        CP_ACP, 0, h.local.c_str(), (int)h.local.size(), nullptr, 0);
                    if (wlen > 0) {
                        std::wstring w((size_t)wlen, L'\0');
                        MultiByteToWideChar(CP_ACP, 0, h.local.c_str(),
                                            (int)h.local.size(), w.data(), wlen);
                        invalid = GetFileAttributesW(w.c_str()) == INVALID_FILE_ATTRIBUTES;
                    }
                }
            }
        }
        return lnk_cache.emplace(v.id, invalid).first->second;
    }

    bool content_hit(const Cmp& c, NodeView& v) {
        if (t_content_sweep.exhausted) return false;
        if (!v.wpath || v.node->is_dir() || (v.node->flags & NF_REPARSE)) return false;
        if (v.node->size == 0) return false;
        if (t_content_sweep.bytes >= content_byte_budget ||
            t_content_sweep.files >= content_file_cap) {
            // Clean stop, not an error and not a hang: this sweep reads
            // nothing more; later content comparisons simply do not match.
            t_content_sweep.exhausted = true;
            return false;
        }
        ++t_content_sweep.files;
        const std::string& p = u8path_of(v);
        if (p.empty()) return false;
        const uint64_t room = content_byte_budget - t_content_sweep.bytes;
        const uint64_t want = std::min<uint64_t>({kContentWindow, v.node->size, room});
        content_buf.resize((size_t)want);
        const size_t got = read_file_head(p, content_buf.data(), (size_t)want);
        t_content_sweep.bytes += got;
        if (got == 0) return false;
        const size_t probe = got < kContentBinaryProbe ? got : kContentBinaryProbe;
        for (size_t k = 0; k < probe; ++k)
            if (content_buf[k] == '\0') return false;   // binary: skipped, not scanned
        return c.op == Op::Contains ? bytes_contains(content_buf.data(), got, c.sval)
                                    : bytes_icontains(content_buf.data(), got, c.nfold);
    }

    // Shared evaluator for the five document-metadata text fields. Same
    // operator semantics as owner: relational and equality comparisons fold
    // case, contains/starts/ends are case-sensitive, ~ folds, regex runs
    // under the parse-time guards.
    bool eval_text(const std::string& val, const Cmp& c) const {
        switch (c.op) {
            case Op::Eq: return s_eq(val, c.sval, true);
            case Op::Ne: return !s_eq(val, c.sval, true);
            case Op::Lt: return s_rel(val, c.sval, true) < 0;
            case Op::Le: return s_rel(val, c.sval, true) <= 0;
            case Op::Gt: return s_rel(val, c.sval, true) > 0;
            case Op::Ge: return s_rel(val, c.sval, true) >= 0;
            case Op::Contains: return s_contains(val, c.sval, true);
            case Op::Starts: return s_starts(val, c.sval, true);
            case Op::Ends: return s_ends(val, c.sval, true);
            case Op::IContains: return s_contains(val, c.sval, true);
            case Op::Glob: return match_glob(c.wraw, utf8_to_wide(val));
            case Op::Regex: return regex_hit(val, *c.re);
        }
        return false;
    }

    // Effective NF_* mask for the attrs comparison: h/s/c/p from the node
    // flags, r/a/e from the filesystem fallback when the query asks for them.
    uint32_t attr_mask_of(NodeView& v, uint32_t wanted) {
        uint32_t m = v.node->flags & (NF_HIDDEN | NF_SYSTEM | NF_COMPRESSED | NF_REPARSE);
        if (wanted & (NF_READONLY | NF_ARCHIVE | NF_ENCRYPTED)) m |= fs_attrs(v);
        return m;
    }

    bool eval_cmp(const Cmp& c, NodeView& v) {
        switch (c.prop) {
            case Prop::Name: {
                const wchar_t* p = nullptr;
                size_t n = 0;
                name_of(v, p, n);
                switch (c.op) {
                    case Op::Eq: return w_eq(p, n, c.wfold, true);
                    case Op::Ne: return !w_eq(p, n, c.wfold, true);
                    case Op::Lt: return w_rel(p, n, c.wfold, true) < 0;
                    case Op::Le: return w_rel(p, n, c.wfold, true) <= 0;
                    case Op::Gt: return w_rel(p, n, c.wfold, true) > 0;
                    case Op::Ge: return w_rel(p, n, c.wfold, true) >= 0;
                    case Op::Contains: return w_contains(p, n, c.wraw);
                    case Op::Starts: return w_starts(p, n, c.wraw, false);
                    case Op::Ends: return w_ends(p, n, c.wraw, false);
                    case Op::IContains: return w_icontains(p, n, c.wfold);
                    case Op::Glob: return match_glob(c.wraw, std::wstring(p, n));
                    case Op::Regex: return regex_hit(u8name_of(v), *c.re);
                }
                return false;
            }
            case Prop::Path: {
                if (!v.wpath) return false;
                const std::wstring& w = *v.wpath;
                switch (c.op) {
                    case Op::Eq: return w_eq(w.data(), w.size(), c.wfold, true);
                    case Op::Ne: return !w_eq(w.data(), w.size(), c.wfold, true);
                    case Op::Lt: return w_rel(w.data(), w.size(), c.wfold, true) < 0;
                    case Op::Le: return w_rel(w.data(), w.size(), c.wfold, true) <= 0;
                    case Op::Gt: return w_rel(w.data(), w.size(), c.wfold, true) > 0;
                    case Op::Ge: return w_rel(w.data(), w.size(), c.wfold, true) >= 0;
                    case Op::Contains: return w_contains(w.data(), w.size(), c.wraw);
                    case Op::Starts: return w_starts(w.data(), w.size(), c.wraw, false);
                    case Op::Ends: return w_ends(w.data(), w.size(), c.wraw, false);
                    case Op::IContains: return w_icontains(w.data(), w.size(), c.wfold);
                    case Op::Glob: return match_glob(c.wraw, w);
                    case Op::Regex: return regex_hit(u8path_of(v), *c.re);
                }
                return false;
            }
            case Prop::Ext: {
                // The engine canonicalises extensions to lowercase, so every
                // operator on ext is case-insensitive (documented in query.h).
                const std::string& e = ext_of(v);
                switch (c.op) {
                    case Op::Eq: return s_eq(e, c.sval, true);
                    case Op::Ne: return !s_eq(e, c.sval, true);
                    case Op::Lt: return s_rel(e, c.sval, true) < 0;
                    case Op::Le: return s_rel(e, c.sval, true) <= 0;
                    case Op::Gt: return s_rel(e, c.sval, true) > 0;
                    case Op::Ge: return s_rel(e, c.sval, true) >= 0;
                    case Op::Contains: return s_contains(e, c.sval, true);
                    case Op::Starts: return s_starts(e, c.sval, true);
                    case Op::Ends: return s_ends(e, c.sval, true);
                    case Op::IContains: return s_contains(e, c.sval, true);
                    case Op::Glob: return match_glob(utf8_to_wide(c.sval), utf8_to_wide(e));
                    case Op::Regex: return regex_hit(e, *c.re);
                }
                return false;
            }
            case Prop::Owner: {
                const std::string& o = owner_of(v);
                switch (c.op) {
                    case Op::Eq: return s_eq(o, c.sval, true);
                    case Op::Ne: return !s_eq(o, c.sval, true);
                    case Op::Lt: return s_rel(o, c.sval, true) < 0;
                    case Op::Le: return s_rel(o, c.sval, true) <= 0;
                    case Op::Gt: return s_rel(o, c.sval, true) > 0;
                    case Op::Ge: return s_rel(o, c.sval, true) >= 0;
                    case Op::Contains: return s_contains(o, c.sval, true);
                    case Op::Starts: return s_starts(o, c.sval, true);
                    case Op::Ends: return s_ends(o, c.sval, true);
                    case Op::IContains: return s_contains(o, c.sval, true);
                    case Op::Glob: return match_glob(c.wraw, utf8_to_wide(o));
                    case Op::Regex: return regex_hit(o, *c.re);
                }
                return false;
            }
            case Prop::Size:   return num_cmp(c, v.node->size);
            case Prop::Alloc:  return num_cmp(c, v.node->alloc);
            case Prop::Files:  return num_cmp(c, v.node->files);
            case Prop::Dirs:   return num_cmp(c, v.node->dirs);
            case Prop::Depth:  return num_cmp(c, v.node->depth);
            case Prop::Pathlen: {
                // Full path length in UTF-16 code units, exactly what the
                // path property matches against (a matched dir has no
                // trailing separator; the scan root is never evaluated).
                if (!v.wpath) return false;
                return num_cmp(c, (uint64_t)v.wpath->size());
            }
            case Prop::Shortcut: {
                // Only .lnk files ever match: every other node fails every
                // comparison, the same rule metadata comparisons follow for
                // formats that cannot carry the field.
                if (!v.wpath || v.node->is_dir() || (v.node->flags & NF_REPARSE)) return false;
                if (ext_of(v) != ".lnk") return false;
                const bool invalid = shortcut_invalid(v);
                const bool hit = invalid == (c.sval == "invalid");
                return c.op == Op::Eq ? hit : !hit;
            }
            case Prop::Mtime:  return signed_cmp(c, v.node->mtime, c.tval);
            case Prop::Age: {
                // Unknown mtimes (0 or earlier) have no age: every comparison
                // fails. This is deliberately strict - an untimestamped file
                // must not silently satisfy "older than" or "newer than".
                if (v.node->mtime <= 0) return false;
                const int64_t age = now - v.node->mtime;
                return signed_cmp(c, age, c.tval);
            }
            case Prop::Kind: {
                const bool is_dir = v.node->is_dir();
                const bool want_dir = c.sval == "dir";
                if (c.op == Op::Eq) return is_dir == want_dir;
                return is_dir != want_dir;
            }
            case Prop::Group: {
                // File-type groups are a property of file extensions; a folder
                // never matches either form (like shortcut: for non-.lnk).
                if (v.node->is_dir()) return false;
                const int gid = (int)c.nval;
                const bool in = ext_in_group(gid, ext_of(v));
                return c.op == Op::Eq ? in : !in;
            }
            case Prop::Attrs: {
                const uint32_t eff = attr_mask_of(v, c.attr_mask);
                if (c.op == Op::Eq) return (eff & c.attr_mask) == c.attr_mask;
                return (eff & c.attr_mask) == 0;
            }
            case Prop::Content:  return content_hit(c, v);
            case Prop::Subject:  break;   // unreachable: subject comparisons fail at compile time
            case Prop::Author:   return eval_text(meta_of(v).author, c);
            case Prop::Title:    return eval_text(meta_of(v).title, c);
            case Prop::Company:  return eval_text(meta_of(v).company, c);
            case Prop::Camera:   return eval_text(meta_of(v).camera, c);
            case Prop::Software: return eval_text(meta_of(v).software, c);
        }
        return false;
    }

    static bool num_cmp(const Cmp& c, uint64_t got, uint64_t want) {
        switch (c.op) {
            case Op::Eq: return got == want;
            case Op::Ne: return got != want;
            case Op::Lt: return got < want;
            case Op::Le: return got <= want;
            case Op::Gt: return got > want;
            default: return got >= want;
        }
    }
    static bool num_cmp(const Cmp& c, uint64_t got) { return num_cmp(c, got, c.nval); }

    static bool signed_cmp(const Cmp& c, int64_t got, int64_t want) {
        switch (c.op) {
            case Op::Eq: return got == want;
            case Op::Ne: return got != want;
            case Op::Lt: return got < want;
            case Op::Le: return got <= want;
            case Op::Gt: return got > want;
            default: return got >= want;
        }
    }

    // Regex over UTF-8 text. The subject is capped at 4096 characters: a
    // longer path matches against its first 4096 characters (documented in
    // the file header). This keeps the per-node worst case bounded even for a
    // pattern the parse-time guards let through.
    static bool regex_hit(const std::string& subject, const std::regex& re) {
        if (subject.empty()) return false;
        const char* data = subject.data();
        size_t len = subject.size();
        if (len > 4096) len = 4096;
        try {
            return std::regex_search(data, data + len, re);
        } catch (const std::regex_error&) {
            return false;   // a runtime error on one node must not abort the sweep
        }
    }
};

// ---- Query facade

std::string lnk_target_of_path(const std::string& utf8_path) {
    if (utf8_path.empty()) return {};
    std::vector<char> buf(kLnkWindow);
    const size_t got = read_file_head(utf8_path, buf.data(), kLnkWindow);
    if (got < 0x4C) return {};
    LnkHead h;
    if (!parse_lnk_head(buf.data(), got, h) || !h.has_local) return {};
    const int wlen = MultiByteToWideChar(CP_ACP, 0, h.local.c_str(), (int)h.local.size(),
                                         nullptr, 0);
    if (wlen <= 0) return {};
    std::wstring w((size_t)wlen, L'\0');
    MultiByteToWideChar(CP_ACP, 0, h.local.c_str(), (int)h.local.size(), w.data(), wlen);
    return wide_to_utf8(w);
}

Query::~Query() = default;

std::unique_ptr<Query> Query::compile(const std::string& text, QueryError& err) {
    err = QueryError{};
    Parser p(text, &err);
    Ast ast;
    if (!p.parse_query(ast)) return nullptr;
    auto q = std::unique_ptr<Query>(new Query());
    q->text_ = text;
    q->impl_ = std::make_unique<Impl>();
    q->impl_->root = std::move(ast);
    q->impl_->now = p.now;
    // r/a/e attrs resolve through the filesystem, which needs the path too;
    // document metadata opens files, so it needs the path as well.
    q->impl_->needs_path = p.needs_path || p.needs_fs_attrs;
    q->impl_->needs_fs_attrs = p.needs_fs_attrs;
    q->impl_->needs_meta = p.needs_meta;
    // Content-search budgets are read once per compiled query (defaults and
    // variable names in the content-search support block), so a sweep never
    // re-reads the environment per node.
    q->impl_->content_byte_budget = content_budget_from_env();
    q->impl_->content_file_cap = content_files_from_env();
    return q;
}

std::unique_ptr<Query> Query::from_legacy(const std::string& name_glob, uint64_t min_size,
                                          long long older_than_days, const std::string& kind,
                                          QueryError& err) {
    if (name_glob.empty() && min_size == 0 && older_than_days <= 0 && kind.empty()) {
        err = QueryError{0, "no filters given: pass --query or one of "
                            "--name/--min-size/--older-than/--kind"};
        return nullptr;
    }
    auto esc = [](const std::string& v) {
        std::string o;
        for (char c : v) {
            if (c == ' ' || c == ',' || c == '(' || c == ')' || c == '\\') o.push_back('\\');
            o.push_back(c);
        }
        return o;
    };
    std::string q;
    auto add = [&](const std::string& piece) {
        if (!q.empty()) q += ' ';
        q += piece;
    };
    if (!name_glob.empty()) add("name:glob:" + esc(name_glob));
    if (min_size > 0) add("size:>=" + std::to_string(min_size));
    if (older_than_days > 0) add("age:>" + std::to_string(older_than_days) + "d");
    if (!kind.empty()) add("kind:=" + esc(fold_s(kind)));
    return compile(q, err);
}

bool Query::needs_path() const { return impl_ ? impl_->needs_path : false; }
bool Query::needs_fs_attrs() const { return impl_ ? impl_->needs_fs_attrs : false; }
bool Query::needs_meta() const { return impl_ ? impl_->needs_meta : false; }

bool Query::matches(NodeView& view) const {
    return impl_->eval(impl_->root, view);
}

void Query::reset_caches() {
    if (!impl_) return;
    impl_->owner_cache.clear();
    impl_->attrs_cache.clear();
    impl_->meta_cache.clear();
    impl_->lnk_cache.clear();
}

// ------------------------------------------------------------------- sweep
bool find_by_query(const Tree& t, const Query& q, size_t limit,
                   std::vector<FindHit>& out, bool& truncated) {
    // A fresh sweep starts with a fresh content-search budget: the counters
    // and the exhausted latch are per sweep on this thread, so a caller that
    // runs several sweeps (the API's multi-root search) grants each one its
    // own budget.
    t_content_sweep = ContentSweep{};
    out.clear();
    truncated = false;
    if (!q.impl_ || t.nodes.empty()) return false;
    const size_t cap = limit == 0 ? 1 : limit;

    auto make_hit = [&](uint32_t id, const std::wstring* wpath) {
        const Node& n = t.nodes[id];
        FindHit h;
        h.id = id;
        h.name = t.utf8_name(id);
        h.path = wpath ? wide_to_utf8(*wpath) : t.path_of(id);
        node_extension(t, id, h.ext);
        h.size = n.size;
        h.alloc = n.alloc;
        h.mtime = n.mtime;
        h.is_dir = n.is_dir();
        return h;
    };

    if (!q.impl_->needs_path) {
        // Arena sweep: no path construction at all until a node matches (the
        // matched nodes get paths for the output; matches are capped).
        const uint32_t total = (uint32_t)t.nodes.size();
        Query::NodeView v;
        v.t = &t;
        for (uint32_t i = 0; i < total; ++i) {
            if (i == t.root) continue;
            const Node& n = t.nodes[i];
            v.id = i;
            v.node = &n;
            v.ext.clear();
            v.u8name.clear();
            v.u8path.clear();
            v.fs_attrs_known = false;
            v.meta_known = false;
            v.wpath = nullptr;
            if (!q.matches(v)) continue;
            if (out.size() >= cap) { truncated = true; break; }
            out.push_back(make_hit(i, nullptr));
        }
        return true;
    }

    // DFS with one shared path buffer: no per-node string is allocated, and
    // the buffer only ever holds the deepest path seen. Children are visited
    // in sibling order; nodes unreachable from the root (a damaged arena) are
    // skipped, exactly as they are invisible everywhere else in the UI.
    struct Frame { uint32_t id; size_t base; };
    std::vector<Frame> stack;
    std::vector<uint32_t> kids;
    std::wstring buf;
    stack.push_back({t.root, 0});
    Query::NodeView v;
    v.t = &t;
    while (!stack.empty()) {
        const Frame f = stack.back();
        stack.pop_back();
        buf.resize(f.base);
        const Node& n = t.nodes[f.id];
        const size_t off = n.name_off, len = n.name_len;
        if (off > t.names.size() || len > t.names.size() - off) continue;
        // The root that joins several folders is no part of a path (path_of()).
        const bool joining = f.id == t.root && t.multi_root();
        if (!joining) buf.append(t.names, off, len);
        v.id = f.id;
        v.node = &n;
        v.ext.clear();
        v.u8name.clear();
        v.u8path.clear();
        v.fs_attrs_known = false;
        v.meta_known = false;
        v.wpath = &buf;
        // Evaluate and capture the hit BEFORE the child separator is appended,
        // so a matched leaf path never carries a trailing '\'.
        const bool match = f.id != t.root && q.matches(v);
        if (match) {
            if (out.size() >= cap) { truncated = true; break; }
            out.push_back(make_hit(f.id, &buf));
        }
        kids.clear();
        for (uint32_t c = n.first_child; c != Node::kNoNode && c < t.nodes.size();
             c = t.nodes[c].next_sib)
            kids.push_back(c);
        if (kids.empty()) continue;
        // Base for children: this node's path plus one separator, appended
        // NOW so the buffer length matches child_base when a child pops (a
        // plain resize() would pad with nulls instead).
        size_t child_base = buf.size();
        if (!joining && (child_base == 0 || buf.back() != VOLUNDEX_WSEP)) {
            buf.push_back(VOLUNDEX_WSEP);
            ++child_base;
        }
        for (size_t k = kids.size(); k-- > 0;) stack.push_back({kids[k], child_base});
    }
    return true;
}

// Content-search sweep state of THIS thread: the counters find_by_query
// resets at entry and the exhausted latch. Returns true when the last sweep
// on this thread did content work (opened at least one file), which is the
// caller's signal that the counters are meaningful. Declared by callers that
// need it (api.cpp forward-declares it); deliberately not part of query.h's
// contract until the reporting graduates.
bool query_content_budget_state(bool& exhausted, uint64_t& bytes_read, uint64_t& files_opened) {
    exhausted = t_content_sweep.exhausted;
    bytes_read = t_content_sweep.bytes;
    files_opened = t_content_sweep.files;
    return t_content_sweep.files != 0;
}

// ----------------------------------------------------------------- selftest
bool query_selftest(std::string& report) {
    bool all = true;
    auto add = [&](bool ok, const std::string& name, const std::string& detail = {}) {
        report += ok ? "PASS " : "FAIL ";
        report += name;
        if (!detail.empty()) {
            report += ' ';
            report += detail;
        }
        report += '\n';
        if (!ok) all = false;
    };

    const int64_t now = (int64_t)time(nullptr);

    // ------------------------------------------------------------ test tree
    // root "C:\" / docs{a.txt, b.log(H+C), "my report final.txt"} /
    // pics{x.jpg, nested{y.png}}
    Tree t;
    t.names.assign(L"C:" VOLUNDEX_LSEP, 3);
    t.nodes[0].name_len = 3;
    uint32_t docs = t.add_node(0, L"docs", 4, NF_DIR);
    uint32_t pics = t.add_node(0, L"pics", 4, NF_DIR);
    uint32_t a_txt = t.add_node(docs, L"a.txt", 5, 0);
    uint32_t b_log = t.add_node(docs, L"b.log", 5, NF_HIDDEN | NF_COMPRESSED);
    uint32_t rep = t.add_node(docs, L"my report final.txt", 19, 0);
    uint32_t x_jpg = t.add_node(pics, L"x.jpg", 5, 0);
    uint32_t nested = t.add_node(pics, L"nested", 6, NF_DIR);
    uint32_t y_png = t.add_node(nested, L"y.png", 5, 0);
    t.nodes[a_txt].size = 100;
    t.nodes[a_txt].mtime = now - 40ll * 86400;
    t.nodes[b_log].size = 2000000;
    t.nodes[b_log].mtime = now - 2ll * 86400;
    t.nodes[rep].size = 5000000;
    t.nodes[rep].mtime = now - 10ll * 86400;
    t.nodes[x_jpg].size = 5242880;             // exactly 5M
    t.nodes[x_jpg].mtime = now - 200ll * 86400;
    t.nodes[y_png].size = 10;
    t.nodes[y_png].mtime = now - 400ll * 86400;
    t.aggregate();

    // Files:  a.txt 100 B/40d | b.log 2 000 000 B/2d H+C
    //         "my report final.txt" 5 000 000 B/10d | x.jpg 5 242 880 B/200d
    //         y.png 10 B/400d.  Dirs: docs, pics, nested.  8 nodes + root.
    auto hits_of = [&](const std::string& q, std::string* err_out = nullptr) -> int {
        QueryError e;
        auto parsed = Query::compile(q, e);
        if (!parsed) {
            if (err_out) *err_out = e.message;
            return -1;
        }
        std::vector<FindHit> hits;
        bool tr = false;
        if (!find_by_query(t, *parsed, 100, hits, tr)) return -1;
        return (int)hits.size();
    };

    // ------------------------------------------------------------ valid forms
    struct VC { const char* q; int want; };
    static const VC vcs[] = {
        {"kind:=file size:>1M", 3},                 // b.log, report, x.jpg
        {"kind:=file size:>=5M", 1},                // x.jpg (exactly 5M); report 5e6 < 5M
        {"kind:=file size:>1.5G", 0},
        {"size:>1M", 5},                            // 3 files + docs + pics rollups
        {"kind:=file size:>3M ext:=.jpg, ext:=.log", 2},   // AND binds tighter than OR
        {"(size:>3M, ext:=.log) ext:=.log", 1},         // b.log; parens override
        {"name:contains:report\\ final", 1},            // escaped space
        {"name:contains:report", 1},
#if defined(_WIN32)
        {"path:contains:pics\\\\nested", 2},            // nested + y.png; escaped backslash
        {"path:starts:C:\\\\docs\\\\", 3},              // a.txt, b.log, report
#else
        {"path:contains:pics/nested", 2},
        {"path:starts:C:/docs/", 3},
#endif
        {"ext:=.JPG", 1},                               // ext folds case
        {"kind:=file name:contains:REPORT", 0},         // contains is case-sensitive
        {"kind:=file name:contains:report", 1},
        {"name:~:REPORT", 1},                           // ~ folds case
        {"name:regex:^[ab]\\.", 2},                     // a.txt, b.log
        {"name:glob:*.log", 1},                         // legacy wildcard operator
        {"kind:=file age:>30d", 3},                     // a.txt, x.jpg, y.png
        {"kind:=file age:>1y", 1},                      // y.png only
        {"kind:=file age:>1y2m3d", 0},                  // 428d exceeds every file's age
        {"kind:=file mtime:>30d", 2},                   // b.log, report
        {"attrs:=h", 1},                                // b.log
        {"attrs:=h,c", 1},
        {"attrs:!=h", 7},                               // everything else
        {"depth:=1", 2},                                // docs, pics
        {"kind:=file depth:<=2", 4},
        {"kind:=dir", 3},
        {"kind:=file size:>=1K size:<3M", 1},           // b.log
        {"kind:=file group:Video files", 0},            // no videos in this tree
        {"group:Image files", 2},                       // x.jpg, y.png
        {"group:image", 2},                             // short alias
        {"group:Pictures", 2},                          // alias
        {"group:Document files", 3},                    // a.txt, b.log, "my report final.txt"
        {"group:Document files size:>1M", 2},           // b.log + report; AND still binds
        {"kind:=file group:!=Image files", 3},          // non-image files
        {"group:!=video", 5},                           // every file (dirs never match)
        {"group:Archive files", 0},
        {"group:Audio", 0},
        {"group:Email files", 0},
        {"group:Executable", 0},
        {"pathlen:>260", 0},                            // no long-path entries here
        {"pathlen:<260", 8},                            // every non-root node
        {"pathlen:=7", 2},                              // docs, pics
        {"kind:=file pathlen:>=20", 2},                 // y.png (20) + report (27)
        {"kind:=file pathlen:>20", 1},                  // report only
    };
    for (const VC& k : vcs) {
        const int got = hits_of(k.q);
        if (got < 0) {
            QueryError e;
            Query::compile(k.q, e);
            add(false, "query/eval-" + std::to_string(&k - &vcs[0]) + " " + k.q, "compile failed: " + e.message);
        } else {
            add(got == k.want, "query/eval-" + std::to_string(&k - &vcs[0]) + " " + k.q,
                "hits=" + std::to_string(got) + " want=" + std::to_string(k.want));
        }
    }

    // from_legacy translation: the old flags as one predicate
    {
        QueryError e;
        std::vector<FindHit> hits;
        bool tr = false;
        auto q = Query::from_legacy("*.j*", 1000000, 0, "file", e);
        const bool ok = q && find_by_query(t, *q, 100, hits, tr) && hits.size() == 1;
        add(ok, "query/legacy-flags", ok ? hits[0].path : (q ? "wrong count" : e.message));
        auto q2 = Query::from_legacy("", 0, 30, "file", e);
        const bool ok2 = q2 && find_by_query(t, *q2, 100, hits, tr);
        // age>30d files: a.txt, x.jpg, y.png -> 3
        add(ok2 && hits.size() == 3, "query/legacy-older-than",
            ok2 ? ("hits=" + std::to_string(hits.size())) : e.message);
        auto q3 = Query::from_legacy("", 0, 0, "", e);
        add(!q3, "query/legacy-empty", e.message);
    }

    // needs_path / needs_fs_attrs wiring
    {
        QueryError e;
        auto o = Query::compile("owner:contains:anna", e);
        auto r = Query::compile("attrs:=r", e);
        auto n = Query::compile("size:>1G", e);
        add(o && o->needs_path() && !o->needs_fs_attrs(), "query/needs-path-owner", {});
        add(r && r->needs_path() && r->needs_fs_attrs(), "query/needs-path-attrs", {});
        add(n && !n->needs_path(), "query/needs-path-plain", {});
        // pathlen matches over the full path and shortcut reads the file
        // head: both must force the allocating DFS sweep, and neither may
        // claim the filesystem-attrs or metadata families.
        auto pl = Query::compile("pathlen:>260", e);
        auto sc = Query::compile("shortcut:=invalid", e);
        add(pl && pl->needs_path() && !pl->needs_fs_attrs() && !pl->needs_meta(),
            "query/needs-path-pathlen", {});
        add(sc && sc->needs_path() && !sc->needs_fs_attrs() && !sc->needs_meta(),
            "query/needs-path-shortcut", {});
    }

    // ---------------------------------------------------- malformed queries
    struct EC { const char* q; size_t off; const char* needle; };
    static const std::string long_regex = "name:regex:" + std::string(300, 'a');
    static const EC ecs[] = {
        {"", 0, "empty query"},
        {"siez:>1G", 0, "unknown property"},
        {"size:>1G siez:>2G", 9, "unknown property"},   // offset of the bad property
        {"size::>1G", 5, "unknown operator"},
        {"size:>", 6, "missing value"},
        {"size:>1G ext", 12, "expected ':'"},           // property "ext" with no operator
        {"(ext:=.jpg", 10, "unbalanced"},
        {"ext:=.jpg )", 10, "unexpected"},
        {"ext:=.jpg)", 9, "unexpected"},
        {"ext:.jpg", 4, "unknown operator"},   // an operator is required
        {"size:=99999999999999999999999999", 6, "is not a size"},   // 2^64+ overflow
        {"size:>18446744073709551616", 6, "is not a size"},
        {"size:contains:1G", 14, "takes =, !=, <, <="},
        {"depth:=1K", 8, "plain digits"},
        {"depth:=65536", 11, "65535"},
        {"age:>5x", 6, "unknown duration unit"},
        {"age:>d", 5, "duration takes digits"},
        {"age:>111111111111111d", 21, "duration is too large"},
        {"attrs:=z", 7, "unknown attribute letter"},
        {"attrs:contains:h", 15, "takes = and !="},
        {"kind:=folder", 6, "kind takes"},
        {"mtime:>1099511627777", 7, "out of range"},
        {"name:regex:\\(a+\\)+b", 11, "catastrophic"},   // regex groups must be escaped
        {"name:regex:a{2000}", 11, "repetition count"},
        {long_regex.c_str(), 11, "256-character"},
        {"name:regex:[", 11, "invalid regular expression"},
        {"name:regex:.*.*.*.*.*", 11, "consecutive quantified"},
        {"pathlen:contains:5", 17, "takes =, !=, <, <="},
        {"pathlen:=1K", 10, "plain digits"},            // the 'K' byte is the offender
        {"pathlen:=32768", 13, "cannot exceed 32767"},  // the 5th digit crosses the cap
        {"shortcut:=maybe", 10, "shortcut takes"},
        {"shortcut:contains:invalid", 18, "takes = and !="},
        {"group:Widget files", 6, "unknown file-type group"},
        {"group:!=Widget", 8, "unknown file-type group"},
    };
    for (const EC& k : ecs) {
        QueryError e;
        const bool ok = Query::compile(k.q, e) == nullptr &&
                        e.message.find(k.needle) != std::string::npos;
        add(ok, "query/err-" + std::to_string(&k - &ecs[0]) + " " + (*k.q ? k.q : "(empty)"),
            "offset=" + std::to_string(e.offset) + " msg=" + e.message);
        if (ok && e.offset != k.off)
            add(false, std::string("query/err-off ") + k.q,
                "offset=" + std::to_string(e.offset) + " want=" + std::to_string(k.off));
    }

    // ------------------------------------------------- include-only filters
    {
        auto build = [&]() {
            Tree tr;
            tr.names.assign(L"C:" VOLUNDEX_LSEP, 3);
            tr.nodes[0].name_len = 3;
            uint32_t d1 = tr.add_node(0, L"d1", 2, NF_DIR);
            uint32_t f1 = tr.add_node(d1, L"one.txt", 7, 0);
            tr.nodes[f1].size = 1000;
            tr.nodes[f1].mtime = now - 40ll * 86400;    // fresh enough for newer-than-100d
            uint32_t f2 = tr.add_node(d1, L"two.jpg", 7, 0);
            tr.nodes[f2].size = 200;
            tr.nodes[f2].mtime = now - 400ll * 86400;   // old
            uint32_t f3 = tr.add_node(d1, L"three.png", 9, 0);
            tr.nodes[f3].size = 300;
            tr.nodes[f3].mtime = now - 1ll * 86400;     // fresh
            tr.aggregate();
            return tr;
        };
        ScanStats st;
        Tree tr = build();
        IncludeOnly f;
        f.exts = {"jpg", "png"};
        tree_apply_include_only(tr, f, &st);
        add(st.filtered.load() == 1 && tr.nodes[tr.root].files == 2 &&
                tr.nodes[tr.root].size == 500,
            "query/only-ext",
            "files=" + std::to_string(tr.nodes[tr.root].files) +
                " size=" + std::to_string(tr.nodes[tr.root].size) +
                " filtered=" + std::to_string(st.filtered.load()));

        st.reset();
        Tree tr2 = build();
        IncludeOnly f2;
        f2.newer_days = 100;               // keeps one.txt (40d) and three.png (1d)
        tree_apply_include_only(tr2, f2, &st);
        add(st.filtered.load() == 1 && tr2.nodes[tr2.root].files == 2 &&
                tr2.nodes[tr2.root].size == 1300,
            "query/only-newer",
            "files=" + std::to_string(tr2.nodes[tr2.root].files) +
                " size=" + std::to_string(tr2.nodes[tr2.root].size) +
                " filtered=" + std::to_string(st.filtered.load()));

        st.reset();
        Tree tr3 = build();
        IncludeOnly f3;
        tree_apply_include_only(tr3, f3, &st);
        add(tr3.nodes[tr3.root].files == 3 && st.filtered.load() == 0,
            "query/only-empty", "no filter changes nothing");
    }

    // ------------------------------------------ typed exclusion rules (B10)
    {
        auto build = [&]() {
            Tree tr;
            tr.names.assign(L"C:" VOLUNDEX_LSEP VOLUNDEX_LSEP, 3);
            tr.nodes[0].name_len = 3;
            uint32_t d1 = tr.add_node(0, L"keep", 4, NF_DIR);
            uint32_t f1 = tr.add_node(d1, L"one.txt", 7, 0);
            tr.nodes[f1].size = 1000;
            uint32_t f2 = tr.add_node(d1, L"two.tmp", 7, 0);
            tr.nodes[f2].size = 200;
            uint32_t d2 = tr.add_node(0, L"cache", 5, NF_DIR);
            uint32_t f3 = tr.add_node(d2, L"big.bin", 7, 0);
            tr.nodes[f3].size = 5000;
            tr.aggregate();
            return tr;
        };
        QueryError qe;
        auto q = Query::compile("ext:=.tmp, name:glob:cache", qe);
        add(q != nullptr, "query/exclude-compile", q ? "" : qe.message);
        if (q) {
            Tree tr = build();
            ScanStats st;
            tree_apply_exclude_query(tr, *q, &st);
            const uint32_t root = tr.root;
            std::vector<std::string> paths;
            for (uint32_t i = 0; i < tr.nodes.size(); ++i) paths.push_back(tr.path_of(i));
            bool has_tmp = false, has_cache = false, has_one = false;
            for (const auto& p : paths) {
                if (p.find("two.tmp") != std::string::npos) has_tmp = true;
                if (p.find("cache") != std::string::npos) has_cache = true;
                if (p.find("one.txt") != std::string::npos) has_one = true;
            }
            add(!has_tmp && !has_cache && has_one &&
                    tr.nodes[root].files == 1 && tr.nodes[root].size == 1000 &&
                    st.filtered.load() == 3,
                "query/exclude-typed",
                "files=" + std::to_string(tr.nodes[root].files) +
                    " size=" + std::to_string(tr.nodes[root].size) +
                    " filtered=" + std::to_string(st.filtered.load()));
        }
        QueryError be;
        add(Query::compile("size:>", be) == nullptr && !be.message.empty(),
            "query/exclude-bad", be.message);
    }

    // Recursion guard: before the cap, ~800 nested groups took the process down
    // with STATUS_STACK_OVERFLOW. 64 must still compile; 1000 must be a clean
    // error, not a crash.
    {
        auto nested = [](int n) {
            std::string q;
            for (int k = 0; k < n; ++k) q += '(';
            q += "size:>1K";
            for (int k = 0; k < n; ++k) q += ')';
            return q;
        };
        QueryError e64, e_big;
        auto q64 = Query::compile(nested(64), e64);
        add(q64 != nullptr, "query/nest-64-ok", q64 ? "" : e64.message);
        auto q_big = Query::compile(nested(1000), e_big);
        add(q_big == nullptr && e_big.message.find("nested too deeply") != std::string::npos,
            "query/nest-cap", q_big ? "1000 groups compiled" : e_big.message);
    }

    // ------------------------------------------ .lnk header classification
    // Pure functions of synthetic bytes: the [MS-SHLLINK] parser is tested
    // without a single file read (the end-to-end cases with real files live
    // in the disk block below).
    {
        auto head = [](uint32_t flags) {
            std::string b(0x4C, '\0');
            b[0] = '\x4C';
            static const unsigned char clsid[16] = {0x01, 0x14, 0x02, 0x00, 0x00, 0x00,
                                                    0x00, 0x00, 0xC0, 0x00, 0x00, 0x00,
                                                    0x00, 0x00, 0x00, 0x46};
            std::memcpy(&b[4], clsid, 16);
            std::memcpy(&b[0x14], &flags, 4);
            return b;
        };
        auto put32at = [](std::string& s, size_t off, uint32_t v) {
            std::memcpy(&s[off], &v, 4);
        };
        auto put16 = [](std::string& s, uint16_t v) {
            s.append((const char*)&v, 2);
        };
        auto put_idlist = [&](std::string b, uint16_t idsize, uint16_t item_len,
                              size_t items) {
            // `items` items of `item_len` bytes each, then the terminator; the
            // caller picks `idsize`, which is what makes an overrun possible.
            put16(b, idsize);
            for (size_t k = 0; k < items; ++k) {
                put16(b, item_len);
                b.append(item_len - 2, 'i');
            }
            put16(b, 0);
            return b;
        };
        auto with_linkinfo = [&](std::string b, const std::string& path, uint32_t lisize,
                                 size_t base) {
            // LinkInfo lives at `base` (right after an ID list when one is
            // present). Resize first: every write below lands inside.
            const size_t needed = base + 0x2C + path.size() + 1;
            if (b.size() < needed) b.resize(needed, '\0');
            put32at(b, base + 0x00, lisize);
            put32at(b, base + 0x04, 0x1C);          // LinkInfoHeaderSize
            put32at(b, base + 0x08, 0x1);           // VolumeIDAndLocalBasePath
            put32at(b, base + 0x0C, 0x1C);          // VolumeIDOffset
            put32at(b, base + 0x10, 0x2C);          // LocalBasePathOffset
            put32at(b, base + 0x14, 0);             // no common network link
            put32at(b, base + 0x18, 0x2C + (uint32_t)path.size() + 1);
            // VolumeID at base+0x1C: 0x10 bytes, empty label at its end.
            put32at(b, base + 0x1C, 0x10);
            put32at(b, base + 0x20, 3);
            put32at(b, base + 0x24, 0);
            put32at(b, base + 0x28, 0x10);
            std::memcpy(&b[base + 0x2C], path.c_str(), path.size());
            return b;
        };
        LnkHead h;
        add(!parse_lnk_head(head(2).data(), 0x20, h), "lnk/head-truncated", {});
        {
            std::string b = head(2);
            b[5] = '\x15';                        // one CLSID byte off
            add(!parse_lnk_head(b.data(), b.size(), h), "lnk/bad-clsid", {});
        }
        add(!parse_lnk_head(head(0).data(), head(0).size(), h), "lnk/no-target", {});
        {
            std::string b = put_idlist(head(1), 18, 8, 2);
            add(parse_lnk_head(b.data(), b.size(), h) && h.ok && !h.has_local,
                "lnk/idlist-ok", {});
        }
        {
            std::string b = put_idlist(head(1), 10, 40, 1);   // item overruns the list
            add(!parse_lnk_head(b.data(), b.size(), h), "lnk/idlist-overrun", {});
        }
        {
            const std::string target = "C:\\dir\\target.txt";
            std::string b = with_linkinfo(head(2), target,
                                          0x2C + (uint32_t)target.size() + 1, 0x4C);
            const bool ok = parse_lnk_head(b.data(), b.size(), h) && h.ok &&
                            h.has_local && h.local == target;
            add(ok, "lnk/local-path", ok ? "" : h.local);
        }
        {
            const std::string target = "C:\\dir\\target.txt";
            std::string b = with_linkinfo(head(2), target, 0xFFFF, 0x4C);   // size overruns
            add(!parse_lnk_head(b.data(), b.size(), h), "lnk/linkinfo-overrun", {});
        }
        {
            // Both target forms in one file: IDList first, LinkInfo after it.
            const std::string target = "C:\\dir\\both.txt";
            std::string b = with_linkinfo(put_idlist(head(3), 18, 8, 2), target,
                                          0x2C + (uint32_t)target.size() + 1,
                                          0x4C + 2 + 18);
            const bool ok = parse_lnk_head(b.data(), b.size(), h) && h.ok &&
                            h.has_local && h.local == target;
            add(ok, "lnk/idlist-and-linkinfo", ok ? "" : h.local);
        }
    }

    // --------------------------------------------- content search (real I/O)
    // The only selftest cases that touch the disk: `content` reads the head
    // of a real file, so the in-memory tree alone cannot exercise it. A
    // fresh directory under the user's temp path holds the fixtures (~1.5 MB)
    // and is deleted again; every fixture carries a distinct needle so each
    // query isolates one file.
    {
        wchar_t tempBase[MAX_PATH + 1] = {0};
        std::wstring dir;
        bool disk_ok = GetTempPathW(MAX_PATH, tempBase) > 0;
        if (disk_ok) {
            const std::wstring base = std::wstring(tempBase) + L"volundex_qselftest_" +
                                      std::to_wstring(GetCurrentProcessId());
            for (int k = 0; k < 16 && dir.empty(); ++k) {
                const std::wstring cand =
                    k == 0 ? base : base + L"_" + std::to_wstring(k);
                if (CreateDirectoryW(cand.c_str(), nullptr)) dir = cand;
            }
            disk_ok = !dir.empty();
        }
        if (!disk_ok) {
            add(false, "query/content-disk-setup", "could not create a temp directory");
        } else {
            const std::string needleA = "volundex-marker";
            const std::string needleBin = "binary-hidden";
            const std::string needleEdge = "edge-needle";
            const std::string needleBud = "budget-needle";
            auto put = [&](const std::wstring& name, const std::string& bytes) {
                const std::wstring full = dir + VOLUNDEX_LSEP + name;
                HANDLE h = CreateFileW(full.c_str(), GENERIC_WRITE, 0, nullptr,
                                       CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
                if (h == INVALID_HANDLE_VALUE) return false;
                DWORD wrote = 0;
                const bool ok = WriteFile(h, bytes.data(), (DWORD)bytes.size(),
                                          &wrote, nullptr) && wrote == bytes.size();
                CloseHandle(h);
                return ok;
            };
            const std::string filler(65536, 'x');
            std::vector<std::pair<std::wstring, std::string>> fixtures;
            fixtures.emplace_back(L"hit.txt", "report body " + needleA + " end\n");
            fixtures.emplace_back(L"miss.txt", "nothing relevant lives here\n");
            {   // binary: a NUL inside the first 1 KiB, needle only beyond it
                std::string b(2000, 'A');
                b[512] = '\0';
                b += needleBin;
                fixtures.emplace_back(L"bin.dat", b);
            }
            // Window boundary: the needle ends exactly at byte 65536 (hit)
            // or begins at byte 65537, one past the window (miss).
            fixtures.emplace_back(L"edge_in.bin",
                                  filler.substr(0, 65536 - needleEdge.size()) + needleEdge);
            fixtures.emplace_back(L"edge_out.bin", filler + needleEdge);
            // .lnk fixtures for the shortcut property: five shell links
            // covering the header classifier's verdicts - a live local
            // target, a dead one, a broken header, no target at all, and an
            // IDList-only link (structurally intact).
            {
                auto put32at = [](std::string& s, size_t off, uint32_t v) {
                    std::memcpy(&s[off], &v, 4);
                };
                auto lnk_head = [](uint32_t flags) {
                    std::string b(0x4C, '\0');
                    b[0] = '\x4C';
                    static const unsigned char clsid[16] = {0x01, 0x14, 0x02, 0x00,
                                                            0x00, 0x00, 0x00, 0x00,
                                                            0xC0, 0x00, 0x00, 0x00,
                                                            0x00, 0x00, 0x00, 0x46};
                    std::memcpy(&b[4], clsid, 16);
                    std::memcpy(&b[0x14], &flags, 4);
                    return b;
                };
                auto with_local = [&](const std::string& path) {
                    std::string b = lnk_head(2);   // HasLinkInfo
                    // LinkInfo follows the header: size the buffer first, so
                    // every put32at below and the path land inside.
                    const uint32_t lisize = 0x2C + (uint32_t)path.size() + 1;
                    b.resize(0x4C + 0x2C + (size_t)path.size() + 1, '\0');
                    put32at(b, 0x4C + 0x00, lisize);
                    put32at(b, 0x4C + 0x04, 0x1C);
                    put32at(b, 0x4C + 0x08, 0x1);          // VolumeIDAndLocalBasePath
                    put32at(b, 0x4C + 0x0C, 0x1C);         // VolumeIDOffset
                    put32at(b, 0x4C + 0x10, 0x2C);         // LocalBasePathOffset
                    put32at(b, 0x4C + 0x14, 0);
                    put32at(b, 0x4C + 0x18, lisize);       // CommonPathSuffixOffset
                    put32at(b, 0x4C + 0x1C, 0x10);         // volume id, empty label
                    put32at(b, 0x4C + 0x20, 3);
                    put32at(b, 0x4C + 0x24, 0);
                    put32at(b, 0x4C + 0x28, 0x10);
                    std::memcpy(&b[0x4C + 0x2C], path.c_str(), path.size());
                    return b;
                };
                auto with_idlist = [&lnk_head]() {
                    std::string b = lnk_head(1);   // HasLinkTargetIDList only
                    const uint16_t idsize = 18;    // two 8-byte items + terminator
                    b.append((const char*)&idsize, 2);
                    for (int k = 0; k < 2; ++k) {
                        const uint16_t ilen = 8;
                        b.append((const char*)&ilen, 2);
                        b.append(6, 'i');
                    }
                    const uint16_t term = 0;
                    b.append((const char*)&term, 2);
                    return b;
                };
                fixtures.emplace_back(L"good.lnk",
                                      with_local(wide_to_utf8(dir + VOLUNDEX_LSEP L"hit.txt")));
                fixtures.emplace_back(L"dead.lnk",
                                      with_local("C:\\no\\such\\volundex-target.txt"));
                {
                    std::string b = with_local("C:\\somewhere\\else.txt");
                    b[0] = '\x48';                 // HeaderSize no longer 0x4C
                    fixtures.emplace_back(L"broken.lnk", b);
                }
                fixtures.emplace_back(L"notarget.lnk", lnk_head(0));
                fixtures.emplace_back(L"idlist.lnk", with_idlist());
            }
            for (int k = 0; k < 20; ++k)   // budget sweep: needle at offset 0, 70 KiB each
                fixtures.emplace_back(L"b" + std::to_wstring(k) + L".bin",
                                      needleBud + std::string(71680 - needleBud.size(), 'y'));

            Tree ct;
            bool wrote_all = true;
            ct.names.assign(dir.c_str(), (unsigned)dir.size());
            ct.nodes[0].name_len = (unsigned)dir.size();
            // Files sit directly under the scan root: the DFS joins the root
            // name (no trailing separator) with '\', so a node path equals
            // the real on-disk path.
            for (const auto& fx : fixtures) {
                if (!put(fx.first, fx.second)) { wrote_all = false; break; }
                const uint32_t id = ct.add_node(0, fx.first.c_str(),
                                                (unsigned)fx.first.size(), 0);
                ct.nodes[id].size = fx.second.size();
            }
            ct.aggregate();

            if (!wrote_all) {
                add(false, "query/content-disk-setup", "a fixture file could not be written");
            } else {
                auto chits_of = [&](const std::string& q) -> int {
                    QueryError e;
                    auto parsed = Query::compile(q, e);
                    if (!parsed) return -1;
                    std::vector<FindHit> hits;
                    bool tr = false;
                    if (!find_by_query(ct, *parsed, 100, hits, tr)) return -1;
                    return (int)hits.size();
                };
                // hit: the needle inside the 64 KiB window of a text file
                add(chits_of("content:contains:volundex-marker") == 1,
                    "query/content-hit", {});
                // miss: text files with no such bytes
                add(chits_of("content:contains:zzz-no-such-needle") == 0,
                    "query/content-miss", {});
                // contains is byte-exact; ~ folds ASCII case
                add(chits_of("content:contains:VOLUNDEX-MARKER") == 0,
                    "query/content-case-sensitive", {});
                add(chits_of("content~VOLUNDEX-MARKER") == 1,
                    "query/content-icase", {});
                // binary skip: the needle IS in the window but behind a NUL
                add(chits_of("content:contains:binary-hidden") == 0,
                    "query/content-binary-skip", {});
                // 64 KiB window boundary: one query covers both edges
                add(chits_of("content:contains:edge-needle") == 1,
                    "query/content-window-boundary", {});

                // shortcut: the .lnk fixtures above cover every verdict of
                // the header classifier end to end. Only .lnk nodes ever
                // match, so the plain-text fixtures stay out of the counts.
                add(chits_of("shortcut:=invalid") == 3,      // dead, broken, notarget
                    "query/shortcut-invalid", {});
                add(chits_of("shortcut:=valid") == 2,        // good, idlist
                    "query/shortcut-valid", {});
                add(chits_of("shortcut:!=valid") == 3, "query/shortcut-neq", {});
                add(chits_of("shortcut:=invalid name:contains:dead") == 1,
                    "query/shortcut-and-name", {});

                // Budget exhaustion: 20 x 64 KiB windows against a 1 MiB
                // budget. The sweep must stop reading (never exceed the
                // declared budget), finish, and latch the exhausted state -
                // a clean stop, not a hang.
                const char* saved_raw = std::getenv("VOLUNDEX_CONTENT_BUDGET_MB");
                const std::string saved = saved_raw ? saved_raw : "";
                _putenv("VOLUNDEX_CONTENT_BUDGET_MB=1");
                const int budget_hits = chits_of("content:contains:budget-needle");
                bool cexh = false;
                uint64_t cbytes = 0, cfiles = 0;
                query_content_budget_state(cexh, cbytes, cfiles);
                _putenv(saved.empty() ? "VOLUNDEX_CONTENT_BUDGET_MB="
                                      : ("VOLUNDEX_CONTENT_BUDGET_MB=" + saved).c_str());
                {
                    const std::string detail =
                        "hits=" + std::to_string(budget_hits) +
                        " bytes=" + std::to_string(cbytes) +
                        " files=" + std::to_string(cfiles) +
                        " exhausted=" + (cexh ? "1" : "0");
                    add(budget_hits >= 16 && budget_hits <= 17 &&
                        cexh && cfiles >= 16 && cfiles <= 17 &&
                        cbytes >= 15ull * 65536 && cbytes <= (1ull << 20),
                        "query/content-budget-exhausted", detail);
                }
                // The latch is per sweep: the next sweep must read again.
                add(chits_of("content:contains:volundex-marker") == 1,
                    "query/content-budget-resets", {});

                // content only takes contains/~; subject explains itself.
                QueryError e1;
                const bool c1 = Query::compile("content:=volundex", e1) == nullptr &&
                                e1.message.find("takes contains") != std::string::npos;
                add(c1, "query/err-content-eq", e1.message);
                QueryError e2;
                const bool c2 = Query::compile("subject:=x", e2) == nullptr &&
                                e2.message.find("unsupported here") != std::string::npos;
                add(c2, "query/err-subject-unsupported", e2.message);
            }
            // Best-effort cleanup: leftover temp files are untidy, not a
            // test failure.
            for (const auto& fx : fixtures)
                DeleteFileW((dir + VOLUNDEX_LSEP + fx.first).c_str());
            RemoveDirectoryW(dir.c_str());
        }
    }

#ifndef _WIN32
    // Windows runs this suite directly in cli_selftest.cpp.
    if (!dupfolders_selftest(report)) all = false;
#endif

    return all;
}

} // namespace volundex
