// Volundex - standalone harness for src/vss.cpp
// SPDX-License-Identifier: Apache-2.0
//
// Not part of the shipped binary (EXCLUDE_FROM_ALL in CMakeLists.txt). Modes:
//
//   vss_harness selftest          run vss_selftest(), print the report
//   vss_harness list [VOLUME]     vss_list(), print the shadow copies
//   vss_harness map PATH ID       map a live path onto shadow id ID (prefix ok)
//                                 and print the device path the walker would scan
//
// `list` and `map` are the seams a future `--shadow` flag in main.cpp calls:
//   1. vss_list(volume, shadows, err)
//   2. pick a ShadowCopy (newest is shadows.back())
//   3. vss_map_to_shadow(path, shadow, mapped, err)
//   4. run the scan on `mapped` - the existing walker opens the \\?\GLOBALROOT
//      device path unchanged.
// Refusals print to stderr with a nonzero exit code.
#include "common.h"
#include "vss.h"
#include <cstdio>
#include <string>

using namespace volundex;

int main(int argc, char** argv) {
    const std::string mode = argc >= 2 ? argv[1] : "";
    if (mode == "selftest") {
        std::string rep;
        const bool ok = vss_selftest(rep);
        fputs(rep.c_str(), stdout);
        printf("%s\n", ok ? "ALL VSS TESTS PASSED" : "VSS FAILURES PRESENT");
        return ok ? 0 : 1;
    }
    if (mode == "list") {
        const std::string volume = argc >= 3 ? argv[2] : "";
        std::vector<ShadowCopy> shadows;
        std::string err;
        if (!vss_list(volume, shadows, err)) {
            fprintf(stderr, "vss_list refused: %s\n", err.c_str());
            return 2;
        }
        printf("%zu shadow copy(ies)%s\n", shadows.size(),
               volume.empty() ? "" : (" for " + volume).c_str());
        for (const ShadowCopy& s : shadows) {
            printf("%s  %s  %s  origin=%s letter=%s\n", s.creation.c_str(),
                   s.id.c_str(), s.device.c_str(), s.origin_volume.c_str(),
                   s.origin_letter.c_str());
        }
        return 0;
    }
    if (mode == "map" && argc >= 4) {
        std::vector<ShadowCopy> shadows;
        std::string err;
        if (!vss_list("", shadows, err)) {
            fprintf(stderr, "vss_list refused: %s\n", err.c_str());
            return 2;
        }
        const std::string want = argv[3];
        const ShadowCopy* picked = nullptr;
        for (const ShadowCopy& s : shadows)
            if (s.id.compare(1, want.size(), want) == 0 ||
                s.id.find(want) != std::string::npos)
                picked = &s;
        if (!picked) {
            fprintf(stderr, "no shadow copy matches id %s\n", want.c_str());
            return 2;
        }
        std::wstring mapped;
        if (!vss_map_to_shadow(argv[2], *picked, mapped, err)) {
            fprintf(stderr, "vss_map_to_shadow refused: %s\n", err.c_str());
            return 2;
        }
        printf("%s\n", wide_to_utf8(mapped).c_str());
        return 0;
    }
    fprintf(stderr, "usage: vss_harness selftest | list [VOLUME] | map PATH SHADOW-ID\n");
    return 2;
}
