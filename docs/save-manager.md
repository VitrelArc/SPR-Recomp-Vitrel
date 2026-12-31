# Save Manager

SPR Recomp includes a built-in Save Manager for keeping multiple playthroughs, making manual backups, restoring the game's
automatic backups, and importing or exporting save folders.

Open it in the in-game menu: **F1 > Game > Save manager**. Next to it is **Open saves folder**, which opens your profile
directory in your file manager.

## Save slots

Your existing save automatically appears as the active **Main** slot. You do not need to migrate anything, and your active
save always stays in the standard `save/<uid>/` location so older builds keep working with it.

- **+ New empty slot:** creates a blank slot for a fresh playthrough.
- **Duplicate active / Duplicate slot:** copies a slot into a new independent slot right away.
- **Rename:** select any slot on the left, edit its name on the right, and press **Rename** (or Enter).
- **Delete slot:** permanently deletes an **inactive** slot (with a confirmation prompt). To delete the active slot, switch
  to another slot first.

### Switching slots

Because the game keeps save data in memory while running, switching the active slot happens cleanly at startup **before**
the game mounts the save:

1. Select an inactive slot and press **Switch & restart** (or **Switch to this slot** to apply the next time you launch).
2. A banner at the top shows the pending change with **Restart now** and **Cancel pending** buttons.
3. When the game closes and restarts, any final autosave finishes writing to your previous slot first, that slot is stored
   under `save-slots/`, and the chosen slot is loaded as active.

## Backups (manual and automatic)

The Save Manager shows two backup lists on the left:

- **Manual backups** (`save-backups-manual/`): snapshots you create yourself. The game never deletes or rotates them.
  Enter an optional label on the right (for example, *Before boss fight*) and press **Create backup**, or press
  **+ Backup active save now** on the left.
- **Automatic backups** (`save-backup/`): the 3 most recent committed saves that the host creates automatically as the
  game saves. Select one and press **Keep as manual backup** if you want to preserve it permanently.

### Restoring a backup

Select any manual or automatic backup on the left:

- **Restore as new slot** creates a separate slot from that backup right away without touching your active save.
- **Restore to active slot** replaces your active save on restart. Before anything is overwritten, the Save Manager
  automatically creates a `"Before restore"` manual safety backup of your current save so you can always go back.

## Importing and exporting save folders

### Importing a save

You can import a folder containing `save.dat` directly, or pick a parent profile / Switch / emulator save folder. If the
folder contains a single `save/<32-hex-uid>/` or `<32-hex-uid>/` subfolder, the Save Manager automatically unwraps it.

- **Import as new slot...** (recommended): copies the save into a brand-new inactive slot right away. Your active save is
  untouched, and you can switch to the imported slot whenever you are ready.
- **Import & replace active...**: stages the imported files and replaces your active save on restart, automatically creating
  a `"Before import"` manual safety backup of your current save first.

For safety, imports ignore symbolic links and refuse empty folders or folders larger than 512 files / 256 MiB (so picking a
whole drive or user folder by mistake will not copy unrelated files).

### Exporting a save

Select any slot or backup and press **Export slot...** or **Export backup...**, then choose a destination folder. The Save
Manager creates a new timestamped subfolder (`SPR-Save-<name>-<timestamp>`) inside the folder you chose so it never
overwrites existing files there, and opens the exported folder.

### Using Paste path (Steam Deck / no desktop dialog)

Every import and export action also has a **Paste path** button right beside it. Copy a folder path to the clipboard
(for example, **Copy as path** in Windows Explorer — surrounding quotes are stripped automatically) and press the paste
button. This also works where no desktop folder dialog is available, such as Steam Deck Game Mode.

## Inside the saves folder

Everything lives under your profile directory (default `profile/` next to `spr-recomp.exe`, or `profile_dir` in `spr.ini`):

| Path | What it holds |
| --- | --- |
| `save/<uid>/` | The currently active save slot (`save.dat`). |
| `save-slots/` | Inactive save slots (`slot1/`, `slot2/`, ...) and `slots.ini`. |
| `save-backups-manual/` | Your manual backups and automatic `"Before restore"` / `"Before import"` safety backups. |
| `save-backup/` | The host's rolling automatic backups (3 most recent committed saves). |
| `save-pending.ini` | Present only while a switch, restore, or active-slot import is queued for the next start. |
| `account.uid` | A random 16-byte offline local profile ID generated on first launch. |

### What is `account.uid`?

`account.uid` is a random 16-byte number generated locally on first start to stand in for a console's local user profile. It
holds no personal information and is not connected to any Nintendo Account. Its 32-character hex value is used as the folder
name under `save/<uid>/`. Leave `account.uid` in place inside your profile folder; when sharing or importing saves, you only
need the save files (`save.dat`), not `account.uid`.

## Safety and recovery

- **Active save protection:** the Save Manager always flushes any in-flight background save commit before duplicating,
  backing up, or exporting the active save.
- **Interrupted swap recovery:** if power is lost or the process is killed mid-swap at startup, the next launch detects the
  staging directory (`.swap-in` / `.swap-out`) and automatically finishes or rolls back the active save before the game
  starts.

## Known limits

- Switching slots, restoring to the active slot, or replacing the active slot with an import takes effect on restart.
- The folder picker uses the system dialog on Windows, `zenity` or `kdialog` on Linux, and `osascript` on macOS. Where no
  dialog tool is installed, use the **Paste path** buttons instead.
- Inside the Save Manager sub-view, labels and messages are currently in English (the buttons on the Game tab are translated
  in English, Russian, and Korean).
