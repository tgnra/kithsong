/* The file phase of a session (step 6 of "Session" in docs/sync-protocol.md): each side in
 * turn fetches the files its profile wants from the other, then reconciles its library
 * folder with its plan, runs the fast check and writes its sync_status. Also the transcode
 * cache that serves others, and mc_sync_verify(). Internal to core.
 *
 * Turns. The library exchange leaves the two devices in step, and one receives first
 * (session.h's receive_first: an archive facing a non-archive, else the initiator): it sends
 * HAVE_REQ, FILE_REQ and PREPARE_REQ while the other serves them, and ends its turn with
 * FILES_DONE. Between its HAVE_REQs and its first FILE_REQ, FILES_PLAN tells the other how
 * many files it will ask for, so both sides' progress has the turn's total. Then the roles
 * swap. Each device's own reconcile waits until after BYE, when the peer can no longer ask
 * for a file it would delete. */
#ifndef MC_SYNC_TRANSFER_H
#define MC_SYNC_TRANSFER_H

#include "sync/plan.h"
#include "sync/session.h"

/* What a check made of a file. file_failed.state, but for OK. */
typedef enum mc_file_check {
  MC_CHECK_OK,
  MC_CHECK_MISSING, /* not there */
  MC_CHECK_CHANGED, /* its size or time isn't the row's: maybe damage, maybe the user's own edit */
  MC_CHECK_CORRUPT  /* its size and time are the row's, but not its hash */
} mc_file_check;

/* The transcode cache, in the per-device config dir, and the size the LRU trim keeps it to. */
#define MC_TRANSCODE_CACHE_DIR "transcode-cache"
#define MC_TRANSCODE_CACHE_MAX ((int64_t)8 << 30)
/* What a fetch leaves free at least: the databases and covers need some too. */
#define MC_SYNC_FETCH_SLACK ((int64_t)64 << 20)

/* Before the library exchange: starts noting the files rows it deletes (their tracks were
 * deleted elsewhere), whose files mc_transfer_end() then removes. */
void mc_transfer_begin(mc_session *s);
/* After the library exchange: both turns. */
mc_status mc_transfer_run(mc_session *s);
/* After BYE (ok), or once the session failed: removes deleted tracks' files, and when this
 * side fetched files, reconciles, runs the fast check and writes sync_status. Always frees
 * what mc_transfer_begin() set up. */
void mc_transfer_end(mc_session *s, int ok);

/* Removes the files of deleted tracks that a session didn't get to, since the app stopped
 * during it or a file couldn't be removed then: before the next session's exchange and before
 * every sweep, which would take them for music to import. A file changed since stays. may_go
 * (may be NULL) is asked before each; 0 leaves the rest for later. The caller holds the folder
 * or watches it (library/folder_gate.h). Gives how many went. */
int mc_transfer_drop_left(mc_library *lib, const char *config_dir, int (*may_go)(void *user),
                          void *user);

/* Before a session's HELLO, with this device's other own rows: writes the sync_status the
 * last file phase left pending, so the group exchange carries it. */
void mc_transfer_write_status(mc_sync *sync, mc_sync_conn *c);

/* How sync moves a file to the trash: deleted tracks' originals, orphans, and
 * originals that mc_sync_remove_here() takes off this device. mc_trash(), unless a test
 * swaps it first. */
extern mc_status (*mc_transfer_trash)(const char *path);
/* Tests only: when set, called for each file received whole, before its hash is checked;
 * non-zero fails the check. NULL by default. */
extern int (*mc_transfer_test_corrupt)(const char *track);
/* Tests only: when set, a sender ignores FILE_REQ's max, as versions before it did, so the
 * receiver has to refuse a file too big for it at FILE_HDR. 0 by default. */
extern int mc_transfer_test_old_sender;
/* Tests only: when set, mc_transfer_end() leaves the library folder as it is, as an app that
 * stopped during the session would. 0 by default. */
extern int mc_transfer_test_stopped;

/* Whether some file of t's track here is in the format t wants, and not stale (made from an
 * older file of the track): the track isn't missing. *cache keeps the query for the next
 * call (NULL: none); finalize it once done. */
int mc_transfer_track_satisfied(mc_library *lib, sqlite3_stmt **cache, const mc_plan_track *t);

/* mc_sync_verify() through c, so that the API isn't held up meanwhile, for a thread of sync's
 * own. */
void mc_transfer_verify(mc_sync *sync, mc_sync_conn *c, mc_verify_mode mode);

/* Whether this device's weekly deep check is due, or has a run to finish. */
int mc_transfer_deep_due(mc_sync_db *sdb);
/* Goes on with the weekly deep check through c, on a thread of its own, until it's over or stop
 * (may be NULL) or budget_ms (0: none) says enough. Only what it finds wrong waits for the
 * sessions' file phase, so sessions go on meanwhile. *done: nothing is left to do. */
mc_status mc_transfer_deep_run(mc_sync *sync, mc_sync_conn *c, int64_t budget_ms,
                               int (*stop)(void *), void *user, int *done);

/* Whether uid may transcode for others now: its platform lets it (capabilities.can_transcode)
 * and it has MC_SYNC_TRANSCODE_MIN_FREE free, or doesn't say. */
int mc_transfer_may_transcode(mc_sync_db *sdb, const char *uid);

/* Copies the session's file counts into r. */
void mc_transfer_fill_result(const mc_session *s, mc_sync_result *r);

/* For removing files outside a session (here.c): rel's absolute path if sync may delete it
 * (inside the library folder, no links on the way), else NULL; and, after a file at rel
 * went, removing its album and artist folders if only a cover is left in them. */
char *mc_transfer_deletable_path(mc_library *lib, const char *rel);
void mc_transfer_prune_dirs(mc_library *lib, const char *rel);

#endif
