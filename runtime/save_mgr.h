// Save manager (runtime/save_mgr.c): multiple save slots, manual & automatic backups, and folder import/export.
//
// The active slot always lives at <profile>/save/<uid>/ so existing saves, scripts, and older builds keep working
// unchanged. Inactive slots live under <profile>/save-slots/<id>/, manual backups under
// <profile>/save-backups-manual/<id>/, and rolling automatic backups remain in <profile>/save-backup/<timestamp>/.
// Any operation that replaces the active save (slot switch, backup restore, or active-slot import) writes an atomic
// <profile>/save-pending.ini record and executes in fs_host.c storage_init() right after save_recover() and before
// nn::fs::MountSaveData opens the save, so the running game never holds stale save state.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SAVE_MGR_ID_CAP 48
#define SAVE_MGR_NAME_CAP 64
#define SAVE_MGR_ERR_CAP 256
#define SAVE_MGR_MAX_SLOTS 32
#define SAVE_MGR_MAX_BACKUPS 64

typedef struct {
    char id[SAVE_MGR_ID_CAP];
    char name[SAVE_MGR_NAME_CAP];
    int64_t created;      // Unix seconds (0 if unknown)
    int64_t updated;      // Unix seconds (0 if unknown)
    int active;           // 1 for the currently mounted save slot
    int pending_target;   // 1 if a queued switch will make this slot active on next restart
    int file_count;
    uint64_t total_bytes;
} SaveSlot;

typedef struct {
    char id[SAVE_MGR_ID_CAP];
    char label[SAVE_MGR_NAME_CAP];
    char slot_name[SAVE_MGR_NAME_CAP];
    int64_t created;      // Unix seconds (0 if unknown)
    int manual;           // 1 = save-backups-manual, 0 = fs_host.c rolling save-backup
    int file_count;
    uint64_t total_bytes;
} SaveBackup;

enum {
    SAVE_PEND_NONE = 0,
    SAVE_PEND_SWITCH = 1,
    SAVE_PEND_RESTORE_MANUAL = 2,
    SAVE_PEND_RESTORE_AUTO = 3,
    SAVE_PEND_IMPORT = 4,
};

typedef struct {
    int kind;
    char target[SAVE_MGR_ID_CAP];       // slot id or backup id
    char label[SAVE_MGR_NAME_CAP];      // human-readable target name for the UI
} SavePending;

// Startup hook called by fs_host.c storage_init() immediately after save_recover(), before MountSaveData.
// Applies any queued switch, restore, or import and recovers from an interrupted swap.
void save_mgr_apply_pending(const char *profile_dir, const char *save_root);

// Override profile and active save paths (for standalone tests). NULL restores runtime fs_host paths.
void save_mgr_set_roots(const char *profile_dir, const char *save_root);

// Resolves the current profile directory into out; returns 1 on success.
int save_mgr_profile_dir(char *out, size_t cap);

// Lists save slots (initializing default slot "slot1" / "Main" if needed). Returns slot count (0..cap).
int save_mgr_list_slots(SaveSlot *out, int cap, char *active_id, size_t active_cap);

// Slot actions. Return 1 on success, 0 on failure (writing a short reason into err when non-NULL).
int save_mgr_create_slot(const char *name, char *new_id, size_t id_cap, char *err, size_t err_cap);
int save_mgr_duplicate_slot(const char *src_id, const char *name, char *new_id, size_t id_cap, char *err, size_t err_cap);
int save_mgr_rename_slot(const char *slot_id, const char *new_name, char *err, size_t err_cap);
int save_mgr_delete_slot(const char *slot_id, char *err, size_t err_cap);
int save_mgr_queue_switch(const char *slot_id, char *err, size_t err_cap);

// Backup actions. manual=1 lists manual backups (newest first), manual=0 lists automatic rolling backups (newest first).
int save_mgr_list_backups(int manual, SaveBackup *out, int cap);
int save_mgr_create_backup(const char *label, char *new_id, size_t id_cap, char *err, size_t err_cap);
int save_mgr_promote_auto_backup(const char *auto_id, const char *label, char *new_id, size_t id_cap,
                                 char *err, size_t err_cap);
int save_mgr_delete_backup(const char *backup_id, char *err, size_t err_cap);
int save_mgr_queue_restore(int manual, const char *backup_id, char *err, size_t err_cap);
int save_mgr_restore_as_slot(int manual, const char *backup_id, const char *slot_name,
                             char *new_id, size_t id_cap, char *err, size_t err_cap);

// Import / Export.
// replace_active=0 creates a new inactive slot immediately.
// replace_active=1 stages the import and queues it for next restart (backing up the current save first).
int save_mgr_import_folder(const char *src_folder, const char *slot_name, int replace_active,
                           char *new_id, size_t id_cap, char *err, size_t err_cap);
int save_mgr_export_slot(const char *slot_id, const char *dst_parent, char *created_dir, size_t dir_cap,
                         char *err, size_t err_cap);
int save_mgr_export_backup(int manual, const char *backup_id, const char *dst_parent, char *created_dir, size_t dir_cap,
                           char *err, size_t err_cap);

// Pending restart operation query and cancellation.
void save_mgr_pending(SavePending *out);
void save_mgr_cancel_pending(void);

#ifdef __cplusplus
}
#endif
