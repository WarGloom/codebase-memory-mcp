/* rust_cargo.c — Hand-rolled TOML subset parser for Cargo.toml.
 *
 * Recognises only the shapes we need (per RUST_LSP_FOLLOWUP §A3):
 *   - `[section]`, `[a.b.c]`, `[workspace]`, `[dependencies]`
 *   - `key = "string"`, `key = 'string'`, `key = [...]`,
 *     `key = { ... }`
 *   - `members = ["a", "b/c"]`
 *
 * Everything else (numbers, dates, deep tables, comments past EOL) is
 * skipped without error.
 */

#include "rust_cargo.h"
#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <ctype.h>

/* ── Tiny tokenizer ──────────────────────────────────────────── */

static int skip_ws_and_comment(const char* s, int len, int from) {
    while (from < len) {
        char c = s[from];
        if (c == ' ' || c == '\t' || c == '\n' || c == '\r') { from++; continue; }
        if (c == '#') {
            while (from < len && s[from] != '\n') from++;
            continue;
        }
        break;
    }
    return from;
}

static bool is_ident_char(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_' || c == '-';
}

/* Parse a bare key (ident-like). Stores arena-allocated copy in *out. */
static int parse_key(CBMArena* a, const char* s, int len, int from,
    const char** out) {
    int start = from;
    if (from < len && (s[from] == '"' || s[from] == '\'')) {
        char quote = s[from++];
        start = from;
        while (from < len && s[from] != quote) {
            if (quote == '"' && s[from] == '\\' && from + 1 < len) from += 2;
            else from++;
        }
        *out = cbm_arena_strndup(a, s + start, (size_t)(from - start));
        if (from < len) from++;
        return from;
    }
    while (from < len && is_ident_char(s[from])) from++;
    if (from > start) {
        *out = cbm_arena_strndup(a, s + start, (size_t)(from - start));
    }
    return from;
}

/* Parse a string literal (single or double quoted). */
static int parse_string(CBMArena* a, const char* s, int len, int from,
    const char** out) {
    if (from >= len) return from;
    char q = s[from];
    if (q != '"' && q != '\'') return from;
    from++;
    int start = from;
    while (from < len && s[from] != q) {
        if (s[from] == '\\' && from + 1 < len) from += 2;
        else from++;
    }
    *out = cbm_arena_strndup(a, s + start, (size_t)(from - start));
    if (from < len) from++;
    return from;
}

/* Skip a value (used for keys we don't care about). Handles strings,
 * arrays, inline tables, bare values. */
static int skip_value(const char* s, int len, int from) {
    from = skip_ws_and_comment(s, len, from);
    if (from >= len) return from;
    char c = s[from];
    if (c == '"' || c == '\'') {
        from++;
        while (from < len && s[from] != c) {
            if (s[from] == '\\' && from + 1 < len) from += 2;
            else from++;
        }
        if (from < len) from++;
        return from;
    }
    if (c == '[' || c == '{') {
        char open = c, close = (c == '[' ? ']' : '}');
        int depth = 1;
        from++;
        while (from < len && depth > 0) {
            char d = s[from];
            if (d == '"' || d == '\'') {
                from++;
                while (from < len && s[from] != d) {
                    if (s[from] == '\\' && from + 1 < len) from += 2;
                    else from++;
                }
                if (from < len) from++;
                continue;
            }
            if (d == open) depth++;
            else if (d == close) depth--;
            from++;
        }
        return from;
    }
    /* Bare value: skip to end of line. */
    while (from < len && s[from] != '\n' && s[from] != '#') from++;
    return from;
}

/* Parse `[section.path]` header — returns the section name as a flat
 * dotted string, e.g. "dependencies" or "workspace.dependencies". */
static int parse_section(CBMArena* a, const char* s, int len, int from,
    const char** out) {
    if (from >= len || s[from] != '[') return from;
    /* Skip leading `[` or `[[`. */
    bool array_of_tables = false;
    from++;
    if (from < len && s[from] == '[') { array_of_tables = true; from++; }
    int start = from;
    while (from < len && s[from] != ']') from++;
    *out = cbm_arena_strndup(a, s + start, (size_t)(from - start));
    /* Consume closing `]` (or `]]`). */
    if (from < len) from++;
    if (array_of_tables && from < len && s[from] == ']') from++;
    return from;
}

static int assignment_value(const char *s, int len, int from) {
    from = skip_ws_and_comment(s, len, from);
    return from < len && s[from] == '=' ? skip_ws_and_comment(s, len, from + 1) : -1;
}

static CBMCargoDep *add_dep(CBMCargoManifest *manifest, const char *name, bool catalog) {
    if (!name || manifest->dep_count == CBM_CARGO_MAX_DEPS) {
        return NULL;
    }
    CBMCargoDep *dep = &manifest->deps[manifest->dep_count++];
    *dep = (CBMCargoDep){.name = name, .workspace_catalog = catalog};
    return dep;
}

static int parse_dep_field(CBMArena *a, const char *s, int len, int value, const char *key,
                            CBMCargoDep *dep, bool in_inline_table) {
    if (dep && key && strcmp(key, "path") == 0) {
        int next = parse_string(a, s, len, value, &dep->path);
        if (next > value) {
            return next;
        }
    }
    if (dep && key && strcmp(key, "workspace") == 0 && len - value >= 4 &&
        memcmp(s + value, "true", 4) == 0 &&
        (value + 4 == len || isspace((unsigned char)s[value + 4]) ||
         strchr(",}#", s[value + 4]))) {
        dep->inherited = true;
        return value + 4;
    }
    if (in_inline_table && value < len && !strchr("\"'[{", s[value])) {
        /* The generic bare-value skipper consumes the whole line. In an
         * inline table another dependency field may follow the comma. */
        while (value < len && !strchr(",}#\n\r", s[value])) {
            value++;
        }
        return value;
    }
    return skip_value(s, len, value);
}

static int parse_dep_entry(CBMArena *a, const char *s, int len, int from,
                            CBMCargoManifest *manifest, bool catalog, CBMCargoDep *table_dep) {
    const char *name = NULL;
    int after_key = parse_key(a, s, len, from, &name);
    int at = skip_ws_and_comment(s, len, after_key);
    const char *field = name;
    CBMCargoDep *dep = table_dep;
    bool dotted = at < len && s[at] == '.';
    if (dotted) {
        at = parse_key(a, s, len, skip_ws_and_comment(s, len, at + 1), &field);
    }
    int value = assignment_value(s, len, at);
    if (value < 0 || !name) {
        return skip_value(s, len, from);
    }
    if (!table_dep) {
        if (dotted) {
            for (int i = 0; i < manifest->dep_count; i++) {
                CBMCargoDep *row = &manifest->deps[i];
                if (row->workspace_catalog == catalog && strcmp(row->name, name) == 0) {
                    dep = row;
                    break;
                }
            }
        }
        if (!dep) {
            dep = add_dep(manifest, name, catalog);
        }
    }
    if (table_dep || dotted) {
        return parse_dep_field(a, s, len, value, field, dep, false);
    }
    if (value >= len || s[value] != '{') {
        return skip_value(s, len, value);
    }
    value++;
    while ((value = skip_ws_and_comment(s, len, value)) < len && s[value] != '}') {
        if (s[value] == ',') {
            value++;
            continue;
        }
        field = NULL;
        int next = parse_key(a, s, len, value, &field);
        int subval = assignment_value(s, len, next);
        if (subval < 0 || !field) {
            return skip_value(s, len, value + 1);
        }
        value = parse_dep_field(a, s, len, subval, field, dep, true);
    }
    return value < len ? value + 1 : value;
}

static const char *dependency_section(const char *section, bool *catalog) {
    static const char *const groups[] = {
        "dependencies", "dev-dependencies", "build-dependencies",
    };
    *catalog = strncmp(section, "workspace.", 10) == 0;
    if (*catalog) {
        section += 10;
    }
    for (size_t i = 0; i < sizeof(groups) / sizeof(groups[0]); i++) {
        const char *group = groups[i];
        const char *start = section;
        if (strncmp(section, "target.", 7) == 0) {
            start = strstr(section, group);
            if (!start || start[-1] != '.') {
                continue;
            }
        }
        size_t n = strlen(group);
        if (strncmp(start, group, n) == 0 && (!start[n] || start[n] == '.')) {
            return start + n + (start[n] == '.');
        }
    }
    return NULL;
}

/* ── Section dispatcher ──────────────────────────────────────── */

static int parse_package_kv(CBMArena* a, const char* s, int len, int from,
    CBMCargoManifest* out) {
    from = skip_ws_and_comment(s, len, from);
    if (from >= len || s[from] == '[') return from;
    const char* key = NULL;
    from = parse_key(a, s, len, from, &key);
    from = skip_ws_and_comment(s, len, from);
    if (from < len && s[from] == '=') {
        from++;
        from = skip_ws_and_comment(s, len, from);
    }
    if (key && strcmp(key, "name") == 0) {
        from = parse_string(a, s, len, from, &out->package_name);
    } else if (key && strcmp(key, "version") == 0) {
        from = parse_string(a, s, len, from, &out->package_version);
    } else if (key && strcmp(key, "workspace") == 0) {
        from = parse_string(a, s, len, from, &out->package_workspace);
    } else {
        from = skip_value(s, len, from);
    }
    return from;
}

static int parse_workspace_kv(CBMArena* a, const char* s, int len, int from,
    CBMCargoManifest* out) {
    from = skip_ws_and_comment(s, len, from);
    if (from >= len || s[from] == '[') return from;
    out->is_workspace_root = true;
    const char* key = NULL;
    from = parse_key(a, s, len, from, &key);
    from = skip_ws_and_comment(s, len, from);
    if (from < len && s[from] == '=') {
        from++;
        from = skip_ws_and_comment(s, len, from);
    }
    if (key && strcmp(key, "members") == 0 && from < len && s[from] == '[') {
        from++;
        while (from < len && s[from] != ']') {
            from = skip_ws_and_comment(s, len, from);
            if (from < len && (s[from] == '"' || s[from] == '\'')) {
                const char* mem = NULL;
                from = parse_string(a, s, len, from, &mem);
                if (mem && out->member_count < CBM_CARGO_MAX_MEMBERS) {
                    /* Derive a member NAME from the path's last segment. */
                    const char* last = mem;
                    for (const char* p = mem; *p; p++) {
                        if (*p == '/') last = p + 1;
                    }
                    out->members[out->member_count].member_name = last;
                    out->members[out->member_count].member_path = mem;
                    out->member_count++;
                }
            } else if (from < len && s[from] != ']') {
                from++;
            }
            from = skip_ws_and_comment(s, len, from);
            if (from < len && s[from] == ',') from++;
            from = skip_ws_and_comment(s, len, from);
        }
        if (from < len) from++;  /* consume `]` */
    } else {
        from = skip_value(s, len, from);
    }
    return from;
}

void cbm_cargo_parse(CBMArena* arena, const char* src, int src_len,
    CBMCargoManifest* out) {
    if (!arena || !src || !out) return;
    memset(out, 0, sizeof(*out));
    if (src_len <= 0) src_len = (int)strlen(src);

    int from = 0;
    /* Default: pre-header content treated as [package]. */
    const char* section = "package";
    const char *dep_section = NULL;
    bool catalog = false;
    CBMCargoDep *table_dep = NULL;

    while (from < src_len) {
        from = skip_ws_and_comment(src, src_len, from);
        if (from >= src_len) break;
        if (src[from] == '[') {
            const char* hdr = NULL;
            from = parse_section(arena, src, src_len, from, &hdr);
            section = hdr ? hdr : "";
            dep_section = dependency_section(section, &catalog);
            table_dep = NULL;
            if (strcmp(section, "workspace") == 0 || (dep_section && catalog)) {
                out->is_workspace_root = true;
            }
            if (dep_section && dep_section[0]) {
                const char *name = NULL;
                int n = (int)strlen(dep_section);
                if (parse_key(arena, dep_section, n, 0, &name) == n) {
                    table_dep = add_dep(out, name, catalog);
                }
            }
            continue;
        }
        if (!section) {
            from = skip_value(src, src_len, from);
            continue;
        }
        if (strcmp(section, "package") == 0) {
            from = parse_package_kv(arena, src, src_len, from, out);
        } else if (strcmp(section, "workspace") == 0) {
            from = parse_workspace_kv(arena, src, src_len, from, out);
        } else if (strcmp(section, "lib") == 0) {
            const char *key = NULL;
            int at = parse_key(arena, src, src_len, from, &key);
            int value = assignment_value(src, src_len, at);
            int next = key && value >= 0 && strcmp(key, "path") == 0
                           ? parse_string(arena, src, src_len, value, &out->lib_path)
                           : from;
            from = next > from ? next : skip_value(src, src_len, from);
        } else if (dep_section && (!dep_section[0] || table_dep)) {
            from = parse_dep_entry(arena, src, src_len, from, out, catalog, table_dep);
        } else {
            /* Section we don't care about — skip the line. */
            while (from < src_len && src[from] != '\n' && src[from] != '[') {
                from++;
            }
        }
    }
}

bool cbm_cargo_is_known_dep(const CBMCargoManifest* m, const char* head) {
    if (!m || !head) return false;
    for (int i = 0; i < m->dep_count; i++) {
        if (!m->deps[i].workspace_catalog && m->deps[i].name &&
            strcmp(m->deps[i].name, head) == 0) {
            return true;
        }
    }
    for (int i = 0; i < m->member_count; i++) {
        if (m->members[i].member_name &&
            strcmp(m->members[i].member_name, head) == 0) {
            return true;
        }
    }
    return false;
}

const CBMCargoMember* cbm_cargo_find_member(const CBMCargoManifest* m,
    const char* name) {
    if (!m || !name) return NULL;
    for (int i = 0; i < m->member_count; i++) {
        if (m->members[i].member_name &&
            strcmp(m->members[i].member_name, name) == 0) {
            return &m->members[i];
        }
    }
    return NULL;
}

typedef struct CBMCargoGraph {
    const char *project;
    const CBMCargoCrate *crates;
    int count;
    int **local_deps;
    unsigned char *reachable;
    size_t stride;
} CBMCargoGraph;

static bool cargo_reached(const unsigned char *row, int index) {
    return (row[index / 8] & (1U << (index % 8))) != 0;
}

static void cargo_mark_reached(unsigned char *row, int index) {
    row[index / 8] |= (unsigned char)(1U << (index % 8));
}

/* Normalize a Cargo path lexically. Paths name only indexed manifests and
 * need no filesystem traversal to resolve. */
const char *cbm_cargo_resolve_relative(CBMArena *arena, const char *directory,
                                       const char *path) {
    if (!path || !path[0] || path[0] == '/' || path[0] == '\\' || path[1] == ':') {
        return NULL;
    }
    char *joined = cbm_arena_sprintf(arena, "%s/%s", directory, path);
    if (!joined) {
        return NULL;
    }
    char *write = joined;
    for (char *read = joined; *read;) {
        read += strspn(read, "/\\");
        size_t length = strcspn(read, "/\\");
        if (!length) {
            break;
        }
        if (length == 2 && memcmp(read, "..", 2) == 0) {
            if (write == joined) {
                return NULL;
            }
            while (write > joined && write[-1] != '/') {
                write--;
            }
            if (write > joined) {
                write--;
            }
        } else if (!(length == 1 && *read == '.')) {
            if (write > joined) {
                *write++ = '/';
            }
            memmove(write, read, length);
            write += length;
        }
        read += length;
    }
    *write = '\0';
    return joined;
}

static bool cargo_prefix(const char *text, const char *prefix, char separator) {
    if (!text || !prefix) {
        return false;
    }
    size_t length = strlen(prefix);
    return !length || (strncmp(text, prefix, length) == 0 &&
                       (text[length] == separator || !text[length]));
}

static int cargo_crate_for_directory(const CBMCargoGraph *graph, const char *directory) {
    for (int i = 0; directory && i < graph->count; i++) {
        if (strcmp(graph->crates[i].directory, directory) == 0) {
            return i;
        }
    }
    return -1;
}

static const CBMCargoCrate *cargo_workspace(CBMArena *arena, const CBMCargoGraph *graph,
                                            const CBMCargoCrate *crate) {
    if (crate->manifest->package_workspace) {
        const char *directory = cbm_cargo_resolve_relative(arena, crate->directory,
                                                           crate->manifest->package_workspace);
        int index = cargo_crate_for_directory(graph, directory);
        return index >= 0 && graph->crates[index].manifest->is_workspace_root
                   ? &graph->crates[index]
                   : NULL;
    }
    const CBMCargoCrate *closest = NULL;
    for (int i = 0; i < graph->count; i++) {
        const CBMCargoCrate *candidate = &graph->crates[i];
        if (candidate->manifest->is_workspace_root &&
            cargo_prefix(crate->directory, candidate->directory, '/') &&
            (!closest || strlen(candidate->directory) > strlen(closest->directory))) {
            closest = candidate;
        }
    }
    return closest;
}

static const char *cargo_inherited_path(const CBMCargoCrate *workspace, const char *name) {
    for (int i = 0; workspace && i < workspace->manifest->dep_count; i++) {
        const CBMCargoDep *dep = &workspace->manifest->deps[i];
        if (dep->workspace_catalog && strcmp(dep->name, name) == 0) {
            return dep->path;
        }
    }
    return NULL;
}

bool cbm_cargo_build_graph(CBMArena *arena, CBMCargoManifest *root, const char *project,
                           const CBMCargoCrate *crates, int count) {
    if (!arena || !root || !project || !crates || count <= 0) {
        return false;
    }
    size_t stride = ((size_t)count + 7U) / 8U;
    if ((size_t)count > SIZE_MAX / stride || (size_t)count > SIZE_MAX / sizeof(int *)) {
        return false;
    }
    CBMCargoGraph *graph = cbm_arena_alloc(arena, sizeof(*graph));
    int **local_deps = cbm_arena_alloc(arena, (size_t)count * sizeof(*local_deps));
    int *queue = cbm_arena_alloc(arena, (size_t)count * sizeof(*queue));
    size_t reach_size = (size_t)count * stride;
    unsigned char *reachable = cbm_arena_alloc(arena, reach_size);
    if (!graph || !local_deps || !queue || !reachable) {
        return false;
    }
    *graph = (CBMCargoGraph){project, crates, count, local_deps, reachable, stride};
    memset(reachable, 0, reach_size);
    for (int i = 0; i < count; i++) {
        const CBMCargoCrate *crate = &crates[i];
        const CBMCargoManifest *manifest = crate->manifest;
        local_deps[i] = NULL;
        if (!manifest->package_name || !manifest->dep_count) {
            continue;
        }
        local_deps[i] = cbm_arena_alloc(arena, (size_t)manifest->dep_count * sizeof(int));
        if (!local_deps[i]) {
            return false;
        }
        const CBMCargoCrate *workspace = cargo_workspace(arena, graph, crate);
        for (int d = 0; d < manifest->dep_count; d++) {
            const CBMCargoDep *dep = &manifest->deps[d];
            const CBMCargoCrate *base = dep->inherited ? workspace : crate;
            const char *path = dep->inherited ? cargo_inherited_path(workspace, dep->name) : dep->path;
            const char *dir = base && !dep->workspace_catalog
                                  ? cbm_cargo_resolve_relative(arena, base->directory, path)
                                  : NULL;
            int target = cargo_crate_for_directory(graph, dir);
            local_deps[i][d] = target >= 0 && crates[target].manifest->package_name ? target : -1;
        }
    }
    /* Keep the closure immutable: resolution workers only consult it. A queue
     * visits each reachable crate once, including in a dependency cycle. */
    for (int source = 0; source < count; source++) {
        unsigned char *row = reachable + (size_t)source * stride;
        int queued = 1;
        cargo_mark_reached(row, source);
        queue[0] = source;
        for (int q = 0; q < queued; q++) {
            int current = queue[q];
            for (int d = 0; local_deps[current] && d < crates[current].manifest->dep_count; d++) {
                int target = local_deps[current][d];
                if (target >= 0 && !cargo_reached(row, target)) {
                    cargo_mark_reached(row, target);
                    queue[queued++] = target;
                }
            }
        }
    }
    root->graph = graph;
    return true;
}

bool cbm_cargo_project_qn(const CBMCargoManifest *manifest, const char *qn) {
    return manifest && manifest->graph && cargo_prefix(qn, manifest->graph->project, '.');
}

const CBMCargoCrate *cbm_cargo_crate_for_qn(const CBMCargoManifest *manifest, const char *qn) {
    const CBMCargoGraph *graph = manifest ? manifest->graph : NULL;
    const CBMCargoCrate *closest = NULL;
    for (int i = 0; graph && i < graph->count; i++) {
        const CBMCargoCrate *crate = &graph->crates[i];
        if (crate->manifest->package_name && cargo_prefix(qn, crate->qn, '.') &&
            (!closest || strlen(crate->qn) > strlen(closest->qn))) {
            closest = crate;
        }
    }
    return closest;
}

bool cbm_cargo_reachable_from(const CBMCargoManifest *manifest, const CBMCargoCrate *caller,
                              const char *target_qn) {
    if (!cbm_cargo_project_qn(manifest, target_qn)) {
        return true;
    }
    const CBMCargoCrate *target = cbm_cargo_crate_for_qn(manifest, target_qn);
    if (!caller || !target) {
        return false;
    }
    const CBMCargoGraph *graph = manifest->graph;
    size_t row = (size_t)(caller - graph->crates) * graph->stride;
    return cargo_reached(graph->reachable + row, (int)(target - graph->crates));
}

bool cbm_cargo_qn_reachable(const CBMCargoManifest *manifest, const char *caller_qn,
                            const char *target_qn) {
    return cbm_cargo_reachable_from(manifest, cbm_cargo_crate_for_qn(manifest, caller_qn),
                                    target_qn);
}

static bool cargo_alias_matches(const char *alias, const char *name, size_t name_len) {
    if (strlen(alias) != name_len) {
        return false;
    }
    for (size_t i = 0; i < name_len; i++) {
        if (alias[i] != name[i] && !(alias[i] == '-' && name[i] == '_')) {
            return false;
        }
    }
    return true;
}

const CBMCargoCrate *cbm_cargo_local_dependency(const CBMCargoManifest *manifest,
                                                const CBMCargoCrate *caller, const char *name,
                                                size_t name_len) {
    if (!manifest || !manifest->graph || !caller || !name) {
        return NULL;
    }
    const CBMCargoGraph *graph = manifest->graph;
    const int *deps = graph->local_deps[caller - graph->crates];
    int match = -1;
    for (int i = 0; deps && i < caller->manifest->dep_count; i++) {
        const CBMCargoDep *dep = &caller->manifest->deps[i];
        if (deps[i] >= 0 && cargo_alias_matches(dep->name, name, name_len)) {
            if (match >= 0 && match != deps[i]) {
                return NULL;
            }
            match = deps[i];
        }
    }
    return match >= 0 ? &graph->crates[match] : NULL;
}
