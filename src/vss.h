// Volundex - Volume Shadow Copy (VSS) enumeration, mapping and creation
// SPDX-License-Identifier: Apache-2.0
//
// vss.h - public interface of the shadow-copy target.
//
// TreeSize can scan a point-in-time view of a volume. This module lists the
// shadow copies Windows already holds (via IVssBackupComponents::Query) and
// rewrites a live path onto a shadow device path
// (\\?\GLOBALROOT\Device\HarddiskVolumeShadowCopyN\...), which the existing
// walker can scan unchanged. Creation is an explicit, opt-in command
// (`volundex scan --vss-create`, never on any default path), needs administrator
// privileges and leaves the VSS writers out: a size scan wants a consistent
// file system, not a restorable application. The snapshot lives as long as the
// VssSnapshot that owns it, unless the caller asked for a persistent one.
// Enumeration and mapping remain read-only.
//
// Refusals are first-class: VSS service disabled, unelevated process, no shadow
// for the given volume, and a shadow that vanished between listing and use all
// produce a named message with the Windows error code - never a crash and
// never a silent empty scan. An idle VSS service is not a refusal: Windows
// starts it on demand.
#pragma once
#include <cstdint>
#include <string>
#include <vector>

namespace volundex {

// One shadow copy as Windows reports it. Strings are UTF-8 so formatting and
// JSON output never touch the VSS layer, and the shape can be pinned down in
// `volundex selftest`.
struct ShadowCopy {
    std::string id;              // shadow copy id, "{XXXXXXXX-...}" uppercase
    std::string set_id;          // shadow copy set id, same shape
    std::string creation;        // "YYYY-MM-DD HH:MM:SS" UTC
    int64_t     created_unix = 0;  // seconds since epoch
    std::string device;          // \\?\GLOBALROOT\Device\HarddiskVolumeShadowCopyN
    std::string origin_volume;   // \\.\C: or \\?\Volume{GUID}, as VSS reported it
    std::string origin_letter;   // "C:" where that volume is mounted, "" when nowhere
};

// ---------------------------------------------------------------- pure helpers
// Parses and normalises a shadow copy id: braces and case are accepted, the
// canonical uppercase braced form comes back. Refuses anything that is not a
// syntactically valid GUID with a message saying what is wrong.
bool vss_parse_shadow_id(const std::string& raw, std::string& guid, std::string& err);

// "C", "c:", "C:\\", "\\\\.\\C:" and "\\?\C:" all give "C:"; a volume that has
// no drive letter ("\\?\Volume{...}") gives "". Never empty-panics.
std::string vss_volume_letter(const std::string& volume);

// True when both names address the same volume. Compares drive letters when
// both sides have one, otherwise the normalised volume name (so a letter and
// its \\.\ form match, and two GUID paths match when the strings do).
bool vss_same_volume(const std::string& a, const std::string& b);

// FILETIME (100 ns units since 1601) -> seconds since epoch, floor division so
// pre-1970 timestamps stay correct.
int64_t vss_filetime_to_unix(int64_t filetime);

// Seconds since epoch -> "YYYY-MM-DD HH:MM:SS" in UTC, always 19 characters.
std::string vss_ft_to_iso(int64_t unix_seconds);

// Human explanation of a VSS/COM HRESULT, naming the code. E_ACCESSDENIED is
// called out because it is the common case: Windows refuses the VSS API to
// unelevated processes. Always non-empty, never throws.
std::string vss_hresult_text(long hr);

// The command an administrator can paste into cmd or PowerShell to delete a
// snapshot that --vss-keep left behind.
std::string vss_delete_command(const std::string& shadow_id);

// Pure rewrite of a live path under a shadow device path:
//   C:\Users\Anna + shadow of D: device ...HarddiskVolumeShadowCopy3
//   -> \\?\GLOBALROOT\Device\HarddiskVolumeShadowCopy3\Users\Anna
// The result carries the \\?\ prefix the walker's long_path() accepts as-is,
// so the existing walker scans it unchanged. Refuses (err set, false back) a
// path on a different volume, UNC/relative/device paths, an empty path and a
// shadow without a device path - never guesses.
bool vss_build_shadow_path(const std::string& path, const ShadowCopy& shadow,
                           std::wstring& out, std::string& err);

// True when the current process token is elevated. Only used to pick honest
// messages and to keep the self-test from ever attempting a privileged call.
bool vss_elevated();

// --------------------------------------------------------------- enumeration
// Lists the shadow copies VSS currently holds. `volume` accepts "C:", "C:\\",
// "\\\\.\\C:" and "" (all volumes). On success out holds one record per live
// shadow copy, oldest first; on failure out is empty and err names what VSS
// answered (service disabled, access denied, ...). No shadow copy for the
// requested volume is a refusal, not an empty success: a silent empty scan
// would look like an empty disk.
bool vss_list(const std::string& volume, std::vector<ShadowCopy>& out, std::string& err);

// Rewrites a live path onto `shadow` (vss_build_shadow_path) and then checks
// that the shadow device still exists. A device that vanished between listing
// and use is a refusal with a message that says to list again - scanning the
// mapped path anyway would either fail per-directory or scan nothing.
bool vss_map_to_shadow(const std::string& path, const ShadowCopy& shadow,
                       std::wstring& out, std::string& err);

// The real place of a local folder, with links resolved: a junction, a mounted
// folder or a substituted drive can lead to another volume, and a snapshot of
// the volume in the typed path would then not contain the folder at all.
// Refuses (err set) a network path and a volume without a drive letter.
bool vss_resolve_target(const std::string& path, std::string& resolved, std::string& err);

// Does the snapshot still exist? Windows deletes snapshots by itself when their
// storage area is full.
bool vss_alive(const ShadowCopy& shadow);

// ------------------------------------------------------- creation / deletion
// One snapshot made by vss_create(), and the VSS session that keeps it alive.
// Windows deletes an ordinary snapshot as soon as its session ends, so hold
// this object until the scan is done. Use it from one thread only.
class VssSnapshot {
public:
    VssSnapshot() = default;
    ~VssSnapshot();  // removes the snapshot unless keep() was called
    VssSnapshot(const VssSnapshot&) = delete;
    VssSnapshot& operator=(const VssSnapshot&) = delete;

    bool active() const { return comp_ != nullptr; }
    // Deletes the snapshot now and ends the session. False, with err set, only
    // when the snapshot is still there afterwards.
    bool remove(std::string& err);
    // Ends the session and leaves a persistent snapshot on the volume.
    void keep();

private:
    friend bool vss_create(const std::string& volume, bool persistent, VssSnapshot& session,
                           ShadowCopy& out, std::string& err);
    void release();
    void*       comp_ = nullptr;  // IVssBackupComponents
    bool        com_ = false;     // a CoInitializeEx of ours to undo
    std::string id_;              // "" until Windows has created the snapshot
    std::string device_;
};

// Creates a new VSS snapshot of the local volume that holds `volume` (accepts
// "C:", "C:\\", "\\\\.\\C:"). Needs an elevated process: unelevated, this
// refuses with a message containing "requires administrator privileges" before
// any COM call is made. On success out is filled like a listed record and
// `session` owns the snapshot; `persistent` makes one that session.keep() can
// leave behind. UNC/relative/device-only targets are refused: VSS snapshots
// one local volume.
bool vss_create(const std::string& volume, bool persistent, VssSnapshot& session,
                ShadowCopy& out, std::string& err);

// Deletes one VSS snapshot by id ("{...}" or bare GUID) via DeleteSnapshots.
// Needs an elevated process (same clear refusal unelevated). Returns false
// with err naming the stage/HRESULT when Windows reports it could not delete
// it; never claims success for a 0-deleted result.
bool vss_delete(const std::string& shadow_id, std::string& err);

// In-memory and live self-test. Pure cases (id parsing, time conversion, path
// rewriting, refusal messages) always run; the VSS API cases run whenever the
// service allows, and always print the exact HRESULT they saw. Runnable
// unelevated: it only exercises the non-elevated creation/deletion refusal
// (which must say "requires administrator privileges"), and skips the live
// creation success path by design - creating a real shadow copy is never a
// side effect of `volundex selftest`. Appends one PASS/FAIL line per case plus
// NOTE lines naming what needs elevation, and returns true only when every
// check passed.
bool vss_selftest(std::string& report);

} // namespace volundex
