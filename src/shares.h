// Volundex - local and remote SMB share enumeration (NetShareEnum)
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "common.h"
#include <cstdint>
#include <string>
#include <vector>

namespace volundex {

// One row of NetShareEnum level 2. Kept as plain UTF-8 strings so formatting
// and JSON output never touch the network layer, and so the shape can be
// pinned down in `volundex selftest`.
struct ShareRecord {
    std::string name;           // shi2_netname
    std::string path;           // shi2_path, "" for IPC/print queues
    std::string remark;         // shi2_remark
    uint32_t type = 0;          // shi2_type: STYPE_* flags included
    uint32_t max_users = 0;     // shi2_max_uses, 0xFFFFFFFF == unlimited
    uint32_t current_users = 0; // shi2_current_uses
};

// ---------------------------------------------------------------- pure helpers
// STYPE_DISKTREE/PRINTQ/DEVICE/IPC plus the SPECIAL/TEMPORARY flags, rendered
// the way Computer Management shows them: "disk (special)".
std::string shares_type_label(uint32_t type);

// True for SHI_USES_UNLIMITED (0xFFFFFFFF), which is what level 2 reports for
// a share with no cap.
bool shares_unlimited(uint32_t max_uses);

// Parses the value of --remote. Accepts "\\\\host", "//host" and a bare "host";
// rejects a share path ("\\\\host\\share"), a user@host form, embedded
// whitespace and anything that is not a machine name. Volundex never collects
// credentials, so this is also the guard that keeps the command line honest.
bool shares_parse_remote(const std::string& raw, std::string& host, std::string& err);

// "\\\\HOST\\name" - the canonical UNC a sysadmin can paste into Explorer.
std::string shares_unc(const std::string& host, const std::string& name);

// Name of this machine, UTF-8; "" when the API fails. Only used for display.
std::string shares_local_host();

// Human explanation for a NetShareEnum status, naming `host` where useful.
// Never empty. Access-denied states the no-prompt rule explicitly.
std::string shares_error_text(long status, const std::string& host);

// ------------------------------------------------------------------ enumeration
// Enumerates the shares of `server` ("" = this machine) with NetShareEnum
// level 2, using the current logon credentials only. Never calls NetUseAdd,
// never writes, never prompts. Returns the shares (empty on failure) and fills
// err with shares_error_text() plus the raw status.
std::vector<ShareRecord> shares_enumerate(const std::string& server, std::string& err);

// Proves the pure helpers above; no network access and no SMB calls.
bool shares_selftest(std::string& report);

} // namespace volundex
