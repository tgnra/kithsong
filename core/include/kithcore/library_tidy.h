/* Keeping the library folder tidy on a desktop: what's in it that the library doesn't know.
 *
 * Unknown files are of two kinds. Music, audio files the importer can take, is offered to the
 * user for importing; nothing happens to it until they say yes, and then it's imported through
 * the normal pipeline (mc_import_start()), which moves files already in the library folder into
 * place rather than copying them. Everything else is moved into MC_OTHER_FILES_DIR at the top of
 * the library folder, keeping its path there, never overwriting anything (a name taken there
 * gets " (2)" and so on). Nothing is deleted. Android deletes instead and offers nothing: its
 * library is the app's private folder (see sync/orphans.h, which does the work).
 *
 * Three things look: the sweep after a complete sync session or import, and on a desktop a
 * tidy service (mc_tidy_start()) that sweeps once the app has started and again whenever the
 * folder has changed and then gone quiet. Dropping music into the library folder is a way of
 * importing it. */
#ifndef KITHCORE_LIBRARY_TIDY_H
#define KITHCORE_LIBRARY_TIDY_H

#include "kithcore/kithcore.h"

#ifdef __cplusplus
extern "C" {
#endif

/* At the top of the library folder. Not translated: every sweep, in any language, must pass
 * it over. Sweeps, the tidy service and imports of the library folder leave it alone. */
#define MC_OTHER_FILES_DIR "Other Files"

/* A release as the importer would group its files: by folder and album tag, a disc folder
 * ("CD1") with its album's, and discs side by side that look like one release counted once. */
typedef struct mc_music_release {
  char *folder; /* absolute: the album's folder */
  char *artist; /* a guess from the tags, for showing; may be NULL */
  char *album;  /* the album, or a single's title; may be NULL */
  int file_count;
} mc_music_release;

typedef struct mc_music_scan {
  mc_music_release *releases;
  int release_count;
  char **music; /* absolute paths of the audio files the importer can take, in name order */
  int music_count;
  char **others; /* absolute paths of every other file, in name order (mc_folder_scan() only) */
  int other_count;
} mc_music_scan;

void mc_music_scan_free(mc_music_scan *scan);

/* Called now and then with how many files have been looked at; non-zero cancels the scan. */
typedef int (*mc_scan_progress_fn)(void *user, int files_seen);

/* Looks through dir, a folder about to become a library folder (the first run), for what an
 * import would take and what would go to MC_OTHER_FILES_DIR: every file under it, hidden ones
 * too, except what the sweep would leave alone anyway (a library.db and what goes with it,
 * desktop.ini, .directory, a volume's own folders, MC_OTHER_FILES_DIR itself). Reads every
 * audio file's tags, so it's for a worker thread. progress may be NULL. MC_ERR_CANCELLED if
 * progress said so, MC_ERR_NOT_FOUND or MC_ERR_IO for a folder it couldn't read whole. Free
 * *out with mc_music_scan_free(). */
mc_status mc_folder_scan(const char *dir, mc_scan_progress_fn progress, void *user, mc_music_scan **out);

/* Moves each of paths (absolute, inside library_dir and outside MC_OTHER_FILES_DIR) into
 * MC_OTHER_FILES_DIR, at the same path relative to library_dir, never overwriting, and removes
 * the folders that leaves empty (never library_dir). *moved (may be NULL) counts those moved.
 * MC_OK if all were; else the last failure, the rest done. For the first run, before the
 * library has any rows; on a worker thread for many files. */
mc_status mc_other_files_move(const char *library_dir, const char *const *paths, int count, int *moved);

/* --- The tidy service (desktops) ---
 * A thread of its own that watches the library folder (inotify on Linux, ReadDirectoryChangesW
 * on Windows; where it can't, it only sweeps at the start) and sweeps it:
 *  - a few seconds after it starts, and after every change in the folder once nothing has
 *    changed for MC_TIDY_QUIET_MS and nobody in this process is working in the folder (an
 *    import, a sync session, an edit, a delete...);
 *  - acting only on unknown files that were there, the same size and modified time, at the
 *    sweep before, which was at least MC_TIDY_QUIET_MS earlier with no change seen since. A
 *    file still being written is left for a later sweep, which comes by itself.
 * Sweeps after sync sessions and imports keep their hour's grace (sync/orphans.h); what they
 * find goes to the same callback.
 *
 * on_music hears about music found that the library doesn't know, on the service's thread, at
 * most once until mc_tidy_answered(): found is valid during the call only. The frontend asks
 * the user ("Import N releases in the library folder?") and starts the import itself with
 * found->music. Declined, the same music isn't offered again by this service; more music
 * arriving, the app's next start, or the next sweep after a sync session or import offers it
 * all again. */
#define MC_TIDY_QUIET_MS 10000

typedef struct mc_tidy mc_tidy;
typedef void (*mc_tidy_music_fn)(void *user, const mc_music_scan *found);

/* library_dir must hold a library; config_dir is this device's config folder (sync's), for the
 * sweep's records. Starts the service, or MC_ERR_INVALID_ARG; one per library folder. */
mc_status mc_tidy_start(const char *library_dir, const char *config_dir, mc_tidy_music_fn on_music, void *user,
                        mc_tidy **out);

/* The user answered the last offer: imported is 0 for No. Any thread. */
void mc_tidy_answered(mc_tidy *tidy, int imported);

/* Stops the service and waits for its thread (a sweep in progress stops at its next file).
 * NULL does nothing. Not from on_music. */
void mc_tidy_stop(mc_tidy *tidy);

#ifdef __cplusplus
}
#endif

#endif
