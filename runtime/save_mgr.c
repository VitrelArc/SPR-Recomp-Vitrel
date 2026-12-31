// Save manager implementation (runtime/save_mgr.h).
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include "platform/platform.h"
#include "save_mgr.h"

#ifndef SAVE_MGR_STANDALONE
#include "fs.h"
#include "host.h"
#else
#define rt_log(...) ((void)0)
#endif

#define PATH_BUF 1536
#define MAX_DEPTH 8
#define MAX_IMPORT_FILES 512
#define MAX_IMPORT_BYTES (256ull << 20)
#define COPY_BUF_BYTES (256u << 10)
#define MOVE_TRIES 40

static PlatMutex g_lock = PLAT_MUTEX_INIT;
static char g_override_profile[PLAT_PATH_MAX];
static char g_override_save[PLAT_PATH_MAX];

static void set_err(char *err, size_t cap, const char *msg) {
    if (err && cap) snprintf(err, cap, "%s", msg ? msg : "unknown error");
}

static int valid_id(const char *id) {
    if (!id || !*id) return 0;
    size_t n = strlen(id);
    if (n >= SAVE_MGR_ID_CAP) return 0;
    for (size_t i = 0; i < n; i++) {
        unsigned char c = (unsigned char)id[i];
        if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_'))
            return 0;
    }
    return 1;
}

static void sanitize_name(const char *in, char *out, size_t cap, const char *fallback) {
    if (!cap) return;
    size_t j = 0;
    if (in) {
        while (*in && isspace((unsigned char)*in)) in++;
        for (const char *p = in; *p && j + 1 < cap; p++) {
            unsigned char c = (unsigned char)*p;
            if (c == '\r' || c == '\n' || c == '=' || c < 0x20) continue;
            out[j++] = (char)c;
        }
        while (j > 0 && isspace((unsigned char)out[j - 1])) j--;
    }
    out[j] = 0;
    if (!out[0] && fallback) snprintf(out, cap, "%s", fallback);
}

static void sanitize_filename_part(const char *in, char *out, size_t cap) {
    size_t j = 0;
    if (in) {
        for (const char *p = in; *p && j + 1 < cap; p++) {
            unsigned char c = (unsigned char)*p;
            if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' || c == '_')
                out[j++] = (char)c;
            else if (c == ' ' && j > 0 && out[j - 1] != '-')
                out[j++] = '-';
        }
    }
    while (j > 0 && out[j - 1] == '-') j--;
    out[j] = 0;
    if (!out[0]) snprintf(out, cap, "save");
}

static int path_join2(char *out, size_t cap, const char *a, const char *b) {
    if (!a || !b || !*a || !*b) return 0;
    size_t la = strlen(a);
    while (la > 0 && (a[la - 1] == '/' || a[la - 1] == '\\')) la--;
    return snprintf(out, cap, "%.*s/%s", (int)la, a, b) < (int)cap;
}

static int path_join3(char *out, size_t cap, const char *a, const char *b, const char *c) {
    char tmp[PATH_BUF];
    return path_join2(tmp, sizeof tmp, a, b) && path_join2(out, cap, tmp, c);
}

static int is_32_hex(const char *s) {
    if (!s || strlen(s) != 32) return 0;
    for (int i = 0; i < 32; i++) {
        unsigned char c = (unsigned char)s[i];
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'))) return 0;
    }
    return 1;
}

static int same_path_prefix(const char *path, const char *prefix) {
    char ap[PATH_BUF], bp[PATH_BUF];
    if (!plat_full_path(path, ap, sizeof ap) || !plat_full_path(prefix, bp, sizeof bp)) return 0;
    size_t lb = strlen(bp);
    while (lb > 0 && (bp[lb - 1] == '/' || bp[lb - 1] == '\\')) bp[--lb] = 0;
    for (size_t i = 0; i < lb; i++) {
        char x = ap[i] == '\\' ? '/' : ap[i];
        char y = bp[i] == '\\' ? '/' : bp[i];
#ifdef _WIN32
        x = (char)tolower((unsigned char)x);
        y = (char)tolower((unsigned char)y);
#endif
        if (x != y) return 0;
    }
    return ap[lb] == 0 || ap[lb] == '/' || ap[lb] == '\\';
}

// ---- filesystem helpers (symlinks are never followed)

typedef struct { char *name; int kind; uint64_t size; } DirEnt;
typedef struct { DirEnt *e; int n, cap; } DirList;

static int dir_cb(const char *name, int kind, uint64_t size, void *ctx) {
    DirList *l = ctx;
    if (l->n == l->cap) {
        int nc = l->cap ? l->cap * 2 : 16;
        DirEnt *ne = realloc(l->e, (size_t)nc * sizeof *ne);
        if (!ne) return 0;
        l->e = ne;
        l->cap = nc;
    }
    char *copy = strdup(name);
    if (!copy) return 0;
    l->e[l->n++] = (DirEnt){copy, kind, size};
    return 1;
}

static int list_dir(const char *dir, DirList *l) {
    *l = (DirList){0};
    return plat_fs_list(dir, dir_cb, l);
}

static void free_list(DirList *l) {
    for (int i = 0; i < l->n; i++) free(l->e[i].name);
    free(l->e);
    *l = (DirList){0};
}

static int remove_tree(const char *path) {
    int kind = plat_fs_kind(path);
    if (kind == PLAT_FS_MISSING) return 0;
    if (kind == PLAT_FS_FILE) return plat_fs_unlink(path) ? -1 : 0;
    int bad = 0;
    if (kind == PLAT_FS_DIR) {
        DirList l = {0};
        list_dir(path, &l);
        for (int i = 0; i < l.n; i++) {
            char child[PATH_BUF];
            if (path_join2(child, sizeof child, path, l.e[i].name)) bad |= remove_tree(child);
            else bad = -1;
        }
        free_list(&l);
    }
    return bad | (plat_fs_rmdir(path) ? -1 : 0);
}

static int move_dir(const char *from, const char *to) {
    for (int i = 0; i < MOVE_TRIES; i++) {
        int e = plat_fs_rename(from, to, 1);
        if (!e) return 0;
        if (e != PLAT_FS_BUSY) return -1;
        plat_sleep_ms(50);
    }
    return -1;
}

static int copy_file(const char *src, const char *dst, int durable) {
    PlatFile *in = plat_fs_open(src, 0, NULL);
    if (!in) return -1;
    PlatFile *out = plat_fs_create(dst, NULL);
    if (!out) {
        plat_file_close(in);
        return -1;
    }
    uint8_t *buf = malloc(COPY_BUF_BYTES);
    if (!buf) {
        plat_file_close(in);
        plat_file_close(out);
        plat_fs_unlink(dst);
        return -1;
    }
    int ok = 1;
    for (uint64_t at = 0;;) {
        int64_t got = plat_file_pread(in, buf, COPY_BUF_BYTES, at);
        if (got < 0) { ok = 0; break; }
        if (!got) break;
        if (plat_file_pwrite(out, buf, (uint32_t)got, at) != got) { ok = 0; break; }
        at += (uint64_t)got;
    }
    if (ok && durable) ok = plat_file_fsync(out);
    free(buf);
    plat_file_close(in);
    plat_file_close(out);
    if (!ok) plat_fs_unlink(dst);
    return ok ? 0 : -1;
}

static int scan_tree_rec(const char *dir, int depth, int *files, uint64_t *bytes, int *links, int max_files, uint64_t max_bytes) {
    if (depth > MAX_DEPTH) return -1;
    int kind = plat_fs_kind(dir);
    if (kind == PLAT_FS_MISSING) return 0;
    if (kind != PLAT_FS_DIR) return -1;
    DirList l = {0};
    if (list_dir(dir, &l)) {
        free_list(&l);
        return -1;
    }
    int rc = 0;
    for (int i = 0; i < l.n && !rc; i++) {
        if (l.e[i].kind == PLAT_FS_LINK) {
            if (links) (*links)++;
            continue;
        }
        char child[PATH_BUF];
        if (!path_join2(child, sizeof child, dir, l.e[i].name)) { rc = -1; break; }
        if (l.e[i].kind == PLAT_FS_FILE) {
            (*files)++;
            *bytes += l.e[i].size;
            if ((max_files > 0 && *files > max_files) || (max_bytes > 0 && *bytes > max_bytes)) rc = -2;
        } else if (l.e[i].kind == PLAT_FS_DIR) {
            rc = scan_tree_rec(child, depth + 1, files, bytes, links, max_files, max_bytes);
        }
    }
    free_list(&l);
    return rc;
}

static int copy_tree_rec(const char *src, const char *dst, int depth, int durable) {
    if (depth > MAX_DEPTH) return -1;
    plat_file_mkdir_p(dst);
    if (plat_fs_kind(dst) != PLAT_FS_DIR) return -1;
    int sk = plat_fs_kind(src);
    if (sk == PLAT_FS_MISSING) return 0;
    if (sk != PLAT_FS_DIR) return -1;
    DirList l = {0};
    if (list_dir(src, &l)) {
        free_list(&l);
        return -1;
    }
    int rc = 0;
    for (int i = 0; i < l.n && !rc; i++) {
        if (l.e[i].kind == PLAT_FS_LINK) continue;
        char cs[PATH_BUF], cd[PATH_BUF];
        if (!path_join2(cs, sizeof cs, src, l.e[i].name) || !path_join2(cd, sizeof cd, dst, l.e[i].name)) {
            rc = -1;
            break;
        }
        if (l.e[i].kind == PLAT_FS_FILE) rc = copy_file(cs, cd, durable);
        else if (l.e[i].kind == PLAT_FS_DIR) rc = copy_tree_rec(cs, cd, depth + 1, durable);
    }
    free_list(&l);
    if (!rc && durable) plat_fs_sync_dir(dst);
    return rc;
}

static int64_t now_unix_s(void) {
    return (int64_t)(plat_unix_time_ns() / 1000000000ull);
}

static void make_timestamp_id(char *out, size_t cap, const char *parent_dir, const char *suffix) {
    uint64_t ns = plat_unix_time_ns();
    struct tm t;
    plat_gmtime((int64_t)(ns / 1000000000ull), &t);
    char base[40];
    snprintf(base, sizeof base, "%04d%02d%02d-%02d%02d%02d",
             t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec);
    for (unsigned k = 0; k < 1000; k++) {
        if (suffix && *suffix) {
            if (k == 0) snprintf(out, cap, "%s-%s", base, suffix);
            else snprintf(out, cap, "%s-%s-%u", base, suffix, k);
        } else {
            if (k == 0) snprintf(out, cap, "%s", base);
            else snprintf(out, cap, "%s-%03u", base, k);
        }
        char probe[PATH_BUF];
        if (!parent_dir || !path_join2(probe, sizeof probe, parent_dir, out) || plat_fs_kind(probe) == PLAT_FS_MISSING)
            return;
    }
}

// Parse YYYYMMDD-HHMMSS[...] timestamp into Unix seconds (UTC), 0 if unparseable.
static int64_t parse_stamp_utc(const char *s) {
    int y, mo, d, h, mi, se;
    if (!s || sscanf(s, "%4d%2d%2d-%2d%2d%2d", &y, &mo, &d, &h, &mi, &se) != 6) return 0;
    if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > 31 || h < 0 || h > 23 || mi < 0 || mi > 59 || se < 0 || se > 60)
        return 0;
    struct tm t = {0};
    t.tm_year = y - 1900;
    t.tm_mon = mo - 1;
    t.tm_mday = d;
    t.tm_hour = h;
    t.tm_min = mi;
    t.tm_sec = se;
#ifdef _WIN32
    return (int64_t)_mkgmtime(&t);
#else
    return (int64_t)timegm(&t);
#endif
}

// ---- root resolution

static int resolve_roots(char *profile_out, size_t pcap, char *save_out, size_t scap) {
    if (g_override_profile[0] && g_override_save[0]) {
        if (profile_out && pcap) snprintf(profile_out, pcap, "%s", g_override_profile);
        if (save_out && scap) snprintf(save_out, scap, "%s", g_override_save);
        return 1;
    }
#ifndef SAVE_MGR_STANDALONE
    return fs_host_save_paths(profile_out, pcap, save_out, scap);
#else
    return 0;
#endif
}

static int copy_active_save_to(const char *save_root, const char *dst, int durable) {
    if (g_override_profile[0] && g_override_save[0])
        return copy_tree_rec(save_root, dst, 0, durable);
#ifndef SAVE_MGR_STANDALONE
    (void)save_root;
    (void)durable;
    return fs_host_copy_active_save(dst);
#else
    return copy_tree_rec(save_root, dst, 0, durable);
#endif
}

void save_mgr_set_roots(const char *profile_dir, const char *save_root) {
    plat_mutex_lock(&g_lock);
    if (profile_dir && *profile_dir && save_root && *save_root) {
        snprintf(g_override_profile, sizeof g_override_profile, "%s", profile_dir);
        snprintf(g_override_save, sizeof g_override_save, "%s", save_root);
    } else {
        g_override_profile[0] = 0;
        g_override_save[0] = 0;
    }
    plat_mutex_unlock(&g_lock);
}

int save_mgr_profile_dir(char *out, size_t cap) {
    plat_mutex_lock(&g_lock);
    int ok = resolve_roots(out, cap, NULL, 0);
    plat_mutex_unlock(&g_lock);
    return ok;
}

// ---- slots.ini persistence

typedef struct {
    char id[SAVE_MGR_ID_CAP];
    char name[SAVE_MGR_NAME_CAP];
    int64_t created;
    int64_t updated;
} SlotRec;

typedef struct {
    char active[SAVE_MGR_ID_CAP];
    SlotRec s[SAVE_MGR_MAX_SLOTS];
    int n;
} SlotDb;

static int slot_db_find(const SlotDb *db, const char *id) {
    for (int i = 0; i < db->n; i++)
        if (!strcmp(db->s[i].id, id)) return i;
    return -1;
}

static SlotRec *slot_db_get_or_add(SlotDb *db, const char *id) {
    int idx = slot_db_find(db, id);
    if (idx >= 0) return &db->s[idx];
    if (db->n >= SAVE_MGR_MAX_SLOTS || !valid_id(id)) return NULL;
    SlotRec *r = &db->s[db->n++];
    memset(r, 0, sizeof *r);
    snprintf(r->id, sizeof r->id, "%s", id);
    snprintf(r->name, sizeof r->name, "%s", id);
    return r;
}

static void slots_ini_path(const char *profile, char *out, size_t cap) {
    path_join3(out, cap, profile, "save-slots", "slots.ini");
}

static int slot_db_save(const char *profile, const SlotDb *db) {
    char dir[PATH_BUF], path[PATH_BUF];
    if (!path_join2(dir, sizeof dir, profile, "save-slots")) return 0;
    plat_file_mkdir_p(dir);
    slots_ini_path(profile, path, sizeof path);

    char buf[16384];
    size_t len = 0;
    int w = snprintf(buf, sizeof buf, "active=%s\n", db->active);
    if (w > 0 && (size_t)w < sizeof buf) len = (size_t)w;
    for (int i = 0; i < db->n && len + 256 < sizeof buf; i++) {
        w = snprintf(buf + len, sizeof buf - len,
                     "slot.%s.name=%s\n"
                     "slot.%s.created=%lld\n"
                     "slot.%s.updated=%lld\n",
                     db->s[i].id, db->s[i].name,
                     db->s[i].id, (long long)db->s[i].created,
                     db->s[i].id, (long long)db->s[i].updated);
        if (w < 0 || (size_t)w >= sizeof buf - len) break;
        len += (size_t)w;
    }
    return plat_file_write_atomic(path, buf, len) != 0;
}

static void slot_db_load(const char *profile, SlotDb *db) {
    memset(db, 0, sizeof *db);
    char path[PATH_BUF];
    slots_ini_path(profile, path, sizeof path);
    uint64_t sz = 0;
    uint8_t *raw = plat_file_read(path, &sz);
    if (raw) {
        char *p = (char *)raw;
        while (*p) {
            char *eol = strchr(p, '\n');
            if (eol) *eol = 0;
            size_t ln = strlen(p);
            if (ln > 0 && p[ln - 1] == '\r') p[--ln] = 0;
            char *eq = strchr(p, '=');
            if (eq) {
                *eq = 0;
                const char *k = p, *v = eq + 1;
                if (!strcmp(k, "active") && valid_id(v)) {
                    snprintf(db->active, sizeof db->active, "%s", v);
                } else if (!strncmp(k, "slot.", 5)) {
                    const char *dot = strchr(k + 5, '.');
                    if (dot && dot > k + 5 && (size_t)(dot - (k + 5)) < SAVE_MGR_ID_CAP) {
                        char id[SAVE_MGR_ID_CAP];
                        memcpy(id, k + 5, (size_t)(dot - (k + 5)));
                        id[dot - (k + 5)] = 0;
                        SlotRec *r = slot_db_get_or_add(db, id);
                        if (r) {
                            const char *field = dot + 1;
                            if (!strcmp(field, "name")) sanitize_name(v, r->name, sizeof r->name, id);
                            else if (!strcmp(field, "created")) r->created = strtoll(v, NULL, 10);
                            else if (!strcmp(field, "updated")) r->updated = strtoll(v, NULL, 10);
                        }
                    }
                }
            }
            if (!eol) break;
            p = eol + 1;
        }
        free(raw);
    }

    // Ensure at least the default slot exists and active points to a valid slot.
    if (db->n == 0) {
        int64_t now = now_unix_s();
        SlotRec *r = slot_db_get_or_add(db, "slot1");
        if (r) {
            snprintf(r->name, sizeof r->name, "Main");
            r->created = now;
            r->updated = now;
            snprintf(db->active, sizeof db->active, "slot1");
        }
    } else if (!db->active[0] || slot_db_find(db, db->active) < 0) {
        snprintf(db->active, sizeof db->active, "%s", db->s[0].id);
    }
}

static void next_slot_id(const SlotDb *db, char *out, size_t cap) {
    for (int i = 1; i < 10000; i++) {
        snprintf(out, cap, "slot%d", i);
        if (slot_db_find(db, out) < 0) return;
    }
    snprintf(out, cap, "slot_%lld", (long long)now_unix_s());
}

// ---- manual backups index.ini

typedef struct {
    char id[SAVE_MGR_ID_CAP];
    char label[SAVE_MGR_NAME_CAP];
    char slot[SAVE_MGR_NAME_CAP];
    int64_t created;
} BackupRec;

typedef struct {
    BackupRec b[SAVE_MGR_MAX_BACKUPS];
    int n;
} BackupDb;

static int backup_db_find(const BackupDb *db, const char *id) {
    for (int i = 0; i < db->n; i++)
        if (!strcmp(db->b[i].id, id)) return i;
    return -1;
}

static BackupRec *backup_db_get_or_add(BackupDb *db, const char *id) {
    int idx = backup_db_find(db, id);
    if (idx >= 0) return &db->b[idx];
    if (db->n >= SAVE_MGR_MAX_BACKUPS || !valid_id(id)) return NULL;
    BackupRec *r = &db->b[db->n++];
    memset(r, 0, sizeof *r);
    snprintf(r->id, sizeof r->id, "%s", id);
    snprintf(r->label, sizeof r->label, "%s", id);
    return r;
}

static void backup_index_path(const char *profile, char *out, size_t cap) {
    path_join3(out, cap, profile, "save-backups-manual", "index.ini");
}

static void backup_db_load(const char *profile, BackupDb *db) {
    memset(db, 0, sizeof *db);
    char path[PATH_BUF];
    backup_index_path(profile, path, sizeof path);
    uint64_t sz = 0;
    uint8_t *raw = plat_file_read(path, &sz);
    if (!raw) return;
    char *p = (char *)raw;
    while (*p) {
        char *eol = strchr(p, '\n');
        if (eol) *eol = 0;
        size_t ln = strlen(p);
        if (ln > 0 && p[ln - 1] == '\r') p[--ln] = 0;
        char *eq = strchr(p, '=');
        if (eq) {
            *eq = 0;
            const char *k = p, *v = eq + 1;
            if (!strncmp(k, "backup.", 7)) {
                const char *dot = strchr(k + 7, '.');
                if (dot && dot > k + 7 && (size_t)(dot - (k + 7)) < SAVE_MGR_ID_CAP) {
                    char id[SAVE_MGR_ID_CAP];
                    memcpy(id, k + 7, (size_t)(dot - (k + 7)));
                    id[dot - (k + 7)] = 0;
                    BackupRec *r = backup_db_get_or_add(db, id);
                    if (r) {
                        const char *field = dot + 1;
                        if (!strcmp(field, "label")) sanitize_name(v, r->label, sizeof r->label, id);
                        else if (!strcmp(field, "slot")) sanitize_name(v, r->slot, sizeof r->slot, "");
                        else if (!strcmp(field, "time")) r->created = strtoll(v, NULL, 10);
                    }
                }
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
    free(raw);
}

static int backup_db_save(const char *profile, const BackupDb *db) {
    char dir[PATH_BUF], path[PATH_BUF];
    if (!path_join2(dir, sizeof dir, profile, "save-backups-manual")) return 0;
    plat_file_mkdir_p(dir);
    backup_index_path(profile, path, sizeof path);

    char buf[32768];
    size_t len = 0;
    for (int i = 0; i < db->n && len + 320 < sizeof buf; i++) {
        int w = snprintf(buf + len, sizeof buf - len,
                         "backup.%s.label=%s\n"
                         "backup.%s.slot=%s\n"
                         "backup.%s.time=%lld\n",
                         db->b[i].id, db->b[i].label,
                         db->b[i].id, db->b[i].slot,
                         db->b[i].id, (long long)db->b[i].created);
        if (w < 0 || (size_t)w >= sizeof buf - len) break;
        len += (size_t)w;
    }
    return plat_file_write_atomic(path, buf, len) != 0;
}

static void record_manual_backup_meta(const char *profile, const char *id, const char *label, const char *slot_name) {
    BackupDb db;
    backup_db_load(profile, &db);
    // Drop oldest entry from index only if table is full (directory on disk still remains).
    if (db.n >= SAVE_MGR_MAX_BACKUPS && backup_db_find(&db, id) < 0) {
        memmove(&db.b[0], &db.b[1], (size_t)(db.n - 1) * sizeof db.b[0]);
        db.n--;
    }
    BackupRec *r = backup_db_get_or_add(&db, id);
    if (r) {
        sanitize_name(label, r->label, sizeof r->label, id);
        sanitize_name(slot_name, r->slot, sizeof r->slot, "");
        r->created = now_unix_s();
        backup_db_save(profile, &db);
    }
}

// ---- pending operation persistence (<profile>/save-pending.ini)

static void pending_path(const char *profile, char *out, size_t cap) {
    path_join2(out, cap, profile, "save-pending.ini");
}

static void pending_load(const char *profile, SavePending *out) {
    memset(out, 0, sizeof *out);
    char path[PATH_BUF];
    pending_path(profile, path, sizeof path);
    uint64_t sz = 0;
    uint8_t *raw = plat_file_read(path, &sz);
    if (!raw) return;
    char *p = (char *)raw;
    while (*p) {
        char *eol = strchr(p, '\n');
        if (eol) *eol = 0;
        size_t ln = strlen(p);
        if (ln > 0 && p[ln - 1] == '\r') p[--ln] = 0;
        char *eq = strchr(p, '=');
        if (eq) {
            *eq = 0;
            const char *k = p, *v = eq + 1;
            if (!strcmp(k, "op")) {
                if (!strcmp(v, "switch")) out->kind = SAVE_PEND_SWITCH;
                else if (!strcmp(v, "restore_manual")) out->kind = SAVE_PEND_RESTORE_MANUAL;
                else if (!strcmp(v, "restore_auto")) out->kind = SAVE_PEND_RESTORE_AUTO;
                else if (!strcmp(v, "import")) out->kind = SAVE_PEND_IMPORT;
            } else if (!strcmp(k, "target") && valid_id(v)) {
                snprintf(out->target, sizeof out->target, "%s", v);
            } else if (!strcmp(k, "label")) {
                sanitize_name(v, out->label, sizeof out->label, "");
            }
        }
        if (!eol) break;
        p = eol + 1;
    }
    free(raw);
    if (out->kind != SAVE_PEND_IMPORT && !valid_id(out->target)) out->kind = SAVE_PEND_NONE;
}

static int pending_write(const char *profile, const SavePending *p) {
    char path[PATH_BUF], buf[512];
    pending_path(profile, path, sizeof path);
    const char *op = p->kind == SAVE_PEND_SWITCH         ? "switch"
                   : p->kind == SAVE_PEND_RESTORE_MANUAL ? "restore_manual"
                   : p->kind == SAVE_PEND_RESTORE_AUTO   ? "restore_auto"
                   : p->kind == SAVE_PEND_IMPORT         ? "import"
                                                         : NULL;
    if (!op) {
        plat_file_delete(path);
        return 1;
    }
    int n = snprintf(buf, sizeof buf, "op=%s\ntarget=%s\nlabel=%s\n", op, p->target, p->label);
    return n > 0 && n < (int)sizeof buf && plat_file_write_atomic(path, buf, (size_t)n) != 0;
}

static void pending_clear_locked(const char *profile) {
    char path[PATH_BUF], staged[PATH_BUF];
    pending_path(profile, path, sizeof path);
    plat_file_delete(path);
    if (path_join3(staged, sizeof staged, profile, "save-slots", ".staged-import")) remove_tree(staged);
}

// ---- safety backup helper (for startup apply)

static int create_safety_backup(const char *profile, const char *save_root, const char *label, const char *slot_name) {
    int files = 0;
    uint64_t bytes = 0;
    if (plat_fs_kind(save_root) != PLAT_FS_DIR) return 1;
    if (scan_tree_rec(save_root, 0, &files, &bytes, NULL, 0, 0) != 0 || files == 0) return 1;

    char man_root[PATH_BUF], id[SAVE_MGR_ID_CAP], dst[PATH_BUF], tmp[PATH_BUF];
    if (!path_join2(man_root, sizeof man_root, profile, "save-backups-manual")) return 0;
    plat_file_mkdir_p(man_root);
    make_timestamp_id(id, sizeof id, man_root, "safety");
    if (!path_join2(dst, sizeof dst, man_root, id)) return 0;
    if (!path_join2(tmp, sizeof tmp, man_root, ".tmp-safety")) return 0;
    remove_tree(tmp);
    if (copy_tree_rec(save_root, tmp, 0, 1) != 0) {
        remove_tree(tmp);
        return 0;
    }
    if (move_dir(tmp, dst) != 0) {
        remove_tree(tmp);
        return 0;
    }
    record_manual_backup_meta(profile, id, label, slot_name);
    return 1;
}

// ---- startup pending execution (runs inside fs_host.c storage_init(), before MountSaveData)

void save_mgr_apply_pending(const char *profile_dir, const char *save_root) {
    if (!profile_dir || !*profile_dir || !save_root || !*save_root) return;

    char slots_root[PATH_BUF], swap_out[PATH_BUF], swap_in[PATH_BUF];
    if (!path_join2(slots_root, sizeof slots_root, profile_dir, "save-slots")) return;
    if (!path_join2(swap_out, sizeof swap_out, slots_root, ".swap-out")) return;
    if (!path_join2(swap_in, sizeof swap_in, slots_root, ".swap-in")) return;

    // Crash recovery: if a previous swap moved save_root out to .swap-out and crashed before placing the new save.
    if (plat_fs_kind(save_root) == PLAT_FS_MISSING) {
        if (plat_fs_kind(swap_in) == PLAT_FS_DIR) {
            if (move_dir(swap_in, save_root) == 0) rt_log("save_mgr: recovered pending save from .swap-in");
        } else if (plat_fs_kind(swap_out) == PLAT_FS_DIR) {
            if (move_dir(swap_out, save_root) == 0) rt_log("save_mgr: rolled back active save from .swap-out");
        }
    }
    remove_tree(swap_in);

    SavePending p;
    pending_load(profile_dir, &p);
    if (p.kind == SAVE_PEND_NONE) {
        remove_tree(swap_out);
        return;
    }

    SlotDb db;
    slot_db_load(profile_dir, &db);
    int cur_idx = slot_db_find(&db, db.active);
    const char *cur_name = cur_idx >= 0 ? db.s[cur_idx].name : db.active;

    if (p.kind == SAVE_PEND_SWITCH) {
        int dst_idx = slot_db_find(&db, p.target);
        if (dst_idx < 0 || !strcmp(db.active, p.target)) {
            pending_clear_locked(profile_dir);
            return;
        }
        char old_slot_dir[PATH_BUF], new_slot_dir[PATH_BUF], old_tmp[PATH_BUF];
        if (!path_join2(old_slot_dir, sizeof old_slot_dir, slots_root, db.active) ||
            !path_join2(new_slot_dir, sizeof new_slot_dir, slots_root, p.target) ||
            !path_join2(old_tmp, sizeof old_tmp, slots_root, ".tmp-old-slot")) {
            pending_clear_locked(profile_dir);
            return;
        }
        plat_file_mkdir_p(slots_root);
        remove_tree(old_tmp);
        remove_tree(swap_in);
        remove_tree(swap_out);

        // 1. Copy current active save into .tmp-old-slot first so nothing is lost if anything fails.
        if (plat_fs_kind(save_root) == PLAT_FS_DIR && copy_tree_rec(save_root, old_tmp, 0, 1) != 0) {
            rt_log("save_mgr: switch aborted; could not copy active slot %s", db.active);
            remove_tree(old_tmp);
            pending_clear_locked(profile_dir);
            return;
        }
        // 2. Stage target slot into .swap-in (empty dir if brand-new slot).
        if (plat_fs_kind(new_slot_dir) == PLAT_FS_DIR) {
            if (copy_tree_rec(new_slot_dir, swap_in, 0, 1) != 0) {
                rt_log("save_mgr: switch aborted; could not stage slot %s", p.target);
                remove_tree(old_tmp);
                remove_tree(swap_in);
                pending_clear_locked(profile_dir);
                return;
            }
        } else {
            plat_file_mkdir_p(swap_in);
        }
        // 3. Swap active save_root -> .swap-out, then .swap-in -> save_root.
        if (plat_fs_kind(save_root) == PLAT_FS_DIR && move_dir(save_root, swap_out) != 0) {
            rt_log("save_mgr: switch aborted; active save folder is busy");
            remove_tree(old_tmp);
            remove_tree(swap_in);
            pending_clear_locked(profile_dir);
            return;
        }
        if (move_dir(swap_in, save_root) != 0) {
            rt_log("save_mgr: switch failed moving staged slot in; rolling back");
            move_dir(swap_out, save_root);
            remove_tree(old_tmp);
            remove_tree(swap_in);
            pending_clear_locked(profile_dir);
            return;
        }
        // 4. Commit old slot backup into save-slots/<old_active> and clean up.
        remove_tree(old_slot_dir);
        if (plat_fs_kind(old_tmp) == PLAT_FS_DIR) move_dir(old_tmp, old_slot_dir);
        remove_tree(new_slot_dir);   // now lives in save_root
        remove_tree(swap_out);

        int64_t now = now_unix_s();
        if (cur_idx >= 0) db.s[cur_idx].updated = now;
        db.s[dst_idx].updated = now;
        snprintf(db.active, sizeof db.active, "%s", p.target);
        slot_db_save(profile_dir, &db);
        pending_clear_locked(profile_dir);
        rt_log("save_mgr: switched active slot to %s (%s)", p.target, db.s[dst_idx].name);
        return;
    }

    if (p.kind == SAVE_PEND_RESTORE_MANUAL || p.kind == SAVE_PEND_RESTORE_AUTO || p.kind == SAVE_PEND_IMPORT) {
        char src_dir[PATH_BUF];
        if (p.kind == SAVE_PEND_RESTORE_MANUAL) {
            if (!path_join3(src_dir, sizeof src_dir, profile_dir, "save-backups-manual", p.target)) {
                pending_clear_locked(profile_dir);
                return;
            }
        } else if (p.kind == SAVE_PEND_RESTORE_AUTO) {
            if (!path_join3(src_dir, sizeof src_dir, profile_dir, "save-backup", p.target)) {
                pending_clear_locked(profile_dir);
                return;
            }
        } else {
            if (!path_join2(src_dir, sizeof src_dir, slots_root, ".staged-import")) {
                pending_clear_locked(profile_dir);
                return;
            }
        }
        if (plat_fs_kind(src_dir) != PLAT_FS_DIR) {
            rt_log("save_mgr: pending %s source missing", p.kind == SAVE_PEND_IMPORT ? "import" : "restore");
            pending_clear_locked(profile_dir);
            return;
        }
        plat_file_mkdir_p(slots_root);
        remove_tree(swap_in);
        remove_tree(swap_out);

        // Safety backup of the active save before replacing it.
        const char *safety_lbl = p.kind == SAVE_PEND_IMPORT ? "Before import" : "Before restore";
        if (!create_safety_backup(profile_dir, save_root, safety_lbl, cur_name)) {
            rt_log("save_mgr: aborted; could not create safety backup before replacing active save");
            pending_clear_locked(profile_dir);
            return;
        }
        if (copy_tree_rec(src_dir, swap_in, 0, 1) != 0) {
            rt_log("save_mgr: aborted; could not stage replacement save");
            remove_tree(swap_in);
            pending_clear_locked(profile_dir);
            return;
        }
        if (plat_fs_kind(save_root) == PLAT_FS_DIR && move_dir(save_root, swap_out) != 0) {
            rt_log("save_mgr: aborted; active save folder is busy");
            remove_tree(swap_in);
            pending_clear_locked(profile_dir);
            return;
        }
        if (move_dir(swap_in, save_root) != 0) {
            rt_log("save_mgr: failed moving replacement save in; rolling back");
            move_dir(swap_out, save_root);
            remove_tree(swap_in);
            pending_clear_locked(profile_dir);
            return;
        }
        remove_tree(swap_out);
        if (cur_idx >= 0) {
            db.s[cur_idx].updated = now_unix_s();
            slot_db_save(profile_dir, &db);
        }
        pending_clear_locked(profile_dir);
        rt_log("save_mgr: applied pending %s to active slot %s",
               p.kind == SAVE_PEND_IMPORT ? "import" : "restore", db.active);
    }
}

// ---- listing slots & backups

int save_mgr_list_slots(SaveSlot *out, int cap, char *active_id, size_t active_cap) {
    plat_mutex_lock(&g_lock);
    char profile[PATH_BUF], save_root[PATH_BUF];
    if (!resolve_roots(profile, sizeof profile, save_root, sizeof save_root)) {
        if (active_id && active_cap) active_id[0] = 0;
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    SlotDb db;
    slot_db_load(profile, &db);
    SavePending pend;
    pending_load(profile, &pend);
    if (active_id && active_cap) snprintf(active_id, active_cap, "%s", db.active);

    int count = db.n < cap ? db.n : cap;
    for (int i = 0; i < count; i++) {
        SaveSlot *dst = &out[i];
        memset(dst, 0, sizeof *dst);
        snprintf(dst->id, sizeof dst->id, "%s", db.s[i].id);
        snprintf(dst->name, sizeof dst->name, "%s", db.s[i].name);
        dst->created = db.s[i].created;
        dst->updated = db.s[i].updated;
        dst->active = !strcmp(db.s[i].id, db.active);
        dst->pending_target = pend.kind == SAVE_PEND_SWITCH && !strcmp(pend.target, db.s[i].id);
        char dir[PATH_BUF];
        if (dst->active) snprintf(dir, sizeof dir, "%s", save_root);
        else path_join3(dir, sizeof dir, profile, "save-slots", db.s[i].id);
        int files = 0;
        uint64_t bytes = 0;
        if (plat_fs_kind(dir) == PLAT_FS_DIR && scan_tree_rec(dir, 0, &files, &bytes, NULL, 0, 0) == 0) {
            dst->file_count = files;
            dst->total_bytes = bytes;
        }
    }
    plat_mutex_unlock(&g_lock);
    return count;
}

static int backup_cmp_desc(const void *a, const void *b) {
    const SaveBackup *x = a, *y = b;
    if (x->created != y->created) return x->created < y->created ? 1 : -1;
    return strcmp(y->id, x->id);
}

int save_mgr_list_backups(int manual, SaveBackup *out, int cap) {
    if (!out || cap <= 0) return 0;
    plat_mutex_lock(&g_lock);
    char profile[PATH_BUF], save_root[PATH_BUF], root[PATH_BUF];
    if (!resolve_roots(profile, sizeof profile, save_root, sizeof save_root) ||
        !path_join2(root, sizeof root, profile, manual ? "save-backups-manual" : "save-backup")) {
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    BackupDb bdb;
    memset(&bdb, 0, sizeof bdb);
    if (manual) backup_db_load(profile, &bdb);

    DirList l = {0};
    if (plat_fs_kind(root) != PLAT_FS_DIR || list_dir(root, &l)) {
        free_list(&l);
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    int n = 0;
    for (int i = 0; i < l.n && n < cap; i++) {
        if (l.e[i].kind != PLAT_FS_DIR || l.e[i].name[0] == '.' || !valid_id(l.e[i].name)) continue;
        SaveBackup *dst = &out[n];
        memset(dst, 0, sizeof *dst);
        snprintf(dst->id, sizeof dst->id, "%s", l.e[i].name);
        dst->manual = manual ? 1 : 0;
        if (manual) {
            int idx = backup_db_find(&bdb, l.e[i].name);
            if (idx >= 0) {
                snprintf(dst->label, sizeof dst->label, "%s", bdb.b[idx].label);
                snprintf(dst->slot_name, sizeof dst->slot_name, "%s", bdb.b[idx].slot);
                dst->created = bdb.b[idx].created;
            }
        }
        if (!dst->label[0]) snprintf(dst->label, sizeof dst->label, "%s", l.e[i].name);
        if (!dst->created) dst->created = parse_stamp_utc(l.e[i].name);
        char dir[PATH_BUF];
        if (path_join2(dir, sizeof dir, root, l.e[i].name)) {
            int files = 0;
            uint64_t bytes = 0;
            if (scan_tree_rec(dir, 0, &files, &bytes, NULL, 0, 0) == 0) {
                dst->file_count = files;
                dst->total_bytes = bytes;
            }
        }
        n++;
    }
    free_list(&l);
    qsort(out, (size_t)n, sizeof *out, backup_cmp_desc);
    plat_mutex_unlock(&g_lock);
    return n;
}

// ---- slot operations

int save_mgr_create_slot(const char *name, char *new_id, size_t id_cap, char *err, size_t err_cap) {
    plat_mutex_lock(&g_lock);
    char profile[PATH_BUF], save_root[PATH_BUF];
    if (!resolve_roots(profile, sizeof profile, save_root, sizeof save_root)) {
        set_err(err, err_cap, "Save storage is not ready yet.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    SlotDb db;
    slot_db_load(profile, &db);
    if (db.n >= SAVE_MGR_MAX_SLOTS) {
        set_err(err, err_cap, "Maximum number of save slots reached.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    char id[SAVE_MGR_ID_CAP], dir[PATH_BUF], fallback[32];
    next_slot_id(&db, id, sizeof id);
    snprintf(fallback, sizeof fallback, "Slot %d", db.n + 1);
    if (!path_join3(dir, sizeof dir, profile, "save-slots", id)) {
        set_err(err, err_cap, "Profile path is too long.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    plat_file_mkdir_p(dir);
    SlotRec *r = slot_db_get_or_add(&db, id);
    if (!r) {
        set_err(err, err_cap, "Could not add slot.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    sanitize_name(name, r->name, sizeof r->name, fallback);
    r->created = r->updated = now_unix_s();
    if (!slot_db_save(profile, &db)) {
        set_err(err, err_cap, "Could not save slot list.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    if (new_id && id_cap) snprintf(new_id, id_cap, "%s", id);
    plat_mutex_unlock(&g_lock);
    return 1;
}

int save_mgr_duplicate_slot(const char *src_id, const char *name, char *new_id, size_t id_cap, char *err, size_t err_cap) {
    plat_mutex_lock(&g_lock);
    char profile[PATH_BUF], save_root[PATH_BUF];
    if (!resolve_roots(profile, sizeof profile, save_root, sizeof save_root)) {
        set_err(err, err_cap, "Save storage is not ready yet.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    SlotDb db;
    slot_db_load(profile, &db);
    if (db.n >= SAVE_MGR_MAX_SLOTS) {
        set_err(err, err_cap, "Maximum number of save slots reached.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    int src_idx = src_id && *src_id ? slot_db_find(&db, src_id) : slot_db_find(&db, db.active);
    if (src_idx < 0) {
        set_err(err, err_cap, "Source save slot not found.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    int is_active = !strcmp(db.s[src_idx].id, db.active);
    char id[SAVE_MGR_ID_CAP], dst[PATH_BUF], tmp[PATH_BUF], src_dir[PATH_BUF];
    next_slot_id(&db, id, sizeof id);
    if (!path_join3(dst, sizeof dst, profile, "save-slots", id) ||
        !path_join3(tmp, sizeof tmp, profile, "save-slots", ".tmp-dup")) {
        set_err(err, err_cap, "Profile path is too long.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    remove_tree(tmp);
    plat_file_mkdir_p(tmp);
    int copy_rc;
    if (is_active) {
        copy_rc = copy_active_save_to(save_root, tmp, 0);
    } else {
        if (!path_join3(src_dir, sizeof src_dir, profile, "save-slots", db.s[src_idx].id)) copy_rc = -1;
        else copy_rc = copy_tree_rec(src_dir, tmp, 0, 0);
    }
    if (copy_rc != 0 || move_dir(tmp, dst) != 0) {
        remove_tree(tmp);
        set_err(err, err_cap, "Could not copy save files.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    char fallback[SAVE_MGR_NAME_CAP];
    snprintf(fallback, sizeof fallback, "%s (copy)", db.s[src_idx].name);
    SlotRec *r = slot_db_get_or_add(&db, id);
    sanitize_name(name, r->name, sizeof r->name, fallback);
    r->created = r->updated = now_unix_s();
    if (!slot_db_save(profile, &db)) {
        remove_tree(dst);
        set_err(err, err_cap, "Could not update slot list.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    if (new_id && id_cap) snprintf(new_id, id_cap, "%s", id);
    plat_mutex_unlock(&g_lock);
    return 1;
}

int save_mgr_rename_slot(const char *slot_id, const char *new_name, char *err, size_t err_cap) {
    if (!valid_id(slot_id)) {
        set_err(err, err_cap, "Invalid slot id.");
        return 0;
    }
    char cleaned[SAVE_MGR_NAME_CAP];
    sanitize_name(new_name, cleaned, sizeof cleaned, "");
    if (!cleaned[0]) {
        set_err(err, err_cap, "Slot name cannot be empty.");
        return 0;
    }
    plat_mutex_lock(&g_lock);
    char profile[PATH_BUF], save_root[PATH_BUF];
    if (!resolve_roots(profile, sizeof profile, save_root, sizeof save_root)) {
        set_err(err, err_cap, "Save storage is not ready yet.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    SlotDb db;
    slot_db_load(profile, &db);
    int idx = slot_db_find(&db, slot_id);
    if (idx < 0) {
        set_err(err, err_cap, "Slot not found.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    snprintf(db.s[idx].name, sizeof db.s[idx].name, "%s", cleaned);
    if (!slot_db_save(profile, &db)) {
        set_err(err, err_cap, "Could not save slot list.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    // Keep pending switch display label in sync if this slot is pending.
    SavePending p;
    pending_load(profile, &p);
    if (p.kind == SAVE_PEND_SWITCH && !strcmp(p.target, slot_id)) {
        snprintf(p.label, sizeof p.label, "%s", cleaned);
        pending_write(profile, &p);
    }
    plat_mutex_unlock(&g_lock);
    return 1;
}

int save_mgr_delete_slot(const char *slot_id, char *err, size_t err_cap) {
    if (!valid_id(slot_id)) {
        set_err(err, err_cap, "Invalid slot id.");
        return 0;
    }
    plat_mutex_lock(&g_lock);
    char profile[PATH_BUF], save_root[PATH_BUF];
    if (!resolve_roots(profile, sizeof profile, save_root, sizeof save_root)) {
        set_err(err, err_cap, "Save storage is not ready yet.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    SlotDb db;
    slot_db_load(profile, &db);
    int idx = slot_db_find(&db, slot_id);
    if (idx < 0) {
        set_err(err, err_cap, "Slot not found.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    if (!strcmp(db.s[idx].id, db.active)) {
        set_err(err, err_cap, "Cannot delete the active slot. Switch to another slot first.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    SavePending p;
    pending_load(profile, &p);
    if (p.kind == SAVE_PEND_SWITCH && !strcmp(p.target, slot_id)) pending_clear_locked(profile);

    char dir[PATH_BUF];
    if (path_join3(dir, sizeof dir, profile, "save-slots", slot_id)) remove_tree(dir);
    memmove(&db.s[idx], &db.s[idx + 1], (size_t)(db.n - idx - 1) * sizeof db.s[0]);
    db.n--;
    int ok = slot_db_save(profile, &db);
    if (!ok) set_err(err, err_cap, "Could not update slot list.");
    plat_mutex_unlock(&g_lock);
    return ok;
}

int save_mgr_queue_switch(const char *slot_id, char *err, size_t err_cap) {
    if (!valid_id(slot_id)) {
        set_err(err, err_cap, "Invalid slot id.");
        return 0;
    }
    plat_mutex_lock(&g_lock);
    char profile[PATH_BUF], save_root[PATH_BUF];
    if (!resolve_roots(profile, sizeof profile, save_root, sizeof save_root)) {
        set_err(err, err_cap, "Save storage is not ready yet.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    SlotDb db;
    slot_db_load(profile, &db);
    int idx = slot_db_find(&db, slot_id);
    if (idx < 0) {
        set_err(err, err_cap, "Slot not found.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    if (!strcmp(db.s[idx].id, db.active)) {
        set_err(err, err_cap, "That slot is already active.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    // Persist slots.ini so startup knows the current active slot even if this was the first operation.
    if (!slot_db_save(profile, &db)) {
        set_err(err, err_cap, "Could not save slot list.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    SavePending p = {SAVE_PEND_SWITCH, "", ""};
    snprintf(p.target, sizeof p.target, "%s", db.s[idx].id);
    snprintf(p.label, sizeof p.label, "%s", db.s[idx].name);
    int ok = pending_write(profile, &p);
    if (!ok) set_err(err, err_cap, "Could not queue slot switch.");
    plat_mutex_unlock(&g_lock);
    return ok;
}

// ---- backup operations

int save_mgr_create_backup(const char *label, char *new_id, size_t id_cap, char *err, size_t err_cap) {
    plat_mutex_lock(&g_lock);
    char profile[PATH_BUF], save_root[PATH_BUF], man_root[PATH_BUF], id[SAVE_MGR_ID_CAP], dst[PATH_BUF], tmp[PATH_BUF];
    if (!resolve_roots(profile, sizeof profile, save_root, sizeof save_root) ||
        !path_join2(man_root, sizeof man_root, profile, "save-backups-manual")) {
        set_err(err, err_cap, "Save storage is not ready yet.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    SlotDb sdb;
    slot_db_load(profile, &sdb);
    int cur = slot_db_find(&sdb, sdb.active);
    const char *slot_name = cur >= 0 ? sdb.s[cur].name : "Main";

    plat_file_mkdir_p(man_root);
    make_timestamp_id(id, sizeof id, man_root, NULL);
    if (!path_join2(dst, sizeof dst, man_root, id) || !path_join2(tmp, sizeof tmp, man_root, ".tmp-backup")) {
        set_err(err, err_cap, "Profile path is too long.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    remove_tree(tmp);
    plat_file_mkdir_p(tmp);
    if (copy_active_save_to(save_root, tmp, 1) != 0 || move_dir(tmp, dst) != 0) {
        remove_tree(tmp);
        set_err(err, err_cap, "Could not copy active save to backup.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    char fallback[SAVE_MGR_NAME_CAP];
    snprintf(fallback, sizeof fallback, "%s backup", slot_name);
    char cleaned[SAVE_MGR_NAME_CAP];
    sanitize_name(label, cleaned, sizeof cleaned, fallback);
    record_manual_backup_meta(profile, id, cleaned, slot_name);
    if (new_id && id_cap) snprintf(new_id, id_cap, "%s", id);
    plat_mutex_unlock(&g_lock);
    return 1;
}

int save_mgr_promote_auto_backup(const char *auto_id, const char *label, char *new_id, size_t id_cap,
                                 char *err, size_t err_cap) {
    if (!valid_id(auto_id)) {
        set_err(err, err_cap, "Invalid backup id.");
        return 0;
    }
    plat_mutex_lock(&g_lock);
    char profile[PATH_BUF], save_root[PATH_BUF], src[PATH_BUF], man_root[PATH_BUF], id[SAVE_MGR_ID_CAP], dst[PATH_BUF], tmp[PATH_BUF];
    if (!resolve_roots(profile, sizeof profile, save_root, sizeof save_root) ||
        !path_join3(src, sizeof src, profile, "save-backup", auto_id) ||
        !path_join2(man_root, sizeof man_root, profile, "save-backups-manual")) {
        set_err(err, err_cap, "Save storage is not ready yet.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    if (plat_fs_kind(src) != PLAT_FS_DIR) {
        set_err(err, err_cap, "Automatic backup no longer exists.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    plat_file_mkdir_p(man_root);
    make_timestamp_id(id, sizeof id, man_root, "saved");
    if (!path_join2(dst, sizeof dst, man_root, id) || !path_join2(tmp, sizeof tmp, man_root, ".tmp-promote")) {
        set_err(err, err_cap, "Profile path is too long.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    remove_tree(tmp);
    if (copy_tree_rec(src, tmp, 0, 1) != 0 || move_dir(tmp, dst) != 0) {
        remove_tree(tmp);
        set_err(err, err_cap, "Could not copy automatic backup.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    char cleaned[SAVE_MGR_NAME_CAP];
    sanitize_name(label, cleaned, sizeof cleaned, auto_id);
    record_manual_backup_meta(profile, id, cleaned, "Auto backup");
    if (new_id && id_cap) snprintf(new_id, id_cap, "%s", id);
    plat_mutex_unlock(&g_lock);
    return 1;
}

int save_mgr_delete_backup(const char *backup_id, char *err, size_t err_cap) {
    if (!valid_id(backup_id)) {
        set_err(err, err_cap, "Invalid backup id.");
        return 0;
    }
    plat_mutex_lock(&g_lock);
    char profile[PATH_BUF], save_root[PATH_BUF], dir[PATH_BUF];
    if (!resolve_roots(profile, sizeof profile, save_root, sizeof save_root) ||
        !path_join3(dir, sizeof dir, profile, "save-backups-manual", backup_id)) {
        set_err(err, err_cap, "Save storage is not ready yet.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    if (plat_fs_kind(dir) != PLAT_FS_DIR) {
        set_err(err, err_cap, "Backup not found.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    SavePending p;
    pending_load(profile, &p);
    if (p.kind == SAVE_PEND_RESTORE_MANUAL && !strcmp(p.target, backup_id)) pending_clear_locked(profile);
    if (remove_tree(dir) != 0) {
        set_err(err, err_cap, "Could not delete backup folder.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    BackupDb db;
    backup_db_load(profile, &db);
    int idx = backup_db_find(&db, backup_id);
    if (idx >= 0) {
        memmove(&db.b[idx], &db.b[idx + 1], (size_t)(db.n - idx - 1) * sizeof db.b[0]);
        db.n--;
        backup_db_save(profile, &db);
    }
    plat_mutex_unlock(&g_lock);
    return 1;
}

int save_mgr_queue_restore(int manual, const char *backup_id, char *err, size_t err_cap) {
    if (!valid_id(backup_id)) {
        set_err(err, err_cap, "Invalid backup id.");
        return 0;
    }
    plat_mutex_lock(&g_lock);
    char profile[PATH_BUF], save_root[PATH_BUF], src[PATH_BUF];
    if (!resolve_roots(profile, sizeof profile, save_root, sizeof save_root) ||
        !path_join3(src, sizeof src, profile, manual ? "save-backups-manual" : "save-backup", backup_id)) {
        set_err(err, err_cap, "Save storage is not ready yet.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    if (plat_fs_kind(src) != PLAT_FS_DIR) {
        set_err(err, err_cap, "Backup not found.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    SavePending p = {manual ? SAVE_PEND_RESTORE_MANUAL : SAVE_PEND_RESTORE_AUTO, "", ""};
    snprintf(p.target, sizeof p.target, "%s", backup_id);
    if (manual) {
        BackupDb bdb;
        backup_db_load(profile, &bdb);
        int idx = backup_db_find(&bdb, backup_id);
        snprintf(p.label, sizeof p.label, "%s", idx >= 0 ? bdb.b[idx].label : backup_id);
    } else {
        snprintf(p.label, sizeof p.label, "%s", backup_id);
    }
    int ok = pending_write(profile, &p);
    if (!ok) set_err(err, err_cap, "Could not queue backup restore.");
    plat_mutex_unlock(&g_lock);
    return ok;
}

int save_mgr_restore_as_slot(int manual, const char *backup_id, const char *slot_name,
                             char *new_id, size_t id_cap, char *err, size_t err_cap) {
    if (!valid_id(backup_id)) {
        set_err(err, err_cap, "Invalid backup id.");
        return 0;
    }
    plat_mutex_lock(&g_lock);
    char profile[PATH_BUF], save_root[PATH_BUF], src[PATH_BUF];
    if (!resolve_roots(profile, sizeof profile, save_root, sizeof save_root) ||
        !path_join3(src, sizeof src, profile, manual ? "save-backups-manual" : "save-backup", backup_id)) {
        set_err(err, err_cap, "Save storage is not ready yet.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    if (plat_fs_kind(src) != PLAT_FS_DIR) {
        set_err(err, err_cap, "Backup not found.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    SlotDb db;
    slot_db_load(profile, &db);
    if (db.n >= SAVE_MGR_MAX_SLOTS) {
        set_err(err, err_cap, "Maximum number of save slots reached.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    char id[SAVE_MGR_ID_CAP], dst[PATH_BUF], tmp[PATH_BUF];
    next_slot_id(&db, id, sizeof id);
    if (!path_join3(dst, sizeof dst, profile, "save-slots", id) ||
        !path_join3(tmp, sizeof tmp, profile, "save-slots", ".tmp-restore-slot")) {
        set_err(err, err_cap, "Profile path is too long.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    remove_tree(tmp);
    if (copy_tree_rec(src, tmp, 0, 0) != 0 || move_dir(tmp, dst) != 0) {
        remove_tree(tmp);
        set_err(err, err_cap, "Could not copy backup files into new slot.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    char fallback[SAVE_MGR_NAME_CAP];
    snprintf(fallback, sizeof fallback, "Restored %s", backup_id);
    SlotRec *r = slot_db_get_or_add(&db, id);
    sanitize_name(slot_name, r->name, sizeof r->name, fallback);
    r->created = r->updated = now_unix_s();
    if (!slot_db_save(profile, &db)) {
        remove_tree(dst);
        set_err(err, err_cap, "Could not save slot list.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    if (new_id && id_cap) snprintf(new_id, id_cap, "%s", id);
    plat_mutex_unlock(&g_lock);
    return 1;
}

// ---- import / export

// Unwraps <dir>/save/<32-hex> or <dir>/<32-hex> when the player selects a profile root or emulator folder.
static void unwrap_import_source(const char *src, char *out, size_t cap) {
    snprintf(out, cap, "%s", src);
    // Check <src>/save/<32-hex> first.
    char save_sub[PATH_BUF];
    if (path_join2(save_sub, sizeof save_sub, src, "save") && plat_fs_kind(save_sub) == PLAT_FS_DIR) {
        DirList l = {0};
        if (!list_dir(save_sub, &l)) {
            int hex_count = 0, hex_idx = -1;
            for (int i = 0; i < l.n; i++)
                if (l.e[i].kind == PLAT_FS_DIR && is_32_hex(l.e[i].name)) { hex_count++; hex_idx = i; }
            if (hex_count == 1) path_join2(out, cap, save_sub, l.e[hex_idx].name);
            free_list(&l);
            if (hex_count == 1) return;
        } else {
            free_list(&l);
        }
    }
    // Otherwise check if <src> itself contains only one 32-hex subdir and no regular files.
    DirList l = {0};
    if (!list_dir(src, &l)) {
        int files = 0, dirs = 0, hex_idx = -1;
        for (int i = 0; i < l.n; i++) {
            if (l.e[i].kind == PLAT_FS_FILE) files++;
            else if (l.e[i].kind == PLAT_FS_DIR) {
                dirs++;
                if (is_32_hex(l.e[i].name)) hex_idx = i;
            }
        }
        if (files == 0 && dirs == 1 && hex_idx >= 0) path_join2(out, cap, src, l.e[hex_idx].name);
        free_list(&l);
    } else {
        free_list(&l);
    }
}

int save_mgr_import_folder(const char *src_folder, const char *slot_name, int replace_active,
                           char *new_id, size_t id_cap, char *err, size_t err_cap) {
    if (!src_folder || !*src_folder) {
        set_err(err, err_cap, "No folder selected.");
        return 0;
    }
    plat_mutex_lock(&g_lock);
    char profile[PATH_BUF], save_root[PATH_BUF];
    if (!resolve_roots(profile, sizeof profile, save_root, sizeof save_root)) {
        set_err(err, err_cap, "Save storage is not ready yet.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    if (plat_fs_kind(src_folder) != PLAT_FS_DIR) {
        set_err(err, err_cap, "Selected path is not a folder.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    char resolved[PATH_BUF];
    unwrap_import_source(src_folder, resolved, sizeof resolved);

    if (same_path_prefix(resolved, save_root) || same_path_prefix(save_root, resolved)) {
        set_err(err, err_cap, "Cannot import from the active save folder itself.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    int files = 0, links = 0;
    uint64_t bytes = 0;
    int scan = scan_tree_rec(resolved, 0, &files, &bytes, &links, MAX_IMPORT_FILES, MAX_IMPORT_BYTES);
    if (scan == -2) {
        set_err(err, err_cap, "Folder is too large (over 512 files or 256 MiB). Pick a save folder, not a whole drive or user folder.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    if (scan != 0 || files == 0) {
        set_err(err, err_cap, "Selected folder has no save files.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }

    if (replace_active) {
        char staged[PATH_BUF], tmp[PATH_BUF];
        if (!path_join3(staged, sizeof staged, profile, "save-slots", ".staged-import") ||
            !path_join3(tmp, sizeof tmp, profile, "save-slots", ".tmp-import")) {
            set_err(err, err_cap, "Profile path is too long.");
            plat_mutex_unlock(&g_lock);
            return 0;
        }
        remove_tree(tmp);
        remove_tree(staged);
        if (copy_tree_rec(resolved, tmp, 0, 1) != 0 || move_dir(tmp, staged) != 0) {
            remove_tree(tmp);
            set_err(err, err_cap, "Could not copy save files for import.");
            plat_mutex_unlock(&g_lock);
            return 0;
        }
        SavePending p = {SAVE_PEND_IMPORT, "import", ""};
        const char *leaf = plat_last_sep(src_folder);
        sanitize_name(slot_name && *slot_name ? slot_name : (leaf && leaf[1] ? leaf + 1 : "Imported save"),
                      p.label, sizeof p.label, "Imported save");
        if (!pending_write(profile, &p)) {
            remove_tree(staged);
            set_err(err, err_cap, "Could not queue save import.");
            plat_mutex_unlock(&g_lock);
            return 0;
        }
        plat_mutex_unlock(&g_lock);
        return 1;
    }

    SlotDb db;
    slot_db_load(profile, &db);
    if (db.n >= SAVE_MGR_MAX_SLOTS) {
        set_err(err, err_cap, "Maximum number of save slots reached.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    char id[SAVE_MGR_ID_CAP], dst[PATH_BUF], tmp[PATH_BUF];
    next_slot_id(&db, id, sizeof id);
    if (!path_join3(dst, sizeof dst, profile, "save-slots", id) ||
        !path_join3(tmp, sizeof tmp, profile, "save-slots", ".tmp-import-slot")) {
        set_err(err, err_cap, "Profile path is too long.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    remove_tree(tmp);
    if (copy_tree_rec(resolved, tmp, 0, 0) != 0 || move_dir(tmp, dst) != 0) {
        remove_tree(tmp);
        set_err(err, err_cap, "Could not copy save files into new slot.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    const char *leaf = plat_last_sep(src_folder);
    char fallback[SAVE_MGR_NAME_CAP];
    snprintf(fallback, sizeof fallback, "Imported %s", leaf && leaf[1] ? leaf + 1 : id);
    SlotRec *r = slot_db_get_or_add(&db, id);
    sanitize_name(slot_name, r->name, sizeof r->name, fallback);
    r->created = r->updated = now_unix_s();
    if (!slot_db_save(profile, &db)) {
        remove_tree(dst);
        set_err(err, err_cap, "Could not save slot list.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    if (new_id && id_cap) snprintf(new_id, id_cap, "%s", id);
    plat_mutex_unlock(&g_lock);
    return 1;
}

static int export_dir_to_parent(const char *src_dir, int from_active, const char *tag_name, const char *dst_parent,
                                char *created_dir, size_t dir_cap, char *err, size_t err_cap) {
    if (!dst_parent || !*dst_parent || plat_fs_kind(dst_parent) != PLAT_FS_DIR) {
        set_err(err, err_cap, "Destination folder does not exist.");
        return 0;
    }
    char clean_tag[32], stamp[48], folder[96], dst[PATH_BUF];
    sanitize_filename_part(tag_name, clean_tag, sizeof clean_tag);
    make_timestamp_id(stamp, sizeof stamp, NULL, NULL);
    snprintf(folder, sizeof folder, "SPR-Save-%s-%s", clean_tag, stamp);
    if (!path_join2(dst, sizeof dst, dst_parent, folder)) {
        set_err(err, err_cap, "Destination path is too long.");
        return 0;
    }
    if (same_path_prefix(dst, src_dir)) {
        set_err(err, err_cap, "Cannot export a save folder inside itself.");
        return 0;
    }
    if (plat_fs_kind(dst) != PLAT_FS_MISSING) {
        for (unsigned k = 1; k < 100; k++) {
            snprintf(folder, sizeof folder, "SPR-Save-%s-%s-%u", clean_tag, stamp, k);
            if (!path_join2(dst, sizeof dst, dst_parent, folder)) {
                set_err(err, err_cap, "Destination path is too long.");
                return 0;
            }
            if (plat_fs_kind(dst) == PLAT_FS_MISSING) break;
        }
    }
    plat_file_mkdir_p(dst);
    int rc = from_active ? copy_active_save_to(src_dir, dst, 0) : copy_tree_rec(src_dir, dst, 0, 0);
    if (rc != 0) {
        remove_tree(dst);
        set_err(err, err_cap, "Could not copy save files to export folder.");
        return 0;
    }
    if (created_dir && dir_cap) snprintf(created_dir, dir_cap, "%s", dst);
    return 1;
}

int save_mgr_export_slot(const char *slot_id, const char *dst_parent, char *created_dir, size_t dir_cap,
                         char *err, size_t err_cap) {
    plat_mutex_lock(&g_lock);
    char profile[PATH_BUF], save_root[PATH_BUF];
    if (!resolve_roots(profile, sizeof profile, save_root, sizeof save_root)) {
        set_err(err, err_cap, "Save storage is not ready yet.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    SlotDb db;
    slot_db_load(profile, &db);
    int idx = slot_id && *slot_id ? slot_db_find(&db, slot_id) : slot_db_find(&db, db.active);
    if (idx < 0) {
        set_err(err, err_cap, "Slot not found.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    int is_active = !strcmp(db.s[idx].id, db.active);
    char src[PATH_BUF];
    if (is_active) snprintf(src, sizeof src, "%s", save_root);
    else if (!path_join3(src, sizeof src, profile, "save-slots", db.s[idx].id)) {
        set_err(err, err_cap, "Profile path is too long.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    int ok = export_dir_to_parent(src, is_active, db.s[idx].name, dst_parent, created_dir, dir_cap, err, err_cap);
    plat_mutex_unlock(&g_lock);
    return ok;
}

int save_mgr_export_backup(int manual, const char *backup_id, const char *dst_parent, char *created_dir, size_t dir_cap,
                           char *err, size_t err_cap) {
    if (!valid_id(backup_id)) {
        set_err(err, err_cap, "Invalid backup id.");
        return 0;
    }
    plat_mutex_lock(&g_lock);
    char profile[PATH_BUF], save_root[PATH_BUF], src[PATH_BUF];
    if (!resolve_roots(profile, sizeof profile, save_root, sizeof save_root) ||
        !path_join3(src, sizeof src, profile, manual ? "save-backups-manual" : "save-backup", backup_id)) {
        set_err(err, err_cap, "Save storage is not ready yet.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    if (plat_fs_kind(src) != PLAT_FS_DIR) {
        set_err(err, err_cap, "Backup not found.");
        plat_mutex_unlock(&g_lock);
        return 0;
    }
    int ok = export_dir_to_parent(src, 0, backup_id, dst_parent, created_dir, dir_cap, err, err_cap);
    plat_mutex_unlock(&g_lock);
    return ok;
}

void save_mgr_pending(SavePending *out) {
    if (!out) return;
    plat_mutex_lock(&g_lock);
    char profile[PATH_BUF];
    if (resolve_roots(profile, sizeof profile, NULL, 0)) pending_load(profile, out);
    else memset(out, 0, sizeof *out);
    plat_mutex_unlock(&g_lock);
}

void save_mgr_cancel_pending(void) {
    plat_mutex_lock(&g_lock);
    char profile[PATH_BUF];
    if (resolve_roots(profile, sizeof profile, NULL, 0)) pending_clear_locked(profile);
    plat_mutex_unlock(&g_lock);
}
