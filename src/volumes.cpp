// Volundex - per-volume health: geometry, bus type and S.M.A.R.T. failure prediction
// SPDX-License-Identifier: Apache-2.0
//
// Everything here is read-only. Each probe opens an existing device handle,
// asks one IOCTL, and closes it again; a device that refuses to answer is a
// normal result ("unknown" + why), never a fatal error. No elevation is
// required to *ask* - Windows may still answer with access-denied, which is
// exactly the case the output has to state plainly instead of guessing.
#include "volumes.h"

#include <winioctl.h>
#include <cstddef>
#include <cstdio>
#include <cstring>

namespace volundex {
namespace {

// ------------------------------------------------------------- RAII handles
// One owner per handle: no path in this file can leak one, including the
// early returns after a failed IOCTL.
struct Handle {
    HANDLE h = INVALID_HANDLE_VALUE;
    Handle() = default;
    explicit Handle(HANDLE v) : h(v) {}
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    Handle(Handle&& o) noexcept : h(o.h) { o.h = INVALID_HANDLE_VALUE; }
    Handle& operator=(Handle&& o) noexcept {
        if (this != &o) {
            reset();
            h = o.h;
            o.h = INVALID_HANDLE_VALUE;
        }
        return *this;
    }
    ~Handle() { reset(); }
    void reset() {
        if (h != INVALID_HANDLE_VALUE && h != nullptr) CloseHandle(h);
        h = INVALID_HANDLE_VALUE;
    }
    bool valid() const { return h != INVALID_HANDLE_VALUE && h != nullptr; }
    HANDLE release() {
        HANDLE v = h;
        h = INVALID_HANDLE_VALUE;
        return v;
    }
};

// Opens a device read-only. 0 access is enough for FILE_ANY_ACCESS IOCTLs and
// is what lets an unelevated administrator probe the storage stack at all;
// FILE_READ_ATTRIBUTES is the documented fallback. The last error is kept so
// the caller can explain a refusal.
Handle open_device(const std::wstring& path, DWORD& last_error) {
    const DWORD access[] = {0, FILE_READ_ATTRIBUTES};
    for (DWORD a : access) {
        HANDLE h = CreateFileW(path.c_str(), a,
                               FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, 0, nullptr);
        if (h != INVALID_HANDLE_VALUE) return Handle(h);
        last_error = GetLastError();
    }
    return Handle();
}

std::wstring volume_device_path(wchar_t letter) {
    std::wstring p = L"\\\\.\\";
    p.push_back(letter);
    p.push_back(L':');
    return p;
}

std::wstring physical_drive_path(int n) {
    wchar_t buf[64];
    swprintf(buf, 64, L"\\\\.\\PhysicalDrive%d", n);
    return buf;
}

uint32_t le32(const uint8_t* p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

// The vendor-specific area of a predict-failure reply is documented as opaque.
// On ATA/ATAPI devices it is the 512-byte SMART attribute table; USB bridges
// and NVMe commonly leave it zeroed. Only claim a table when the fixed layout
// actually holds together, otherwise stay silent.
bool looks_like_smart(const uint8_t* v, size_t n) {
    if (n < 512) return false;
    const uint8_t rev0 = v[0], rev1 = v[1];
    if ((rev0 == 0 && rev1 == 0) || (rev0 == 0xFF && rev1 == 0xFF)) return false;
    int valid = 0;
    for (int i = 0; i < 30; ++i) {
        const uint8_t* a = v + 2 + i * 12;
        const uint8_t id = a[0];
        if (id == 0) continue;
        if (id == 0xFF) return false;
        const uint16_t flags = (uint16_t)(a[1] | (a[2] << 8));
        const uint8_t value = a[3], worst = a[4];
        if (flags == 0) return false;
        if (value == 0 || value == 0xFF || worst == 0 || worst == 0xFF) return false;
        ++valid;
    }
    return valid >= 3;
}

// Raw 48-bit SMART attribute value, low 32 bits, as every vendor reports
// sector counts far below 4 Gi sectors.
uint32_t smart_attribute_raw(const uint8_t* v, uint8_t want) {
    for (int i = 0; i < 30; ++i) {
        const uint8_t* a = v + 2 + i * 12;
        if (a[0] == want) return le32(a + 5);
    }
    return 0;
}

std::string geometry_sentence(const VolumeHealth& vh) {
    std::string s;
    if (vh.disk_number >= 0) s = "disk " + std::to_string(vh.disk_number);
    if (vh.bus_answered) {
        if (!s.empty()) s += ", ";
        s += volume_bus_name(vh.bus_type);
    }
    if (vh.geometry_answered && vh.disk_bytes) {
        if (!s.empty()) s += ", ";
        s += human_bytes(vh.disk_bytes);
    }
    if (vh.geometry_answered && vh.sector_size) {
        if (!s.empty()) s += ", ";
        s += std::to_string(vh.sector_size) + " B sectors";
    }
    return s;
}

} // namespace

// ---------------------------------------------------------------- pure helpers
std::string volume_verdict(bool answered, bool failing, DWORD err) {
    (void)err;
    if (!answered) return "unknown";
    return failing ? "predicted-failure" : "ok";
}

std::string volume_error_text(DWORD err) {
    switch (err) {
        case ERROR_SUCCESS:
            return "no error";
        case ERROR_ACCESS_DENIED:
            return "access denied (error 5) - Windows withholds S.M.A.R.T. from "
                   "unelevated processes; try an elevated shell";
        case ERROR_INVALID_FUNCTION:
        case ERROR_NOT_SUPPORTED:
        case ERROR_CALL_NOT_IMPLEMENTED:
            return "the device does not support failure prediction";
        case ERROR_NOT_READY:
            return "the device is not ready (no media or no spin-up)";
        case ERROR_IO_DEVICE:
            return "the device did not answer (I/O error)";
        case ERROR_CRC:
            return "the device returned a CRC error";
        case ERROR_SHARING_VIOLATION:
            return "the device is locked by another process";
        case ERROR_INVALID_HANDLE:
            return "invalid device handle";
        case ERROR_GEN_FAILURE:
            return "general device failure";
        case ERROR_UNRECOGNIZED_MEDIA:
            return "unrecognised media";
        case ERROR_NO_SYSTEM_RESOURCES:
            return "out of system resources";
        default: {
            char buf[96];
            snprintf(buf, sizeof buf, "the device did not answer (win32 error %lu)",
                     (unsigned long)err);
            return buf;
        }
    }
}

std::string volume_bus_name(uint32_t bus_type) {
    switch (bus_type) {
        case 0x00: return "unknown bus";
        case 0x01: return "scsi";
        case 0x02: return "atapi";
        case 0x03: return "ata";
        case 0x04: return "1394";
        case 0x05: return "ssa";
        case 0x06: return "fibre";
        case 0x07: return "usb";
        case 0x08: return "raid";
        case 0x09: return "iscsi";
        case 0x0A: return "sas";
        case 0x0B: return "sata";
        case 0x0C: return "sd";
        case 0x0D: return "mmc";
        case 0x0E: return "virtual";
        case 0x0F: return "file-backed virtual";
        case 0x10: return "storage spaces";
        case 0x11: return "nvme";
        case 0x12: return "scm";
        case 0x13: return "ufs";
        default:   return "unknown bus";
    }
}

bool volume_parse_predict(const uint8_t* data, size_t len, bool& failing, bool& smart,
                          uint32_t& reallocated, uint32_t& pending, std::string& detail) {
    failing = false;
    smart = false;
    reallocated = 0;
    pending = 0;
    detail.clear();
    if (!data || len < sizeof(uint32_t)) {
        detail = "the device returned no failure-prediction data";
        return false;
    }
    failing = le32(data) != 0;
    const uint8_t* vendor = data + sizeof(uint32_t);
    const size_t vendor_len = len - sizeof(uint32_t);
    if (looks_like_smart(vendor, vendor_len)) {
        smart = true;
        reallocated = smart_attribute_raw(vendor, 5);    // reallocated sector count
        pending = smart_attribute_raw(vendor, 197);      // current pending sectors
    }
    if (failing) {
        detail = "the device predicts an imminent failure (S.M.A.R.T. status)";
    } else {
        detail = "the device answers and predicts no failure";
    }
    if (smart) {
        detail += "; S.M.A.R.T. reallocated " + std::to_string(reallocated) +
                  ", pending " + std::to_string(pending);
    } else if (vendor_len < 512) {
        detail += " (no S.M.A.R.T. attribute table returned)";
    }
    return true;
}

// ------------------------------------------------------------------- probing
std::vector<VolumeHealth> volumes_health() {
    std::vector<VolumeHealth> out;
    for (const auto& d : drives_list()) {
        // Only local fixed/removable volumes: a network letter has no device
        // behind it and Volundex stays off the network; optical and RAM volumes
        // have no failure-prediction device.
        if (d.type != "fixed" && d.type != "removable") continue;

        VolumeHealth vh;
        vh.drive = d;

        if (!d.ready) {
            vh.verdict = "unknown";
            vh.detail = "the volume is not ready (no media or no filesystem)";
            out.push_back(std::move(vh));
            continue;
        }

        DWORD err = 0;
        Handle vol = open_device(volume_device_path(d.letter), err);
        if (!vol.valid()) {
            vh.verdict = "unknown";
            vh.detail = "cannot open the volume: " + volume_error_text(err);
            out.push_back(std::move(vh));
            continue;
        }

        // ---- disk geometry as the volume sees it
        {
            std::vector<uint8_t> buf(sizeof(DISK_GEOMETRY_EX) + 256, 0);
            DWORD got = 0;
            if (DeviceIoControl(vol.h, IOCTL_DISK_GET_DRIVE_GEOMETRY_EX, nullptr, 0,
                                buf.data(), (DWORD)buf.size(), &got, nullptr) &&
                got >= sizeof(DISK_GEOMETRY_EX)) {
                DISK_GEOMETRY_EX g{};
                memcpy(&g, buf.data(), sizeof g);
                vh.geometry_answered = true;
                vh.disk_bytes = (uint64_t)g.DiskSize.QuadPart;
                vh.sector_size = g.Geometry.BytesPerSector;
                vh.sectors_per_track = g.Geometry.SectorsPerTrack;
                vh.tracks_per_cyl = g.Geometry.TracksPerCylinder;
                vh.cylinders = (uint64_t)g.Geometry.Cylinders.QuadPart;
            } else {
                vh.geometry_error = GetLastError();
            }
        }

        // ---- which physical disk carries this volume, and on what bus
        {
            std::vector<uint8_t> buf(sizeof(VOLUME_DISK_EXTENTS) + 8 * sizeof(DISK_EXTENT), 0);
            DWORD got = 0;
            if (DeviceIoControl(vol.h, IOCTL_VOLUME_GET_VOLUME_DISK_EXTENTS, nullptr, 0,
                                buf.data(), (DWORD)buf.size(), &got, nullptr) &&
                got >= sizeof(VOLUME_DISK_EXTENTS)) {
                VOLUME_DISK_EXTENTS ext{};
                memcpy(&ext, buf.data(), sizeof ext);
                if (ext.NumberOfDiskExtents > 0) vh.disk_number = (int)ext.Extents[0].DiskNumber;
            }
        }

        Handle phys;
        if (vh.disk_number >= 0) {
            DWORD perr = 0;
            phys = open_device(physical_drive_path(vh.disk_number), perr);
            if (phys.valid()) {
                STORAGE_PROPERTY_QUERY q{};
                q.PropertyId = StorageDeviceProperty;
                q.QueryType = PropertyStandardQuery;
                std::vector<uint8_t> desc(1024, 0);
                DWORD got = 0;
                if (DeviceIoControl(phys.h, IOCTL_STORAGE_QUERY_PROPERTY, &q, sizeof q,
                                    desc.data(), (DWORD)desc.size(), &got, nullptr) &&
                    got >= sizeof(STORAGE_DEVICE_DESCRIPTOR)) {
                    STORAGE_DEVICE_DESCRIPTOR sd{};
                    memcpy(&sd, desc.data(), sizeof sd);
                    vh.bus_type = (uint32_t)sd.BusType;
                    vh.bus_answered = true;
                }
            }
        }

        // ---- failure prediction: ask the volume, then the disk behind it
        STORAGE_PREDICT_FAILURE pf{};
        DWORD got = 0;
        BOOL ok = DeviceIoControl(vol.h, IOCTL_STORAGE_PREDICT_FAILURE, nullptr, 0, &pf,
                                  (DWORD)sizeof pf, &got, nullptr);
        DWORD predict_err = ok ? ERROR_SUCCESS : GetLastError();
        if (!ok && phys.valid()) {
            got = 0;
            ok = DeviceIoControl(phys.h, IOCTL_STORAGE_PREDICT_FAILURE, nullptr, 0, &pf,
                                 (DWORD)sizeof pf, &got, nullptr);
            if (ok) {
                predict_err = ERROR_SUCCESS;
            } else if (predict_err == ERROR_ACCESS_DENIED) {
                predict_err = GetLastError();  // keep the more specific refusal
            }
        }

        if (ok && got >= sizeof(uint32_t)) {
            std::vector<uint8_t> reply(sizeof(DWORD) + sizeof(pf.VendorSpecific), 0);
            const size_t keep = (size_t)got < reply.size() ? (size_t)got : reply.size();
            memcpy(reply.data(), &pf, keep);
            vh.predict_answered = true;
            std::string pdetail;
            const size_t parse_len = (size_t)got < reply.size() ? (size_t)got : reply.size();
            volume_parse_predict(reply.data(), parse_len, vh.predict_failure,
                                 vh.smart_table, vh.reallocated, vh.pending, pdetail);
            vh.detail = std::move(pdetail);
        } else {
            vh.predict_answered = false;
            vh.predict_error = predict_err;
            vh.detail = volume_error_text(predict_err);
        }

        vh.verdict = volume_verdict(vh.predict_answered, vh.predict_failure, vh.predict_error);
        const std::string geo = geometry_sentence(vh);
        if (!geo.empty()) vh.detail += " (" + geo + ")";

        out.push_back(std::move(vh));
    }
    return out;
}

// ----------------------------------------------------------------- selftests
bool volumes_selftest(std::string& report) {
    bool all = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) all = false;
    };

    // Verdict table: an unanswered device is never "ok".
    check("volumes/verdict-ok", volume_verdict(true, false, 0) == "ok",
          volume_verdict(true, false, 0));
    check("volumes/verdict-failing",
          volume_verdict(true, true, 0) == "predicted-failure",
          volume_verdict(true, true, 0));
    check("volumes/verdict-unanswered", volume_verdict(false, false, 5) == "unknown",
          volume_verdict(false, false, 5));
    check("volumes/verdict-unanswered-flag",
          volume_verdict(false, true, 5) == "unknown",
          "a stale flag must not turn a missing answer into a verdict");

    // Reasons: named for the operator, never empty.
    check("volumes/reason-access",
          volume_error_text(ERROR_ACCESS_DENIED).find("elevated") != std::string::npos,
          volume_error_text(ERROR_ACCESS_DENIED));
    check("volumes/reason-unsupported",
          volume_error_text(ERROR_INVALID_FUNCTION).find("does not support") !=
              std::string::npos);
    check("volumes/reason-unknown-code",
          volume_error_text(1234).find("1234") != std::string::npos,
          volume_error_text(1234));

    // Bus names are STORAGE_BUS_TYPE values, not strings from the device.
    check("volumes/bus-usb", volume_bus_name(0x07) == "usb");
    check("volumes/bus-nvme", volume_bus_name(0x11) == "nvme");
    check("volumes/bus-virtual", volume_bus_name(0x0E) == "virtual");
    check("volumes/bus-unknown", volume_bus_name(0x7F) == "unknown bus");

    // Predict-failure replies: short(), clear, set, and a real-looking SMART
    // attribute table with reallocated (5) and pending (197) sectors.
    {
        const uint8_t short_reply[2] = {0, 0};
        bool failing = true, smart = true;
        uint32_t re = 9, pe = 9;
        std::string d;
        check("volumes/predict-short",
              !volume_parse_predict(short_reply, sizeof short_reply, failing, smart, re, pe, d) &&
                  !failing && re == 0 && pe == 0 && !d.empty(),
              d);

        uint8_t clear[4] = {0, 0, 0, 0};
        check("volumes/predict-clear",
              volume_parse_predict(clear, sizeof clear, failing, smart, re, pe, d) &&
                  !failing && d.find("no failure") != std::string::npos,
              d);

        uint8_t set[4] = {1, 0, 0, 0};
        check("volumes/predict-set",
              volume_parse_predict(set, sizeof set, failing, smart, re, pe, d) &&
                  failing && d.find("imminent failure") != std::string::npos,
              d);

        uint8_t reply[sizeof(DWORD) + 512] = {0};
        reply[sizeof(DWORD)] = 0x10;  // ATA SMART revision byte, so a zeroed table is distinguishable
        auto put_attr = [&](int slot, uint8_t id, uint8_t value, uint8_t worst,
                            uint32_t raw) {
            uint8_t* a = reply + sizeof(DWORD) + 2 + slot * 12;
            a[0] = id;
            a[1] = 0x03;  // collect + advisory flags
            a[2] = 0x00;
            a[3] = value;
            a[4] = worst;
            a[5] = (uint8_t)(raw & 0xFF);
            a[6] = (uint8_t)((raw >> 8) & 0xFF);
            a[7] = (uint8_t)((raw >> 16) & 0xFF);
            a[8] = (uint8_t)((raw >> 24) & 0xFF);
        };
        put_attr(0, 1, 100, 100, 0);       // read error rate
        put_attr(1, 5, 100, 99, 12);       // reallocated sectors
        put_attr(2, 9, 99, 99, 17800);     // power-on hours
        put_attr(3, 194, 100, 100, 35);    // temperature
        put_attr(4, 197, 100, 100, 7);     // current pending
        check("volumes/predict-smart",
              volume_parse_predict(reply, sizeof reply, failing, smart, re, pe, d) && smart,
              d);
        check("volumes/smart-reallocated", re == 12, std::to_string(re));
        check("volumes/smart-pending", pe == 7, std::to_string(pe));

        // A zeroed vendor area must not be presented as a SMART table.
        uint8_t opaque[sizeof(DWORD) + 512] = {0};
        check("volumes/smart-opaque",
              volume_parse_predict(opaque, sizeof opaque, failing, smart, re, pe, d) &&
                  !smart && d.find("no S.M.A.R.T.") == std::string::npos,
              d);
    }

    // The live probe is deliberately NOT part of the suite: `volundex selftest`
    // must stay a pure-function test that cannot block on a flaky USB bridge.
    // `volundex drives --health` itself is the live check.
    return all;
}

} // namespace volundex
