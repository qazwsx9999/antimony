// doc.c - Built-in API documentation generator (`sbc doc`) for Antimony.
//
// Parses `.sb` modules using the real lexer & parser, extracts leading `//`
// doc comments and opt-in `pub` visibility, groups methods with their receiver
// structs/enums, and emits either GitHub-Flavored Markdown or a self-contained
// offline HTML documentation site with instant symbol search.
#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#endif
#include "sb.h"
#include <ctype.h>

#ifdef _WIN32
#include <windows.h>
#define DOC_PATH_SEP '\\'
#else
#include <dirent.h>
#include <sys/stat.h>
#define DOC_PATH_SEP '/'
#endif

// ---------------------------------------------------------------------------
// String / Buffer Helpers
// ---------------------------------------------------------------------------

static char *doc_strdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = xmalloc(n + 1);
    memcpy(p, s, n + 1);
    return p;
}

static void db_str(Buf *b, const char *s) {
    if (s) buf_bytes(b, s, strlen(s));
}

static void db_printf(Buf *b, const char *fmt, ...) {
    char stack[512];
    va_list ap, ap2;
    va_start(ap, fmt);
    va_copy(ap2, ap);
    int n = vsnprintf(stack, sizeof(stack), fmt, ap);
    va_end(ap);
    if (n >= 0 && (size_t)n < sizeof(stack)) {
        buf_bytes(b, stack, (size_t)n);
    } else if (n > 0) {
        char *heap = xmalloc((size_t)n + 1);
        vsnprintf(heap, (size_t)n + 1, fmt, ap2);
        buf_bytes(b, heap, (size_t)n);
        free(heap);
    }
    va_end(ap2);
}

static void db_html_esc(Buf *b, const char *s) {
    if (!s) return;
    for (const char *p = s; *p; p++) {
        if (*p == '&') db_str(b, "&amp;");
        else if (*p == '<') db_str(b, "&lt;");
        else if (*p == '>') db_str(b, "&gt;");
        else if (*p == '"') db_str(b, "&quot;");
        else buf_u8(b, (uint8_t)*p);
    }
}

static void db_json_str(Buf *b, const char *s) {
    buf_u8(b, '"');
    if (s) {
        for (const unsigned char *p = (const unsigned char *)s; *p; p++) {
            unsigned char c = *p;
            if (c == '"') db_str(b, "\\\"");
            else if (c == '\\') db_str(b, "\\\\");
            else if (c == '\n') db_str(b, "\\n");
            else if (c == '\r') db_str(b, "\\r");
            else if (c == '\t') db_str(b, "\\t");
            else if (c < 0x20) db_printf(b, "\\u%04x", (unsigned)c);
            else buf_u8(b, c);
        }
    }
    buf_u8(b, '"');
}

// Render inline `backticks` as <code>...</code> inside HTML doc paragraphs.
static void db_html_doc(Buf *b, const char *doc) {
    if (!doc || !doc[0]) return;
    bool in_code = false;
    for (const char *p = doc; *p; p++) {
        if (*p == '`') {
            db_str(b, in_code ? "</code>" : "<code>");
            in_code = !in_code;
        } else if (*p == '\n') {
            db_str(b, "<br>");
        } else if (*p == '&') {
            db_str(b, "&amp;");
        } else if (*p == '<') {
            db_str(b, "&lt;");
        } else if (*p == '>') {
            db_str(b, "&gt;");
        } else {
            buf_u8(b, (uint8_t)*p);
        }
    }
    if (in_code) db_str(b, "</code>");
}

static char *read_file_text(const char *path) {
    FILE *fp = fopen(path, "rb");
    if (!fp) return NULL;
    fseek(fp, 0, SEEK_END);
    long sz = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    if (sz < 0) { fclose(fp); return NULL; }
    char *buf = xmalloc((size_t)sz + 1);
    if (sz > 0 && fread(buf, 1, (size_t)sz, fp) != (size_t)sz) {
        fclose(fp);
        free(buf);
        return NULL;
    }
    fclose(fp);
    buf[sz] = '\0';
    return buf;
}

static bool write_file_bytes(const char *path, const char *data, size_t len) {
    FILE *fp = fopen(path, "wb");
    if (!fp) return false;
    bool ok = (len == 0) || (fwrite(data, 1, len, fp) == len);
    fclose(fp);
    return ok;
}

static void file_stem(const char *path, char *out, size_t cap) {
    const char *s1 = strrchr(path, '/');
    const char *s2 = strrchr(path, '\\');
    const char *base = path;
    if (s1 && s1 + 1 > base) base = s1 + 1;
    if (s2 && s2 + 1 > base) base = s2 + 1;
    const char *dot = strrchr(base, '.');
    size_t len = dot ? (size_t)(dot - base) : strlen(base);
    if (len >= cap) len = cap - 1;
    memcpy(out, base, len);
    out[len] = '\0';
}

// ---------------------------------------------------------------------------
// Source Line Indexing & Leading `//` Doc Comment Extraction
// ---------------------------------------------------------------------------

typedef struct {
    const char *start;
    size_t len;
} SrcLine;

typedef struct {
    VEC(SrcLine) lines;
} LineIndex;

static void build_line_index(const char *src, LineIndex *idx) {
    memset(idx, 0, sizeof(*idx));
    const char *p = src;
    if ((unsigned char)p[0] == 0xEF && (unsigned char)p[1] == 0xBB && (unsigned char)p[2] == 0xBF) {
        p += 3;
    }
    while (*p) {
        const char *ls = p;
        while (*p && *p != '\n') p++;
        const char *le = p;
        if (le > ls && le[-1] == '\r') le--;
        SrcLine sl = {ls, (size_t)(le - ls)};
        vec_push(idx->lines, sl);
        if (*p == '\n') p++;
    }
}

static bool is_banner_line(const char *s, size_t len) {
    if (len < 3) return false;
    size_t punct = 0;
    for (size_t i = 0; i < len; i++) {
        if (s[i] == '=' || s[i] == '-' || s[i] == '*') punct++;
        else if (s[i] != ' ' && s[i] != '\t') return false;
    }
    return punct >= 3;
}

static bool parse_comment_line(SrcLine sl, const char **out_text, size_t *out_len) {
    const char *p = sl.start;
    const char *e = sl.start + sl.len;
    while (p < e && (*p == ' ' || *p == '\t')) p++;
    if (e - p < 2 || p[0] != '/' || p[1] != '/') return false;
    p += 2;
    if (p < e && *p == ' ') p++;
    while (e > p && (e[-1] == ' ' || e[-1] == '\t')) e--;
    *out_text = p;
    *out_len = (size_t)(e - p);
    return true;
}

// Extracts the contiguous `//` doc comment block immediately above 1-based `decl_line`.
static char *extract_doc_comment(const LineIndex *idx, int decl_line) {
    int cur = decl_line - 2; // 0-based index of line immediately before decl
    if (cur < 0 || cur >= idx->lines.len) return doc_strdup("");

    int first = cur;
    int count = 0;
    while (cur >= 0) {
        const char *txt = NULL;
        size_t tlen = 0;
        if (!parse_comment_line(idx->lines.items[cur], &txt, &tlen)) break;
        if (is_banner_line(txt, tlen)) break;
        first = cur;
        count++;
        cur--;
    }
    if (count == 0) return doc_strdup("");

    Buf b = {0};
    for (int i = first; i < first + count; i++) {
        const char *txt = NULL;
        size_t tlen = 0;
        parse_comment_line(idx->lines.items[i], &txt, &tlen);
        if (b.len > 0) buf_u8(&b, '\n');
        buf_bytes(&b, txt, tlen);
    }
    buf_u8(&b, '\0');
    return (char *)b.data;
}

// Extracts the top-of-file module header comment (lines 1..first non-comment line).
static char *extract_module_doc(const LineIndex *idx) {
    Buf b = {0};
    for (int i = 0; i < idx->lines.len && i < 16; i++) {
        const char *txt = NULL;
        size_t tlen = 0;
        if (!parse_comment_line(idx->lines.items[i], &txt, &tlen)) break;
        if (is_banner_line(txt, tlen)) continue;
        if (tlen == 0 && b.len == 0) continue;
        if (b.len > 0) buf_u8(&b, '\n');
        buf_bytes(&b, txt, tlen);
    }
    buf_u8(&b, '\0');
    return (char *)b.data;
}

// ---------------------------------------------------------------------------
// AST Signature Formatting
// ---------------------------------------------------------------------------

static void doc_fmt_type(Buf *b, Node *n) {
    if (n->decl_kind == DECL_SLICE) {
        db_str(b, n->is_const_slice ? "[]const " : "[]");
    } else if (n->decl_kind == DECL_ARRAY) {
        if (n->len_expr && n->len_expr->kind == N_INT) {
            db_printf(b, "[%lld]", (long long)n->len_expr->cval);
        } else {
            db_str(b, "[..]");
        }
    }
    for (int i = n->ptr_depth - 1; i >= 0; i--) {
        if ((n->ptr_const_mask >> i) & 1u) db_str(b, "*const ");
        else db_str(b, "*");
    }
    db_str(b, n->type_name ? n->type_name : "?");
}

static void doc_fmt_tparams(Buf *b, const StrVec *tp) {
    if (tp->len == 0) return;
    db_str(b, "[");
    for (int i = 0; i < tp->len; i++) {
        if (i > 0) db_str(b, ", ");
        db_str(b, tp->items[i]);
    }
    db_str(b, "]");
}

static void doc_fmt_fn(Buf *b, Node *d) {
    if (d->is_pub) db_str(b, "pub ");
    else if (d->is_priv) db_str(b, "priv ");
    if (d->is_extern) {
        db_str(b, "extern ");
        if (d->dll_name) db_printf(b, "\"%s\" ", d->dll_name);
    }
    db_str(b, "fn ");
    int start_param = 0;
    if (d->name2 && d->list.len > 0) {
        Node *r = d->list.items[0];
        db_printf(b, "(%s: ", r->name ? r->name : "self");
        doc_fmt_type(b, r);
        db_printf(b, ") %s", d->name2);
        start_param = 1;
    } else {
        db_str(b, d->name ? d->name : "<fn>");
    }
    doc_fmt_tparams(b, &d->tparams);
    db_str(b, "(");
    for (int i = start_param; i < d->list.len; i++) {
        if (i > start_param) db_str(b, ", ");
        Node *p = d->list.items[i];
        db_str(b, p->name ? p->name : "_");
        if (p->decl_kind == DECL_SLICE) {
            db_str(b, "[]: ");
            if (p->is_const_slice) db_str(b, "const ");
            for (int k = p->ptr_depth - 1; k >= 0; k--) {
                db_str(b, ((p->ptr_const_mask >> k) & 1u) ? "*const " : "*");
            }
            db_str(b, p->type_name ? p->type_name : "?");
        } else {
            db_str(b, ": ");
            doc_fmt_type(b, p);
        }
    }
    db_str(b, ")");
    if (d->type_name) {
        db_str(b, ": ");
        doc_fmt_type(b, d);
    }
}

static void doc_base_type_name(const char *tname, char *out, size_t cap) {
    if (!tname) { out[0] = '\0'; return; }
    size_t i = 0;
    while (tname[i] && tname[i] != '[' && i + 1 < cap) {
        out[i] = tname[i];
        i++;
    }
    out[i] = '\0';
}

// ---------------------------------------------------------------------------
// Extracted Module Documentation Model
// ---------------------------------------------------------------------------

typedef enum {
    DK_CONST,
    DK_TYPE_ALIAS,
    DK_STRUCT,
    DK_ENUM,
    DK_FN,
    DK_METHOD,
    DK_VAR
} DocKind;

typedef struct {
    DocKind kind;
    char *name;
    char *recv_type; // DK_METHOD only
    char *sig;
    char *doc;
    int line;
    bool is_pub;
} DocItem;

typedef struct {
    char *mod_name;      // e.g. "vec"
    char *display_path;  // e.g. "std/vec.sb"
    char *mod_doc;
    VEC(DocItem) items;
} DocModule;

static void free_doc_module(DocModule *m) {
    free(m->mod_name);
    free(m->display_path);
    free(m->mod_doc);
    for (int i = 0; i < m->items.len; i++) {
        free(m->items.items[i].name);
        free(m->items.items[i].recv_type);
        free(m->items.items[i].sig);
        free(m->items.items[i].doc);
    }
    free(m->items.items);
}

static bool extract_doc_module(const char *filepath, bool include_private, DocModule *out) {
    memset(out, 0, sizeof(*out));
    char *src = read_file_text(filepath);
    if (!src) return false;

    reset_source_files();
    register_source_file(intern(filepath, (int)strlen(filepath)), src);

    NodeVec decls = {0};
    SbErrorCapture cap = {0};
    jmp_buf env;
    sb_error_begin(&env, &cap);
    if (setjmp(env) == 0) {
        int ntoks = 0;
        Token *toks = lex(src, &ntoks);
        decls = parse(toks, ntoks);
        free(toks);
    }
    sb_error_end();

    if (cap.has_error) {
        fprintf(stderr, "sbc doc: warning: skipping '%s' (%s:%d:%d: %s)\n",
                filepath, cap.filename, cap.pos.line, cap.pos.col, cap.message);
        free(decls.items);
        free(src);
        return false;
    }

    LineIndex lidx = {0};
    build_line_index(src, &lidx);

    char stem[128];
    file_stem(filepath, stem, sizeof(stem));
    out->mod_name = doc_strdup(stem);
    out->display_path = doc_strdup(filepath);
    out->mod_doc = extract_module_doc(&lidx);

    // Respect Antimony's opt-in `pub` visibility: if any top-level decl is `pub`,
    // non-`pub` declarations are module-private.
    bool has_pub = false;
    for (int i = 0; i < decls.len; i++) {
        if (decls.items[i]->is_pub) { has_pub = true; break; }
    }

    for (int i = 0; i < decls.len; i++) {
        Node *d = decls.items[i];
        if (d->kind == N_IMPORT) continue;
        bool is_priv = d->is_priv || (has_pub && !d->is_pub);
        if (is_priv && !include_private) continue;

        DocItem it = {0};
        it.line = d->pos.line;
        it.is_pub = d->is_pub;
        it.doc = extract_doc_comment(&lidx, d->pos.line);
        Buf sig = {0};

        if (d->kind == N_CONST) {
            it.kind = DK_CONST;
            it.name = doc_strdup(d->name);
            if (d->is_pub) db_str(&sig, "pub ");
            db_printf(&sig, "const %s", d->name);
            if (d->type_name) {
                db_str(&sig, ": ");
                doc_fmt_type(&sig, d);
            }
            if (d->rhs && d->rhs->kind == N_INT) {
                db_printf(&sig, " = %lld", (long long)d->rhs->cval);
            } else if (d->rhs && d->rhs->kind == N_FLOAT) {
                db_printf(&sig, " = %.15g", d->rhs->fval);
            }
        } else if (d->kind == N_TYPE_ALIAS) {
            it.kind = DK_TYPE_ALIAS;
            it.name = doc_strdup(d->name);
            if (d->is_pub) db_str(&sig, "pub ");
            db_printf(&sig, "type %s = ", d->name);
            doc_fmt_type(&sig, d);
        } else if (d->kind == N_STRUCT) {
            it.kind = DK_STRUCT;
            it.name = doc_strdup(d->name);
            if (d->is_pub) db_str(&sig, "pub ");
            db_printf(&sig, "struct %s", d->name);
            doc_fmt_tparams(&sig, &d->tparams);
            db_str(&sig, " {");
            for (int k = 0; k < d->list.len; k++) {
                Node *f = d->list.items[k];
                db_printf(&sig, "\n    %s", f->name);
                if (f->decl_kind == DECL_ARRAY) {
                    if (f->len_expr && f->len_expr->kind == N_INT) {
                        db_printf(&sig, "[%lld]", (long long)f->len_expr->cval);
                    } else {
                        db_str(&sig, "[..]");
                    }
                    db_str(&sig, ": ");
                    for (int p = f->ptr_depth - 1; p >= 0; p--) {
                        db_str(&sig, ((f->ptr_const_mask >> p) & 1u) ? "*const " : "*");
                    }
                    db_str(&sig, f->type_name ? f->type_name : "?");
                } else {
                    db_str(&sig, ": ");
                    doc_fmt_type(&sig, f);
                }
            }
            db_str(&sig, "\n}");
        } else if (d->kind == N_ENUM) {
            it.kind = DK_ENUM;
            it.name = doc_strdup(d->name);
            if (d->is_pub) db_str(&sig, "pub ");
            db_printf(&sig, "enum %s", d->name);
            doc_fmt_tparams(&sig, &d->tparams);
            db_str(&sig, " {");
            for (int k = 0; k < d->list.len; k++) {
                Node *v = d->list.items[k];
                db_printf(&sig, "\n    %s", v->name);
                if (v->type_name) {
                    db_str(&sig, "(");
                    doc_fmt_type(&sig, v);
                    db_str(&sig, ")");
                }
            }
            db_str(&sig, "\n}");
        } else if (d->kind == N_FN) {
            if (d->name2 && d->list.len > 0) {
                it.kind = DK_METHOD;
                it.name = doc_strdup(d->name2);
                char base[128];
                doc_base_type_name(d->list.items[0]->type_name, base, sizeof(base));
                it.recv_type = doc_strdup(base);
            } else {
                it.kind = DK_FN;
                it.name = doc_strdup(d->name ? d->name : "<fn>");
            }
            doc_fmt_fn(&sig, d);
        } else if (d->kind == N_VAR) {
            it.kind = DK_VAR;
            it.name = doc_strdup(d->name);
            if (d->is_pub) db_str(&sig, "pub ");
            db_printf(&sig, "var %s", d->name);
            if (d->type_name) {
                db_str(&sig, ": ");
                doc_fmt_type(&sig, d);
            }
        } else {
            free(it.doc);
            continue;
        }

        buf_u8(&sig, '\0');
        it.sig = (char *)sig.data;
        vec_push(out->items, it);
    }

    free(lidx.lines.items);
    free(decls.items);
    free(src);
    return true;
}

// ---------------------------------------------------------------------------
// Markdown Renderer
// ---------------------------------------------------------------------------

static void render_module_md(const DocModule *m, Buf *b) {
    db_printf(b, "# Module `%s`\n\n", m->mod_name);
    if (m->mod_doc && m->mod_doc[0]) {
        db_printf(b, "%s\n\n", m->mod_doc);
    }

    // Constants
    bool had_const = false;
    for (int i = 0; i < m->items.len; i++) {
        const DocItem *it = &m->items.items[i];
        if (it->kind != DK_CONST) continue;
        if (!had_const) { db_str(b, "## Constants\n\n"); had_const = true; }
        db_printf(b, "```antimony\n%s\n```\n", it->sig);
        if (it->doc && it->doc[0]) db_printf(b, "\n%s\n", it->doc);
        db_str(b, "\n");
    }

    // Type Aliases
    bool had_alias = false;
    for (int i = 0; i < m->items.len; i++) {
        const DocItem *it = &m->items.items[i];
        if (it->kind != DK_TYPE_ALIAS) continue;
        if (!had_alias) { db_str(b, "## Type Aliases\n\n"); had_alias = true; }
        db_printf(b, "```antimony\n%s\n```\n", it->sig);
        if (it->doc && it->doc[0]) db_printf(b, "\n%s\n", it->doc);
        db_str(b, "\n");
    }

    // Structs + associated methods
    bool had_struct = false;
    for (int i = 0; i < m->items.len; i++) {
        const DocItem *it = &m->items.items[i];
        if (it->kind != DK_STRUCT) continue;
        if (!had_struct) { db_str(b, "## Structs\n\n"); had_struct = true; }
        db_printf(b, "### `%s`\n\n", it->name);
        if (it->doc && it->doc[0]) db_printf(b, "%s\n\n", it->doc);
        db_printf(b, "```antimony\n%s\n```\n\n", it->sig);

        bool had_m = false;
        for (int j = 0; j < m->items.len; j++) {
            const DocItem *mt = &m->items.items[j];
            if (mt->kind == DK_METHOD && mt->recv_type && strcmp(mt->recv_type, it->name) == 0) {
                if (!had_m) { db_str(b, "#### Methods\n\n"); had_m = true; }
                db_printf(b, "```antimony\n%s\n```\n", mt->sig);
                if (mt->doc && mt->doc[0]) db_printf(b, "\n%s\n", mt->doc);
                db_str(b, "\n");
            }
        }
    }

    // Enums + associated methods
    bool had_enum = false;
    for (int i = 0; i < m->items.len; i++) {
        const DocItem *it = &m->items.items[i];
        if (it->kind != DK_ENUM) continue;
        if (!had_enum) { db_str(b, "## Enums\n\n"); had_enum = true; }
        db_printf(b, "### `%s`\n\n", it->name);
        if (it->doc && it->doc[0]) db_printf(b, "%s\n\n", it->doc);
        db_printf(b, "```antimony\n%s\n```\n\n", it->sig);

        bool had_m = false;
        for (int j = 0; j < m->items.len; j++) {
            const DocItem *mt = &m->items.items[j];
            if (mt->kind == DK_METHOD && mt->recv_type && strcmp(mt->recv_type, it->name) == 0) {
                if (!had_m) { db_str(b, "#### Methods\n\n"); had_m = true; }
                db_printf(b, "```antimony\n%s\n```\n", mt->sig);
                if (mt->doc && mt->doc[0]) db_printf(b, "\n%s\n", mt->doc);
                db_str(b, "\n");
            }
        }
    }

    // Free Functions
    bool had_fn = false;
    for (int i = 0; i < m->items.len; i++) {
        const DocItem *it = &m->items.items[i];
        if (it->kind != DK_FN) continue;
        if (!had_fn) { db_str(b, "## Functions\n\n"); had_fn = true; }
        db_printf(b, "### `%s`\n\n", it->name);
        db_printf(b, "```antimony\n%s\n```\n", it->sig);
        if (it->doc && it->doc[0]) db_printf(b, "\n%s\n", it->doc);
        db_str(b, "\n");
    }

    // Global Variables
    bool had_var = false;
    for (int i = 0; i < m->items.len; i++) {
        const DocItem *it = &m->items.items[i];
        if (it->kind != DK_VAR) continue;
        if (!had_var) { db_str(b, "## Variables\n\n"); had_var = true; }
        db_printf(b, "```antimony\n%s\n```\n", it->sig);
        if (it->doc && it->doc[0]) db_printf(b, "\n%s\n", it->doc);
        db_str(b, "\n");
    }
}

// ---------------------------------------------------------------------------
// Self-Contained HTML Renderer (Modern Offline Docs + Instant Search)
// ---------------------------------------------------------------------------

static const char *k_html_css =
    ":root{--bg:#0d1117;--panel:#161b22;--border:#30363d;--text:#e6edf3;--muted:#8b949e;"
    "--accent:#58a6ff;--code-bg:#1c2128;--kw:#ff7b72;--badge:#1f6feb;}\n"
    "@media(prefers-color-scheme:light){:root{--bg:#ffffff;--panel:#f6f8fa;--border:#d0d7de;"
    "--text:#1f2328;--muted:#57606a;--accent:#0969da;--code-bg:#f0f3f6;--kw:#cf222e;--badge:#0969da;}}\n"
    "*{box-sizing:border-box;}body{margin:0;font-family:-apple-system,BlinkMacSystemFont,'Segoe UI',Helvetica,Arial,sans-serif;"
    "background:var(--bg);color:var(--text);display:flex;min-height:100vh;line-height:1.55;}\n"
    "nav{width:260px;flex-shrink:0;background:var(--panel);border-right:1px solid var(--border);padding:20px 16px;"
    "position:sticky;top:0;height:100vh;overflow-y:auto;}\n"
    "nav h1{font-size:1.05rem;margin:0 0 12px;}nav h1 a{color:var(--text);text-decoration:none;}\n"
    "#search{width:100%;padding:7px 10px;border-radius:6px;border:1px solid var(--border);background:var(--bg);"
    "color:var(--text);font-size:0.9rem;margin-bottom:12px;}\n"
    "nav ul{list-style:none;padding:0;margin:0;}nav li{margin:2px 0;}\n"
    "nav li a{display:block;padding:5px 8px;border-radius:6px;color:var(--muted);text-decoration:none;font-size:0.92rem;}\n"
    "nav li a:hover,nav li a.active{background:var(--code-bg);color:var(--accent);font-weight:600;}\n"
    "main{flex:1;max-width:960px;padding:32px 44px;}\n"
    "h1{margin-top:0;font-size:1.9rem;border-bottom:1px solid var(--border);padding-bottom:10px;}\n"
    "h2{margin-top:2rem;font-size:1.35rem;border-bottom:1px solid var(--border);padding-bottom:6px;}\n"
    "h3{margin-top:1.4rem;font-size:1.1rem;}\n"
    ".mod-doc{color:var(--muted);margin-bottom:1.5rem;font-size:1rem;}\n"
    ".card{background:var(--panel);border:1px solid var(--border);border-radius:8px;padding:14px 16px;margin:12px 0;}\n"
    ".card pre{margin:0;padding:10px 12px;background:var(--code-bg);border-radius:6px;overflow-x:auto;"
    "font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace;font-size:0.88rem;line-height:1.45;}\n"
    ".card p{margin:10px 0 0;color:var(--muted);font-size:0.94rem;}\n"
    ".card code{background:var(--code-bg);padding:1px 5px;border-radius:4px;font-size:0.86em;}\n"
    ".methods{margin-top:12px;padding-left:14px;border-left:2px solid var(--border);}\n"
    ".badge{display:inline-block;font-size:0.72rem;padding:2px 7px;border-radius:10px;background:var(--badge);"
    "color:#fff;margin-right:6px;vertical-align:middle;font-weight:600;}\n"
    "#search-results{display:none;margin-bottom:24px;}\n"
    "#search-results .sr{display:block;padding:8px 12px;border-bottom:1px solid var(--border);color:var(--text);text-decoration:none;}\n"
    "#search-results .sr:hover{background:var(--panel);}\n"
    ".sr-mod{color:var(--muted);font-size:0.85rem;margin-left:8px;}\n"
    "footer{margin-top:48px;padding-top:16px;border-top:1px solid var(--border);color:var(--muted);font-size:0.85rem;}\n";

static const char *k_html_js =
    "const inp=document.getElementById('search'),res=document.getElementById('search-results');\n"
    "inp.addEventListener('input',()=>{\n"
    "  const q=inp.value.trim().toLowerCase();\n"
    "  if(!q){res.style.display='none';res.innerHTML='';return;}\n"
    "  const hits=window.SB_INDEX.filter(x=>x.n.toLowerCase().includes(q)||x.m.toLowerCase().includes(q)).slice(0,40);\n"
    "  res.style.display='block';\n"
    "  res.innerHTML='<h2>Search Results ('+hits.length+')</h2>'+hits.map(x=>\n"
    "    '<a class=\"sr\" href=\"'+x.m+'.html#'+encodeURIComponent(x.a)+'\"><span class=\"badge\">'+x.k+'</span><strong>'+x.n+'</strong><span class=\"sr-mod\">'+x.m+'</span></a>'\n"
    "  ).join('')||'<p>No matching symbols.</p>';\n"
    "});\n";

static const char *doc_kind_tag(DocKind k) {
    switch (k) {
        case DK_CONST:      return "const";
        case DK_TYPE_ALIAS: return "type";
        case DK_STRUCT:     return "struct";
        case DK_ENUM:       return "enum";
        case DK_FN:         return "fn";
        case DK_METHOD:     return "method";
        case DK_VAR:        return "var";
    }
    return "item";
}

static void render_html_shell_start(Buf *b, const char *page_title, const char *site_title,
                                    const DocModule *mods, int nmods, const char *active_mod) {
    db_str(b, "<!DOCTYPE html>\n<html lang=\"en\">\n<head>\n<meta charset=\"utf-8\">\n"
              "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\">\n<title>");
    db_html_esc(b, page_title);
    db_str(b, "</title>\n<style>\n");
    db_str(b, k_html_css);
    db_str(b, "</style>\n</head>\n<body>\n<nav>\n<h1><a href=\"index.html\">");
    db_html_esc(b, site_title);
    db_str(b, "</a></h1>\n<input id=\"search\" type=\"search\" placeholder=\"Search symbols...\" autocomplete=\"off\">\n<ul>\n");
    for (int i = 0; i < nmods; i++) {
        bool act = active_mod && strcmp(active_mod, mods[i].mod_name) == 0;
        db_printf(b, "<li><a href=\"%s.html\"%s>%s</a></li>\n",
                  mods[i].mod_name, act ? " class=\"active\"" : "", mods[i].mod_name);
    }
    db_str(b, "</ul>\n</nav>\n<main>\n<div id=\"search-results\"></div>\n");
}

static void render_html_shell_end(Buf *b, const DocModule *mods, int nmods) {
    db_printf(b, "<footer>Generated by <code>sbc doc</code> (Antimony %s)</footer>\n</main>\n<script>\nwindow.SB_INDEX=[", SB_VERSION);
    bool first = true;
    for (int mi = 0; mi < nmods; mi++) {
        const DocModule *m = &mods[mi];
        for (int ii = 0; ii < m->items.len; ii++) {
            const DocItem *it = &m->items.items[ii];
            if (!first) db_str(b, ",");
            first = false;
            char disp[256];
            if (it->kind == DK_METHOD && it->recv_type) {
                snprintf(disp, sizeof(disp), "%s.%s", it->recv_type, it->name);
            } else {
                snprintf(disp, sizeof(disp), "%s", it->name);
            }
            db_str(b, "{\"m\":");
            db_json_str(b, m->mod_name);
            db_str(b, ",\"k\":");
            db_json_str(b, doc_kind_tag(it->kind));
            db_str(b, ",\"n\":");
            db_json_str(b, disp);
            db_str(b, ",\"a\":");
            db_json_str(b, it->kind == DK_METHOD && it->recv_type ? it->recv_type : it->name);
            db_str(b, "}");
        }
    }
    db_str(b, "];\n");
    db_str(b, k_html_js);
    db_str(b, "</script>\n</body>\n</html>\n");
}

static void render_module_html(const DocModule *m, const char *site_title,
                               const DocModule *mods, int nmods, Buf *b) {
    char ptitle[256];
    snprintf(ptitle, sizeof(ptitle), "%s — %s", m->mod_name, site_title);
    render_html_shell_start(b, ptitle, site_title, mods, nmods, m->mod_name);

    db_str(b, "<h1>Module <code>");
    db_html_esc(b, m->mod_name);
    db_str(b, "</code></h1>\n");
    if (m->mod_doc && m->mod_doc[0]) {
        db_str(b, "<p class=\"mod-doc\">");
        db_html_doc(b, m->mod_doc);
        db_str(b, "</p>\n");
    }

    // Constants
    bool had = false;
    for (int i = 0; i < m->items.len; i++) {
        const DocItem *it = &m->items.items[i];
        if (it->kind != DK_CONST) continue;
        if (!had) { db_str(b, "<h2>Constants</h2>\n"); had = true; }
        db_str(b, "<div class=\"card\" id=\"");
        db_html_esc(b, it->name);
        db_str(b, "\"><pre>");
        db_html_esc(b, it->sig);
        db_str(b, "</pre>");
        if (it->doc && it->doc[0]) { db_str(b, "<p>"); db_html_doc(b, it->doc); db_str(b, "</p>"); }
        db_str(b, "</div>\n");
    }

    // Type Aliases
    had = false;
    for (int i = 0; i < m->items.len; i++) {
        const DocItem *it = &m->items.items[i];
        if (it->kind != DK_TYPE_ALIAS) continue;
        if (!had) { db_str(b, "<h2>Type Aliases</h2>\n"); had = true; }
        db_str(b, "<div class=\"card\" id=\"");
        db_html_esc(b, it->name);
        db_str(b, "\"><pre>");
        db_html_esc(b, it->sig);
        db_str(b, "</pre>");
        if (it->doc && it->doc[0]) { db_str(b, "<p>"); db_html_doc(b, it->doc); db_str(b, "</p>"); }
        db_str(b, "</div>\n");
    }

    // Structs + Methods
    had = false;
    for (int i = 0; i < m->items.len; i++) {
        const DocItem *it = &m->items.items[i];
        if (it->kind != DK_STRUCT) continue;
        if (!had) { db_str(b, "<h2>Structs</h2>\n"); had = true; }
        db_str(b, "<div class=\"card\" id=\"");
        db_html_esc(b, it->name);
        db_str(b, "\"><h3><span class=\"badge\">struct</span>");
        db_html_esc(b, it->name);
        db_str(b, "</h3>");
        if (it->doc && it->doc[0]) { db_str(b, "<p>"); db_html_doc(b, it->doc); db_str(b, "</p>"); }
        db_str(b, "<pre>");
        db_html_esc(b, it->sig);
        db_str(b, "</pre>");
        bool had_m = false;
        for (int j = 0; j < m->items.len; j++) {
            const DocItem *mt = &m->items.items[j];
            if (mt->kind == DK_METHOD && mt->recv_type && strcmp(mt->recv_type, it->name) == 0) {
                if (!had_m) { db_str(b, "<div class=\"methods\">"); had_m = true; }
                db_str(b, "<div class=\"card\"><pre>");
                db_html_esc(b, mt->sig);
                db_str(b, "</pre>");
                if (mt->doc && mt->doc[0]) { db_str(b, "<p>"); db_html_doc(b, mt->doc); db_str(b, "</p>"); }
                db_str(b, "</div>");
            }
        }
        if (had_m) db_str(b, "</div>");
        db_str(b, "</div>\n");
    }

    // Enums + Methods
    had = false;
    for (int i = 0; i < m->items.len; i++) {
        const DocItem *it = &m->items.items[i];
        if (it->kind != DK_ENUM) continue;
        if (!had) { db_str(b, "<h2>Enums</h2>\n"); had = true; }
        db_str(b, "<div class=\"card\" id=\"");
        db_html_esc(b, it->name);
        db_str(b, "\"><h3><span class=\"badge\">enum</span>");
        db_html_esc(b, it->name);
        db_str(b, "</h3>");
        if (it->doc && it->doc[0]) { db_str(b, "<p>"); db_html_doc(b, it->doc); db_str(b, "</p>"); }
        db_str(b, "<pre>");
        db_html_esc(b, it->sig);
        db_str(b, "</pre>");
        bool had_m = false;
        for (int j = 0; j < m->items.len; j++) {
            const DocItem *mt = &m->items.items[j];
            if (mt->kind == DK_METHOD && mt->recv_type && strcmp(mt->recv_type, it->name) == 0) {
                if (!had_m) { db_str(b, "<div class=\"methods\">"); had_m = true; }
                db_str(b, "<div class=\"card\"><pre>");
                db_html_esc(b, mt->sig);
                db_str(b, "</pre>");
                if (mt->doc && mt->doc[0]) { db_str(b, "<p>"); db_html_doc(b, mt->doc); db_str(b, "</p>"); }
                db_str(b, "</div>");
            }
        }
        if (had_m) db_str(b, "</div>");
        db_str(b, "</div>\n");
    }

    // Functions
    had = false;
    for (int i = 0; i < m->items.len; i++) {
        const DocItem *it = &m->items.items[i];
        if (it->kind != DK_FN) continue;
        if (!had) { db_str(b, "<h2>Functions</h2>\n"); had = true; }
        db_str(b, "<div class=\"card\" id=\"");
        db_html_esc(b, it->name);
        db_str(b, "\"><pre>");
        db_html_esc(b, it->sig);
        db_str(b, "</pre>");
        if (it->doc && it->doc[0]) { db_str(b, "<p>"); db_html_doc(b, it->doc); db_str(b, "</p>"); }
        db_str(b, "</div>\n");
    }

    // Variables
    had = false;
    for (int i = 0; i < m->items.len; i++) {
        const DocItem *it = &m->items.items[i];
        if (it->kind != DK_VAR) continue;
        if (!had) { db_str(b, "<h2>Variables</h2>\n"); had = true; }
        db_str(b, "<div class=\"card\" id=\"");
        db_html_esc(b, it->name);
        db_str(b, "\"><pre>");
        db_html_esc(b, it->sig);
        db_str(b, "</pre>");
        if (it->doc && it->doc[0]) { db_str(b, "<p>"); db_html_doc(b, it->doc); db_str(b, "</p>"); }
        db_str(b, "</div>\n");
    }

    render_html_shell_end(b, mods, nmods);
}

static void render_index_html(const char *site_title, const DocModule *mods, int nmods, Buf *b) {
    render_html_shell_start(b, site_title, site_title, mods, nmods, NULL);
    db_str(b, "<h1>");
    db_html_esc(b, site_title);
    db_str(b, "</h1>\n<p class=\"mod-doc\">API reference documentation generated directly from Antimony source modules.</p>\n");
    db_str(b, "<h2>Modules</h2>\n");
    for (int i = 0; i < nmods; i++) {
        const DocModule *m = &mods[i];
        db_printf(b, "<div class=\"card\"><h3><a style=\"color:var(--accent);text-decoration:none\" href=\"%s.html\">%s</a>"
                     " <span style=\"color:var(--muted);font-size:0.85rem;font-weight:400\">(%d items)</span></h3>",
                  m->mod_name, m->mod_name, m->items.len);
        if (m->mod_doc && m->mod_doc[0]) {
            db_str(b, "<p>");
            db_html_doc(b, m->mod_doc);
            db_str(b, "</p>");
        }
        db_str(b, "</div>\n");
    }
    render_html_shell_end(b, mods, nmods);
}

// Collect `.sb` files in a single directory (non-recursive unless `recurse` is true, skipping `*_test.sb` and `pal`).
static int cmp_str_doc(const void *a, const void *b) {
    return strcmp(*(const char *const *)a, *(const char *const *)b);
}

static void collect_doc_files_in_dir(const char *dir, bool include_pal, StrVec *out) {
#ifdef _WIN32
    char pattern[1040];
    snprintf(pattern, sizeof(pattern), "%s\\*", dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(pattern, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const char *name = fd.cFileName;
        if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
            if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0 ||
                strcmp(name, ".git") == 0 || strcmp(name, "build") == 0 ||
                strcmp(name, "tests") == 0 || (!include_pal && strcmp(name, "pal") == 0)) {
                continue;
            }
            char sub[1040];
            snprintf(sub, sizeof(sub), "%s\\%s", dir, name);
            collect_doc_files_in_dir(sub, include_pal, out);
        } else {
            size_t len = strlen(name);
            if (len > 3 && sb_stricmp(name + len - 3, ".sb") == 0) {
                if (len > 8 && sb_stricmp(name + len - 8, "_test.sb") == 0) continue;
                char full[1040];
                snprintf(full, sizeof(full), "%s\\%s", dir, name);
                vec_push(*out, intern(full, (int)strlen(full)));
            }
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
        snprintf(full, sizeof(full), "%s/%s", dir, name);
        if (sb_is_directory(full)) {
            if (strcmp(name, ".git") == 0 || strcmp(name, "build") == 0 ||
                strcmp(name, "tests") == 0 || (!include_pal && strcmp(name, "pal") == 0)) {
                continue;
            }
            collect_doc_files_in_dir(full, include_pal, out);
        } else {
            size_t len = strlen(name);
            if (len > 3 && sb_stricmp(name + len - 3, ".sb") == 0) {
                if (len > 8 && sb_stricmp(name + len - 8, "_test.sb") == 0) continue;
                vec_push(*out, intern(full, (int)strlen(full)));
            }
        }
    }
    closedir(d);
#endif
}

// ---------------------------------------------------------------------------
// CLI Entry Point: `sbc doc`
// ---------------------------------------------------------------------------

int run_doc_cmd(int argc, char **argv) {
    const char *input = NULL;
    const char *out_dir = NULL;
    const char *fmt_str = NULL;
    const char *title = NULL;
    bool include_private = false;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "-o") == 0 || strcmp(argv[i], "--out") == 0) {
            if (++i >= argc) die("missing argument after '%s'", argv[i - 1]);
            out_dir = argv[i];
        } else if (strcmp(argv[i], "--format") == 0 || strcmp(argv[i], "-f") == 0) {
            if (++i >= argc) die("missing argument after '%s'", argv[i - 1]);
            fmt_str = argv[i];
        } else if (strcmp(argv[i], "--title") == 0) {
            if (++i >= argc) die("missing argument after '--title'");
            title = argv[i];
        } else if (strcmp(argv[i], "--private") == 0) {
            include_private = true;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: sbc doc [<file.sb> | <dir>] [-o <out-dir>] [--format html|md] [--title <title>] [--private]\n\n"
                   "Generates API reference documentation from Antimony source modules.\n");
            return 0;
        } else if (argv[i][0] == '-') {
            die("unknown option '%s' for 'sbc doc'", argv[i]);
        } else if (!input) {
            input = argv[i];
        } else {
            die("unexpected extra argument '%s' for 'sbc doc'", argv[i]);
        }
    }

    bool use_md = false;
    if (fmt_str) {
        if (sb_stricmp(fmt_str, "md") == 0 || sb_stricmp(fmt_str, "markdown") == 0) use_md = true;
        else if (sb_stricmp(fmt_str, "html") == 0) use_md = false;
        else die("unknown doc format '%s' (supported: html, md)", fmt_str);
    } else {
        // Default: Markdown when printing a single file to stdout, HTML when writing an output directory.
        use_md = (out_dir == NULL);
    }

    StrVec files = {0};
    SbProject proj = {0};
    char default_title[256] = "Antimony Documentation";
    char default_out[1056] = "";

    if (!input) {
        if (!sb_project_discover(NULL, &proj)) {
            die("no file/directory specified and no sb.toml found in current or parent directory");
        }
        snprintf(default_title, sizeof(default_title), "%s API Documentation", proj.name);
        if (!out_dir) {
            snprintf(default_out, sizeof(default_out), "%s%cdocs_out", proj.root_dir, DOC_PATH_SEP);
            out_dir = default_out;
            if (!fmt_str) use_md = false;
        }
        char src_dir[1040];
        snprintf(src_dir, sizeof(src_dir), "%s%csrc", proj.root_dir, DOC_PATH_SEP);
        if (sb_is_directory(src_dir)) {
            collect_doc_files_in_dir(src_dir, include_private, &files);
        } else {
            collect_doc_files_in_dir(proj.root_dir, include_private, &files);
        }
    } else if (sb_is_directory(input)) {
        collect_doc_files_in_dir(input, include_private, &files);
        if (!out_dir) {
            snprintf(default_out, sizeof(default_out), "docs_out");
            out_dir = default_out;
            if (!fmt_str) use_md = false;
        }
    } else {
        vec_push(files, input);
    }

    if (files.len > 1) {
        qsort(files.items, (size_t)files.len, sizeof(const char *), cmp_str_doc);
    }
    if (!title) title = default_title;

    VEC(DocModule) mods = {0};
    for (int i = 0; i < files.len; i++) {
        DocModule m = {0};
        if (extract_doc_module(files.items[i], include_private, &m)) {
            vec_push(mods, m);
        }
    }
    free(files.items);

    if (mods.len == 0) {
        sb_project_free(&proj);
        die("no documentable Antimony modules found");
    }

    // Single file to stdout (when no `-o` is specified)
    if (!out_dir) {
        Buf out = {0};
        if (use_md) {
            render_module_md(&mods.items[0], &out);
        } else {
            render_module_html(&mods.items[0], title, mods.items, mods.len, &out);
        }
        if (out.len > 0) fwrite(out.data, 1, out.len, stdout);
        fflush(stdout);
        free(out.data);
        for (int i = 0; i < mods.len; i++) free_doc_module(&mods.items[i]);
        free(mods.items);
        sb_project_free(&proj);
        return 0;
    }

    // Directory output (HTML or Markdown)
    if (!sb_mkdir_p(out_dir)) {
        die("failed to create documentation output directory '%s'", out_dir);
    }

    int total_items = 0;
    for (int i = 0; i < mods.len; i++) {
        total_items += mods.items[i].items.len;
        char page_path[1100];
        Buf page = {0};
        if (use_md) {
            snprintf(page_path, sizeof(page_path), "%s%c%s.md", out_dir, DOC_PATH_SEP, mods.items[i].mod_name);
            render_module_md(&mods.items[i], &page);
        } else {
            snprintf(page_path, sizeof(page_path), "%s%c%s.html", out_dir, DOC_PATH_SEP, mods.items[i].mod_name);
            render_module_html(&mods.items[i], title, mods.items, mods.len, &page);
        }
        if (!write_file_bytes(page_path, (const char *)page.data, page.len)) {
            free(page.data);
            die("failed to write '%s'", page_path);
        }
        free(page.data);
    }

    // Write index page (`index.html` or `INDEX.md`)
    char idx_path[1100];
    Buf idx_buf = {0};
    if (use_md) {
        snprintf(idx_path, sizeof(idx_path), "%s%cINDEX.md", out_dir, DOC_PATH_SEP);
        db_printf(&idx_buf, "# %s\n\n", title);
        for (int i = 0; i < mods.len; i++) {
            db_printf(&idx_buf, "- [`%s`](%s.md) (%d items)\n",
                      mods.items[i].mod_name, mods.items[i].mod_name, mods.items[i].items.len);
        }
    } else {
        snprintf(idx_path, sizeof(idx_path), "%s%cindex.html", out_dir, DOC_PATH_SEP);
        render_index_html(title, mods.items, mods.len, &idx_buf);
    }
    if (!write_file_bytes(idx_path, (const char *)idx_buf.data, idx_buf.len)) {
        free(idx_buf.data);
        die("failed to write '%s'", idx_path);
    }
    free(idx_buf.data);

    fprintf(stderr, "generated %s documentation for %d %s (%d items) -> %s\n",
            use_md ? "Markdown" : "HTML",
            mods.len, mods.len == 1 ? "module" : "modules",
            total_items, out_dir);

    for (int i = 0; i < mods.len; i++) free_doc_module(&mods.items[i]);
    free(mods.items);
    sb_project_free(&proj);
    return 0;
}
