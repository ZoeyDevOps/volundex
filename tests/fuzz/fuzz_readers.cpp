// Volundex - fuzz test: damaged and hostile input for every reader
// SPDX-License-Identifier: Apache-2.0
//
// Built only with -DVOLUNDEX_FUZZ=ON (Clang, libFuzzer, AddressSanitizer and
// UndefinedBehaviorSanitizer). tools/fuzz.py makes the starting files and runs
// every target. One program, one reader at a time:
//
//   VOLUNDEX_FUZZ_TARGET=zip fuzz_readers corpus/zip
//
// A reader passes when it answers any input with a result or an error message.
// A crash, a read outside a buffer, undefined behaviour, a hang or more memory
// than the limit stops the run and saves the input.
#include "common.h"
#include "content.h"
#include "http.h"
#include "jsonread.h"
#include "metadata.h"
#include "profile.h"
#include "query.h"
#include "report.h"
#include "runsettings.h"
#include "snapshot.h"
#include "targets.h"
#include "xmlio.h"
#include "zip.h"
#include "ziptree.h"
#include "pattern.h"
#include "usn.h"
#if defined(_WIN32)
#include "vhd.h"
#endif

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

using namespace volundex;

namespace {

std::string g_scratch;    // one file per process, written again for every input

void write_scratch(const uint8_t* p, size_t n) {
    std::FILE* f = std::fopen(g_scratch.c_str(), "wb");
    if (!f) std::abort();
    if (n && std::fwrite(p, 1, n, f) != n) std::abort();
    std::fclose(f);
}

// What the program does with every tree it has read: walk it, name it, add it up.
void use_tree(const Tree& t) {
    if (t.nodes.empty()) return;
    uint64_t sum = 0;
    const uint32_t n = t.node_count() < 2000 ? t.node_count() : 2000;
    for (uint32_t i = 0; i < n; ++i) sum += t.path_of(i).size() + t.nodes[i].size;
    sum += largest_files(t, 20).size() + by_extension(t, 20).size() + by_age(t).size();
    if (t.node_count() <= 200) {    // the reports: dates, names and numbers as text
        ReportOptions o;
        std::string err;
        report_set_columns("path,name,size,alloc,files,dirs,mtime,ctime,atime,level,attrs", o, err);
        const ReportMeta m;
        sum += report_csv(t, m, o).size() + report_json(t, m, o).size() + report_html(t, m, o).size() +
               report_xml(t, m, o).size();
    }
    volatile uint64_t keep = sum;
    (void)keep;
}

void put32le(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(v >> (8 * i));
}

// ------------------------------------------------------------------- readers
void f_snapshot(const uint8_t* p, size_t n) {
    std::vector<uint8_t> b(p, p + n);
    // The last four bytes are the CRC-32 of the rest. A wrong one ends the read
    // at once, so it is corrected here; every eighth input keeps its own.
    if (n > 8 && p[n - 1] % 8 != 0) put32le(b.data() + n - 4, snapshot_crc32(b.data(), n - 4));
    write_scratch(b.data(), n);
    Tree t;
    std::string err;
    UsnCheckpoint cp;
    SnapshotProvenance pv;
    if (snapshot_load(g_scratch, t, err, &cp, &pv)) {
        use_tree(t);
        snapshot_diff(t, t, 50);
    } else if (err.empty()) {
        std::abort();    // a refusal must say why
    }
}

void f_zip(const uint8_t* p, size_t n) {
    write_scratch(p, n);
    std::string err;
    ZipArchive ar;
    if (zip_open(g_scratch, ar, err)) {
        size_t k = 0;
        for (const ZipEntry& e : ar.entries) {
            if (++k > 16) break;
            std::string bytes, rerr;
            zip_read_entry(g_scratch, e, bytes, rerr, 1u << 20);
        }
    }
    Tree t;
    if (build_tree_from_zip(std::filesystem::path(g_scratch).wstring(), t, err, 100000)) use_tree(t);
}

void f_inflate(const uint8_t* p, size_t n) {
    std::string out, err;
    zip_inflate_raw(p, n, out, 1u << 20, err);
    if (out.size() > (1u << 20)) std::abort();
}

void f_metadata(const uint8_t* p, size_t n) {
    static const char* const kNames[] = {"a.docx", "a.xlsx", "a.pdf", "a.jpg", "a.mp3",
                                         "a.odt", "a.png", "a.tif", "a.pptx"};
    if (!n) return;
    meta_from_buffer(kNames[p[0] % (sizeof kNames / sizeof *kNames)],
                     std::string((const char*)p + 1, n - 1));
}

void f_content(const uint8_t* p, size_t n) {
    static const char* const kNames[] = {"a.txt", "a.docx", "a.pdf", "a.html", "a.rtf", "a.eml"};
    if (!n) return;
    ContentOptions o;
    o.query = "invoice";
    ContentSearch s;
    std::string err;
    if (!s.init(o, err)) std::abort();
    s.scan_buffer(kNames[p[0] % (sizeof kNames / sizeof *kNames)], n - 1, 0,
                  std::string((const char*)p + 1, n - 1), false);
}

void f_xml(const uint8_t* p, size_t n) {
    Tree t;
    std::string err;
    XmlMeta m;
    if (xml_read(std::string((const char*)p, n), t, err, &m)) use_tree(t);
}

// The files that people and administrators write by hand.
void f_config(const uint8_t* p, size_t n) {
    const std::string s((const char*)p, n);
    std::string err;
    { JsonValue v; JsonReader r(s); r.run(v); }
    { RunSettings v; runsettings_parse(s, v, err); }
    { PolicySettings v; policy_parse(s, v, err); }
    { ScanProfile v; if (profile_parse(s, v, err)) profile_check(v, err); }
    { SchedulePlan v; if (schedule_plan_parse(s, v, err)) schedule_plan_check(v, err); }
    targets_parse_list(s);
}

void f_query(const uint8_t* p, size_t n) {
    static const Tree t = [] {
        Tree x;
        x.root = x.add_node(0, L"C:\\", 3, NF_DIR);
        const uint32_t d = x.add_node(x.root, L"Users", 5, NF_DIR);
        for (const wchar_t* f : {L"a.txt", L"photo 2024.jpg", L"\u00e9t\u00e9.docx", L"movie.mkv"}) {
            const uint32_t id = x.add_node(d, f, std::wcslen(f), 0);
            x.nodes[id].size = 1000u * id;
            x.nodes[id].alloc = 4096;
        }
        x.aggregate();
        return x;
    }();
    QueryError e;
    auto q = Query::compile(std::string((const char*)p, n), e);
    if (!q) return;
    std::vector<FindHit> hits;
    bool cut = false;
    find_by_query(t, *q, 10, hits, cut);
}

void f_http(const uint8_t* p, size_t n) {
    const std::string s((const char*)p, n);
    const size_t cut = s.find("\r\n\r\n");
    Request r = HttpServer::parse(s.substr(0, cut),
                                  cut == std::string::npos ? std::string() : s.substr(cut + 4));
    r.qi("limit", 5);
    volatile size_t keep = r.path.size() + r.query.size() + r.headers.size();
    (void)keep;
}

void f_usn(const uint8_t* p, size_t n) {
    std::vector<UsnRecord> out;
    UsnReadStatsLite st;
    std::string err;
    // A copy of exactly n bytes, so that one byte too far is caught.
    std::vector<uint8_t> b(p, p + n);
    usn_decode_buffer(b.data(), b.size(), out, st, err);
}

// A regular expression, a line end, and the text to search.
void f_pattern(const uint8_t* p, size_t n) {
    const std::string s((const char*)p, n);
    const size_t cut = std::min(s.find('\n'), s.size());
    const std::string text = cut < s.size() ? s.substr(cut + 1) : std::string();
    Pattern re;
    std::string err;
    if (!re.compile(s.substr(0, cut), err)) {
        if (err.empty()) std::abort();     // a refusal must say why
        return;
    }
    size_t from = 0, b = 0, e = 0;
    while (re.search(text.data(), text.size(), from, b, e)) {
        if (b < from || e < b || e > text.size()) std::abort();
        from = e > b ? e : e + 1;
        if (from > text.size()) break;
    }
}

#if defined(_WIN32)

// Disk images are megabytes, mostly zeros. The input is therefore a list of
// changes to a good image: which image, then (place, length, bytes) again and
// again. Places count only the parts of the image that are not empty.
struct Image {
    std::string path;
    std::vector<uint8_t> data;
    std::vector<uint32_t> used;    // offsets of the 512-byte blocks with data
};
std::vector<Image> g_images;

uint32_t crc32c(const uint8_t* p, size_t n) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; ++i) {
        c ^= p[i];
        for (int k = 0; k < 8; ++k) c = (c >> 1) ^ (0x82F63B78u & (0u - (c & 1)));
    }
    return ~c;
}

// Makes the checksums right again, so that the code behind them is reached.
void fix_checksums(std::vector<uint8_t>& d) {
    auto vhd = [&](size_t at, size_t len, size_t field) {
        if (at + len > d.size()) return;
        uint32_t s = 0;
        for (size_t i = 0; i < len; ++i) if (i < field || i >= field + 4) s += d[at + i];
        s = ~s;
        for (int i = 0; i < 4; ++i) d[at + field + i] = (uint8_t)(s >> (24 - 8 * i));
    };
    auto vhdx = [&](size_t at, size_t len) {
        if (at + len > d.size()) return;
        put32le(&d[at + 4], 0);
        put32le(&d[at + 4], crc32c(&d[at], len));
    };
    if (d.size() >= 512 && std::memcmp(&d[d.size() - 512], "conectix", 8) == 0) {
        vhd(d.size() - 512, 512, 0x40);
        if (std::memcmp(&d[0], "conectix", 8) == 0) { vhd(0, 512, 0x40); vhd(512, 1024, 0x24); }
    }
    if (d.size() > 0x50000 && std::memcmp(&d[0], "vhdxfile", 8) == 0) {
        vhdx(0x10000, 4096);
        vhdx(0x20000, 4096);
        vhdx(0x30000, 65536);
        vhdx(0x40000, 65536);
    }
}

void f_image(const uint8_t* p, size_t n) {
    if (n < 2 || g_images.empty()) return;
    const Image& im = g_images[p[0] % g_images.size()];
    std::vector<uint8_t> d = im.data;
    const bool honest = p[1] % 8 != 0;
    size_t i = 2;
    while (i + 5 <= n) {
        const uint32_t where = p[i] | (uint32_t)p[i + 1] << 8 | (uint32_t)p[i + 2] << 16;
        const size_t len = 1u + p[i + 3] % 16u;
        const size_t at = im.used[(where >> 9) % im.used.size()] + (where & 511u);
        i += 4;
        for (size_t k = 0; k < len && i < n; ++k, ++i)
            if (at + k < d.size()) d[at + k] = p[i];
    }
    if (honest) fix_checksums(d);
    write_scratch(d.data(), d.size());
    ScanOptions o;
    o.path = std::filesystem::path(g_scratch).wstring();
    o.engine = "vhd";
    o.threads = 1;
    Tree t;
    ScanStats st;
    std::string err;
    if (scan_mft(o, t, st, err, nullptr)) use_tree(t);
}

void load_images() {
    const char* dir = std::getenv("VOLUNDEX_FUZZ_IMAGES");
    if (!dir) return;
    for (const auto& e : std::filesystem::directory_iterator(dir)) {
        std::ifstream f(e.path(), std::ios::binary);
        Image im;
        im.path = e.path().string();
        im.data.assign(std::istreambuf_iterator<char>(f), {});
        for (size_t at = 0; at + 512 <= im.data.size(); at += 512)
            for (size_t k = 0; k < 512; ++k)
                if (im.data[at + k]) { im.used.push_back((uint32_t)at); break; }
        if (!im.used.empty()) g_images.push_back(std::move(im));
    }
}
#endif

struct Target { const char* name; void (*run)(const uint8_t*, size_t); };
const Target kTargets[] = {
    {"snapshot", f_snapshot}, {"zip", f_zip},       {"inflate", f_inflate},
    {"metadata", f_metadata}, {"content", f_content}, {"xml", f_xml},
    {"config", f_config},     {"query", f_query},   {"pattern", f_pattern},
    {"http", f_http},         {"usn", f_usn},
#if defined(_WIN32)
    {"image", f_image},
#endif
};
const Target* g_target = nullptr;

} // namespace

extern "C" int LLVMFuzzerInitialize(int*, char***) {
    const char* want = std::getenv("VOLUNDEX_FUZZ_TARGET");
    for (const Target& t : kTargets)
        if (want && std::strcmp(t.name, want) == 0) g_target = &t;
    if (!g_target) {
        std::fprintf(stderr, "Set VOLUNDEX_FUZZ_TARGET to one of:");
        for (const Target& t : kTargets) std::fprintf(stderr, " %s", t.name);
        std::fprintf(stderr, "\n");
        std::exit(2);
    }
    const char* dir = std::getenv("VOLUNDEX_FUZZ_SCRATCH");
    g_scratch = std::string(dir ? dir : ".") + "/input-" + want + ".bin";
#if defined(_WIN32)
    if (std::strcmp(want, "image") == 0) {
        g_scratch = std::string(dir ? dir : ".") + "/input-image.vhd";
        load_images();
        if (g_images.empty()) {
            std::fprintf(stderr, "Set VOLUNDEX_FUZZ_IMAGES to a folder with disk images\n");
            std::exit(2);
        }
    }
#endif
    return 0;
}

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    g_target->run(data, size);
    return 0;
}
