/* The orphan sweep: after a complete sync session or import, and on desktops whenever the tidy
 * service (kithcore/library_tidy.h) sees the library folder settle, every file in the library
 * folder that the library doesn't know is dealt with, of any type. On desktops music the
 * importer can take is left where it is and offered for importing; everything else is moved
 * into MC_OTHER_FILES_DIR at the top of the folder, keeping its path. On Android, whose library
 * is the app's private folder, it's all deleted outright. Internal to core. What counts as
 * known and when it refuses is at the top of orphans.c; see "Files" in docs/sync-protocol.md. */
#ifndef MC_SYNC_ORPHANS_H
#define MC_SYNC_ORPHANS_H

#include "kithcore/library_tidy.h"
#include "library/library_internal.h"

/* THE GUARD. A sweep refuses to move (or delete) anything when more than this many files it
 * would move stand for each known file found. Music it would offer doesn't count: offering
 * takes nothing away. An existing install may point at a folder of other things, where a sweep
 * would otherwise take nearly everything in it. Not something the user asked for: it was added
 * for safety, and this is the one place to change it. */
#define MC_ORPHANS_MAX_PER_KNOWN 1

/* Whether a sweep on an Android archive only reports. Desktops treat an archive like any other
 * device, as moving into MC_OTHER_FILES_DIR loses nothing; Android deletes, so its archive
 * keeps only reporting, as it did before. */
#define MC_ORPHANS_ARCHIVE_ONLY_REPORTS 1

/* Younger files are left for a later sweep, after a sync session or import. Age is the newest
 * of modified and created, so a file copied in with an old modified time still counts as new.
 * The tidy service settles files by watching them instead (mc_orphans_args.settled). */
#define MC_ORPHANS_GRACE_MS ((int64_t)60 * 60 * 1000)

/* In the config folder: every file moved (or on Android deleted), and what the latest sweep
 * found (see orphans.c). The log's name depends on the platform: orphans_log_name(). */
#define MC_ORPHANS_LOG_MOVED "orphans-moved.log"
#define MC_ORPHANS_LOG_REMOVED "orphans-removed.log"
#define MC_ORPHANS_FOUND "orphans-found.txt"

typedef struct mc_orphans_args {
  mc_library *lib;
  const char *config_dir; /* this device's: never swept should it be inside the library */
  int report_only;        /* an Android archive: count and log them, remove nothing */
  int own_holds;          /* mc_folder_hold()s the caller has on the library folder */
  int (*stopping)(void *user); /* may be NULL; non-zero stops the sweep where it is */
  void *user;
  /* NULL: the grace period above. Else whether an unknown file, by its key (mc_path_key() of
   * its path in the library), size and modified time, has settled enough to be dealt with;
   * called once for each unknown file, in place of its age. Gets user. */
  int (*settled)(void *user, const char *key, int64_t size, int64_t mtime_ms);
  /* Set: the music found is the caller's, in mc_orphans_result.found. Else it goes to the tidy
   * service on the folder, if there is one (mc_tidy_note_sweep()). */
  int keep_music;
} mc_orphans_args;

typedef struct mc_orphans_result {
  int known;   /* files found that a files row names */
  int orphans; /* files found that nothing explains, old or settled enough to deal with */
  int music;   /* of those, music to offer and covers in its folders: left where they are */
  int removed; /* of the rest, moved to MC_OTHER_FILES_DIR (deleted on Android) */
  int failed;  /* of the rest, couldn't be; they stay until the next sweep */
  int young;   /* left for now for being too new, or not settled */
  /* The music, with keep_music; NULL for none. The caller frees it, mc_music_scan_free(). */
  mc_music_scan *found;
} mc_orphans_result;

/* Runs a sweep on this thread, which mustn't be a UI thread: it walks the whole folder. MC_OK
 * if it ran to the end, whatever failed on single files. Any other status means it moved
 * nothing, or stopped part-way as someone came, and the reason is logged: MC_ERR_LOCKED while
 * anyone else is working in the folder, MC_ERR_IN_USE if stopping said so, MC_ERR_NOT_FOUND
 * or MC_ERR_IO for a folder it couldn't walk whole, MC_ERR_DB for a library it couldn't read,
 * and MC_ERR_INVALID_ARG for the guards; after the guards the music is still found and
 * offered. */
mc_status mc_orphans_sweep(const mc_orphans_args *args, mc_orphans_result *out);

/* After an import finished, on its thread: restores tracks the user took back out of the
 * trash, works out what sync.db says of this device, and sweeps. Skips the sweep, logged, if
 * sync isn't running on this library, or the device's profile isn't chosen yet (a device
 * deletes nothing until it is), or any of sources (the import's paths) overlaps the
 * library folder: what the import left there isn't for a sweep to judge. */
void mc_orphans_after_import(mc_library *lib, const char *const *sources, int source_count,
                             int own_holds, int (*stopping)(void *user), void *user);

/* What sync.db in config_dir says of sweeping this device's library folder: 1 to go ahead, 0
 * not to (its profile isn't chosen yet, or sync.db can't be read). *archive (may be NULL) is
 * set if it's an archive. No sync.db, or no group, is 1. */
int mc_orphans_may_sweep(const char *config_dir, int *archive);

/* Whether a file or folder at key (mc_path_key() of its path in the library folder) is one
 * the sweep leaves alone by its name: the library's database, a set-aside library, desktop.ini,
 * .directory, ".kithsong-*", and at the top a volume's folders, the merge's and
 * MC_OTHER_FILES_DIR. For mc_folder_scan() too. */
int mc_orphans_passed_over(const char *key, int is_dir);

/* Moves the file at abs (inside library_dir) into MC_OTHER_FILES_DIR at rel, its path in the
 * library, never overwriting: a name taken there gets " (2)", " (3)" and so on. Its new path,
 * malloc'd, or NULL if it couldn't. */
char *mc_orphans_move_aside(const char *library_dir, const char *abs, const char *rel);

/* Tests only. Whether a removal is for good: 1 on Android, 0 elsewhere, set so a test can take
 * Android's way. mtime_only ages files by their modified time alone, since a test can't make
 * a file's creation time old on every platform. move is how a file goes to MC_OTHER_FILES_DIR,
 * mc_rename() but for a test. */
extern int mc_orphans_permanent;
extern int mc_orphans_test_mtime_only;
extern mc_status (*mc_orphans_move)(const char *src, const char *dst);

#endif
