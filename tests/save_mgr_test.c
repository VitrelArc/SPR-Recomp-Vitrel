// Standalone unit test for runtime/save_mgr.c.
// Compile with: clang -DSAVE_MGR_STANDALONE -Iruntime tests/save_mgr_test.c runtime/save_mgr.c runtime/platform/win32.c ...
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "platform/platform.h"
#include "save_mgr.h"

static int g_pass, g_fail;

#define CHECK(cond, msg) do { \
    if (cond) { g_pass++; } \
    else { g_fail++; fprintf(stderr, "FAIL line %d: %s\n", __LINE__, msg); } \
} while (0)

static void write_text(const char *path, const char *s) {
    int ok = plat_file_write(path, s, strlen(s));
    CHECK(ok, "write_text");
}

static int file_equals(const char *path, const char *want) {
    uint64_t sz = 0;
    uint8_t *buf = plat_file_read(path, &sz);
    if (!buf) return 0;
    int eq = sz == strlen(want) && memcmp(buf, want, sz) == 0;
    free(buf);
    return eq;
}

static void rm_rec(const char *path);
static int rm_cb(const char *name, int kind, uint64_t size, void *ctx) {
    (void)size;
    char child[1024];
    snprintf(child, sizeof child, "%s/%s", (const char *)ctx, name);
    if (kind == PLAT_FS_DIR) rm_rec(child);
    else plat_fs_unlink(child);
    return 1;
}
static void rm_rec(const char *path) {
    int k = plat_fs_kind(path);
    if (k == PLAT_FS_MISSING) return;
    if (k == PLAT_FS_DIR) {
        plat_fs_list(path, rm_cb, (void *)path);
        plat_fs_rmdir(path);
    } else {
        plat_fs_unlink(path);
    }
}

int main(void) {
    char tmp[PLAT_PATH_MAX], root[1024], profile[1024], save_root[1024], p[1200];
    CHECK(plat_temp_dir(tmp, sizeof tmp) != 0, "plat_temp_dir");
    snprintf(root, sizeof root, "%s/spr_save_mgr_test_%u", tmp, plat_process_id());
    rm_rec(root);

    snprintf(profile, sizeof profile, "%s/profile", root);
    snprintf(save_root, sizeof save_root, "%s/save/0123456789abcdef0123456789abcdef", profile);
    plat_file_mkdir_p(save_root);
    snprintf(p, sizeof p, "%s/save.dat", save_root);
    write_text(p, "main-v1");

    save_mgr_set_roots(profile, save_root);

    // 1. Default initialization exposes existing save as active slot1 ("Main").
    // Also verify listing backups BEFORE any backup folder exists (regression test for uninitialized DirList).
    SaveBackup init_baks[SAVE_MGR_MAX_BACKUPS];
    CHECK(save_mgr_list_backups(1, init_baks, SAVE_MGR_MAX_BACKUPS) == 0, "list manual backups before folder exists");
    CHECK(save_mgr_list_backups(0, init_baks, SAVE_MGR_MAX_BACKUPS) == 0, "list auto backups before folder exists");

    SaveSlot slots[SAVE_MGR_MAX_SLOTS];
    char active[SAVE_MGR_ID_CAP] = "";
    int n = save_mgr_list_slots(slots, SAVE_MGR_MAX_SLOTS, active, sizeof active);
    CHECK(n == 1, "default slot count is 1");
    CHECK(!strcmp(active, "slot1"), "default active is slot1");
    CHECK(slots[0].active == 1 && !strcmp(slots[0].name, "Main"), "slot1 is active Main");
    CHECK(slots[0].file_count == 1 && slots[0].total_bytes == 7, "slot1 counts existing save file");

    // 2. Create empty slot, rename it, duplicate active slot, refuse deleting active.
    char slot2[SAVE_MGR_ID_CAP] = "", slot3[SAVE_MGR_ID_CAP] = "", err[SAVE_MGR_ERR_CAP] = "";
    CHECK(save_mgr_create_slot("Second Run", slot2, sizeof slot2, err, sizeof err), "create slot2");
    CHECK(save_mgr_rename_slot(slot2, "Alt Run", err, sizeof err), "rename slot2");
    CHECK(save_mgr_duplicate_slot("slot1", "Main Copy", slot3, sizeof slot3, err, sizeof err), "duplicate slot1");
    CHECK(!save_mgr_delete_slot("slot1", err, sizeof err), "refuse deleting active slot");

    n = save_mgr_list_slots(slots, SAVE_MGR_MAX_SLOTS, active, sizeof active);
    CHECK(n == 3, "three slots listed");
    CHECK(!strcmp(slots[1].name, "Alt Run") && slots[1].file_count == 0, "slot2 renamed and empty");
    CHECK(!strcmp(slots[2].name, "Main Copy") && slots[2].file_count == 1, "slot3 duplicated active save");

    // 3. Queue switch to empty slot2, simulate restart via save_mgr_apply_pending.
    CHECK(save_mgr_queue_switch(slot2, err, sizeof err), "queue switch to slot2");
    SavePending pend;
    save_mgr_pending(&pend);
    CHECK(pend.kind == SAVE_PEND_SWITCH && !strcmp(pend.target, slot2), "pending switch recorded");

    // Modify active save before restart to prove final progress is preserved into slot1.
    snprintf(p, sizeof p, "%s/save.dat", save_root);
    write_text(p, "main-v2");

    save_mgr_apply_pending(profile, save_root);
    save_mgr_pending(&pend);
    CHECK(pend.kind == SAVE_PEND_NONE, "pending cleared after apply");

    n = save_mgr_list_slots(slots, SAVE_MGR_MAX_SLOTS, active, sizeof active);
    CHECK(!strcmp(active, slot2), "slot2 is now active");
    snprintf(p, sizeof p, "%s/save.dat", save_root);
    CHECK(!plat_file_exists(p), "active save_root is empty for new slot2");
    snprintf(p, sizeof p, "%s/save-slots/slot1/save.dat", profile);
    CHECK(file_equals(p, "main-v2"), "slot1 preserved main-v2");

    // Write progress into slot2, then switch back to slot1.
    snprintf(p, sizeof p, "%s/save.dat", save_root);
    write_text(p, "alt-v1");
    CHECK(save_mgr_queue_switch("slot1", err, sizeof err), "queue switch back to slot1");
    save_mgr_apply_pending(profile, save_root);
    snprintf(p, sizeof p, "%s/save.dat", save_root);
    CHECK(file_equals(p, "main-v2"), "slot1 restored main-v2");
    snprintf(p, sizeof p, "%s/save-slots/%s/save.dat", profile, slot2);
    CHECK(file_equals(p, "alt-v1"), "slot2 preserved alt-v1");

    // 4. Manual backup + restore (verifying pre-restore safety backup).
    char bak1[SAVE_MGR_ID_CAP] = "";
    CHECK(save_mgr_create_backup("Before raid", bak1, sizeof bak1, err, sizeof err), "create manual backup");
    SaveBackup baks[SAVE_MGR_MAX_BACKUPS];
    int nb = save_mgr_list_backups(1, baks, SAVE_MGR_MAX_BACKUPS);
    CHECK(nb == 1 && !strcmp(baks[0].label, "Before raid"), "manual backup listed");

    snprintf(p, sizeof p, "%s/save.dat", save_root);
    write_text(p, "main-v3-bad");
    CHECK(save_mgr_queue_restore(1, bak1, err, sizeof err), "queue manual restore");
    save_mgr_apply_pending(profile, save_root);
    snprintf(p, sizeof p, "%s/save.dat", save_root);
    CHECK(file_equals(p, "main-v2"), "restore brought back main-v2");
    nb = save_mgr_list_backups(1, baks, SAVE_MGR_MAX_BACKUPS);
    CHECK(nb == 2, "pre-restore safety backup was created automatically");

    // Restore backup as a new slot.
    char slot4[SAVE_MGR_ID_CAP] = "";
    CHECK(save_mgr_restore_as_slot(1, bak1, "From Backup", slot4, sizeof slot4, err, sizeof err), "restore as slot");
    snprintf(p, sizeof p, "%s/save-slots/%s/save.dat", profile, slot4);
    CHECK(file_equals(p, "main-v2"), "restored slot has backup data");

    // 5. Automatic backup listing & promotion to manual.
    snprintf(p, sizeof p, "%s/save-backup/20261231-060000-001", profile);
    plat_file_mkdir_p(p);
    snprintf(p, sizeof p, "%s/save-backup/20261231-060000-001/save.dat", profile);
    write_text(p, "auto-snap");
    int na = save_mgr_list_backups(0, baks, SAVE_MGR_MAX_BACKUPS);
    CHECK(na == 1 && !strcmp(baks[0].id, "20261231-060000-001"), "auto backup listed");
    char prom[SAVE_MGR_ID_CAP] = "";
    CHECK(save_mgr_promote_auto_backup("20261231-060000-001", "Kept auto", prom, sizeof prom, err, sizeof err),
          "promote auto backup");
    snprintf(p, sizeof p, "%s/save-backups-manual/%s/save.dat", profile, prom);
    CHECK(file_equals(p, "auto-snap"), "promoted backup contains auto-snap");

    // 6. Import folder (nested Switch/profile layout auto-unwrapped, empty rejected, staged replace active).
    char imp_empty[1024], imp_nested[1024], imp_direct[1024];
    snprintf(imp_empty, sizeof imp_empty, "%s/empty_dir", root);
    plat_file_mkdir_p(imp_empty);
    CHECK(!save_mgr_import_folder(imp_empty, "Empty", 0, NULL, 0, err, sizeof err), "reject empty import folder");

    snprintf(imp_nested, sizeof imp_nested, "%s/switch_dump/save/fedcba9876543210fedcba9876543210", root);
    plat_file_mkdir_p(imp_nested);
    snprintf(p, sizeof p, "%s/save.dat", imp_nested);
    write_text(p, "from-switch");
    snprintf(imp_nested, sizeof imp_nested, "%s/switch_dump", root);
    char slot5[SAVE_MGR_ID_CAP] = "";
    CHECK(save_mgr_import_folder(imp_nested, "Switch Import", 0, slot5, sizeof slot5, err, sizeof err),
          "import nested Switch profile as new slot");
    snprintf(p, sizeof p, "%s/save-slots/%s/save.dat", profile, slot5);
    CHECK(file_equals(p, "from-switch"), "imported nested save unwrapped cleanly");

    snprintf(imp_direct, sizeof imp_direct, "%s/direct_imp", root);
    plat_file_mkdir_p(imp_direct);
    snprintf(p, sizeof p, "%s/save.dat", imp_direct);
    write_text(p, "direct-replace");
    CHECK(save_mgr_import_folder(imp_direct, "Direct", 1, NULL, 0, err, sizeof err), "queue active import replace");
    save_mgr_apply_pending(profile, save_root);
    snprintf(p, sizeof p, "%s/save.dat", save_root);
    CHECK(file_equals(p, "direct-replace"), "active save replaced by staged import");

    // 7. Export slot into destination folder without touching sibling files.
    char exp_dst[1024], exp_created[PLAT_PATH_MAX] = "";
    snprintf(exp_dst, sizeof exp_dst, "%s/exports", root);
    plat_file_mkdir_p(exp_dst);
    snprintf(p, sizeof p, "%s/keep.txt", exp_dst);
    write_text(p, "untouched");
    CHECK(save_mgr_export_slot("slot1", exp_dst, exp_created, sizeof exp_created, err, sizeof err), "export active slot");
    snprintf(p, sizeof p, "%s/save.dat", exp_created);
    CHECK(file_equals(p, "direct-replace"), "exported folder has save.dat");
    snprintf(p, sizeof p, "%s/keep.txt", exp_dst);
    CHECK(file_equals(p, "untouched"), "export did not disturb sibling files");

    // 8. Reject path traversal IDs & delete inactive slot & delete manual backup.
    CHECK(!save_mgr_delete_slot("../save", err, sizeof err), "reject traversal slot id");
    CHECK(!save_mgr_delete_backup("../save", err, sizeof err), "reject traversal backup id");
    CHECK(save_mgr_delete_slot(slot3, err, sizeof err), "delete inactive slot3");
    CHECK(save_mgr_delete_backup(bak1, err, sizeof err), "delete manual backup");

    // 9. Crash recovery: if save_root is missing and .swap-out exists, startup rolls it back.
    char swap_out[1200];
    snprintf(swap_out, sizeof swap_out, "%s/save-slots/.swap-out", profile);
    CHECK(plat_fs_rename(save_root, swap_out, 1) == 0, "simulate interrupted swap");
    save_mgr_apply_pending(profile, save_root);
    snprintf(p, sizeof p, "%s/save.dat", save_root);
    CHECK(file_equals(p, "direct-replace"), "crash recovery restored save_root from .swap-out");

    save_mgr_set_roots(NULL, NULL);
    rm_rec(root);
    printf("save_mgr_test: %d passed, %d failed\n", g_pass, g_fail);
    return g_fail ? 1 : 0;
}
