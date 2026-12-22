// Volundex - `find` with its saved searches, `unique` and `dupes`
// SPDX-License-Identifier: Apache-2.0
#include "cli.h"
#include "jsonread.h"

namespace volundex::cli {

// ------------------------------------------- saved search templates (row 156)
// TreeSize's user-editable search templates. Stored under
// %LOCALAPPDATA%\Volundex\search-templates.json as strict JSON; a single
// template can also be written to / loaded from a --search-settings file so a
// search can be replayed with `/OPTIONS SearchSettings.xml`'s equivalent.
struct SearchTemplate {
    std::string name;
    std::string query;
    std::string kind;           // "", files, folders, both (already validated)
    long long limit = -1;       // -1 = unset
    std::string min_size;       // text as given, validated by parse_size
    long long older_than = -1;  // days, -1 = unset
    long long created = 0;      // unix seconds
    std::vector<std::string> paths;
};

std::string search_templates_path() {
    wchar_t buf[32768] = {0};
    const DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, 32768);
    const std::wstring base = (n > 0 && n < 32768) ? std::wstring(buf, n) : std::wstring(L".");
    return wide_to_utf8(base) + "\\Volundex\\search-templates.json";
}

bool json_check_keys(const JsonValue& obj, std::initializer_list<const char*> allowed,
                     std::string& err) {
    for (const auto& kv : obj.keys) {
        bool ok = false;
        for (const char* a : allowed)
            if (kv.first == a) { ok = true; break; }
        if (!ok) {
            err = "unknown key '" + kv.first + "' (at byte " +
                  std::to_string(kv.second.second.offset) + ")";
            return false;
        }
    }
    return true;
}

bool json_opt_string(const JsonValue* v, const char* key, std::string& out, std::string& err) {
    if (!v) return true;
    if (v->type != JsonValue::Str) {
        err = std::string(key) + ": expected a string (at byte " +
              std::to_string(v->offset) + ")";
        return false;
    }
    out = v->s;
    return true;
}

bool json_opt_int(const JsonValue* v, const char* key, long long& out, std::string& err) {
    if (!v) return true;
    if (v->type != JsonValue::Num || v->num != (double)(long long)v->num) {
        err = std::string(key) + ": expected an integer (at byte " +
              std::to_string(v->offset) + ")";
        return false;
    }
    if (v->num < 0 || v->num > 1e15) {
        err = std::string(key) + ": out of range (at byte " +
              std::to_string(v->offset) + ")";
        return false;
    }
    out = (long long)v->num;
    return true;
}

bool json_paths_array(const JsonValue* v, std::vector<std::string>& out, std::string& err) {
    if (!v) return true;
    if (v->type != JsonValue::Arr) {
        err = "paths: expected an array of strings (at byte " +
              std::to_string(v->offset) + ")";
        return false;
    }
    if (v->items.size() > 256) {
        err = "paths: more than 256 entries (at byte " + std::to_string(v->offset) + ")";
        return false;
    }
    for (const JsonValue& item : v->items) {
        if (item.type != JsonValue::Str) {
            err = "paths: expected a string (at byte " + std::to_string(item.offset) + ")";
            return false;
        }
        if (trim_text(item.s).empty()) {
            err = "paths: empty path (at byte " + std::to_string(item.offset) + ")";
            return false;
        }
        out.push_back(item.s);
    }
    return true;
}

bool search_template_parse_obj(const JsonValue& o, SearchTemplate& t, std::string& err) {
    if (o.type != JsonValue::Obj) {
        err = "template entry must be an object";
        return false;
    }
    if (!json_check_keys(o, {"name", "query", "kind", "limit", "min-size",
                             "older-than", "created", "paths"}, err))
        return false;
    const JsonValue* vn = o.find("name");
    const JsonValue* vq = o.find("query");
    if (!vn || !vq) {
        err = "template entry needs 'name' and 'query'";
        return false;
    }
    if (!json_opt_string(vn, "name", t.name, err) ||
        !json_opt_string(vq, "query", t.query, err))
        return false;
    t.name = trim_text(t.name);
    if (t.name.empty()) {
        err = "template name must not be empty";
        return false;
    }
    if (t.name.size() > 128) {
        err = "template name is longer than 128 characters";
        return false;
    }
    for (unsigned char c : t.name) {
        if (c < 0x20) {
            err = "template name contains a control character";
            return false;
        }
    }
    if (t.query.empty()) {
        err = "template \"" + t.name + "\": query must not be empty";
        return false;
    }
    if (!json_opt_string(o.find("kind"), "kind", t.kind, err) ||
        !json_opt_int(o.find("limit"), "limit", t.limit, err) ||
        !json_opt_int(o.find("older-than"), "older-than", t.older_than, err) ||
        !json_opt_int(o.find("created"), "created", t.created, err))
        return false;
    if (!t.kind.empty()) {
        bool wf = false, wd = false;
        if (!find_kind_from_arg(t.kind, wf, wd)) {
            err = "kind: expected files, folders or both (at byte " +
                  std::to_string(o.find("kind")->offset) + ")";
            return false;
        }
    }
    if (!json_opt_string(o.find("min-size"), "min-size", t.min_size, err)) return false;
    if (!t.min_size.empty()) {
        bool ok = false;
        parse_size(t.min_size, &ok);
        if (!ok) {
            err = "min-size: not a size (at byte " +
                  std::to_string(o.find("min-size")->offset) + ")";
            return false;
        }
    }
    if (!json_paths_array(o.find("paths"), t.paths, err)) return false;
    QueryError qe;
    if (!Query::compile(t.query, qe)) {
        err = "template \"" + t.name + "\": query error at offset " +
              std::to_string(qe.offset) + ": " + qe.message;
        return false;
    }
    return true;
}

const SearchTemplate* find_template_c(const std::vector<SearchTemplate>& list,
                                      const std::string& name) {
    for (const SearchTemplate& t : list)
        if (_stricmp(t.name.c_str(), name.c_str()) == 0) return &t;
    return nullptr;
}

bool search_templates_load(const std::string& path, std::vector<SearchTemplate>& out,
                           std::string& err) {
    out.clear();
    err.clear();
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        if (errno == ENOENT || GetLastError() == ERROR_FILE_NOT_FOUND) return true;
        err = "cannot read " + path + ": " + strerror(errno);
        return false;
    }
    std::string text;
    char buf[8192];
    size_t got = 0;
    while ((got = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, got);
    const bool rerr = ferror(f) != 0;
    fclose(f);
    if (rerr) {
        err = "cannot read " + path;
        return false;
    }
    JsonReader p(text);
    JsonValue root;
    if (!p.run(root)) {
        err = path + ": " + p.err();
        return false;
    }
    if (root.type != JsonValue::Obj) {
        err = path + ": top-level value must be an object";
        return false;
    }
    std::string perr;
    if (!json_check_keys(root, {"version", "templates"}, perr)) {
        err = path + ": " + perr;
        return false;
    }
    if (const JsonValue* v = root.find("version")) {
        long long ver = 0;
        if (!json_opt_int(v, "version", ver, perr) || ver != 1) {
            err = path + ": " + (perr.empty()
                                     ? "version: expected 1 (at byte " +
                                           std::to_string(v->offset) + ")"
                                     : perr);
            return false;
        }
    }
    const JsonValue* arr = root.find("templates");
    if (!arr) {
        err = path + ": missing required key 'templates'";
        return false;
    }
    if (arr->type != JsonValue::Arr) {
        err = path + ": templates: expected an array (at byte " +
              std::to_string(arr->offset) + ")";
        return false;
    }
    for (const JsonValue& item : arr->items) {
        SearchTemplate t;
        if (!search_template_parse_obj(item, t, perr)) {
            err = path + ": " + perr;
            return false;
        }
        if (find_template_c(out, t.name)) {
            err = path + ": duplicate template name \"" + t.name + "\"";
            return false;
        }
        out.push_back(std::move(t));
    }
    return true;
}

bool search_templates_save(const std::string& path, const std::vector<SearchTemplate>& list,
                           std::string& err) {
    const size_t cut = path.find_last_of("\\/");
    if (cut != std::string::npos && cut > 0)
        CreateDirectoryW(utf8_to_wide(path.substr(0, cut)).c_str(), nullptr);
    Json j;
    j.obj();
    j.key("version").v((long long)1);
    j.key("templates").arr();
    for (const SearchTemplate& t : list) {
        j.obj();
        j.key("name").v(t.name);
        j.key("query").v(t.query);
        if (!t.kind.empty()) j.key("kind").v(t.kind);
        if (t.limit >= 0) j.key("limit").v(t.limit);
        if (!t.min_size.empty()) j.key("min-size").v(t.min_size);
        if (t.older_than >= 0) j.key("older-than").v(t.older_than);
        if (t.created > 0) j.key("created").v(t.created);
        if (!t.paths.empty()) {
            j.key("paths").arr();
            for (const std::string& p : t.paths) j.v(p);
            j.end_arr();
        }
        j.end_obj();
    }
    j.end_arr();
    j.end_obj();
    j.out.push_back('\n');
    return runsettings_write_text(path, j.out, err);
}

bool search_template_file_write(const std::string& path, const SearchTemplate& t,
                                std::string& err) {
    const size_t cut = path.find_last_of("\\/");
    if (cut != std::string::npos && cut > 0)
        CreateDirectoryW(utf8_to_wide(path.substr(0, cut)).c_str(), nullptr);
    Json j;
    j.obj();
    j.key("version").v((long long)1);
    if (!t.name.empty()) j.key("name").v(t.name);
    if (!t.query.empty()) j.key("query").v(t.query);
    if (!t.kind.empty()) j.key("kind").v(t.kind);
    if (t.limit >= 0) j.key("limit").v(t.limit);
    if (!t.min_size.empty()) j.key("min-size").v(t.min_size);
    if (t.older_than >= 0) j.key("older-than").v(t.older_than);
    if (!t.paths.empty()) {
        j.key("paths").arr();
        for (const std::string& p : t.paths) j.v(p);
        j.end_arr();
    }
    j.end_obj();
    j.out.push_back('\n');
    return runsettings_write_text(path, j.out, err);
}

bool search_settings_parse_text(const std::string& text, SearchSettingsFile& out,
                                std::string& err) {
    out = SearchSettingsFile{};
    err.clear();
    JsonReader p(text);
    JsonValue root;
    if (!p.run(root)) {
        err = p.err();
        return false;
    }
    if (root.type != JsonValue::Obj) {
        err = "top-level value must be an object";
        return false;
    }
    if (!json_check_keys(root, {"version", "name", "template", "query", "glob",
                                "search", "kind", "limit", "min-size",
                                "older-than", "paths"}, err))
        return false;
    if (const JsonValue* v = root.find("version")) {
        long long ver = 0;
        if (!json_opt_int(v, "version", ver, err)) return false;
        if (ver != 1) {
            err = "version: expected 1 (at byte " + std::to_string(v->offset) + ")";
            return false;
        }
    }
    if (!json_opt_string(root.find("name"), "name", out.name, err) ||
        !json_opt_string(root.find("template"), "template", out.template_ref, err) ||
        !json_opt_string(root.find("query"), "query", out.query, err) ||
        !json_opt_string(root.find("glob"), "glob", out.glob, err) ||
        !json_opt_string(root.find("search"), "search", out.search, err) ||
        !json_opt_string(root.find("kind"), "kind", out.kind, err) ||
        !json_opt_int(root.find("limit"), "limit", out.limit, err) ||
        !json_opt_string(root.find("min-size"), "min-size", out.min_size, err) ||
        !json_opt_int(root.find("older-than"), "older-than", out.older_than, err))
        return false;
    out.name = trim_text(out.name);
    if (!out.kind.empty()) {
        bool wf = false, wd = false;
        if (!find_kind_from_arg(out.kind, wf, wd)) {
            err = "kind: expected files, folders or both (at byte " +
                  std::to_string(root.find("kind")->offset) + ")";
            return false;
        }
    }
    if (!out.min_size.empty()) {
        bool ok = false;
        parse_size(out.min_size, &ok);
        if (!ok) {
            err = "min-size: not a size (at byte " +
                  std::to_string(root.find("min-size")->offset) + ")";
            return false;
        }
    }
    int selectors = (!out.query.empty() ? 1 : 0) + (!out.glob.empty() ? 1 : 0) +
                    (!out.search.empty() ? 1 : 0);
    if (selectors > 1) {
        err = "give at most one of query, glob or search";
        return false;
    }
    if (!out.template_ref.empty() && selectors != 0) {
        err = "template cannot be combined with query/glob/search in the same settings file";
        return false;
    }
    if (!json_paths_array(root.find("paths"), out.paths, err)) return false;
    return true;
}

bool search_settings_load_file(const std::string& path, SearchSettingsFile& out,
                               std::string& err) {
    err.clear();
    FILE* f = fopen(path.c_str(), "rb");
    if (!f) {
        err = "cannot read " + path + ": " + strerror(errno);
        return false;
    }
    std::string text;
    char buf[8192];
    size_t got = 0;
    while ((got = fread(buf, 1, sizeof buf, f)) > 0) text.append(buf, got);
    const bool rerr = ferror(f) != 0;
    fclose(f);
    if (rerr) {
        err = "cannot read " + path;
        return false;
    }
    std::string perr;
    if (!search_settings_parse_text(text, out, perr)) {
        err = path + ": " + perr;
        return false;
    }
    return true;
}

void apply_template_defaults(const SearchTemplate& t, Args& fa) {
    if (!fa.has("query") && fa.get("name").empty() && !fa.has("search") &&
        !t.query.empty())
        fa.opt["query"].push_back(t.query);
    if (!fa.has("kind") && !t.kind.empty()) fa.opt["kind"].push_back(t.kind);
    if (!fa.has("limit") && t.limit >= 0) fa.opt["limit"].push_back(std::to_string(t.limit));
    if (!fa.has("min-size") && !t.min_size.empty()) fa.opt["min-size"].push_back(t.min_size);
    if (!fa.has("older-than") && t.older_than >= 0)
        fa.opt["older-than"].push_back(std::to_string(t.older_than));
    if (fa.path.empty() && !fa.has("targets") && !fa.has("targets-file") &&
        !fa.has("paths-file") && !fa.has("profile") && !fa.has("settings") &&
        !t.paths.empty()) {
        fa.path = utf8_to_wide(t.paths[0]);
        for (size_t k = 1; k < t.paths.size(); ++k) fa.opt["_extra"].push_back(t.paths[k]);
    }
}

int cmd_find(const Args& a_in) {
    // ---- templates and search-settings administration (row 156) ----
    if (a_in.has("list-templates")) {
        std::vector<SearchTemplate> list;
        std::string terr;
        const std::string store = search_templates_path();
        if (!search_templates_load(store, list, terr)) {
            fprintf(stderr, "error: %s\n", terr.c_str());
            return 2;
        }
        if (a_in.has("json")) {
            Json j;
            j.obj();
            j.key("store").v(store);
            j.key("count").v((unsigned long long)list.size());
            j.key("templates").arr();
            for (const SearchTemplate& t : list) {
                j.obj();
                j.key("name").v(t.name);
                j.key("query").v(t.query);
                if (!t.kind.empty()) j.key("kind").v(t.kind);
                if (t.limit >= 0) j.key("limit").v(t.limit);
                if (!t.min_size.empty()) j.key("min-size").v(t.min_size);
                if (t.older_than >= 0) j.key("older-than").v(t.older_than);
                if (t.created > 0) j.key("created").v(t.created);
                if (!t.paths.empty()) {
                    j.key("paths").arr();
                    for (const std::string& p : t.paths) j.v(p);
                    j.end_arr();
                }
                j.end_obj();
            }
            j.end_arr();
            j.end_obj();
            const std::string file = a_in.get("json");
            if (file.empty()) {
                printf("%s\n", j.out.c_str());
                return 0;
            }
            FILE* f = fopen(file.c_str(), "wb");
            if (!f) { fprintf(stderr, "error: cannot write %s\n", file.c_str()); return 1; }
            fwrite(j.out.data(), 1, j.out.size(), f);
            fclose(f);
            printf("Wrote %s (%zu bytes, %zu template(s))\n", file.c_str(), j.out.size(),
                   list.size());
            return 0;
        }
        printf("Search templates (%zu) in %s\n", list.size(), store.c_str());
        for (const SearchTemplate& t : list)
            printf("  %-24s %s\n", t.name.c_str(), t.query.c_str());
        if (list.empty()) printf("  (none)\n");
        return 0;
    }
    if (a_in.has("delete-template")) {
        if (read_only_mode(a_in)) return readonly_refuse("deleting search templates");
        if (restricted_mode(a_in)) return restricted_refuse("deleting search templates");
        const std::string name = trim_text(a_in.get("delete-template"));
        if (name.empty()) {
            fprintf(stderr, "error: --delete-template needs a template name\n");
            return 2;
        }
        std::vector<SearchTemplate> list;
        std::string terr;
        const std::string store = search_templates_path();
        if (!search_templates_load(store, list, terr)) {
            fprintf(stderr, "error: %s\n", terr.c_str());
            return 2;
        }
        bool removed = false;
        for (auto it = list.begin(); it != list.end(); ++it) {
            if (_stricmp(it->name.c_str(), name.c_str()) == 0) {
                list.erase(it);
                removed = true;
                break;
            }
        }
        if (!removed) {
            fprintf(stderr, "error: no search template named \"%s\"\n", name.c_str());
            return 1;
        }
        if (!search_templates_save(store, list, terr)) {
            fprintf(stderr, "error: %s\n", terr.c_str());
            return 1;
        }
        printf("Deleted search template \"%s\" (%s)\n", name.c_str(), store.c_str());
        return 0;
    }
    if (a_in.has("save-template")) {
        if (read_only_mode(a_in)) return readonly_refuse("saving search templates");
        if (restricted_mode(a_in)) return restricted_refuse("saving search templates");
        const std::string name = trim_text(a_in.get("save-template"));
        if (name.empty()) {
            fprintf(stderr, "error: --save-template needs a template name\n");
            return 2;
        }
        if (name.size() > 128) {
            fprintf(stderr, "error: template name is longer than 128 characters\n");
            return 2;
        }
        for (unsigned char c : name) {
            if (c < 0x20) {
                fprintf(stderr, "error: template name contains a control character\n");
                return 2;
            }
        }
        const std::string query = a_in.get("query");
        if (query.empty()) {
            fprintf(stderr, "error: --save-template needs --query EXPR\n");
            return 2;
        }
        QueryError qe;
        if (!Query::compile(query, qe)) {
            fprintf(stderr, "error: query error at offset %zu: %s\n", qe.offset,
                    qe.message.c_str());
            return 2;
        }
        SearchTemplate t;
        t.name = name;
        t.query = query;
        t.kind = a_in.get("kind");
        if (!t.kind.empty()) {
            bool wf = false, wd = false;
            if (!find_kind_from_arg(t.kind, wf, wd)) {
                fprintf(stderr, "error: --kind takes files, folders or both (got \"%s\")\n",
                        t.kind.c_str());
                return 2;
            }
        }
        if (a_in.has("limit")) {
            t.limit = a_in.num("limit", -1);
            if (t.limit < 0) {
                fprintf(stderr, "error: --limit must not be negative\n");
                return 2;
            }
        }
        if (a_in.has("min-size")) {
            t.min_size = a_in.get("min-size");
            bool ok = false;
            parse_size(t.min_size, &ok);
            if (!ok) {
                fprintf(stderr, "error: --min-size is not a size (got \"%s\")\n",
                        t.min_size.c_str());
                return 2;
            }
        }
        if (a_in.has("older-than")) {
            t.older_than = a_in.num("older-than", -1);
            if (t.older_than < 0) {
                fprintf(stderr, "error: --older-than must not be negative\n");
                return 2;
            }
        }
        if (!a_in.path.empty()) t.paths.push_back(wide_to_utf8(a_in.path));
        for (const std::string& e : a_in.all("_extra")) t.paths.push_back(e);
        t.created = (long long)time(nullptr);
        std::vector<SearchTemplate> list;
        std::string terr;
        const std::string store = search_templates_path();
        if (!search_templates_load(store, list, terr)) {
            fprintf(stderr, "error: %s\n", terr.c_str());
            return 2;
        }
        bool replaced = false;
        for (SearchTemplate& e : list) {
            if (_stricmp(e.name.c_str(), name.c_str()) == 0) {
                e = t;
                replaced = true;
                break;
            }
        }
        if (!replaced) list.push_back(t);
        if (!search_templates_save(store, list, terr)) {
            fprintf(stderr, "error: %s\n", terr.c_str());
            return 1;
        }
        printf("%s search template \"%s\" in %s\n", replaced ? "Updated" : "Saved",
               name.c_str(), store.c_str());
        if (a_in.has("search-settings")) {
            const std::string out_file = a_in.get("search-settings");
            if (out_file.empty()) {
                fprintf(stderr, "error: --search-settings needs an output file path\n");
                return 2;
            }
            std::string werr;
            if (!search_template_file_write(out_file, t, werr)) {
                fprintf(stderr, "error: %s\n", werr.c_str());
                return 1;
            }
            printf("Wrote %s (template settings file)\n", out_file.c_str());
        }
        return 0;
    }

    Args fa = a_in;
    // --search-settings FILE (input): replay a user-editable search-settings
    // document. Explicit CLI flags win; file paths are used only when no
    // target was given on the command line.
    if (a_in.has("search-settings")) {
        const std::string file = a_in.get("search-settings");
        if (file.empty()) {
            fprintf(stderr, "error: --search-settings needs a file path\n");
            return 2;
        }
        SearchSettingsFile ss;
        std::string serr;
        if (!search_settings_load_file(file, ss, serr)) {
            fprintf(stderr, "error: %s\n", serr.c_str());
            return 2;
        }
        SearchTemplate ref;
        bool have_ref = false;
        if (!ss.template_ref.empty()) {
            std::vector<SearchTemplate> list;
            std::string terr;
            if (!search_templates_load(search_templates_path(), list, terr)) {
                fprintf(stderr, "error: %s\n", terr.c_str());
                return 2;
            }
            const SearchTemplate* found = find_template_c(list, ss.template_ref);
            if (!found) {
                fprintf(stderr,
                        "error: search-settings %s: no stored template named \"%s\"\n",
                        file.c_str(), ss.template_ref.c_str());
                return 2;
            }
            ref = *found;
            have_ref = true;
        }
        const bool cli_selector = fa.has("query") || fa.has("search") ||
                                  !fa.get("name").empty();
        if (!cli_selector) {
            if (have_ref) apply_template_defaults(ref, fa);
            if (!fa.has("query") && fa.get("name").empty() && !fa.has("search")) {
                if (!ss.query.empty()) fa.opt["query"].push_back(ss.query);
                else if (!ss.glob.empty()) fa.opt["name"].push_back(ss.glob);
                else if (!ss.search.empty()) fa.opt["search"].push_back(ss.search);
            }
        }
        if (!fa.has("kind") && !ss.kind.empty()) fa.opt["kind"].push_back(ss.kind);
        if (!fa.has("limit") && ss.limit >= 0)
            fa.opt["limit"].push_back(std::to_string(ss.limit));
        if (!fa.has("min-size") && !ss.min_size.empty())
            fa.opt["min-size"].push_back(ss.min_size);
        if (!fa.has("older-than") && ss.older_than >= 0)
            fa.opt["older-than"].push_back(std::to_string(ss.older_than));
        if (!ss.paths.empty() && fa.path.empty() && !fa.has("targets") &&
            !fa.has("targets-file") && !fa.has("paths-file") && !fa.has("profile") &&
            !fa.has("settings")) {
            fa.path = utf8_to_wide(ss.paths[0]);
            for (size_t k = 1; k < ss.paths.size(); ++k)
                fa.opt["_extra"].push_back(ss.paths[k]);
        }
    }
    if (a_in.has("template")) {
        const std::string name = trim_text(a_in.get("template"));
        if (name.empty()) {
            fprintf(stderr, "error: --template needs a template name\n");
            return 2;
        }
        if (a_in.has("query") || a_in.has("search") || !a_in.get("name").empty()) {
            fprintf(stderr,
                    "error: --template and --query/--name/--search are different "
                    "selectors; give one\n");
            return 2;
        }
        std::vector<SearchTemplate> list;
        std::string terr;
        if (!search_templates_load(search_templates_path(), list, terr)) {
            fprintf(stderr, "error: %s\n", terr.c_str());
            return 2;
        }
        const SearchTemplate* found = find_template_c(list, name);
        if (!found) {
            fprintf(stderr,
                    "error: no search template named \"%s\" (see --list-templates)\n",
                    name.c_str());
            return 2;
        }
        apply_template_defaults(*found, fa);
    }
    const Args& a = fa;
    // find owns its own path check because --list-templates/--save-template/
    // --delete-template need no scan target; a template or search-settings
    // file may also carry the paths.
    if (a.path.empty() && !a.has("targets") && !a.has("targets-file") &&
        !a.has("paths-file") && !a.has("profile") && !a.has("settings")) {
        fprintf(stderr, "error: a path is required. Try `volundex help`.\n");
        return 1;
    }
    const bool json = a.has("json");
    std::string glob = a.get("name");
    bool has_query = a.has("query");
    const std::string search = a.get("search");
    const bool has_search = a.has("search");
    const bool has_content = a.has("content");
    const std::string content_term = a.get("content");
    std::string query_expr = a.get("query");
    if (has_search && search.empty()) {
        fprintf(stderr, "error: --search needs a search term\n");
        return 2;
    }
    if (has_content && content_term.empty()) {
        fprintf(stderr, "error: --content needs a search term\n");
        return 2;
    }
    if (has_content && (has_query || has_search || !glob.empty() || a.has("author") ||
                        a.has("title") || a.has("company") || a.has("camera") ||
                        a.has("software"))) {
        fprintf(stderr, "error: --content is its own search mode; combine it with --ext/--regex, "
                        "not --name/--query/--search/metadata flags\n");
        return 2;
    }
    if (has_query && has_search) {
        fprintf(stderr, "error: --search and --query are different search modes; give one\n");
        return 2;
    }
    if (has_query && a.has("kind")) {
        fprintf(stderr, "error: --kind applies to --name/--search; --query has its own kind: filter\n");
        return 2;
    }
    if (glob.empty() && !has_query && !has_search && !has_content) {
        // Metadata flags alone are a complete query (--author anna, ...).
        if (!(a.has("author") || a.has("company") || a.has("camera") ||
              a.has("software") || a.has("title"))) {
            fprintf(stderr, "error: --name GLOB, --query EXPR, --search TEXT, --content TEXT or a "
                            "metadata flag (--author/--title/--company/--camera/--software) is "
                            "required\n");
            return 1;
        }
    }
    // --kind files|folders|both (row 147). --search defaults to both (like the
    // basic search box); --name keeps its historical files-only default.
    bool want_files = true, want_dirs = false;
    if (has_search) want_dirs = true;
    if (a.has("kind")) {
        const std::string kr = a.get("kind");
        if (!find_kind_from_arg(kr, want_files, want_dirs)) {
            fprintf(stderr, "error: --kind takes files, folders or both (got \"%s\")\n", kr.c_str());
            return 2;
        }
    }
    if (!glob.empty() || has_search) {
        // --name matches the NAME component only. A pattern carrying a path
        // separator can never match, and an unclosed '[' is a malformed class;
        // both used to print "0 match(es)" with exit 0 - the silent-wrong-result
        // shape (final review R-09). char(92) is a backslash.
        const std::string pat = has_search ? search : glob;
        if (pat.find('/') != std::string::npos || pat.find((char)92) != std::string::npos) {
            fprintf(stderr, "error: %s matches the entry name only; a pattern with a path "
                            "separator can never match (got \"%s\")\n",
                    has_search ? "--search" : "--name", pat.c_str());
            return 2;
        }
        bool wild = has_search && pat.find('*') == std::string::npos &&
                    pat.find('?') == std::string::npos;
        if (!wild) {
            int open = 0;
            for (char c : pat) {
                if (c == '[') ++open;
                else if (c == ']' && open > 0) --open;
            }
            if (open != 0) {
                fprintf(stderr, "error: %s: unclosed '[' character class (got \"%s\")\n",
                        has_search ? "--search" : "--name", pat.c_str());
                return 2;
            }
        }
    }
    // Metadata flags fold into the same query engine as --query (author, title,
    // company, camera, software are compiled predicates in query.cpp), so the
    // CLI convenience flags cannot drift from the query language. A legacy
    // --name/--search and --min-size/--older-than are combined with AND.
    auto qesc = [](const std::string& s) {
        std::string o;
        for (char c : s) {
            if (c == '\\' || c == ' ' || c == ',' || c == '(' || c == ')') o += '\\';
            o += c;
        }
        return o;
    };
    std::vector<std::string> meta_terms;
    for (const char* key : {"author", "company", "camera", "software", "title"}) {
        if (!a.has(key)) continue;
        const std::string v = a.get(key);
        if (v.empty()) {
            fprintf(stderr, "error: --%s needs a value\n", key);
            return 2;
        }
        meta_terms.push_back(std::string(key) + "~" + qesc(v));
    }
    if (!meta_terms.empty()) {
        std::vector<std::string> parts;
        if (has_query) {
            parts.push_back("(" + query_expr + ")");
        } else if (has_search || !glob.empty()) {
            if (has_search) {
                const bool globish = search.find('*') != std::string::npos ||
                                     search.find('?') != std::string::npos;
                parts.push_back(std::string(globish ? "name:glob:" : "name~") + qesc(search));
            } else {
                parts.push_back("name:glob:" + qesc(glob));
            }
            if (!want_files) parts.push_back("kind:=dir");
            else if (!want_dirs) parts.push_back("kind:=file");
            const long long ms = a.num("min-size", 0);
            if (a.has("min-size") && ms > 0) parts.push_back("size:>=" + std::to_string(ms));
            const long long ot = a.num("older-than", 0);
            if (a.has("older-than") && ot > 0) parts.push_back("age:>" + std::to_string(ot) + "d");
        }
        for (const auto& t : meta_terms) parts.push_back(t);
        query_expr.clear();
        for (size_t k = 0; k < parts.size(); ++k) {
            if (k) query_expr += ' ';
            query_expr += parts[k];
        }
        has_query = true;
    }
    Tree tree;
    ScanResult res;
    ScanStats st;
    std::string err;
    Args scan_args = a;
    if (json) scan_args.opt["quiet"].push_back("");
    if (!do_scan(scan_args, tree, res, st, err)) { fprintf(stderr, "error: %s\n", err.c_str()); return scan_fail_code(err); }
    size_t limit = (size_t)a.num("limit", 200);
    auto emit_json = [&](const std::string& label, const std::vector<FindHit>& hits, bool truncated) {
        const std::string doc = find_result_json(tree, label, hits, truncated);
        const std::string file = a.get("json");
        if (file.empty()) {
            printf("%s\n", doc.c_str());
            return 0;
        }
        FILE* f = fopen(file.c_str(), "wb");
        if (!f) { fprintf(stderr, "error: cannot write %s\n", file.c_str()); return 1; }
        fwrite(doc.data(), 1, doc.size(), f);
        fclose(f);
        printf("Wrote %s (%zu bytes, %zu result(s))\n", file.c_str(), doc.size(), hits.size());
        return 0;
    };

    // Bounded content search (parity row 150) over the scanned files:
    // drives the same ContentSearch the HTTP /content route uses, with the
    // plain-text/HTML/OOXML/PDF/ZIP/ODF/gzip extractors and its byte/time caps.
    if (has_content) {
        ContentOptions co;
        const std::string root_s = tree.path_of(tree.root);
        co.root = root_s;
        co.query = content_term;
        co.regex = a.has("regex");
        co.limit = (size_t)std::clamp<long long>(a.num("limit", 100), 1, 200);
        for (const std::string& csv : a.all("ext")) {
            size_t i = 0;
            while (i <= csv.size()) {
                const size_t c = csv.find(',', i);
                std::string tok = csv.substr(i, c == std::string::npos ? std::string::npos : c - i);
                const size_t b = tok.find_first_not_of(" \t");
                const size_t e = tok.find_last_not_of(" \t");
                tok = b == std::string::npos ? std::string() : tok.substr(b, e - b + 1);
                if (!tok.empty() && tok[0] == '.') tok.erase(0, 1);
                if (!tok.empty()) co.exts.push_back(tok);
                if (c == std::string::npos) break;
                i = c + 1;
            }
        }
        ContentSearch cs;
        std::string cerr;
        if (!cs.init(co, cerr)) {
            fprintf(stderr, "error: %s\n", cerr.c_str());
            return 2;
        }
        for (uint32_t i = 0; i < tree.nodes.size(); ++i) {
            if (cs.res.matches >= co.limit) { cs.res.truncated = true; break; }
            if (cs.budget_exhausted()) break;
            const Node& n = tree.nodes[i];
            if (n.is_dir() || n.size == 0) continue;
            if (n.flags & NF_HARDLINK) continue;
            const std::string p = tree.path_of(i);
            if (!content_path_inside_root(p, root_s)) continue;
            cs.scan_file(p, n.size, n.mtime);
        }
        if (json) {
            Json j;
            j.obj();
            j.key("root").v(root_s);
            j.key("query").v(co.query);
            j.key("regex").v(co.regex);
            j.key("results").arr();
            for (const auto& r : cs.res.rows) {
                j.obj();
                j.key("path").v(r.path);
                j.key("size").v((unsigned long long)r.size);
                j.key("mtime").v((long long)r.mtime);
                j.key("skipped").v(r.skipped);
                if (r.skipped) {
                    j.key("reason").v(r.reason);
                } else {
                    j.key("offset").v((unsigned long long)r.offset);
                    j.key("excerpt").v(r.excerpt);
                    if (r.partial) j.key("partial").v(true);
                }
                j.end_obj();
            }
            j.end_arr();
            j.key("matches").v((unsigned long long)cs.res.matches);
            j.key("files_seen").v((unsigned long long)cs.res.files_seen);
            j.key("files_read").v((unsigned long long)cs.res.files_read);
            j.key("truncated").v(cs.res.truncated);
            j.key("budget_exhausted").v(cs.res.budget_exhausted);
            j.end_obj();
            const std::string file = a.get("json");
            if (file.empty()) { printf("%s\n", j.out.c_str()); return 0; }
            FILE* f = fopen(file.c_str(), "wb");
            if (!f) { fprintf(stderr, "error: cannot write %s\n", file.c_str()); return 1; }
            fwrite(j.out.data(), 1, j.out.size(), f);
            fclose(f);
            printf("Wrote %s (%zu bytes, %zu match(es))\n", file.c_str(), j.out.size(),
                   cs.res.matches);
            return 0;
        }
        printf("\n");
        for (const auto& r : cs.res.rows) {
            if (r.skipped) {
                printf("  [skip] %s  (%s)\n", r.path.c_str(), r.reason.c_str());
            } else {
                printf("  %10s  %s  @%llu  %s\n", human_bytes(r.size).c_str(), r.path.c_str(),
                       (unsigned long long)r.offset, r.excerpt.c_str());
            }
        }
        if (cs.res.budget_exhausted) printf("  ... (budget exhausted)\n");
        if (cs.res.truncated) printf("  ... (limit reached)\n");
        printf("\n  %zu match(es) in %zu file(s) read\n\n", cs.res.matches, cs.res.files_read);
        return 0;
    }

    // The query language and the legacy flags share one engine, so a new
    // operator automatically works from the CLI and the API alike.
    if (has_query) {
        QueryError qe;
        std::unique_ptr<Query> q = Query::compile(query_expr, qe);
        if (!q) {
            fprintf(stderr, "error: query error at offset %zu: %s\n", qe.offset, qe.message.c_str());
            return 2;
        }
        std::vector<FindHit> hits;
        bool truncated = false;
        find_by_query(tree, *q, limit, hits, truncated);
        if (json) return emit_json(query_expr, hits, truncated);
        printf("\n");
        for (const FindHit& h : hits) {
            const std::string& p = h.path.empty() ? tree.path_of(h.id) : h.path;
            printf("  %10s  %s  %s\n", human_bytes(h.size).c_str(), iso8601(h.mtime).c_str(), p.c_str());
        }
        if (truncated) printf("  ... (limit reached)\n");
        printf("\n  %zu match(es)\n", hits.size());
        return 0;
    }

    // Basic search box mode (row 147): plain-text substring or glob over entry
    // names, files and/or folders, with the same limit/min-size/older-than
    // narrowing as --name.
    if (has_search) {
        const std::wstring term = utf8_to_wide(search);
        uint64_t min_size = (uint64_t)a.num("min-size", 0);
        long long older = a.num("older-than", 0);
        int64_t cutoff = (int64_t)time(nullptr) - older * 86400;
        size_t shown = 0;
        bool truncated = false;
        std::vector<FindHit> hits;
        if (!json) printf("\n");
        for (uint32_t i = 0; i < tree.nodes.size(); ++i) {
            if (i == tree.root) continue;
            const Node& n = tree.nodes[i];
            if (n.is_dir() && !want_dirs) continue;
            if (!n.is_dir() && !want_files) continue;
            if (!n.is_dir() && n.size < min_size) continue;
            if (older > 0 && n.last_change() > cutoff) continue;
            if (!basic_search_match(tree.name_of(i), term)) continue;
            if (shown >= limit) { truncated = true; if (!json) printf("  ... (limit reached)\n"); break; }
            ++shown;
            if (json) {
                FindHit h;
                h.id = i;
                h.name = wide_to_utf8(tree.name_of(i));
                h.path = tree.path_of(i);
                h.size = n.size;
                h.alloc = n.alloc;
                h.mtime = n.mtime;
                h.is_dir = n.is_dir();
                hits.push_back(std::move(h));
            } else {
                printf("  %10s  %s  %s\n", human_bytes(n.size).c_str(),
                       iso8601(n.mtime).c_str(), tree.path_of(i).c_str());
            }
        }
        if (json) return emit_json("search:" + search, hits, truncated);
        printf("\n  %zu match(es)\n\n", shown);
        return 0;
    }

    std::wstring g = utf8_to_wide(glob);
    uint64_t min_size = (uint64_t)a.num("min-size", 0);
    long long older = a.num("older-than", 0);
    int64_t cutoff = (int64_t)time(nullptr) - older * 86400;
    size_t shown = 0;
    bool truncated = false;
    std::vector<FindHit> legacy_hits;
    if (!json) printf("\n");
    for (uint32_t i = 0; i < tree.nodes.size(); ++i) {
        const Node& n = tree.nodes[i];
        if (i == tree.root) continue;
        if (n.is_dir() && !want_dirs) continue;
        if (!n.is_dir() && !want_files) continue;
        if (n.is_dir() && !want_files && !want_dirs) continue;
        if (!n.is_dir() && n.size < min_size) continue;
        if (older > 0 && n.last_change() > cutoff) continue;
        if (!match_glob(g, tree.name_of(i))) continue;
        if (shown >= limit) { truncated = true; if (!json) printf("  ... (limit reached)\n"); break; }
        ++shown;
        if (json) {
            FindHit h;
            h.id = i;
            h.name = wide_to_utf8(tree.name_of(i));
            h.path = tree.path_of(i);
            h.size = n.size;
            h.alloc = n.alloc;
            h.mtime = n.mtime;
            h.is_dir = n.is_dir();
            legacy_hits.push_back(std::move(h));
        } else {
            printf("  %10s  %s  %s\n", human_bytes(n.size).c_str(), iso8601(n.mtime).c_str(), tree.path_of(i).c_str());
        }
    }
    if (json) return emit_json("name:" + glob, legacy_hits, truncated);
    printf("\n  %zu match(es)\n\n", shown);
    return 0;
}

// `unique`: the counterpart of `dupes` - report the files that have no
// byte-for-byte twin anywhere in the tree. tree_apply_unique_only() does the
// filtering; this command is the reporting shell around it, and it stays
// read-only (nothing is deleted from disk).
int cmd_unique(const Args& a) {
    const bool json = a.has("json");
    Args quiet = a;
    if (json) quiet.opt["quiet"].push_back("");

    Tree tree;
    ScanResult res;
    ScanStats st;
    std::string err;
    if (!do_scan(quiet, tree, res, st, err)) { fprintf(stderr, "error: %s\n", err.c_str()); return scan_fail_code(err); }

    UniqueOnlyOptions uo;
    const long long mb = (long long)a.num("hash-budget-mb", 512);
    uo.hash_byte_budget = (uint64_t)std::max<long long>(0, mb) * 1024ull * 1024ull;
    uo.hash_file_cap = (size_t)std::max<long long>(0, (long long)a.num("hash-cap", 65536));

    bool exhausted = false;
    tree_apply_unique_only(tree, uo, &st, &exhausted);
    // No aggregate() here: the function rebuilds the arena and re-aggregates
    // itself, and aggregate() adds to the rollup rather than resetting it, so a
    // second call doubles every total (measured: 1 file / 21 B became 2 / 42).

    const uint64_t kept_files = tree.nodes.empty() ? 0 : tree.nodes[tree.root].files;
    const uint64_t kept_bytes = tree.nodes.empty() ? 0 : tree.nodes[tree.root].size;
    const uint64_t removed = res.files > kept_files ? res.files - kept_files : 0;
    const uint64_t freed   = res.bytes > kept_bytes ? res.bytes - kept_bytes : 0;

    if (json) {
        Json j;
        j.obj();
        j.key("root").v(tree.path_of(tree.root));
        j.key("engine").v(res.engine_used);
        j.key("scanned_files").v((unsigned long long)res.files);
        j.key("scanned_bytes").v((unsigned long long)res.bytes);
        j.key("unique_files").v((unsigned long long)kept_files);
        j.key("unique_bytes").v((unsigned long long)kept_bytes);
        j.key("duplicate_files").v((unsigned long long)removed);
        j.key("duplicate_bytes").v((unsigned long long)freed);
        j.key("budget_exhausted").v((unsigned long long)(exhausted ? 1 : 0));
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

    printf("scanned  %llu file(s), %s\n", (unsigned long long)res.files, human_bytes(res.bytes).c_str());
    printf("unique   %llu file(s), %s\n", (unsigned long long)kept_files, human_bytes(kept_bytes).c_str());
    printf("duplicate %llu file(s), %s (reported, never deleted)\n", (unsigned long long)removed,
           human_bytes(freed).c_str());
    if (exhausted)
        fprintf(stderr, "warning: the hashing budget ran out before the whole tree was proven; "
                        "files left unhashed are counted as unique\n");
    return 0;
}

int cmd_dupes(const Args& a) {
    // --json is the only thing allowed on stdout: the scan banner and the scan
    // summary would otherwise corrupt the document a fleet script parses.
    const bool json = a.has("json");
    Args quiet = a;
    if (json) quiet.opt["quiet"].push_back("");

    Tree tree;
    ScanResult res;
    ScanStats st;
    std::string err;
    if (!do_scan(quiet, tree, res, st, err)) { fprintf(stderr, "error: %s\n", err.c_str()); return scan_fail_code(err); }

    // --folders switches the subject from files to whole directories: identical
    // relative structure, identical file sizes and, unless --no-verify, the
    // same bytes. Read-only like the file path - groups are reported, never
    // acted on.
    if (a.has("folders")) {
        DupFolderOptions fo;
        fo.verify_content = !a.has("no-verify");
        fo.max_dirs = (size_t)std::max<long long>(0, (long long)a.num("max-dirs", 0));
        const long long fo_mb = (long long)a.num("max-hash-mb", 0);
        fo.max_hash_bytes = fo_mb > 0 ? (uint64_t)fo_mb * 1024ull * 1024ull : 0;
        fo.max_groups = (size_t)std::max<long long>(0, (long long)a.num("limit", 50));

        std::vector<DupFolderGroup> fgroups;
        DupFolderStats fstats;
        std::string ferr;
        if (!find_duplicate_folders(tree, fo, fgroups, &fstats, ferr)) {
            fprintf(stderr, "error: %s\n", ferr.c_str());
            return 1;
        }
        uint64_t fwasted = 0;
        for (const auto& g : fgroups) fwasted += g.wasted;

        if (json) {
            Json j;
            j.obj();
            j.key("root").v(tree.path_of(tree.root));
            j.key("engine").v(res.engine_used);
            j.key("verify_content").v((unsigned long long)(fo.verify_content ? 1 : 0));
            j.key("dirs_examined").v((unsigned long long)fstats.dirs_examined);
            j.key("bytes_hashed").v((unsigned long long)fstats.bytes_hashed);
            j.key("groups").arr();
            for (const auto& g : fgroups) {
                j.obj();
                j.key("files").v((unsigned long long)g.files);
                j.key("size").v((unsigned long long)g.size);
                j.key("members").v((unsigned long long)g.dirs.size());
                j.key("wasted").v((unsigned long long)g.wasted);
                j.key("content_verified").v((unsigned long long)(g.content_verified ? 1 : 0));
                j.key("paths").arr();
                for (const auto& p : g.paths) j.v(p);
                j.end_arr();
                j.end_obj();
            }
            j.end_arr();
            j.key("total_wasted").v((unsigned long long)fwasted);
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

        if (fgroups.empty()) {
            printf("no duplicate folders (%llu directories examined, %s hashed)\n",
                   (unsigned long long)fstats.dirs_examined, human_bytes(fstats.bytes_hashed).c_str());
            return 0;
        }
        for (const auto& g : fgroups) {
            printf("\n  %zu copies, %s each, %s wasted (%s)\n", g.dirs.size(),
                   human_bytes(g.size).c_str(), human_bytes(g.wasted).c_str(),
                   g.content_verified ? "bytes verified" : "structure only");
            for (const auto& p : g.paths) printf("        %s\n", p.c_str());
        }
        printf("\n%zu group(s), %s wasted across copies\n", fgroups.size(),
               human_bytes(fwasted).c_str());
        return 0;
    }

    DupOptions o;
    const std::string by = a.get("by", "content");
    // TreeSize's method codes and plain words are both accepted; the codes are
    // what its documentation uses (mm, mdn, mdd, nn, nw, mmn, mmdc).
    if (by == "content" || by == "mmdc") o.by = DupBy::content;
    else if (by == "name" || by == "nn") o.by = DupBy::name;
    else if (by == "size" || by == "mm") o.by = DupBy::size;
    else if (by == "size+name" || by == "mdn") o.by = DupBy::size_name;
    else if (by == "size+date" || by == "mdd") o.by = DupBy::size_date;
    else if (by == "name-noext" || by == "nw") o.by = DupBy::name_noext;
    else if (by == "size+name+date" || by == "mmn") o.by = DupBy::size_name_date;
    else {
        fprintf(stderr,
                "error: --by %s: expected content, name, size, size+name, size+date, "
                "name-noext or size+name+date (or the codes mmdc, nn, mm, mdn, mdd, nw, mmn)\n",
                by.c_str());
        return 2;
    }

    // --keep keeps its shipped meaning: only newest and oldest mark a copy.
    const std::string keep = a.get("keep", "newest");
    o.keep = keep == "newest" ? DupKeep::newest
           : keep == "oldest" ? DupKeep::oldest
                              : DupKeep::none;
    o.min_size = (uint64_t)std::max<long long>(0, a.num("min-size", 1 << 20));
    o.max_groups = (size_t)std::max<long long>(0, a.num("limit", 50));
    for (const std::string& csv : a.all("only-ext")) parse_ext_list(csv, o.include_only.exts);
    // --exclude is already honoured by the scan, which is the cheap path: the
    // walker never descends into the subtree. Applying it to the candidates
    // again keeps the meaning for the engines that cannot, and for the paths a
    // scan-time exclusion would otherwise have removed from the totals.
    for (const std::string& e : a.all("exclude")) o.excludes.push_back(e);

    const auto groups = find_duplicates(tree, o);
    uint64_t wasted = 0, reclaim = 0;
    for (const auto& g : groups) {
        wasted += g.wasted;
        reclaim += g.reclaimable;
    }
    // The gap between the two is the space hardlinked names already share: the
    // bytes are counted once by the filesystem, however many names point at them.
    const uint64_t shared = wasted > reclaim ? wasted - reclaim : 0;

    if (json) {
        Json j;
        j.obj();
        j.key("root").v(tree.path_of(tree.root));
        j.key("engine").v(res.engine_used);
        j.key("by").v(by);
        j.key("keep").v(keep == "newest" || keep == "oldest" ? keep : "none");
        j.key("min_size").v((unsigned long long)o.min_size);
        j.key("groups").arr();
        for (const auto& g : groups) {
            j.obj();
            j.key("size").v((unsigned long long)g.size);
            j.key("members").v((unsigned long long)g.members);
            j.key("count").v((unsigned long long)g.files.size());
            j.key("total").v((unsigned long long)g.total);
            j.key("wasted").v((unsigned long long)g.wasted);
            j.key("reclaimable").v((unsigned long long)g.reclaimable);
            j.key("files").arr();
            for (const auto& f : g.files) {
                j.obj();
                j.key("path").v(f.path);
                j.key("size").v((unsigned long long)f.size);
                j.key("mtime").v((long long)f.mtime);
                j.key("keep").v(f.keep);
                j.key("links").v((unsigned long long)f.links);
                j.end_obj();
            }
            j.end_arr().end_obj();
        }
        j.end_arr();
        j.key("total_wasted").v((unsigned long long)wasted);
        j.key("total_reclaimable").v((unsigned long long)reclaim);
        j.key("total_shared").v((unsigned long long)shared);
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

    for (const auto& g : groups) {
        if (o.by == DupBy::name)
            printf("\n  %zu name(s), %s together, %s wasted\n", g.files.size(),
                   human_bytes(g.total).c_str(), human_bytes(g.wasted).c_str());
        else
            printf("\n  %s x %zu  = %s wasted\n", human_bytes(g.size).c_str(),
                   g.files.size(), human_bytes(g.wasted).c_str());
        // Which copy survives? find_duplicates() applies the same rule the CLI
        // always used (newest or oldest mtime, first copy wins a tie) and marks
        // the keeper rather than acting on it: Volundex stays read-only, and the
        // decision belongs to whoever reads the list.
        for (const auto& f : g.files) {
            if (o.keep == DupKeep::none) printf("        %s\n", f.path.c_str());
            else printf("   %s %s\n", f.keep ? "keep" : " dup", f.path.c_str());
        }
    }
    if (shared != 0)
        printf("\n  %zu group(s), %s wasted, %s reclaimable (%s held by hardlink aliases)\n\n",
               groups.size(), human_bytes(wasted).c_str(), human_bytes(reclaim).c_str(),
               human_bytes(shared).c_str());
    else
        printf("\n  %zu group(s), %s wasted, %s reclaimable\n\n", groups.size(),
               human_bytes(wasted).c_str(), human_bytes(reclaim).c_str());
    return 0;
}

} // namespace volundex::cli
