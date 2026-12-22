// Volundex - keep throughput and elapsed time from the same observation.
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "common.h"

namespace volundex::cli {

struct BenchSample {
    int index;
    double seconds;
    uint64_t files, folders, bytes, unreadable, depth_stops;

    double files_per_second() const { return seconds > 0 ? files / seconds : 0; }
    double mib_per_second() const { return seconds > 0 ? bytes / seconds / 1048576.0 : 0; }
};

struct BenchSeries {
    BenchSample first{}, best{};
    bool counts_changed = false;
    bool partial = false;

    void add(const BenchSample& s) {
        if (!first.index) first = s;
        if (!best.index || s.seconds < best.seconds) best = s;
        if (first.files != s.files || first.folders != s.folders || first.bytes != s.bytes) counts_changed = true;
        if (s.unreadable || s.depth_stops) partial = true;
    }
};

} // namespace volundex::cli
