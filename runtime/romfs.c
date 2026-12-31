// Adapted from MacNativeGames games/totk/runtime/romfs.c @ b75be8cf (MIT, Copyright (c) 2026 MacNativeGames
// contributors).
// Read-only game RomFS backed by the player's extracted image or (for Raiders) loose directory.
//
// Input: <romfs>/romfs.bin (rt_config()->romfs), whose six IVFC levels and SHA-256 tools/extract.py verified, and
// romfs-index.bin next to totk.exe (TOTK_ROMFS_INDEX overrides), which tools/romfs_index.py wrote together with
// romfs_config.h. fs_init checks the index's SHA-256 and layout and the image size. The full 17 GB hash runs only with
// TOTK_ROMFS_VERIFY=full; a proof file (.romfs-verified-v1 next to the index, or in TOTK_ROMFS_PROOF_DIR) keyed by
// the file's volume, file id, size and times skips it on later starts, TOTK_ROMFS_VERIFY=force ignores the proof.
//
// Reads are positional (platform.h plat_file_pread), so threads read the image in parallel without a file-pointer
// lock. TOTK_ROMFS_MMAP=1 maps the image instead.
//
// Overlays: files listed in a directory's manifest.tsv are served in place of the originals. Each line names a RomFS
// path, the overlay's size and SHA-256 and the original's SHA-256 ("-" adds a file the RomFS lacks; it is numbered
// after the RomFS's own files, file_count + k in path order). The directories, in this order: TOTK_ROMFS_PATCHES and
// TOTK_ROMFS_MODS; unset or "0" = none. A missing path, a size or hash mismatch or a changed original stops the start.
// An overlay file is opened when the game opens it; its identity (volume, file id, size, last write) is kept from the
// start check, and an open that finds another file there stops the game.
//
// Mods: the folder mods next to romfs-index.bin, or TOTK_MODS (0: none), needs no manifest. Each folder in it is a mod
// whose romfs folder, or the mod folder itself without one, holds files at their RomFS paths, as emulators and
// consoles take them; mods/romfs is a mod too. Files replace the RomFS's and the overlays' own, or are added; of two
// mods with the same file the later one in name order wins.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cfg.h"
#include "fs.h"
#include "host.h"
#include "input.h"
#include "romfs_config.h"
#include "romfs_path.h"
#include "platform/platform.h"
#include "sha256.h"

#define NH 65536                     // RomFS handle slots
#define READ_CHUNK (64u << 20)       // largest single read
#define HASH_CHUNK (8u << 20)
#define ADDED UINT64_MAX             // an added overlay file's index until overlay_init numbers it

typedef struct { uint64_t offset, size; uint32_t name, len; } Entry;
_Static_assert(sizeof(Entry) == 24, "index entry layout");

typedef struct { uint32_t volume, pad; uint64_t file_id, size, write_time, create_time; } Identity;   // no padding
typedef struct { uint64_t index, size; char *path, *name; Identity id; } Overlay;

static uint8_t *index_bytes;
static size_t index_size;
static uint64_t file_count, strings_offset;
static PlatFile *image;
static const uint8_t *image_map;
static char image_file[2048];
static char index_dir[2048];         // the directory of romfs-index.bin: the proof file's default place
static char mount_name[32];
static PlatMutex lock = PLAT_MUTEX_INIT;
static uint64_t handles[NH];         // file index + 1; 0 is free
static uint32_t handle_ovl[NH];      // overlay slot + 1 of an open handle, 0 = original
static PlatFile *handle_file[NH];    // the handle's open overlay file, when handle_ovl is set
static Overlay *overlays;            // sorted by RomFS index after overlay_init
static size_t noverlay, overlay_cap;
static char **added;                 // RomFS paths of the added files, sorted; added[k] is index file_count + k
static size_t nadded;

static void need(int c, const char *m) {
    if (!c) rt_fatal("RomFS: %s", m);
}

static Entry entry(uint64_t i) {
    Entry e;
    memcpy(&e, index_bytes + 24 + i * 24, 24);
    return e;
}
static const char *entry_name(Entry e) { return (const char *)index_bytes + strings_offset + e.name; }

static double now_s(void) { return (double)plat_now_ns() / 1e9; }

// ---- positional reads
// Bytes read at off (0 at or past the end of the file), -1 on an I/O error.
static int64_t read_at(PlatFile *f, void *buf, uint32_t n, uint64_t off) {
    mem_thaw((uintptr_t)buf, n);   // the kernel's write would fail on a frozen page instead of faulting
    int64_t got = plat_file_pread(f, buf, n, off);
    if (got == -2)   // a read-only page in the buffer: a frozen region missed its thaw
        rt_log("RomFS: read of %u bytes into %p refused: the buffer is not writable", n, buf);
    return got < 0 ? -1 : got;
}

static PlatFile *open_read(const char *path) { return plat_file_open(path); }

static Identity identity_of(PlatFile *f) {
    PlatFileId i;
    need(plat_file_id(f, &i), "file information");
    return (Identity){(uint32_t)i.volume, 0, i.file_id, i.size, i.write_time, i.create_time};
}

// ---- SHA-256 over a file range, streaming
static void hex32(const uint8_t d[32], char out[65]) {
    for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", d[i]);
}

static void sha_range(PlatFile *f, uint64_t offset, uint64_t size, char hex[65], int progress) {
    Sha256 h;
    sha256_init(&h);
    uint8_t *buf = malloc(HASH_CHUNK);
    need(buf != NULL, "hash buffer");
    double t0 = now_s();
    for (uint64_t done = 0; done < size;) {
        uint32_t want = size - done > HASH_CHUNK ? HASH_CHUNK : (uint32_t)(size - done);
        int64_t n = read_at(f, buf, want, offset + done);
        need(n > 0, "read of hash input");
        sha256_update(&h, buf, (size_t)n);
        done += (uint64_t)n;
        if (progress && (done % (2ull << 30) < (uint64_t)n || done == size))
            rt_log("RomFS: hashed %.1f of %.1f GiB (%.0f MiB/s)", done / 1073741824.0, size / 1073741824.0,
                   done / 1048576.0 / (now_s() - t0 + 1e-9));
    }
    uint8_t d[32];
    sha256_final(&h, d);
    free(buf);
    hex32(d, hex);
}

// ---- full image verification with a proof file
typedef struct { char magic[16], sha256[65]; uint8_t pad[7]; Identity id; } RomfsProof;

static void verify_image(const char *dir) {
    const char *mode = cfg_get("TOTK_ROMFS_VERIFY");
    if (!mode || (strcmp(mode, "full") && strcmp(mode, "force"))) return;
    const char *pdir = cfg_get("TOTK_ROMFS_PROOF_DIR");
    if (pdir && *pdir) dir = pdir;
    RomfsProof want = {0}, saved;
    memcpy(want.magic, "TOTKRFS-PROOF-1", 16);
    memcpy(want.sha256, ROMFS_IMAGE_SHA256, sizeof ROMFS_IMAGE_SHA256 < 65 ? sizeof ROMFS_IMAGE_SHA256 : 65);
    want.id = identity_of(image);
    char path[2100];
    need(snprintf(path, sizeof path, "%s/.romfs-verified-v1", dir) < (int)sizeof path, "proof path");
    if (strcmp(mode, "force")) {
        PlatFile *p = open_read(path);
        if (p) {
            int ok = plat_file_pread(p, &saved, sizeof saved, 0) == sizeof saved;
            plat_file_close(p);
            if (ok && !memcmp(&saved, &want, sizeof want)) {
                rt_log("RomFS unchanged since its full SHA-256 check (%s)", path);
                return;
            }
        }
    }
    rt_log("RomFS: verifying the SHA-256 of %s (%llu bytes)", image_file, (unsigned long long)want.id.size);
    char hex[65];
    sha_range(image, 0, want.id.size, hex, 1);
    if (strcmp(hex, ROMFS_IMAGE_SHA256))
        rt_fatal("RomFS image %s has SHA-256 %s, the extraction recorded %s (extract it again)", image_file, hex,
                 ROMFS_IMAGE_SHA256);
    Identity after = identity_of(image);
    need(!memcmp(&after, &want.id, sizeof after), "image changed during verification");
    plat_file_write_atomic(path, &want, sizeof want);
    rt_log("RomFS: image SHA-256 ok");
}

// ---- index lookup
static uint64_t lower(const char *name) {
    uint64_t lo = 0, hi = file_count;
    while (lo < hi) {
        uint64_t m = lo + (hi - lo) / 2;
        if (strcmp(entry_name(entry(m)), name) < 0) lo = m + 1;
        else hi = m;
    }
    return lo;
}

static size_t added_lower(const char *p) {
    size_t lo = 0, hi = nadded;
    while (lo < hi) {
        size_t m = lo + (hi - lo) / 2;
        if (strcmp(added[m], p) < 0) lo = m + 1;
        else hi = m;
    }
    return lo;
}

// The index of RomFS path p (an added file: file_count + k), or UINT64_MAX.
static uint64_t file_index(const char *p) {
    uint64_t i = lower(p);
    if (i < file_count && !strcmp(p, entry_name(entry(i)))) return i;
    size_t k = added_lower(p);
    return k < nadded && !strcmp(added[k], p) ? file_count + k : UINT64_MAX;
}

// 1 when a RomFS file or an added one lies under folder (a path ending in '/').
static int folder_exists(const char *folder) {
    size_t n = strlen(folder);
    uint64_t i = lower(folder);
    if (i < file_count && !strncmp(entry_name(entry(i)), folder, n)) return 1;
    size_t k = added_lower(folder);
    return k < nadded && !strncmp(added[k], folder, n);
}

// The overlay slot + 1 that replaces RomFS file i, or 0.
static uint32_t overlay_slot(uint64_t i) {
    size_t lo = 0, hi = noverlay;
    while (lo < hi) {
        size_t m = lo + (hi - lo) / 2;
        if (overlays[m].index < i) lo = m + 1;
        else hi = m;
    }
    return lo < noverlay && overlays[lo].index == i ? (uint32_t)(lo + 1) : 0;
}

// ---- overlays
// Loads and checks one overlay folder. A failed check stops the game, except with optional set (the Xbox prompts
// folder): the folder is dropped, the reason logged, and 0 returned. Returns 1 when the folder is loaded or has no
// manifest.
static int overlay_load(const char *dir, int optional) {
#define BAD(...) do { if (!optional) rt_fatal(__VA_ARGS__); rt_log(__VA_ARGS__); goto bad; } while (0)
    char path[2100];
    need(snprintf(path, sizeof path, "%s/manifest.tsv", dir) < (int)sizeof path, "overlay path");
    FILE *m = fopen(path, "rb");
    if (!m) {
        rt_log("RomFS overlay: none (%s)", path);
        return 1;
    }
    char line[8192];
    size_t first = noverlay;
    uint64_t hashed = 0;
    double t0 = now_s();
    while (fgets(line, sizeof line, m)) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r') continue;
        char name[4096], sha[65], orig[65], hex[65];
        unsigned long long size = 0;
        need(sscanf(line, "%4095[^\t]\t%llu\t%64[0-9a-f]\t%64[0-9a-f-]", name, &size, sha, orig) == 4 &&
             strlen(sha) == 64 && (strlen(orig) == 64 || !strcmp(orig, "-")), "overlay manifest line");
        need(romfs_path_valid_relative(name), "overlay path");
        uint64_t i = lower(name);
        int known = i < file_count && !strcmp(entry_name(entry(i)), name), add = !strcmp(orig, "-");
        if (!known && !add)
            BAD("RomFS overlay: %s/manifest.tsv names %s, which the RomFS lacks; a new file has \"-\" as its "
                "original's SHA-256", dir, name);
        if (known && add)
            BAD("RomFS overlay: %s/manifest.tsv adds %s, which the RomFS already has; give its original's SHA-256",
                dir, name);
        Entry e = {0};
        if (known) {
            e = entry(i);
#ifdef ROMFS_DIRECTORY
            // A loose RomFS (Raiders) has no image: the original is its own file in the folder, at offset 0.
            char loose[4200];
            need(snprintf(loose, sizeof loose, "%s/%s", image_file, name) < (int)sizeof loose, "overlay original path");
            PlatFile *of = open_read(loose);
            if (!of) BAD("RomFS overlay: the original %s is missing", loose);
            sha_range(of, 0, e.size, hex, 0);
            plat_file_close(of);
#else
            sha_range(image, e.offset, e.size, hex, 0);
#endif
            if (strcmp(hex, orig)) BAD("RomFS overlay: the original of %s has SHA-256 %s, %s/manifest.tsv says %s",
                                       name, hex, dir, orig);
        } else {
            i = ADDED;
        }
        char file[8200];
        need(snprintf(file, sizeof file, "%s/%s", dir, name) < (int)sizeof file, "overlay file path");
        PlatFile *f = open_read(file);
        if (!f) BAD("RomFS overlay: %s missing", file);
        Identity id = identity_of(f);
        if (id.size != size) {
            plat_file_close(f);
            BAD("RomFS overlay: %s has %llu bytes, its manifest says %llu", file, (unsigned long long)id.size, size);
        }
        sha_range(f, 0, size, hex, 0);
        plat_file_close(f);
        if (strcmp(hex, sha)) BAD("RomFS overlay: %s has SHA-256 %s, its manifest says %s", file, hex, sha);
        hashed += e.size + size;
        if (noverlay == overlay_cap) {
            overlay_cap = overlay_cap ? overlay_cap * 2 : 16;
            overlays = realloc(overlays, overlay_cap * sizeof *overlays);
            need(overlays != NULL, "overlay table");
        }
        char *copy = strdup(file), *rel = strdup(name);
        need(copy && rel, "overlay path copy");
        overlays[noverlay++] = (Overlay){i, size, copy, rel, id};
        if (noverlay - first <= 16)
            rt_log("RomFS overlay: %s (%llu bytes) %s", name, size, add ? "is added" : "replaces the original");
    }
    fclose(m);
    if (noverlay - first > 16) rt_log("RomFS overlay: %zu files from %s (%zu not listed)", noverlay - first, dir,
                                      noverlay - first - 16);
    if (noverlay > first) rt_log("RomFS overlay: %s checked, %zu files, %.1f MiB hashed in %.2f s", dir,
                                 noverlay - first, hashed / 1048576.0, now_s() - t0);
    return 1;
bad:
    fclose(m);
    for (size_t k = first; k < noverlay; k++) {
        free((void *)overlays[k].path);
        free((void *)overlays[k].name);
    }
    noverlay = first;
    return 0;
#undef BAD
}

// ---- mods
typedef struct { char **name; uint8_t *kind; size_t n; } DirList;

static int dir_list_add(const char *name, int kind, uint64_t size, void *ctx) {
    (void)size;
    DirList *l = ctx;
    if (kind != PLAT_FS_DIR && kind != PLAT_FS_FILE) return 1;
    l->name = realloc(l->name, (l->n + 1) * sizeof *l->name);
    l->kind = realloc(l->kind, l->n + 1);
    char *copy = strdup(name);
    need(l->name && l->kind && copy, "mod folder list");
    size_t at = l->n++;   // kept in name order: the order decides which of two mods wins
    for (; at && strcmp(l->name[at - 1], copy) > 0; at--) l->name[at] = l->name[at - 1], l->kind[at] = l->kind[at - 1];
    l->name[at] = copy, l->kind[at] = (uint8_t)kind;
    return 1;
}

static void dir_list_free(DirList *l) {
    for (size_t i = 0; i < l->n; i++) free(l->name[i]);
    free(l->name);
    free(l->kind);
}

static void mod_file(const char *file, const char *name) {
    PlatFile *f = open_read(file);
    if (!f || !romfs_path_valid_relative(name)) {
        if (f) plat_file_close(f);
        rt_log("mods: cannot use %s", file);
        return;
    }
    Identity id = identity_of(f);
    plat_file_close(f);
    uint64_t i = lower(name);
    if (i >= file_count || strcmp(entry_name(entry(i)), name)) i = ADDED;
    char *copy = strdup(file), *rel = strdup(name);
    need(copy && rel, "mod path copy");
    for (size_t k = 0; k < noverlay; k++)
        if (!strcmp(overlays[k].name, name)) {
            rt_log("mods: %s takes the place of %s", file, overlays[k].path);
            free(overlays[k].path);
            free(overlays[k].name);
            overlays[k] = (Overlay){i, id.size, copy, rel, id};
            return;
        }
    if (noverlay == overlay_cap) {
        overlay_cap = overlay_cap ? overlay_cap * 2 : 16;
        overlays = realloc(overlays, overlay_cap * sizeof *overlays);
        need(overlays != NULL, "overlay table");
    }
    overlays[noverlay++] = (Overlay){i, id.size, copy, rel, id};
}

// The files under dir, whose RomFS path is rel ("" at the mod's root). bare: the mod has no romfs folder, so what lies
// at its root beside the RomFS's folders (a readme, a picture, an exefs patch) is not game data. Returns the files used.
static size_t mod_walk(const char *dir, const char *rel, int bare, int depth) {
    DirList l = {0};
    size_t n = 0;
    if (depth < 32) plat_fs_list(dir, dir_list_add, &l);
    for (size_t i = 0; i < l.n; i++) {
        char file[4200], name[2100];
        if (snprintf(file, sizeof file, "%s/%s", dir, l.name[i]) >= (int)sizeof file ||
            snprintf(name, sizeof name, "%s%s%s", rel, *rel ? "/" : "", l.name[i]) >= (int)sizeof name) continue;
        if (l.kind[i] == PLAT_FS_DIR) {
            if (!(bare && !*rel && !strcmp(l.name[i], "exefs"))) n += mod_walk(file, name, bare, depth + 1);
        } else if (!(bare && !*rel)) {
            mod_file(file, name);
            n++;
        }
    }
    dir_list_free(&l);
    return n;
}

static void mods_load(void) {
    char def[2100];
    const char *dir = cfg_get("TOTK_MODS");
    if (dir && !strcmp(dir, "0")) return;
    if (!dir || !*dir) {
        need(snprintf(def, sizeof def, "%s/mods", index_dir) < (int)sizeof def, "mods path");
        dir = def;
    }
    if (!plat_dir_exists(dir)) return;
    DirList l = {0};
    plat_fs_list(dir, dir_list_add, &l);
    for (size_t i = 0; i < l.n; i++) {
        char mod[4200];
        if (l.kind[i] != PLAT_FS_DIR || snprintf(mod, sizeof mod, "%s/%s", dir, l.name[i]) >= (int)sizeof mod - 8) continue;
        size_t len = strlen(mod);
        int own = !strcmp(l.name[i], "romfs");
        if (!own) strcpy(mod + len, "/romfs");
        int bare = !plat_dir_exists(mod);
        if (bare) mod[len] = 0;
        size_t before = noverlay, n = mod_walk(mod, "", bare, 0);
        rt_log("mods: %s: %zu files (%zu new to the overlays)", mod, n, noverlay - before);
    }
    dir_list_free(&l);
}

static int overlay_order(const void *a, const void *b) {
    uint64_t x = ((const Overlay *)a)->index, y = ((const Overlay *)b)->index;
    return (x > y) - (x < y);
}

static int added_order(const void *a, const void *b) {
    return strcmp((*(Overlay *const *)a)->name, (*(Overlay *const *)b)->name);
}

// Number the added files in path order after the RomFS's own (file_count + k); two overlays adding one path stop.
static void added_init(void) {
    Overlay **list = NULL;
    for (size_t k = 0; k < noverlay; k++)
        if (overlays[k].index == ADDED) {
            list = realloc(list, (nadded + 1) * sizeof *list);
            need(list != NULL, "added files");
            list[nadded++] = &overlays[k];
        }
    if (!nadded) return;
    qsort(list, nadded, sizeof *list, added_order);
    added = malloc(nadded * sizeof *added);
    need(added != NULL, "added files");
    for (size_t k = 0; k < nadded; k++) {
        if (k && !strcmp(list[k]->name, list[k - 1]->name))
            rt_fatal("RomFS overlay: %s and %s both add %s", list[k - 1]->path, list[k]->path, list[k]->name);
        list[k]->index = file_count + k;
        added[k] = list[k]->name;
    }
    free(list);
    rt_log("RomFS overlay: %zu files added to the RomFS", nadded);
}

// Serves a rewritten copy of one RomFS file. The base is an overlay that replaces the file (a mod's own changes stay),
// else the RomFS original; build makes the copy from it, or returns 0 to leave the file alone. The copy is written to
// <profile>/resolution/<file name> and served in the base's place. Returns 1 when it is.
static int rewrite_overlay(const char *name, int (*build)(const void *in, size_t n, void **out, size_t *out_n)) {
    uint64_t i = lower(name);
    if (i >= file_count || strcmp(entry_name(entry(i)), name)) {
        rt_log("RomFS: %s missing; the game keeps its own resolution", name);
        return 0;
    }
    Overlay *base = NULL;
    for (size_t k = 0; k < noverlay; k++)
        if (overlays[k].index == i) base = &overlays[k];
    uint64_t off = base ? 0 : entry(i).offset, n = base ? base->size : entry(i).size;
#ifdef ROMFS_DIRECTORY
    char loose[2100];
    need(snprintf(loose, sizeof loose, "%s/%s", image_file, name) < (int)sizeof loose, "rewritten file's path");
    off = 0;
    PlatFile *own = open_read(base ? base->path : loose), *f = own;
#else
    PlatFile *own = base ? open_read(base->path) : NULL, *f = base ? own : image;
#endif
    void *in = n && n < (16u << 20) && f ? malloc((size_t)n) : NULL;
    int ok = in && read_at(f, in, (uint32_t)n, off) == (int64_t)n;
    if (own) plat_file_close(own);
    void *out = NULL;
    size_t out_n = 0;
    ok = ok && build(in, (size_t)n, &out, &out_n);
    free(in);
    if (!ok) return 0;
    char dir[2100], file[2200];
    const char *leaf = strrchr(name, '/');
    need(snprintf(dir, sizeof dir, "%s/resolution", rt_config()->profile) < (int)sizeof dir, "resolution path");
    need(snprintf(file, sizeof file, "%s/%s", dir, leaf ? leaf + 1 : name) < (int)sizeof file, "resolution path");
    plat_file_mkdir_p(dir);
    ok = plat_file_write(file, out, out_n);
    free(out);
    PlatFile *r = ok ? open_read(file) : NULL;
    if (!r) {
        rt_log("RomFS: cannot write %s; the game keeps its own resolution", file);
        return 0;
    }
    Identity id = identity_of(r);
    plat_file_close(r);
    char *copy = strdup(file);
    need(copy != NULL, "overlay path copy");
    rt_log("RomFS overlay: %s (%zu bytes) replaces %s", file, out_n, base ? base->path : "the original");
    if (base) {
        free(base->path);
        base->path = copy;
        base->size = out_n;
        base->id = id;
        return 1;
    }
    if (noverlay == overlay_cap) {
        overlay_cap = overlay_cap ? overlay_cap * 2 : 16;
        overlays = realloc(overlays, overlay_cap * sizeof *overlays);
        need(overlays != NULL, "overlay table");
    }
    char *rel = strdup(name);
    need(rel != NULL, "overlay path copy");
    overlays[noverlay++] = (Overlay){i, out_n, copy, rel, id};
    return 1;
}

// The HeapDef table a bigger game resolution needs (resolution.c): its texture heap and that heap's parent grow.
#define HEAPDEF "System/HeapSize/Product.Nin_NX_NVN.HeapDef.byml.zs"
static void heapdef_overlay(void) {
#ifndef ROMFS_DIRECTORY   // TotK's table, read from the image; a loose RomFS has neither
    if (res_heap_extra_kib() && rewrite_overlay(HEAPDEF, res_heapdef_build)) res_heapdef_served();
#endif
}

// Splatoon Raiders' graphics settings with its upscaler off, for TOTK_RAIDERS_3D=full (resolution.c raiders_scene_build).
static void raiders_scene_overlay(void) {
    if (!raiders_scene_full()) return;
    rewrite_overlay("Gyml/Default.game__gfx__parameter__ModuleParam.bgyml", raiders_scene_build);
    // The full-size 3D needs a larger render-target heap (resolution.c RAIDERS_DTA_EXTRA_KIB).
    rewrite_overlay("System/HeapSize/Product.Nin_Ounce_NVN2.HeapDef.byml.zs", res_heapdef_build);
}

static int xbox_prompts_ready;    // romfs-patches-xbox/manifest.tsv was next to romfs-index.bin at start
static int xbox_prompts_active;   // and overlay_init loaded it

// The prompts drawn from the bindings (tools/raiders_pc_prompts.py), one folder per style.
typedef struct {
    const char *folder, *value, *what;   // next to romfs-index.bin; its pad_layout value; its name in the log
    const char *style;                   // the tool's --style
    int ready, active;                   // its manifest.tsv was there at start, and overlay_init loaded it
    int redraw;                          // romfs_prompts_redraw_state; this and the next two under redraw_lock
    int logged;                          // a failure is logged once
    PlatChild *child;                    // the running redraw
} DrawnPrompts;

static DrawnPrompts pc_prompts = {.folder = "romfs-patches-pc", .value = "pc_prompts", .what = "keyboard and mouse",
                                  .style = "pc"};
static DrawnPrompts ps_prompts = {.folder = "romfs-patches-ps", .value = "ps_prompts", .what = "PlayStation", .style = "ps"};

// Those pad_layout asks for now, NULL for another layout.
static DrawnPrompts *drawn_prompts(void) {
    const char *set = cfg_value("TOTK_PAD_LAYOUT");
    return !strcasecmp(set, pc_prompts.value) ? &pc_prompts : !strcasecmp(set, ps_prompts.value) ? &ps_prompts : NULL;
}

int romfs_xbox_prompts_ready(void) { return xbox_prompts_ready; }
int romfs_xbox_prompts_active(void) { return xbox_prompts_active; }
int romfs_pc_prompts_ready(void) { return pc_prompts.ready; }
int romfs_pc_prompts_active(void) { return pc_prompts.active; }
int romfs_ps_prompts_ready(void) { return ps_prompts.ready; }
int romfs_ps_prompts_active(void) { return ps_prompts.active; }

// Loads the prompts folder <index_dir>/<name> in place of romfs-patches when pad_layout is value; *ready says whether
// its manifest was there, and the result whether it loaded. patches and wide: why overlay_init will not take it.
static int prompts_overlay(const char *name, const char *value, const char *what, const char *patches, int wide,
                           int *ready) {
    char dir[2100];
    *ready = snprintf(dir, sizeof dir, "%s/%s/manifest.tsv", index_dir, name) < (int)sizeof dir && plat_file_exists(dir);
    if (strcasecmp(cfg_value("TOTK_PAD_LAYOUT"), value)) return 0;
    if (!patches && *ready) {
        dir[strlen(dir) - strlen("/manifest.tsv")] = 0;
        int ok = overlay_load(dir, 1);
        if (ok) rt_log("RomFS overlay: %s button prompts (%s)", what, dir);
        else rt_log("RomFS overlay: %s failed its check (run the setup again); romfs-patches loads instead", dir);
        return ok;
    }
    rt_log("RomFS overlay: pad_layout = %s, but %s; Switch prompts stay", value,
           wide      ? "the game resolution takes the wide UI layout"
           : patches ? "TOTK_ROMFS_PATCHES is set"
                     : "its folder has no manifest.tsv (run the setup again)");
    return 0;
}

// ---- PC and PlayStation prompts that follow the bindings. The setup draws romfs-patches-pc and romfs-patches-ps for
// spr.ini's bind_ lines; when a binding changes later (the Controls tab, or spr.ini by hand before a start), the prompts
// pad_layout asks for are drawn again in the background for the next start, as the game reads them once at boot. What
// they are drawn from is prompt_binds_text: the BIND_ settings in effect, sorted, one "BIND_<button>=<value>" line each;
// tools/raiders_pc_prompts.py binds_text writes the same text into the folder's binds.txt. When it differs from the
// binds.txt of the newest drawing (<folder>-next, a redraw waiting for the next start, else <folder>),
// romfs_prompts_follow writes it to <folder>-binds.txt and starts the command of pc-prompts-redraw.txt (written by the
// setup for both styles: the bundled Python and the tool, or the AppImage and --draw-pc-prompts) with the install and
// RomFS folders and the style on its stdin. The tool draws into <folder>-next, again when the file changed meanwhile,
// and overlay_init moves that in place at the next start (prompts_take_next).
enum { PROMPT_BINDS_MAX = 64 };
typedef struct {
    int n;
    char key[PROMPT_BINDS_MAX][32], value[PROMPT_BINDS_MAX][160];
} PromptBinds;

static PlatMutex redraw_lock = PLAT_MUTEX_INIT;

static void prompt_bind_add(const char *key, const char *value, int from_env, void *ctx) {
    (void)from_env;
    PromptBinds *b = (PromptBinds *)ctx;
    if (strncmp(key, "BIND_", 5) || !value || !*value || strlen(key) >= sizeof b->key[0]) return;
    int i = 0;
    while (i < b->n && strcmp(b->key[i], key)) i++;
    if (i == b->n) {
        if (b->n == PROMPT_BINDS_MAX) return;
        snprintf(b->key[b->n++], sizeof b->key[0], "%s", key);
    }
    snprintf(b->value[i], sizeof b->value[0], "%s", value);   // the environment comes last and wins, as in cfg_get
}

// The bindings in effect as text (see above); 0 when it does not fit. Under redraw_lock (b is static).
static int prompt_binds_text(char *out, size_t cap) {
    static PromptBinds b;
    b.n = 0;
    cfg_each_active(prompt_bind_add, &b);
    int order[PROMPT_BINDS_MAX];
    for (int i = 0; i < b.n; i++) {   // insertion sort by name
        int j = i;
        for (; j > 0 && strcmp(b.key[order[j - 1]], b.key[i]) > 0; j--) order[j] = order[j - 1];
        order[j] = i;
    }
    size_t n = 0;
    out[0] = 0;
    for (int i = 0; i < b.n; i++) {
        int k = snprintf(out + n, cap - n, "%s=%s\n", b.key[order[i]], b.value[order[i]]);
        if (k < 0 || (size_t)k >= cap - n) return 0;
        n += (size_t)k;
    }
    return 1;
}

// 1 when the file at path holds exactly text.
static int file_holds(const char *path, const char *text) {
    if (!*text) return plat_file_size(path) == 0;
    uint64_t n = 0;
    char *got = (char *)plat_file_read(path, &n);
    int same = got && n == strlen(text) && !memcmp(got, text, n);
    free(got);
    return same;
}

// The redraw command of pc-prompts-redraw.txt: a program and its one argument, one per line. 0 without it.
static int redraw_command(char *exe, size_t ecap, char *arg, size_t acap) {
    char path[2200];
    snprintf(path, sizeof path, "%s/pc-prompts-redraw.txt", index_dir);
    uint64_t n = 0;
    char *text = (char *)plat_file_read(path, &n);
    if (!text) return 0;
    char *lines[2] = {0};
    int k = 0;
    for (char *p = text; k < 2 && p < text + n;) {
        char *e = memchr(p, '\n', (size_t)(text + n - p));
        if (!e) e = text + n;
        if (e > p && e[-1] == '\r') e[-1] = 0;
        *e = 0;
        lines[k++] = p;
        p = e + 1;
    }
    int ok = k == 2 && *lines[0] && snprintf(exe, ecap, "%s", lines[0]) < (int)ecap &&
             snprintf(arg, acap, "%s", lines[1]) < (int)acap && plat_file_exists(exe);
    free(text);
    return ok;
}

// Waits for the redraw (its stdout closes as it ends), then reaps it. Its last line is the tool's JSON result.
static void redraw_wait(void *arg) {
    DrawnPrompts *d = (DrawnPrompts *)arg;
    PlatChild *c = d->child;   // set before this thread started, and not again while redraw is 1
    char tail[512] = "", buf[256];
    for (long k; (k = plat_child_read(c, buf, sizeof buf - 1)) > 0;) {
        buf[k] = 0;
        size_t have = strlen(tail), add = (size_t)k;
        if (have + add >= sizeof tail) {   // keep the end
            size_t drop = have + add - (sizeof tail - 1);
            if (drop > have) drop = have;
            memmove(tail, tail + drop, have - drop + 1);
        }
        strncat(tail, buf, sizeof tail - strlen(tail) - 1);
    }
    plat_child_stop(c);
    int pass = strstr(tail, "\"status\": \"pass\"") != NULL, busy = strstr(tail, "\"status\": \"busy\"") != NULL;
    plat_mutex_lock(&redraw_lock);
    d->redraw = pass || busy ? 2 : -1;
    plat_mutex_unlock(&redraw_lock);
    if (pass) rt_log("RomFS overlay: %s prompts drawn for the changed bindings; they show from the next start", d->what);
    else if (busy) rt_log("RomFS overlay: an earlier redraw of the %s prompts is still running; it draws the new bindings "
                          "too", d->what);
    else rt_log("RomFS overlay: the redraw of the %s prompts failed (%s); run the setup again", d->what, tail);
    if (pass) romfs_prompts_follow();   // a change that came as it ended
}

void romfs_prompts_follow(void) {
    DrawnPrompts *d = drawn_prompts();
    if (!d || cfg_get("TOTK_ROMFS_PATCHES") || !index_dir[0]) return;
    static char text[PROMPT_BINDS_MAX * 200];
    char path[2300], exe[1100], arg[1100];
    plat_mutex_lock(&redraw_lock);
    if (!prompt_binds_text(text, sizeof text)) goto done;
    snprintf(path, sizeof path, "%s/%s-next/manifest.tsv", index_dir, d->folder);
    const char *newest = plat_file_exists(path) ? "-next" : "";
    snprintf(path, sizeof path, "%s/%s%s/binds.txt", index_dir, d->folder, newest);
    if (file_holds(path, text)) goto done;
    snprintf(path, sizeof path, "%s/%s-binds.txt", index_dir, d->folder);
    if (!file_holds(path, text) && !plat_file_write_atomic(path, text, strlen(text))) {
        if (!d->logged++) rt_log("RomFS overlay: cannot write %s; the %s prompts keep the old bindings", path, d->what);
        d->redraw = -1;
        goto done;
    }
    if (d->redraw == 1) goto done;   // the running redraw reads the file again before it ends
    if (!redraw_command(exe, sizeof exe, arg, sizeof arg)) {
        if (!d->logged++) rt_log("RomFS overlay: the bindings changed, but %s/pc-prompts-redraw.txt names no redraw "
                                 "command (run the setup again); the %s prompts keep the old bindings", index_dir, d->what);
        d->redraw = -1;
        goto done;
    }
    uint32_t err = 0;
    d->child = plat_child_start(exe, arg, &err);
    char folders[4400];
    const char *romfs = rt_config()->romfs;
    snprintf(folders, sizeof folders, "%s\n%s\n%s\n", index_dir, romfs ? romfs : "", d->style);
    if (!d->child || !plat_child_write(d->child, folders, strlen(folders)) ||
        !plat_thread_spawn(redraw_wait, d, "button prompts", 1 << 20)) {
        if (d->child) plat_child_stop(d->child);
        rt_log("RomFS overlay: cannot start %s %s (error %u); the %s prompts keep the old bindings", exe, arg, err, d->what);
        d->redraw = -1;
        goto done;
    }
    d->redraw = 1;
    rt_log("RomFS overlay: the bindings changed; drawing the %s prompts again for the next start (%s %s)", d->what, exe, arg);
done:
    plat_mutex_unlock(&redraw_lock);
}

int romfs_prompts_redraw_state(void) {
    DrawnPrompts *d = drawn_prompts();
    if (!d) return 0;
    plat_mutex_lock(&redraw_lock);
    int s = d->redraw;
    plat_mutex_unlock(&redraw_lock);
    return s;
}

// At start, before d's folder loads: a redraw finished since the last start replaces it.
static void prompts_take_next(const DrawnPrompts *d) {
    char next[2100], cur[2100], old[2100], manifest[2200];
    snprintf(next, sizeof next, "%s/%s-next", index_dir, d->folder);
    snprintf(manifest, sizeof manifest, "%s/manifest.tsv", next);
    if (!plat_file_exists(manifest)) return;
    snprintf(cur, sizeof cur, "%s/%s", index_dir, d->folder);
    snprintf(old, sizeof old, "%s/%s-old", index_dir, d->folder);
    fs_host_remove_tree(old);
    if (plat_fs_kind(cur) != PLAT_FS_MISSING && plat_fs_rename(cur, old, 0)) {
        rt_log("RomFS overlay: cannot move %s aside; the %s prompts drawn since stay in %s", cur, d->what, next);
        return;
    }
    if (plat_fs_rename(next, cur, 0)) {
        rt_log("RomFS overlay: cannot rename %s; the %s prompts drawn before stay", next, d->what);
        plat_fs_rename(old, cur, 0);
        return;
    }
    fs_host_remove_tree(old);
    rt_log("RomFS overlay: %s prompts drawn for the changed bindings are in place (%s)", d->what, cur);
}

static void overlay_init(void) {
    // TOTK_ROMFS_PATCHES unset: romfs-patches next to romfs-index.bin if it has a manifest (tools/make_romfs_patches.py).
    // A game resolution that is not 16:9 takes romfs-patches-<w>x<h> instead when it is there: the same overlay with
    // the UI laid out for that shape (make_romfs_patches.py --aspect), when the game version has the camera aspect patch
    // the layout goes with (res_wants_wide_overlay).
    // With pad_layout = xbox_prompts, romfs-patches-xbox in its place: the same patches with the A/B and X/Y prompts
    // swapped (tools/raiders_xbox_prompts.py); with pc_prompts, romfs-patches-pc: the prompts drawn as the keyboard
    // and mouse; with ps_prompts, romfs-patches-ps: as the PlayStation buttons (both tools/raiders_pc_prompts.py).
    // The game reads the archives once at boot, so the prompts stay until restart even though the layout itself changes
    // live. Each folder replaces romfs-patches as a whole and the setup builds no wide folder with these prompts, so a
    // wide game resolution keeps the Switch prompts.
    char def[2100];
    const char *patches = cfg_get("TOTK_ROMFS_PATCHES");
    int wide = 0;
    unsigned out[2];
    res_wanted(out);
    // Bananza's edge HUD is a complete overlay, selected at boot just like the
    // centered layout. Fall back to the centered overlay when it is not installed.
    if (!patches && !rt_game_version && res_wants_wide_overlay(out) &&
        !strcmp(cfg_value("TOTK_HUD_POSITION"), "edges")) {
        if (snprintf(def, sizeof def, "%s/romfs-patches-%ux%u-hud-edges/manifest.tsv", index_dir, out[0], out[1]) <
                (int)sizeof def && plat_file_exists(def)) {
            def[strlen(def) - strlen("/manifest.tsv")] = 0;
            patches = def, wide = 1;
        } else {
            rt_log("RomFS overlay: edge HUD layout missing for %ux%u; using the centered layout", out[0], out[1]);
        }
    }
    if (!patches && res_wants_wide_overlay(out)) {
        if (snprintf(def, sizeof def, "%s/romfs-patches-%ux%u/manifest.tsv", index_dir, out[0], out[1]) < (int)sizeof def &&
            plat_file_exists(def)) {
            def[strlen(def) - strlen("/manifest.tsv")] = 0;
            patches = def, wide = 1;
        } else {
            rt_log("RomFS overlay: no romfs-patches-%ux%u for this game resolution, the UI keeps its 16:9 layout "
                   "(tools/%s --aspect %ux%u)", out[0], out[1],
                   rt_game_version ? "make_romfs_patches.py" : "dkb_wide_layout.py", out[0], out[1]);
        }
    }
    xbox_prompts_active = prompts_overlay("romfs-patches-xbox", "xbox_prompts", "Xbox", patches, wide, &xbox_prompts_ready);
    DrawnPrompts *drawn = drawn_prompts(), *const styles[] = {&pc_prompts, &ps_prompts};
    if (!patches && drawn) prompts_take_next(drawn);
    for (int i = 0; i < 2; i++)
        styles[i]->active = prompts_overlay(styles[i]->folder, styles[i]->value, styles[i]->what, patches, wide,
                                            &styles[i]->ready);
    if (!patches && !xbox_prompts_active && !pc_prompts.active && !ps_prompts.active && snprintf(def, sizeof def, "%s/romfs-patches/manifest.tsv", index_dir) < (int)sizeof def &&
        plat_file_exists(def)) {
        def[strlen(def) - strlen("/manifest.tsv")] = 0;
        patches = def;
    }
    const char *dirs[2] = {patches, cfg_get("TOTK_ROMFS_MODS")};
    for (int i = 0; i < 2; i++)
        if (dirs[i] && *dirs[i] && strcmp(dirs[i], "0")) overlay_load(dirs[i], 0);
    mods_load();
    heapdef_overlay();
    raiders_scene_overlay();
    added_init();
    if (noverlay) qsort(overlays, noverlay, sizeof *overlays, overlay_order);
    for (size_t k = 1; k < noverlay; k++)
        if (overlays[k].index == overlays[k - 1].index)
            rt_fatal("RomFS overlay: %s and %s replace the same file %s", overlays[k - 1].path, overlays[k].path,
                     overlays[k].name);
}

// ---- start
// romfs-index.bin next to totk.exe, or TOTK_ROMFS_INDEX.
static void index_path(char *out, size_t cap) {
    const char *e = cfg_get("TOTK_ROMFS_INDEX");
    if (e && *e) {
        need(snprintf(out, cap, "%s", e) < (int)cap, "index path");
        return;
    }
    need(plat_exe_path(out, cap), "executable path");
    char *sep = plat_last_sep(out);
    size_t k = sep ? (size_t)(sep - out) + 1 : 0;
    need(k + 16 < cap, "executable path");
    strcpy(out + k, "romfs-index.bin");
}

static void load_index(void) {
    char path[2100];
    index_path(path, sizeof path);
    snprintf(index_dir, sizeof index_dir, "%s", path);
    char *sep = plat_last_sep(index_dir);
    if (sep) *sep = 0;
    else strcpy(index_dir, ".");
    uint64_t sz = 0;
    index_bytes = plat_file_read(path, &sz);
    if (!index_bytes) rt_fatal("RomFS index %s missing (tools/build_game.py writes it next to totk.exe)", path);
    need(sz >= 24 && sz < (128 << 20), "index size");
    index_size = (size_t)sz;
    uint8_t d[32];
    char hex[65];
    rt_sha256(index_bytes, index_size, d);
    hex32(d, hex);
    if (strcmp(hex, ROMFS_INDEX_SHA256))
        rt_fatal("RomFS index %s has SHA-256 %s, this build expects %s (rebuild with tools/build_game.py)", path, hex,
                 ROMFS_INDEX_SHA256);
    need(!memcmp(index_bytes, "TOTKRFS1", 8), "index format");
    memcpy(&file_count, index_bytes + 8, 8);
    memcpy(&strings_offset, index_bytes + 16, 8);
    need(file_count == ROMFS_FILE_COUNT && file_count < 1000000 && strings_offset == 24 + file_count * 24 &&
         strings_offset < index_size, "index layout");
    const char *previous = NULL;
    for (uint64_t i = 0; i < file_count; i++) {
        Entry e = entry(i);
        need(e.offset <= ROMFS_IMAGE_SIZE && e.size <= ROMFS_IMAGE_SIZE - e.offset, "file bounds");
        need(e.name < index_size - strings_offset && e.len > 1 && e.len <= index_size - strings_offset - e.name,
             "name bounds");
        const char *name = entry_name(e);
        need(name[e.len - 1] == 0 && strlen(name) == e.len - 1 && (!previous || strcmp(previous, name) < 0),
             "sorted paths");
        previous = name;
    }
    rt_log("RomFS index %s: SHA-256 ok, %llu files, %zu bytes", path, (unsigned long long)file_count, index_size);
}

static void init_once(void *param) {
    (void)param;
#ifdef ROMFS_MISSING
    rt_fatal("this build has no RomFS: tools/build_game.py found no index.json in its --romfs directory");
#else
    double t0 = now_s();
    load_index();
    const char *dir = rt_config()->romfs;
#ifdef ROMFS_DIRECTORY
    // Name the folder: a player who copied only the executable (SPR issue #53) sees where the game files go.
    if (!plat_dir_exists(dir))
        rt_fatal("RomFS: the game's RomFS folder %s is missing; put the extracted romfs folder next to the executable "
                 "or name its place with --romfs or TOTK_ROMFS", dir ? dir : "(none)");
    snprintf(image_file, sizeof image_file, "%s", dir);
    rt_log("RomFS directory %s: %llu indexed files", dir, (unsigned long long)file_count);
    // Overlays work on a loose folder too (Raiders' romfs-patches-xbox): overlay_load hashes each original in the
    // folder and romfs_open serves the overlay in its place.
    overlay_init();
    rt_log("RomFS ready: loose directory, %zu overlays, %zu added, %.2f s", noverlay, nadded, now_s() - t0);
    return;
#endif
    need(snprintf(image_file, sizeof image_file, "%s/romfs.bin", dir) < (int)sizeof image_file, "image path");
    image = open_read(image_file);
    if (!image) rt_fatal("RomFS image %s missing; put romfs.bin into the romfs folder next to totk or set TOTK_ROMFS",
                         image_file);
    PlatFileId sz;
    need(plat_file_id(image, &sz), "image size");
    if (sz.size != ROMFS_IMAGE_SIZE)
        rt_fatal("RomFS image %s has %llu bytes, the index was built for %llu", image_file,
                 (unsigned long long)sz.size, (unsigned long long)ROMFS_IMAGE_SIZE);
    rt_log("RomFS image %s: size ok (%llu bytes)", image_file, (unsigned long long)ROMFS_IMAGE_SIZE);
    verify_image(index_dir);
    const char *mm = cfg_get("TOTK_ROMFS_MMAP");
    if (mm && strcmp(mm, "0")) {
        const void *v = plat_file_map(image);
        if (v) {
            image_map = v;
            rt_log("RomFS: mapped read path enabled");
        } else {
            rt_log("RomFS: mapping failed; using positional reads");
        }
    }
    overlay_init();
    rt_log("RomFS ready: %llu files, %zu overlays, %zu added, %.2f s", (unsigned long long)file_count, noverlay,
           nadded, now_s() - t0);
#endif
    return;
}

void fs_init(void) {
    static PlatOnce once = PLAT_ONCE_INIT;
    plat_once(&once, init_once, NULL);
}

// ---- the RomFS interface (fs.h)
// Every RomFS and host file open passes here: a scripted "wait file" line (input.c) matches it. The trace line carries
// the world clock (frame_step_world_us, -1 before it starts), the time a wait line on that open names.
void fs_trace(const char *what, const char *path) {
    static double t0;
    input_file_opened(path);
    if (!(rt_trace & RT_TRACE_FS)) return;
    if (!t0) t0 = now_s();
    rt_log("fs %8.3f @%.1f %s %s", now_s() - t0, frame_step_world_us() / 1000.0, what, path ? path : "(null)");
}

uint64_t romfs_file_count(void) { return file_count; }

const char *romfs_entry(uint64_t i, uint64_t *offset, uint64_t *size) {
    if (i >= file_count) return NULL;
    Entry e = entry(i);
    if (offset) *offset = e.offset;
    if (size) *size = e.size;
    return entry_name(e);
}

const char *romfs_image_path(void) { return image_file; }

size_t romfs_overlay_count(void) { return noverlay; }

const char *romfs_overlay(size_t k, const char **file, uint64_t *size, int *is_added) {
    if (k >= noverlay) return NULL;
    *file = overlays[k].path;
    *size = overlays[k].size;
    *is_added = overlays[k].index >= file_count;
    return overlays[k].name;
}

int romfs_owns(const char *path) {
    size_t n = strlen(mount_name);
    return n && path && !strncmp(path, mount_name, n) && path[n] == ':';
}

int romfs_handle(uint64_t h) { return h > ROMFS_HANDLE_BASE && h < ROMFS_HANDLE_BASE + NH; }

uint32_t romfs_mount(const char *name) {
    fs_init();
    if (!name || !romfs_path_valid_relative(name) || strlen(name) >= sizeof mount_name || strchr(name, '/') ||
        strchr(name, ':'))
        return FS_R_INVALID;
    plat_mutex_lock(&lock);
    if (*mount_name && strcmp(name, mount_name)) rt_fatal("second RomFS mount %s (%s is mounted)", name, mount_name);
    strcpy(mount_name, name);
    plat_mutex_unlock(&lock);
    rt_log("fs mount %s: -> RomFS", name);
    return 0;
}

uint32_t romfs_open(uint64_t *out, const char *path, int mode) {
    fs_trace("rom", path);
    if (!out || mode != FS_OPEN_READ) return FS_R_UNSUPPORTED_OPEN;
    const char *p = romfs_path_relative(mount_name, path);
    if (!p) return FS_R_PATH_NOT_FOUND;
    uint64_t i = file_index(p);
    if (i == UINT64_MAX) return FS_R_PATH_NOT_FOUND;
#ifdef ROMFS_DIRECTORY
    // A file an overlay replaces or adds is served from the overlay below, as with an image; the others are opened
    // in the folder.
    if (!overlay_slot(i)) {
        char full[4096];
        if (snprintf(full, sizeof full, "%s/%s", rt_config()->romfs, p) >= (int)sizeof full)
            return FS_R_INVALID;
        PlatFile *direct = open_read(full);
        if (!direct) return FS_R_PATH_NOT_FOUND;
        plat_mutex_lock(&lock);
        for (unsigned j = 1; j < NH; j++)
            if (!handles[j]) {
                handles[j] = i + 1;
                handle_ovl[j] = UINT32_MAX;
                handle_file[j] = direct;
                *out = ROMFS_HANDLE_BASE + j;
                plat_mutex_unlock(&lock);
                return 0;
            }
        plat_mutex_unlock(&lock);
        plat_file_close(direct);
        rt_fatal("RomFS file handle table full (%d)", NH);
    }
#endif
    uint32_t ov = overlay_slot(i);
    PlatFile *f = NULL;
    if (ov) {
        const Overlay *o = &overlays[ov - 1];
        f = open_read(o->path);
        Identity id;
        if (f) id = identity_of(f);
        if (!f || memcmp(&id, &o->id, sizeof id))
            rt_fatal("RomFS overlay %s is missing or changed since the start check (restart the game)", o->path);
    }
    plat_mutex_lock(&lock);
    for (unsigned j = 1; j < NH; j++)
        if (!handles[j]) {
            handles[j] = i + 1;
            handle_ovl[j] = ov;
            handle_file[j] = f;
            *out = ROMFS_HANDLE_BASE + j;
            plat_mutex_unlock(&lock);
            return 0;
        }
    plat_mutex_unlock(&lock);
    rt_fatal("RomFS file handle table full (%d)", NH);
}

// The handle's index row (an added file's is empty: its bytes are all in its overlay), and where its bytes come from:
// the overlay file, or the original's range of the image.
static int handle_source(uint64_t h, PlatFile **f, uint64_t *base, uint64_t *size) {
    if (!romfs_handle(h)) return 0;
    uint64_t j = h - ROMFS_HANDLE_BASE;
    plat_mutex_lock_shared(&lock);
    uint64_t i = handles[j];
    uint32_t ov = handle_ovl[j];
    PlatFile *of = handle_file[j];
    plat_mutex_unlock_shared(&lock);
    if (!i) return 0;
#ifdef ROMFS_DIRECTORY
    if (ov == UINT32_MAX) {
        *f = of;
        *base = 0;
        PlatFileId id;
        need(of && plat_file_id(of, &id), "loose file information");
        *size = id.size;
        return 1;
    }
#endif
    if (ov) {
        *f = of;
        *base = 0;
        *size = overlays[ov - 1].size;
    } else {
        Entry e = entry(i - 1);
        *f = image;
        *base = e.offset;
        *size = e.size;
    }
    return 1;
}

// Writes the index entry of an open handle into buf ("?" when it has none) and returns buf, for the slow-read report
// below: a read that takes tens of milliseconds blocks the guest thread that asked for it, which is what a stalled
// frame looks like from inside the port. The caller owns buf, because several guest threads read at once.
static const char *read_name(uint64_t h, char *buf, size_t cap) {
    uint64_t off = 0, sz = 0;
    const char *p = NULL;
    if (romfs_handle(h)) {
        size_t j = (size_t)(h - ROMFS_HANDLE_BASE);
        plat_mutex_lock_shared(&lock);
        uint64_t i = handles[j];
        plat_mutex_unlock_shared(&lock);
        if (i) p = romfs_entry(i, &off, &sz);
    }
    snprintf(buf, cap, "%s", p ? p : "?");
    return buf;
}

uint32_t romfs_read(uint64_t *out, uint64_t h, int64_t offset, void *buffer, uint64_t size) {
    PlatFile *f;
    uint64_t base, fsize;
    if (!out || offset < 0 || !handle_source(h, &f, &base, &fsize)) return FS_R_INVALID;
    if ((uint64_t)offset > fsize || (!buffer && size)) return FS_R_INVALID;
    uint64_t n = size < fsize - (uint64_t)offset ? size : fsize - (uint64_t)offset, done = 0;
    uint64_t t0 = kern_now_ns();
    if (f == image && image_map) {
        memcpy(buffer, image_map + base + (uint64_t)offset, (size_t)n);
        done = n;
    }
    while (done < n) {
        uint32_t chunk = n - done > READ_CHUNK ? READ_CHUNK : (uint32_t)(n - done);
        int64_t r = read_at(f, (uint8_t *)buffer + done, chunk, base + (uint64_t)offset + done);
        if (r <= 0) rt_fatal("RomFS read failure at %#llx", (unsigned long long)(base + offset + done));
        done += (uint64_t)r;
    }
    uint64_t dt = kern_now_ns() - t0;
    if (dt >= 50000000ull) {   // 50 ms: long enough to be the whole frame
        char name[160];
        rt_log("romfs: slow read %s: %llu KiB in %.1f ms%s", read_name(h, name, sizeof name),
               (unsigned long long)(n / 1024), dt / 1e6, f == image && image_map ? ", from the mapping" : "");
    }
    *out = done;
    return 0;
}

uint32_t romfs_size(int64_t *out, uint64_t h) {
    PlatFile *f;
    uint64_t base, size;
    if (!out || !handle_source(h, &f, &base, &size)) return FS_R_INVALID;
    *out = (int64_t)size;
    return 0;
}

void romfs_close(uint64_t h) {
    PlatFile *f;
    uint64_t base, size;
    if (!handle_source(h, &f, &base, &size))
        rt_fatal("RomFS: close of invalid file handle %#llx", (unsigned long long)h);
    uint64_t j = h - ROMFS_HANDLE_BASE;
    plat_mutex_lock(&lock);
    PlatFile *of = handle_file[j];
    handles[j] = 0;
    handle_ovl[j] = 0;
    handle_file[j] = NULL;
    plat_mutex_unlock(&lock);
    if (of) plat_file_close(of);
}

uint32_t romfs_entry_type(int *out, const char *path) {
    if (!out) return FS_R_INVALID;
    const char *p = romfs_path_relative(mount_name, path);
    if (!p) return FS_R_PATH_NOT_FOUND;
    if (file_index(p) != UINT64_MAX) {
        *out = FS_ENTRY_FILE;
        return 0;
    }
    char dir[4096];
    if (snprintf(dir, sizeof dir, "%s/", p) >= (int)sizeof dir) return FS_R_INVALID;
    if (folder_exists(dir)) {
        *out = FS_ENTRY_DIRECTORY;
        return 0;
    }
    return FS_R_PATH_NOT_FOUND;
}

// ---- overrides
// nn::Result nn::fs::MountRom(const char *name, void *cache, size_t cache_size)
static void ov_mount_rom(Cpu *c) { ret_x(c, romfs_mount(arg_p(c, 0))); }
// nn::Result nn::fs::QueryMountRomCacheSize(size_t *out): no cache needed, the host reads the image directly
static void ov_query_cache(Cpu *c) {
    uint64_t *out = arg_p(c, 0);
    if (out) *out = 0;
    ret_x(c, out ? 0 : FS_R_INVALID);
}
// void nn::fs::InitializeForApplication(): SDK-internal; opens the index instead of the fs service session
static void ov_initialize(Cpu *c) {
    (void)c;
    fs_init();
}

HOST_OVERRIDE("_ZN2nn2fs8MountRomEPKcPvm", ov_mount_rom);
HOST_OVERRIDE("_ZN2nn2fs22QueryMountRomCacheSizeEPm", ov_query_cache);
HOST_OVERRIDE("_ZN2nn2fs24InitializeForApplicationEv", ov_initialize);
