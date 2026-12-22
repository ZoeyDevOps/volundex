// Volundex - standalone harness for src/xmlio.cpp
// SPDX-License-Identifier: Apache-2.0
//
// Not part of the shipped binary (EXCLUDE_FROM_ALL in CMakeLists.txt). Two
// modes, both print machine-readable single lines:
//
//   xmlio_harness selftest        run xmlio_selftest(), print the report
//   xmlio_harness read FILE.xml   xml_read() a file, print the tree totals
//
// The `read` mode is the interop harness: a real XML producer (e.g. Python's
// ElementTree) writes the file, this loads it through the production reader,
// and the caller compares the printed totals against the producer's own.
#include "common.h"
#include "xmlio.h"
#include <cstdio>
#include <string>

using namespace volundex;

static bool read_file(const std::string& path, std::string& data, std::string& err) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, utf8_to_wide(path).c_str(), L"rb") != 0 || !f) {
        err = "cannot open " + path;
        return false;
    }
    char buf[1 << 16];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) data.append(buf, n);
    const bool ok = ferror(f) == 0;
    fclose(f);
    if (!ok) err = "read error on " + path;
    return ok;
}

int main(int argc, char** argv) {
    const std::string mode = argc >= 2 ? argv[1] : "";
    if (mode == "selftest") {
        std::string rep;
        const bool ok = xmlio_selftest(rep);
        fputs(rep.c_str(), stdout);
        printf("%s\n", ok ? "ALL XMLIO TESTS PASSED" : "XMLIO FAILURES PRESENT");
        return ok ? 0 : 1;
    }
    if (mode == "read" && argc >= 3) {
        std::string data, err;
        if (!read_file(argv[2], data, err)) {
            fprintf(stderr, "error: %s\n", err.c_str());
            return 2;
        }
        Tree t;
        XmlMeta m;
        if (!xml_read(data, t, err, &m)) {
            fprintf(stderr, "error: %s\n", err.c_str());
            return 2;
        }
        const Node& r = t.nodes[t.root];
        printf("nodes=%u size=%llu alloc=%llu files=%llu dirs=%llu root=%s engine=%s scanned=%lld\n",
               (unsigned)t.node_count(),
               (unsigned long long)r.size, (unsigned long long)r.alloc,
               (unsigned long long)r.files, (unsigned long long)r.dirs,
               m.root.c_str(), m.engine.c_str(), (long long)m.scanned_unix);
        for (uint32_t i = 0; i < t.nodes.size(); ++i) {
            const Node& n = t.nodes[i];
            printf("node %u parent=%u dir=%d flags=%04x size=%llu mtime=%lld name=%s\n",
                   (unsigned)i, (unsigned)n.parent, (int)n.is_dir(), (unsigned)n.flags,
                   (unsigned long long)n.size, (long long)n.mtime,
                   t.utf8_name(i).c_str());
        }
        return 0;
    }
    fprintf(stderr, "usage: xmlio_harness selftest | read FILE.xml\n");
    return 2;
}
