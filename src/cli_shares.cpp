// Volundex - `drives`, `shares` and the saved list of network shares
// SPDX-License-Identifier: Apache-2.0
#include "cli.h"
#include "jsonread.h"

namespace volundex::cli {

// `volundex drives --health`: what the device behind each local fixed/removable
// volume answers when asked for geometry, bus type and S.M.A.R.T. failure
// prediction. Read-only: one DeviceIoControl per question, no mount, no wake,
// no write. A device that refuses (USB stick, virtual disk, unelevated shell)
// is reported as "unknown" with the reason - never guessed at.
int cmd_drives_health(const Args& a) {
    banner();
    const auto vh = volumes_health();

    if (a.has("json")) {
        Json j;
        j.arr();
        for (const auto& v : vh) {
            j.obj();
            j.key("letter").v(std::string(1, (char)v.drive.letter));
            j.key("path").v(v.drive.path);
            j.key("type").v(v.drive.type);
            j.key("filesystem").v(v.drive.fs);
            j.key("label").v(v.drive.label);
            j.key("ready").v(v.drive.ready);
            j.key("capacity").v((unsigned long long)v.drive.capacity);
            j.key("free").v((unsigned long long)v.drive.free);
            j.key("health").v(v.verdict);
            j.key("health_detail").v(v.detail);
            j.key("predict_failure").obj();
            j.key("answered").v(v.predict_answered);
            j.key("failing").v(v.predict_failure);
            j.key("error").v((unsigned long long)v.predict_error);
            j.key("reallocated").v((unsigned long long)v.reallocated);
            j.key("pending").v((unsigned long long)v.pending);
            j.end_obj();
            j.key("disk");
            if (v.geometry_answered || v.bus_answered || v.disk_number >= 0) {
                j.obj();
                j.key("geometry_answered").v(v.geometry_answered);
                j.key("geometry_error").v((unsigned long long)v.geometry_error);
                j.key("number").v((long long)v.disk_number);
                j.key("bus").v(v.bus_answered ? volume_bus_name(v.bus_type) : "");
                j.key("bytes").v((unsigned long long)v.disk_bytes);
                j.key("sector_size").v((unsigned long long)v.sector_size);
                j.key("sectors_per_track").v((unsigned long long)v.sectors_per_track);
                j.key("tracks_per_cylinder").v((unsigned long long)v.tracks_per_cyl);
                j.key("cylinders").v((unsigned long long)v.cylinders);
                j.end_obj();
            } else {
                j.v_null();
            }
            j.end_obj();
        }
        j.end_arr();
        const std::string file = a.get("json");
        if (!file.empty()) {
            FILE* f = fopen(file.c_str(), "wb");
            if (!f) { fprintf(stderr, "error: cannot write %s\n", file.c_str()); return 1; }
            fwrite(j.out.data(), 1, j.out.size(), f);
            fclose(f);
            printf("Wrote %s (%zu bytes)\n", file.c_str(), j.out.size());
        } else {
            printf("%s\n", j.out.c_str());
        }
        return 0;
    }

    if (vh.empty()) {
        printf("\n  no fixed or removable volumes to report.\n\n");
        return 0;
    }

    printf("\n  %-5s %-9s %-10s %-20s %11s %11s  %s\n", "Drive", "Type", "Filesystem",
           "Label", "Capacity", "Free", "Health");
    for (const auto& v : vh) {
        const std::string name = std::string(1, (char)v.drive.letter) + ":";
        const std::string label = v.drive.label.empty() ? "-" : v.drive.label;
        const std::string fs = !v.drive.ready ? "(not ready)"
                                              : (v.drive.fs.empty() ? "-" : v.drive.fs);
        const std::string cap = v.drive.ready ? human_bytes(v.drive.capacity) : "-";
        const std::string fr = v.drive.ready ? human_bytes(v.drive.free) : "-";
        printf("  %-5s %-9s %-10s %-20s %11s %11s  %s\n", name.c_str(),
               v.drive.type.c_str(), fs.c_str(), label.c_str(), cap.c_str(), fr.c_str(),
               v.verdict.c_str());
    }
    printf("\n");
    for (const auto& v : vh)
        printf("  %c:  %s\n", (char)v.drive.letter, v.detail.c_str());
    printf("\n  'unknown' means the device did not answer (driver, USB bridge or an\n"
           "  unelevated shell); geometry and capacity still come from the volume.\n\n");
    return 0;
}

// `volundex drives`: what can this machine be scanned against? Letter, type,
// filesystem, label, capacity and free space, as a table and (with --json) as
// JSON. Read-only - nothing is mounted, woken or written.
int cmd_drives(const Args& a) {
    if (a.has("health")) return cmd_drives_health(a);
    const auto dv = drives_list();
    if (a.has("json")) {
        Json j;
        j.arr();
        for (const auto& d : dv) {
            j.obj();
            j.key("letter").v(std::string(1, (char)d.letter));
            j.key("path").v(d.path);
            j.key("type").v(d.type);
            j.key("filesystem").v(d.fs);
            j.key("label").v(d.label);
            j.key("ready").v(d.ready);
            j.key("capacity").v((unsigned long long)d.capacity);
            j.key("free").v((unsigned long long)d.free);
            j.key("used").v((unsigned long long)(d.ready ? d.capacity - d.free : 0));
            j.end_obj();
        }
        j.end_arr();
        const std::string file = a.get("json");
        if (!file.empty()) {
            FILE* f = fopen(file.c_str(), "wb");
            if (!f) { fprintf(stderr, "error: cannot write %s\n", file.c_str()); return 1; }
            fwrite(j.out.data(), 1, j.out.size(), f);
            fclose(f);
            printf("Wrote %s (%zu bytes)\n", file.c_str(), j.out.size());
        } else {
            printf("%s\n", j.out.c_str());
        }
        return 0;
    }
    printf("\n  %-6s %-10s %-11s %-22s %11s %11s %8s\n", "Drive", "Type", "Filesystem",
           "Label", "Capacity", "Free", "Free %");
    for (const auto& d : dv) {
        const std::string name = std::string(1, (char)d.letter) + ":";
        const std::string label = d.label.empty() ? "-" : d.label;
        const std::string fs = !d.ready ? "(not ready)" : (d.fs.empty() ? "-" : d.fs);
        const std::string cap = d.ready ? human_bytes(d.capacity) : "-";
        const std::string fr = d.ready ? human_bytes(d.free) : "-";
        const double pct =
            d.ready && d.capacity ? 100.0 * (double)d.free / (double)d.capacity : 0.0;
        printf("  %-6s %-10s %-11s %-22s %11s %11s %7.1f%%\n", name.c_str(), d.type.c_str(),
               fs.c_str(), label.c_str(), cap.c_str(), fr.c_str(), pct);
    }
    printf("\n  %d drive(s). Scan them all at once with --targets all-fixed,\n"
           "  or a subset: volundex scan --targets 'D:\\*' (top-level wildcard).\n\n",
           (int)dv.size());
    return 0;
}

// ------------------------------------------------ saved UNC share list
// `volundex shares --add/--remove/--saved` keeps a small user-curated list of
// UNC roots in %LOCALAPPDATA%\Volundex\shares.json (JSON, one object per share:
// {"unc": "\\\\host\\share", "name": "optional label"}). Editing is local data
// only: no network call is made when adding or removing, and the entry is
// syntax-checked (plain \\host\share[\path], no device prefix, wildcard,
// control character or ".." component). Scanning a saved share is still the
// explicit `volundex scan <unc>`; nothing is auto-mounted or auto-scanned.
struct SavedShare {
    std::string unc;
    std::string name;
};

std::string shares_saved_path() {
    wchar_t buf[32768] = {0};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, 32768);
    std::wstring base;
    if (n > 0 && n < 32768) base.assign(buf, n);
    else base = L".";
    return wide_to_utf8(base) + "\\Volundex\\shares.json";
}

std::string shares_saved_trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && (s[a] == ' ' || s[a] == '\t' || s[a] == '\r' || s[a] == '\n')) ++a;
    while (b > a && (s[b - 1] == ' ' || s[b - 1] == '\t' || s[b - 1] == '\r' || s[b - 1] == '\n')) --b;
    return s.substr(a, b - a);
}

// Pure syntax-validation/normalisation of one UNC share root. Does not touch
// the network: a saved share may be offline.
bool shares_saved_normalise(const std::string& raw, std::string& out, std::string& err) {
    out.clear();
    err.clear();
    std::string s = shares_saved_trim(raw);
    if (s.empty()) {
        err = "give a UNC share such as \\\\host\\share";
        return false;
    }
    for (char& c : s) if (c == '/') c = '\\';
    const std::string shown = s.size() > 200 ? s.substr(0, 200) + "..." : s;
    if (s.size() >= 3 && s.compare(0, 3, "\\??") == 0) {
        err = "device-style \\??\\ paths are refused: " + shown;
        return false;
    }
    if (s.size() >= 4 && s.compare(0, 4, "\\\\.\\") == 0) {
        err = "device \\\\.\\ paths are refused: " + shown;
        return false;
    }
    if (s.size() >= 4 && s.compare(0, 4, "\\\\?\\") == 0) {
        if (s.size() >= 8 && _strnicmp(s.c_str() + 4, "UNC\\", 4) == 0) {
            s = "\\\\" + s.substr(8);
        } else {
            err = "device-style \\\\?\\ paths are not shares (use \\\\host\\share): " + shown;
            return false;
        }
    }
    if (s.size() < 2 || s[0] != '\\' || s[1] != '\\') {
        err = "a saved share must be a UNC path \\\\host\\share (got " + shown + ")";
        return false;
    }
    const std::string rest = s.substr(2);
    if (rest.find_first_of("*?") != std::string::npos) {
        err = "a saved share cannot contain wildcards: " + shown;
        return false;
    }
    for (unsigned char c : rest) {
        if (c < 0x20) {
            err = "a saved share cannot contain control characters";
            return false;
        }
    }
    const size_t sep1 = rest.find('\\');
    if (sep1 == std::string::npos || sep1 == 0) {
        err = "a saved share needs \\\\host\\share (got " + shown + ")";
        return false;
    }
    const std::string host = rest.substr(0, sep1);
    const size_t sep2 = rest.find('\\', sep1 + 1);
    const std::string share =
        sep2 == std::string::npos ? rest.substr(sep1 + 1) : rest.substr(sep1 + 1, sep2 - sep1 - 1);
    if (share.empty()) {
        err = "a saved share needs \\\\host\\share (got " + shown + ")";
        return false;
    }
    if (host.find_first_of(" \t") != std::string::npos) {
        err = "a saved share host name cannot contain whitespace: " + shown;
        return false;
    }
    size_t comp = 0;
    while (comp <= s.size()) {
        size_t sep = s.find('\\', comp);
        size_t end = sep == std::string::npos ? s.size() : sep;
        if (end - comp == 2 && s[comp] == '.' && s[comp + 1] == '.') {
            err = "a saved share may not contain \"..\" components: " + shown;
            return false;
        }
        if (sep == std::string::npos) break;
        comp = sep + 1;
    }
    const size_t root_len = 2 + host.size() + 1 + share.size();
    while (s.size() > root_len && s.back() == '\\') s.pop_back();
    out = s;
    return true;
}

bool shares_saved_same(const std::string& a, const std::string& b) {
    return _stricmp(a.c_str(), b.c_str()) == 0;
}

std::string shares_json_escape(const std::string& s) {
    std::string o;
    for (unsigned char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\b': o += "\\b"; break;
            case '\f': o += "\\f"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    snprintf(buf, sizeof buf, "\\u%04X", (unsigned)c);
                    o += buf;
                } else {
                    o.push_back((char)c);
                }
        }
    }
    return o;
}

std::string shares_saved_json(const std::vector<SavedShare>& list) {
    std::string o = "{\n  \"shares\": [\n";
    for (size_t i = 0; i < list.size(); ++i) {
        o += "    {\"unc\": \"" + shares_json_escape(list[i].unc) + "\", \"name\": \"" +
             shares_json_escape(list[i].name) + "\"}";
        if (i + 1 < list.size()) o += ",";
        o += "\n";
    }
    o += "  ]\n}\n";
    return o;
}

// The file shares_saved_json() writes, and nothing else: an unknown key or a
// share without its path is refused with the place it is at.
bool shares_saved_parse(const std::string& text, std::vector<SavedShare>& out, std::string& err) {
    out.clear();
    err.clear();
    JsonValue root;
    JsonReader reader(text);
    if (!reader.run(root)) { err = reader.err(); return false; }
    auto fail = [&](const std::string& m, size_t at) {
        err = m + " at byte " + std::to_string(at);
        out.clear();
        return false;
    };
    if (root.type != JsonValue::Obj) return fail("expected an object with \"shares\"", root.offset);
    for (const auto& kv : root.keys)
        if (kv.first != "shares") return fail("unknown key '" + kv.first + "'", kv.second.first);
    const JsonValue* list = root.find("shares");
    if (!list || list->type != JsonValue::Arr) return fail("missing \"shares\" array", root.offset);
    for (const JsonValue& item : list->items) {
        if (item.type != JsonValue::Obj) return fail("expected an object for a share", item.offset);
        SavedShare s;
        for (const auto& kv : item.keys) {
            const JsonValue& v = kv.second.second;
            if (kv.first != "unc" && kv.first != "name")
                return fail("unknown key '" + kv.first + "' in a share", kv.second.first);
            if (v.type != JsonValue::Str)
                return fail("'" + kv.first + "' must be a string, not " + json_kind(v), v.offset);
            (kv.first == "unc" ? s.unc : s.name) = v.s;
        }
        if (!item.find("unc")) return fail("a share entry has no \"unc\"", item.offset);
        std::string norm, nerr;
        if (!shares_saved_normalise(s.unc, norm, nerr)) {
            err = "shares.json: " + nerr;
            out.clear();
            return false;
        }
        s.unc = norm;
        out.push_back(std::move(s));
    }
    return true;
}

bool shares_saved_mkdir_parent(const std::string& path, std::string& err) {
    const size_t sep = path.find_last_of("\\/");
    if (sep == std::string::npos || sep == 0) return true;
    const std::wstring dir = utf8_to_wide(path.substr(0, sep));
    if (CreateDirectoryW(dir.c_str(), nullptr)) return true;
    const DWORD e = GetLastError();
    if (e == ERROR_ALREADY_EXISTS) {
        const DWORD attr = GetFileAttributesW(dir.c_str());
        if (attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY)) return true;
        err = "not a directory: " + wide_to_utf8(dir);
        return false;
    }
    err = "cannot create directory " + wide_to_utf8(dir) + " (Win32 " +
          std::to_string((unsigned long)e) + ")";
    return false;
}

bool shares_saved_load(const std::string& path, std::vector<SavedShare>& out, std::string& err) {
    out.clear();
    err.clear();
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        if (errno == ENOENT) return true;  // no list yet is an empty list
        err = "cannot read " + path + ": " + strerror(errno);
        return false;
    }
    std::string text;
    char buf[8192];
    size_t n = 0;
    while ((n = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, n);
    const bool read_ok = !ferror(f);
    fclose(f);
    if (!read_ok) {
        err = "cannot read " + path;
        return false;
    }
    std::string perr;
    if (!shares_saved_parse(text, out, perr)) {
        err = path + ": malformed shares.json: " + perr;
        out.clear();
        return false;
    }
    return true;
}

bool shares_saved_save(const std::string& path, const std::vector<SavedShare>& list, std::string& err) {
    err.clear();
    if (!shares_saved_mkdir_parent(path, err)) return false;
    const std::string text = shares_saved_json(list);
    FILE* f = fopen(path.c_str(), "wb");
    if (!f) {
        err = "cannot write " + path + ": " + strerror(errno);
        return false;
    }
    const size_t wrote = fwrite(text.data(), 1, text.size(), f);
    const bool ok = wrote == text.size() && !ferror(f);
    fclose(f);
    if (!ok) {
        err = "cannot write " + path + " (short write)";
        return false;
    }
    return true;
}

bool shares_saved_add(std::vector<SavedShare>& list, const std::string& raw_unc,
                      const std::string& label, std::string& err) {
    err.clear();
    std::string unc;
    if (!shares_saved_normalise(raw_unc, unc, err)) return false;
    for (const auto& s : list) {
        if (shares_saved_same(s.unc, unc)) {
            err = "already saved: " + s.unc;
            return false;
        }
    }
    SavedShare s;
    s.unc = unc;
    s.name = shares_saved_trim(label);
    list.push_back(std::move(s));
    return true;
}

bool shares_saved_remove(std::vector<SavedShare>& list, const std::string& spec_raw, std::string& err) {
    err.clear();
    const std::string spec = shares_saved_trim(spec_raw);
    if (spec.empty()) {
        err = "give a 1-based number or a UNC path";
        return false;
    }
    bool numeric = true;
    for (char c : spec) if (c < '0' || c > '9') numeric = false;
    if (numeric) {
        const long idx = strtol(spec.c_str(), nullptr, 10);
        if (idx < 1 || (size_t)idx > list.size()) {
            err = "no saved share number " + std::to_string(idx) + " (the list has " +
                  std::to_string(list.size()) + ")";
            return false;
        }
        list.erase(list.begin() + (idx - 1));
        return true;
    }
    std::string unc, nerr;
    if (!shares_saved_normalise(spec, unc, nerr)) {
        err = nerr;
        return false;
    }
    for (auto it = list.begin(); it != list.end(); ++it) {
        if (shares_saved_same(it->unc, unc)) {
            list.erase(it);
            return true;
        }
    }
    err = "no saved share matches " + unc;
    return false;
}

bool shares_saved_selftest(std::string& report) {
    bool all = true;
    auto check = [&](const char* name, bool cond, const std::string& detail = {}) {
        report += std::string(cond ? "PASS " : "FAIL ") + name;
        if (!detail.empty()) report += "  (" + detail + ")";
        report += "\n";
        if (!cond) all = false;
    };
    std::string out, err;
    check("shares/saved-normalise",
          shares_saved_normalise("//Server/Share/Sub/", out, err) && out == "\\\\Server\\Share\\Sub",
          out + err);
    check("shares/saved-long-unc",
          shares_saved_normalise("\\\\?\\UNC\\host\\share", out, err) && out == "\\\\host\\share",
          out + err);
    check("shares/saved-refuse-local", !shares_saved_normalise("C:\\data", out, err) && !err.empty(), err);
    check("shares/saved-refuse-shareless",
          !shares_saved_normalise("\\\\host", out, err) && !err.empty(), err);
    check("shares/saved-refuse-device",
          !shares_saved_normalise("\\\\.\\pipe\\x", out, err) && !err.empty(), err);
    check("shares/saved-refuse-wildcard",
          !shares_saved_normalise("\\\\host\\sh*are", out, err) && !err.empty(), err);
    check("shares/saved-refuse-dotdot",
          !shares_saved_normalise("\\\\host\\share\\..\\x", out, err) && !err.empty(), err);
    check("shares/saved-refuse-control",
          !shares_saved_normalise("\\\\host\\share\nx", out, err) && !err.empty(), err);

    std::vector<SavedShare> list;
    check("shares/saved-add",
          shares_saved_add(list, "\\\\host\\share", " docs ", err) && list.size() == 1 &&
              list[0].unc == "\\\\host\\share" && list[0].name == "docs",
          err);
    check("shares/saved-add-case-dup",
          !shares_saved_add(list, "//HOST/SHARE/", "", err) &&
              err.find("already saved") != std::string::npos,
          err);
    check("shares/saved-add-second",
          shares_saved_add(list, "\\\\host\\other", "", err) && list.size() == 2, err);
    check("shares/saved-remove-index",
          shares_saved_remove(list, "1", err) && list.size() == 1 &&
              list[0].unc == "\\\\host\\other",
          err);
    check("shares/saved-remove-by-unc",
          shares_saved_remove(list, "\\\\HOST\\other\\", err) && list.empty(), err);
    check("shares/saved-remove-missing",
          !shares_saved_remove(list, "1", err) && !err.empty(), err);

    // JSON round-trip through a temp file; no real %LOCALAPPDATA% write.
    wchar_t tmp[MAX_PATH] = {0};
    const DWORD tn = GetTempPathW(MAX_PATH, tmp);
    if (tn > 0 && tn < MAX_PATH) {
        const std::string base = wide_to_utf8(tmp) + "volundex-shares-selftest-" +
                                 std::to_string(GetCurrentProcessId());
        const std::string path = base + ".json";
        std::vector<SavedShare> src;
        src.push_back({"\\\\srv\\Share", "Team \"A\" \\\\ x"});
        src.push_back({"\\\\srv\\Share2", ""});
        check("shares/saved-json-save", shares_saved_save(path, src, err), err);
        std::vector<SavedShare> back;
        const bool loaded = shares_saved_load(path, back, err);
        check("shares/saved-json-roundtrip",
              loaded && back.size() == 2 && back[0].unc == src[0].unc &&
                  back[0].name == src[0].name && back[1].unc == src[1].unc,
              err);
        DeleteFileW(utf8_to_wide(path).c_str());

        const std::string bad = base + "-bad.json";
        FILE* bf = fopen(bad.c_str(), "wb");
        if (bf) {
            fputs("{\"shares\":[{\"unc\":}]}", bf);
            fclose(bf);
            std::vector<SavedShare> none;
            check("shares/saved-json-malformed",
                  !shares_saved_load(bad, none, err) && err.find("malformed") != std::string::npos,
                  err);
            DeleteFileW(utf8_to_wide(bad).c_str());
        } else {
            check("shares/saved-json-malformed", false, "cannot create scratch file");
        }
        std::vector<SavedShare> absent;
        err.clear();
        check("shares/saved-missing-is-empty",
              shares_saved_load(base + "-missing.json", absent, err) && absent.empty(), err);
    } else {
        check("shares/saved-json-roundtrip", false, "no temp directory");
    }
    return all;
}

// `volundex shares`: NetShareEnum level 2, locally or on one named machine with
// the current logon. Nothing is mounted, written or prompted for; a refusal is
// reported as a refusal. `--saved` shows the small saved-share list in
// %LOCALAPPDATA%\Volundex\shares.json; `--add UNC` / `--remove N|UNC` edit it
// (local JSON only, no network call, refused in read-only mode).
int cmd_shares(const Args& a) {
    if (!a.has("json")) banner();
    const bool saved_mode = a.has("saved") || a.has("list") || a.has("add") || a.has("remove");
    if (saved_mode) {
        const std::string spath = shares_saved_path();
        std::vector<SavedShare> saved;
        std::string serr;
        if (!shares_saved_load(spath, saved, serr)) {
            fprintf(stderr, "error: %s\n", serr.c_str());
            return 2;
        }
        const bool editing = a.has("add") || a.has("remove");
        if (read_only_mode(a) && editing)
            return readonly_refuse("editing the saved share list");
        // Review round 3, R3-06: every other config edit was blocked under
        // restricted mode but this one slipped through.
        if (restricted_mode(a) && editing)
            return restricted_refuse("editing the saved share list");
        bool changed = false;
        if (a.has("add")) {
            for (const std::string& raw : a.all("add")) {
                std::string aerr;
                if (!shares_saved_add(saved, raw, a.get("name"), aerr)) {
                    fprintf(stderr, "error: --add %s: %s\n", raw.c_str(), aerr.c_str());
                    return 2;
                }
                changed = true;
            }
        }
        if (a.has("remove")) {
            for (const std::string& raw : a.all("remove")) {
                std::string rerr;
                if (!shares_saved_remove(saved, raw, rerr)) {
                    fprintf(stderr, "error: --remove %s: %s\n", raw.c_str(), rerr.c_str());
                    return 2;
                }
                changed = true;
            }
        }
        if (changed) {
            std::string werr;
            if (!shares_saved_save(spath, saved, werr)) {
                fprintf(stderr, "error: %s\n", werr.c_str());
                return 2;
            }
        }
        if (a.has("json")) {
            Json j;
            j.obj();
            j.key("path").v(spath);
            j.key("shares").arr();
            for (const auto& s : saved) {
                j.obj();
                j.key("unc").v(s.unc);
                j.key("name").v(s.name);
                j.end_obj();
            }
            j.end_arr();
            j.end_obj();
            const std::string file = a.get("json");
            if (!file.empty()) {
                FILE* f = fopen(file.c_str(), "wb");
                if (!f) { fprintf(stderr, "error: cannot write %s\n", file.c_str()); return 2; }
                fwrite(j.out.data(), 1, j.out.size(), f);
                fclose(f);
                printf("Wrote %s (%zu bytes, %zu saved share(s))\n", file.c_str(), j.out.size(),
                       saved.size());
            } else {
                printf("%s\n", j.out.c_str());
            }
            return 0;
        }
        printf("\n  Saved shares in %s%s\n\n", spath.c_str(), changed ? " (updated)" : "");
        if (saved.empty()) {
            printf("  no saved shares. Add one with: volundex shares --add \\\\host\\share\n");
        } else {
            printf("  %-4s %-40s %s\n", "#", "UNC", "Name");
            for (size_t i = 0; i < saved.size(); ++i) {
                printf("  %-4zu %-40s %s\n", i + 1, saved[i].unc.c_str(),
                       saved[i].name.empty() ? "-" : saved[i].name.c_str());
            }
            printf("\n  Scan one with: volundex scan \"%s\"\n", saved[0].unc.c_str());
        }
        printf("\n");
        return 0;
    }

    const bool local = !a.has("remote");
    std::string host;
    if (local) {
        host = shares_local_host();
    } else {
        std::string perr;
        if (!shares_parse_remote(a.get("remote"), host, perr)) {
            fprintf(stderr, "error: %s\n", perr.c_str());
            return 1;
        }
    }

    std::string err;
    const auto rows = shares_enumerate(local ? "" : host, err);
    if (!err.empty()) {
        fprintf(stderr, "error: %s\n", err.c_str());
        return 1;
    }

    if (a.has("json")) {
        Json j;
        j.obj();
        j.key("host").v(host);
        j.key("local").v(local);
        j.key("shares").arr();
        for (const auto& r : rows) {
            j.obj();
            j.key("name").v(r.name);
            j.key("path").v(r.path);
            j.key("remark").v(r.remark);
            j.key("type").v(shares_type_label(r.type));
            j.key("type_raw").v((unsigned long long)r.type);
            j.key("unc").v(shares_unc(host, r.name));
            j.key("max_users");
            if (shares_unlimited(r.max_users)) j.v_null();
            else j.v((unsigned long long)r.max_users);
            j.key("current_users").v((unsigned long long)r.current_users);
            j.end_obj();
        }
        j.end_arr();
        j.end_obj();
        const std::string file = a.get("json");
        if (!file.empty()) {
            FILE* f = fopen(file.c_str(), "wb");
            if (!f) { fprintf(stderr, "error: cannot write %s\n", file.c_str()); return 1; }
            fwrite(j.out.data(), 1, j.out.size(), f);
            fclose(f);
            printf("Wrote %s (%zu bytes)\n", file.c_str(), j.out.size());
        } else {
            printf("%s\n", j.out.c_str());
        }
        return 0;
    }

    const std::string title = host.empty() ? "(unknown machine)" : ("\\\\" + host);
    printf("\n  Shares on %s%s\n\n", title.c_str(),
           local ? " (this machine)" : " (current credentials, read-only)");
    if (rows.empty()) {
        printf("  no shares are defined.\n\n");
        return 0;
    }
    printf("  %-20s %-20s %-28s %-28s %10s %8s\n", "Name", "Type", "Path", "Remark",
           "Max", "In use");
    for (const auto& r : rows) {
        const std::string maxs =
            shares_unlimited(r.max_users) ? "unlimited" : std::to_string(r.max_users);
        const std::string path = r.path.empty() ? "-" : r.path;
        const std::string remark = r.remark.empty() ? "-" : r.remark;
        printf("  %-20s %-20s %-28s %-28s %10s %8lu\n", r.name.c_str(),
               shares_type_label(r.type).c_str(), path.c_str(), remark.c_str(),
               maxs.c_str(), (unsigned long)r.current_users);
    }
    printf("\n  %zu share(s). Scan one with: volundex scan %s\\<name>\n", rows.size(),
           title.c_str());
    printf("  Saved list: volundex shares --saved  (add with --add \\\\host\\share)\n\n");
    return 0;
}

} // namespace volundex::cli
