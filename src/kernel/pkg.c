/* pkg.c - P20: minimal application packages (.umpkg) and /apps registry
 *
 * Package format is described in docs/p20.md.  The kernel side is
 * deliberately small:
 *   - pkg install <file>  parse + CRC check, copy files to /apps/<name>/,
 *                         write APP.MANIFEST (the registry read by the menu)
 *   - pkg remove <name>   delete the directory tree and flush UMDFS
 *   - pkg list            scan /apps, parse manifests
 *   - pkg run <name>      load /apps/<name>/<exec> from the VFS and run it
 *
 * The start menu never keeps a static application list: ui.c calls
 * pkg_app_count()/pkg_app_at() which re-read /apps every time.
 */
#include "pkg.h"
#include "fs.h"
#include "gfx.h"
#include "input.h"
#include "io.h"
#include "mem.h"
#include "sh.h"
#include "term.h"
#include "user.h"
#include "vfs.h"

#define APPS_DIR       "/apps"
#define MANIFEST_NAME  "APP.MANIFEST"
#define PKG_HEADER_SZ  192u
#define PKG_ENTRY_SZ   40u
#define PKG_MAX_FILES  16
#define PKG_MAX_FILE   (64u * 1024u)
#define PKG_MAX_PACKAGE (64u * 1024u)      /* UMDFS single-file limit */

typedef struct {
    u8  magic[8];
    u16 format;
    u16 header_size;
    u32 flags;
    u32 file_count;
    u32 payload_size;
    u32 payload_crc;
    char name[24];
    char title[40];
    char app_version[20];
    char exec[24];
    char icon[24];
    char deps[32];
} __attribute__((packed)) umpkg_hdr_t;

typedef struct {
    char name[24];
    u32 size;
    u32 offset;
    u32 crc;
    u32 reserved;
} __attribute__((packed)) umpkg_entry_t;

_Static_assert(sizeof(umpkg_hdr_t) == PKG_HEADER_SZ, "umpkg header size");
_Static_assert(sizeof(umpkg_entry_t) == PKG_ENTRY_SZ, "umpkg entry size");

typedef struct {
    pkg_app_t app;
    u32 count;
    const umpkg_entry_t *ent;
    const u8 *payload;
} pkg_parsed_t;

static char g_err[96];

const char *pkg_last_error(void) { return g_err; }

static void set_err(const char *s)
{
    strcpy_s(g_err, sizeof(g_err), s ? s : "");
}

/* ---------------- tiny string helpers ---------------- */
static u32 s_len(const char *s)
{
    u32 n = 0;
    while (s && s[n]) n++;
    return n;
}

static void s_copy(char *d, u32 cap, const char *s)
{
    u32 i = 0;
    if (!cap) return;
    while (s && s[i] && i + 1 < cap) { d[i] = s[i]; i++; }
    d[i] = 0;
}

static int s_eq(const char *a, const char *b)
{
    while (*a && *b) { if (*a != *b) return 0; a++; b++; }
    return *a == *b;
}

static char upper_c(char c)
{
    return (c >= 'a' && c <= 'z') ? (char)(c - 'a' + 'A') : c;
}

static int s_ieq(const char *a, const char *b)
{
    while (*a && *b) { if (upper_c(*a) != upper_c(*b)) return 0; a++; b++; }
    return upper_c(*a) == upper_c(*b);
}

static char *put_s(char *p, const char *s)
{
    while (s && *s) *p++ = *s++;
    return p;
}

static char *put_u(char *p, u32 v)
{
    char tmp[16];
    char *e = itou(v, tmp, 10, 0);
    char *q = tmp;
    while (q < e) *p++ = *q++;
    return p;
}

static u32 parse_u(const char *s)
{
    u32 v = 0;
    while (*s >= '0' && *s <= '9') v = v * 10 + (u32)(*s++ - '0');
    return v;
}

static void term_u(u64 v)
{
    char b[24];
    itou(v, b, 10, 0);
    term_puts(b);
}

static void serial_u(u64 v)
{
    char b[24];
    itou(v, b, 10, 0);
    serial_puts(b);
}

static void join2(char *out, u32 cap, const char *a, const char *b)
{
    u32 n = 0;
    while (a && *a && n + 1 < cap) out[n++] = *a++;
    if (n && out[n - 1] != '/' && n + 1 < cap) out[n++] = '/';
    while (b && *b && n + 1 < cap) out[n++] = *b++;
    out[n] = 0;
}

static void join3(char *out, u32 cap, const char *a, const char *b, const char *c)
{
    char t[64];
    join2(t, sizeof(t), a, b);
    join2(out, cap, t, c);
}

static int token_name_ok(const char *s)
{
    u32 i = 0;
    if (!s || !s[0]) return 0;
    for (; s[i]; i++) {
        char c = s[i];
        if (i >= 23) return 0;
        if (i == 0) {
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9'))) return 0;
        } else if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                     (c >= '0' && c <= '9') || c == '_' || c == '-')) {
            return 0;
        }
    }
    return 1;
}

/* install directory names are lower case so /apps paths stay predictable */
static int dir_name_ok(const char *s)
{
    u32 i = 0;
    if (!s || !s[0]) return 0;
    for (; s[i]; i++) {
        char c = s[i];
        if (i >= 23) return 0;
        if (i == 0) {
            if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))) return 0;
        } else if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') ||
                     c == '_' || c == '-')) {
            return 0;
        }
    }
    return 1;
}

static int file_name_ok(const char *s)
{
    u32 i = 0;
    if (!s || !s[0]) return 0;
    for (; s[i]; i++) {
        char c = s[i];
        if (i >= 23) return 0;
        if (i == 0) {
            if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                  (c >= '0' && c <= '9'))) return 0;
        } else if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                     (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-')) {
            return 0;
        }
    }
    return 1;
}

/* copy a fixed-size string field; require NUL termination inside the field */
static int field_str(const char *f, u32 n, char *out, u32 cap)
{
    u32 i = 0;
    while (i < n && f[i]) i++;
    if (i == 0 || i >= n || i >= cap) return -1;
    for (u32 k = 0; k < i; k++) out[k] = f[k];
    out[i] = 0;
    return 0;
}

static int field_opt(const char *f, u32 n, char *out, u32 cap)
{
    u32 i = 0;
    while (i < n && f[i]) i++;
    if (i >= n || i >= cap) return -1;
    for (u32 k = 0; k < i; k++) out[k] = f[k];
    out[i] = 0;
    return 0;
}

static u32 crc32_buf(const u8 *p, u32 n)
{
    u32 c = 0xFFFFFFFFu;
    for (u32 i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xEDB88320u & (u32)(-(int)(c & 1)));
    }
    return c ^ 0xFFFFFFFFu;
}

static u32 align16(u32 v) { return (v + 15u) & ~15u; }

static u32 blocks_for(u32 size)
{
    u32 n = (size + fs_block_size() - 1) / fs_block_size();
    return n ? n : 1;
}

/* ---------------- file helpers ---------------- */
static int read_path(const char *path, u8 *buf, u32 cap, u32 *out_len)
{
    int fd = vfs_open(path, VFS_O_RDONLY);
    if (fd < 0) return -1;
    int sz = vfs_size(fd);
    if (sz < 0 || (u32)sz > cap) { vfs_close(fd); return -2; }
    u32 off = 0;
    while (off < (u32)sz) {
        int n = vfs_read(fd, buf + off, (u32)sz - off);
        if (n <= 0) break;
        off += (u32)n;
    }
    vfs_close(fd);
    if (off != (u32)sz) return -3;
    *out_len = off;
    return 0;
}

static int read_small(const char *path, char *buf, u32 cap, u32 *out_len)
{
    int fd = vfs_open(path, VFS_O_RDONLY);
    if (fd < 0) return -1;
    int sz = vfs_size(fd);
    if (sz < 0 || (u32)sz > cap) { vfs_close(fd); return -2; }
    int n = vfs_read(fd, buf, (u32)sz);
    vfs_close(fd);
    if (n != sz) return -3;
    *out_len = (u32)sz;
    return 0;
}

/* ---------------- package parser ---------------- */
static int parse_package(const u8 *buf, u32 len, pkg_parsed_t *p)
{
    memset(p, 0, sizeof(*p));
    if (len < PKG_HEADER_SZ) return -1;
    const umpkg_hdr_t *h = (const umpkg_hdr_t *)buf;
    if (memcmp(h->magic, "UMPKG1\0\0", 8) != 0) return -2;
    if (h->format != 1 || h->header_size != PKG_HEADER_SZ || h->flags != 0) return -3;
    if (h->file_count < 1 || h->file_count > PKG_MAX_FILES) return -4;
    u32 table_end = PKG_HEADER_SZ + PKG_ENTRY_SZ * h->file_count;
    if (table_end > len) return -5;
    u32 poff = align16(table_end);
    if (poff > len) return -5;
    if (h->payload_size > len - poff) return -6;
    if (crc32_buf(buf + poff, h->payload_size) != h->payload_crc) return -7;

    p->count = h->file_count;
    p->ent = (const umpkg_entry_t *)(buf + PKG_HEADER_SZ);
    p->payload = buf + poff;

    if (field_str(h->name, 24, p->app.name, sizeof(p->app.name)) != 0 ||
        !dir_name_ok(p->app.name)) return -8;
    if (field_opt(h->title, 40, p->app.title, sizeof(p->app.title)) != 0) return -8;
    if (!p->app.title[0]) s_copy(p->app.title, sizeof(p->app.title), p->app.name);
    if (field_opt(h->app_version, 20, p->app.version, sizeof(p->app.version)) != 0) return -8;
    if (field_str(h->exec, 24, p->app.exec, sizeof(p->app.exec)) != 0 ||
        !file_name_ok(p->app.exec)) return -8;
    if (field_opt(h->icon, 24, p->app.icon, sizeof(p->app.icon)) != 0 ||
        (p->app.icon[0] && !file_name_ok(p->app.icon))) return -8;
    if (field_opt(h->deps, 32, p->app.deps, sizeof(p->app.deps)) != 0) return -8;

    int exec_found = 0;
    int icon_found = 0;
    u32 total = 0;
    for (u32 i = 0; i < p->count; i++) {
        const umpkg_entry_t *e = &p->ent[i];
        char nm[24];
        if (field_str(e->name, 24, nm, sizeof(nm)) != 0 || !file_name_ok(nm))
            return -9;
        for (u32 j = 0; j < i; j++) {
            char prev[24];
            if (field_str(p->ent[j].name, 24, prev, sizeof(prev)) == 0 &&
                s_ieq(prev, nm)) return -9;
        }
        if (e->size > PKG_MAX_FILE) return -10;
        if (e->offset > h->payload_size || e->size > h->payload_size - e->offset)
            return -10;
        if (crc32_buf(p->payload + e->offset, e->size) != e->crc) return -11;
        if (s_ieq(nm, p->app.exec)) exec_found = 1;
        if (p->app.icon[0] && s_ieq(nm, p->app.icon)) icon_found = 1;
        total += e->size;
    }
    if (!exec_found) return -12;
    if (p->app.icon[0] && !icon_found) return -12;

    p->app.files = p->count;
    p->app.bytes = total;
    return 0;
}

static const char *pkg_parse_error(int rc)
{
    switch (rc) {
    case -1: return "file too short";
    case -2: return "bad magic (not a .umpkg)";
    case -3: return "unsupported format";
    case -4: return "bad file count";
    case -5: return "truncated file table";
    case -6: return "payload out of bounds";
    case -7: return "payload CRC mismatch";
    case -8: return "bad manifest field";
    case -9: return "bad file entry";
    case -10: return "bad file size/offset";
    case -11: return "file CRC mismatch";
    case -12: return "exec/icon missing from file table";
    default: return "unknown error";
    }
}

/* ---------------- installed registry ---------------- */
static int line_get(const char *line, u32 len, const char *key, char *out, u32 cap)
{
    u32 kl = s_len(key);
    if (len <= kl || memcmp(line, key, kl) != 0 || line[kl] != '=') return 0;
    u32 v = kl + 1;
    u32 n = len - v;
    if (n >= cap) n = cap - 1;
    for (u32 i = 0; i < n; i++) out[i] = line[v + i];
    out[n] = 0;
    return 1;
}

static int parse_manifest(const char *dir, const char *text, pkg_app_t *out)
{
    memset(out, 0, sizeof(*out));
    s_copy(out->name, sizeof(out->name), dir);
    if (strncmp(text, "UMPKG-MANIFEST 1", 16) != 0) return -1;
    const char *p = text;
    while (*p && *p != '\n') p++;
    if (*p) p++;
    while (*p) {
        const char *line = p;
        while (*p && *p != '\n') p++;
        u32 ln = (u32)(p - line);
        if (*p) p++;
        if (ln && line[ln - 1] == '\r') ln--;
        if (line_get(line, ln, "title", out->title, sizeof(out->title))) continue;
        if (line_get(line, ln, "version", out->version, sizeof(out->version))) continue;
        if (line_get(line, ln, "exec", out->exec, sizeof(out->exec))) continue;
        if (line_get(line, ln, "icon", out->icon, sizeof(out->icon))) continue;
        if (line_get(line, ln, "deps", out->deps, sizeof(out->deps))) continue;
        char val[24];
        if (line_get(line, ln, "files", val, sizeof(val))) {
            out->files = parse_u(val);
            continue;
        }
        if (line_get(line, ln, "bytes", val, sizeof(val))) {
            out->bytes = parse_u(val);
            continue;
        }
        if (line_get(line, ln, "name", val, sizeof(val))) {
            if (!s_eq(val, dir)) return -2;
            continue;
        }
    }
    if (!out->title[0]) s_copy(out->title, sizeof(out->title), out->name);
    if (!out->version[0]) s_copy(out->version, sizeof(out->version), "0");
    if (!file_name_ok(out->exec)) return -3;
    return 0;
}

static int read_manifest(const char *dir, pkg_app_t *out)
{
    char path[64];
    char text[513];
    u32 n = 0;
    join3(path, sizeof(path), APPS_DIR, dir, MANIFEST_NAME);
    if (read_small(path, text, 512, &n) != 0) return -1;
    text[n] = 0;
    return parse_manifest(dir, text, out);
}

static int first_missing_dep(const char *deps, char *missing, u32 cap)
{
    const char *p = deps;
    missing[0] = 0;
    while (p && *p) {
        while (*p == ',' || *p == ' ') p++;
        if (!*p) break;
        char tok[24];
        u32 n = 0;
        while (*p && *p != ',' && n + 1 < sizeof(tok)) tok[n++] = *p++;
        tok[n] = 0;
        while (*p && *p != ',') {      /* malformed extra chars: reject */
            if (*p != ' ') return -1;
            p++;
        }
        if (!token_name_ok(tok)) return -1;
        char path[64];
        u32 sz = 0;
        int isd = 0;
        join2(path, sizeof(path), APPS_DIR, tok);
        if (vfs_stat(path, &sz, &isd) != 0 || !isd) {
            s_copy(missing, cap, tok);
            return 1;
        }
    }
    return 0;
}

int pkg_app_count(void)
{
    char name[32];
    u32 sz = 0;
    int isd = 0, n = 0;
    if (vfs_stat(APPS_DIR, &sz, &isd) != 0 || !isd) return 0;
    for (int i = 0; i < 64; i++) {
        if (vfs_readdir(APPS_DIR, i, name, sizeof(name), &sz, &isd) != 0) break;
        if (!isd) continue;
        pkg_app_t a;
        if (read_manifest(name, &a) == 0) n++;
    }
    return n;
}

int pkg_app_at(int index, pkg_app_t *out)
{
    if (index < 0 || !out) return -1;
    char name[32];
    u32 sz = 0;
    int isd = 0, n = 0;
    if (vfs_stat(APPS_DIR, &sz, &isd) != 0 || !isd) return -1;
    for (int i = 0; i < 64; i++) {
        if (vfs_readdir(APPS_DIR, i, name, sizeof(name), &sz, &isd) != 0) break;
        if (!isd) continue;
        pkg_app_t a;
        if (read_manifest(name, &a) != 0) continue;
        if (n == index) { *out = a; return 0; }
        n++;
    }
    return -1;
}

void pkg_log_apps(void)
{
    char name[32];
    u32 sz = 0;
    int isd = 0, n = 0;
    serial_puts("[pkg] start menu:");
    if (vfs_stat(APPS_DIR, &sz, &isd) == 0 && isd) {
        for (int i = 0; i < 64; i++) {
            if (vfs_readdir(APPS_DIR, i, name, sizeof(name), &sz, &isd) != 0) break;
            if (!isd) continue;
            pkg_app_t a;
            if (read_manifest(name, &a) != 0) continue;
            serial_puts(" ");
            serial_puts(a.name);
            serial_puts("(");
            serial_puts(a.version);
            serial_puts(")");
            n++;
        }
    }
    if (!n) serial_puts(" none");
    serial_puts("\n");
}

int pkg_icon_load(const pkg_app_t *app, u32 *pixels, int max_pixels)
{
    if (!app || !app->icon[0] || !pixels || max_pixels < 256) return -1;
    char path[64];
    static u8 raw[1024];              /* keep the 1 KB icon off the small kernel stack */
    u32 n = 0;
    join3(path, sizeof(path), APPS_DIR, app->name, app->icon);
    if (read_path(path, raw, sizeof(raw), &n) != 0 || n != sizeof(raw)) return -2;
    for (int i = 0; i < 256; i++) {
        u32 v = (u32)raw[i * 4] | ((u32)raw[i * 4 + 1] << 8) |
                ((u32)raw[i * 4 + 2] << 16) | ((u32)raw[i * 4 + 3] << 24);
        pixels[i] = v;
    }
    return 0;
}

/* ---------------- install / remove ---------------- */
static int ensure_apps_dir(void)
{
    u32 sz = 0;
    int isd = 0;
    if (vfs_stat(APPS_DIR, &sz, &isd) == 0) {
        if (!isd) { set_err("/apps exists but is not a directory"); return -1; }
        return 0;
    }
    if (vfs_mkdir(APPS_DIR) != 0) {
        set_err("cannot create /apps (directory full?)");
        return -1;
    }
    return 0;
}

/* Remove /apps/<name> and every direct child (packages contain files only). */
static int remove_app_tree(const char *name)
{
    char appdir[64];
    join2(appdir, sizeof(appdir), APPS_DIR, name);
    int idx = vfs_dir_index(appdir);
    if (idx < 0) return -1;
    u32 dir = (u32)idx;
    u32 saved = fs_dir();
    fs_set_dir(dir);
    for (;;) {
        const fs_entry_t *victim = 0;
        for (int i = 0; i < 64; i++) {
            const fs_entry_t *e = fs_at(i);
            if (e && e->parent == dir) { victim = e; break; }
        }
        if (!victim) break;
        char nm[32];
        s_copy(nm, sizeof(nm), victim->name);
        if (fs_unlink(nm) != 0) { fs_set_dir(saved); return -2; }
    }
    int parent = vfs_dir_index(APPS_DIR);
    if (parent < 0) { fs_set_dir(saved); return -3; }
    fs_set_dir((u32)parent);
    int rc = fs_unlink(name);
    fs_set_dir(saved);
    return rc == 0 ? 0 : -4;
}

static u32 build_manifest(char *buf, u32 cap, const pkg_parsed_t *p)
{
    char *q = buf;
    (void)cap;                      /* worst case is well below 512 bytes */
    q = put_s(q, "UMPKG-MANIFEST 1\n");
    q = put_s(q, "name=");   q = put_s(q, p->app.name);    q = put_s(q, "\n");
    q = put_s(q, "title=");  q = put_s(q, p->app.title);   q = put_s(q, "\n");
    q = put_s(q, "version=");q = put_s(q, p->app.version); q = put_s(q, "\n");
    q = put_s(q, "exec=");   q = put_s(q, p->app.exec);    q = put_s(q, "\n");
    q = put_s(q, "icon=");   q = put_s(q, p->app.icon);    q = put_s(q, "\n");
    q = put_s(q, "deps=");   q = put_s(q, p->app.deps);    q = put_s(q, "\n");
    q = put_s(q, "files=");  q = put_u(q, p->app.files);   q = put_s(q, "\n");
    q = put_s(q, "bytes=");  q = put_u(q, p->app.bytes);   q = put_s(q, "\n");
    return (u32)(q - buf);
}

static int fail_install(const char *msg, const char *detail, int rc)
{
    term_puts("[pkg] install failed: ");
    term_puts(msg);
    if (detail) {
        term_puts(": ");
        term_puts(detail);
    }
    term_puts("\n");
    set_err(msg);
    return rc;
}

int pkg_install(const char *path)
{
    char abs[64];
    if (!path || !*path) return fail_install("missing package path", 0, -1);
    if (path[0] == '/') s_copy(abs, sizeof(abs), path);
    else sh_abs_path(path, abs, sizeof(abs));

    u8 *blob = (u8 *)kmalloc(PKG_MAX_PACKAGE);
    if (!blob) return fail_install("out of kernel memory", abs, -2);
    u32 len = 0;
    int rr = read_path(abs, blob, PKG_MAX_PACKAGE, &len);
    if (rr != 0) {
        kfree(blob);
        return fail_install("cannot read package", abs, -3);
    }

    pkg_parsed_t p;
    rr = parse_package(blob, len, &p);
    if (rr != 0) {
        const char *why = pkg_parse_error(rr);
        kfree(blob);
        return fail_install(why, abs, -4);
    }

    char appdir[64];
    join2(appdir, sizeof(appdir), APPS_DIR, p.app.name);
    u32 sz = 0;
    int isd = 0;
    if (vfs_stat(appdir, &sz, &isd) == 0) {
        kfree(blob);
        return fail_install("already installed", p.app.name, -5);
    }

    char missing[24];
    int dep = first_missing_dep(p.app.deps, missing, sizeof(missing));
    if (dep != 0) {
        kfree(blob);
        if (dep == 1) return fail_install("missing dependency", missing, -6);
        return fail_install("malformed dependency list", p.app.deps, -7);
    }

    if (ensure_apps_dir() != 0) {
        kfree(blob);
        return fail_install("cannot prepare /apps", 0, -8);
    }

    u32 need = 1;                       /* APP.MANIFEST */
    for (u32 i = 0; i < p.count; i++) need += blocks_for(p.ent[i].size);
    u32 free_blocks = fs_free_blocks();
    if (free_blocks < need + 1) {
        kfree(blob);
        term_puts("[pkg] install failed: not enough space (need ");
        term_u(need);
        term_puts(" blocks, free ");
        term_u(free_blocks);
        term_puts(")\n");
        set_err("not enough space");
        return -9;
    }

    if (vfs_mkdir(appdir) != 0) {
        kfree(blob);
        return fail_install("cannot create application directory", appdir, -10);
    }
    int appidx = vfs_dir_index(appdir);
    if (appidx < 0) {
        kfree(blob);
        remove_app_tree(p.app.name);
        return fail_install("cannot resolve application directory", appdir, -11);
    }

    u32 saved = fs_dir();
    int write_rc = 0;
    fs_set_dir((u32)appidx);
    for (u32 i = 0; i < p.count; i++) {
        const umpkg_entry_t *e = &p.ent[i];
        if (fs_write(e->name, p.payload + e->offset, e->size) != 0) {
            write_rc = -1;
            break;
        }
    }
    if (write_rc == 0) {
        char mb[512];
        u32 mn = build_manifest(mb, sizeof(mb), &p);
        if (fs_write(MANIFEST_NAME, mb, mn) != 0) write_rc = -2;
    }
    fs_set_dir(saved);

    if (write_rc != 0) {
        remove_app_tree(p.app.name);
        kfree(blob);
        return fail_install("write failed (no space or filesystem full)", appdir, -12);
    }

    int disk = (fs_backed() && fs_flush() == 0);
    term_puts("[pkg] install: name=");
    term_puts(p.app.name);
    term_puts(" version=");
    term_puts(p.app.version);
    term_puts(" files=");
    term_u(p.app.files);
    term_puts(" bytes=");
    term_u(p.app.bytes);
    term_puts("\n[pkg] install ok: ");
    term_puts(p.app.name);
    term_puts(" -> ");
    term_puts(appdir);
    term_puts(disk ? " (saved to disk)\n" : " (RAM only)\n");
    kfree(blob);
    return 0;
}

int pkg_remove(const char *name)
{
    if (!name || !*name || !token_name_ok(name)) {
        term_puts("[pkg] remove failed: invalid application name\n");
        set_err("invalid application name");
        return -1;
    }
    char appdir[64];
    join2(appdir, sizeof(appdir), APPS_DIR, name);
    u32 sz = 0;
    int isd = 0;
    if (vfs_stat(appdir, &sz, &isd) != 0 || !isd) {
        term_puts("[pkg] remove failed: ");
        term_puts(name);
        term_puts(" not installed\n");
        set_err("not installed");
        return -2;
    }
    if (remove_app_tree(name) != 0) {
        term_puts("[pkg] remove failed: cannot delete ");
        term_puts(appdir);
        term_puts("\n");
        set_err("cannot delete application directory");
        return -3;
    }
    int disk = (fs_backed() && fs_flush() == 0);
    term_puts("[pkg] remove ok: ");
    term_puts(name);
    term_puts(disk ? " (saved to disk)\n" : " (RAM only)\n");
    return 0;
}

void pkg_list(void)
{
    char name[32];
    u32 sz = 0;
    int isd = 0, n = 0, total = 0;
    if (vfs_stat(APPS_DIR, &sz, &isd) != 0 || !isd) {
        term_puts("[pkg] no applications installed\n");
        return;
    }
    if (pkg_app_count() == 0) {
        term_puts("[pkg] no applications installed\n");
        return;
    }
    term_puts("[pkg] installed applications:\n");
    for (int i = 0; i < 64; i++) {
        if (vfs_readdir(APPS_DIR, i, name, sizeof(name), &sz, &isd) != 0) break;
        if (!isd) continue;
        pkg_app_t a;
        if (read_manifest(name, &a) != 0) {
            term_puts("  ! ");
            term_puts(name);
            term_puts(" (invalid manifest)\n");
            continue;
        }
        term_puts("  ");
        term_puts(a.name);
        term_puts("  v");
        term_puts(a.version);
        term_puts("  ");
        term_puts(a.title);
        term_puts("  [");
        term_puts(a.exec);
        term_puts("] ");
        term_u(a.files);
        term_puts(" files, ");
        term_u(a.bytes);
        term_puts(" bytes\n");
        n++;
        total += (int)a.bytes;
    }
    if (!n) {
        term_puts("  (none)\n");
    } else {
        term_puts("[pkg] ");
        term_u((u32)n);
        term_puts(" app(s), ");
        term_u((u32)total);
        term_puts(" bytes total\n");
    }
}

/* ---------------- package console (stdout capture) ---------------- */
#define CON_MAX 2048
static char con_buf[CON_MAX + 1];
static u32  con_len;
static char con_title[PKG_TITLE_MAX + 8];
static int  con_on;
static int  con_wait;
static int  con_redraws;

static void con_putc(char c)
{
    if (con_len >= CON_MAX) return;
    con_buf[con_len++] = c;
    con_buf[con_len] = 0;
}

static void con_puts(const char *s)
{
    while (s && *s) con_putc(*s++);
}

static void con_putu(u32 v)
{
    char nb[16];
    char *e = itou(v, nb, 10, 0);
    char *q = nb;
    while (q < e) con_putc(*q++);
}

static void con_draw(void)
{
    int W = (int)gfx_width(), H = (int)gfx_height();
    gfx_clear(0x0010141Cu);
    gfx_rect(0, 0, W, 30, 0x00203050u);
    gfx_text(10, 7, "Application", 0x00A0C0FFu, 1);
    gfx_text(10 + 11 * 8 + 8, 7, con_title, 0x00FFFFFFu, 1);
    const char *tag = "UMDos pkg";
    gfx_text(W - 12 - gfx_text_width(tag, 1), 7, tag, 0x008098B8u, 1);
    gfx_hline(0, 30, W, 0x00304868u);

    int cols = (W - 32) / 8;
    int rows = (H - 76) / 16;
    if (cols < 8) cols = 8;
    if (rows < 2) rows = 2;
    int x = 16, y = 44, row = 0, col = 0;
    for (u32 i = 0; i < con_len && row < rows; i++) {
        char c = con_buf[i];
        if (c == '\r') continue;
        if (c == '\n') { row++; col = 0; continue; }
        if (col >= cols) { row++; col = 0; }
        if (row >= rows) break;
        gfx_char(x + col * 8, y + row * 16, c, 0x00D8DEE8u, 1);
        col++;
    }
    if (con_wait)
        gfx_text(16, H - 24, "Application finished. Press any key to return to the desktop.",
                 0x00FFD860u, 1);
    else
        gfx_text(16, H - 24, "Running...", 0x00A0C0FFu, 1);
}

static void con_begin(const char *title)
{
    con_len = 0;
    con_buf[0] = 0;
    s_copy(con_title, sizeof(con_title), title);
    con_on = 1;
    con_wait = 0;
    con_redraws = 0;
    con_draw();
}

int pkg_console_active(void) { return con_on; }

/* Called from SYS_write(fd=1).  The pointer was already range-checked by
 * syscall.c; the bytes live in the current user page tables. */
void pkg_console_feed(const void *data, u32 len)
{
    if (!con_on || !data) return;
    const u8 *p = (const u8 *)data;
    int newlines = 0;
    for (u32 i = 0; i < len; i++) {
        u8 c = p[i];
        if (c == '\r') continue;
        if (c == '\n') {
            con_putc('\n');
            newlines = 1;
        } else if (c == '\t') {
            for (int k = 0; k < 4; k++) con_putc(' ');
        } else if (c >= 32 && c < 127) {
            con_putc((char)c);
        }
    }
    if (newlines && con_redraws < 8) {
        con_redraws++;
        con_draw();
    }
}

static void con_end(int rc)
{
    con_putc('\n');
    if (rc < 0) {
        con_puts("[pkg] application failed to load (code ");
        con_putu((u32)(-rc));
        con_puts(")\n");
    } else {
        con_puts("[pkg] application exited with code ");
        con_putu((u32)rc);
        con_puts("\n");
    }
    con_wait = 1;
    con_draw();
    input_event ev;
    for (;;) {
        if (!input_poll(&ev)) continue;
        if (ev.type == EV_KEY) break;
    }
    con_on = 0;
}

int pkg_run(const char *name)
{
    if (!name || !*name) { term_puts("[pkg] run failed: missing name\n"); return -1; }
    pkg_app_t a;
    if (read_manifest(name, &a) != 0) {
        term_puts("[pkg] run failed: ");
        term_puts(name);
        term_puts(" has no valid APP.MANIFEST\n");
        set_err("invalid manifest");
        return -2;
    }
    char path[64];
    join3(path, sizeof(path), APPS_DIR, a.name, a.exec);
    u32 sz = 0;
    int isd = 0;
    if (vfs_stat(path, &sz, &isd) != 0 || isd || sz == 0) {
        term_puts("[pkg] run failed: executable missing ");
        term_puts(path);
        term_puts("\n");
        set_err("executable missing");
        return -3;
    }

    con_begin(a.title);
    serial_puts("[pkg] launch: ");
    serial_puts(a.name);
    serial_puts(" exec=");
    serial_puts(path);
    serial_puts("\n");
    int rc = user_run_file(path, 0, 0);
    serial_puts("[pkg] exit: ");
    serial_puts(a.name);
    serial_puts(" code=");
    serial_u((u64)(rc < 0 ? -rc : rc));
    if (rc < 0) serial_puts(" (load error)");
    serial_puts("\n");
    con_end(rc);
    return rc;
}

/* ---------------- shell entry ---------------- */
void pkg_shell(const char *args)
{
    const char *p = args;
    while (*p == ' ') p++;
    char cmd[16];
    int n = 0;
    while (*p && *p != ' ' && n < 15) cmd[n++] = *p++;
    cmd[n] = 0;
    while (*p == ' ') p++;

    char arg[64];
    int k = 0;
    while (*p && *p != ' ' && k < 63) arg[k++] = *p++;
    arg[k] = 0;

    if (!cmd[0] || s_eq(cmd, "help")) {
        term_puts("pkg commands:\n"
                  "  pkg install <file.umpkg>   install into /apps/<name>\n"
                  "  pkg remove <name>          delete an application\n"
                  "  pkg list                   list installed applications\n"
                  "  pkg run <name>             start an installed application\n");
    } else if (s_eq(cmd, "install")) {
        if (!arg[0]) term_puts("[pkg] install failed: missing package path\n");
        else pkg_install(arg);
    } else if (s_eq(cmd, "remove") || s_eq(cmd, "uninstall")) {
        if (!arg[0]) term_puts("[pkg] remove failed: missing application name\n");
        else pkg_remove(arg);
    } else if (s_eq(cmd, "list") || s_eq(cmd, "ls")) {
        pkg_list();
    } else if (s_eq(cmd, "run") || s_eq(cmd, "start")) {
        if (!arg[0]) term_puts("[pkg] run failed: missing application name\n");
        else pkg_run(arg);
    } else {
        term_puts("[pkg] unknown subcommand: ");
        term_puts(cmd);
        term_puts(" (try 'pkg help')\n");
    }
}

void pkg_init(void)
{
    u32 sz = 0;
    int isd = 0;
    int n = pkg_app_count();
    serial_puts("[kernel] pkg: /apps ");
    if (vfs_stat(APPS_DIR, &sz, &isd) != 0 || !isd) serial_puts("not present");
    else serial_puts("ready");
    serial_puts(", apps=");
    serial_u((u32)n);
    serial_puts("\n");
}
