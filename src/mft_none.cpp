// Volundex - stub NTFS engine for builds without the real reader (CI smoke
// builds and non-Windows compile checks). Enabled with -DVOLUNDEX_STUB_MFT=ON.
// SPDX-License-Identifier: Apache-2.0
#include "common.h"

namespace volundex {

bool scan_mft(const ScanOptions&, Tree&, ScanStats&, std::string& err,
              std::atomic<bool>*) {
    err = "this build was compiled without the MFT engine (VOLUNDEX_STUB_MFT=ON)";
    return false;
}

} // namespace volundex

// Same symbol the real mft.cpp exposes through src/ntfs.h.
namespace ntfs {
bool ntfs_self_test(std::string& report) {
    report += "SKIP ntfs parser (stub build)\n";
    return true;
}
} // namespace ntfs
