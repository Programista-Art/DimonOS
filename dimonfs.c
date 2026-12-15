/* Shared FAT16 service used by the desktop, Terminal, and loadable apps.
 * The implementation deliberately supports short 8.3 names only.  It accepts
 * the historical small DimonOS FAT16 geometry while validating every BPB and
 * cluster-chain access against the attached image.
 */
#include "dimonfs.h"

#ifndef BAREMETAL
#include <stdio.h>
#define FS_LOCK()   ((void)0)
#define FS_UNLOCK() ((void)0)
#else
void *kmalloc(size_t size);
void  kfree(void *ptr);
#define FS_LOCK()   dimonfs_lock()
#define FS_UNLOCK() dimonfs_unlock()
#endif

#define ATTR_DIR 0x10u
#define ATTR_VOLUME 0x08u
#define ATTR_LFN 0x0fu
#define FAT_EOC 0xfff8u

typedef struct {
    uint8_t *image;
    uint32_t sectors;
    uint16_t reserved;
    uint8_t fats;
    uint8_t spc;
    uint16_t spf;
    uint16_t root_entries;
    uint32_t root_lba;
    uint32_t root_sectors;
    uint32_t data_lba;
    uint32_t clusters;
    uint32_t cluster_bytes;
} Fat;

typedef struct { int root; uint16_t cluster; } Dir;

/* Dirty-sector bitmap: only modified LBAs are written back on sync. */
#define FS_MAX_SECTORS DISK_MAX_SECTORS
static uint8_t g_dirty[(FS_MAX_SECTORS + 7) / 8];

#ifdef BAREMETAL
static void dirty_clear(void) {
    memset(g_dirty, 0, sizeof(g_dirty));
}
#endif

static void dirty_set(uint32_t lba, uint32_t count) {
    for (uint32_t i = 0; i < count && (lba + i) < FS_MAX_SECTORS; i++) {
        uint32_t s = lba + i;
        g_dirty[s >> 3] |= (uint8_t)(1u << (s & 7u));
    }
}

#ifdef BAREMETAL
static int dirty_get(uint32_t lba) {
    if (lba >= FS_MAX_SECTORS) return 0;
    return (g_dirty[lba >> 3] >> (lba & 7u)) & 1;
}
#ifdef DIMON_SELFTEST
static int g_dimonfs_write_yield_hook = 0;
void dimonfs_set_write_yield_hook(int enable) {
    __atomic_store_n(&g_dimonfs_write_yield_hook, enable ? 1 : 0, __ATOMIC_RELEASE);
}
#endif
#endif

/* Mark every sector touched by [p, p+n) of the cached image as dirty. */
static void dirty_ptr(Fat *f, const void *p, size_t n) {
    if (!f || !f->image || !p || n == 0) return;
    const uint8_t *b = (const uint8_t *)p;
    size_t img_bytes = (size_t)f->sectors * 512u;
    if (b < f->image || (size_t)(b - f->image) >= img_bytes) return;
    size_t off = (size_t)(b - f->image);
    if (n > img_bytes - off) n = img_bytes - off;
    uint32_t lba = (uint32_t)(off / 512u);
    uint32_t count = (uint32_t)(((off % 512u) + n + 511u) / 512u);
    dirty_set(lba, count);
}

static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t rd32(const uint8_t *p) { return (uint32_t)rd16(p) | ((uint32_t)rd16(p + 2) << 16); }
static void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static void wr32(uint8_t *p, uint32_t v) { wr16(p, (uint16_t)v); wr16(p + 2, (uint16_t)(v >> 16)); }

static int mount_fs(DimonDisk *dk, Fat *f) {
    if (!dk || !dk->disk_data || !dk->disk_sectors) return DFS_ERR_NODISK;
    uint8_t *b = dk->disk_data;
    if (dk->disk_sectors > DISK_MAX_SECTORS || rd16(b + 11) != 512 ||
        b[13] == 0 || (b[13] & (b[13] - 1)) != 0 || !rd16(b + 14) ||
        !b[16] || !rd16(b + 22) || b[510] != 0x55 || b[511] != 0xaa)
        return DFS_ERR_INVALID;
    uint32_t total = rd16(b + 19);
    if (!total) total = rd32(b + 32);
    if (!total || total > dk->disk_sectors) return DFS_ERR_INVALID;
    memset(f, 0, sizeof(*f));
    f->image = b; f->sectors = total; f->reserved = rd16(b + 14);
    f->fats = b[16]; f->spc = b[13]; f->spf = rd16(b + 22);
    f->root_entries = rd16(b + 17);
    if (!f->root_entries) return DFS_ERR_INVALID;
    uint64_t root_sectors = ((uint64_t)f->root_entries * 32ULL + 511ULL) / 512ULL;
    uint64_t root_lba = (uint64_t)f->reserved + (uint64_t)f->fats * (uint64_t)f->spf;
    uint64_t data_lba = root_lba + root_sectors;
    if (root_lba >= total || data_lba >= total) return DFS_ERR_INVALID;
    f->root_sectors = (uint32_t)root_sectors;
    f->root_lba = (uint32_t)root_lba;
    f->data_lba = (uint32_t)data_lba;
    f->clusters = (total - f->data_lba) / f->spc;
    f->cluster_bytes = (uint32_t)f->spc * 512u;
    if (!f->clusters || f->clusters > 0xFFEDu ||
        (uint64_t)f->spf * 256ULL < (uint64_t)f->clusters + 2ULL)
        return DFS_ERR_INVALID;
    return DFS_OK;
}

static uint16_t fat_get(Fat *f, uint16_t c) {
    if (c >= f->clusters + 2u) return 0xffff;
    uint64_t off = (uint64_t)f->reserved * 512ULL + (uint64_t)c * 2ULL;
    if (off + 2ULL > (uint64_t)f->sectors * 512ULL) return 0xffff;
    return rd16(f->image + off);
}

static void fat_set(Fat *f, uint16_t c, uint16_t value) {
    if (c < 2 || c >= f->clusters + 2u) return;
    for (uint8_t n = 0; n < f->fats; n++) {
        uint64_t off = ((uint64_t)f->reserved + (uint64_t)n * (uint64_t)f->spf) * 512ULL + (uint64_t)c * 2ULL;
        if (off + 2ULL > (uint64_t)f->sectors * 512ULL) continue;
        wr16(f->image + off, value);
        dirty_ptr(f, f->image + off, 2);
    }
}

static uint8_t *cluster_ptr(Fat *f, uint16_t c) {
    if (c < 2 || c >= f->clusters + 2u) return NULL;
    uint64_t lba = (uint64_t)f->data_lba + ((uint64_t)c - 2ULL) * (uint64_t)f->spc;
    if (lba >= f->sectors || (uint64_t)f->spc > (uint64_t)f->sectors - lba) return NULL;
    return f->image + (size_t)lba * 512u;
}

static int valid_char(unsigned char c) {
    if (c >= 'a' && c <= 'z') return 1;
    if (c >= 'A' && c <= 'Z') return 1;
    if (c >= '0' && c <= '9') return 1;
    return c == '$' || c == '%' || c == '\'' || c == '-' || c == '_' ||
           c == '@' || c == '~' || c == '`' || c == '!' || c == '(' ||
           c == ')' || c == '{' || c == '}' || c == '^' || c == '#';
}

static int name83(const char *s, uint8_t out[11]) {
    if (!s) return DFS_ERR_NAME;
    while (*s == ' ' || *s == '\t') s++;
    if (!*s) return DFS_ERR_NAME;
    if (!strcmp(s, ".")) { memset(out, ' ', 11); out[0] = '.'; return DFS_OK; }
    if (!strcmp(s, "..")) { memset(out, ' ', 11); out[0] = out[1] = '.'; return DFS_OK; }
    memset(out, ' ', 11);
    size_t slen = strlen(s);
    while (slen > 0 && (s[slen - 1] == ' ' || s[slen - 1] == '\t')) slen--;
    int base = 0, ext = 0, seen_dot = 0;
    for (size_t i = 0; i < slen; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c == '.') {
            if (seen_dot || base == 0) return DFS_ERR_NAME;
            seen_dot = 1; continue;
        }
        if (c >= 0x80 || !valid_char(c)) return DFS_ERR_NAME;
        if (c >= 'a' && c <= 'z') c = (unsigned char)(c - 32);
        if (!seen_dot) { if (base >= 8) return DFS_ERR_NAME; out[base++] = c; }
        else { if (ext >= 3) return DFS_ERR_NAME; out[8 + ext++] = c; }
    }
    return (base && (!seen_dot || ext)) ? DFS_OK : DFS_ERR_NAME;
}

static void display_name(const uint8_t *e, char out[13]) {
    int p = 0;
    for (int i = 0; i < 8 && e[i] != ' '; i++) out[p++] = (char)e[i];
    if (e[8] != ' ') {
        out[p++] = '.';
        for (int i = 8; i < 11 && e[i] != ' '; i++) out[p++] = (char)e[i];
    }
    out[p] = 0;
}

static int entry_usable(const uint8_t *e) {
    return e[0] != 0 && e[0] != 0xe5 && e[11] != ATTR_LFN && !(e[11] & ATTR_VOLUME);
}

static int dir_entry_at(Fat *f, Dir d, uint32_t slot, uint8_t **out) {
    if (d.root) {
        if (slot >= f->root_entries) return DFS_ERR_NOT_FOUND;
        uint64_t off = (uint64_t)f->root_lba * 512ULL + (uint64_t)slot * 32ULL;
        if (off + 32ULL > (uint64_t)f->sectors * 512ULL) return DFS_ERR_INVALID;
        *out = f->image + off;
        return DFS_OK;
    }
    uint32_t per = f->cluster_bytes / 32u;
    uint32_t clus_idx = slot / per;
    uint32_t rem = slot % per;
    uint16_t c = d.cluster;
    if (c < 2 || c >= f->clusters + 2u) return DFS_ERR_INVALID;
    uint32_t guard = 0;
    while (clus_idx--) {
        uint16_t next = fat_get(f, c);
        if (next >= FAT_EOC) return DFS_ERR_NOT_FOUND;
        if (next < 2 || next >= f->clusters + 2u || ++guard > f->clusters) return DFS_ERR_INVALID;
        c = next;
    }
    uint8_t *p = cluster_ptr(f, c);
    if (!p) return DFS_ERR_INVALID;
    *out = p + rem * 32u;
    return DFS_OK;
}

static int find_in_dir(Fat *f, Dir d, const uint8_t n[11], uint8_t **entry) {
    uint32_t limit = d.root ? f->root_entries : f->clusters * (f->cluster_bytes / 32u);
    for (uint32_t i = 0; i < limit; i++) {
        uint8_t *e; int rc = dir_entry_at(f, d, i, &e);
        if (rc) return rc;
        if (e[0] == 0) return DFS_ERR_NOT_FOUND;
        if (entry_usable(e) && !memcmp(e, n, 11)) { *entry = e; return DFS_OK; }
    }
    return DFS_ERR_NOT_FOUND;
}

static int next_component(const char **path, char out[13]) {
    const char *p = *path;
    while (*p == '/' || *p == '\\') p++;
    if (!*p) { *path = p; return 0; }
    int n = 0;
    while (*p && *p != '/' && *p != '\\') {
        if (n >= 12) return DFS_ERR_NAME;
        out[n++] = *p++;
    }
    out[n] = 0; *path = p; return 1;
}

static int resolve_dir(Fat *f, const char *path, Dir *out) {
    Dir d = { 1, 0 }; char part[13];
    if (!path || !*path || !strcmp(path, "/")) { *out = d; return DFS_OK; }
    for (;;) {
        int more = next_component(&path, part);
        if (more <= 0) { if (more < 0) return more; *out = d; return DFS_OK; }
        if (!strcmp(part, ".")) continue;
        if (!strcmp(part, "..") && d.root) continue;
        uint8_t n[11], *e; int rc = name83(part, n);
        if (rc) return rc;
        rc = find_in_dir(f, d, n, &e); if (rc) return rc;
        if (!(e[11] & ATTR_DIR)) return DFS_ERR_NOT_DIR;
        uint16_t c = rd16(e + 26);
        if (!strcmp(part, "..") && c == 0) d = (Dir){1, 0};
        else { if (!cluster_ptr(f, c)) return DFS_ERR_INVALID; d = (Dir){0, c}; }
    }
}

static int split_parent(Fat *f, const char *path, Dir *parent, uint8_t leaf[11]) {
    if (!path || !*path) return DFS_ERR_INVALID;
    char clean[260]; size_t n = strlen(path);
    if (n >= sizeof(clean)) return DFS_ERR_NAME;
    memcpy(clean, path, n + 1);
    while (n > 1 && (clean[n - 1] == '/' || clean[n - 1] == '\\')) clean[--n] = 0;
    char *slash = NULL;
    for (char *p = clean; *p; p++) if (*p == '/' || *p == '\\') slash = p;
    char name[260];
    if (slash) {
        strcpy(name, slash + 1);
        if (slash == clean) clean[1] = 0;
        else *slash = 0;
    } else {
        strcpy(name, clean);
        strcpy(clean, "/");
    }
    /* Reject physical dot entries so mutating operations (remove/write/
     * mkdir/rename) can never delete or overwrite "." or ".." inside a
     * directory. resolve_dir still accepts them for navigation. */
    if (!strcmp(name, ".") || !strcmp(name, "..")) return DFS_ERR_NAME;
    int rc = name83(name, leaf); if (rc) return rc;
    return resolve_dir(f, clean, parent);
}

static int resolve_entry(Fat *f, const char *path, Dir *parent, uint8_t **entry) {
    uint8_t n[11]; int rc = split_parent(f, path, parent, n);
    return rc ? rc : find_in_dir(f, *parent, n, entry);
}

static int alloc_cluster(Fat *f, uint16_t *out) {
    for (uint32_t c = 2; c < f->clusters + 2u && c <= 0xffef; c++) {
        if (fat_get(f, (uint16_t)c) == 0) {
            fat_set(f, (uint16_t)c, 0xffff); { uint8_t *cp = cluster_ptr(f, (uint16_t)c); memset(cp, 0, f->cluster_bytes); dirty_ptr(f, cp, f->cluster_bytes); }
            *out = (uint16_t)c; return DFS_OK;
        }
    }
    return DFS_ERR_NO_SPACE;
}

static void free_chain(Fat *f, uint16_t c) {
    uint32_t guard = 0;
    while (c >= 2 && c < f->clusters + 2u && guard++ <= f->clusters) {
        uint16_t next = fat_get(f, c); fat_set(f, c, 0);
        if (next >= FAT_EOC) break;
        c = next;
    }
}

static int new_entry(Fat *f, Dir d, uint8_t **out) {
    uint32_t per = f->cluster_bytes / 32u;
    uint32_t limit = d.root ? f->root_entries : f->clusters * per;
    for (uint32_t i = 0; i < limit; i++) {
        uint8_t *e; int rc = dir_entry_at(f, d, i, &e);
        if (rc == DFS_ERR_NOT_FOUND && !d.root) {
            uint16_t last = d.cluster, next; uint32_t guard = 0;
            while ((next = fat_get(f, last)) < FAT_EOC) {
                if (next < 2 || ++guard > f->clusters) return DFS_ERR_INVALID;
                last = next;
            }
            uint16_t added; rc = alloc_cluster(f, &added); if (rc) return rc;
            fat_set(f, last, added); *out = cluster_ptr(f, added); return DFS_OK;
        }
        if (rc) return rc;
        if (e[0] == 0 || e[0] == 0xe5) { *out = e; return DFS_OK; }
    }
    return DFS_ERR_NO_SPACE;
}

static void fill_info(const uint8_t *e, Dimon64DirEnt *out) {
    memset(out, 0, sizeof(*out)); display_name(e, out->name);
    out->attributes = e[11]; out->first_cluster = rd16(e + 26); out->size = rd32(e + 28);
}

static int dimonfs_sync_locked(DimonDisk *dk);

static int dimonfs_stat_locked(DimonDisk *dk, const char *path, Dimon64DirEnt *out) {
    Fat f; int rc = mount_fs(dk, &f); if (rc) return rc;
    if (!path || !out) return DFS_ERR_INVALID;
    if (!strcmp(path, "/") || !*path) {
        memset(out, 0, sizeof(*out)); strcpy(out->name, "/"); out->attributes = ATTR_DIR; return DFS_OK;
    }
    Dir d; uint8_t *e; rc = resolve_entry(&f, path, &d, &e); if (!rc) fill_info(e, out); return rc;
}

static int dimonfs_list_locked(DimonDisk *dk, const char *path, uint32_t index, Dimon64DirEnt *out) {
    Fat f; Dir d; int rc = mount_fs(dk, &f); if (rc) return rc;
    if (!out) return DFS_ERR_INVALID;
    rc = resolve_dir(&f, path, &d);
    if (rc) return rc;
    uint32_t limit = d.root ? f.root_entries : f.clusters * (f.cluster_bytes / 32u), visible = 0;
    for (uint32_t i = 0; i < limit; i++) {
        uint8_t *e; rc = dir_entry_at(&f, d, i, &e); if (rc) return DFS_ERR_NOT_FOUND;
        if (e[0] == 0) break;
        if (entry_usable(e)) { if (visible++ == index) { fill_info(e, out); return DFS_OK; } }
    }
    return DFS_ERR_NOT_FOUND;
}

static int dimonfs_read_locked(DimonDisk *dk, const char *path, uint32_t offset, void *buf, uint32_t cap, uint32_t *size) {
    Fat f; Dir d; uint8_t *e; int rc = mount_fs(dk, &f); if (rc) return rc;
    if ((!buf && cap) || !size) return DFS_ERR_INVALID;
    rc = resolve_entry(&f, path, &d, &e); if (rc) return rc;
    if (e[11] & ATTR_DIR) return DFS_ERR_IS_DIR;
    uint32_t len = rd32(e + 28); *size = len; if (offset >= len) return 0;
    uint32_t take = len - offset; if (take > cap) take = cap;
    if (take == 0) return 0;
    uint16_t c = rd16(e + 26); uint32_t skip = offset, done = 0, guard = 0;
    if (c < 2 || c >= f.clusters + 2u) return DFS_ERR_INVALID;
    while (skip >= f.cluster_bytes) {
        c = fat_get(&f, c); skip -= f.cluster_bytes;
        if (c < 2 || c >= f.clusters + 2u || c >= FAT_EOC || ++guard > f.clusters) return DFS_ERR_INVALID;
    }
    while (done < take) {
        uint8_t *p = cluster_ptr(&f, c); if (!p) return DFS_ERR_INVALID;
        uint32_t chunk = f.cluster_bytes - skip; if (chunk > take - done) chunk = take - done;
        memcpy((uint8_t *)buf + done, p + skip, chunk); done += chunk; skip = 0;
        if (done < take) { c = fat_get(&f, c); if (c < 2 || c >= f.clusters + 2u || c >= FAT_EOC || ++guard > f.clusters) return DFS_ERR_INVALID; }
    }
    return (int)done;
}

static int dimonfs_write_locked(DimonDisk *dk, const char *path, const void *buf, uint32_t len, int create, int truncate) {
    Fat f; Dir d; uint8_t *e = NULL; uint8_t n[11]; int rc = mount_fs(dk, &f); if (rc) return rc;
    if (!dk->disk_writable) return DFS_ERR_READ_ONLY;
    if ((!buf && len) || !truncate) return DFS_ERR_INVALID;
    rc = split_parent(&f, path, &d, n); if (rc) return rc;
    rc = find_in_dir(&f, d, n, &e);
    if (rc == DFS_ERR_NOT_FOUND) {
        if (!create) return rc;
        rc = new_entry(&f, d, &e);
        if (rc) return rc;
        memset(e, 0, 32); memcpy(e, n, 11); e[11] = 0x20; dirty_ptr(&f, e, 32);
    } else if (rc) return rc;
    if (e[11] & ATTR_DIR) return DFS_ERR_IS_DIR;
    uint32_t need = len ? (uint32_t)(((uint64_t)len + (uint64_t)f.cluster_bytes - 1ULL) / (uint64_t)f.cluster_bytes) : 0;
    uint32_t free_count = 0; for (uint32_t c = 2; c < f.clusters + 2u; c++) if (fat_get(&f, (uint16_t)c) == 0) free_count++;
    uint16_t old = rd16(e + 26); uint32_t old_count = 0, guard = 0;
    for (uint16_t c = old; c >= 2 && c < FAT_EOC && guard++ <= f.clusters; c = fat_get(&f, c)) old_count++;
    if (need > free_count + old_count) return DFS_ERR_NO_SPACE;
    if (old >= 2) free_chain(&f, old);
    wr16(e + 26, 0); wr32(e + 28, 0); dirty_ptr(&f, e, 32);
    uint16_t first = 0, prev = 0; uint32_t done = 0;
    for (uint32_t i = 0; i < need; i++) {
        uint16_t c; rc = alloc_cluster(&f, &c);
        if (rc) { if (first) free_chain(&f, first); e[0] = 0xe5; dirty_ptr(&f, e, 32); return rc; }
        if (!first) first = c;
        if (prev) fat_set(&f, prev, c);
        prev = c;
        uint32_t chunk = len - done; if (chunk > f.cluster_bytes) chunk = f.cluster_bytes;
        { uint8_t *cp = cluster_ptr(&f, c); memcpy(cp, (const uint8_t *)buf + done, chunk); dirty_ptr(&f, cp, chunk); done += chunk; }
    }
#if defined(BAREMETAL) && defined(DIMON_SELFTEST)
    /* S0.8: Hold dimonfs_lock across a deliberate thread_yield() mid-write so concurrent
     * Ring 3 ELF spawns deterministically contend on the lock without corrupting FAT/g_dirty. */
    if (__atomic_load_n(&g_dimonfs_write_yield_hook, __ATOMIC_ACQUIRE)) {
        dimonfs_selftest_yield_hook();
    }
#endif
    wr16(e + 26, first); wr32(e + 28, len); dirty_ptr(&f, e, 32); return dimonfs_sync_locked(dk);
}

static int dimonfs_mkdir_locked(DimonDisk *dk, const char *path) {
    Fat f; Dir parent; uint8_t n[11], *e; int rc = mount_fs(dk, &f); if (rc) return rc;
    if (!dk->disk_writable) return DFS_ERR_READ_ONLY;
    rc = split_parent(&f, path, &parent, n); if (rc) return rc;
    if (!find_in_dir(&f, parent, n, &e)) return DFS_ERR_EXISTS;
    uint16_t c; rc = alloc_cluster(&f, &c); if (rc) return rc;
    rc = new_entry(&f, parent, &e); if (rc) { free_chain(&f, c); return rc; }
    memset(e, 0, 32); memcpy(e, n, 11); e[11] = ATTR_DIR; wr16(e + 26, c); dirty_ptr(&f, e, 32);
    uint8_t *p = cluster_ptr(&f, c);
    if (!p) { free_chain(&f, c); e[0] = 0xe5; dirty_ptr(&f, e, 32); return DFS_ERR_INVALID; }
    memset(p, 0, f.cluster_bytes);
    memset(p, ' ', 11); p[0] = '.'; p[11] = ATTR_DIR; wr16(p + 26, c);
    memset(p + 32, ' ', 11); p[32] = p[33] = '.'; p[43] = ATTR_DIR; wr16(p + 58, parent.root ? 0 : parent.cluster);
    dirty_ptr(&f, p, f.cluster_bytes);
    return dimonfs_sync_locked(dk);
}

static int dimonfs_remove_locked(DimonDisk *dk, const char *path) {
    Fat f; Dir d; uint8_t *e; int rc = mount_fs(dk, &f); if (rc) return rc;
    if (!dk->disk_writable) return DFS_ERR_READ_ONLY;
    rc = resolve_entry(&f, path, &d, &e); if (rc) return rc;
    uint16_t c = rd16(e + 26);
    if (e[11] & ATTR_DIR) {
        Dir child = {0, c}; uint32_t limit = f.clusters * (f.cluster_bytes / 32u);
        for (uint32_t i = 0; i < limit; i++) {
            uint8_t *x; rc = dir_entry_at(&f, child, i, &x); if (rc) break;
            if (x[0] == 0) break;
            if (entry_usable(x) && !(x[0] == '.' && (x[1] == ' ' || x[1] == '.'))) return DFS_ERR_NOT_EMPTY;
        }
    }
    if (c >= 2) free_chain(&f, c);
    e[0] = 0xe5; dirty_ptr(&f, e, 32);
    return dimonfs_sync_locked(dk);
}

static int dimonfs_rename_locked(DimonDisk *dk, const char *oldp, const char *newp) {
    Fat f; Dir olddir, newdir; uint8_t *old, *exists, nn[11]; int rc = mount_fs(dk, &f); if (rc) return rc;
    if (!dk->disk_writable) return DFS_ERR_READ_ONLY;
    rc = resolve_entry(&f, oldp, &olddir, &old); if (rc) return rc;
    rc = split_parent(&f, newp, &newdir, nn); if (rc) return rc;
    if (!find_in_dir(&f, newdir, nn, &exists)) return DFS_ERR_EXISTS;
    /* Refuse to move a directory into itself or one of its descendants. */
    if (old[11] & ATTR_DIR) {
        uint16_t move_clus = rd16(old + 26);
        Dir up = newdir;
        uint32_t guard = 0;
        for (;;) {
            if (!up.root && up.cluster == move_clus) return DFS_ERR_INVALID;
            if (up.root) break;
            uint8_t dotdot[11], *pe;
            if (name83("..", dotdot)) return DFS_ERR_INVALID;
            if (find_in_dir(&f, up, dotdot, &pe)) return DFS_ERR_INVALID;
            uint16_t c = rd16(pe + 26);
            if (c == 0) up = (Dir){1, 0};
            else {
                if (!cluster_ptr(&f, c)) return DFS_ERR_INVALID;
                up = (Dir){0, c};
            }
            if (++guard > f.clusters) return DFS_ERR_INVALID;
        }
    }
    uint8_t copy[32]; memcpy(copy, old, 32); memcpy(copy, nn, 11);
    if (olddir.root == newdir.root && olddir.cluster == newdir.cluster) { memcpy(old, copy, 32); dirty_ptr(&f, old, 32); }
    else {
        uint8_t *ne; rc = new_entry(&f, newdir, &ne); if (rc) return rc;
        memcpy(ne, copy, 32); dirty_ptr(&f, ne, 32); old[0] = 0xe5; dirty_ptr(&f, old, 32);
        if ((copy[11] & ATTR_DIR) && rd16(copy + 26) >= 2) {
            uint8_t *dir = cluster_ptr(&f, rd16(copy + 26));
            if (dir) { wr16(dir + 32 + 26, newdir.root ? 0 : newdir.cluster); dirty_ptr(&f, dir + 32, 32); }
        }
    }
    return dimonfs_sync_locked(dk);
}

static int dimonfs_copy_locked(DimonDisk *dk, const char *src, const char *dst) {
    Fat f; Dir sd, dd; uint8_t sn[11], dn[11];
    int rc = mount_fs(dk, &f); if (rc) return rc;
    rc = split_parent(&f, src, &sd, sn); if (rc) return rc;
    rc = split_parent(&f, dst, &dd, dn); if (rc) return rc;
    /* Identical source and destination: nothing to copy, leave the disk alone. */
    if (sd.root == dd.root && sd.cluster == dd.cluster && !memcmp(sn, dn, 11))
        return DFS_OK;
    uint8_t *e;
    rc = find_in_dir(&f, sd, sn, &e); if (rc) return rc;
    if (e[11] & ATTR_DIR) return DFS_ERR_IS_DIR;
    uint32_t len = rd32(e + 28);
#ifndef BAREMETAL
    /* Host build: stage through a heap buffer instead of guest RAM. */
    if (len > 0x00800000u) return DFS_ERR_TOO_LARGE;
    uint8_t *buf = (uint8_t *)malloc(len ? len : 1u);
    if (!buf) return DFS_ERR_NO_SPACE;
    uint32_t size = 0;
    rc = dimonfs_read_locked(dk, src, 0, buf, len, &size);
    if (rc < 0) { free(buf); return rc; }
    rc = dimonfs_write_locked(dk, dst, buf, size, 1, 1);
    free(buf);
    return rc;
#else
    /* Bare-metal: stage through kmalloc (backed by paged kernel heap). */
    if (len > 0x00400000u) return DFS_ERR_TOO_LARGE;
    uint8_t *buf = (uint8_t *)kmalloc(len ? len : 1u);
    if (!buf) return DFS_ERR_NO_SPACE;
    uint32_t size = 0;
    rc = dimonfs_read_locked(dk, src, 0, buf, len, &size);
    if (rc < 0) { kfree(buf); return rc; }
    rc = dimonfs_write_locked(dk, dst, buf, size, 1, 1);
    kfree(buf);
    return rc;
#endif
}

static int dimonfs_sync_locked(DimonDisk *dk) {
#ifdef BAREMETAL
    /* Bare-metal write-back of modified (dirty) sectors to the ATA data disk
     * using LBA28 PIO. The in-memory sector cache stays authoritative; only
     * LBAs touched since the last sync are pushed, then the drive is flushed.
     * Embedded read-only fallback has no block device and needs no write-back. */
    if (!dk || !dk->disk_data || !dk->disk_sectors) return DFS_ERR_NODISK;
    if (!dk->disk_writable) return DFS_ERR_READ_ONLY;
    if (!dk->block_device || !dk->block_device->write) return DFS_OK;

    uint32_t total = dk->disk_sectors;
    uint32_t lba = 0;
    int wrote = 0;
    while (lba < total) {
        if (!dirty_get(lba)) { lba++; continue; }
        /* Coalesce consecutive dirty sectors into one write burst. */
        uint32_t run = 1;
        while (lba + run < total && run < 32u && dirty_get(lba + run)) run++;
        int rc = dk->block_device->write(dk->block_device->context, lba, run,
                                         dk->disk_data + (size_t)lba * 512u);
        if (rc != 0) return DFS_ERR_IO;
        lba += run;
        wrote = 1;
    }
    if (wrote && dk->block_device->flush) {
        if (dk->block_device->flush(dk->block_device->context) != 0) return DFS_ERR_IO;
    }
    dirty_clear();
    return DFS_OK;
#else
    if (!dk || !dk->disk_path[0]) {
        /* Hosted block-device backend (tests): same write-back contract. */
        if (!dk || !dk->disk_data || !dk->disk_sectors) return DFS_ERR_NODISK;
        if (dk->block_device && dk->block_device->write) {
            uint32_t remaining = dk->disk_sectors, lba = 0;
            while (remaining > 0) {
                uint32_t chunk = remaining > 32u ? 32u : remaining;
                if (dk->block_device->write(dk->block_device->context, lba, chunk,
                                            dk->disk_data + (size_t)lba * 512u) != 0)
                    return DFS_ERR_IO;
                lba += chunk;
                remaining -= chunk;
            }
            if (dk->block_device->flush &&
                dk->block_device->flush(dk->block_device->context) != 0) return DFS_ERR_IO;
        }
        return DFS_OK;
    }
    FILE *fp = fopen(dk->disk_path, "r+b"); if (!fp) return DFS_ERR_IO;
    size_t bytes = (size_t)dk->disk_sectors * 512u;
    int ok = fwrite(dk->disk_data, 1, bytes, fp) == bytes && fflush(fp) == 0;
    if (fclose(fp) != 0) ok = 0;
    return ok ? DFS_OK : DFS_ERR_IO;
#endif
}

int dimonfs_stat(DimonDisk *dk, const char *path, Dimon64DirEnt *out) {
    FS_LOCK();
    int rc = dimonfs_stat_locked(dk, path, out);
    FS_UNLOCK();
    return rc;
}

int dimonfs_list(DimonDisk *dk, const char *path, uint32_t index, Dimon64DirEnt *out) {
    FS_LOCK();
    int rc = dimonfs_list_locked(dk, path, index, out);
    FS_UNLOCK();
    return rc;
}

int dimonfs_read(DimonDisk *dk, const char *path, uint32_t offset, void *buf, uint32_t cap, uint32_t *size) {
    FS_LOCK();
    int rc = dimonfs_read_locked(dk, path, offset, buf, cap, size);
    FS_UNLOCK();
    return rc;
}

int dimonfs_write(DimonDisk *dk, const char *path, const void *buf, uint32_t len, int create, int truncate) {
    FS_LOCK();
    int rc = dimonfs_write_locked(dk, path, buf, len, create, truncate);
    FS_UNLOCK();
    return rc;
}

int dimonfs_mkdir(DimonDisk *dk, const char *path) {
    FS_LOCK();
    int rc = dimonfs_mkdir_locked(dk, path);
    FS_UNLOCK();
    return rc;
}

int dimonfs_remove(DimonDisk *dk, const char *path) {
    FS_LOCK();
    int rc = dimonfs_remove_locked(dk, path);
    FS_UNLOCK();
    return rc;
}

int dimonfs_rename(DimonDisk *dk, const char *oldp, const char *newp) {
    FS_LOCK();
    int rc = dimonfs_rename_locked(dk, oldp, newp);
    FS_UNLOCK();
    return rc;
}

int dimonfs_copy(DimonDisk *dk, const char *src, const char *dst) {
    FS_LOCK();
    int rc = dimonfs_copy_locked(dk, src, dst);
    FS_UNLOCK();
    return rc;
}

int dimonfs_sync(DimonDisk *dk) {
    FS_LOCK();
    int rc = dimonfs_sync_locked(dk);
    FS_UNLOCK();
    return rc;
}

const char *dimonfs_error(int rc) {
    switch (rc) {
        case DFS_OK: return "success"; case DFS_ERR_NODISK: return "no disk";
        case DFS_ERR_INVALID: return "invalid FAT16 volume or path";
        case DFS_ERR_NOT_FOUND: return "not found"; case DFS_ERR_EXISTS: return "already exists";
        case DFS_ERR_NOT_DIR: return "not a directory"; case DFS_ERR_IS_DIR: return "is a directory";
        case DFS_ERR_NO_SPACE: return "disk or directory full"; case DFS_ERR_READ_ONLY: return "read-only disk";
        case DFS_ERR_NOT_EMPTY: return "directory not empty"; case DFS_ERR_NAME: return "invalid 8.3 name";
        case DFS_ERR_IO: return "host I/O failure"; case DFS_ERR_TOO_LARGE: return "file too large";
        default: return "filesystem error";
    }
}
