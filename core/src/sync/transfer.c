/* The file phase: fetching what the profile wants, serving the peer, reconciling the library
 * folder, verification and sync_status. See transfer.h and "Files", "Lossy copies" and
 * "Verification" in docs/sync-protocol.md.
 *
 * Receiving. A wanted track (plan.c) is missing when no files row holds it in the wanted
 * format. The receiver asks what the peer has (HAVE_REQ), then fetches each missing track it
 * can, up to FETCH_AHEAD requests out, answered in order. Each file is hashed into
 * <dest>.part on a writer thread (filepipe.h) and renamed into place only if the hash matches
 * FILE_HDR's; a mismatch is retried once, a second one counts as corrupt for the session.
 *
 * Serving. Originals go as they are. Opus comes from the transcode cache, from a transcode
 * received at that bitrate, or is encoded on the shared encode pool (encode.h); a lossy
 * original no bigger than the Opus goes instead. PREPARE_REQ (encode-ahead) queues the
 * encodes the receiver is about to ask for. FILE_HDR's hash is the recorded one while the
 * file is unchanged, else computed and kept (keep_sha); originals with no hash are hashed
 * ahead in request order (hashahead.h).
 *
 * Encoding is only ever from the track's original, whatever its format, never from a
 * transcode (that would encode twice): every pool job goes through encode_original(). A
 * received transcode is sent only at its own bitrate.
 *
 * Files rows. A received original has source_peer_uid but no source_file_uid, so it is still
 * an original; a transcode has both. Originals imported here have neither: verification never
 * deletes them, and reconcile keeps them until an archive peer holds a verified copy.
 *
 * Replaced files. An import that swaps a track's original bumps tracks.file_rev; a received
 * copy or transcode with another files.file_rev is stale (STALE_SQL): it satisfies nothing,
 * is offered to no one, and goes once a current copy is here. An original imported here is
 * never stale, except that an archive fetches the new file anyway (replaced_here()) and trashes
 * its own.
 *
 * Failed checks. An original imported here (on an archive, any original) that is missing or
 * corrupt keeps its row, noted in file_failed: it satisfies nothing and is offered to no one,
 * and the row goes once a good copy is here (replace_failed()). An archive with nothing left of
 * a track takes a member's lossy copy (want.copy_kbps) rather than lose it. */
#include "sync/transfer.h"
#include "sync/version.h"
#include "util/audio_format.h"
#include "util/log.h"

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <mbedtls/sha256.h>
#include <yyjson.h>

#include "kithcore/delete.h"
#include "kithcore/transcode.h"
#include "library/delete_internal.h"
#include "library/library_internal.h"
#include "sync/archive.h"
#include "sync/filepipe.h"
#include "sync/hashahead.h"
#include "sync/issues.h"
#include "sync/orphans.h"
#include "sync/plan.h"
#include "sync/problems.h"
#include "tagger/coverart.h"
#include "tagger/organize.h"
#include "util/hex.h"
#include "util/platform.h"

/* Tracks per HAVE_REQ and PREPARE_REQ, so each message and its answer fit in a frame. */
#define HAVE_CHUNK 400
#define HAVE_MAX 600
#define PREPARE_CHUNK 1000
/* How long a receiver waits for each FILE_HDR: the sender may be encoding the file. */
#define FETCH_WAIT_MS (10 * 60 * 1000)
/* Requests (FILE_REQ, COVER_REQ) a receiver keeps outstanding, so the sender goes from one
 * file to the next without waiting a round trip. */
#define FETCH_AHEAD 3
/* Originals a sender hashes beyond the one it is sending: what the receiver has asked for
 * meanwhile, and the next. */
#define HASH_AHEAD (FETCH_AHEAD + 1)
/* How many of its encode-ahead tracks a sender looks through for the one asked for. */
#define AHEAD_LOOK 64
#define MAX_FILE_BYTES ((int64_t)4 << 30)
/* The largest cover COVER_HDR may announce; a cover is held in memory whole. */
#define MAX_COVER_BYTES ((int64_t)32 << 20)
/* A device needs this much free space to transcode for others. */
#define MIN_TRANSCODE_FREE MC_SYNC_TRANSCODE_MIN_FREE
/* How much a plan's estimates are trusted, as bytes of files that came out just as estimated. */
#define SIZES_PRIOR ((int64_t)16 << 20)
#define SHA_STRLEN 65
/* For a files row f of track t: whether f was made from an older file of the track. */
#define STALE_SQL \
  "((f.source_file_uid IS NOT NULL OR f.source_peer_uid IS NOT NULL)" \
  " AND f.file_rev IS NOT t.file_rev)"
/* An original imported here that the track's current file has replaced, among files f of track
 * t, with no copy of the current one here yet. */
#define REPLACED_HERE_SQL \
  "SELECT DISTINCT f.track_uid FROM files f JOIN tracks t ON t.uid = f.track_uid" \
  " WHERE f.source_file_uid IS NULL AND f.source_peer_uid IS NULL" \
  " AND f.file_rev IS NOT t.file_rev AND NOT EXISTS (SELECT 1 FROM files g" \
  "  WHERE g.track_uid = f.track_uid AND g.source_file_uid IS NULL AND g.file_rev IS t.file_rev)" \
  " ORDER BY f.track_uid"

/* For a files row f: whether its file is there and whole, as far as the checks know. A file
 * that only changed may be the user's own edit, so it still counts. */
#define INTACT_SQL \
  "NOT EXISTS (SELECT 1 FROM file_failed x WHERE x.file_uid = f.uid AND x.state <> 2)"
/* How often a deep check notes how far it got, and the longest it rests between files. */
#define DEEP_SAVE_MS 30000
#define DEEP_REST_MAX_MS 500

typedef struct mc_transfer {
  int receiving; /* holds sync->files_busy */
  int fetched;   /* this side ran its turn with a plan it can reconcile against */
  mc_plan *plan;
  /* Tracks whose originals imported here an archive peer holds verified copies of. */
  char (*archived)[MC_UID_STRLEN];
  int narchived, archived_cap;
  mc_hash_ahead *hashes; /* serving: originals' hashes, from the first HAVE_REQ on */
  int batched; /* this turn fetched what fits, with more to come once that's replaced files */
  int too_big; /* this turn found tracks too big for this build: the plan is out of date */
} mc_transfer;

/* --- Small helpers --- */

static int is_uid(const char *s) {
  return s && strlen(s) == MC_UID_STRLEN - 1;
}

static int is_sha(const char *s) {
  if (!s || strlen(s) != SHA_STRLEN - 1) return 0;
  for (; *s; s++)
    if (!((*s >= '0' && *s <= '9') || (*s >= 'a' && *s <= 'f'))) return 0;
  return 1;
}

static int valid_bitrate(int kbps) {
  for (int i = 0; i < MC_OPUS_BITRATE_COUNT; i++)
    if (mc_opus_bitrates[i] == kbps) return 1;
  return 0;
}

static char *join(const char *a, char sep, const char *b) {
  size_t la = strlen(a), lb = strlen(b);
  char *out = malloc(la + lb + 2);
  if (!out) return NULL;
  memcpy(out, a, la);
  size_t n = la;
  if (sep) out[n++] = sep;
  memcpy(out + n, b, lb + 1);
  return out;
}

mc_status (*mc_transfer_trash)(const char *path) = mc_trash;

static char *cache_dir(mc_sync *sync) {
  return join(sync->config_dir, MC_PATH_SEP, MC_TRANSCODE_CACHE_DIR);
}

/* <cache>/<file_uid>/opus-<kbps>.opus */
static char *cache_path(mc_sync *sync, const char *file_uid, int kbps) {
  char *dir = cache_dir(sync);
  char name[MC_UID_STRLEN + 32];
  snprintf(name, sizeof name, "%s%copus-%d.opus", file_uid, MC_PATH_SEP, kbps);
  char *path = dir ? join(dir, MC_PATH_SEP, name) : NULL;
  free(dir);
  return path;
}

/* The lowercase extension of path, or "" if it has none (at most 15 bytes). */
static void extension(const char *path, char out[16]) {
  out[0] = '\0';
  const char *dot = strrchr(path, '.');
  const char *slash = strrchr(path, '/'), *sep = strrchr(path, MC_PATH_SEP);
  if (sep > slash) slash = sep;
  if (!dot || (slash && dot < slash) || strlen(dot + 1) >= 16) return;
  size_t i = 0;
  for (const char *p = dot + 1; *p; p++) out[i++] = (char)tolower((unsigned char)*p);
  out[i] = '\0';
}

/* Whether the peer takes an original of this format: versions up to 1.0.7 refuse those they
 * don't know, after receiving them. */
static int peer_takes(const mc_session *s, const char *format) {
  return (s->features & MC_FEAT_BIT(MC_FEAT_FORMATS)) || mc_audio_format_basic(format);
}

/* stop, which may be NULL, is asked between reads: MC_ERR_CANCELLED if it said yes. */
static mc_status hash_file_until(const char *path, char out[SHA_STRLEN], int (*stop)(void *),
                                 void *user) {
  FILE *f = mc_fopen(path, "rb");
  if (!f) return MC_ERR_IO;
  unsigned char *buf = malloc(1 << 16);
  mbedtls_sha256_context ctx;
  mbedtls_sha256_init(&ctx);
  mc_status st = buf && mbedtls_sha256_starts(&ctx, 0) == 0 ? MC_OK : MC_ERR_NOMEM;
  size_t n;
  while (st == MC_OK && (n = fread(buf, 1, 1 << 16, f)) > 0) {
    if (mbedtls_sha256_update(&ctx, buf, n) != 0) st = MC_ERR_IO;
    if (st == MC_OK && stop && stop(user)) st = MC_ERR_CANCELLED;
  }
  if (st == MC_OK && ferror(f)) st = MC_ERR_IO;
  unsigned char digest[32];
  if (st == MC_OK && mbedtls_sha256_finish(&ctx, digest) != 0) st = MC_ERR_IO;
  if (st == MC_OK) mc_hex(digest, 32, out);
  mbedtls_sha256_free(&ctx);
  free(buf);
  fclose(f);
  return st;
}

static mc_status hash_file(const char *path, char out[SHA_STRLEN]) {
  return hash_file_until(path, out, NULL, NULL);
}

static uint64_t fnv(uint64_t h, const char *s) {
  for (; *s; s++) h = (h ^ (unsigned char)*s) * 1099511628211u;
  return h;
}

/* --- Messages --- */

static mc_status send_doc(mc_channel *ch, uint8_t type, yyjson_mut_doc *doc) {
  size_t len = 0;
  char *json = doc ? yyjson_mut_write(doc, 0, &len) : NULL;
  yyjson_mut_doc_free(doc);
  if (!json) return MC_ERR_NOMEM;
  mc_status st = len <= MC_CHANNEL_MAX_PAYLOAD ? mc_channel_send(ch, type, json, len)
                                               : MC_ERR_INVALID_ARG;
  free(json);
  return st;
}

static yyjson_mut_doc *new_doc(yyjson_mut_val **root) {
  yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
  if (!doc) return NULL;
  *root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, *root);
  return doc;
}

static yyjson_doc *parse(const unsigned char *payload, size_t len) {
  yyjson_doc *doc = yyjson_read((const char *)payload, len, 0);
  if (doc && !yyjson_is_obj(yyjson_doc_get_root(doc))) {
    yyjson_doc_free(doc);
    return NULL;
  }
  return doc;
}

static const char *obj_str(yyjson_doc *doc, const char *key) {
  return yyjson_get_str(yyjson_obj_get(yyjson_doc_get_root(doc), key));
}

static int64_t obj_int(yyjson_doc *doc, const char *key) {
  yyjson_val *v = yyjson_obj_get(yyjson_doc_get_root(doc), key);
  return yyjson_is_int(v) ? yyjson_get_sint(v) : -1;
}

static mc_status send_file_err(mc_channel *ch, const char *track, const char *reason) {
  yyjson_mut_val *root;
  yyjson_mut_doc *doc = new_doc(&root);
  if (!doc) return MC_ERR_NOMEM;
  yyjson_mut_obj_add_strcpy(doc, root, "track", track ? track : "");
  yyjson_mut_obj_add_str(doc, root, "reason", reason);
  return send_doc(ch, MC_MSG_FILE_ERR, doc);
}

/* FILE_ERR for a file of size bytes, at or past the max its FILE_REQ said the receiver holds. */
static mc_status send_too_big(mc_channel *ch, const char *track, int64_t size) {
  yyjson_mut_val *root;
  yyjson_mut_doc *doc = new_doc(&root);
  if (!doc) return MC_ERR_NOMEM;
  yyjson_mut_obj_add_strcpy(doc, root, "track", track ? track : "");
  yyjson_mut_obj_add_str(doc, root, "reason", "too_big");
  yyjson_mut_obj_add_int(doc, root, "size", size);
  return send_doc(ch, MC_MSG_FILE_ERR, doc);
}

/* A file of a turn has been answered: est is what the plan took it for, and moved what it
 * really took, 0 if it never came. A peer too old to say gives no est, and is left out. */
static void sizes_note(mc_turn_sizes *z, int64_t est, int64_t moved) {
  if (est <= 0) return;
  z->est_answered += est;
  if (moved > 0) {
    z->est_moved += est;
    z->moved += moved;
  }
}

/* What a turn of est bytes has left, moved so far. Estimates of tracks to be encoded are off
 * by much the same across a library, so what's left is scaled by how files so far came out,
 * with a prior of no error (SIZES_PRIOR) so the first small file doesn't swing it. */
static int64_t turn_left(const mc_turn_sizes *z, int64_t est, int64_t moved) {
  double scale = (double)(z->moved + SIZES_PRIOR) / (double)(z->est_moved + SIZES_PRIOR);
  int64_t left = (int64_t)((double)(est - z->est_answered) * scale) - (moved - z->moved);
  return left > 0 ? left : 0;
}

/* Bytes still to move in the turns known so far; 0 if that isn't known, as for a peer too
 * old to say what it will fetch. */
static int64_t bytes_left(const mc_session *s) {
  return turn_left(&s->fetched_sizes, s->files_bytes, s->bytes_received) +
         turn_left(&s->sent_sizes, s->sends_bytes, s->bytes_sent);
}

static void progress(mc_session *s) {
  int64_t speed = s->pace.speed;
  int eta = s->pace.eta;
  s->progress_ms = mc_mono_ms();
  int64_t moved = s->bytes_received + s->bytes_sent, left = bytes_left(s);
  mc_sync_pace_update(&s->pace, s->progress_ms, moved, left);
  if (s->pace.speed != speed || s->pace.eta != eta)
    mc_sync_trace("pace %.8s: %lld B/s, eta %d s, %lld moved, %lld left", s->peer_uid,
                  (long long)s->pace.speed, s->pace.eta, (long long)moved, (long long)left);
  mc_sync_progress p = {.device_uid = s->peer_uid, .phase = MC_SYNC_PHASE_FILES,
                        .rows_sent = s->rows_sent, .rows_received = s->rows_received,
                        .files_done = s->files_done, .files_total = s->files_total,
                        .bytes_received = s->bytes_received, .bytes_sent = s->bytes_sent,
                        .files_bytes = s->files_bytes, .sends_done = s->sends_done,
                        .sends_total = s->sends_total, .sends_bytes = s->sends_bytes,
                        .speed = s->pace.speed, .eta_seconds = s->pace.eta, .user = s->asked,
                        .connected = 1};
  mc_sync_emit_progress(s->sync, &p);
}

/* Progress in the middle of something long: while a file's bytes come or go, and while
 * waiting for the peer or an encode, so that what's shown keeps up with a stall too. */
static void progress_due(mc_session *s) {
  if (mc_mono_ms() - s->progress_ms >= MC_CHANNEL_IDLE_MS) progress(s);
}

static void idle_progress(void *user) {
  progress_due(user);
}

/* --- Exclusion --- */

/* One device fetches, reconciles or verifies at a time, so two sessions never write the
 * same file or delete what the other just fetched. */
static int files_try(mc_sync *sync) {
  mc_mutex_lock(&sync->lock);
  int got = !sync->files_busy;
  if (got) sync->files_busy = 1;
  mc_mutex_unlock(&sync->lock);
  return got;
}

static void files_wait(mc_sync *sync) {
  mc_mutex_lock(&sync->lock);
  while (sync->files_busy) mc_cond_wait_ms(&sync->cond, &sync->lock, 200);
  sync->files_busy = 1;
  mc_mutex_unlock(&sync->lock);
}

static void files_release(mc_sync *sync) {
  mc_mutex_lock(&sync->lock);
  sync->files_busy = 0;
  mc_cond_broadcast(&sync->cond);
  mc_mutex_unlock(&sync->lock);
}

/* --- Devices --- */

/* Whether uid may transcode for others now (capabilities.can_transcode, as its platform reports
 * it; on_power doesn't matter), and its cpu_score. */
static int transcodes_for_others(mc_sync_db *sdb, const char *uid, int64_t *score) {
  sqlite3_stmt *stmt;
  int ok = 0;
  *score = 0;
  if (sqlite3_prepare_v2(mc_sync_db_handle(sdb),
                         "SELECT c.cpu_score, c.free_bytes, c.on_power, c.can_transcode"
                         " FROM devices d JOIN capabilities c ON c.device_uid = d.uid"
                         " WHERE d.uid = ?1 AND d.removed = 0",
                         -1, &stmt, NULL) != SQLITE_OK)
    return 0;
  sqlite3_bind_text(stmt, 1, uid, -1, SQLITE_STATIC);
  if (sqlite3_step(stmt) == SQLITE_ROW) {
    int known_free = sqlite3_column_type(stmt, 1) != SQLITE_NULL;
    ok = sqlite3_column_int(stmt, 3) &&
         (!known_free || sqlite3_column_int64(stmt, 1) >= MIN_TRANSCODE_FREE);
    *score = sqlite3_column_int64(stmt, 0);
    if (*score < 1) *score = 1;
  }
  sqlite3_finalize(stmt);
  return ok;
}

int mc_transfer_may_transcode(mc_sync_db *sdb, const char *uid) {
  int64_t score;
  return transcodes_for_others(sdb, uid, &score);
}

/* This device, as the sender: what its platform says now, which its row may not show yet. */
static int self_transcodes(mc_session *s) {
  int may;
  mc_sync_power(s->sync, NULL, &may);
  int64_t score;
  return may && transcodes_for_others(s->conn->sdb, mc_sync_db_device_uid(s->conn->sdb), &score);
}

/* The turn uses the encode pool from now on, as mc_sync_transcoding() shows. */
static void note_copying(mc_session *s) {
  if (s->copying) return;
  s->copying = 1;
  mc_sync_copying(s->sync, 1);
}

/* Whether uid's profile has it hold every original: an archive, or all, original, no
 * budget. */
static int is_archive(mc_sync_db *sdb, const char *uid) {
  return mc_archive_is(mc_sync_db_handle(sdb), uid) > 0; /* a void demotion included */
}

static int holds_originals(mc_sync_db *sdb, const char *uid) {
  if (is_archive(sdb, uid)) return 1;
  sqlite3_stmt *stmt;
  int yes = 0;
  if (sqlite3_prepare_v2(mc_sync_db_handle(sdb),
                         "SELECT 1 FROM profiles WHERE device_uid = ?1 AND"
                         " mode = 'all' AND format = 'original' AND budget_enabled = 0",
                         -1, &stmt, NULL) != SQLITE_OK)
    return 0;
  sqlite3_bind_text(stmt, 1, uid, -1, SQLITE_STATIC);
  yes = sqlite3_step(stmt) == SQLITE_ROW;
  sqlite3_finalize(stmt);
  return yes;
}

/* A member that could transcode for the receiver, with its weight. */
typedef struct transcoder {
  char uid[MC_UID_STRLEN];
  int64_t score;
} transcoder;

/* The online members that may transcode and hold every original, the session's peer
 * first. 0 (and *out NULL) if the peer itself may not transcode. */
static int list_transcoders(mc_session *s, transcoder **out) {
  *out = NULL;
  mc_sync_db *sdb = s->conn->sdb;
  int64_t score;
  if (!transcodes_for_others(sdb, s->peer_uid, &score)) return 0;
  transcoder *list = malloc(sizeof *list);
  if (!list) return 0;
  memcpy(list[0].uid, s->peer_uid, MC_UID_STRLEN);
  list[0].score = score;
  int n = 1;
  sqlite3_stmt *stmt;
  if (sqlite3_prepare_v2(mc_sync_db_handle(sdb),
                         "SELECT uid FROM devices WHERE removed = 0 AND uid <> ?1 AND uid <> ?2",
                         -1, &stmt, NULL) == SQLITE_OK) {
    sqlite3_bind_text(stmt, 1, mc_sync_db_device_uid(sdb), -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, s->peer_uid, -1, SQLITE_STATIC);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
      const char *uid = (const char *)sqlite3_column_text(stmt, 0);
      if (!is_uid(uid) || !mc_sync_peer_online(s->sync, uid) ||
          !transcodes_for_others(sdb, uid, &score) || !holds_originals(sdb, uid))
        continue;
      transcoder *more = realloc(list, (size_t)(n + 1) * sizeof *more);
      if (!more) break;
      list = more;
      memcpy(list[n].uid, uid, MC_UID_STRLEN);
      list[n].score = score;
      n++;
    }
    sqlite3_finalize(stmt);
  }
  *out = list;
  return n;
}

/* Transcodes are split across the candidates in proportion to their cpu_score: each track
 * goes to one of them by a hash of its uid, the same on every attempt. The index of the one
 * it goes to; -1 for none. */
static int assignee(const transcoder *tc, int n, const char *track_uid) {
  if (n <= 1) return n == 1 ? 0 : -1;
  uint64_t total = 0;
  for (int i = 0; i < n; i++) total += (uint64_t)tc[i].score;
  uint64_t at = fnv(14695981039346656037u, track_uid) % total;
  for (int i = 0; i < n; i++) {
    if (at < (uint64_t)tc[i].score) return i;
    at -= (uint64_t)tc[i].score;
  }
  return -1;
}

static int assigned_to_peer(const transcoder *tc, int n, const char *track_uid) {
  return assignee(tc, n, track_uid) == 0;
}

/* --- Files here --- */

/* A file this device can send. */
typedef struct held {
  char file_uid[MC_UID_STRLEN]; /* the original's uid: its own, or a transcode's source */
  char *path;                   /* absolute */
  char format[16];
  int bitrate;
  int64_t size, mtime;
  char sha[SHA_STRLEN]; /* "" if not recorded */
  int duration_ms;
  char source_sha[SHA_STRLEN]; /* an original's files.source_sha256, or "" */
  /* Where send_file() keeps a hash it had to compute: nowhere, the files row (an original's,
   * whose uid is file_uid), or a cached transcode's sidecar. */
  enum { KEEP_NONE, KEEP_ROW, KEEP_SIDECAR } keep;
  int transcode; /* a transcode received from a peer (find_transcode): never encoded */
} held;

static void held_free(held *h) {
  free(h->path);
  h->path = NULL;
}

/* Fills h from a row of uid, path, format, bitrate, size, mtime, sha256, duration, and
 * optionally source_sha256. 1 if the file is there. */
static int held_from_row(mc_library *lib, sqlite3_stmt *stmt, held *h) {
  memset(h, 0, sizeof *h);
  const char *uid = (const char *)sqlite3_column_text(stmt, 0);
  const char *path = (const char *)sqlite3_column_text(stmt, 1);
  const char *format = (const char *)sqlite3_column_text(stmt, 2);
  const char *sha = (const char *)sqlite3_column_text(stmt, 6);
  if (!is_uid(uid) || !path) return 0;
  memcpy(h->file_uid, uid, MC_UID_STRLEN);
  snprintf(h->format, sizeof h->format, "%s", format ? format : "");
  h->bitrate = sqlite3_column_int(stmt, 3);
  h->size = sqlite3_column_int64(stmt, 4);
  h->mtime = sqlite3_column_int64(stmt, 5);
  if (is_sha(sha)) memcpy(h->sha, sha, SHA_STRLEN);
  h->duration_ms = sqlite3_column_int(stmt, 7);
  const char *source_sha = sqlite3_column_count(stmt) > 8
                             ? (const char *)sqlite3_column_text(stmt, 8) : NULL;
  if (is_sha(source_sha)) memcpy(h->source_sha, source_sha, SHA_STRLEN);
  h->path = mc_library_abspath(lib, path);
  if (h->path && mc_file_exists(h->path)) return 1;
  held_free(h);
  return 0;
}

/* This device's original of track (imported ones first), if the file is there and is the
 * track's current file (file_rev). */
static int find_original(mc_library *lib, const char *track, held *h) {
  sqlite3_stmt *stmt;
  int found = 0;
  if (sqlite3_prepare_v2(mc_library_db(lib),
                         "SELECT f.uid, f.path, f.format, f.bitrate_kbps, f.size_bytes, f.mtime_ms,"
                         " f.sha256, t.duration_ms, f.source_sha256"
                         " FROM files f JOIN tracks t ON t.uid = f.track_uid"
                         " WHERE f.track_uid = ?1 AND f.source_file_uid IS NULL"
                         " AND f.file_rev IS t.file_rev AND " INTACT_SQL
                         " ORDER BY f.source_peer_uid IS NOT NULL, f.uid",
                         -1, &stmt, NULL) != SQLITE_OK)
    return 0;
  sqlite3_bind_text(stmt, 1, track, -1, SQLITE_STATIC);
  while (!found && sqlite3_step(stmt) == SQLITE_ROW) found = held_from_row(lib, stmt, h);
  sqlite3_finalize(stmt);
  if (found) h->keep = KEEP_ROW;
  return found;
}

/* A transcode of track at kbps this device received, if the file is there. */
static int find_transcode(mc_library *lib, const char *track, int kbps, held *h) {
  sqlite3_stmt *stmt;
  int found = 0;
  if (sqlite3_prepare_v2(mc_library_db(lib),
                         "SELECT f.source_file_uid, f.path, f.format, f.bitrate_kbps, f.size_bytes,"
                         " f.mtime_ms, f.sha256, t.duration_ms"
                         " FROM files f JOIN tracks t ON t.uid = f.track_uid"
                         " WHERE f.track_uid = ?1 AND f.source_file_uid IS NOT NULL"
                         " AND f.bitrate_kbps = ?2 AND NOT " STALE_SQL,
                         -1, &stmt, NULL) != SQLITE_OK)
    return 0;
  sqlite3_bind_text(stmt, 1, track, -1, SQLITE_STATIC);
  sqlite3_bind_int(stmt, 2, kbps);
  while (!found && sqlite3_step(stmt) == SQLITE_ROW) found = held_from_row(lib, stmt, h);
  sqlite3_finalize(stmt);
  if (found) h->transcode = 1;
  return found;
}

/* The one way to the encode pool: Opus at kbps from orig (from find_original()) into the
 * transcode cache. With MC_ENCODE_NOW it waits and *out is the cached file (hold the pool
 * around it and the sending); owner is then the session, which keeps reporting progress.
 * Otherwise the job is queued at prio for owner and out is unused. device: the member it's
 * for (mc_sync_transcoding_for()). Anything but an original is refused (see the top of this
 * file). */
static mc_status encode_original(mc_sync *sync, const held *orig, int kbps, mc_encode_prio prio,
                                 const void *owner, const char *device, char **out) {
  if (out) *out = NULL;
  if (orig->transcode) return MC_ERR_INVALID_ARG;
  if (prio == MC_ENCODE_NOW)
    return out ? mc_encode_pool_encode_for(sync->enc, orig->file_uid, orig->path, kbps, idle_progress,
                                           (void *)owner, device, out)
               : MC_ERR_INVALID_ARG;
  mc_transcode_opts opts;
  memset(&opts, 0, sizeof opts);
  opts.format = MC_FORMAT_OPUS;
  opts.bitrate_kbps = kbps;
  return mc_encode_pool_queue_for(sync->enc, orig->file_uid, orig->path, &opts, prio, owner, device);
}

/* Whether some file of track here is in the format t wants, and not stale. The statement is
 * kept in *cache (NULL: just this once) and finalized by the caller: this runs for every
 * planned track, and re-preparing dominated with a large library. */
static int track_satisfied(mc_library *lib, sqlite3_stmt **cache, const mc_plan_track *t) {
  sqlite3_stmt *stmt = cache ? *cache : NULL;
  int yes = 0;
  if (!stmt && sqlite3_prepare_v2(mc_library_db(lib),
                                  "SELECT f.format, f.bitrate_kbps, f.size_bytes,"
                                  " f.source_file_uid, f.source_peer_uid FROM files f"
                                  " JOIN tracks t ON t.uid = f.track_uid"
                                  " WHERE f.track_uid = ?1 AND NOT " STALE_SQL
                                  " AND " INTACT_SQL,
                                  -1, &stmt, NULL) != SQLITE_OK)
    return 0;
  sqlite3_bind_text(stmt, 1, t->track_uid, -1, SQLITE_STATIC);
  while (!yes && sqlite3_step(stmt) == SQLITE_ROW) {
    mc_file_kind kind = mc_plan_file_kind((const char *)sqlite3_column_text(stmt, 3),
                                          (const char *)sqlite3_column_text(stmt, 4));
    yes = mc_plan_file_satisfies(t, kind, (const char *)sqlite3_column_text(stmt, 0),
                                 sqlite3_column_int(stmt, 1), sqlite3_column_int64(stmt, 2));
  }
  if (cache) {
    sqlite3_reset(stmt);
    sqlite3_clear_bindings(stmt);
    *cache = stmt;
  } else {
    sqlite3_finalize(stmt);
  }
  return yes;
}

int mc_transfer_track_satisfied(mc_library *lib, sqlite3_stmt **cache, const mc_plan_track *t) {
  return track_satisfied(lib, cache, t);
}

/* The tracks on an archive whose own original another device's better file replaced, sorted,
 * malloc'd: wanted although that original satisfies them. */
static char (*replaced_here(mc_library *lib, int *count))[MC_UID_STRLEN] {
  *count = 0;
  char (*v)[MC_UID_STRLEN] = NULL;
  sqlite3_stmt *stmt;
  if (sqlite3_prepare_v2(mc_library_db(lib), REPLACED_HERE_SQL, -1, &stmt, NULL) != SQLITE_OK)
    return NULL;
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    const char *uid = (const char *)sqlite3_column_text(stmt, 0);
    if (!is_uid(uid)) continue;
    char (*more)[MC_UID_STRLEN] = realloc(v, (size_t)(*count + 1) * sizeof *more);
    if (!more) break;
    v = more;
    memcpy(v[(*count)++], uid, MC_UID_STRLEN);
  }
  sqlite3_finalize(stmt);
  return v;
}

/* --- Paths --- */

static int path_known(mc_library *lib, const char *rel) {
  sqlite3_stmt *stmt;
  int yes = 0;
#ifdef _WIN32
  const char *sql = "SELECT 1 FROM files WHERE path = ?1 COLLATE NOCASE";
#else
  const char *sql = "SELECT 1 FROM files WHERE path = ?1";
#endif
  if (sqlite3_prepare_v2(mc_library_db(lib), sql, -1, &stmt, NULL) != SQLITE_OK) return 1;
  sqlite3_bind_text(stmt, 1, rel, -1, SQLITE_STATIC);
  yes = sqlite3_step(stmt) == SQLITE_ROW;
  sqlite3_finalize(stmt);
  return yes;
}

static int path_taken(mc_library *lib, const char *rel) {
  if (path_known(lib, rel)) return 1;
  char *abs = mc_library_abspath(lib, rel);
  int yes = !abs || mc_file_exists(abs);
  free(abs);
  return yes;
}

/* Where a received file of track goes, relative to the library folder: the place import
 * would file it (see organize.h), as "name (2).ext" and so on if that's taken. Paths are
 * never taken from the peer. */
static char *dest_path(mc_library *lib, const char *track, const char *ext) {
  sqlite3_stmt *stmt;
  if (sqlite3_prepare_v2(mc_library_db(lib),
                         "SELECT t.title, t.track_no, t.disc_no, al.uid, al.title, al.year,"
                         " al.disc_total, coalesce(al.artist_credit, aar.name),"
                         " coalesce(t.artist_credit, ar.name)"
                         " FROM tracks t LEFT JOIN albums al ON al.uid = t.album_uid"
                         " LEFT JOIN artists aar ON aar.uid = al.artist_uid"
                         " LEFT JOIN artists ar ON ar.uid = t.artist_uid WHERE t.uid = ?1",
                         -1, &stmt, NULL) != SQLITE_OK)
    return NULL;
  sqlite3_bind_text(stmt, 1, track, -1, SQLITE_STATIC);
  char *rel = NULL;
  if (sqlite3_step(stmt) == SQLITE_ROW) {
    const char *title = (const char *)sqlite3_column_text(stmt, 0);
    const char *album_artist = (const char *)sqlite3_column_text(stmt, 7);
    const char *artist = (const char *)sqlite3_column_text(stmt, 8);
    if (!album_artist || !*album_artist) album_artist = artist;
    char *dir, *name;
    if (sqlite3_column_type(stmt, 3) == SQLITE_NULL) { /* no album */
      dir = mc_artist_dir(artist);
      name = mc_track_file(title, 0, 0, 0, ext);
    } else {
      dir = mc_album_dir(album_artist, (const char *)sqlite3_column_text(stmt, 4),
                         sqlite3_column_int(stmt, 5));
      name = mc_track_file(title, sqlite3_column_int(stmt, 2), sqlite3_column_int(stmt, 6),
                           sqlite3_column_int(stmt, 1), ext);
    }
    if (dir && name) rel = join(dir, '/', name);
    free(dir);
    free(name);
  }
  sqlite3_finalize(stmt);
  if (!rel || !path_taken(lib, rel)) return rel;

  const char *dot = strrchr(rel, '.');
  size_t base = dot ? (size_t)(dot - rel) : strlen(rel), len = strlen(rel) + 16;
  char *alt = malloc(len);
  for (int n = 2; alt && n < 1000; n++) {
    snprintf(alt, len, "%.*s (%d)%s", (int)base, rel, n, dot ? dot : "");
    if (!path_taken(lib, alt)) {
      free(rel);
      return alt;
    }
  }
  free(alt);
  free(rel);
  return NULL;
}

/* rel's absolute path if reconcile may delete it, else NULL. Only files inside the library
 * folder qualify: rel is relative, has no empty, "." or ".." parts (nor ones of only dots and
 * spaces, which Windows reads as those) and no colon (a drive or a stream), and no folder on
 * the way is a link or junction, which could lead outside. Rows and walks never make such a
 * path; this is so a damaged row can't. */
static char *deletable_path(mc_library *lib, const char *rel) {
  int ok = rel && *rel && !strchr(rel, ':');
  for (const char *p = rel; ok && *p;) {
    size_t n = strcspn(p, "/\\");
    ok = n > 0 && strspn(p, ". ") < n;
    p += n;
    if (*p) ok = ok && *++p; /* no trailing separator */
  }
  char *abs = ok ? mc_library_abspath(lib, rel) : NULL;
  char *sep = abs ? abs + strlen(mc_library_dir(lib)) : NULL;
  while (ok && abs && (sep = strchr(sep + 1, MC_PATH_SEP))) {
    *sep = '\0';
    ok = !mc_is_link(abs);
    *sep = MC_PATH_SEP;
  }
  if (ok && abs) return abs;
  free(abs);
  if (rel)
    mc_log("kithcore: sync: not deleting %s: it isn't inside the library folder\n", rel);
  return NULL;
}

static int is_cover(const char *name) {
  return !strcmp(name, "cover.jpg") || !strcmp(name, "cover.png");
}

typedef struct dir_scan {
  int others;
  int covers;
} dir_scan;

static void scan_entry(void *user, const char *name, int is_dir) {
  dir_scan *d = user;
  if (!is_dir && is_cover(name))
    d->covers++;
  else
    d->others++;
}

/* After a file at rel went: removes its album folder and then its artist folder if
 * nothing but a cover is left in them. */
static void prune_dirs(mc_library *lib, const char *rel) {
  char *abs = deletable_path(lib, rel);
  for (int level = 0; abs && level < 2; level++) {
    char *sep = strrchr(abs, MC_PATH_SEP);
    if (!sep || (size_t)(sep - abs) <= strlen(mc_library_dir(lib))) break;
    *sep = '\0';
    dir_scan d = {0, 0};
    if (mc_list_dir(abs, scan_entry, &d) != MC_OK || d.others) break;
    if (d.covers) {
      const char *covers[] = {"cover.jpg", "cover.png"};
      for (int i = 0; i < 2; i++) {
        char *c = join(abs, MC_PATH_SEP, covers[i]);
        if (c && mc_file_exists(c)) mc_remove(c);
        free(c);
      }
    }
    if (mc_rmdir(abs) != MC_OK) break;
  }
  free(abs);
}

char *mc_transfer_deletable_path(mc_library *lib, const char *rel) {
  return deletable_path(lib, rel);
}

void mc_transfer_prune_dirs(mc_library *lib, const char *rel) {
  prune_dirs(lib, rel);
}

/* Deletes a files row, then its file and any album folder that leaves empty. */
static mc_status drop_file(mc_library *lib, const char *file_uid, const char *rel) {
  mc_status st = mc_library_begin_write(lib);
  if (st != MC_OK) return st;
  sqlite3_stmt *stmt;
  if (sqlite3_prepare_v2(mc_library_db(lib), "DELETE FROM files WHERE uid = ?1", -1, &stmt,
                         NULL) != SQLITE_OK) {
    st = MC_ERR_DB;
  } else {
    sqlite3_bind_text(stmt, 1, file_uid, -1, SQLITE_STATIC);
    if (sqlite3_step(stmt) != SQLITE_DONE) st = MC_ERR_DB;
    sqlite3_finalize(stmt);
  }
  if (st == MC_OK) st = mc_library_commit(lib);
  if (st != MC_OK) {
    mc_library_rollback(lib);
    return st;
  }
  char *abs = deletable_path(lib, rel);
  if (abs && mc_file_exists(abs)) mc_remove(abs);
  if (abs) prune_dirs(lib, rel);
  free(abs);
  return MC_OK;
}

/* --- Serving --- */

/* Keeps a hash send_file() computed (see held.keep), if the file didn't change while it was
 * hashed. An original's row gets it only if it has none and the file is as the row says, as
 * a deep check would record it (see verify_files()). */
static void keep_sha(mc_library *lib, const held *h, const char *sha, int64_t size,
                     int64_t mtime) {
  int64_t now_size, now_mtime;
  if (h->keep == KEEP_NONE || mc_file_info(h->path, &now_size, &now_mtime) != MC_OK ||
      now_size != size || now_mtime != mtime)
    return;
  if (h->keep == KEEP_SIDECAR) {
    mc_transcode_sha_write(h->path, sha, size, mtime);
    return;
  }
  if (h->sha[0] || size != h->size || mtime != h->mtime || mc_library_begin_write(lib) != MC_OK)
    return;
  sqlite3_stmt *stmt;
  int done = 0;
  if (sqlite3_prepare_v2(mc_library_db(lib),
                         "UPDATE files SET sha256 = ?2 WHERE uid = ?1 AND source_file_uid IS NULL"
                         " AND size_bytes = ?3 AND mtime_ms = ?4"
                         " AND (sha256 IS NULL OR length(sha256) <> 64)",
                         -1, &stmt, NULL) == SQLITE_OK) {
    sqlite3_bind_text(stmt, 1, h->file_uid, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, sha, -1, SQLITE_STATIC);
    sqlite3_bind_int64(stmt, 3, size);
    sqlite3_bind_int64(stmt, 4, mtime);
    done = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
  }
  if (done) mc_library_commit(lib);
  else mc_library_rollback(lib);
}

/* For an original with no recorded hash: the one hash-ahead worked out, if it has it, kept as
 * send_file() would keep its own, and put in h as if recorded, so send_file() uses it while
 * the file is still as it was then. */
static void take_hash(mc_session *s, held *h) {
  mc_hash_ahead *ha = s->xfer ? s->xfer->hashes : NULL;
  mc_hash_ahead_result r;
  if (h->sha[0] || h->keep != KEEP_ROW || !ha || !mc_hash_ahead_take(ha, h->file_uid, &r))
    return;
  keep_sha(s->conn->lib, h, r.sha, r.size, r.mtime);
  memcpy(h->sha, r.sha, SHA_STRLEN);
  h->size = r.size;
  h->mtime = r.mtime;
}

/* A hash worked out ahead for a file that wasn't asked for after all: kept all the same. */
static void keep_unused(void *user, const char *key, const char *path,
                        const mc_hash_ahead_result *r) {
  held h;
  memset(&h, 0, sizeof h);
  snprintf(h.file_uid, sizeof h.file_uid, "%s", key);
  h.path = (char *)path;
  h.size = r->size;
  h.mtime = r->mtime;
  h.keep = KEEP_ROW;
  keep_sha(user, &h, r->sha, r->size, r->mtime);
}

/* FILE_HDR then the bytes of path. The hash is the recorded one when the file is unchanged
 * since it was recorded (in its row, or a cached transcode's sidecar), else computed first
 * and kept for next time. An original says what it was imported from (source_sha256), if
 * known. Should the file shrink while it's sent, the rest is zeros: the receiver's hash check
 * then fails, as it should. */
static mc_status send_file(mc_session *s, const char *track, const held *h, const char *format,
                           int kbps, int64_t max) {
  int64_t size = 0, mtime = 0;
  char sha[SHA_STRLEN];
  uint64_t t0 = mc_mono_ms();
  if (mc_file_info(h->path, &size, &mtime) != MC_OK || size > MAX_FILE_BYTES)
    return send_file_err(s->ch, track, "io");
  if (max > 0 && size >= max && !mc_transfer_test_old_sender)
    return send_too_big(s->ch, track, size);
  if (h->sha[0] && size == h->size && mtime == h->mtime)
    memcpy(sha, h->sha, SHA_STRLEN);
  else if (hash_file(h->path, sha) != MC_OK)
    return send_file_err(s->ch, track, "io");
  else
    keep_sha(s->conn->lib, h, sha, size, mtime);
  uint64_t hashed = mc_mono_ms();
  FILE *f = mc_fopen(h->path, "rb");
  if (!f) return send_file_err(s->ch, track, "io");
  char ext[16];
  extension(h->path, ext);

  yyjson_mut_val *root;
  yyjson_mut_doc *doc = new_doc(&root);
  mc_status st = MC_ERR_NOMEM;
  if (doc) {
    yyjson_mut_obj_add_strcpy(doc, root, "track", track);
    yyjson_mut_obj_add_strcpy(doc, root, "file", h->file_uid);
    yyjson_mut_obj_add_str(doc, root, "format", format);
    /* An original's is the file's own, for the row the receiver writes. */
    yyjson_mut_obj_add_int(doc, root, "kbps", !strcmp(format, "original") ? h->bitrate : kbps);
    yyjson_mut_obj_add_strcpy(doc, root, "ext", ext);
    yyjson_mut_obj_add_int(doc, root, "size", size);
    yyjson_mut_obj_add_strcpy(doc, root, "sha256", sha);
    if (!strcmp(format, "original") && h->source_sha[0])
      yyjson_mut_obj_add_strcpy(doc, root, "source_sha256", h->source_sha);
    st = send_doc(s->ch, MC_MSG_FILE_HDR, doc);
  }
  /* Read ahead on another thread, while this one encrypts and sends. */
  mc_file_reader *rd = NULL;
  if (st == MC_OK) st = mc_file_reader_start(f, size, &rd);
  mc_mutex_lock(&s->sync->lock);
  uint32_t delay = s->sync->send_delay_ms; /* tests only */
  mc_mutex_unlock(&s->sync->lock);
  const unsigned char *chunk;
  size_t len;
  while (st == MC_OK && (chunk = mc_file_reader_next(rd, &len)) != NULL) {
    if (delay) mc_sleep_ms(delay);
    st = mc_channel_send(s->ch, MC_MSG_FILE_DATA, chunk, len);
    s->bytes_sent += (int64_t)len;
    progress_due(s);
  }
  mc_file_reader_free(rd);
  fclose(f);
  if (st == MC_OK) s->files_sent++;
  mc_sync_trace("send %s: %lld bytes, hash %llu ms, send %llu ms", track, (long long)size,
                (unsigned long long)(hashed - t0), (unsigned long long)(mc_mono_ms() - hashed));
  return st;
}

/* Whether some file of track is here, whatever it is, for a member asking who still has
 * anything of it. *kbps: the best transcode of the track's current file that could be sent, 0
 * for none. */
static int any_copy(mc_library *lib, const char *track, int *kbps) {
  *kbps = 0;
  sqlite3_stmt *stmt;
  /* Any error says yes: a track is only ever given up on a clear no. */
  if (sqlite3_prepare_v2(mc_library_db(lib),
                         "SELECT f.path, CASE WHEN f.source_file_uid IS NOT NULL AND NOT " STALE_SQL
                         " THEN f.bitrate_kbps ELSE 0 END"
                         " FROM files f JOIN tracks t ON t.uid = f.track_uid"
                         " WHERE f.track_uid = ?1 AND " INTACT_SQL,
                         -1, &stmt, NULL) != SQLITE_OK)
    return 1;
  sqlite3_bind_text(stmt, 1, track, -1, SQLITE_STATIC);
  int yes = 0;
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    const char *path = (const char *)sqlite3_column_text(stmt, 0);
    char *abs = path ? mc_library_abspath(lib, path) : NULL;
    if (abs && mc_file_exists(abs)) {
      yes = 1;
      int rate = sqlite3_column_int(stmt, 1);
      if (rate > *kbps) *kbps = rate;
    }
    free(abs);
  }
  sqlite3_finalize(stmt);
  return yes;
}

/* HAVE_REQ: per track, whether this device has its original (and whether it is verified, i.e.
 * has a recorded sha256), whether it can send the requested Opus at once, and the original's
 * size when that is what it would send. Originals it would send unhashed are queued for
 * hash-ahead, in request order. */
static mc_status serve_have(mc_session *s, const unsigned char *payload, size_t len) {
  yyjson_doc *req = parse(payload, len);
  if (!req) return MC_ERR_FORMAT;
  yyjson_val *tracks = yyjson_obj_get(yyjson_doc_get_root(req), "tracks");
  const char *format = obj_str(req, "format");
  int kbps = format && !strcmp(format, "opus") ? (int)obj_int(req, "kbps") : 0;
  if (!yyjson_is_arr(tracks) || yyjson_arr_size(tracks) > HAVE_MAX) {
    yyjson_doc_free(req);
    return MC_ERR_FORMAT;
  }
  yyjson_mut_val *root;
  yyjson_mut_doc *doc = new_doc(&root);
  if (!doc) {
    yyjson_doc_free(req);
    return MC_ERR_NOMEM;
  }
  yyjson_mut_val *arr = yyjson_mut_arr(doc);
  yyjson_mut_obj_add_val(doc, root, "tracks", arr);
  mc_transfer *x = s->xfer;
  if (x && !x->hashes && mc_hash_ahead_new(HASH_AHEAD, &x->hashes) != MC_OK) x->hashes = NULL;
  size_t idx, max;
  yyjson_val *v;
  yyjson_arr_foreach(tracks, idx, max, v) {
    const char *track = yyjson_get_str(v);
    if (!is_uid(track)) continue;
    held h;
    int original = find_original(s->conn->lib, track, &h), cached = 0;
    int as_is = original &&
                (!kbps || (peer_takes(s, h.format) &&
                           mc_plan_keep_lossy(h.format, h.bitrate, h.size, h.duration_ms, kbps)));
    if (as_is && !h.sha[0] && x && x->hashes) mc_hash_ahead_queue(x->hashes, h.file_uid, h.path);
    if (kbps && valid_bitrate(kbps)) {
      cached = as_is;
      if (!cached && original) {
        char *c = cache_path(s->sync, h.file_uid, kbps);
        cached = c && mc_file_exists(c);
        free(c);
      }
      held tr;
      if (!cached && (cached = find_transcode(s->conn->lib, track, kbps, &tr))) held_free(&tr);
    }
    yyjson_mut_val *o = yyjson_mut_obj(doc);
    yyjson_mut_obj_add_strcpy(doc, o, "uid", track);
    yyjson_mut_obj_add_bool(doc, o, "original", original);
    yyjson_mut_obj_add_bool(doc, o, "cached", cached);
    yyjson_mut_obj_add_bool(doc, o, "verified", original && h.sha[0]);
    if (!original && !cached) {
      int copy_kbps, copy = any_copy(s->conn->lib, track, &copy_kbps);
      yyjson_mut_obj_add_bool(doc, o, "copy", copy);
      yyjson_mut_obj_add_int(doc, o, "copy_kbps", copy_kbps);
    }
    if (as_is) yyjson_mut_obj_add_int(doc, o, "size", h.size);
    yyjson_mut_arr_append(arr, o);
    if (original) held_free(&h);
  }
  yyjson_doc_free(req);
  return send_doc(s->ch, MC_MSG_HAVE_RESP, doc);
}

/* h, but sending the cached transcode at path (owned by the caller), with the hash its
 * sidecar recorded, if any. */
static held cached_copy(const held *h, char *path) {
  held c = *h;
  c.path = path;
  c.keep = KEEP_SIDECAR;
  if (mc_transcode_sha_read(path, c.sha, &c.size, &c.mtime) != MC_OK) c.sha[0] = '\0';
  return c;
}

static void queue_ahead(mc_session *s, int from);
static void ahead_asked(mc_session *s, const char *track, int kbps);

/* FILE_REQ. */
static mc_status serve_file(mc_session *s, const unsigned char *payload, size_t len) {
  yyjson_doc *req = parse(payload, len);
  if (!req) return MC_ERR_FORMAT;
  char track[MC_UID_STRLEN] = "";
  const char *t = obj_str(req, "track"), *format = obj_str(req, "format");
  int opus = format && !strcmp(format, "opus");
  int kbps = (int)obj_int(req, "kbps");
  if (is_uid(t)) memcpy(track, t, MC_UID_STRLEN);
  int ok = is_uid(t) && format && (opus ? valid_bitrate(kbps) : !strcmp(format, "original"));
  int retry = yyjson_get_bool(yyjson_obj_get(yyjson_doc_get_root(req), "retry"));
  int64_t est = obj_int(req, "est"), before = s->bytes_sent;
  int64_t max = obj_int(req, "max"); /* the receiver holds no file this big (32-bit Android) */
  yyjson_doc_free(req);
  /* Counted now: progress goes out once it's answered. A retry is the same track. */
  if (!retry) s->sends_done++;
  if (!ok) return send_file_err(s->ch, track, "format");

  /* Its encode-ahead goes on from here, queued again if the pool was closed meanwhile. */
  if (opus && s->ahead_n) {
    ahead_asked(s, track, kbps);
    queue_ahead(s, s->ahead_n);
  }
  mc_library *lib = s->conn->lib;
  held h, tr;
  int original = find_original(lib, track, &h);
  mc_status st;
  if (!opus && original && !peer_takes(s, h.format)) {
    st = send_file_err(s->ch, track, "format"); /* it asks for the app to be updated */
  } else if (!opus) {
    if (original) take_hash(s, &h);
    st = original ? send_file(s, track, &h, "original", 0, max)
                  : send_file_err(s->ch, track, "missing");
  } else if (original && peer_takes(s, h.format) &&
             mc_plan_keep_lossy(h.format, h.bitrate, h.size, h.duration_ms, kbps)) {
    take_hash(s, &h);
    st = send_file(s, track, &h, "original", 0, max);
  } else {
    mc_encode_pool *pool = s->sync->enc;
    mc_encode_pool_hold(pool); /* so the trim leaves the cached file alone till it's sent */
    char *cached = original ? cache_path(s->sync, h.file_uid, kbps) : NULL;
    if (cached && mc_file_exists(cached)) {
      held c = cached_copy(&h, cached);
      st = send_file(s, track, &c, "opus", kbps, max);
    } else if (find_transcode(lib, track, kbps, &tr)) {
      st = send_file(s, track, &tr, "opus", kbps, max);
      held_free(&tr);
    } else if (original && self_transcodes(s)) {
      /* Its encode-ahead job if it has one (queued or running), else a job of its own. */
      char *out = NULL;
      note_copying(s);
      mc_status enc = encode_original(s->sync, &h, kbps, MC_ENCODE_NOW, s, s->peer_uid, &out);
      if (enc == MC_OK) {
        held c = cached_copy(&h, out);
        st = send_file(s, track, &c, "opus", kbps, max);
      } else if (enc == MC_ERR_CANCELLED) {
        st = send_file_err(s->ch, track, "no_transcode"); /* withdrawn meanwhile */
      } else {
        mc_log("kithcore: sync: transcoding %s failed: %s\n", track, mc_status_str(enc));
        st = send_file_err(s->ch, track, "io");
      }
      free(out);
    } else {
      /* Holding only a transcode at another bitrate is "missing": it isn't a source. */
      st = send_file_err(s->ch, track, original ? "no_transcode" : "missing");
    }
    free(cached);
    mc_encode_pool_release(pool);
  }
  if (original) held_free(&h);
  sizes_note(&s->sent_sizes, retry ? 0 : est, s->bytes_sent - before);
  return st;
}

/* FILES_PLAN: how many files the peer's turn will ask for, and their size, for progress. */
static mc_status serve_plan(mc_session *s, const unsigned char *payload, size_t len) {
  yyjson_doc *req = parse(payload, len);
  if (!req) return MC_ERR_FORMAT;
  int64_t files = obj_int(req, "files"), bytes = obj_int(req, "bytes");
  yyjson_doc_free(req);
  s->sends_total = files > 0 && files <= INT_MAX ? (int)files : 0;
  s->sends_bytes = bytes > 0 ? bytes : 0;
  mc_sync_pace_restart(&s->pace);
  return MC_OK;
}

/* --- PREPARE_REQ, serving --- */

/* Queues the encode of track at kbps on the pool, unless it can be sent without one: for the
 * peer itself (ahead) as the session's encode-ahead, else in the background for device. */
static void queue_encode(mc_session *s, const char *track, int kbps, int ahead, const char *device) {
  mc_library *lib = s->conn->lib;
  held h, tr;
  if (!find_original(lib, track, &h)) return; /* a transcode is no source */
  char *cached = cache_path(s->sync, h.file_uid, kbps);
  int needed = cached && !mc_file_exists(cached) &&
               !((!ahead || peer_takes(s, h.format)) &&
                 mc_plan_keep_lossy(h.format, h.bitrate, h.size, h.duration_ms, kbps));
  if (needed && find_transcode(lib, track, kbps, &tr)) {
    needed = 0; /* the one received is sent */
    held_free(&tr);
  }
  if (needed) {
    note_copying(s);
    encode_original(s->sync, &h, kbps, ahead ? MC_ENCODE_AHEAD : MC_ENCODE_BACKGROUND,
                    ahead ? s : NULL, ahead ? s->peer_uid : device, NULL);
  }
  free(cached);
  held_free(&h);
}

/* Queues the peer's encode-ahead from ahead[from] on, if this device may transcode. If the
 * pool was closed since it was last queued, which cancelled it, or it never was (transcoding
 * wasn't allowed then), it's all queued again from the first track not asked for yet: else
 * leaving a Sync page on battery and coming back would leave this device encoding one file at
 * a time, as each is asked for, for the rest of the turn. */
static void queue_ahead(mc_session *s, int from) {
  if (!self_transcodes(s)) {
    s->ahead_queued = 0;
    return;
  }
  /* Read first: a closing while queueing shows next time. */
  unsigned closings = mc_encode_pool_closings(s->sync->enc);
  int again = s->ahead_queued && closings != s->ahead_closings;
  if (!s->ahead_queued || again || from < s->ahead_at) from = s->ahead_at;
  if (again) mc_sync_trace("serve: encode-ahead queued again from %d of %d", from, s->ahead_n);
  s->ahead_queued = 1;
  s->ahead_closings = closings;
  for (int i = from; i < s->ahead_n; i++) queue_encode(s, s->ahead[i].track, s->ahead[i].kbps, 1, NULL);
}

/* How far the peer has got through its encode-ahead: past track, if it's among the next few
 * (the peer asks in that order, with originals and cached files in between). */
static void ahead_asked(mc_session *s, const char *track, int kbps) {
  int end = s->ahead_n - s->ahead_at > AHEAD_LOOK ? s->ahead_at + AHEAD_LOOK : s->ahead_n;
  for (int i = s->ahead_at; i < end; i++) {
    if (s->ahead[i].kbps == kbps && !strcmp(s->ahead[i].track, track)) {
      s->ahead_at = i + 1;
      return;
    }
  }
}

/* Queues the encodes of PREPARE_REQ's tracks on the pool, in its order, but for those it can
 * send without one. For an offline member they run in the background, after any
 * encode-ahead, and go on after the session; one that may not transcode just ignores those.
 * For the peer itself (encode-ahead) they are the session's, dropped when its turn ends
 * (serve_turn()), and kept in s->ahead so they can be queued again (queue_ahead()). No reply
 * either way. */
static mc_status serve_prepare(mc_session *s, const unsigned char *payload, size_t len) {
  yyjson_doc *req = parse(payload, len);
  if (!req) return MC_ERR_FORMAT;
  yyjson_val *tracks = yyjson_obj_get(yyjson_doc_get_root(req), "tracks");
  const char *device = obj_str(req, "device");
  int kbps = (int)obj_int(req, "kbps");
  int ok = yyjson_is_arr(tracks) && valid_bitrate(kbps);
  int ahead = device && !strcmp(device, s->peer_uid);
  if (!ok || (!ahead && !self_transcodes(s))) {
    yyjson_doc_free(req);
    return ok ? MC_OK : MC_ERR_FORMAT;
  }
  int from = s->ahead_n;
  size_t idx, max;
  yyjson_val *v;
  yyjson_arr_foreach(tracks, idx, max, v) {
    const char *track = yyjson_get_str(v);
    if (!is_uid(track)) continue;
    if (!ahead) {
      queue_encode(s, track, kbps, 0, is_uid(device) ? device : NULL);
      continue;
    }
    if (s->ahead_n == s->ahead_cap) {
      int cap = s->ahead_cap ? s->ahead_cap * 2 : 256;
      mc_ahead_track *grown = realloc(s->ahead, (size_t)cap * sizeof *grown);
      if (!grown) break;
      s->ahead = grown;
      s->ahead_cap = cap;
    }
    mc_ahead_track *a = &s->ahead[s->ahead_n++];
    memcpy(a->track, track, MC_UID_STRLEN);
    a->kbps = kbps;
  }
  yyjson_doc_free(req);
  if (ahead) queue_ahead(s, from);
  return MC_OK;
}

/* --- Covers, serving --- */

/* "jpg" or "png" by the image's magic bytes, else NULL. */
static const char *image_ext(const unsigned char *img, size_t len) {
  static const unsigned char png[] = {0x89, 'P', 'N', 'G'}, jpg[] = {0xFF, 0xD8, 0xFF};
  if (len >= 4 && !memcmp(img, png, 4)) return "png";
  if (len >= 3 && !memcmp(img, jpg, 3)) return "jpg";
  return NULL;
}

/* A whole file of up to MAX_COVER_BYTES. */
static int read_small(const char *path, unsigned char **out, size_t *len) {
  int64_t size = 0, mtime = 0;
  *out = NULL;
  if (mc_file_info(path, &size, &mtime) != MC_OK || size <= 0 || size > MAX_COVER_BYTES) return 0;
  FILE *f = mc_fopen(path, "rb");
  unsigned char *buf = f ? malloc((size_t)size) : NULL;
  int ok = buf && fread(buf, 1, (size_t)size, f) == (size_t)size;
  if (f) fclose(f);
  if (!ok) {
    free(buf);
    return 0;
  }
  *out = buf;
  *len = (size_t)size;
  return 1;
}

/* An album's cover as this device has it: the image file in a folder holding the album's
 * files (whatever mc_coverart_find() takes: cover, folder or front, any case). Originals'
 * folders are looked at first. Pictures embedded in the files are never used. With sha256, only
 * the image of that hash will do. */
static int album_cover(mc_library *lib, const char *album, const char *sha256, unsigned char **img,
                       size_t *len, const char **ext) {
  sqlite3_stmt *stmt;
  *img = NULL;
  if (sqlite3_prepare_v2(mc_library_db(lib),
                         "SELECT f.path FROM files f JOIN tracks t ON t.uid = f.track_uid"
                         " WHERE t.album_uid = ?1 ORDER BY f.source_file_uid IS NOT NULL, f.path"
                         " LIMIT 50",
                         -1, &stmt, NULL) != SQLITE_OK)
    return 0;
  sqlite3_bind_text(stmt, 1, album, -1, SQLITE_STATIC);
  char **paths = NULL, *last_dir = NULL;
  int n = 0, found = 0;
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    char *abs = mc_library_abspath(lib, (const char *)sqlite3_column_text(stmt, 0));
    char **more = abs ? realloc(paths, (size_t)(n + 1) * sizeof *more) : NULL;
    if (!more) {
      free(abs);
      break;
    }
    paths = more;
    paths[n++] = abs;
  }
  sqlite3_finalize(stmt);
  /* An image file beside them, looking in each folder once. */
  for (int i = 0; i < n && !found; i++) {
    char *dir = mc_strdup(paths[i]), *sep = dir ? strrchr(dir, MC_PATH_SEP) : NULL;
    if (sep) *sep = '\0';
    if (!sep || (last_dir && !strcmp(last_dir, dir))) {
      free(dir);
      continue;
    }
    free(last_dir);
    last_dir = dir;
    char *cover = mc_coverart_find(dir);
    if (cover && read_small(cover, img, len)) {
      unsigned char digest[32];
      char sha[SHA_STRLEN] = "";
      if (sha256) {
        mbedtls_sha256(*img, *len, digest, 0);
        mc_hex(digest, 32, sha);
      }
      if ((!sha256 || !strcmp(sha, sha256)) && (*ext = image_ext(*img, *len)) != NULL) found = 1;
      else free(*img);
    }
    free(cover);
  }
  free(last_dir);
  for (int i = 0; i < n; i++) free(paths[i]);
  free(paths);
  if (!found) *img = NULL;
  return found;
}

/* COVER_REQ {"album", "sha256"?}: COVER_HDR {"album", "ext", "size", "sha256"} and the bytes as
 * FILE_DATA, or FILE_ERR {"album", "reason"} when this device has no cover for it, or none of
 * that hash. */
static mc_status serve_cover(mc_session *s, const unsigned char *payload, size_t len) {
  yyjson_doc *req = parse(payload, len);
  if (!req) return MC_ERR_FORMAT;
  char album[MC_UID_STRLEN] = "", sha256[SHA_STRLEN] = "";
  const char *a = obj_str(req, "album"), *w = obj_str(req, "sha256");
  if (is_uid(a)) memcpy(album, a, MC_UID_STRLEN);
  if (is_sha(w)) memcpy(sha256, w, SHA_STRLEN);
  yyjson_doc_free(req);

  unsigned char *img = NULL;
  size_t size = 0;
  const char *ext = NULL;
  int have = album[0] && album_cover(s->conn->lib, album, sha256[0] ? sha256 : NULL, &img, &size, &ext);
  yyjson_mut_val *root;
  yyjson_mut_doc *doc = new_doc(&root);
  if (!doc) {
    free(img);
    return MC_ERR_NOMEM;
  }
  yyjson_mut_obj_add_strcpy(doc, root, "album", album);
  if (!have) {
    yyjson_mut_obj_add_str(doc, root, "reason", album[0] ? "missing" : "format");
    return send_doc(s->ch, MC_MSG_FILE_ERR, doc);
  }
  unsigned char digest[32];
  char sha[SHA_STRLEN];
  mbedtls_sha256(img, size, digest, 0);
  mc_hex(digest, 32, sha);
  yyjson_mut_obj_add_str(doc, root, "ext", ext);
  yyjson_mut_obj_add_int(doc, root, "size", (int64_t)size);
  yyjson_mut_obj_add_strcpy(doc, root, "sha256", sha);
  mc_status st = send_doc(s->ch, MC_MSG_COVER_HDR, doc);
  for (size_t sent = 0; st == MC_OK && sent < size;) {
    size_t want = size - sent < MC_CHANNEL_MAX_PAYLOAD ? size - sent : MC_CHANNEL_MAX_PAYLOAD;
    st = mc_channel_send(s->ch, MC_MSG_FILE_DATA, img + sent, want);
    sent += want;
    s->bytes_sent += (int64_t)want;
  }
  free(img);
  return st;
}

/* The other side's turn: serves its requests until FILES_DONE. */
static mc_status serve_turn(mc_session *s) {
  mc_status st = MC_OK;
  /* Encodes at once: a core is left for the rest, on battery too. */
  mc_encode_pool_set_size(s->sync->enc, mc_sync_pool_size());
  for (;;) {
    uint8_t type;
    const unsigned char *payload;
    size_t len;
    st = mc_channel_recv(s->ch, &type, &payload, &len);
    if (st != MC_OK) break;
    if (type == MC_MSG_FILES_DONE) break;
    if (type == MC_MSG_HAVE_REQ)
      st = serve_have(s, payload, len);
    else if (type == MC_MSG_FILE_REQ)
      st = serve_file(s, payload, len);
    else if (type == MC_MSG_PREPARE_REQ)
      st = serve_prepare(s, payload, len);
    else if (type == MC_MSG_COVER_REQ)
      st = serve_cover(s, payload, len);
    else if (type == MC_MSG_FILES_PLAN && s->files_plan)
      st = serve_plan(s, payload, len);
    else
      st = MC_ERR_FORMAT; /* an ERROR, or out of turn */
    if (st != MC_OK) break;
    progress(s);
  }
  s->sent_sizes.est_answered = s->sends_bytes; /* the turn is over, whatever was estimated */
  /* Encode-ahead it didn't ask for after all. The pool trims the cache once it's idle. */
  mc_encode_pool_drop(s->sync->enc, s);
  free(s->ahead);
  s->ahead = NULL;
  s->ahead_n = s->ahead_cap = s->ahead_at = s->ahead_queued = 0;
  if (s->copying) {
    s->copying = 0;
    mc_sync_copying(s->sync, -1);
  }
  mc_hash_ahead *ha = s->xfer ? s->xfer->hashes : NULL;
  if (ha) {
    int hashed, taken;
    mc_hash_ahead_stats(ha, &hashed, &taken);
    mc_hash_ahead_finish(ha, keep_unused, s->conn->lib);
    mc_hash_ahead_free(ha);
    s->xfer->hashes = NULL;
    mc_sync_trace("serve: %d hashed ahead, %d of them sent", hashed, taken);
  }
  return st;
}

/* --- Receiving --- */

enum { GOT_OK, GOT_REFUSED, GOT_MISMATCH, GOT_FAILED };

static mc_status insert_file(mc_library *lib, const char *track, const char *rel,
                             const char *format, int kbps, int64_t size, int64_t mtime,
                             const char *source_file, const char *peer, const char *sha,
                             const char *source_sha) {
  char uid[MC_UID_STRLEN];
  mc_status st = mc_uid_new(uid);
  if (st != MC_OK) return st;
  if ((st = mc_library_begin_write(lib)) != MC_OK) return st;
  sqlite3_stmt *stmt;
  if (sqlite3_prepare_v2(mc_library_db(lib),
                         "INSERT INTO files (uid, track_uid, path, format, bitrate_kbps,"
                         " size_bytes, mtime_ms, source_file_uid, source_peer_uid, sha256, file_rev,"
                         " source_sha256)"
                         " VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7, ?8, ?9, ?10,"
                         "  (SELECT file_rev FROM tracks WHERE uid = ?2), ?11)",
                         -1, &stmt, NULL) != SQLITE_OK) {
    st = MC_ERR_DB;
  } else {
    sqlite3_bind_text(stmt, 1, uid, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 2, track, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 3, rel, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 4, format, -1, SQLITE_STATIC);
    if (kbps) sqlite3_bind_int(stmt, 5, kbps);
    sqlite3_bind_int64(stmt, 6, size);
    sqlite3_bind_int64(stmt, 7, mtime);
    if (source_file) sqlite3_bind_text(stmt, 8, source_file, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 9, peer, -1, SQLITE_STATIC);
    sqlite3_bind_text(stmt, 10, sha, -1, SQLITE_STATIC);
    if (source_sha) sqlite3_bind_text(stmt, 11, source_sha, -1, SQLITE_STATIC);
    if (sqlite3_step(stmt) != SQLITE_DONE) st = MC_ERR_DB;
    sqlite3_finalize(stmt);
  }
  if (st == MC_OK) st = mc_library_commit(lib);
  if (st != MC_OK) mc_library_rollback(lib);
  return st;
}

int (*mc_transfer_test_corrupt)(const char *track) = NULL;
int mc_transfer_test_stopped = 0;
int mc_transfer_test_old_sender = 0;

static mc_status ask_cover(mc_session *s, const char *album, const char *sha256);
static mc_status recv_cover(mc_session *s, const char *album, const char *dir, const char *sha256);

/* The folder of a received file (abs) gets the peer's cover as soon as the file is in, when
 * the album has art (albums.art_hash) and the folder no cover yet, so the album shows its art
 * while the rest is still coming. Embedded pictures are never used. fetch_covers() catches
 * folders this missed. Returns that folder, with its album in album, or NULL. */
static char *cover_needed(mc_session *s, const char *track, const char *abs,
                          char album[MC_UID_STRLEN]) {
  if (!s->peer_covers) return NULL; /* an older peer would end the session */
  sqlite3_stmt *stmt;
  if (sqlite3_prepare_v2(mc_library_db(s->conn->lib),
                         "SELECT al.uid FROM tracks t JOIN albums al ON al.uid = t.album_uid"
                         " WHERE t.uid = ?1 AND al.art_hash IS NOT NULL",
                         -1, &stmt, NULL) != SQLITE_OK)
    return NULL;
  sqlite3_bind_text(stmt, 1, track, -1, SQLITE_STATIC);
  album[0] = '\0';
  if (sqlite3_step(stmt) == SQLITE_ROW) {
    const char *a = (const char *)sqlite3_column_text(stmt, 0);
    if (is_uid(a)) memcpy(album, a, MC_UID_STRLEN);
  }
  sqlite3_finalize(stmt);
  char *dir = album[0] ? mc_strdup(abs) : NULL, *sep = dir ? strrchr(dir, MC_PATH_SEP) : NULL;
  if (!sep) {
    free(dir);
    return NULL;
  }
  *sep = '\0';
  char *cover = mc_coverart_find(dir);
  if (cover) {
    free(cover);
    free(dir);
    return NULL;
  }
  return dir;
}

/* FILE_REQ for t, est bytes as far as this device knows; retry marks the second ask after a
 * mismatch, so the peer counts the track once. */
static mc_status ask_file(mc_session *s, const mc_plan_track *t, int opus, int64_t est, int retry) {
  yyjson_mut_val *root;
  yyjson_mut_doc *doc = new_doc(&root);
  if (!doc) return MC_ERR_NOMEM;
  yyjson_mut_obj_add_strcpy(doc, root, "track", t->track_uid);
  yyjson_mut_obj_add_str(doc, root, "format", opus ? "opus" : "original");
  yyjson_mut_obj_add_int(doc, root, "kbps", opus ? t->format.bitrate_kbps : 0);
  yyjson_mut_obj_add_int(doc, root, "est", est);
  /* A build that can't hold big files (32-bit Android) says so: the peer answers FILE_ERR
   * "too_big" for one, rather than sending it to be dropped. */
  if (mc_max_file_bytes > 0) yyjson_mut_obj_add_int(doc, root, "max", mc_max_file_bytes);
  if (retry) yyjson_mut_obj_add_bool(doc, root, "retry", true);
  return send_doc(s->ch, MC_MSG_FILE_REQ, doc);
}

/* --- Files too big for this build --- */

/* The peer offers track in a file of size bytes, too big for this build to hold (32-bit
 * Android, mc_file_too_big()), at kbps (0 for the original): kept in sync.db's too_big at the
 * track's file_rev, so this device's plan leaves it out from now on (plan.h) and it isn't
 * asked for, counted or reported missing again. Not a finding: the track just isn't for this
 * device, as if its profile didn't select it. */
static void note_too_big(mc_session *s, const char *track, int kbps, int64_t size) {
  mc_log("kithcore: sync: %s from %s is %lld bytes, too big to hold here\n", track, s->peer_uid,
         (long long)size);
  if (s->xfer) s->xfer->too_big = 1;
  sqlite3_stmt *rev = NULL, *add = NULL;
  mc_sync_db *sdb = s->conn->sdb;
  if (sqlite3_prepare_v2(mc_library_db(s->conn->lib), "SELECT file_rev FROM tracks WHERE uid = ?1",
                         -1, &rev, NULL) != SQLITE_OK)
    return;
  sqlite3_bind_text(rev, 1, track, -1, SQLITE_STATIC);
  if (sqlite3_step(rev) == SQLITE_ROW && mc_sync_db_begin_write(sdb) == MC_OK) {
    int ok = sqlite3_prepare_v2(mc_sync_db_handle(sdb),
                                "INSERT OR REPLACE INTO too_big (track_uid, file_rev, kbps, size)"
                                " VALUES (?1, ?2, ?3, ?4)", -1, &add, NULL) == SQLITE_OK;
    if (ok) {
      sqlite3_bind_text(add, 1, track, -1, SQLITE_STATIC);
      sqlite3_bind_value(add, 2, sqlite3_column_value(rev, 0));
      sqlite3_bind_int(add, 3, kbps);
      sqlite3_bind_int64(add, 4, size);
      ok = sqlite3_step(add) == SQLITE_DONE;
    }
    sqlite3_finalize(add);
    if (!ok || mc_sync_db_commit(sdb) != MC_OK) mc_sync_db_rollback(sdb);
  }
  sqlite3_finalize(rev);
}

/* The format t is asked for in, as too_big keeps it. */
static int asked_kbps(const mc_plan_track *t, int opus) {
  return opus && t->format.format == MC_FORMAT_OPUS ? t->format.bitrate_kbps : 0;
}

/* --- Findings (issues.h) --- */

static void note_refused(mc_session *s, const char *track, const char *reason) {
  if (!s->findings) return;
  mc_sync_refusal why = MC_REFUSED_FORMAT;
  if (reason && !strcmp(reason, "io"))
    why = MC_REFUSED_IO;
  else if (reason && !strcmp(reason, "missing"))
    why = MC_REFUSED_MISSING;
  else if (reason && !strcmp(reason, "no_transcode"))
    why = MC_REFUSED_NO_TRANSCODE;
  mc_uid_list_add(&s->findings->refused[why], track);
}

static void note_write_failed(mc_session *s, int err) {
  mc_log("kithcore: sync: couldn't write a file from %s: %s\n", s->peer_uid, strerror(err));
  if (!s->findings) return;
  s->findings->write_failed++;
  snprintf(s->findings->write_error, sizeof s->findings->write_error, "%s", strerror(err));
}

/* Whether the library folder takes a new file: *err says why not. */
static int folder_writable(mc_library *lib, int *err) {
  char *probe = mc_library_abspath(lib, ".kithsong-write-test");
  if (!probe) {
    *err = ENOMEM;
    return 0;
  }
  errno = 0;
  FILE *f = mc_fopen(probe, "wb");
  *err = f ? 0 : (errno ? errno : EACCES);
  if (f) {
    fclose(f);
    mc_remove(probe);
  }
  free(probe);
  return f != NULL;
}

/* The answer to ask_file() for t: FILE_HDR and FILE_DATA into <dest>.part, renamed into
 * place and recorded if the hash matches, or FILE_ERR. *got says how it went, and on GOT_OK
 * *landed is the file's absolute path. The return value is only for errors that end the
 * session. */
static mc_status recv_file(mc_session *s, const mc_plan_track *t, int opus, int *got,
                           char **landed) {
  *got = GOT_FAILED;
  *landed = NULL;
  mc_library *lib = s->conn->lib;
  uint8_t type;
  const unsigned char *payload;
  size_t len;
  uint64_t t0 = mc_mono_ms();
  mc_channel_set_timeout(s->ch, FETCH_WAIT_MS); /* it may be encoding */
  mc_status st = mc_channel_recv(s->ch, &type, &payload, &len);
  mc_channel_set_timeout(s->ch, mc_channel_default_timeout());
  if (st != MC_OK) return st;
  if (type != MC_MSG_FILE_HDR && type != MC_MSG_FILE_ERR) return MC_ERR_FORMAT;
  uint64_t t_hdr = mc_mono_ms();

  /* The header, copied out before the next receive. Answers come in the order asked, so
   * either one must be t's. */
  yyjson_doc *hdr = parse(payload, len);
  if (!hdr) return MC_ERR_FORMAT;
  const char *h_track = obj_str(hdr, "track");
  if (!h_track || strcmp(h_track, t->track_uid) != 0) {
    yyjson_doc_free(hdr);
    return MC_ERR_FORMAT;
  }
  if (type == MC_MSG_FILE_ERR) {
    const char *reason = obj_str(hdr, "reason");
    if (reason && !strcmp(reason, "too_big") && mc_max_file_bytes > 0)
      note_too_big(s, t->track_uid, asked_kbps(t, opus), obj_int(hdr, "size"));
    else
      note_refused(s, t->track_uid, reason);
    yyjson_doc_free(hdr);
    *got = GOT_REFUSED;
    return MC_OK;
  }
  const char *h_file = obj_str(hdr, "file"), *h_format = obj_str(hdr, "format"),
             *h_ext = obj_str(hdr, "ext"), *h_sha = obj_str(hdr, "sha256"),
             *h_source_sha = obj_str(hdr, "source_sha256");
  int64_t size = obj_int(hdr, "size");
  int kbps = (int)obj_int(hdr, "kbps");
  if (size < 0 || size > MAX_FILE_BYTES) {
    yyjson_doc_free(hdr);
    return MC_ERR_FORMAT; /* can't even tell how much follows */
  }
  char file_uid[MC_UID_STRLEN] = "", ext[16] = "", sha[SHA_STRLEN] = "",
       source_sha[SHA_STRLEN] = "";
  int sent_opus = h_format && !strcmp(h_format, "opus");
  int sent_original = h_format && !strcmp(h_format, "original");
  if (is_uid(h_file)) memcpy(file_uid, h_file, MC_UID_STRLEN);
  if (h_ext && strlen(h_ext) < sizeof ext) {
    for (size_t i = 0; h_ext[i]; i++) ext[i] = (char)tolower((unsigned char)h_ext[i]);
    ext[strlen(h_ext)] = '\0';
  }
  if (is_sha(h_sha)) memcpy(sha, h_sha, SHA_STRLEN);
  if (sent_original && is_sha(h_source_sha)) memcpy(source_sha, h_source_sha, SHA_STRLEN);
  yyjson_doc_free(hdr);
  /* An original stands in for Opus when it is lossy and small enough; nothing else does. */
  int accept = file_uid[0] && sha[0] && mc_audio_format_ext(ext) &&
               (sent_original || (opus && sent_opus && kbps == t->format.bitrate_kbps));
  /* Too big for this build, from a peer that didn't heed FILE_REQ's max (an older version):
   * drained and dropped, and not asked for again. */
  if (accept && mc_file_too_big(size)) {
    note_too_big(s, t->track_uid, asked_kbps(t, opus), size);
    accept = 0;
  }

  char *rel = accept ? dest_path(lib, t->track_uid, ext) : NULL;
  char *abs = rel ? mc_library_abspath(lib, rel) : NULL;
  char *part = abs ? join(abs, 0, ".part") : NULL;
  FILE *f = NULL;
  int write_err = 0;
  if (part) {
    char *dir = mc_strdup(abs), *sep = dir ? strrchr(dir, MC_PATH_SEP) : NULL;
    if (sep) *sep = '\0';
    errno = 0;
    if (dir && mc_mkdirs(dir) == MC_OK) f = mc_fopen(part, "wb");
    if (dir && !f) write_err = errno ? errno : EACCES;
    free(dir);
  }
  /* Hash and write on another thread, while this one receives and decrypts. Without a
   * writer (nowhere to put the file) the data is only drained. */
  mc_file_writer *w = NULL;
  if (f && mc_file_writer_start(f, &w) != MC_OK) w = NULL;
  for (int64_t have = 0; have < size;) {
    if ((st = mc_channel_recv(s->ch, &type, &payload, &len)) != MC_OK) break;
    if (type != MC_MSG_FILE_DATA || (int64_t)len > size - have) {
      st = MC_ERR_FORMAT;
      break;
    }
    if (w) mc_file_writer_put(w, payload, len);
    have += (int64_t)len;
    s->bytes_received += (int64_t)len;
    progress_due(s);
  }
  unsigned char digest[32];
  char got_sha[SHA_STRLEN] = "";
  int werr = 0;
  int write_ok = w && mc_file_writer_finish_err(w, digest, &werr);
  if (w && !write_ok) write_err = werr;
  uint64_t t_data = mc_mono_ms();
  if (write_ok) mc_hex(digest, 32, got_sha);
  if (f && fclose(f) != 0 && write_ok) {
    write_ok = 0;
    write_err = errno ? errno : EIO;
  }
  int corrupt = st == MC_OK && mc_transfer_test_corrupt && mc_transfer_test_corrupt(t->track_uid);

  if (st == MC_OK && accept && write_ok && (corrupt || strcmp(got_sha, sha) != 0)) {
    mc_log("kithcore: sync: %s from %s failed its checksum\n", t->track_uid,
            s->peer_uid);
    *got = GOT_MISMATCH;
  } else if (st == MC_OK && !accept) {
    *got = GOT_REFUSED;
  } else if (st == MC_OK && write_ok && (errno = 0, mc_rename(part, abs, 0) != MC_OK)) {
    note_write_failed(s, errno ? errno : EIO);
  } else if (st == MC_OK && write_ok) {
    int64_t fsize = 0, mtime = 0;
    mc_file_info(abs, &fsize, &mtime);
    /* A received original keeps no source_file_uid: it is still an original. */
    if (insert_file(lib, t->track_uid, rel, ext, kbps, fsize, mtime,
                    sent_opus ? file_uid : NULL, s->peer_uid, sha,
                    source_sha[0] ? source_sha : NULL) == MC_OK) {
      *got = GOT_OK;
      s->files_received++;
      *landed = abs;
      abs = NULL;
    } else {
      mc_remove(abs); /* the track went meanwhile, or the database failed */
    }
  }
  if (st == MC_OK && accept && !write_ok && write_err) note_write_failed(s, write_err);
  if (part && mc_file_exists(part)) mc_remove(part);
  if (rel && *got != GOT_OK) prune_dirs(lib, rel);
  mc_sync_trace("recv %s: %lld bytes, wait %llu ms, data %llu ms, finish %llu ms", t->track_uid,
                (long long)size, (unsigned long long)(t_hdr - t0),
                (unsigned long long)(t_data - t_hdr), (unsigned long long)(mc_mono_ms() - t_data));
  free(part);
  free(abs);
  free(rel);
  return st;
}

/* What the peer said about one track. */
typedef struct want {
  const mc_plan_track *t; /* NULL: an original imported here we asked about for reconcile */
  char uid[MC_UID_STRLEN];
  int original, cached, verified;
  int copy;      /* with neither of those: the peer still holds some other file of it */
  int copy_kbps; /* and could send a transcode at this bitrate; else 0 */
  int64_t size; /* of the original, if that's what the peer would send; else 0 */
  int imported; /* this device holds an original of it imported here, in the wrong format */
} want;

/* What a track will come to: the peer's word for it, else the plan's estimate. */
static int64_t want_bytes(const want *w) {
  return w->size > 0 ? w->size : w->t->est_bytes;
}

/* A request awaiting its answer: FILE_REQ for want i (the retry after a mismatch if retry),
 * or with i < 0, COVER_REQ for album, to be saved in dir. */
typedef struct asked {
  int i, retry;
  char album[MC_UID_STRLEN];
  char *dir;
} asked;

static int want_cmp(const void *key, const void *elem) {
  return strcmp(key, ((const want *)elem)->uid);
}

static int want_sort(const void *a, const void *b) {
  return strcmp(((const want *)a)->uid, ((const want *)b)->uid);
}

static int uid_cmp(const void *a, const void *b) {
  return strcmp(a, b);
}

static mc_status ask_have(mc_session *s, want *w, int n, const mc_plan *plan) {
  for (int at = 0; at < n; at += HAVE_CHUNK) {
    int end = at + HAVE_CHUNK < n ? at + HAVE_CHUNK : n;
    yyjson_mut_val *root;
    yyjson_mut_doc *doc = new_doc(&root);
    if (!doc) return MC_ERR_NOMEM;
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    yyjson_mut_obj_add_val(doc, root, "tracks", arr);
    for (int i = at; i < end; i++) yyjson_mut_arr_add_strcpy(doc, arr, w[i].uid);
    yyjson_mut_obj_add_str(doc, root, "format", plan->kbps ? "opus" : "original");
    yyjson_mut_obj_add_int(doc, root, "kbps", plan->kbps);
    mc_status st = send_doc(s->ch, MC_MSG_HAVE_REQ, doc);
    uint8_t type;
    const unsigned char *payload;
    size_t len;
    if (st == MC_OK) st = mc_channel_recv(s->ch, &type, &payload, &len);
    if (st != MC_OK) return st;
    if (type != MC_MSG_HAVE_RESP) return MC_ERR_FORMAT;
    yyjson_doc *resp = parse(payload, len);
    yyjson_val *tracks = resp ? yyjson_obj_get(yyjson_doc_get_root(resp), "tracks") : NULL;
    if (!yyjson_is_arr(tracks)) {
      yyjson_doc_free(resp);
      return MC_ERR_FORMAT;
    }
    size_t idx, max;
    yyjson_val *v;
    yyjson_arr_foreach(tracks, idx, max, v) {
      const char *uid = yyjson_get_str(yyjson_obj_get(v, "uid"));
      /* w is sorted by uid within the whole list, so search the chunk. */
      want *e = uid ? bsearch(uid, w + at, (size_t)(end - at), sizeof *w, want_cmp) : NULL;
      if (!e) continue;
      e->original = yyjson_get_bool(yyjson_obj_get(v, "original"));
      e->cached = yyjson_get_bool(yyjson_obj_get(v, "cached"));
      e->verified = yyjson_get_bool(yyjson_obj_get(v, "verified"));
      e->copy = yyjson_get_bool(yyjson_obj_get(v, "copy"));
      e->copy_kbps = (int)yyjson_get_sint(yyjson_obj_get(v, "copy_kbps"));
      e->size = yyjson_get_sint(yyjson_obj_get(v, "size"));
    }
    yyjson_doc_free(resp);
  }
  return MC_OK;
}

/* Keeps what the peer just said it hasn't of what this device wants, in place of what it said
 * last time, for the waiting tracks and what's missing for good. A row missing only holds a
 * track back from being given up, so a failure here isn't one of the session's. */
static void note_lacks(mc_session *s, const want *w, int n) {
  mc_sync_db *sdb = s->conn->sdb;
  sqlite3 *db = mc_sync_db_handle(sdb);
  if (mc_sync_db_begin_write(sdb) != MC_OK) return;
  sqlite3_stmt *clear = NULL, *add = NULL;
  int ok = sqlite3_prepare_v2(db, "DELETE FROM peer_lacks WHERE device_uid = ?1", -1, &clear,
                              NULL) == SQLITE_OK &&
           sqlite3_prepare_v2(db, "INSERT OR IGNORE INTO peer_lacks (device_uid, track_uid,"
                                  " has_copy, said_ms) VALUES (?1, ?2, ?3, ?4)", -1, &add,
                                  NULL) == SQLITE_OK;
  if (ok) {
    sqlite3_bind_text(clear, 1, s->peer_uid, -1, SQLITE_STATIC);
    ok = sqlite3_step(clear) == SQLITE_DONE;
    sqlite3_bind_text(add, 1, s->peer_uid, -1, SQLITE_STATIC);
    sqlite3_bind_int64(add, 4, (int64_t)mc_wall_ms());
  }
  for (int i = 0; ok && i < n; i++) {
    if (!w[i].t || w[i].original || w[i].cached) continue;
    sqlite3_bind_text(add, 2, w[i].uid, -1, SQLITE_STATIC);
    sqlite3_bind_int(add, 3, w[i].copy);
    ok = sqlite3_step(add) == SQLITE_DONE;
    sqlite3_reset(add);
  }
  sqlite3_finalize(clear);
  sqlite3_finalize(add);
  if (!ok || mc_sync_db_commit(sdb) != MC_OK) mc_sync_db_rollback(sdb);
}

static void add_archived(mc_transfer *x, const char *uid) {
  if (x->narchived == x->archived_cap) {
    int grown = x->archived_cap ? x->archived_cap * 2 : 64;
    void *more = realloc(x->archived, (size_t)grown * sizeof *x->archived);
    if (!more) return;
    x->archived = more;
    x->archived_cap = grown;
  }
  memcpy(x->archived[x->narchived++], uid, MC_UID_STRLEN);
}

/* FILES_PLAN: what this turn is about to ask for, so the peer can show its progress. */
static mc_status send_plan(mc_session *s) {
  yyjson_mut_val *root;
  yyjson_mut_doc *doc = new_doc(&root);
  if (!doc) return MC_ERR_NOMEM;
  yyjson_mut_obj_add_int(doc, root, "files", s->files_total);
  yyjson_mut_obj_add_int(doc, root, "bytes", s->files_bytes);
  return send_doc(s->ch, MC_MSG_FILES_PLAN, doc);
}

/* How a track is fetched. RESCUE: an archive with nothing left of the track takes a member's
 * lossy copy as it is, which is all there is. */
enum { FETCH_SKIP, FETCH_ORIGINAL, FETCH_OPUS, FETCH_RESCUE };

/* Encode-ahead: PREPARE_REQ with this device as the device, for the Opus tracks about to be
 * fetched that the peer has to encode (FETCH_OPUS, not cached), in fetch order, so the peer
 * encodes while it sends. A new message where kbps changes. */
static mc_status send_ahead(mc_session *s, const want *w, const int *how, int n) {
  const char *me = mc_sync_db_device_uid(s->conn->sdb);
  mc_status st = MC_OK;
  for (int at = 0; st == MC_OK && at < n;) {
    while (at < n && (how[at] != FETCH_OPUS || w[at].cached)) at++;
    if (at == n) break;
    int kbps = w[at].t->format.bitrate_kbps;
    yyjson_mut_val *root;
    yyjson_mut_doc *doc = new_doc(&root);
    if (!doc) return MC_ERR_NOMEM;
    yyjson_mut_obj_add_strcpy(doc, root, "device", me);
    yyjson_mut_val *arr = yyjson_mut_arr(doc);
    yyjson_mut_obj_add_val(doc, root, "tracks", arr);
    for (int added = 0; at < n && added < PREPARE_CHUNK; at++) {
      if (how[at] != FETCH_OPUS || w[at].cached) continue;
      if (w[at].t->format.bitrate_kbps != kbps) break;
      yyjson_mut_arr_add_strcpy(doc, arr, w[at].uid);
      added++;
    }
    yyjson_mut_obj_add_int(doc, root, "kbps", kbps);
    st = send_doc(s->ch, MC_MSG_PREPARE_REQ, doc);
  }
  return st;
}

/* The turn's files don't all fit at once. With a budget the plan fits once the files it replaces
 * are gone, which they are when a session ends (reconcile_files), so what fits now is fetched
 * and the rest in the next sessions: first the tracks that have a file here to give up, and only
 * when none are left the others, which could take the room those need. Clears how for what's
 * left out; how many files are left in. */
static int fetch_what_fits(mc_library *lib, const want *w, int *how, int n, int64_t room) {
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(mc_library_db(lib), "SELECT 1 FROM files WHERE track_uid = ?1 LIMIT 1", -1, &stmt,
                         NULL) != SQLITE_OK)
    return 0;
  int *here = calloc((size_t)n + 1, sizeof *here), replacing = 0, in = 0;
  for (int i = 0; here && i < n; i++) {
    if (!how[i]) continue;
    sqlite3_bind_text(stmt, 1, w[i].uid, -1, SQLITE_STATIC);
    here[i] = sqlite3_step(stmt) == SQLITE_ROW;
    sqlite3_reset(stmt);
    replacing += here[i];
  }
  for (int i = 0; here && i < n; i++) {
    if (!how[i]) continue;
    int64_t bytes = want_bytes(&w[i]);
    if (bytes > room || (replacing && !here[i])) {
      how[i] = 0;
      continue;
    }
    room -= bytes;
    in++;
  }
  sqlite3_finalize(stmt);
  free(here);
  return here ? in : 0;
}

/* What w is fetched as, which for a rescue is the copy the peer has (in *rescue). */
static const mc_plan_track *fetched_as(const want *w, int how, mc_plan_track *rescue) {
  if (how != FETCH_RESCUE) return w->t;
  *rescue = *w->t;
  rescue->format.format = MC_FORMAT_OPUS;
  rescue->format.bitrate_kbps = w->copy_kbps;
  return rescue;
}

/* This device's turn as the receiver, with its plan in x. */
static mc_status fetch_missing(mc_session *s, mc_transfer *x) {
  mc_library *lib = s->conn->lib;
  const mc_plan *plan = x->plan;
  want *w = NULL;
  int n = 0, cap = 0;
  mc_status st = MC_OK;
  sqlite3_stmt *satisfied = NULL;

  /* Missing wanted tracks (plan order is uid order). */
  int nreplaced = 0;
  char (*replaced)[MC_UID_STRLEN] = plan->archive ? replaced_here(lib, &nreplaced) : NULL;
  for (int i = 0; i < plan->count && st == MC_OK; i++) {
    if (track_satisfied(lib, &satisfied, &plan->tracks[i]) &&
        !(nreplaced && bsearch(plan->tracks[i].track_uid, replaced, (size_t)nreplaced,
                               sizeof *replaced, uid_cmp)))
      continue;
    if (n == cap) {
      int grown = cap ? cap * 2 : 64;
      want *more = realloc(w, (size_t)grown * sizeof *more);
      if (!more) {
        st = MC_ERR_NOMEM;
        break;
      }
      w = more;
      cap = grown;
    }
    memset(&w[n], 0, sizeof w[n]);
    w[n].t = &plan->tracks[i];
    memcpy(w[n].uid, plan->tracks[i].track_uid, MC_UID_STRLEN);
    n++;
  }
  free(replaced);
  /* With an archive: the originals imported here that reconcile would drop if the archive
   * had them (no longer wanted, or wanted in another format). Merged in, so w stays sorted
   * and unique. */
  int peer_archive = !plan->archive && is_archive(s->conn->sdb, s->peer_uid);
  int nmissing = n;
  if (st == MC_OK && peer_archive) {
    sqlite3_stmt *stmt;
    if (sqlite3_prepare_v2(mc_library_db(lib),
                           "SELECT DISTINCT track_uid, format, bitrate_kbps, size_bytes FROM files"
                           " WHERE source_file_uid IS NULL AND source_peer_uid IS NULL",
                           -1, &stmt, NULL) == SQLITE_OK) {
      while (sqlite3_step(stmt) == SQLITE_ROW) {
        const char *uid = (const char *)sqlite3_column_text(stmt, 0);
        if (!is_uid(uid)) continue;
        const mc_plan_track *t = mc_plan_find(plan, uid);
        if (t && mc_plan_file_satisfies(t, MC_FILE_IMPORTED,
                                        (const char *)sqlite3_column_text(stmt, 1),
                                        sqlite3_column_int(stmt, 2), sqlite3_column_int64(stmt, 3)))
          continue;
        if (t && !track_satisfied(lib, &satisfied, t)) { /* asked about already, as missing */
          want *m = bsearch(uid, w, (size_t)nmissing, sizeof *w, want_cmp);
          if (m) m->imported = 1;
          continue;
        }
        int dup = 0;
        for (int i = 0; i < n && !dup; i++) dup = !w[i].t && !strcmp(w[i].uid, uid);
        if (dup) continue;
        if (n == cap) {
          int grown = cap ? cap * 2 : 64;
          want *more = realloc(w, (size_t)grown * sizeof *more);
          if (!more) break;
          w = more;
          cap = grown;
        }
        memset(&w[n], 0, sizeof w[n]);
        memcpy(w[n].uid, uid, MC_UID_STRLEN);
        n++;
      }
      sqlite3_finalize(stmt);
    }
    if (n) qsort(w, (size_t)n, sizeof *w, want_sort);
  }
  sqlite3_finalize(satisfied);
  if (st == MC_OK && n) st = ask_have(s, w, n, plan);
  if (st == MC_OK) note_lacks(s, w, n);

  transcoder *tc = NULL;
  int ntc = st == MC_OK ? list_transcoders(s, &tc) : 0;
  /* What to fetch, and how. */
  int *how = n ? calloc((size_t)n, sizeof *how) : NULL;
  if (n && !how) st = MC_ERR_NOMEM;
  s->files_total = 0;
  s->files_bytes = 0;
  for (int i = 0; st == MC_OK && i < n; i++) {
    /* Reconcile only looks this up for originals imported here. */
    if (peer_archive && w[i].original && w[i].verified) add_archived(x, w[i].uid);
    if (!w[i].t) continue;
    if (w[i].t->format.format == MC_FORMAT_ORIGINAL) {
      int kbps;
      how[i] = w[i].original ? FETCH_ORIGINAL : FETCH_SKIP;
      if (!w[i].original && plan->archive && w[i].copy_kbps > 0 && !any_copy(lib, w[i].uid, &kbps))
        how[i] = FETCH_RESCUE;
    }
    /* An original imported here goes when this archive has it, so the archive encodes it:
     * the other transcoders may not hold it yet. */
    else if (w[i].cached ||
             (w[i].original && ntc && (w[i].imported || assigned_to_peer(tc, ntc, w[i].uid))))
      how[i] = FETCH_OPUS;
    else if (w[i].original && ntc && s->findings) {
      /* Left to another transcoder, which may be away. */
      int k = assignee(tc, ntc, w[i].uid);
      mc_track_group *g = k > 0 ? mc_track_groups_get(&s->findings->away, tc[k].uid) : NULL;
      if (g) mc_uid_list_add(&g->tracks, w[i].uid);
    }
    /* The original the peer would send is too big for this build: not for this device. */
    if (how[i] && how[i] != FETCH_RESCUE && w[i].size > 0 && mc_file_too_big(w[i].size)) {
      note_too_big(s, w[i].uid, asked_kbps(w[i].t, how[i] == FETCH_OPUS), w[i].size);
      how[i] = FETCH_SKIP;
    }
    s->files_total += how[i] != 0;
    if (how[i]) s->files_bytes += want_bytes(&w[i]);
  }
  if (x->narchived) qsort(x->archived, (size_t)x->narchived, sizeof *x->archived, uid_cmp);
  free(tc);
  /* Nothing is fetched into a folder that can't take it, or a drive it won't fit on. */
  if (st == MC_OK && s->files_total > 0) {
    int err = 0;
    int64_t free_bytes = mc_sync_free_space(lib);
    if (!folder_writable(lib, &err)) {
      mc_log("kithcore: sync: can't write to the library folder: %s\n", strerror(err));
      if (s->findings) {
        s->findings->unwritable = 1;
        snprintf(s->findings->folder_error, sizeof s->findings->folder_error, "%s", strerror(err));
      }
    } else if (free_bytes >= 0 && free_bytes < s->files_bytes + MC_SYNC_FETCH_SLACK && plan->limit_bytes >= 0 &&
               fetch_what_fits(lib, w, how, n, free_bytes - MC_SYNC_FETCH_SLACK) > 0) {
      x->batched = 1;
      s->files_total = 0;
      s->files_bytes = 0;
      for (int i = 0; i < n; i++) {
        s->files_total += how[i] != 0;
        if (how[i]) s->files_bytes += want_bytes(&w[i]);
      }
      mc_log("kithcore: sync: %lld bytes free: fetching %d files that fit now\n", (long long)free_bytes, s->files_total);
    } else if (free_bytes >= 0 && free_bytes < s->files_bytes + MC_SYNC_FETCH_SLACK) {
      mc_log("kithcore: sync: %lld bytes to fetch, %lld free: fetching nothing\n",
             (long long)s->files_bytes, (long long)free_bytes);
      if (s->findings) {
        s->findings->disk_full = 1;
        s->findings->need_tracks = s->files_total;
        s->findings->need_bytes = s->files_bytes;
        s->findings->free_bytes = free_bytes;
      }
      err = -1;
    }
    if (err) {
      memset(how, 0, (size_t)n * sizeof *how);
      s->files_total = 0;
      s->files_bytes = 0;
    }
  }
  if (st == MC_OK && s->files_plan) st = send_plan(s);
  mc_sync_pace_restart(&s->pace);
  progress(s);
  if (st == MC_OK) st = send_ahead(s, w, how, n);

  /* Up to FETCH_AHEAD requests out, q[head] the oldest; the peer answers them in order. Each
   * answer taken frees a slot for at most one new request (a retry or a cover) before more
   * files are asked for, so q never overflows. */
  asked q[FETCH_AHEAD];
  int head = 0, nq = 0;
  for (int next = 0; st == MC_OK;) {
    for (; st == MC_OK && nq < FETCH_AHEAD && next < n; next++) {
      if (!how[next]) continue;
      mc_plan_track rescue;
      st = ask_file(s, fetched_as(&w[next], how[next], &rescue), how[next] >= FETCH_OPUS,
                    want_bytes(&w[next]), 0);
      if (st == MC_OK) q[(head + nq++) % FETCH_AHEAD] = (asked){next, 0, "", NULL};
    }
    if (st != MC_OK || !nq) break;
    asked a = q[head];
    head = (head + 1) % FETCH_AHEAD;
    nq--;
    if (a.i < 0) {
      st = recv_cover(s, a.album, a.dir, NULL);
      free(a.dir);
      continue;
    }
    int got = GOT_FAILED;
    char *landed = NULL;
    int64_t before = s->bytes_received;
    mc_plan_track rescue;
    const mc_plan_track *as = fetched_as(&w[a.i], how[a.i], &rescue);
    int opus = how[a.i] >= FETCH_OPUS;
    st = recv_file(s, as, opus, &got, &landed);
    if (st == MC_OK && got == GOT_MISMATCH && !a.retry) {
      /* Once more, behind what is already asked; this session has only this peer to ask. */
      st = ask_file(s, as, opus, want_bytes(&w[a.i]), 1);
      if (st == MC_OK) q[(head + nq++) % FETCH_AHEAD] = (asked){a.i, 1, "", NULL};
      continue;
    }
    if (st == MC_OK && got == GOT_MISMATCH) s->files_corrupt++;
    sizes_note(&s->fetched_sizes, want_bytes(&w[a.i]),
               got == GOT_OK ? s->bytes_received - before : 0);
    asked c = {-1, 0, "", NULL};
    c.dir = landed ? cover_needed(s, w[a.i].t->track_uid, landed, c.album) : NULL;
    for (int k = 0; c.dir && k < nq; k++) {
      const asked *o = &q[(head + k) % FETCH_AHEAD];
      if (o->i < 0 && !strcmp(o->dir, c.dir)) { /* asked already */
        free(c.dir);
        c.dir = NULL;
      }
    }
    if (c.dir && st == MC_OK) st = ask_cover(s, c.album, NULL);
    if (c.dir && st == MC_OK) q[(head + nq++) % FETCH_AHEAD] = c;
    else free(c.dir);
    free(landed);
    s->files_done++;
    progress(s);
  }
  /* Only after a session error: answers that won't be read. */
  for (; nq; nq--, head = (head + 1) % FETCH_AHEAD) free(q[head].dir);
  free(how);
  free(w);
  return st;
}

/* --- Covers, asking --- */

/* COVER_REQ for album; with sha256, for that image and no other. */
static mc_status ask_cover(mc_session *s, const char *album, const char *sha256) {
  yyjson_mut_val *root;
  yyjson_mut_doc *doc = new_doc(&root);
  if (!doc) return MC_ERR_NOMEM;
  yyjson_mut_obj_add_strcpy(doc, root, "album", album);
  if (sha256) yyjson_mut_obj_add_strcpy(doc, root, "sha256", sha256);
  return send_doc(s->ch, MC_MSG_COVER_REQ, doc);
}

/* The answer to ask_cover(s, album, sha256), saving a good one as dir's cover, in place of any
 * cover there. A peer from before sha256 ignores it and sends what it has, which is dropped. The
 * return value is only for errors that end the session. */
static mc_status recv_cover(mc_session *s, const char *album, const char *dir, const char *sha256) {
  uint8_t type;
  const unsigned char *payload;
  size_t len;
  mc_status st = mc_channel_recv(s->ch, &type, &payload, &len);
  if (st != MC_OK) return st;
  if (type != MC_MSG_COVER_HDR && type != MC_MSG_FILE_ERR) return MC_ERR_FORMAT;
  yyjson_doc *hdr = parse(payload, len);
  if (!hdr) return MC_ERR_FORMAT;
  const char *h_album = obj_str(hdr, "album"), *h_sha = obj_str(hdr, "sha256");
  int64_t size = obj_int(hdr, "size");
  char sha[SHA_STRLEN] = "";
  /* Answers come in the order asked, so either one must be album's. */
  int ok = h_album && !strcmp(h_album, album);
  int none = type == MC_MSG_FILE_ERR;
  ok = ok && (none || (size > 0 && size <= MAX_COVER_BYTES));
  if (ok && is_sha(h_sha)) memcpy(sha, h_sha, SHA_STRLEN);
  yyjson_doc_free(hdr);
  if (!ok) return MC_ERR_FORMAT; /* can't tell how much follows */
  if (none) return MC_OK;

  unsigned char *img = malloc((size_t)size);
  if (!img) return MC_ERR_NOMEM;
  for (int64_t have = 0; have < size;) {
    if ((st = mc_channel_recv(s->ch, &type, &payload, &len)) != MC_OK) break;
    if (type != MC_MSG_FILE_DATA || (int64_t)len > size - have) {
      st = MC_ERR_FORMAT;
      break;
    }
    memcpy(img + have, payload, len);
    have += (int64_t)len;
    s->bytes_received += (int64_t)len;
    progress_due(s);
  }
  if (st == MC_OK) {
    unsigned char digest[32];
    char got[SHA_STRLEN];
    mbedtls_sha256(img, (size_t)size, digest, 0);
    mc_hex(digest, 32, got);
    const char *ext = image_ext(img, (size_t)size); /* from the bytes, not the peer */
    mc_buffer buf = {(char *)img, (size_t)size};
    if (strcmp(got, sha) != 0)
      mc_log("kithcore: sync: the cover of %s from %s failed its checksum\n", album,
              s->peer_uid);
    else if (ext && (!sha256 || !strcmp(got, sha256)) && mc_coverart_replace(dir, &buf, ext) == MC_OK)
      s->covers_received++;
  }
  free(img);
  return st;
}

/* Asks the peer for the cover of each folder here holding files of an album with art
 * (albums.art_hash) but no cover: folders whose files were already here, which cover_needed()
 * doesn't see. A folder with a cover keeps it, unless the user chose another
 * (albums.art_chosen): that image is asked for every session until a peer has it. Only those
 * covers are hashed, so the rest of the library costs no reading. Nothing else is outstanding
 * by now, so requests go one at a time. */
static mc_status fetch_covers(mc_session *s) {
  if (!s->peer_covers) return MC_OK; /* an older peer would end the session */
  mc_library *lib = s->conn->lib;
  sqlite3_stmt *stmt;
  if (sqlite3_prepare_v2(mc_library_db(lib),
                         "SELECT al.uid, f.path, al.art_chosen FROM albums al"
                         " JOIN tracks t ON t.album_uid = al.uid"
                         " JOIN files f ON f.track_uid = t.uid"
                         " WHERE al.art_hash IS NOT NULL"
                         " ORDER BY al.uid, f.path",
                         -1, &stmt, NULL) != SQLITE_OK)
    return MC_ERR_DB;
  typedef struct need {
    char album[MC_UID_STRLEN];
    char chosen[SHA_STRLEN]; /* "" if the user didn't choose it */
    char *dir;
  } need;
  need *ns = NULL;
  int n = 0;
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    const char *album = (const char *)sqlite3_column_text(stmt, 0);
    const char *rel = (const char *)sqlite3_column_text(stmt, 1);
    const char *chosen = (const char *)sqlite3_column_text(stmt, 2);
    char *dir = is_uid(album) && rel ? mc_library_abspath(lib, rel) : NULL;
    char *sep = dir ? strrchr(dir, MC_PATH_SEP) : NULL;
    if (sep) *sep = '\0';
    int dup = 0;
    for (int i = n - 1; sep && i >= 0 && !dup && !strcmp(ns[i].album, album); i--)
      dup = !strcmp(ns[i].dir, dir);
    need *more = sep && !dup ? realloc(ns, (size_t)(n + 1) * sizeof *more) : NULL;
    if (!more) {
      free(dir);
      continue;
    }
    ns = more;
    memcpy(ns[n].album, album, MC_UID_STRLEN);
    ns[n].chosen[0] = '\0';
    if (is_sha(chosen)) memcpy(ns[n].chosen, chosen, SHA_STRLEN);
    ns[n++].dir = dir;
  }
  sqlite3_finalize(stmt);
  mc_status st = MC_OK;
  for (int i = 0; i < n; i++) {
    char *cover = st == MC_OK ? mc_coverart_find(ns[i].dir) : NULL;
    char have[SHA_STRLEN];
    /* With none yet any cover will do; a chosen one takes its place when it comes. */
    const char *sha256 = cover && ns[i].chosen[0] &&
                       (mc_coverart_hash(cover, have) != MC_OK || strcmp(have, ns[i].chosen))
                         ? ns[i].chosen : NULL;
    int ask = st == MC_OK && (!cover || sha256) && mc_file_exists(ns[i].dir);
    if (ask) st = ask_cover(s, ns[i].album, sha256);
    if (ask && st == MC_OK) st = recv_cover(s, ns[i].album, ns[i].dir, sha256);
    free(cover);
    free(ns[i].dir);
  }
  free(ns);
  return st;
}

/* --- PREPARE_REQ, asking --- */

/* For each member that is offline and wants Opus copies, asks the peer to fill its cache if
 * the peer is the best online holder of the originals (by cpu_score), once per change in
 * what that member wants. Not for a member whose own report (sync_status) says it holds its
 * whole set, as planned here: the peer would only encode copies nobody fetches, in the
 * background after the session, over and over once they're more than its cache keeps. */
static mc_status send_prepares(mc_session *s) {
  mc_sync_db *sdb = s->conn->sdb;
  int64_t peer_score;
  if (!transcodes_for_others(sdb, s->peer_uid, &peer_score) || !holds_originals(sdb, s->peer_uid))
    return MC_OK;
  transcoder *tc = NULL;
  int ntc = list_transcoders(s, &tc);
  for (int i = 1; i < ntc; i++)
    if (tc[i].score > peer_score || (tc[i].score == peer_score && strcmp(tc[i].uid, s->peer_uid) < 0)) {
      free(tc);
      return MC_OK; /* someone else should */
    }
  free(tc);

  typedef struct member {
    char uid[MC_UID_STRLEN];
    int64_t free_bytes;
    int64_t complete; /* its sync_status: how many tracks it holds all of; -1 if it lacks some */
  } member;
  member *ms = NULL;
  int n = 0;
  sqlite3_stmt *stmt;
  if (sqlite3_prepare_v2(mc_sync_db_handle(sdb),
                         "SELECT d.uid, c.free_bytes,"
                         " CASE WHEN s.missing = 0 AND s.corrupt = 0 THEN s.expected END"
                         " FROM devices d"
                         " LEFT JOIN capabilities c ON c.device_uid = d.uid"
                         " LEFT JOIN sync_status s ON s.device_uid = d.uid"
                         " WHERE d.removed = 0 AND d.uid <> ?1 AND d.uid <> ?2",
                         -1, &stmt, NULL) != SQLITE_OK)
    return MC_ERR_DB;
  sqlite3_bind_text(stmt, 1, mc_sync_db_device_uid(sdb), -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 2, s->peer_uid, -1, SQLITE_STATIC);
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    const char *uid = (const char *)sqlite3_column_text(stmt, 0);
    if (!is_uid(uid) || mc_sync_peer_online(s->sync, uid)) continue;
    member *more = realloc(ms, (size_t)(n + 1) * sizeof *more);
    if (!more) break;
    ms = more;
    memcpy(ms[n].uid, uid, MC_UID_STRLEN);
    ms[n].free_bytes = sqlite3_column_type(stmt, 1) == SQLITE_NULL ? -1 : sqlite3_column_int64(stmt, 1);
    ms[n].complete = sqlite3_column_type(stmt, 2) == SQLITE_NULL ? -1 : sqlite3_column_int64(stmt, 2);
    n++;
  }
  sqlite3_finalize(stmt);

  mc_status st = MC_OK;
  for (int m = 0; st == MC_OK && m < n; m++) {
    mc_plan *plan = NULL;
    if (mc_plan_compute(sdb, s->conn->lib, ms[m].uid, ms[m].free_bytes, &plan) != MC_OK) continue;
    /* Its report covers the set as it stands (the same count), and it lacks none of it. A set
     * that grew since counts differently, and is asked for as before. */
    if (plan->status == MC_PLAN_OK && ms[m].complete >= 0 && ms[m].complete == plan->count) {
      mc_plan_free(plan);
      continue;
    }
    uint64_t sig = 14695981039346656037u;
    int count = 0;
    if (plan->status == MC_PLAN_OK && plan->kbps) {
      char k[16];
      snprintf(k, sizeof k, "%d", plan->kbps);
      sig = fnv(sig, k);
      for (int i = 0; i < plan->count; i++)
        if (plan->tracks[i].format.format == MC_FORMAT_OPUS) {
          sig = fnv(sig, plan->tracks[i].track_uid);
          count++;
        }
    }
    sig |= 1; /* never 0, which means nothing was asked for */
    if (count && mc_sync_peer_swap_prepared(s->sync, ms[m].uid, sig) != sig) {
      for (int at = 0; st == MC_OK && at < plan->count;) {
        yyjson_mut_val *root;
        yyjson_mut_doc *doc = new_doc(&root);
        if (!doc) {
          st = MC_ERR_NOMEM;
          break;
        }
        yyjson_mut_obj_add_strcpy(doc, root, "device", ms[m].uid);
        yyjson_mut_val *arr = yyjson_mut_arr(doc);
        yyjson_mut_obj_add_val(doc, root, "tracks", arr);
        for (int added = 0; at < plan->count && added < PREPARE_CHUNK; at++)
          if (plan->tracks[at].format.format == MC_FORMAT_OPUS) {
            yyjson_mut_arr_add_strcpy(doc, arr, plan->tracks[at].track_uid);
            added++;
          }
        yyjson_mut_obj_add_int(doc, root, "kbps", plan->kbps);
        st = send_doc(s->ch, MC_MSG_PREPARE_REQ, doc);
      }
    }
    mc_plan_free(plan);
  }
  free(ms);
  return st;
}

/* This side's turn as the receiver. */
static mc_status receive_turn(mc_session *s) {
  mc_transfer *x = s->xfer;
  mc_status st = MC_OK;
  /* A profile its user hasn't chosen yet (just paired) fetches and deletes nothing. */
  if (x && mc_profile_chosen(s->conn->sdb) != 1) x = NULL;
  mc_findings *found = x ? calloc(1, sizeof *found) : NULL;
  if (found) memcpy(found->peer, s->peer_uid, MC_UID_STRLEN);
  s->findings = found;
  /* Another session already fetching skips this turn: its peer may have it all anyway. */
  if (x && !files_try(s->sync)) {
    /* Nothing to report: the files come in the next sync. */
  } else if (x) {
    x->receiving = 1;
    int64_t free_bytes = mc_sync_free_space(s->conn->lib);
    uint64_t t0 = mc_mono_ms();
    if (mc_plan_compute(s->conn->sdb, s->conn->lib, mc_sync_db_device_uid(s->conn->sdb),
                        free_bytes, &x->plan) == MC_OK &&
        x->plan->status == MC_PLAN_OK) {
      mc_sync_trace("receive: plan %llu ms", (unsigned long long)(mc_mono_ms() - t0));
      x->fetched = 1;
      st = fetch_missing(s, x);
      mc_sync_trace("receive: fetched +%llu ms", (unsigned long long)(mc_mono_ms() - t0));
      if (st == MC_OK) st = fetch_covers(s);
    }
    if (st == MC_OK) st = send_prepares(s);
    mc_sync_trace("receive: done +%llu ms", (unsigned long long)(mc_mono_ms() - t0));
  }
  s->findings = NULL;
  /* A turn cut short says nothing new. */
  if (found && st == MC_OK)
    mc_sync_store_findings(s->sync, found);
  else if (found)
    mc_findings_free(found);
  if (st == MC_OK) st = mc_channel_send(s->ch, MC_MSG_FILES_DONE, "{}", 2);
  return st;
}

/* --- Reconcile and verification --- */

typedef struct file_row {
  char uid[MC_UID_STRLEN];
  char track[MC_UID_STRLEN];
  char *path;
  char format[16];
  int bitrate;
  int64_t size, mtime;
  int has_mtime;
  char sha[SHA_STRLEN];
  mc_file_kind kind;
  int stale; /* made from an older file of the track (see the top) */
  int replaced; /* an original imported here, of an older file of the track */
  mc_file_check failed; /* what its file_failed row says, if it has one */
  int64_t failed_size, failed_mtime;
} file_row;

/* Whether r's file is gone or corrupt, so it counts for nothing. */
static int broken(const file_row *r) {
  return r->failed == MC_CHECK_MISSING || r->failed == MC_CHECK_CORRUPT;
}

static void rows_free(file_row *rows, int n) {
  for (int i = 0; i < n; i++) free(rows[i].path);
  free(rows);
}

/* Every files row, by track. */
static mc_status read_files(mc_library *lib, file_row **out, int *count) {
  *out = NULL;
  *count = 0;
  sqlite3_stmt *stmt;
  if (sqlite3_prepare_v2(mc_library_db(lib),
                         "SELECT f.uid, f.track_uid, f.path, f.format, f.bitrate_kbps, f.size_bytes,"
                         " f.mtime_ms, f.sha256, f.source_file_uid, f.source_peer_uid, " STALE_SQL ","
                         " x.state, x.size_bytes, x.mtime_ms, f.file_rev IS NOT t.file_rev"
                         " FROM files f LEFT JOIN tracks t ON t.uid = f.track_uid"
                         " LEFT JOIN file_failed x ON x.file_uid = f.uid"
                         " ORDER BY f.track_uid",
                         -1, &stmt, NULL) != SQLITE_OK)
    return MC_ERR_DB;
  file_row *rows = NULL;
  int n = 0, cap = 0;
  mc_status st = MC_OK;
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    const char *uid = (const char *)sqlite3_column_text(stmt, 0);
    const char *track = (const char *)sqlite3_column_text(stmt, 1);
    const char *path = (const char *)sqlite3_column_text(stmt, 2);
    if (!is_uid(uid) || !is_uid(track) || !path) continue;
    if (n == cap) {
      int grown = cap ? cap * 2 : 256;
      file_row *more = realloc(rows, (size_t)grown * sizeof *more);
      if (!more) {
        st = MC_ERR_NOMEM;
        break;
      }
      rows = more;
      cap = grown;
    }
    file_row *r = &rows[n];
    memset(r, 0, sizeof *r);
    memcpy(r->uid, uid, MC_UID_STRLEN);
    memcpy(r->track, track, MC_UID_STRLEN);
    if (!(r->path = mc_strdup(path))) {
      st = MC_ERR_NOMEM;
      break;
    }
    n++;
    const char *format = (const char *)sqlite3_column_text(stmt, 3);
    snprintf(r->format, sizeof r->format, "%s", format ? format : "");
    r->bitrate = sqlite3_column_int(stmt, 4);
    r->size = sqlite3_column_int64(stmt, 5);
    r->has_mtime = sqlite3_column_type(stmt, 6) != SQLITE_NULL;
    r->mtime = sqlite3_column_int64(stmt, 6);
    const char *sha = (const char *)sqlite3_column_text(stmt, 7);
    if (is_sha(sha)) memcpy(r->sha, sha, SHA_STRLEN);
    r->kind = mc_plan_file_kind((const char *)sqlite3_column_text(stmt, 8),
                                (const char *)sqlite3_column_text(stmt, 9));
    r->stale = sqlite3_column_int(stmt, 10);
    r->failed = (mc_file_check)sqlite3_column_int(stmt, 11);
    r->failed_size = sqlite3_column_int64(stmt, 12);
    r->failed_mtime = sqlite3_column_int64(stmt, 13);
    r->replaced = r->kind == MC_FILE_IMPORTED && sqlite3_column_int(stmt, 14);
  }
  sqlite3_finalize(stmt);
  if (st != MC_OK) {
    rows_free(rows, n);
    return st;
  }
  *out = rows;
  *count = n;
  return MC_OK;
}

/* An original imported here, among files f. */
#define IMPORTED(f) f ".source_file_uid IS NULL AND " f ".source_peer_uid IS NULL"
/* What a delete of the track needs to be restored, for those of the files f it selects. */
#define NOTE_RECORDS \
  " INSERT OR IGNORE INTO dropped_records (path, sha256, rows)" \
  " SELECT f.path, f.sha256, mc_delete_record(f.track_uid, f.uid) FROM files f WHERE " IMPORTED("f")

/* Files rows deleted during the library exchange are noted in dropped_files and
 * dropped_records, by temp triggers, so only this connection's writes. The tables are the
 * library's own: a note commits or rolls back with the delete it's of, and outlives an app
 * that stops before the session ends (see mc_transfer_drop_left()). A delete arrives parents
 * first, so originals imported here have their records (library/delete_internal.h) noted
 * before their artist or album goes; a track that outlives those has its record dropped by
 * drop_deleted_tracks(). */
static const char k_watch_sql[] =
  "CREATE TEMP TRIGGER IF NOT EXISTS sync_files_dropped AFTER DELETE ON main.files BEGIN"
  " INSERT INTO dropped_files (path, track_uid, original, size_bytes, mtime_ms)"
  " VALUES (old.path, old.track_uid, " IMPORTED("old") ", old.size_bytes, old.mtime_ms);"
  " END;"
  "CREATE TEMP TRIGGER IF NOT EXISTS sync_track_dropped BEFORE DELETE ON main.tracks BEGIN"
  NOTE_RECORDS " AND f.track_uid = old.uid;"
  " END;"
  "CREATE TEMP TRIGGER IF NOT EXISTS sync_album_dropped BEFORE DELETE ON main.albums BEGIN"
  NOTE_RECORDS " AND f.track_uid IN (SELECT uid FROM tracks WHERE album_uid = old.uid);"
  " END;"
  "CREATE TEMP TRIGGER IF NOT EXISTS sync_artist_dropped BEFORE DELETE ON main.artists BEGIN"
  NOTE_RECORDS " AND f.track_uid IN (SELECT t.uid FROM tracks t WHERE t.artist_uid = old.uid"
  "  OR t.uid IN (SELECT track_uid FROM track_artists WHERE artist_uid = old.uid)"
  "  OR t.album_uid IN (SELECT uid FROM albums WHERE artist_uid = old.uid"
  "   UNION SELECT album_uid FROM album_artists WHERE artist_uid = old.uid));"
  " END;";
static const char k_unwatch_sql[] =
  "DROP TRIGGER IF EXISTS temp.sync_files_dropped;"
  "DROP TRIGGER IF EXISTS temp.sync_track_dropped;"
  "DROP TRIGGER IF EXISTS temp.sync_album_dropped;"
  "DROP TRIGGER IF EXISTS temp.sync_artist_dropped;";

/* A path noted in dropped_files. */
typedef struct dropped {
  char *path, *sha, *record;
  int64_t last; /* its newest note's rowid */
  int64_t size, mtime;
  int original, stamped; /* stamped: the row had a size and time */
  int wanted;            /* a files row has the path again, or the track is still here */
} dropped;

static void dropped_free(dropped *d, int n) {
  for (int i = 0; i < n; i++) {
    free(d[i].path);
    free(d[i].sha);
    free(d[i].record);
  }
  free(d);
}

static mc_status read_dropped(mc_library *lib, dropped **out, int *count) {
  *out = NULL;
  *count = 0;
  sqlite3_stmt *stmt;
  /* With a lone max(), the other columns are those of the newest note. */
  if (sqlite3_prepare_v2(mc_library_db(lib),
                         "SELECT d.path, max(d.rowid), d.size_bytes, d.mtime_ms, d.original,"
                         " EXISTS (SELECT 1 FROM files f WHERE f.path = d.path)"
                         " OR EXISTS (SELECT 1 FROM tracks t WHERE t.uid = d.track_uid),"
                         " (SELECT r.sha256 FROM dropped_records r WHERE r.path = d.path),"
                         " (SELECT r.rows FROM dropped_records r WHERE r.path = d.path)"
                         " FROM dropped_files d GROUP BY d.path",
                         -1, &stmt, NULL) != SQLITE_OK)
    return MC_ERR_DB;
  dropped *all = NULL;
  int n = 0, cap = 0, rc;
  mc_status st = MC_OK;
  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    if (n == cap) {
      int grown = cap ? cap * 2 : 64;
      dropped *more = realloc(all, (size_t)grown * sizeof *more);
      if (!more) {
        st = MC_ERR_NOMEM;
        break;
      }
      all = more;
      cap = grown;
    }
    const char *path = (const char *)sqlite3_column_text(stmt, 0);
    const char *sha = (const char *)sqlite3_column_text(stmt, 6);
    const char *record = (const char *)sqlite3_column_text(stmt, 7);
    dropped *d = &all[n++];
    memset(d, 0, sizeof *d);
    d->path = path ? mc_strdup(path) : NULL;
    d->sha = sha ? mc_strdup(sha) : NULL;
    d->record = record ? mc_strdup(record) : NULL;
    d->last = sqlite3_column_int64(stmt, 1);
    d->size = sqlite3_column_int64(stmt, 2);
    d->mtime = sqlite3_column_int64(stmt, 3);
    d->stamped = sqlite3_column_type(stmt, 2) != SQLITE_NULL && sqlite3_column_type(stmt, 3) != SQLITE_NULL;
    d->original = sqlite3_column_int(stmt, 4);
    d->wanted = sqlite3_column_int(stmt, 5);
    if (!d->path || (sha && !d->sha) || (record && !d->record)) {
      st = MC_ERR_NOMEM;
      break;
    }
  }
  if (st == MC_OK && rc != SQLITE_DONE) st = MC_ERR_DB;
  sqlite3_finalize(stmt);
  if (st != MC_OK) {
    dropped_free(all, n);
    return st;
  }
  *out = all;
  *count = n;
  return MC_OK;
}

/* Forgets the notes of those of d that are dealt with (path set to NULL: it isn't). */
static void forget_dropped(mc_library *lib, const dropped *d, int n) {
  if (mc_library_begin_write(lib) != MC_OK) return; /* looked at again next time */
  sqlite3_stmt *stmt = NULL;
  int ok = sqlite3_prepare_v2(mc_library_db(lib),
                              "DELETE FROM dropped_files WHERE path = ?1 AND rowid <= ?2", -1,
                              &stmt, NULL) == SQLITE_OK;
  for (int i = 0; ok && i < n; i++) {
    if (!d[i].path) continue;
    sqlite3_bind_text(stmt, 1, d[i].path, -1, SQLITE_STATIC);
    sqlite3_bind_int64(stmt, 2, d[i].last);
    ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_reset(stmt);
  }
  sqlite3_finalize(stmt);
  ok = ok && sqlite3_exec(mc_library_db(lib),
                          "DELETE FROM dropped_records WHERE path NOT IN (SELECT path FROM dropped_files)",
                          NULL, NULL, NULL) == SQLITE_OK;
  if (!ok || mc_library_commit(lib) != MC_OK) mc_library_rollback(lib);
}

/* Removes the files of tracks the exchange deleted (another device deleted them, see
 * kithcore/delete.h), and gives how many. Originals imported here go to the trash, unless
 * there's none, with a record so they can be got back from it as after a delete here; files
 * received from peers are simply removed. left: the notes are an earlier session's, so a file
 * that isn't as its row had it is someone else's by now and stays. One that can't be removed
 * keeps its note for the next time. may_go (may be NULL) is asked before each. */
static int drop_deleted_tracks(mc_library *lib, const char *config_dir, int left,
                               int (*may_go)(void *user), void *user) {
  dropped *d;
  int n, removed = 0;
  if (read_dropped(lib, &d, &n) != MC_OK) {
    mc_log("kithcore: sync: can't read which deleted tracks' files to remove\n");
    return 0;
  }
  sqlite3 *store = NULL;
  for (int i = 0; i < n; i++) {
    int done = 1;
    char *abs = d[i].wanted ? NULL : deletable_path(lib, d[i].path);
    int64_t size = 0, mtime = 0;
    if (abs && mc_file_info(abs, &size, &mtime) == MC_OK &&
        (!left || (d[i].stamped && size == d[i].size && mtime == d[i].mtime))) {
      if (may_go && !may_go(user)) {
        done = 0;
      } else {
        int trashed = d[i].original && mc_transfer_trash(abs) == MC_OK;
        done = trashed || mc_remove(abs) == MC_OK;
        if (done) {
          removed++;
          prune_dirs(lib, d[i].path);
        } else {
          mc_log("kithcore: sync: couldn't remove %s; trying again later\n", d[i].path);
        }
        if (trashed && d[i].record) {
          if (!store) store = mc_delete_records_open(config_dir);
          if (!store || mc_delete_save_record(store, lib, abs, d[i].path, size, mtime, d[i].sha, d[i].record) != MC_OK)
            mc_log("kithcore: sync: couldn't save how to restore %s\n", d[i].path);
        }
      }
    }
    free(abs);
    if (!done) {
      free(d[i].path);
      d[i].path = NULL;
    }
  }
  mc_delete_records_close(store);
  if (n) forget_dropped(lib, d, n);
  dropped_free(d, n);
  return removed;
}

int mc_transfer_drop_left(mc_library *lib, const char *config_dir, int (*may_go)(void *user),
                          void *user) {
  int n = drop_deleted_tracks(lib, config_dir, 1, may_go, user);
  if (n) mc_log("kithcore: sync: removed %d files of deleted tracks an earlier sync left\n", n);
  return n;
}

static int archived(const mc_transfer *x, const char *track) {
  return x->narchived &&
         bsearch(track, x->archived, (size_t)x->narchived, sizeof *x->archived, uid_cmp) != NULL;
}

/* Whether path is name with " (<n>)" before its extension, as dest_path() makes it. */
static int numbered_copy(const char *path, const char *name) {
  const char *slash = strrchr(name, '/'), *dot = strrchr(name, '.');
  size_t base = dot && (!slash || dot > slash) ? (size_t)(dot - name) : strlen(name);
  if (strncmp(path, name, base) || strncmp(path + base, " (", 2)) return 0;
  const char *p = path + base + 2;
  size_t digits = strspn(p, "0123456789");
  return digits && p[digits] == ')' && !strcmp(p + digits + 1, name + base);
}

/* Files row r moves to rel, a name no file has. */
static void move_file(mc_library *lib, file_row *r, const char *rel) {
  char *to = deletable_path(lib, rel), *from = deletable_path(lib, r->path), *path = mc_strdup(rel);
  sqlite3_stmt *stmt = NULL;
  if (to && from && path && !path_taken(lib, rel) && mc_library_begin_write(lib) == MC_OK) {
    mc_status st = MC_ERR_DB;
    if (sqlite3_prepare_v2(mc_library_db(lib), "UPDATE files SET path = ?2 WHERE uid = ?1", -1,
                           &stmt, NULL) == SQLITE_OK) {
      sqlite3_bind_text(stmt, 1, r->uid, -1, SQLITE_STATIC);
      sqlite3_bind_text(stmt, 2, rel, -1, SQLITE_STATIC);
      if (sqlite3_step(stmt) == SQLITE_DONE) st = mc_rename(from, to, 0);
      sqlite3_finalize(stmt);
    }
    if (st == MC_OK) st = mc_library_commit(lib);
    if (st != MC_OK) {
      mc_library_rollback(lib);
    } else {
      free(r->path);
      r->path = path;
      path = NULL;
    }
  }
  free(to);
  free(from);
  free(path);
}

/* Drops row r of rows, those of its track. If it was stale or broken, a copy that replaced it
 * found the name taken and landed as "<name> (2).<ext>", and takes the name now. */
static void drop_row(mc_session *s, file_row *rows, int n, file_row *r) {
  mc_library *lib = s->conn->lib;
  if (drop_file(lib, r->uid, r->path) != MC_OK) return;
  s->files_deleted++;
  for (int j = 0; (r->stale || broken(r)) && j < n; j++) {
    if (rows[j].stale || rows[j].kind == MC_FILE_IMPORTED || !numbered_copy(rows[j].path, r->path))
      continue;
    move_file(lib, &rows[j], r->path);
    break;
  }
}

/* An original noted as missing or corrupt (take_check()) goes once a good copy in the format
 * wanted is here. Before that it stays, in case it's only away, and says so on the card. */
static void replace_failed(mc_session *s, mc_transfer *x) {
  file_row *rows;
  int n;
  if (read_files(s->conn->lib, &rows, &n) != MC_OK) return;
  for (int i = 0; i < n;) {
    int end = i, good = 0;
    while (end < n && !strcmp(rows[end].track, rows[i].track)) end++;
    const mc_plan_track *t = mc_plan_find(x->plan, rows[i].track);
    for (int j = i; t && j < end; j++)
      good |= !rows[j].stale && !broken(&rows[j]) &&
              mc_plan_file_satisfies(t, rows[j].kind, rows[j].format, rows[j].bitrate, rows[j].size);
    for (int j = i; good && j < end; j++)
      if (broken(&rows[j])) drop_row(s, &rows[i], end - i, &rows[j]);
    i = end;
  }
  rows_free(rows, n);
}

/* Files of tracks no longer wanted, in the wrong format, or stale go. A wrong-format or
 * stale copy stays while the track has no good copy yet, so it stays playable; an original
 * imported here stays until an archive holds a verified copy. */
static void reconcile_files(mc_session *s, mc_transfer *x) {
  mc_library *lib = s->conn->lib;
  file_row *rows;
  int n;
  if (read_files(lib, &rows, &n) != MC_OK) return;
  for (int i = 0; i < n;) {
    int end = i;
    while (end < n && !strcmp(rows[end].track, rows[i].track)) end++;
    const mc_plan_track *t = mc_plan_find(x->plan, rows[i].track);
    int satisfied = 0;
    for (int j = i; t && j < end; j++)
      satisfied |= !rows[j].stale && !broken(&rows[j]) &&
                   mc_plan_file_satisfies(t, rows[j].kind, rows[j].format, rows[j].bitrate,
                                          rows[j].size);
    for (int j = i; j < end; j++) {
      file_row *r = &rows[j];
      if (t && (!satisfied ||
                (!r->stale && mc_plan_file_satisfies(t, r->kind, r->format, r->bitrate, r->size))))
        continue;
      if (r->kind == MC_FILE_IMPORTED && !archived(x, r->track)) continue;
      drop_row(s, &rows[i], end - i, r);
    }
    i = end;
  }
  rows_free(rows, n);
}

/* An archive keeps everything, except a stale copy once the track's current original has
 * arrived: that's the same track, replaced by a better file. Its own original goes then too,
 * to the trash, as a file swapped out by an import here does. */
static void drop_stale_on_archive(mc_session *s) {
  mc_library *lib = s->conn->lib;
  file_row *rows;
  int n;
  if (read_files(lib, &rows, &n) != MC_OK) return;
  for (int i = 0; i < n;) {
    int end = i, current = 0;
    while (end < n && !strcmp(rows[end].track, rows[i].track)) end++;
    for (int j = i; j < end; j++) {
      rows[j].stale |= rows[j].replaced;
      current |= !rows[j].stale && !broken(&rows[j]) && rows[j].kind != MC_FILE_TRANSCODE;
    }
    for (int j = i; current && j < end; j++) {
      if (!rows[j].stale) continue;
      char *abs = rows[j].replaced ? deletable_path(lib, rows[j].path) : NULL;
      if (abs && mc_file_exists(abs) && mc_transfer_trash(abs) != MC_OK)
        mc_log("kithcore: sync: couldn't move %s to the trash\n", abs);
      free(abs);
      drop_row(s, &rows[i], end - i, &rows[j]);
    }
    i = end;
  }
  rows_free(rows, n);
}

/* The sweep (orphans.h). Only after a session that went all the way: a track that failed its
 * checksum means this device's picture of its files isn't the whole one yet. */
static int session_stopping(void *user) {
  return mc_sync_is_stopping(user);
}

/* How many unknown files the latest sweep left in the library folder. */
static void note_unknown(mc_sync_db *sdb, int count) {
  sqlite3_stmt *stmt;
  if (mc_sync_db_begin_write(sdb) != MC_OK) return;
  int ok = sqlite3_prepare_v2(mc_sync_db_handle(sdb), "UPDATE local SET unknown_files = ?1", -1,
                              &stmt, NULL) == SQLITE_OK;
  if (ok) {
    sqlite3_bind_int(stmt, 1, count);
    ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
  }
  if (!ok || mc_sync_db_commit(sdb) != MC_OK) mc_sync_db_rollback(sdb);
}

static void sweep_orphans(mc_session *s, int archive) {
  if (s->files_corrupt) {
    mc_log("kithcore: orphans: not sweeping: %d files failed their checksum\n",
            s->files_corrupt);
    return;
  }
  /* Only Android's archive only reports: desktops move rather than delete (orphans.h). */
  mc_orphans_args a = {s->conn->lib, s->sync->config_dir,
                       mc_orphans_permanent && MC_ORPHANS_ARCHIVE_ONLY_REPORTS && archive, 1,
                       session_stopping, s->sync, NULL, 0};
  mc_orphans_result r;
  memset(&r, 0, sizeof r);
  mc_status st = mc_orphans_sweep(&a, &r);
  s->files_unknown += r.orphans;
  if (mc_orphans_permanent) s->files_deleted += r.removed;
  /* The card shows what an archive's sweep left where it was, music to offer aside: all it
   * would have moved when it refused (MC_ERR_INVALID_ARG: it judged, and refused), else what
   * it couldn't, or on Android everything it only reported. */
  int left = st == MC_ERR_INVALID_ARG || a.report_only ? r.orphans - r.music : r.failed;
  if (st == MC_OK || st == MC_ERR_INVALID_ARG) note_unknown(s->conn->sdb, archive ? left : 0);
}

/* Runs sql, an UPDATE of a file's row, with ?1 uid and ?2 text if it isn't NULL, else number. */
static void set_file(mc_library *lib, const char *uid, const char *sql, const char *text,
                     int64_t number) {
  if (mc_library_begin_write(lib) != MC_OK) return;
  sqlite3_stmt *stmt;
  int done = 0;
  if (sqlite3_prepare_v2(mc_library_db(lib), sql, -1, &stmt, NULL) == SQLITE_OK) {
    sqlite3_bind_text(stmt, 1, uid, -1, SQLITE_STATIC);
    if (text) sqlite3_bind_text(stmt, 2, text, -1, SQLITE_STATIC);
    else sqlite3_bind_int64(stmt, 2, number);
    done = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
  }
  if (done) mc_library_commit(lib);
  else mc_library_rollback(lib);
}

/* What r's file is like now, or -1 if stop said to give up. A deep check also reads it: it
 * records the hash of a file with none, and a file whose time alone changed and whose hash
 * didn't was only touched, so its row takes the time. A hash that differs only says corrupt
 * where the size and time say nobody wrote to the file: bytes that changed with them may be
 * the user's own edit. */
static int check_file(mc_library *lib, const file_row *r, int deep, int (*stop)(void *), void *user) {
  char *abs = mc_library_abspath(lib, r->path);
  int64_t size = 0, mtime = 0;
  int state = MC_CHECK_MISSING;
  if (abs && mc_file_info(abs, &size, &mtime) == MC_OK) {
    int same_time = !r->has_mtime || mtime == r->mtime;
    char sha[SHA_STRLEN];
    state = size == r->size && same_time ? MC_CHECK_OK : MC_CHECK_CHANGED;
    if (deep && size == r->size && (same_time || r->sha[0])) {
      mc_status st = hash_file_until(abs, sha, stop, user);
      int64_t size_after = 0, mtime_after = 0;
      if (st == MC_ERR_CANCELLED) {
        state = -1;
      } else if (st != MC_OK || mc_file_info(abs, &size_after, &mtime_after) != MC_OK ||
                 size_after != size || mtime_after != mtime) {
        state = MC_CHECK_CHANGED; /* unreadable, or written to while it was read */
      } else if (!r->sha[0]) {
        set_file(lib, r->uid, "UPDATE files SET sha256 = ?2 WHERE uid = ?1", sha, 0);
      } else if (strcmp(sha, r->sha) != 0) {
        state = same_time ? MC_CHECK_CORRUPT : MC_CHECK_CHANGED;
      } else if (!same_time) {
        set_file(lib, r->uid, "UPDATE files SET mtime_ms = ?2 WHERE uid = ?1", NULL, mtime);
        state = MC_CHECK_OK;
      }
    }
  }
  free(abs);
  return state;
}

/* Notes what a check of r found in file_failed. */
static void note_check(mc_library *lib, const file_row *r, int state) {
  if (mc_library_begin_write(lib) != MC_OK) return;
  sqlite3_stmt *stmt;
  int done = 0;
  if (sqlite3_prepare_v2(mc_library_db(lib),
                         state == MC_CHECK_OK
                           ? "DELETE FROM file_failed WHERE file_uid = ?1"
                           : "INSERT OR REPLACE INTO file_failed (file_uid, state, size_bytes,"
                             " mtime_ms) VALUES (?1, ?2, ?3, ?4)",
                         -1, &stmt, NULL) == SQLITE_OK) {
    sqlite3_bind_text(stmt, 1, r->uid, -1, SQLITE_STATIC);
    if (state != MC_CHECK_OK) {
      sqlite3_bind_int(stmt, 2, state);
      sqlite3_bind_int64(stmt, 3, r->size);
      sqlite3_bind_int64(stmt, 4, r->mtime);
    }
    done = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
  }
  if (done) mc_library_commit(lib);
  else mc_library_rollback(lib);
}

/* As check_file(), but on an archive an original from a peer is judged by its hash even where
 * its size or time changed: one only touched is fine, and one that differs is corrupt, as it's
 * the peer's file that is wanted, not an edit of it. */
static int check_row(mc_library *lib, const file_row *r, int deep, int archive,
                     int (*stop)(void *), void *user) {
  int state = check_file(lib, r, deep, stop, user);
  if (state != MC_CHECK_CHANGED || !archive || r->kind != MC_FILE_RECEIVED || !r->sha[0])
    return state;
  if (!deep) {
    /* Not read again at every session once it's known. */
    if (r->failed == MC_CHECK_CORRUPT && r->failed_size == r->size && r->failed_mtime == r->mtime)
      return MC_CHECK_CORRUPT;
    state = check_file(lib, r, 1, stop, user);
  }
  return state == MC_CHECK_CHANGED ? MC_CHECK_CORRUPT : state;
}

/* Acts on what a check of r found. Failed copies from peers are deleted with their rows so
 * they're fetched again. Failed originals imported here are only noted, and so are all those of
 * an archive: the device that imported one deletes its own once the archive has it, so there
 * may be no other. */
static void take_check(mc_library *lib, const file_row *r, int deep, int archive, int state,
                       mc_verify_result *res) {
  /* A fast check can't see corruption: what a deep one found stands while the row is the one it
   * found it in. */
  if (state == MC_CHECK_OK && !deep && r->failed == MC_CHECK_CORRUPT &&
      r->failed_size == r->size && r->failed_mtime == r->mtime)
    state = MC_CHECK_CORRUPT;
  res->checked++;
  if (state == MC_CHECK_OK) {
    res->ok++;
    if (r->failed) note_check(lib, r, state);
    return;
  }
  res->failed++;
  mc_log("kithcore: sync: %s failed its %s check\n", r->path, deep ? "deep" : "fast");
  if (r->kind != MC_FILE_IMPORTED && !(archive && r->kind == MC_FILE_RECEIVED)) {
    if (drop_file(lib, r->uid, r->path) == MC_OK) res->deleted++;
  } else if ((int)r->failed != state || r->failed_size != r->size || r->failed_mtime != r->mtime) {
    note_check(lib, r, state);
  }
}

/* Before a session: a file noted missing or changed that's back as its row says is taken off the
 * list, so the session doesn't fetch it or tell a member it hasn't got it. A corrupt one takes a
 * deep check to clear. */
static void forgive_returned(mc_library *lib) {
  sqlite3_stmt *stmt;
  if (sqlite3_prepare_v2(mc_library_db(lib),
                         "SELECT f.uid, f.path, f.size_bytes, f.mtime_ms FROM file_failed x"
                         " JOIN files f ON f.uid = x.file_uid WHERE x.state <> 3",
                         -1, &stmt, NULL) != SQLITE_OK)
    return;
  file_row *back = NULL;
  int n = 0;
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    const char *uid = (const char *)sqlite3_column_text(stmt, 0);
    const char *path = (const char *)sqlite3_column_text(stmt, 1);
    file_row r;
    memset(&r, 0, sizeof r);
    if (!is_uid(uid) || !path) continue;
    memcpy(r.uid, uid, MC_UID_STRLEN);
    r.path = (char *)path;
    r.size = sqlite3_column_int64(stmt, 2);
    r.has_mtime = sqlite3_column_type(stmt, 3) != SQLITE_NULL;
    r.mtime = sqlite3_column_int64(stmt, 3);
    if (check_file(lib, &r, 0, NULL, NULL) != MC_CHECK_OK) continue;
    file_row *more = realloc(back, (size_t)(n + 1) * sizeof *more);
    if (!more) break;
    back = more;
    back[n++] = r;
  }
  sqlite3_finalize(stmt);
  for (int i = 0; i < n; i++) note_check(lib, &back[i], MC_CHECK_OK);
  free(back);
}

/* Checks every file, unless the sync is stopped meanwhile: then 0. */
static int verify_files(mc_sync *sync, mc_sync_conn *c, int deep, mc_verify_result *res) {
  memset(res, 0, sizeof *res);
  file_row *rows;
  int n, state = MC_CHECK_OK, archive = is_archive(c->sdb, mc_sync_db_device_uid(c->sdb));
  if (read_files(c->lib, &rows, &n) != MC_OK) return 1;
  for (int i = 0; i < n && state >= 0; i++) {
    state = session_stopping(sync) ? -1
                                   : check_row(c->lib, &rows[i], deep, archive, session_stopping, sync);
    if (state >= 0) take_check(c->lib, &rows[i], deep, archive, state, res);
  }
  rows_free(rows, n);
  return state >= 0;
}

typedef struct mc_sync_status_row status_row;

/* This device's sync_status from plan and what it holds now. *latest_ms: the wall time of
 * the library's latest change. */
static void compute_status(mc_library *lib, const mc_plan *plan, int corrupt, status_row *v,
                           int64_t *latest_ms) {
  memset(v, 0, sizeof *v);
  v->verified_ms = (int64_t)mc_wall_ms();
  v->expected = plan->count;
  sqlite3_stmt *satisfied = NULL;
  for (int i = 0; i < plan->count; i++)
    v->ok += track_satisfied(lib, &satisfied, &plan->tracks[i]);
  sqlite3_finalize(satisfied);
  v->corrupt = corrupt < v->expected - v->ok ? corrupt : v->expected - v->ok;
  v->missing = v->expected - v->ok - v->corrupt;
  *latest_ms = 0;
  sqlite3_stmt *stmt;
  if (sqlite3_prepare_v2(mc_library_db(lib),
                         "SELECT sum(size_bytes), (SELECT max(hlc) FROM changelog) FROM files", -1,
                         &stmt, NULL) == SQLITE_OK) {
    if (sqlite3_step(stmt) == SQLITE_ROW) {
      v->bytes = sqlite3_column_int64(stmt, 0);
      *latest_ms = (int64_t)((uint64_t)sqlite3_column_int64(stmt, 1) >> 16); /* its wall ms */
    }
    sqlite3_finalize(stmt);
  }
}

/* Whether v should be written: there's no row yet or a count changed, or with refresh
 * (mc_sync_verify()) also when the stored check is older than the library's latest change.
 * Writing only on change keeps an idle group from logging a row every session. */
static int status_due(mc_sync_db *sdb, const status_row *v, int refresh, int64_t latest_ms) {
  sqlite3_stmt *stmt;
  int due = 1;
  if (sqlite3_prepare_v2(mc_sync_db_handle(sdb),
                         "SELECT verified_ms, expected, ok, missing, corrupt, bytes FROM sync_status"
                         " WHERE device_uid = ?1",
                         -1, &stmt, NULL) != SQLITE_OK)
    return 1;
  sqlite3_bind_text(stmt, 1, mc_sync_db_device_uid(sdb), -1, SQLITE_STATIC);
  if (sqlite3_step(stmt) == SQLITE_ROW) {
    int changed = sqlite3_column_int64(stmt, 1) != v->expected ||
                  sqlite3_column_int64(stmt, 2) != v->ok ||
                  sqlite3_column_int64(stmt, 3) != v->missing ||
                  sqlite3_column_int64(stmt, 4) != v->corrupt ||
                  sqlite3_column_int64(stmt, 5) != v->bytes;
    due = changed || (refresh && sqlite3_column_int64(stmt, 0) < latest_ms);
  }
  sqlite3_finalize(stmt);
  return due;
}

static mc_status store_status(mc_sync_db *sdb, const status_row *v) {
  sqlite3 *db = mc_sync_db_handle(sdb);
  sqlite3_stmt *stmt;
  mc_status st = mc_sync_db_begin_write(sdb);
  if (st != MC_OK) return st;
  st = MC_ERR_DB;
  if (sqlite3_prepare_v2(db,
                         "INSERT INTO sync_status (device_uid, verified_ms, expected, ok, missing,"
                         " corrupt, bytes) VALUES (?1, ?2, ?3, ?4, ?5, ?6, ?7)"
                         " ON CONFLICT (device_uid) DO UPDATE SET verified_ms = excluded.verified_ms,"
                         " expected = excluded.expected, ok = excluded.ok,"
                         " missing = excluded.missing, corrupt = excluded.corrupt,"
                         " bytes = excluded.bytes",
                         -1, &stmt, NULL) == SQLITE_OK) {
    sqlite3_bind_text(stmt, 1, mc_sync_db_device_uid(sdb), -1, SQLITE_STATIC);
    sqlite3_bind_int64(stmt, 2, v->verified_ms);
    sqlite3_bind_int64(stmt, 3, v->expected);
    sqlite3_bind_int64(stmt, 4, v->ok);
    sqlite3_bind_int64(stmt, 5, v->missing);
    sqlite3_bind_int64(stmt, 6, v->corrupt);
    sqlite3_bind_int64(stmt, 7, v->bytes);
    if (sqlite3_step(stmt) == SQLITE_DONE) st = MC_OK;
    sqlite3_finalize(stmt);
  }
  if (st == MC_OK) st = mc_sync_db_commit(sdb);
  if (st != MC_OK) mc_sync_db_rollback(sdb);
  return st;
}

void mc_transfer_write_status(mc_sync *sync, mc_sync_conn *c) {
  mc_mutex_lock(&sync->lock);
  int pending = sync->status_pending;
  status_row v = sync->status;
  sync->status_pending = 0;
  mc_mutex_unlock(&sync->lock);
  if (pending && store_status(c->sdb, &v) != MC_OK) {
    mc_mutex_lock(&sync->lock);
    if (!sync->status_pending) {
      sync->status = v;
      sync->status_pending = 1;
    }
    mc_mutex_unlock(&sync->lock);
  }
}

/* --- The phase --- */

void mc_transfer_begin(mc_session *s) {
  if (s->xfer) return;
  s->xfer = calloc(1, sizeof *s->xfer);
  forgive_returned(s->conn->lib);
  /* Before the exchange, so a track that comes back as a new one finds its name free. */
  s->files_deleted += mc_transfer_drop_left(s->conn->lib, s->sync->config_dir, NULL, NULL);
  if (s->xfer && sqlite3_exec(mc_library_db(s->conn->lib), k_watch_sql, NULL, NULL, NULL) != SQLITE_OK)
    mc_log("kithcore: sync: can't watch for deleted files: %s\n",
            sqlite3_errmsg(mc_library_db(s->conn->lib)));
}

mc_status mc_transfer_run(mc_session *s) {
  mc_channel_set_idle(s->ch, idle_progress, s);
  progress(s);
  mc_status st;
  if (s->receive_first) {
    st = receive_turn(s);
    if (st == MC_OK) st = serve_turn(s);
  } else {
    st = serve_turn(s);
    if (st == MC_OK) st = receive_turn(s);
  }
  mc_channel_set_idle(s->ch, NULL, NULL);
  return st;
}

void mc_transfer_end(mc_session *s, int ok) {
  mc_transfer *x = s->xfer;
  if (!x) return;
  mc_library *lib = s->conn->lib;
  uint64_t t0 = mc_mono_ms();
  if (mc_transfer_test_stopped) ok = 0;
  else s->files_deleted += drop_deleted_tracks(lib, s->sync->config_dir, 0, NULL, NULL);
  sqlite3_exec(mc_library_db(lib), k_unwatch_sql, NULL, NULL, NULL);
  if (ok && x->fetched && x->too_big) {
    /* Without what it found too big, so that isn't counted missing (plan.h). Not if that
     * changed the format a budget picks: reconcile would drop copies the turn didn't replace. */
    mc_plan *plan = NULL;
    if (mc_plan_compute(s->conn->sdb, lib, mc_sync_db_device_uid(s->conn->sdb),
                        mc_sync_free_space(lib), &plan) == MC_OK && plan->status == MC_PLAN_OK &&
        plan->kbps == x->plan->kbps) {
      mc_plan_free(x->plan);
      x->plan = plan;
    } else {
      mc_plan_free(plan);
    }
  }
  if (ok && x->fetched) {
    replace_failed(s, x);
    if (!x->plan->archive) reconcile_files(s, x);
    else drop_stale_on_archive(s);
    /* Files the user took back out of the trash would look unknown: their rows first. */
    mc_delete_restore(lib, s->sync->config_dir, NULL, NULL);
    sweep_orphans(s, x->plan->archive);
    mc_sync_trace("end: reconcile %llu ms", (unsigned long long)(mc_mono_ms() - t0));
    mc_verify_result v;
    verify_files(s->sync, s->conn, 0, &v);
    mc_sync_trace("end: verify +%llu ms", (unsigned long long)(mc_mono_ms() - t0));
    s->files_deleted += (int)v.deleted;
    status_row row;
    int64_t latest;
    compute_status(lib, x->plan, s->files_corrupt, &row, &latest);
    s->files_missing = (int)row.missing;
    if (status_due(s->conn->sdb, &row, 0, latest)) {
      /* Written before the next session's group exchange, which follows soon. */
      mc_mutex_lock(&s->sync->lock);
      s->sync->status = row;
      s->sync->status_pending = 1;
      mc_mutex_unlock(&s->sync->lock);
      s->follow_up = 1;
    }
  }
  /* The rest of what didn't fit at once: only while it's getting somewhere. */
  if (ok && x->batched && s->files_received > 0) s->follow_up = 1;
  if (x->receiving) files_release(s->sync);
  mc_plan_free(x->plan);
  free(x->archived);
  free(x);
  s->xfer = NULL;
}

void mc_transfer_fill_result(const mc_session *s, mc_sync_result *r) {
  r->files_received = s->files_received;
  r->files_missing = s->files_missing;
  r->files_corrupt = s->files_corrupt;
  r->files_deleted = s->files_deleted;
  r->files_unknown = s->files_unknown;
  r->files_sent = s->files_sent;
  r->bytes_received = s->bytes_received;
  r->bytes_sent = s->bytes_sent;
  r->covers_received = s->covers_received;
}

/* --- Public API --- */

/* After a check, through c: writes this device's sync_status when the open library is the
 * group's. */
static void check_ended(mc_sync *sync, mc_sync_conn *c, mc_sync_lib_state state) {
  if (state != MC_SYNC_LIBRARY_GROUP) return;
  int64_t free_bytes = mc_sync_free_space(c->lib);
  mc_plan *plan = NULL;
  if (mc_plan_compute(c->sdb, c->lib, sync->device_uid, free_bytes, &plan) == MC_OK &&
      plan->status == MC_PLAN_OK)
  {
    status_row v;
    int64_t latest;
    compute_status(c->lib, plan, 0, &v, &latest);
    /* Written now, outside any session; it replaces one a session left pending. */
    mc_mutex_lock(&sync->lock);
    sync->status_pending = 0;
    mc_mutex_unlock(&sync->lock);
    if (status_due(c->sdb, &v, 1, latest)) store_status(c->sdb, &v);
  }
  mc_plan_free(plan);
}

/* Notes in sync.db how far the deep check got: the track at (NULL: none), and with finished_ms
 * the time it ended. */
static void deep_note(mc_sync_db *sdb, const char *at, int64_t finished_ms) {
  sqlite3_stmt *stmt;
  if (mc_sync_db_begin_write(sdb) != MC_OK) return;
  int ok = sqlite3_prepare_v2(mc_sync_db_handle(sdb),
                              "UPDATE local SET deep_check_at = ?1,"
                              " deep_check_ms = coalesce(?2, deep_check_ms)",
                              -1, &stmt, NULL) == SQLITE_OK;
  if (ok) {
    if (at) sqlite3_bind_text(stmt, 1, at, -1, SQLITE_STATIC);
    if (finished_ms) sqlite3_bind_int64(stmt, 2, finished_ms);
    ok = sqlite3_step(stmt) == SQLITE_DONE;
    sqlite3_finalize(stmt);
  }
  if (!ok || mc_sync_db_commit(sdb) != MC_OK) mc_sync_db_rollback(sdb);
}

/* Reads where the deep check stands. 1 if it's due: it never finished, or not for a week. */
static int deep_state(mc_sync_db *sdb, char at[MC_UID_STRLEN]) {
  at[0] = '\0';
  sqlite3_stmt *stmt;
  int due = 0;
  if (sqlite3_prepare_v2(mc_sync_db_handle(sdb), "SELECT deep_check_ms, deep_check_at FROM local",
                         -1, &stmt, NULL) != SQLITE_OK)
    return 0;
  if (sqlite3_step(stmt) == SQLITE_ROW) {
    const char *v = (const char *)sqlite3_column_text(stmt, 1);
    if (is_uid(v)) memcpy(at, v, MC_UID_STRLEN);
    due = at[0] || sqlite3_column_type(stmt, 0) == SQLITE_NULL ||
          (int64_t)mc_wall_ms() - sqlite3_column_int64(stmt, 0) >=
            (int64_t)MC_SYNC_DEEP_CHECK_DAYS * 24 * 60 * 60 * 1000;
  }
  sqlite3_finalize(stmt);
  return due;
}

int mc_transfer_deep_due(mc_sync_db *sdb) {
  char at[MC_UID_STRLEN];
  return deep_state(sdb, at);
}

typedef struct deep_limit {
  uint64_t until_ms; /* mono; 0: none */
  int (*stop)(void *);
  void *user;
} deep_limit;

static int deep_stopping(void *user) {
  const deep_limit *l = user;
  return (l->until_ms && mc_mono_ms() >= l->until_ms) || (l->stop && l->stop(l->user));
}

/* Whether files row r still says what it said when the check read it. */
static int row_current(mc_library *lib, const file_row *r) {
  sqlite3_stmt *stmt;
  if (sqlite3_prepare_v2(mc_library_db(lib),
                         "SELECT 1 FROM files WHERE uid = ?1 AND path = ?2 AND size_bytes = ?3"
                         " AND (mtime_ms IS NULL OR mtime_ms = ?4)",
                         -1, &stmt, NULL) != SQLITE_OK)
    return 0;
  sqlite3_bind_text(stmt, 1, r->uid, -1, SQLITE_STATIC);
  sqlite3_bind_text(stmt, 2, r->path, -1, SQLITE_STATIC);
  sqlite3_bind_int64(stmt, 3, r->size);
  sqlite3_bind_int64(stmt, 4, r->mtime);
  int same = sqlite3_step(stmt) == SQLITE_ROW;
  sqlite3_finalize(stmt);
  return same;
}

mc_status mc_transfer_deep_run(mc_sync *sync, mc_sync_conn *c, int64_t budget_ms,
                               int (*stop)(void *), void *user, int *done) {
  *done = 0;
  char at[MC_UID_STRLEN];
  if (!deep_state(c->sdb, at)) {
    *done = 1;
    return MC_OK;
  }
  mc_sync_lib_state state = MC_SYNC_LIBRARY_NO_GROUP;
  if (mc_sync_library_state(sync, &state) != MC_OK) state = MC_SYNC_LIBRARY_NO_GROUP;
  file_row *rows;
  int n;
  mc_status st = read_files(c->lib, &rows, &n);
  if (st != MC_OK) return st;
  deep_limit limit = {budget_ms > 0 ? mc_mono_ms() + (uint64_t)budget_ms : 0, stop, user};
  mc_verify_result res;
  memset(&res, 0, sizeof res);
  uint64_t saved = mc_mono_ms();
  int stopped = 0, archive = is_archive(c->sdb, mc_sync_db_device_uid(c->sdb));
  for (int i = 0; i < n && !stopped; i++) {
    const file_row *r = &rows[i];
    if (at[0] && strcmp(r->track, at) <= 0) continue;
    /* A track's done with once the next one comes up. */
    if (i && strcmp(rows[i - 1].track, r->track)) {
      if (!at[0] || strcmp(rows[i - 1].track, at) > 0) memcpy(at, rows[i - 1].track, MC_UID_STRLEN);
      if (mc_mono_ms() - saved >= DEEP_SAVE_MS) {
        deep_note(c->sdb, at, 0);
        saved = mc_mono_ms();
      }
    }
    if (deep_stopping(&limit)) {
      stopped = 1;
      break;
    }
    uint64_t t0 = mc_mono_ms();
    int found = check_row(c->lib, r, 1, archive, deep_stopping, &limit);
    if (found < 0) {
      stopped = 1;
    } else if (found == MC_CHECK_OK && !r->failed) {
      res.checked++;
      res.ok++;
    } else {
      /* Acting on it can't race a session's file phase, which may just have moved the file. */
      files_wait(sync);
      if (row_current(c->lib, r)) {
        found = check_row(c->lib, r, 1, archive, deep_stopping, &limit);
        if (found < 0) stopped = 1;
        else take_check(c->lib, r, 1, archive, found, &res);
      }
      files_release(sync);
    }
    /* It rests as long as it worked, up to a point, to leave the disk to whatever's playing. */
    uint64_t took = mc_mono_ms() - t0;
    if (!stopped && took) mc_sleep_ms(took < DEEP_REST_MAX_MS ? (uint32_t)took : DEEP_REST_MAX_MS);
  }
  rows_free(rows, n);
  if (stopped) deep_note(c->sdb, at[0] ? at : NULL, 0);
  else deep_note(c->sdb, NULL, (int64_t)mc_wall_ms());
  *done = !stopped;
  if (!stopped) check_ended(sync, c, state);
  if (state == MC_SYNC_LIBRARY_GROUP && res.failed) mc_sync_notify_changed(sync);
  if (!stopped || res.failed) mc_sync_waiting_changed(sync);
  return MC_OK;
}

/* mc_sync_verify() through c, or for NULL the API's connection, held meanwhile. */
static void verify(mc_sync *sync, mc_sync_conn *c, mc_verify_mode mode, mc_verify_result *out) {
  mc_sync_lib_state state = MC_SYNC_LIBRARY_NO_GROUP;
  if (mc_sync_library_state(sync, &state) != MC_OK) state = MC_SYNC_LIBRARY_NO_GROUP;
  files_wait(sync);
  if (!c) mc_mutex_lock(&sync->api_lock);
  mc_sync_conn *on = c ? c : &sync->api;
  mc_verify_result r;
  if (verify_files(sync, on, mode == MC_VERIFY_DEEP, &r)) {
    if (mode == MC_VERIFY_DEEP) deep_note(on->sdb, NULL, (int64_t)mc_wall_ms());
    check_ended(sync, on, state);
  }
  if (!c) mc_mutex_unlock(&sync->api_lock);
  files_release(sync);
  /* Deleted copies are missing again, and may wait for a device; what failed goes on the card. */
  mc_sync_waiting_changed(sync);
  if (state == MC_SYNC_LIBRARY_GROUP && r.failed) mc_sync_notify_changed(sync);
  if (out) *out = r;
}

void mc_transfer_verify(mc_sync *sync, mc_sync_conn *c, mc_verify_mode mode) {
  verify(sync, c, mode, NULL);
}

mc_status mc_sync_verify(mc_sync *sync, mc_verify_mode mode, mc_verify_result *out) {
  if (out) memset(out, 0, sizeof *out);
  if (!sync || (mode != MC_VERIFY_FAST && mode != MC_VERIFY_DEEP)) return MC_ERR_INVALID_ARG;
  verify(sync, NULL, mode, out);
  return MC_OK;
}

mc_status mc_sync_remove_lost(mc_sync *sync, const char *const *uids, int count,
                              struct mc_delete_result *out) {
  if (out) memset(out, 0, sizeof *out);
  if (!sync || count < 0 || (count && !uids)) return MC_ERR_INVALID_ARG;
  if (!files_try(sync)) return MC_ERR_LOCKED;
  mc_mutex_lock(&sync->api_lock);
  /* Worked out again here, with nothing else at the files: only what's lost as of now goes,
   * whatever the card said when the user pressed its button. */
  mc_sync_problems *p = NULL;
  mc_status st = mc_problems_compute(sync->api.sdb, sync->api.lib, &p);
  const char **still = st == MC_OK && count ? malloc((size_t)count * sizeof *still) : NULL;
  int n = 0;
  if (st == MC_OK && count && !still) st = MC_ERR_NOMEM;
  for (int i = 0; st == MC_OK && i < count; i++)
    if (mc_problems_is_lost(p, uids[i])) still[n++] = uids[i];
  mc_delete_plan *plan = NULL;
  if (st == MC_OK && n) st = mc_delete_plan_new(sync->api.lib, MC_DELETE_TRACKS, still, n, &plan);
  if (st == MC_OK && plan)
    st = sync->kind == MC_DEVICE_DESKTOP
           ? mc_delete_run(sync->api.lib, sync->config_dir, plan, out)
           : mc_delete_run_permanently(sync->api.lib, plan, out);
  mc_delete_plan_free(plan);
  free(still);
  mc_sync_problems_free(p);
  mc_mutex_unlock(&sync->api_lock);
  files_release(sync);
  mc_sync_waiting_changed(sync);
  return st;
}
