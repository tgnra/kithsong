/* Watching a folder and everything under it for changes made by anyone: inotify on Linux (a
 * watch on each folder, added as folders appear), ReadDirectoryChangesW on Windows. Elsewhere
 * (Android, macOS) there's none, and mc_dir_watch_start() says so. It only says that something
 * changed, not what: the caller looks for itself. For the tidy service (library/tidy.c). */
#ifndef MC_UTIL_DIR_WATCH_H
#define MC_UTIL_DIR_WATCH_H

#include <stdint.h>

typedef struct mc_dir_watch mc_dir_watch;

/* Whether a change at rel (its path under the root, '/' between names; may be a folder) doesn't
 * count. Called on the waiting thread. */
typedef int (*mc_dir_watch_ignore_fn)(void *user, const char *rel);

/* Starts watching root, or NULL if it can't here or at all. ignore may be NULL. A folder whose
 * change is ignored isn't watched inside either (Linux; Windows filters what it reports). */
mc_dir_watch *mc_dir_watch_start(const char *root, mc_dir_watch_ignore_fn ignore, void *user);

/* Waits up to ms for a change that counts, or mc_dir_watch_wake(). 1 for a change (any number
 * of them, all taken), 0 otherwise. Lost track of what changed (too many at once) is a change. */
int mc_dir_watch_wait(mc_dir_watch *w, uint32_t ms);

/* Ends a wait in progress, or the next one, early. Any thread. */
void mc_dir_watch_wake(mc_dir_watch *w);

/* NULL does nothing. Not during a wait. */
void mc_dir_watch_stop(mc_dir_watch *w);

#endif
