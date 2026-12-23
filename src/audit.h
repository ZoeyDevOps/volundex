// Volundex - leveled diagnostic log and API audit trail
// SPDX-License-Identifier: Apache-2.0
//
// audit.h - two observability primitives that share one file so the
// `log-level` setting has a real consumer and every mutating API action leaves
// a machine-readable record:
//
//   Leveled log (stderr):  quiet | error | warn | info | debug
//     log_set_level(LogLevel::Warn) is the process default. Lines are
//     `YYYY-MM-DDTHH:MM:SSZ [level] message` on stderr. quiet prints nothing
//     on this stream; warnings/errors that the CLI prints for the user are not
//     part of the stream and are never suppressed.
//
//   Audit log (JSON Lines): %LOCALAPPDATA%\Volundex\audit.log
//     One line per audited event with the stable keys:
//       ts, action, method, path, status, remote, bytes, token ("redacted"),
//       and an optional detail.
//     The token value is never written: every field is passed through
//     audit_redact() (raw token, token=... parameters, Bearer credentials)
//     and the emitted line is redacted again before it reaches disk.
//     Rotation is size-capped: at 8 MiB audit.log -> audit.log.1 -> audit.log.2
//     (the oldest generation is dropped; at most three files exist).
//     VOLUNDEX_AUDIT_LOG overrides the path (tests / redirecting writes).
//     A failure to open or write the audit log never fails the request: the
//     first failure is reported once on stderr and later ones are silent.
//
//   tier/level building block for audit_emit(): when eventlog is enabled the
//   same event is also written to the Windows Application log as source
//   "Volundex", Event ID 1002 (task = API audit / serve event).
#pragma once
#include <cstddef>
#include <cstdint>
#include <string>

namespace volundex {

// ---------------------------------------------------------------- log levels
enum class LogLevel { Quiet = 0, Error = 1, Warn = 2, Info = 3, Debug = 4 };

// Case-insensitive; accepts quiet, error, warn, warning, info, debug.
// A blank string is refused here (callers treat "" as the default, warn).
bool log_level_from_string(const std::string& s, LogLevel& out, std::string& err);

// "quiet" | "error" | "warn" | "info" | "debug"
const char* log_level_name(LogLevel level);

void log_set_level(LogLevel level);
LogLevel log_get_level();
bool log_enabled(LogLevel level);

// Pure formatter: "YYYY-MM-DDTHH:MM:SSZ [level] message" (one line).
std::string log_format_line(LogLevel level, int64_t unix_secs, const std::string& msg);

// Writes one line to stderr when level <= current level. Thread-safe.
void log_write(LogLevel level, const std::string& msg);
void log_error(const std::string& msg);
void log_warn(const std::string& msg);
void log_info(const std::string& msg);
void log_debug(const std::string& msg);

// ----------------------------------------------------------------- audit log
struct AuditEvent {
    int64_t ts = 0;              // unix seconds; 0 = now
    std::string action;          // scan.start, snapshot.write, scan.delete, auth.failure,
                                 // request.rejected, bind.refused, bind.failed, bind.listen,
                                 // settings.change, admin.on, admin.off,
                                 // delete.preview/begin/complete/failed/cancelled/refused
    std::string method;          // HTTP method, "SERVE" or "CLI"
    std::string path;            // request path (query stripped), bind address or file
    int status = 0;              // HTTP status for API events; exit code/0 for process events
    std::string remote;          // "ip:port" for HTTP; "local" for CLI; "-" otherwise
    uint64_t bytes = 0;          // response body bytes (0 for non-HTTP events)
    std::string detail;          // optional, bounded, sanitized
    std::string op;              // optional: SID of the account that did it
};

constexpr size_t kAuditMaxBytes = 8u * 1024u * 1024u;   // 8 MiB per file
constexpr int kAuditRotations = 2;                      // keep audit.log.1 and .2

// ISO-8601 UTC with a Z suffix, e.g. "2023-11-14T22:13:20Z".
std::string audit_utc_iso8601(int64_t unix_secs);

// Removes the supplied token (raw), token=<value> parameters and
// "Bearer <value>" credentials. Pure function; also applied to the final line.
std::string audit_redact(const std::string& s, const std::string& token);

// One JSON line (no trailing newline). All required keys always present:
// ts, action, method, path, status, remote, bytes, token.
std::string audit_format_line(const AuditEvent& e, const std::string& token);

// %LOCALAPPDATA%\Volundex\audit.log; VOLUNDEX_AUDIT_LOG overrides it.
std::string audit_log_path();

// Appends `line` to `path`, rotating at max_bytes (path.1, path.2). Returns
// false with err filled on an I/O failure; never throws. Pure I/O, no stderr.
bool audit_append_to_file(const std::string& path, const std::string& line,
                          size_t max_bytes, std::string& err);

// Formats and appends one event to audit_log_path() with the 8 MiB cap.
// Reports the first failure once on stderr; always returns without throwing.
bool audit_append(const AuditEvent& e, const std::string& token);

// audit_append() plus, when enabled, one Windows Application event (source
// Volundex, Event ID 1002). audit_set_eventlog() is process-wide and set by
// `serve`/`register_api` from the effective eventlog setting.
void audit_set_eventlog(bool on);
bool audit_eventlog_enabled();
bool audit_emit(const AuditEvent& e, const std::string& token);

// Selftest groups registered in `volundex selftest`.
bool audit_selftest(std::string& report);
bool loglevel_selftest(std::string& report);

} // namespace volundex
