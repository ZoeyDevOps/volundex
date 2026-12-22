// Volundex - dev harness for the event log, the settings file and the doctor
// SPDX-License-Identifier: Apache-2.0
//
// Dev-only helper (EXCLUDE_FROM_ALL, so the default build is untouched):
//   cmake --build build-cli --target fleet_harness
//   fleet_harness selftest            eventlog_selftest() + runsettings_selftest()
//   fleet_harness doctor              diagnostics_collect() on this machine
//   fleet_harness eventlog-live MSG   write one real Application-log entry
//   fleet_harness register-source     attempt the HKLM registration (needs admin)
//   fleet_harness settings-parse FILE parse a settings file, print its fields
#include "eventlog.h"
#include "runsettings.h"

#include <cstdio>

int main(int argc, char** argv) {
    using namespace volundex;
    const std::string mode = argc > 1 ? argv[1] : "";
    const std::string rest = argc > 2 ? argv[2] : "";

    if (mode == "selftest") {
        std::string a, b;
        const bool ok1 = eventlog_selftest(a);
        const bool ok2 = runsettings_selftest(b);
        printf("%s%s", a.c_str(), b.c_str());
        printf(ok1 && ok2 ? "ALL TESTS PASSED\n" : "FAILURES PRESENT\n");
        return ok1 && ok2 ? 0 : 1;
    }

    if (mode == "doctor") {
        const Diagnostics d = diagnostics_collect();
        printf("%s\n", diagnostics_json(d).c_str());
        printf("  elevated        %s\n", d.elevated ? "yes (MFT engine and VSS possible)" : "no (walker only)");
        printf("  vss service     %s\n", d.vss_state.c_str());
        printf("  data dir        %s (writable: %s)\n", d.data_dir.c_str(),
               d.data_dir_writable ? "yes" : "no");
        printf("  history         %s (%llu bytes)\n", d.history_present ? "present" : "absent",
               (unsigned long long)d.history_bytes);
        printf("  event source    '%s' %s\n", d.event_source.c_str(),
               d.event_source_registered ? "registered" : "not registered, run `volundex --register-source` as administrator");
        return 0;
    }

    if (mode == "eventlog-live") {
        const std::string msg = rest.empty() ? "Volundex harness test entry" : rest;
        const bool reg = eventlog_source_registered("Volundex");
        if (!eventlog_open("Volundex")) {
            fprintf(stderr, "open failed: %s\n", eventlog_last_error().c_str());
            return 1;
        }
        const bool wrote = eventlog_write(EventLevel::Error, kEventScanFailed, msg);
        eventlog_close();
        if (!wrote) {
            fprintf(stderr, "write failed: %s\n", eventlog_last_error().c_str());
            return 1;
        }
        printf("wrote one error entry (code 42) to the Application log; source 'Volundex' registered=%s\n",
               reg ? "yes" : "no");
        printf("entry text: %s\n", eventlog_compose_message(reg, "Volundex", msg).c_str());
        return 0;
    }

    if (mode == "register-source") {
        std::string err;
        const bool ok = eventlog_register_source("Volundex", err);
        if (ok) printf("source 'Volundex' registered\n");
        else    printf("refused: %s\n", err.c_str());
        return ok ? 0 : 1;
    }

    if (mode == "settings-parse") {
        if (rest.empty()) {
            fprintf(stderr, "usage: fleet_harness settings-parse FILE\n");
            return 2;
        }
        RunSettings s;
        std::string err;
        if (!runsettings_parse_file(rest, s, err)) {
            fprintf(stderr, "invalid: %s\n", err.c_str());
            return 2;
        }
        printf("valid\n");
        printf("  targets           %zu\n", s.profile.targets.size());
        printf("  engine            %s\n", s.profile.engine.empty() ? "auto" : s.profile.engine.c_str());
        printf("  threads           %lld\n", s.profile.threads);
        printf("  export            format '%s' out '%s'\n", s.profile.exp.format.c_str(),
               s.profile.exp.out.c_str());
        printf("  schedule-minutes  %lld\n", s.schedule_minutes);
        printf("  log-level         %s\n", s.log_level.c_str());
        printf("  eventlog          %s\n", s.eventlog ? "yes" : "no");
        return 0;
    }

    fprintf(stderr,
            "usage: fleet_harness selftest | doctor | eventlog-live [MSG] | "
            "register-source | settings-parse FILE\n");
    return 2;
}
