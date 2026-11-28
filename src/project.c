// project.c - Antimony project manifest (`sb.toml`), package path discovery,
// recursive `.sb` file discovery, and `sbc init` project scaffolding.
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "sb.h"
#include <ctype.h>
#include <errno.h>

#ifdef _WIN32
#include <direct.h>
#include <windows.h>
#define PATH_SEP_CHAR '\\'
#else
#include <dirent.h>
#include <limits.h>
#include <sys/stat.h>
#include <unistd.h>
#define PATH_SEP_CHAR '/'
#endif

static char *proj_strdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = xmalloc(n + 1);
    memcpy(p, s, n + 1);
    return p;
}

static bool file_exists_regular(const char *path) {
#ifdef _WIN32
    DWORD attr = GetFileAttributesA(path);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISREG(st.st_mode);
#endif
}

bool sb_is_directory(const char *path) {
    if (!path || !path[0]) return false;
#ifdef _WIN32
    DWORD attr = GetFileAttributesA(path);
    return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) != 0;
#else
    struct stat st;
    return stat(path, &st) == 0 && S_ISDIR(st.st_mode);
#endif
}

static bool mkdir_single(const char *path) {
    if (sb_is_directory(path)) return true;
#ifdef _WIN32
    return _mkdir(path) == 0 || errno == EEXIST;
#else
    return mkdir(path, 0755) == 0 || errno == EEXIST;
#endif
}

bool sb_mkdir_p(const char *path) {
    if (!path || !path[0]) return true;
    char tmp[1024];
    snprintf(tmp, sizeof(tmp), "%s", path);
    size_t len = strlen(tmp);
    while (len > 1 && (tmp[len - 1] == '/' || tmp[len - 1] == '\\')) {
        if (len == 3 && isalpha((unsigned char)tmp[0]) && tmp[1] == ':') break;
        tmp[--len] = '\0';
    }
    for (size_t i = 1; i < len; i++) {
        if (tmp[i] == '/' || tmp[i] == '\\') {
            if (i == 2 && isalpha((unsigned char)tmp[0]) && tmp[1] == ':') continue;
            char saved = tmp[i];
            tmp[i] = '\0';
            if (!mkdir_single(tmp)) return false;
            tmp[i] = saved;
        }
    }
    return mkdir_single(tmp);
}

static bool get_cwd_str(char *out, size_t cap) {
#ifdef _WIN32
    return _getcwd(out, (int)cap) != NULL;
#else
    return getcwd(out, cap) != NULL;
#endif
}

static bool is_abs_path(const char *p) {
    if (!p || !p[0]) return false;
    if (p[0] == '/' || p[0] == '\\') return true;
    if (isalpha((unsigned char)p[0]) && p[1] == ':') return true;
    return false;
}

static void join_path(const char *dir, const char *rel, char *out, size_t cap) {
    if (!rel || !rel[0]) {
        snprintf(out, cap, "%s", dir ? dir : "");
        return;
    }
    if (is_abs_path(rel) || !dir || !dir[0]) {
        snprintf(out, cap, "%s", rel);
        return;
    }
    size_t dlen = strlen(dir);
    char last = dir[dlen - 1];
    if (last == '/' || last == '\\') {
        snprintf(out, cap, "%s%s", dir, rel);
    } else {
        snprintf(out, cap, "%s%c%s", dir, PATH_SEP_CHAR, rel);
    }
}

static void canonicalize_path_best(const char *in, char *out, size_t cap) {
#ifdef _WIN32
    char full[1024];
    if (_fullpath(full, in, sizeof(full))) {
        snprintf(out, cap, "%s", full);
        return;
    }
#else
    char full[PATH_MAX];
    if (realpath(in, full)) {
        snprintf(out, cap, "%s", full);
        return;
    }
#endif
    snprintf(out, cap, "%s", in);
}

static bool parent_dir_of(const char *dir, char *out, size_t cap) {
    size_t len = strlen(dir);
    while (len > 1 && (dir[len - 1] == '/' || dir[len - 1] == '\\')) {
        if (len == 3 && isalpha((unsigned char)dir[0]) && dir[1] == ':') return false;
        len--;
    }
    if (len == 1 && (dir[0] == '/' || dir[0] == '\\')) return false;
    if (len == 2 && isalpha((unsigned char)dir[0]) && dir[1] == ':') return false;

    const char *last_sep = NULL;
    for (size_t i = 0; i < len; i++) {
        if (dir[i] == '/' || dir[i] == '\\') last_sep = dir + i;
    }
    if (!last_sep) return false;
    size_t plen = (size_t)(last_sep - dir);
    if (plen == 0) {
        out[0] = dir[0];
        out[1] = '\0';
        return true;
    }
    if (plen == 2 && isalpha((unsigned char)dir[0]) && dir[1] == ':') {
        plen = 3; // keep `C:\`
    }
    if (plen >= cap) plen = cap - 1;
    memcpy(out, dir, plen);
    out[plen] = '\0';
    return true;
}

static const char *base_name_of(const char *path) {
    size_t len = strlen(path);
    while (len > 1 && (path[len - 1] == '/' || path[len - 1] == '\\')) len--;
    const char *start = path;
    for (size_t i = 0; i < len; i++) {
        if (path[i] == '/' || path[i] == '\\') start = path + i + 1;
    }
    return start;
}

// ---------------------------------------------------------------------------
// Minimal TOML Parser for `sb.toml`
// ---------------------------------------------------------------------------

static const char *skip_ws(const char *p) {
    while (*p == ' ' || *p == '\t') p++;
    return p;
}

static bool parse_toml_string(const char **pp, char *out, size_t cap) {
    const char *p = skip_ws(*pp);
    if (*p != '"' && *p != '\'') return false;
    char q = *p++;
    size_t j = 0;
    while (*p && *p != q && *p != '\n' && *p != '\r') {
        char c = *p++;
        if (q == '"' && c == '\\' && *p) {
            char e = *p++;
            if (e == 'n') c = '\n';
            else if (e == 't') c = '\t';
            else if (e == 'r') c = '\r';
            else c = e;
        }
        if (j + 1 < cap) out[j++] = c;
    }
    if (*p != q) return false;
    p++;
    out[j] = '\0';
    *pp = p;
    return true;
}

static void parse_sb_toml(const char *text, SbProject *proj) {
    char section[64] = "";
    const char *p = text;
    if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) {
        p += 3;
    }

    while (*p) {
        const char *ls = p;
        while (*p && *p != '\n') p++;
        const char *le = p;
        if (*p == '\n') p++;
        while (le > ls && (le[-1] == '\r' || le[-1] == ' ' || le[-1] == '\t')) le--;

        size_t llen = (size_t)(le - ls);
        char line[1024];
        if (llen >= sizeof(line)) llen = sizeof(line) - 1;
        memcpy(line, ls, llen);
        line[llen] = '\0';

        const char *s = skip_ws(line);
        if (!*s || *s == '#') continue;

        if (*s == '[') {
            s++;
            const char *end = strchr(s, ']');
            if (!end) continue;
            size_t slen = (size_t)(end - s);
            if (slen >= sizeof(section)) slen = sizeof(section) - 1;
            memcpy(section, s, slen);
            section[slen] = '\0';
            continue;
        }

        const char *eq = strchr(s, '=');
        if (!eq) continue;
        const char *ke = eq;
        while (ke > s && (ke[-1] == ' ' || ke[-1] == '\t')) ke--;
        char key[128];
        size_t klen = (size_t)(ke - s);
        if (klen == 0 || klen >= sizeof(key)) continue;
        memcpy(key, s, klen);
        key[klen] = '\0';

        const char *val = skip_ws(eq + 1);

        if (strcmp(section, "package") == 0) {
            char sval[1024];
            if (!parse_toml_string(&val, sval, sizeof(sval))) continue;
            if (strcmp(key, "name") == 0) {
                snprintf(proj->name, sizeof(proj->name), "%s", sval);
            } else if (strcmp(key, "version") == 0) {
                snprintf(proj->version, sizeof(proj->version), "%s", sval);
            } else if (strcmp(key, "entry") == 0) {
                join_path(proj->root_dir, sval, proj->entry, sizeof(proj->entry));
            } else if (strcmp(key, "out") == 0) {
                join_path(proj->root_dir, sval, proj->out, sizeof(proj->out));
            } else if (strcmp(key, "test_dir") == 0) {
                join_path(proj->root_dir, sval, proj->test_dir, sizeof(proj->test_dir));
            }
        } else if (strcmp(section, "paths") == 0 && strcmp(key, "include") == 0) {
            if (*val == '[') {
                val++;
                while (*val) {
                    val = skip_ws(val);
                    if (*val == ']' || *val == '\0') break;
                    char item[1024];
                    if (parse_toml_string(&val, item, sizeof(item))) {
                        char joined[1024], canon[1024];
                        join_path(proj->root_dir, item, joined, sizeof(joined));
                        canonicalize_path_best(joined, canon, sizeof(canon));
                        vec_push(proj->include_dirs, proj_strdup(canon));
                    }
                    val = skip_ws(val);
                    if (*val == ',') val++;
                }
            }
        } else if (strcmp(section, "dependencies") == 0) {
            char dep_rel[1024];
            bool ok = false;
            if (*val == '"' || *val == '\'') {
                ok = parse_toml_string(&val, dep_rel, sizeof(dep_rel));
            } else if (*val == '{') {
                // Inline table: `{ path = "../mylib/src" }`
                const char *pk = strstr(val, "path");
                if (pk) {
                    const char *peq = strchr(pk, '=');
                    if (peq) {
                        const char *pv = peq + 1;
                        ok = parse_toml_string(&pv, dep_rel, sizeof(dep_rel));
                    }
                }
            }
            if (ok) {
                char joined[1024], canon[1024];
                join_path(proj->root_dir, dep_rel, joined, sizeof(joined));
                canonicalize_path_best(joined, canon, sizeof(canon));
                SbDep dep = {proj_strdup(key), proj_strdup(canon)};
                vec_push(proj->deps, dep);
            }
        }
    }
}

void sb_project_free(SbProject *proj) {
    if (!proj) return;
    for (int i = 0; i < proj->include_dirs.len; i++) free(proj->include_dirs.items[i]);
    free(proj->include_dirs.items);
    for (int i = 0; i < proj->deps.len; i++) {
        free(proj->deps.items[i].name);
        free(proj->deps.items[i].dir);
    }
    free(proj->deps.items);
    memset(proj, 0, sizeof(*proj));
}

bool sb_project_discover(const char *start_path_or_dir, SbProject *out) {
    memset(out, 0, sizeof(*out));
    char dir[1024];

    if (start_path_or_dir && start_path_or_dir[0]) {
        char canon[1024];
        canonicalize_path_best(start_path_or_dir, canon, sizeof(canon));
        if (sb_is_directory(canon)) {
            snprintf(dir, sizeof(dir), "%s", canon);
        } else {
            if (!parent_dir_of(canon, dir, sizeof(dir))) {
                if (!get_cwd_str(dir, sizeof(dir))) return false;
            }
        }
    } else {
        if (!get_cwd_str(dir, sizeof(dir))) return false;
    }

    for (int depth = 0; depth < 32; depth++) {
        char candidate[1024];
        join_path(dir, "sb.toml", candidate, sizeof(candidate));
        if (file_exists_regular(candidate)) {
            FILE *fp = fopen(candidate, "rb");
            if (!fp) return false;
            fseek(fp, 0, SEEK_END);
            long sz = ftell(fp);
            fseek(fp, 0, SEEK_SET);
            if (sz < 0) { fclose(fp); return false; }
            char *buf = xmalloc((size_t)sz + 1);
            if (sz > 0 && fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
                fclose(fp);
                free(buf);
                return false;
            }
            fclose(fp);
            buf[sz] = '\0';

            out->found = true;
            snprintf(out->root_dir, sizeof(out->root_dir), "%s", dir);
            snprintf(out->manifest_path, sizeof(out->manifest_path), "%s", candidate);
            // Defaults before parsing overrides
            snprintf(out->name, sizeof(out->name), "%s", base_name_of(dir));
            snprintf(out->version, sizeof(out->version), "0.1.0");
            join_path(dir, "src/main.sb", out->entry, sizeof(out->entry));
            join_path(dir, "tests", out->test_dir, sizeof(out->test_dir));

            parse_sb_toml(buf, out);
            free(buf);
            return true;
        }
        char parent[1024];
        if (!parent_dir_of(dir, parent, sizeof(parent))) break;
        if (strcmp(parent, dir) == 0) break;
        snprintf(dir, sizeof(dir), "%s", parent);
    }
    return false;
}

// ---------------------------------------------------------------------------
// Recursive `.sb` / `*_test.sb` Discovery
// ---------------------------------------------------------------------------

static bool should_skip_dir(const char *name) {
    return strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
           strcmp(name, ".git") == 0 || strcmp(name, "build") == 0 ||
           strcmp(name, "dist") == 0 || strcmp(name, "tmp") == 0 ||
           strcmp(name, "node_modules") == 0;
}

static bool matches_sb_filter(const char *name, bool only_tests) {
    size_t len = strlen(name);
    if (only_tests) {
        return len > 8 && sb_stricmp(name + len - 8, "_test.sb") == 0;
    }
    return len > 3 && sb_stricmp(name + len - 3, ".sb") == 0;
}

static int cmp_cstr_ptr(const void *a, const void *b) {
    const char *sa = *(const char *const *)a;
    const char *sb = *(const char *const *)b;
    return strcmp(sa, sb);
}

static void collect_sb_recursive(const char *dir, bool only_tests, StrVec *out_paths) {
#ifdef _WIN32
    char pattern[1040];
    join_path(dir, "*", pattern, sizeof(pattern));
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const char *name = fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (!should_skip_dir(name)) {
                char sub[1040];
                join_path(dir, name, sub, sizeof(sub));
                collect_sb_recursive(sub, only_tests, out_paths);
            }
        } else if (matches_sb_filter(name, only_tests)) {
            char full[1040];
            join_path(dir, name, full, sizeof(full));
            vec_push(*out_paths, intern(full, (int)strlen(full)));
        }
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        const char *name = ent->d_name;
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) continue;
        char full[1040];
        join_path(dir, name, full, sizeof(full));
        if (sb_is_directory(full)) {
            if (!should_skip_dir(name)) {
                collect_sb_recursive(full, only_tests, out_paths);
            }
        } else if (matches_sb_filter(name, only_tests)) {
            vec_push(*out_paths, intern(full, (int)strlen(full)));
        }
    }
    closedir(d);
#endif
}

void sb_collect_sb_files(const char *dir, bool only_tests, StrVec *out_paths) {
    if (!sb_is_directory(dir)) return;
    int before = out_paths->len;
    collect_sb_recursive(dir, only_tests, out_paths);
    if (out_paths->len - before > 1) {
        qsort(out_paths->items + before, (size_t)(out_paths->len - before), sizeof(const char *), cmp_cstr_ptr);
    }
}

// ---------------------------------------------------------------------------
// `sbc init [name]` Project Scaffolding
// ---------------------------------------------------------------------------

static bool write_text_file(const char *path, const char *content) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return false;
    size_t len = strlen(content);
    bool ok = (len == 0) || (fwrite(content, 1, len, fp) == len);
    fclose(fp);
    return ok;
}

int run_init_cmd(int argc, char **argv) {
    const char *target_name = NULL;
    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: sbc init [project-name]\n\n"
                   "Creates a new Antimony project with sb.toml, src/main.sb, and tests/main_test.sb.\n");
            return 0;
        } else if (argv[i][0] == '-') {
            die("unknown option '%s' for 'sbc init'", argv[i]);
        } else if (!target_name) {
            target_name = argv[i];
        } else {
            die("too many arguments for 'sbc init' (expected at most one project name)");
        }
    }

    char root[1024];
    char pkg_name[128];
    if (target_name) {
        snprintf(root, sizeof(root), "%s", target_name);
        snprintf(pkg_name, sizeof(pkg_name), "%s", base_name_of(target_name));
    } else {
        if (!get_cwd_str(root, sizeof(root))) die("cannot determine current directory");
        snprintf(pkg_name, sizeof(pkg_name), "%s", base_name_of(root));
    }
    if (!pkg_name[0]) snprintf(pkg_name, sizeof(pkg_name), "antimony_app");

    char toml_path[1040], src_dir[1040], tests_dir[1040], main_path[1040], test_path[1040], gitignore_path[1040];
    join_path(root, "sb.toml", toml_path, sizeof(toml_path));
    if (file_exists_regular(toml_path)) {
        die("'%s' already exists", toml_path);
    }

    join_path(root, "src", src_dir, sizeof(src_dir));
    join_path(root, "tests", tests_dir, sizeof(tests_dir));
    join_path(src_dir, "main.sb", main_path, sizeof(main_path));
    join_path(tests_dir, "main_test.sb", test_path, sizeof(test_path));
    join_path(root, ".gitignore", gitignore_path, sizeof(gitignore_path));

    if (!sb_mkdir_p(src_dir) || !sb_mkdir_p(tests_dir)) {
        die("failed to create project directories under '%s'", root);
    }

    char toml_buf[1024];
    snprintf(toml_buf, sizeof(toml_buf),
             "[package]\n"
             "name = \"%s\"\n"
             "version = \"0.1.0\"\n"
             "entry = \"src/main.sb\"\n"
             "test_dir = \"tests\"\n"
             "\n"
             "[paths]\n"
             "include = [\"src\"]\n"
             "\n"
             "[dependencies]\n",
             pkg_name);

    char main_buf[1024];
    snprintf(main_buf, sizeof(main_buf),
             "// %s - Antimony application entry point\n"
             "\n"
             "pub fn add(a: i64, b: i64): i64 {\n"
             "    return a + b\n"
             "}\n"
             "\n"
             "fn main() {\n"
             "    print(\"Hello from %s! 2 + 3 = {}\", add(2, 3))\n"
             "}\n",
             pkg_name, pkg_name);

    const char *test_buf =
        "import \"main.sb\"\n"
        "import \"std/testing.sb\"\n"
        "\n"
        "fn test_add() {\n"
        "    assert_eq(add(2, 3), i64(5), \"add positive\")\n"
        "    assert_eq(add(-4, 4), i64(0), \"add inverse\")\n"
        "}\n";

    const char *gitignore_buf =
        "*.exe\n"
        "*.out\n"
        "*.ll\n"
        "build/\n";

    if (!write_text_file(toml_path, toml_buf)) die("cannot write '%s'", toml_path);
    if (!write_text_file(main_path, main_buf)) die("cannot write '%s'", main_path);
    if (!write_text_file(test_path, test_buf)) die("cannot write '%s'", test_path);
    if (!file_exists_regular(gitignore_path)) {
        (void)write_text_file(gitignore_path, gitignore_buf);
    }

    printf("Created Antimony project '%s':\n", pkg_name);
    printf("  %s\n", toml_path);
    printf("  %s\n", main_path);
    printf("  %s\n", test_path);
    printf("\nNext steps:\n");
    if (target_name) printf("  cd %s\n", target_name);
    printf("  sbc run\n");
    printf("  sbc test\n");
    return 0;
}
