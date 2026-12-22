// Volundex - per-volume health: geometry, bus type and S.M.A.R.T. failure prediction
// SPDX-License-Identifier: Apache-2.0
#pragma once
#include "common.h"
#include "targets.h"
#include <windows.h>
#include <cstdint>
#include <string>
#include <vector>

namespace volundex {

// What a volume and its backing disk answered. Every field is filled by a
// read-only DeviceIoControl on an existing handle; nothing is mounted, woken,
// written or unlocked. "answered == false" is a first-class result: the caller
// prints "unknown" with the reason rather than guessing.
struct VolumeHealth {
    DriveInfo drive;

    // IOCTL_DISK_GET_DRIVE_GEOMETRY_EX (the disk as the volume sees it)
    bool     geometry_answered = false;
    DWORD    geometry_error    = 0;
    uint64_t disk_bytes        = 0;
    uint32_t sector_size       = 0;
    uint32_t sectors_per_track = 0;
    uint32_t tracks_per_cyl    = 0;
    uint64_t cylinders         = 0;

    // IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS / IOCTL_STORAGE_QUERY_PROPERTY
    int      disk_number       = -1;   // -1 when the volume did not name a disk
    uint32_t bus_type          = 0;    // STORAGE_BUS_TYPE, 0 when unknown
    bool     bus_answered      = false;

    // IOCTL_STORAGE_PREDICT_FAILURE
    bool     predict_answered  = false;
    DWORD    predict_error     = 0;
    bool     predict_failure   = false;

    // ATA SMART attribute table, when the driver returned one in the
    // vendor-specific area of the predict-failure reply.
    bool     smart_table       = false;
    uint32_t reallocated       = 0;    // attribute 5, raw value
    uint32_t pending           = 0;    // attribute 197, raw value

    // Derived, always set: "ok" | "predicted-failure" | "unknown"
    std::string verdict;
    std::string detail;                // one sentence a sysadmin can act on
};

// ---------------------------------------------------------------- pure helpers
// The verdict rule, isolated so `volundex selftest` pins it down without a disk:
// an unanswered device is always "unknown" - never "ok" - even if a stale
// failure flag was passed in.
std::string volume_verdict(bool answered, bool failing, DWORD err);

// Human reason for a failed device query. Access-denied is called out because
// it is the common case: Windows withholds S.M.A.R.T. from unelevated
// processes. Always non-empty.
std::string volume_error_text(DWORD err);

// STORAGE_BUS_TYPE -> "nvme" / "sata" / "usb" / "virtual" / ... , "unknown"
// for anything the device did not name.
std::string volume_bus_name(uint32_t bus_type);

// Decodes an IOCTL_STORAGE_PREDICT_FAILURE reply: the leading DWORD is the
// device's failure prediction, the 512 bytes behind it may be an ATA SMART
// attribute table (many USB bridges and NVMe drivers do not supply one).
// Returns false when the reply is too short to contain the flag. `detail` is
// always set. Never reads past `len`.
bool volume_parse_predict(const uint8_t* data, size_t len, bool& failing, bool& smart,
                          uint32_t& reallocated, uint32_t& pending, std::string& detail);

// ------------------------------------------------------------------- probing
// Every fixed and removable volume, in letter order, with its health. Network,
// optical and RAM drives are skipped: the first is not local (Volundex stays off
// the network) and the other two have no failure-prediction device behind the
// letter. USB sticks and virtual disks answer nothing and must not fault.
std::vector<VolumeHealth> volumes_health();

// Proves the three pure helpers above on tables and synthetic replies.
bool volumes_selftest(std::string& report);

} // namespace volundex
