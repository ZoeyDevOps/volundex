// Volundex - Windows Event Log error reporting and fleet diagnostics
// SPDX-License-Identifier: Apache-2.0
//
// eventlog.h - the diagnostics channel a fleet actually watches. TreeSize Pro
// writes scan errors to the Windows Event Log so a scheduled, /NOGUI run still
// leaves a trace an administrator can collect centrally; Volundex does the same
// with the plain advapi32 API:
//
//   eventlog_open("Volundex");                    // once per process
//   eventlog_write(EventLevel::Error, kEventScanFailed, why);
//   eventlog_close();
//
// Entries land in the Application log. Levels map onto the native types:
// Error -> EVENTLOG_ERROR_TYPE, Warning -> EVENTLOG_WARNING_TYPE,
// Information -> EVENTLOG_INFORMATION_TYPE.
//
// The event source ("Volundex") must be registered under
//   HKLM\SYSTEM\CurrentControlSet\Services\EventLog\Application\Volundex
// for Event Viewer to show the message text instead of a placeholder. An
// unelevated process cannot create that key, so this module degrades
// deliberately rather than failing: the entry is still written to the
// Application log, with an appended notice telling the admin exactly how to
// fix the description (run `volundex --register-source` once, elevated; neither
// installer does it). `eventlog_source_registered()` and `eventlog_compose_message()`
// are pure, so the fallback text is pinned down in `volundex selftest` without
// touching the registry or the event log.
//
// The same file carries the fleet doctor's raw data: `diagnostics_collect()`
// answers, in one call, the questions a fleet admin asks when logging or
// snapshots do not work - am I elevated, can the VSS service start, can this
// profile still write its data directory, how big is the scan history, and is
// the event source registered. Read-only except for one throwaway probe file
// inside %LOCALAPPDATA%\Volundex, deleted again immediately.
#pragma once
#include <cstdint>
#include <string>

namespace volundex {

// Severity of one event-log entry. The names match the native types so the
// mapping stays a switch, not a magic-number table.
enum class EventLevel { Error, Warning, Information };

// Event ids. Each needs an entry in the message table in installer/volundex.rc.in,
// or Event Viewer cannot show its text; `volundex selftest` checks that.
constexpr unsigned kEventScanFailed = 1001;  // a scan failed
constexpr unsigned kEventAudit      = 1002;  // `volundex serve` audit trail

// ------------------------------------------------------------- registration
// True when the Application log already knows the source, i.e. the registry
// key ...\Services\EventLog\Application\<app_name> exists. Never writes.
bool eventlog_source_registered(const std::string& app_name);

// Registers the source so Event Viewer shows message text instead of a
// placeholder. Creates the key with EventMessageFile (this exe) and
// TypesSupported=7 (Error|Warning|Information). Needs an elevated shell for
// HKLM: unelevated it fails with the Windows error named, and says so.
bool eventlog_register_source(const std::string& app_name, std::string& err);

// --------------------------------------------------------------- write path
// Opens the write session for source app_name. Succeeds even when the source
// is not registered (Windows allows writing to Application unregistered); the
// registered state is remembered so entries can carry the fallback notice.
bool eventlog_open(const std::string& app_name);

// Writes one entry. Falls back to the "Volundex" source when open() was not
// called. Returns false only when the OS refused the write; the reason is in
// eventlog_last_error(). The entry text is eventlog_compose_message()'s.
bool eventlog_write(EventLevel level, unsigned code, const std::string& message);

// Closes the session; safe to call twice. After close() the next write
// re-opens the default source.
void eventlog_close();

// The Win32 reason the last open/write refused, "" when nothing failed.
std::string eventlog_last_error();

// ------------------------------------------------------------- pure helpers
// The text an entry carries: message unchanged when the source is registered,
// otherwise message plus the notice that names the fix
// ("... not registered, run `volundex --register-source` once as administrator").
std::string eventlog_compose_message(bool registered, const std::string& app_name,
                                     const std::string& message);

// "error" | "warning" | "info" | "information" -> level, case-insensitive;
// anything else is refused and err says what the file or flag may contain.
bool eventlog_level_from_string(const std::string& s, EventLevel& out, std::string& err);

// "error" / "warning" / "info" - for logs, JSON and the doctor printout.
std::string eventlog_level_name(EventLevel level);

// ------------------------------------------------------- fleet diagnostics
// One snapshot of the environment a fleet admin needs to see why logging or
// snapshots are not working. Every field is filled from the live machine; the
// strings are UTF-8 and ready for printing or JSON.
struct Diagnostics {
    bool elevated = false;              // MFT engine / VSS possible?
    bool vss_available = false;         // VSS service exists and may start (idle is fine)
    std::string vss_state;              // "running" / "stopped" / "not installed" / ...
    bool data_dir_writable = false;     // %LOCALAPPDATA%\Volundex accepts a write
    std::string data_dir;               // the directory that was probed, UTF-8
    bool history_present = false;       // history.tsv exists
    uint64_t history_bytes = 0;         // its size, 0 when absent
    bool event_source_registered = false;
    std::string event_source;           // the source name that was checked
};

Diagnostics diagnostics_collect();

// JSON object with every Diagnostics field, for `volundex doctor --json` and for
// fleet collection scripts. Never throws.
std::string diagnostics_json(const Diagnostics& d);

// Appends PASS/FAIL lines and returns true when all checks passed. The pure
// cases (fallback message, level mapping) always run; the machine-dependent
// cases assert consistency of the live fields and never write to the event
// log, so the suite stays runnable unelevated and does not spam the log.
bool eventlog_selftest(std::string& report);

} // namespace volundex
