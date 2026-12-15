/* The sync file phase: plan computation (wanted set, formats, budget mode), then two
 * devices over loopback in test_session.c style. A holds the library as WAV originals and
 * is the group's archive; B's profile decides what it fetches: originals, then Opus at
 * 64 kbps, then a selection. Also checksums, reconcile (unwanted, wrong-format, deleted and
 * unknown files, and the originals imported on B that go once the archive holds them),
 * album covers that exist only as an image file beside the originals, encode-ahead of the
 * Opus copies, sync_status, mc_sync_verify(), the hashes a sender keeps (an imported
 * original's in its row, a cached transcode's in its sidecar), and a track whose original an
 * import on A replaced with a better file (B's copy made from the old one is replaced too).
 * Then, on two other devices, pipelined requests whose answers mix files, a FILE_ERR,
 * checksum retries and covers. */
#ifndef _WIN32
#define _DEFAULT_SOURCE /* symlink */
#endif
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#ifdef _WIN32
#include <sys/utime.h>
#else
#include <unistd.h>
#include <utime.h>
#endif

#include <mbedtls/sha256.h>

#include "library/library_internal.h"
#include "kithcore/kithcore.h"
#include "sync/plan.h"
#include "sync/rows.h"
#include "sync/sync_db.h"
#include "sync/sync_internal.h"
#include "sync/orphans.h"
#include "sync/transfer.h"
#include "tagger/import_db.h"
#include "kithcore/edit.h"
#include "test.h"
#include "test_image.h"
#include "util/platform.h"

#define WAIT_MS 60000
#define MAX_EVENTS 64

#define CHECK_TEXT(a, b) CHECK(strcmp((a), (b)) == 0)

/* --- Scratch dirs --- */

typedef struct names {
  char (*items)[512];
  int count;
} names;

static void collect(void *user, const char *name, int is_dir) {
  names *n = user;
  char (*more)[512] = realloc(n->items, (size_t)(n->count + 1) * sizeof *more);
  if (!more) return;
  n->items = more;
  snprintf(n->items[n->count], 512, "%c%s", is_dir ? 'd' : 'f', name);
  n->count++;
}

static void remove_tree(const char *dir) {
  names n = {NULL, 0};
  mc_list_dir(dir, collect, &n);
  for (int i = 0; i < n.count; i++) {
    char path[2048];
    snprintf(path, sizeof path, "%s/%s", dir, n.items[i] + 1);
    if (n.items[i][0] == 'd')
      remove_tree(path);
    else
      mc_remove(path);
  }
  free(n.items);
  mc_rmdir(dir);
}

/* --- Files --- */

static void put16(FILE *f, unsigned v) {
  fputc((int)(v & 0xff), f);
  fputc((int)(v >> 8 & 0xff), f);
}

static void put32(FILE *f, uint32_t v) {
  put16(f, v & 0xffff);
  put16(f, v >> 16);
}

/* A 16-bit stereo PCM WAV of a tone; pitch makes each file different. */
static int write_wav(const char *path, unsigned ms, double pitch) {
  FILE *f = mc_fopen(path, "wb");
  if (!f) return 0;
  unsigned rate = 44100, channels = 2;
  uint32_t frames = rate * ms / 1000, bytes = frames * channels * 2;
  fwrite("RIFF", 1, 4, f);
  put32(f, 36 + bytes);
  fwrite("WAVEfmt ", 1, 8, f);
  put32(f, 16);
  put16(f, 1);
  put16(f, channels);
  put32(f, rate);
  put32(f, rate * channels * 2);
  put16(f, channels * 2);
  put16(f, 16);
  fwrite("data", 1, 4, f);
  put32(f, bytes);
  for (uint32_t i = 0; i < frames; i++)
    for (unsigned c = 0; c < channels; c++) {
      double v = 0.4 * sin(2 * 3.14159265358979 * pitch * (1 + 0.1 * c) * i / rate);
      put16(f, (unsigned)(uint16_t)(int16_t)(v * 32767));
    }
  return fclose(f) == 0;
}

/* hex SHA-256 of a file, "" if it can't be read. */
static void file_sha(const char *path, char out[65]) {
  out[0] = '\0';
  FILE *f = mc_fopen(path, "rb");
  if (!f) return;
  mbedtls_sha256_context ctx;
  mbedtls_sha256_init(&ctx);
  mbedtls_sha256_starts(&ctx, 0);
  unsigned char buf[8192], digest[32];
  size_t n;
  while ((n = fread(buf, 1, sizeof buf, f)) > 0) mbedtls_sha256_update(&ctx, buf, n);
  fclose(f);
  mbedtls_sha256_finish(&ctx, digest);
  mbedtls_sha256_free(&ctx);
  for (int i = 0; i < 32; i++) snprintf(out + 2 * i, 3, "%02x", digest[i]);
}

static void make_old(const char *path) {
  struct utimbuf t;
  t.actime = t.modtime = 1000000000; /* 2001 */
  utime(path, &t);
}

static int write_bytes(const char *path, const char *text) {
  FILE *f = mc_fopen(path, "wb");
  if (!f) return 0;
  fputs(text, f);
  return fclose(f) == 0;
}

/* The trash sync uses: a folder under the scratch dir, never the Recycle Bin. Files are
 * numbered in the order they arrive, keeping their names. */
static char g_bin[1100];
static int g_binned;

static mc_status fake_trash(const char *path) {
  const char *name = strrchr(path, '/'), *sep = strrchr(path, MC_PATH_SEP);
  if (sep > name) name = sep;
  char to[1300];
  snprintf(to, sizeof to, "%s%c%d-%s", g_bin, MC_PATH_SEP, g_binned, name ? name + 1 : path);
  mc_status st = mc_rename(path, to, 0);
  if (st == MC_OK) g_binned++;
  return st;
}

/* A link to the folder target: a symlink, or on Windows a junction (needs no privilege). */
static int make_dir_link(const char *link, const char *target) {
#ifdef _WIN32
  char l[1100], t[1100], cmd[2400];
  snprintf(l, sizeof l, "%s", link);
  snprintf(t, sizeof t, "%s", target);
  for (char *p = l; *p; p++)
    if (*p == '/') *p = '\\';
  for (char *p = t; *p; p++)
    if (*p == '/') *p = '\\';
  snprintf(cmd, sizeof cmd, "mklink /J \"%s\" \"%s\" >NUL", l, t);
  return system(cmd) == 0 && mc_is_link(link);
#else
  return symlink(target, link) == 0;
#endif
}

/* --- A device --- */

typedef struct done_event {
  char peer[MC_UID_STRLEN];
  mc_status status;
  mc_sync_result r;
} done_event;

typedef struct dev {
  const char *label;
  char config[1024], libdir[1024];
  mc_library *lib;
  mc_sync *sync;
  char uid[MC_UID_STRLEN];

  mc_mutex m;
  mc_cond c;
  char code[MC_PAIR_CODE_LEN + 1];
  int codes;
  int results;
  mc_pair_reason reason;
  done_event done[MAX_EVENTS];
  int ndone;
  int files_progress; /* MC_SYNC_PHASE_FILES progress events */
  int done_files, done_total; /* in the last MC_SYNC_PHASE_DONE progress */
  int done_sends, done_sends_total;
  int64_t done_files_bytes, done_sends_bytes;
  int sends_ahead; /* sends_total in a files progress before any request was answered */
} dev;

static void on_pair_code(void *user, const char *code, const char *name, int attempts) {
  dev *d = user;
  (void)name;
  (void)attempts;
  mc_mutex_lock(&d->m);
  snprintf(d->code, sizeof d->code, "%s", code);
  d->codes++;
  mc_cond_broadcast(&d->c);
  mc_mutex_unlock(&d->m);
}

static void on_pair_result(void *user, const mc_pair_result *r) {
  dev *d = user;
  mc_mutex_lock(&d->m);
  d->reason = r->reason;
  d->results++;
  mc_cond_broadcast(&d->c);
  mc_mutex_unlock(&d->m);
}

static void on_progress(void *user, const mc_sync_progress *p) {
  dev *d = user;
  mc_mutex_lock(&d->m);
  if (p->phase == MC_SYNC_PHASE_FILES) d->files_progress++;
  if (p->phase == MC_SYNC_PHASE_FILES && p->sends_done == 0 && p->sends_total > 0)
    d->sends_ahead = p->sends_total;
  if (p->phase == MC_SYNC_PHASE_DONE) {
    d->done_files = p->files_done;
    d->done_total = p->files_total;
    d->done_sends = p->sends_done;
    d->done_sends_total = p->sends_total;
    d->done_files_bytes = p->files_bytes;
    d->done_sends_bytes = p->sends_bytes;
  }
  mc_mutex_unlock(&d->m);
}

static void on_sync_done(void *user, const mc_sync_result *r) {
  dev *d = user;
  mc_mutex_lock(&d->m);
  if (d->ndone < MAX_EVENTS) {
    done_event *e = &d->done[d->ndone++];
    snprintf(e->peer, sizeof e->peer, "%s", r->device_uid);
    e->status = r->status;
    e->r = *r;
    e->r.device_uid = NULL;
  }
  mc_cond_broadcast(&d->c);
  mc_mutex_unlock(&d->m);
}

static const mc_sync_events k_events = {NULL, on_pair_code, on_pair_result, on_progress, on_sync_done,
                                        NULL, NULL, NULL, NULL, NULL, NULL, NULL};

static void dev_paths(dev *d, const char *root, const char *label) {
  d->label = label;
  snprintf(d->config, sizeof d->config, "%s/%s/config", root, label);
  snprintf(d->libdir, sizeof d->libdir, "%s/%s/music", root, label);
}

static int dev_start(dev *d) {
  mc_mutex_init(&d->m);
  mc_cond_init(&d->c);
  CHECK(mc_library_open(d->libdir, &d->lib) == MC_OK);
  if (!d->lib) return 0;
  CHECK(mc_sync_new(d->lib, d->config, d->label, MC_DEVICE_DESKTOP, &k_events, d, &d->sync) ==
        MC_OK);
  if (!d->sync) return 0;
  snprintf(d->uid, sizeof d->uid, "%s", mc_sync_device_uid(d->sync));
  mc_sync_set_test_options(d->sync, 0, 0);
  mc_sync_set_test_manual(d->sync, 1);
  CHECK(mc_sync_start(d->sync) == MC_OK);
  char hints[64];
  snprintf(hints, sizeof hints, "[\"127.0.0.1:%u\"]", (unsigned)mc_sync_port(d->sync));
  mc_sync_set_test_hints(d->sync, hints);
  return mc_sync_port(d->sync) != 0;
}

static void dev_stop(dev *d) {
  if (!d->lib) return;
  mc_sync_free(d->sync);
  d->sync = NULL;
  mc_library_close(d->lib);
  d->lib = NULL;
  mc_cond_destroy(&d->c);
  mc_mutex_destroy(&d->m);
}

static int wait_codes(dev *d, int seen) {
  uint64_t end = mc_mono_ms() + 100;
  mc_mutex_lock(&d->m);
  while (d->codes <= seen && mc_mono_ms() < end) mc_cond_wait_ms(&d->c, &d->m, 100);
  int ok = d->codes > seen;
  mc_mutex_unlock(&d->m);
  return ok;
}

static mc_pair_reason wait_result(dev *d, int seen) {
  uint64_t end = mc_mono_ms() + WAIT_MS;
  mc_mutex_lock(&d->m);
  while (d->results <= seen && mc_mono_ms() < end) mc_cond_wait_ms(&d->c, &d->m, 100);
  mc_pair_reason r = d->results > seen ? d->reason : (mc_pair_reason)-1;
  mc_mutex_unlock(&d->m);
  return r;
}

static int count_done(dev *d, const char *peer) {
  int n = 0;
  for (int i = 0; i < d->ndone; i++)
    if (!strcmp(d->done[i].peer, peer)) n++;
  return n;
}

/* Waits for a new session report on d about peer; returns its status and, in r, the
 * result. */
static mc_status wait_done(dev *d, const char *peer, int seen, mc_sync_result *r) {
  uint64_t end = mc_mono_ms() + WAIT_MS;
  mc_mutex_lock(&d->m);
  while (count_done(d, peer) <= seen && mc_mono_ms() < end) mc_cond_wait_ms(&d->c, &d->m, 100);
  mc_status st = MC_ERR_UNIMPLEMENTED;
  for (int i = d->ndone - 1; i >= 0; i--)
    if (!strcmp(d->done[i].peer, peer)) {
      if (count_done(d, peer) > seen) {
        st = d->done[i].status;
        if (r) *r = d->done[i].r;
      }
      break;
    }
  mc_mutex_unlock(&d->m);
  return st;
}

static int done_seen(dev *d, const char *peer) {
  mc_mutex_lock(&d->m);
  int n = count_done(d, peer);
  mc_mutex_unlock(&d->m);
  return n;
}

/* x's user presses Sync for y (confirming both profiles); waits for both sides. rx and ry
 * (may be NULL) get the results. */
static mc_status sync_now(dev *x, dev *y, mc_sync_result *rx, mc_sync_result *ry) {
  int sx = done_seen(x, y->uid), sy = done_seen(y, x->uid);
  CHECK(mc_sync_now(x->sync, y->uid) == MC_OK);
  mc_status st = wait_done(x, y->uid, sx, rx);
  if (st == MC_OK) wait_done(y, x->uid, sy, ry);
  return st;
}

static mc_pair_reason pair(dev *x, dev *y) {
  int codes = y->codes, rx = x->results, ry = y->results;
  int sx = done_seen(x, y->uid), sy = done_seen(y, x->uid);
  CHECK(mc_sync_pair_request_address(x->sync, "127.0.0.1", mc_sync_port(y->sync)) == MC_OK);
  uint64_t end = mc_mono_ms() + WAIT_MS;
  while (mc_mono_ms() < end && !wait_codes(y, codes)) {
  }
  char code[MC_PAIR_CODE_LEN + 1];
  mc_mutex_lock(&y->m);
  memcpy(code, y->code, sizeof code);
  mc_mutex_unlock(&y->m);
  CHECK(mc_sync_pair_enter(x->sync, code) == MC_OK);
  mc_pair_reason r = wait_result(x, rx);
  CHECK(wait_result(y, ry) == r);
  if (r == MC_PAIR_PAIRED) {
    CHECK(wait_done(x, y->uid, sx, NULL) == MC_OK);
    CHECK(wait_done(y, x->uid, sy, NULL) == MC_OK);
  }
  return r;
}

/* --- Looking inside --- */

static int exec(sqlite3 *db, const char *sql) {
  int rc = sqlite3_exec(db, sql, NULL, NULL, NULL);
  if (rc != SQLITE_OK) fprintf(stderr, "sql failed: %s\n%s\n", sqlite3_errmsg(db), sql);
  return rc;
}

static int64_t query_int(sqlite3 *db, const char *sql) {
  sqlite3_stmt *stmt;
  int64_t n = -1;
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
  if (sqlite3_step(stmt) == SQLITE_ROW) n = sqlite3_column_int64(stmt, 0);
  sqlite3_finalize(stmt);
  return n;
}

static void query_text(sqlite3 *db, const char *sql, char *out, size_t cap) {
  out[0] = '\0';
  sqlite3_stmt *stmt;
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return;
  if (sqlite3_step(stmt) == SQLITE_ROW) {
    const char *v = (const char *)sqlite3_column_text(stmt, 0);
    snprintf(out, cap, "%s", v ? v : "");
  }
  sqlite3_finalize(stmt);
}

static int64_t lib_int(dev *d, const char *sql) {
  return query_int(mc_library_db(d->lib), sql);
}

static int64_t group_int(dev *d, const char *sql) {
  mc_sync_db *sdb = NULL;
  if (mc_sync_db_open(d->config, &sdb) != MC_OK) return -1;
  int64_t n = query_int(mc_sync_db_handle(sdb), sql);
  mc_sync_db_close(sdb);
  return n;
}

/* d's absolute path for a library-relative one. */
static void abs_path(dev *d, const char *rel, char *out, size_t cap) {
  snprintf(out, cap, "%s/%s", d->libdir, rel);
}

static int lib_file_exists(dev *d, const char *rel) {
  char p[2048];
  abs_path(d, rel, p, sizeof p);
  return mc_file_exists(p);
}

/* Every file of d's files table is on disk with the recorded hash and size. */
static int files_match(dev *d) {
  sqlite3_stmt *stmt;
  int ok = 1;
  if (sqlite3_prepare_v2(mc_library_db(d->lib), "SELECT path, sha256, size_bytes FROM files", -1,
                         &stmt, NULL) != SQLITE_OK)
    return 0;
  while (sqlite3_step(stmt) == SQLITE_ROW) {
    char p[2048], sha[65];
    abs_path(d, (const char *)sqlite3_column_text(stmt, 0), p, sizeof p);
    const char *want = (const char *)sqlite3_column_text(stmt, 1);
    file_sha(p, sha);
    int64_t size = 0, mtime = 0;
    mc_file_info(p, &size, &mtime);
    if (!want || strcmp(want, sha) != 0 || size != sqlite3_column_int64(stmt, 2)) {
      fprintf(stderr, "%s: %s doesn't match its row\n", d->label, p);
      ok = 0;
    }
  }
  sqlite3_finalize(stmt);
  return ok;
}

typedef struct track_ref {
  char uid[MC_UID_STRLEN];
  char file[MC_UID_STRLEN];
  char rel[256];
} track_ref;

/* Adds a track (and its album, artist) with a WAV original at its organised path; with album
 * NULL, a track with no album. */
static void add_track(dev *d, const char *artist, const char *album, int year, const char *title,
                      int no, double pitch, track_ref *out) {
  sqlite3 *db = mc_library_db(d->lib);
  char ar[MC_UID_STRLEN], al[MC_UID_STRLEN] = "", sql[1024];
  snprintf(sql, sizeof sql, "SELECT uid FROM artists WHERE name = '%s'", artist);
  query_text(db, sql, ar, sizeof ar);
  snprintf(sql, sizeof sql, "SELECT uid FROM albums WHERE title = '%s'", album ? album : "");
  if (album) query_text(db, sql, al, sizeof al);
  CHECK(mc_library_begin_write(d->lib) == MC_OK);
  if (!ar[0]) {
    mc_uid_new(ar);
    snprintf(sql, sizeof sql, "INSERT INTO artists (uid, name) VALUES ('%s', '%s')", ar, artist);
    CHECK(exec(db, sql) == SQLITE_OK);
  }
  if (album && !al[0]) {
    mc_uid_new(al);
    snprintf(sql, sizeof sql,
             "INSERT INTO albums (uid, title, artist_uid, year) VALUES ('%s', '%s', '%s', %d)", al,
             album, ar, year);
    CHECK(exec(db, sql) == SQLITE_OK);
  }
  mc_uid_new(out->uid);
  mc_uid_new(out->file);
  snprintf(sql, sizeof sql,
           "INSERT INTO tracks (uid, album_uid, artist_uid, title, track_no, duration_ms)"
           " VALUES ('%s', nullif('%s', ''), '%s', '%s', nullif(%d, 0), 1500)",
           out->uid, al, ar, title, no);
  CHECK(exec(db, sql) == SQLITE_OK);
  char dir[2048], p[2048];
  if (album) {
    snprintf(out->rel, sizeof out->rel, "%s/%s (%d)/%02d %s.wav", artist, album, year, no, title);
    snprintf(dir, sizeof dir, "%s/%s/%s (%d)", d->libdir, artist, album, year);
  } else {
    snprintf(out->rel, sizeof out->rel, "%s/%s.wav", artist, title);
    snprintf(dir, sizeof dir, "%s/%s", d->libdir, artist);
  }
  CHECK(mc_mkdirs(dir) == MC_OK);
  abs_path(d, out->rel, p, sizeof p);
  CHECK(write_wav(p, 1500, pitch));
  int64_t size = 0, mtime = 0;
  CHECK(mc_file_info(p, &size, &mtime) == MC_OK);
  snprintf(sql, sizeof sql,
           "INSERT INTO files (uid, track_uid, path, format, bitrate_kbps, size_bytes, mtime_ms)"
           " VALUES ('%s', '%s', '%s', 'wav', 1411, %lld, %lld)",
           out->file, out->uid, out->rel, (long long)size, (long long)mtime);
  CHECK(exec(db, sql) == SQLITE_OK);
  CHECK(mc_library_commit(d->lib) == MC_OK);
}

/* The device sets its own profile, as its user choosing it. */
static void set_profile(dev *editor, const char *uid, int opus_kbps, const char *album_uid) {
  mc_sync_profile *p = NULL;
  CHECK(mc_sync_get_profile(editor->sync, uid, &p) == MC_OK);
  if (!p) return;
  p->format.format = opus_kbps ? MC_FORMAT_OPUS : MC_FORMAT_ORIGINAL;
  p->format.bitrate_kbps = opus_kbps;
  p->budget_enabled = 0;
  mc_profile_item item;
  memset(&item, 0, sizeof item);
  if (album_uid) {
    item.kind = MC_PROFILE_ALBUM;
    snprintf(item.ref_uid, sizeof item.ref_uid, "%s", album_uid);
    free(p->items);
    p->items = NULL;
    p->count = 0;
  }
  mc_profile_item *saved = p->items;
  int saved_count = p->count;
  p->sync_all = album_uid == NULL;
  if (album_uid) {
    p->items = &item;
    p->count = 1;
  }
  CHECK(mc_sync_set_profile(editor->sync, uid, p) == MC_OK);
  p->items = saved;
  p->count = saved_count;
  mc_sync_profile_free(p);
  mc_mutex_lock(&editor->sync->api_lock);
  CHECK(mc_profile_choose(editor->sync->api.sdb, NULL) == MC_OK);
  mc_mutex_unlock(&editor->sync->api_lock);
}

/* Free space for test: one track over the slack, whatever the disk has. */
static int64_t g_room;
static mc_status little_free(const char *dir, int64_t *out) {
  (void)dir;
  *out = ((int64_t)64 << 20) + g_room;
  return MC_OK;
}

/* --- Plan --- */

static void plan_profile(mc_sync_db *sdb, const char *me, const char *values) {
  char sql[512];
  snprintf(sql, sizeof sql,
           "INSERT OR REPLACE INTO profiles (device_uid, archive, mode, format, bitrate_kbps,"
           " budget_bytes, budget_enabled) VALUES ('%s', %s)",
           me, values);
  CHECK(exec(mc_sync_db_handle(sdb), sql) == SQLITE_OK);
}

static void check_plan(const char *root) {
  char config[1024], libdir[1024];
  snprintf(config, sizeof config, "%s/plan/config", root);
  snprintf(libdir, sizeof libdir, "%s/plan/music", root);
  mc_sync_db *sdb = NULL;
  mc_library *lib = NULL;
  CHECK(mc_sync_db_open(config, &sdb) == MC_OK);
  CHECK(mc_library_open(libdir, &lib) == MC_OK);
  if (!sdb || !lib) return;
  const char *me = mc_sync_db_device_uid(sdb);
  sqlite3 *db = mc_library_db(lib);

  /* Album one: three tracks of 100 s; album two: two of 200 s; a playlist of one track of
   * album two. Track 1 has a FLAC original of 5 MB here, track 2 a small MP3. */
  char ar[MC_UID_STRLEN], al1[MC_UID_STRLEN], al2[MC_UID_STRLEN], pl[MC_UID_STRLEN];
  char t[5][MC_UID_STRLEN], sql[1024];
  mc_uid_new(ar);
  mc_uid_new(al1);
  mc_uid_new(al2);
  mc_uid_new(pl);
  CHECK(mc_library_begin_write(lib) == MC_OK);
  snprintf(sql, sizeof sql,
           "INSERT INTO artists (uid, name) VALUES ('%s', 'A');"
           "INSERT INTO albums (uid, title, artist_uid) VALUES ('%s', 'One', '%s'), ('%s', 'Two', '%s');"
           "INSERT INTO playlists (uid, name) VALUES ('%s', 'P')",
           ar, al1, ar, al2, ar, pl);
  CHECK(exec(db, sql) == SQLITE_OK);
  for (int i = 0; i < 5; i++) {
    mc_uid_new(t[i]);
    snprintf(sql, sizeof sql,
             "INSERT INTO tracks (uid, album_uid, artist_uid, title, duration_ms)"
             " VALUES ('%s', '%s', '%s', 'T', %d)",
             t[i], i < 3 ? al1 : al2, ar, i < 3 ? 100000 : 200000);
    CHECK(exec(db, sql) == SQLITE_OK);
  }
  char e[MC_UID_STRLEN], f1[MC_UID_STRLEN], f2[MC_UID_STRLEN];
  mc_uid_new(e);
  mc_uid_new(f1);
  mc_uid_new(f2);
  snprintf(sql, sizeof sql,
           "INSERT INTO playlist_entries (uid, playlist_uid, track_uid, position)"
           " VALUES ('%s', '%s', '%s', 'a0');"
           "INSERT INTO files (uid, track_uid, path, format, size_bytes) VALUES"
           " ('%s', '%s', 'x/1.flac', 'flac', 5000000), ('%s', '%s', 'x/2.mp3', 'mp3', 1000)",
           e, pl, t[4], f1, t[0], f2, t[1]);
  CHECK(exec(db, sql) == SQLITE_OK);
  CHECK(mc_library_commit(lib) == MC_OK);

  mc_plan *p = NULL;
  /* No profile: nothing. */
  CHECK(mc_plan_compute(sdb, lib, me, -1, &p) == MC_OK);
  CHECK(p && p->status == MC_PLAN_NO_PROFILE && p->count == 0);
  mc_plan_free(p);
  CHECK(mc_plan_compute(sdb, lib, "bad", -1, &p) == MC_ERR_INVALID_ARG);

  /* Everything as originals: known sizes, others estimated. */
  plan_profile(sdb, me, "0, 'all', 'original', NULL, NULL, 0");
  CHECK(mc_plan_compute(sdb, lib, me, -1, &p) == MC_OK);
  if (p) {
    CHECK(p->status == MC_PLAN_OK && p->count == 5 && p->kbps == 0);
    const mc_plan_track *x = mc_plan_find(p, t[0]);
    CHECK(x && x->format.format == MC_FORMAT_ORIGINAL && x->est_bytes == 5000000);
    x = mc_plan_find(p, t[2]);
    CHECK(x && x->est_bytes == 100000LL * MC_PLAN_ORIGINAL_KBPS / 8 + 4096);
    for (int i = 1; i < p->count; i++)
      CHECK(strcmp(p->tracks[i - 1].track_uid, p->tracks[i].track_uid) < 0);
    CHECK(mc_plan_find(p, "nope") == NULL);
  }
  mc_plan_free(p);

  /* Opus 128: the small MP3 stays as it is. */
  plan_profile(sdb, me, "0, 'all', 'opus', 128, NULL, 0");
  CHECK(mc_plan_compute(sdb, lib, me, -1, &p) == MC_OK);
  if (p) {
    CHECK(p->status == MC_PLAN_OK && p->count == 5 && p->kbps == 128);
    const mc_plan_track *x = mc_plan_find(p, t[0]);
    CHECK(x && x->format.format == MC_FORMAT_OPUS && x->format.bitrate_kbps == 128 &&
          x->est_bytes == 100000LL * 128 / 8 + 4096);
    x = mc_plan_find(p, t[1]);
    CHECK(x && x->format.format == MC_FORMAT_ORIGINAL && x->est_bytes == 1000);
    CHECK(mc_plan_keep_lossy("mp3", 0, 1000, 100000, 128));
    CHECK(!mc_plan_keep_lossy("flac", 0, 1000, 100000, 128));
    CHECK(mc_plan_keep_lossy("opus", 0, 1000, 100000, 128));
  }
  mc_plan_free(p);

  /* A selection: album one, the playlist, and a uid the library doesn't have. */
  {
    sqlite3 *g = mc_sync_db_handle(sdb);
    char missing[MC_UID_STRLEN], u1[MC_UID_STRLEN], u2[MC_UID_STRLEN], u3[MC_UID_STRLEN];
    mc_uid_new(missing);
    mc_uid_new(u1);
    mc_uid_new(u2);
    mc_uid_new(u3);
    snprintf(sql, sizeof sql,
             "INSERT INTO profile_items (uid, device_uid, kind, ref_uid) VALUES"
             " ('%s', '%s', 'album', '%s'), ('%s', '%s', 'playlist', '%s'),"
             " ('%s', '%s', 'album', '%s')",
             u1, me, al1, u2, me, pl, u3, me, missing);
    CHECK(exec(g, sql) == SQLITE_OK);
    plan_profile(sdb, me, "0, 'selected', 'original', NULL, NULL, 0");
    CHECK(mc_plan_compute(sdb, lib, me, -1, &p) == MC_OK);
    CHECK(p && p->count == 4 && mc_plan_find(p, t[4]) && !mc_plan_find(p, t[3]));
    mc_plan_free(p);
    /* An archive gets everything as originals, whatever its row says. */
    plan_profile(sdb, me, "1, 'selected', 'opus', 64, 10, 1");
    CHECK(mc_plan_compute(sdb, lib, me, 0, &p) == MC_OK);
    CHECK(p && p->status == MC_PLAN_OK && p->archive && p->count == 5 && p->kbps == 0);
    mc_plan_free(p);
    CHECK(exec(g, "DELETE FROM profile_items") == SQLITE_OK);
  }

  /* A ticked playlist keeps its tracks through their album's exclusion, in a selection; the
   * rest of the album goes. Sync everything ticks nothing, so there an exclusion is one. Only
   * an exclude_track, a delete taken back, beats it. */
  {
    sqlite3 *g = mc_sync_db_handle(sdb);
    char u1[MC_UID_STRLEN], u2[MC_UID_STRLEN], u3[MC_UID_STRLEN];
    mc_uid_new(u1);
    mc_uid_new(u2);
    mc_uid_new(u3);
    snprintf(sql, sizeof sql,
             "INSERT INTO profile_items (uid, device_uid, kind, ref_uid) VALUES"
             " ('%s', '%s', 'album', '%s'), ('%s', '%s', 'playlist', '%s'),"
             " ('%s', '%s', 'exclude_album', '%s')",
             u1, me, al2, u2, me, pl, u3, me, al2);
    CHECK(exec(g, sql) == SQLITE_OK);
    plan_profile(sdb, me, "0, 'selected', 'original', NULL, NULL, 0");
    CHECK(mc_plan_compute(sdb, lib, me, -1, &p) == MC_OK);
    CHECK(p && p->count == 1 && mc_plan_find(p, t[4]));
    mc_plan_free(p);
    char (*kept)[MC_UID_STRLEN] = NULL;
    int nkept = 0;
    CHECK(mc_plan_kept_by_playlists(sdb, lib, me, &kept, &nkept) == MC_OK);
    CHECK(nkept == 1 && kept && !strcmp(kept[0], t[4]));
    free(kept);
    plan_profile(sdb, me, "0, 'all', 'original', NULL, NULL, 0");
    CHECK(mc_plan_compute(sdb, lib, me, -1, &p) == MC_OK);
    CHECK(p && p->count == 3 && !mc_plan_find(p, t[4]));
    mc_plan_free(p);
    CHECK(mc_plan_kept_by_playlists(sdb, lib, me, &kept, &nkept) == MC_OK);
    CHECK(nkept == 0 && !kept);
    plan_profile(sdb, me, "0, 'selected', 'original', NULL, NULL, 0");
    snprintf(sql, sizeof sql,
             "INSERT INTO profile_items (uid, device_uid, kind, ref_uid) VALUES"
             " ('x-track', '%s', 'exclude_track', '%s')",
             me, t[4]);
    CHECK(exec(g, sql) == SQLITE_OK);
    CHECK(mc_plan_compute(sdb, lib, me, -1, &p) == MC_OK);
    CHECK(p && p->count == 0);
    mc_plan_free(p);
    CHECK(exec(g, "DELETE FROM profile_items") == SQLITE_OK);
  }

  /* Imports the set leaves out are counted: the originals here have no source peer. */
  {
    sqlite3 *g = mc_sync_db_handle(sdb);
    char u1[MC_UID_STRLEN];
    mc_uid_new(u1);
    snprintf(sql, sizeof sql,
             "INSERT INTO profile_items (uid, device_uid, kind, ref_uid)"
             " VALUES ('%s', '%s', 'album', '%s')",
             u1, me, al2);
    CHECK(exec(g, sql) == SQLITE_OK);
    plan_profile(sdb, me, "0, 'selected', 'original', NULL, NULL, 0");
    CHECK(mc_plan_compute(sdb, lib, me, -1, &p) == MC_OK);
    CHECK(p && p->imports_dropped == 2);
    mc_plan_free(p);
    CHECK(exec(g, "DELETE FROM profile_items") == SQLITE_OK);
    plan_profile(sdb, me, "0, 'all', 'original', NULL, NULL, 0");
    CHECK(mc_plan_compute(sdb, lib, me, -1, &p) == MC_OK);
    CHECK(p && p->imports_dropped == 0);
    mc_plan_free(p);
  }

  /* Budget mode. Sizes of the set at each bitrate (one 1000-byte MP3 kept as is). */
  int64_t at[7];
  for (int l = 1; l < 7; l++) {
    int kbps = mc_opus_bitrates[l - 1];
    at[l] = 1000;
    for (int i = 0; i < 5; i++) {
      if (i == 1) continue;
      int64_t est = 0;
      mc_transcode_estimate_bytes(i < 3 ? 100000 : 200000, kbps, &est);
      at[l] += est;
    }
  }
  /* 160 fits, 192 doesn't: 160 is taken. */
  snprintf(sql, sizeof sql, "0, 'all', 'original', NULL, %lld, 1", (long long)(at[3] + 10));
  plan_profile(sdb, me, sql);
  CHECK(mc_plan_compute(sdb, lib, me, -1, &p) == MC_OK);
  CHECK(p && p->status == MC_PLAN_OK && p->kbps == 160 && p->total_bytes == at[3]);
  mc_plan_free(p);
  /* Free space counts too, plus what's held of the set (5,001,000 bytes here): with no free
   * space at all, only what's held makes room, enough for 64 kbps but not 96. */
  CHECK(at[6] <= 5001000 && at[5] > 5001000);
  CHECK(mc_plan_compute(sdb, lib, me, 0, &p) == MC_OK);
  CHECK(p && p->status == MC_PLAN_OK && p->kbps == 64);
  mc_plan_free(p);
  /* A budget picks the format: a row an older version wrote with Opus 128 beside it still
   * walks from originals, which fit. */
  snprintf(sql, sizeof sql, "0, 'all', 'opus', 128, %lld, 1", (long long)(at[1] * 10));
  plan_profile(sdb, me, sql);
  CHECK(mc_plan_compute(sdb, lib, me, -1, &p) == MC_OK);
  CHECK(p && p->status == MC_PLAN_OK && p->kbps == 0);
  mc_plan_free(p);
  /* Not even 64 fits: over budget, nothing wanted, and by how much. */
  snprintf(sql, sizeof sql, "0, 'all', 'original', NULL, %lld, 1", (long long)(at[6] - 500));
  plan_profile(sdb, me, sql);
  CHECK(mc_plan_compute(sdb, lib, me, -1, &p) == MC_OK);
  CHECK(p && p->status == MC_PLAN_OVER_BUDGET && p->count == 0 && p->shortfall_bytes == 500);
  mc_plan_free(p);

  mc_library_close(lib);
  mc_sync_db_close(sdb);
}

/* --- Transfers --- */

static int64_t b_files(dev *b, const char *where) {
  char sql[512];
  snprintf(sql, sizeof sql, "SELECT count(*) FROM files%s%s", where ? " WHERE " : "",
           where ? where : "");
  return lib_int(b, sql);
}

/* --- Pipelined requests --- */

/* Partial files left anywhere under dir. */
static int count_parts(const char *dir) {
  names n = {NULL, 0};
  mc_list_dir(dir, collect, &n);
  int parts = 0;
  for (int i = 0; i < n.count; i++) {
    char path[2048];
    snprintf(path, sizeof path, "%s/%s", dir, n.items[i] + 1);
    size_t len = strlen(path);
    if (n.items[i][0] == 'd') parts += count_parts(path);
    else if (len > 5 && !strcmp(path + len - 5, ".part")) parts++;
  }
  free(n.items);
  return parts;
}

/* For mc_transfer_test_corrupt: the first received file of g_corrupt_once fails its
 * checksum, and each file received of album Many notes whether its folder had the cover. */
static char g_corrupt_once[MC_UID_STRLEN];
static track_ref *g_many;
static int g_nmany, g_many_calls, g_many_last_covered;
static char g_many_cover[2048];

static int corrupt_hook(const char *track) {
  for (int i = 0; i < g_nmany; i++)
    if (!strcmp(g_many[i].uid, track)) {
      g_many_calls++;
      g_many_last_covered = mc_file_exists(g_many_cover);
    }
  if (strcmp(track, g_corrupt_once) != 0) return 0;
  g_corrupt_once[0] = '\0';
  return 1;
}

/* Writes a JPEG-looking cover.jpg into folder on d and records it as the album's art. */
static void put_cover(dev *d, const char *album_uid, const char *folder, int seed) {
  char p[2048], sha[65], sql[512];
  snprintf(p, sizeof p, "%s/%s/cover.jpg", d->libdir, folder);
  FILE *f = mc_fopen(p, "wb");
  CHECK(f != NULL);
  if (!f) return;
  static const unsigned char head[] = {0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 'J', 'F', 'I', 'F'};
  fwrite(head, 1, sizeof head, f);
  for (int i = 0; i < 150000; i++) fputc((i * seed) & 0xFF, f); /* several frames */
  fclose(f);
  file_sha(p, sha);
  CHECK(mc_library_begin_write(d->lib) == MC_OK);
  snprintf(sql, sizeof sql, "UPDATE albums SET art_hash = '%s' WHERE uid = '%s'", sha, album_uid);
  CHECK(exec(mc_library_db(d->lib), sql) == SQLITE_OK);
  CHECK(mc_library_commit(d->lib) == MC_OK);
}

/* D fetches Opus copies of everything from C with its requests pipelined, the answers a mix:
 * files that arrive, a FILE_ERR (an original C can't read), a lossy original standing
 * in whose recorded hash is wrong (a mismatch, retried, then corrupt), and a file that fails
 * its checksum only the first time (the retry brings it). Each album's cover comes in the
 * stream, before the album's last files, and nothing is left half-written. */
static void check_pipeline(const char *root) {
  static dev c, d;
  char sql[2048];
  dev_paths(&c, root, "c");
  dev_paths(&d, root, "d");
  if (!dev_start(&c) || !dev_start(&d)) return;
  enum { MANY = 9, TWO = 2 };
  track_ref many[MANY], two[TWO];
  for (int i = 0; i < MANY; i++) {
    char title[32];
    snprintf(title, sizeof title, "Part %d", i + 1);
    add_track(&c, "Pipe", "Many", 2000, title, i + 1, 300 + 40 * i, &many[i]);
  }
  for (int i = 0; i < TWO; i++) {
    char title[32];
    snprintf(title, sizeof title, "Side %d", i + 1);
    add_track(&c, "Pipe", "Two", 2001, title, i + 1, 500 + 50 * i, &two[i]);
  }
  /* many[0] is a small MP3 original by its row, but a folder on disk: C offers it (the path
   * exists) and answers FILE_ERR io when it can't read it. */
  {
    char rel[256], p[2048];
    snprintf(rel, sizeof rel, "Pipe/Many (2000)/01 Part 1.mp3");
    abs_path(&c, many[0].rel, p, sizeof p);
    mc_remove(p);
    abs_path(&c, rel, p, sizeof p);
    CHECK(mc_mkdirs(p) == MC_OK);
    snprintf(sql, sizeof sql,
             "UPDATE files SET path = '%s', format = 'mp3', bitrate_kbps = 32, size_bytes = 3000"
             " WHERE uid = '%s'",
             rel, many[0].file);
    CHECK(exec(mc_library_db(c.lib), sql) == SQLITE_OK);
  }
  /* many[1] is a small MP3 original, which stands in for Opus, recorded with a wrong hash
   * that the sender trusts as the file's size and mtime match. */
  {
    char rel[256], p[2048], junk[3001];
    snprintf(rel, sizeof rel, "Pipe/Many (2000)/02 Part 2.mp3");
    abs_path(&c, many[1].rel, p, sizeof p);
    mc_remove(p);
    abs_path(&c, rel, p, sizeof p);
    memset(junk, 'm', sizeof junk - 1);
    junk[sizeof junk - 1] = '\0';
    CHECK(write_bytes(p, junk));
    int64_t size = 0, mtime = 0;
    CHECK(mc_file_info(p, &size, &mtime) == MC_OK);
    snprintf(sql, sizeof sql,
             "UPDATE files SET path = '%s', format = 'mp3', bitrate_kbps = 32, size_bytes = %lld,"
             " mtime_ms = %lld, sha256 = '%064d' WHERE uid = '%s'",
             rel, (long long)size, (long long)mtime, 1, many[1].file);
    CHECK(exec(mc_library_db(c.lib), sql) == SQLITE_OK);
  }
  char many_uid[MC_UID_STRLEN], two_uid[MC_UID_STRLEN];
  query_text(mc_library_db(c.lib), "SELECT uid FROM albums WHERE title = 'Many'", many_uid,
             sizeof many_uid);
  query_text(mc_library_db(c.lib), "SELECT uid FROM albums WHERE title = 'Two'", two_uid,
             sizeof two_uid);
  put_cover(&c, many_uid, "Pipe/Many (2000)", 7);
  put_cover(&c, two_uid, "Pipe/Two (2001)", 11);

  CHECK(pair(&c, &d) == MC_PAIR_PAIRED);
  /* Until D's own profile row (written as it takes its name) has reached C, an edit made on
   * C can lose its format field to that row's defaults. Sessions that confirm nothing bring
   * it, and move no files. */
  snprintf(sql, sizeof sql, "SELECT count(*) FROM profiles WHERE device_uid = '%s'", d.uid);
  for (int i = 0; i < 5 && group_int(&c, sql) != 1; i++) {
    int sc = done_seen(&c, d.uid), sd = done_seen(&d, c.uid);
    CHECK(mc_sync_now(c.sync, d.uid) == MC_OK);
    CHECK(wait_done(&c, d.uid, sc, NULL) == MC_OK);
    wait_done(&d, c.uid, sd, NULL);
  }
  CHECK(group_int(&c, sql) == 1);
  snprintf(g_corrupt_once, sizeof g_corrupt_once, "%s", many[2].uid);
  g_many = many;
  g_nmany = MANY;
  snprintf(g_many_cover, sizeof g_many_cover, "%s/Pipe/Many (2000)/cover.jpg", d.libdir);
  mc_transfer_test_corrupt = corrupt_hook;
  set_profile(&d, d.uid, 64, NULL);
  mc_sync_result rc, rd;
  CHECK(sync_now(&c, &d, &rc, &rd) == MC_OK);
  /* Seven good ones of Many (many[2] on its second try) and both of Two. */
  CHECK(rd.files_received == MANY - 2 + TWO);
  CHECK(rd.files_corrupt == 1);
  CHECK(!g_corrupt_once[0]);
  mc_mutex_lock(&d.m);
  CHECK(d.done_total == MANY + TWO && d.done_files == MANY + TWO);
  mc_mutex_unlock(&d.m);
  /* Every file sent once, many[2] once more and many[1] twice; many[0] never. */
  CHECK(rc.files_sent == MANY - 2 + TWO + 3);
  CHECK(rc.bytes_sent == rd.bytes_received);
  snprintf(sql, sizeof sql, "SELECT count(*) FROM files WHERE track_uid IN ('%s', '%s')",
           many[0].uid, many[1].uid);
  CHECK(lib_int(&d, sql) == 0);
  snprintf(sql, sizeof sql, "SELECT count(*) FROM files WHERE track_uid = '%s'", many[2].uid);
  CHECK(lib_int(&d, sql) == 1);
  CHECK(lib_int(&d, "SELECT count(*) FROM files WHERE format = 'opus' AND bitrate_kbps = 64") ==
        MANY - 2 + TWO);
  CHECK(files_match(&d));
  CHECK(count_parts(d.libdir) == 0);
  /* Both covers, byte for byte; Many's was there before its last file came. */
  CHECK(rd.covers_received == 2);
  {
    const char *folders[] = {"Pipe/Many (2000)/cover.jpg", "Pipe/Two (2001)/cover.jpg"};
    for (int i = 0; i < 2; i++) {
      char pc[2048], pd[2048], hc[65], hd[65];
      abs_path(&c, folders[i], pc, sizeof pc);
      abs_path(&d, folders[i], pd, sizeof pd);
      file_sha(pc, hc);
      file_sha(pd, hd);
      CHECK(hc[0] && !strcmp(hc, hd));
    }
  }
  CHECK(g_many_calls == MANY - 2 + 1 + 2 && g_many_last_covered);

  /* The next session asks again for the two that failed and gets them no better. A session
   * that didn't get everything doesn't sweep. */
  char stray[1200];
  snprintf(stray, sizeof stray, "%s/stray.txt", d.libdir);
  CHECK(write_bytes(stray, "s"));
  make_old(stray);
  CHECK(sync_now(&c, &d, &rc, &rd) == MC_OK);
  CHECK(rd.files_received == 0 && rd.files_corrupt == 1 && rd.covers_received == 0);
  CHECK(count_parts(d.libdir) == 0);
  CHECK(mc_file_exists(stray) && rd.files_unknown == 0);

  mc_transfer_test_corrupt = NULL;
  g_many = NULL;
  g_nmany = 0;
  dev_stop(&c);
  dev_stop(&d);
}

/* Every file has settled, for a sweep that looks at once. */
static int all_settled(void *user, const char *key, int64_t size, int64_t mtime) {
  (void)user, (void)key, (void)size, (void)mtime;
  return 1;
}

/* An album of two tracks on a, which b gets, deleted on a; then b's app stops during the
 * session that tells it: its rows have gone and its files haven't. */
static void delete_and_stop(dev *a, dev *b, const char *title, track_ref t[2]) {
  mc_sync_result ra, rb;
  add_track(a, "Gone", title, 2002, "First", 1, 300, &t[0]);
  add_track(a, "Gone", title, 2002, "Second", 2, 400, &t[1]);
  CHECK(sync_now(a, b, &ra, &rb) == MC_OK);
  CHECK(lib_file_exists(b, t[0].rel) && lib_file_exists(b, t[1].rel));
  char sql[256], album[MC_UID_STRLEN];
  snprintf(sql, sizeof sql, "SELECT uid FROM albums WHERE title = '%s'", title);
  query_text(mc_library_db(a->lib), sql, album, sizeof album);
  mc_delete_plan *dp = NULL;
  const char *albums[] = {album};
  CHECK(mc_delete_plan_new(a->lib, MC_DELETE_ALBUMS, albums, 1, &dp) == MC_OK);
  CHECK(mc_delete_run(a->lib, a->config, dp, NULL) == MC_OK);
  mc_delete_plan_free(dp);
  mc_transfer_test_stopped = 1;
  CHECK(sync_now(a, b, &ra, &rb) == MC_OK);
  mc_transfer_test_stopped = 0;
  snprintf(sql, sizeof sql, "SELECT count(*) FROM files WHERE path LIKE 'Gone/%s%%'", title);
  CHECK(lib_int(b, sql) == 0);
  CHECK(lib_file_exists(b, t[0].rel) && lib_file_exists(b, t[1].rel));
}

int main(int argc, char **argv) {
  mc_orphans_test_mtime_only = 1; /* make_old() can only reach the modified time */
  const char *scratch = argc > 1 ? argv[1] : ".";
  CHECK(mc_init() == MC_OK);
  char root[1024], sql[2048];
  snprintf(root, sizeof root, "%s/test_sync_files.d", scratch);
  remove_tree(root);
  snprintf(g_bin, sizeof g_bin, "%s/bin", root);
  CHECK(mc_mkdirs(g_bin) == MC_OK);
  mc_transfer_trash = fake_trash;

  check_plan(root);

  static dev a, b;
  dev_paths(&a, root, "a");
  dev_paths(&b, root, "b");
  if (!dev_start(&a) || !dev_start(&b)) return TEST_RESULT();
  track_ref t1, t2, t3, o1;
  add_track(&a, "Low", "Things", 1994, "Song One", 1, 440, &t1);
  add_track(&a, "Low", "Things", 1994, "Song Two", 2, 550, &t2);
  add_track(&a, "Low", "Things", 1994, "Song Three", 3, 660, &t3);
  add_track(&a, "Low", "Other", 1996, "Lone", 1, 330, &o1);
  char things[MC_UID_STRLEN];
  query_text(mc_library_db(a.lib), "SELECT uid FROM albums WHERE title = 'Things'", things,
             sizeof things);

  CHECK(pair(&a, &b) == MC_PAIR_PAIRED);
  /* B has no profile row yet: nothing moves. */
  CHECK(b_files(&b, NULL) == 0);

  /* Song One was imported on A from a file whose hash it knows (files.source_sha256). */
  snprintf(sql, sizeof sql, "UPDATE files SET source_sha256 = '%064d' WHERE track_uid = '%s'", 7,
           t1.uid);
  CHECK(exec(mc_library_db(a.lib), sql) == SQLITE_OK);

  /* B: everything, originals. They arrive byte for byte, at the same organised paths. */
  set_profile(&b, b.uid, 0, NULL);
  mc_sync_result ra, rb;
  CHECK(sync_now(&a, &b, &ra, &rb) == MC_OK);
  CHECK(rb.files_received == 4 && rb.files_missing == 0 && rb.files_corrupt == 0);
  /* The closing progress carries the file counts, finished. A, serving, knew from B's
   * FILES_PLAN how many it would send, and their size, before the first went: B holds none
   * of them, so that's HAVE_RESP's size, not the estimate from their length. */
  mc_mutex_lock(&b.m);
  CHECK(b.done_total == 4 && b.done_files == 4 && b.done_files_bytes == rb.bytes_received);
  CHECK(b.done_sends_total == 0 && b.done_sends == 0);
  mc_mutex_unlock(&b.m);
  mc_mutex_lock(&a.m);
  CHECK(a.sends_ahead == 4 && a.done_sends_total == 4 && a.done_sends == 4);
  CHECK(a.done_sends_bytes == b.done_files_bytes);
  mc_mutex_unlock(&a.m);
  CHECK(ra.files_sent == 4 && ra.bytes_sent == rb.bytes_received && rb.bytes_received > 0);
  CHECK(b_files(&b, NULL) == 4);
  CHECK(files_match(&b));
  {
    track_ref *all[] = {&t1, &t2, &t3, &o1};
    for (int i = 0; i < 4; i++) {
      char pa[2048], pb[2048], ha[65], hb[65];
      abs_path(&a, all[i]->rel, pa, sizeof pa);
      abs_path(&b, all[i]->rel, pb, sizeof pb);
      file_sha(pa, ha);
      file_sha(pb, hb);
      CHECK(ha[0] && !strcmp(ha, hb));
      snprintf(sql, sizeof sql,
               "SELECT count(*) FROM files WHERE track_uid = '%s' AND path = '%s'"
               " AND sha256 = '%s' AND source_file_uid IS NULL AND source_peer_uid = '%s'"
               " AND format = 'wav'",
               all[i]->uid, all[i]->rel, ha, a.uid);
      CHECK(lib_int(&b, sql) == 1);
      /* A imported it, so had no hash for it: it hashed it to send it, and kept that. */
      snprintf(sql, sizeof sql, "SELECT count(*) FROM files WHERE uid = '%s' AND sha256 = '%s'",
               all[i]->file, ha);
      CHECK(lib_int(&a, sql) == 1);
    }
  }
  /* The source hash came along with the original. */
  snprintf(sql, sizeof sql, "SELECT count(*) FROM files WHERE track_uid = '%s'"
                            " AND source_sha256 = '%064d'", t1.uid, 7);
  CHECK(lib_int(&b, sql) == 1);
  CHECK(lib_int(&b, "SELECT count(*) FROM files WHERE source_sha256 IS NOT NULL") == 1);
  CHECK(a.files_progress > 0 && b.files_progress > 0);
  /* Nothing more to do: a second session moves nothing, and carries B's sync_status. */
  CHECK(sync_now(&b, &a, &rb, &ra) == MC_OK);
  CHECK(rb.files_received == 0 && ra.files_received == 0 && rb.files_deleted == 0);
  /* The last activity is still the first session's, on both sides; the second moved nothing. */
  {
    mc_sync_activity act;
    char text[128];
    CHECK(mc_sync_get_last_activity(b.sync, &act) == MC_OK);
    CHECK(act.when_ms > 0 && act.received == 4 && act.sent == 0 && act.deleted == 0);
    mc_sync_activity_text(&act, text, sizeof text);
    CHECK(!strcmp(text, "Last sync: \xe2\x86\x93 4"));
    CHECK(mc_sync_get_last_activity(a.sync, &act) == MC_OK);
    CHECK(act.when_ms > 0 && act.received == 0 && act.sent == 4);
    CHECK(!mc_sync_result_changed(&rb) && !mc_sync_result_changed(&ra));
  }
  /* A, the archive, found itself complete in the first confirmed session (the pairing one
   * fetched nothing, unconfirmed); its sync_status is written before the next group
   * exchange, so both have it now. */
  snprintf(sql, sizeof sql,
           "SELECT count(*) FROM sync_status WHERE device_uid = '%s' AND expected = 4 AND ok = 4",
           a.uid);
  CHECK(group_int(&a, sql) == 1 && group_int(&b, sql) == 1);
  snprintf(sql, sizeof sql,
           "SELECT count(*) FROM sync_status WHERE device_uid = '%s' AND expected = 4 AND ok = 4"
           " AND missing = 0 AND corrupt = 0 AND bytes > 0 AND verified_ms > 0",
           b.uid);
  CHECK(group_int(&b, sql) == 1 && group_int(&a, sql) == 1);
  {
    char g1[MC_DIGEST_STRLEN], g2[MC_DIGEST_STRLEN];
    mc_sync_db *sdb = NULL;
    g1[0] = g2[0] = '\0';
    if (mc_sync_db_open(a.config, &sdb) == MC_OK) mc_rows_vv_digest(mc_sync_db_handle(sdb), g1);
    mc_sync_db_close(sdb);
    sdb = NULL;
    if (mc_sync_db_open(b.config, &sdb) == MC_OK) mc_rows_vv_digest(mc_sync_db_handle(sdb), g2);
    mc_sync_db_close(sdb);
    CHECK(g1[0] && !strcmp(g1, g2)); /* the status write didn't unsettle the group data */
  }

  /* A cover that is only an image file beside the originals, none of which embeds it (as
   * an import's downloaded art is): B already holds the files, and the next session brings
   * the cover, byte for byte. Other has no art and gets none; a later session asks again
   * for nothing. */
  {
    char cover_a[2048], cover_b[2048], ha[65], hb[65];
    snprintf(cover_a, sizeof cover_a, "%s/Low/Things (1994)/cover.jpg", a.libdir);
    snprintf(cover_b, sizeof cover_b, "%s/Low/Things (1994)/cover.jpg", b.libdir);
    FILE *f = mc_fopen(cover_a, "wb");
    CHECK(f != NULL);
    if (f) {
      static const unsigned char head[] = {0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 'J', 'F', 'I', 'F'};
      fwrite(head, 1, sizeof head, f);
      for (int i = 0; i < 200000; i++) fputc(i * 7 & 0xFF, f); /* spans several frames */
      fclose(f);
    }
    file_sha(cover_a, ha);
    CHECK(mc_library_begin_write(a.lib) == MC_OK);
    snprintf(sql, sizeof sql, "UPDATE albums SET art_hash = '%s' WHERE uid = '%s'", ha, things);
    CHECK(exec(mc_library_db(a.lib), sql) == SQLITE_OK);
    CHECK(mc_library_commit(a.lib) == MC_OK);
    CHECK(!mc_file_exists(cover_b));
    CHECK(sync_now(&a, &b, &ra, &rb) == MC_OK);
    CHECK(rb.files_received == 0 && rb.covers_received == 1 && ra.covers_received == 0);
    file_sha(cover_b, hb);
    CHECK(ha[0] && !strcmp(ha, hb));
    CHECK(!lib_file_exists(&b, "Low/Other (1996)/cover.jpg"));
    CHECK(sync_now(&b, &a, &rb, &ra) == MC_OK);
    CHECK(rb.covers_received == 0 && ra.covers_received == 0);

    /* The user chooses a cover on A, a PNG, where B has that JPEG: B's replaced by it, the JPEG
     * going so the PNG is what's found, and a later session has nothing to do. */
    test_image mine = test_image_make(1, 5, 48);
    CHECK(mc_album_art_set(a.lib, things, mine.data, mine.len) == MC_OK);
    char png_a[2048], png_b[2048], hpa[65], hpb[65];
    snprintf(png_a, sizeof png_a, "%s/Low/Things (1994)/cover.png", a.libdir);
    snprintf(png_b, sizeof png_b, "%s/Low/Things (1994)/cover.png", b.libdir);
    CHECK(!mc_file_exists(cover_a));
    file_sha(png_a, hpa);
    CHECK(sync_now(&a, &b, &ra, &rb) == MC_OK);
    CHECK(rb.covers_received == 1 && ra.covers_received == 0);
    CHECK(!mc_file_exists(cover_b));
    file_sha(png_b, hpb);
    CHECK(hpa[0] && !strcmp(hpa, hpb));
    CHECK(sync_now(&b, &a, &rb, &ra) == MC_OK);
    CHECK(rb.covers_received == 0 && ra.covers_received == 0);
    free(mine.data);

    /* And back from B, as a JPEG again. */
    test_image again = test_image_make(0, 6, 48);
    CHECK(mc_album_art_set(b.lib, things, again.data, again.len) == MC_OK);
    file_sha(cover_b, hb);
    CHECK(sync_now(&b, &a, &rb, &ra) == MC_OK);
    CHECK(ra.covers_received == 1);
    file_sha(cover_a, ha);
    CHECK(hb[0] && !strcmp(ha, hb));
    CHECK(!mc_file_exists(png_a));
    free(again.data);

    /* A peer whose cover isn't the chosen image isn't taken for having it: A's file is swapped
     * for another behind the row's back, and B keeps what it has until the real one comes. */
    test_image third = test_image_make(0, 7, 48);
    char row[65], before[65];
    CHECK(mc_album_art_set(a.lib, things, third.data, third.len) == MC_OK);
    file_sha(cover_a, row);
    file_sha(cover_b, before);
    f = mc_fopen(cover_a, "wb"); /* not the image the row says */
    CHECK(f != NULL);
    if (f) {
      fwrite("\xFF\xD8\xFF\xE0 stale", 1, 10, f);
      fclose(f);
    }
    CHECK(sync_now(&a, &b, &ra, &rb) == MC_OK);
    CHECK(rb.covers_received == 0);
    file_sha(cover_b, hb);
    CHECK(!strcmp(hb, before));
    /* A's cover is back: the next session brings it. */
    f = mc_fopen(cover_a, "wb");
    CHECK(f != NULL);
    if (f) {
      fwrite(third.data, 1, third.len, f);
      fclose(f);
    }
    CHECK(sync_now(&a, &b, &ra, &rb) == MC_OK);
    CHECK(rb.covers_received == 1);
    file_sha(cover_b, hb);
    CHECK(!strcmp(hb, row));
    free(third.data);
  }

  /* A track with no album arrives in its artist's folder, as import files it, and goes again
   * when it's deleted. Each session has a side playing a version without FILES_PLAN (A,
   * then B), which would end it on one: the other sends none, and announces nothing. */
  {
    track_ref loose;
    add_track(&a, "Low", NULL, 0, "Loose", 0, 770, &loose);
    mc_sync_set_test_no_files_plan(a.sync, 1);
    CHECK(sync_now(&a, &b, &ra, &rb) == MC_OK);
    mc_sync_set_test_no_files_plan(a.sync, 0);
    CHECK(rb.files_received == 1);
    mc_mutex_lock(&a.m);
    CHECK(a.done_sends_total == 0 && a.done_sends == 1);
    mc_mutex_unlock(&a.m);
    mc_mutex_lock(&b.m);
    CHECK(b.done_total == 1 && b.done_files == 1);
    mc_mutex_unlock(&b.m);
    CHECK(lib_int(&b, "SELECT count(*) FROM files f JOIN tracks t ON t.uid = f.track_uid"
                      " WHERE f.path = 'Low/Loose.wav' AND t.album_uid IS NULL") == 1);
    CHECK(lib_file_exists(&b, "Low/Loose.wav"));
    CHECK(mc_library_begin_write(a.lib) == MC_OK);
    snprintf(sql, sizeof sql, "DELETE FROM tracks WHERE uid = '%s'", loose.uid);
    CHECK(exec(mc_library_db(a.lib), sql) == SQLITE_OK);
    CHECK(mc_library_commit(a.lib) == MC_OK);
    abs_path(&a, loose.rel, sql, sizeof sql);
    mc_remove(sql);
    mc_sync_set_test_no_files_plan(b.sync, 1);
    CHECK(sync_now(&a, &b, &ra, &rb) == MC_OK);
    mc_sync_set_test_no_files_plan(b.sync, 0);
    CHECK(b_files(&b, NULL) == 4);
  }

  /* B: Opus at 64 kbps. A transcodes; B swaps its WAVs for Opus files. B asks for the
   * encodes ahead (encode-ahead), so each FILE_REQ finds its track queued, being encoded or
   * in the cache, and nothing is encoded twice. The cache is trimmed once A is idle. */
  set_profile(&b, b.uid, 64, NULL);
  mc_encode_stats before, after;
  mc_encode_pool_stats(a.sync->enc, &before);
  CHECK(sync_now(&a, &b, &ra, &rb) == MC_OK);
  mc_encode_pool_stats(a.sync->enc, &after);
  CHECK(after.encoded - before.encoded == 4);
  CHECK(after.unasked == before.unasked);
  CHECK(after.trims > before.trims);
  CHECK(after.peak >= 1 && after.peak <= (mc_cpu_count() > 2 ? mc_cpu_count() - 1 : 1));
  CHECK(rb.files_received == 4 && rb.files_deleted == 4 && rb.files_missing == 0);
  CHECK(b_files(&b, NULL) == 4);
  CHECK(b_files(&b, "format = 'opus' AND bitrate_kbps = 64") == 4);
  CHECK(files_match(&b));
  snprintf(sql, sizeof sql, "source_file_uid = '%s' AND source_peer_uid = '%s'", t1.file, a.uid);
  CHECK(b_files(&b, sql) == 1);
  CHECK(lib_int(&b, "SELECT count(*) FROM files WHERE path = 'Low/Things (1994)/01 Song One.opus'") == 1);
  CHECK(!lib_file_exists(&b, t1.rel));
  {
    char cached[2048], side[2048], sha[65], got[65], p[2048];
    int64_t size, mtime, side_size, side_mtime;
    snprintf(cached, sizeof cached, "%s/transcode-cache/%s/opus-64.opus", a.config, t1.file);
    snprintf(side, sizeof side, "%s/transcode-cache/%s/opus-64.sha256", a.config, t1.file);
    CHECK(mc_file_exists(cached));
    /* Its sidecar has the hash B checked it against, at the file's size and mtime. */
    file_sha(cached, sha);
    CHECK(mc_file_info(cached, &size, &mtime) == MC_OK);
    CHECK(mc_transcode_sha_read(cached, got, &side_size, &side_mtime) == MC_OK);
    CHECK(!strcmp(got, sha) && side_size == size && side_mtime == mtime);
    snprintf(sql, sizeof sql, "SELECT count(*) FROM files WHERE track_uid = '%s' AND sha256 = '%s'",
             t1.uid, sha);
    CHECK(lib_int(&b, sql) == 1);

    /* B loses its copy and fetches it again. A sidecar that matches the file is what A
     * sends, unread: a wrong hash in it makes the copy fail B's check, twice. */
    const char *rel = "Low/Things (1994)/01 Song One.opus";
    snprintf(sql, sizeof sql, "DELETE FROM files WHERE track_uid = '%s'", t1.uid);
    CHECK(exec(mc_library_db(b.lib), sql) == SQLITE_OK);
    abs_path(&b, rel, p, sizeof p);
    CHECK(mc_remove(p) == MC_OK);
    char wrong[65];
    snprintf(wrong, sizeof wrong, "%064d", 0);
    CHECK(mc_transcode_sha_write(cached, wrong, size, mtime) == MC_OK);
    CHECK(sync_now(&a, &b, &ra, &rb) == MC_OK);
    CHECK(rb.files_received == 0 && rb.files_corrupt == 1);
    CHECK(!lib_file_exists(&b, rel));
    /* A stale one (the file's mtime has moved on) is ignored: A hashes the file, B gets it,
     * and the sidecar is right again. */
    CHECK(mc_transcode_sha_write(cached, wrong, size, mtime - 1000) == MC_OK);
    CHECK(sync_now(&a, &b, &ra, &rb) == MC_OK);
    CHECK(rb.files_received == 1 && rb.files_corrupt == 0);
    CHECK(lib_file_exists(&b, rel) && files_match(&b));
    CHECK(mc_transcode_sha_read(cached, got, &side_size, &side_mtime) == MC_OK);
    CHECK(!strcmp(got, sha) && side_size == size && side_mtime == mtime);
    CHECK(mc_file_exists(side));
  }
  CHECK(b_files(&a, NULL) == 4 && lib_file_exists(&a, t1.rel)); /* the archive keeps all */

  /* A selection: album Things only. Other's file goes, and its folder with it. */
  set_profile(&b, b.uid, 64, things);
  CHECK(sync_now(&a, &b, &ra, &rb) == MC_OK);
  CHECK(rb.files_deleted == 1 && b_files(&b, NULL) == 3);
  {
    char dir[2048];
    snprintf(dir, sizeof dir, "%s/Low/Other (1996)", b.libdir);
    CHECK(!mc_file_exists(dir));
    snprintf(dir, sizeof dir, "%s/Low/Things (1994)", b.libdir);
    CHECK(mc_file_exists(dir));
  }

  /* Orphans, of any type: into Other Files, on B and on the archive alike, where they were in
   * the library folder. New ones are left alone. test_orphans.c has the rest of what a sweep
   * does and doesn't take. */
  {
    char dir[1100], old_b[1200], new_b[1200], old_a[1200], text[1200], part[1200];
    snprintf(dir, sizeof dir, "%s/Junk", b.libdir);
    CHECK(mc_mkdirs(dir) == MC_OK);
    snprintf(old_b, sizeof old_b, "%s/old.mp3", dir);
    snprintf(new_b, sizeof new_b, "%s/new.mp3", dir);
    snprintf(text, sizeof text, "%s/notes.txt", dir);
    snprintf(part, sizeof part, "%s/half.opus.part", dir);
    CHECK(write_bytes(old_b, "x") && write_bytes(new_b, "y") && write_bytes(text, "z") &&
          write_bytes(part, "p"));
    make_old(old_b);
    make_old(text);
    make_old(part);
    int binned = g_binned;
    snprintf(dir, sizeof dir, "%s/Junk", a.libdir);
    CHECK(mc_mkdirs(dir) == MC_OK);
    snprintf(old_a, sizeof old_a, "%s/old.mp3", dir);
    CHECK(write_bytes(old_a, "x"));
    make_old(old_a);
    CHECK(sync_now(&a, &b, &ra, &rb) == MC_OK);
    CHECK(!mc_file_exists(old_b) && mc_file_exists(new_b) && !mc_file_exists(text));
    CHECK(!mc_file_exists(part));
    CHECK(rb.files_unknown == 3 && rb.files_deleted == 0);
    CHECK(g_binned == binned); /* nothing to the trash */
    for (const char *const *n = (const char *const[]){"old.mp3", "notes.txt", "half.opus.part", NULL}; *n; n++) {
      char aside[1300];
      snprintf(aside, sizeof aside, "%s/Other Files/Junk/%s", b.libdir, *n);
      CHECK(mc_file_exists(aside));
    }
    CHECK(!mc_file_exists(old_a) && ra.files_unknown == 1 && ra.files_deleted == 0);
    snprintf(old_a, sizeof old_a, "%s/Other Files/Junk/old.mp3", a.libdir);
    CHECK(mc_file_exists(old_a));
  }

  /* Reconcile deletes only inside the library folder. Rows of Other (unwanted on B) whose
   * paths lead outside it, as a damaged row's might, lose their rows but not the files:
   * "../", an absolute path, and a folder that links outside. An unknown file behind the link
   * isn't seen. An orphan's folders go once they're empty; an old cover there is an orphan too. */
  {
    char out[1100], up[1200], absf[1200], via[1200], stray[1200], link[1100], p[1300];
    snprintf(out, sizeof out, "%s/b/outside", root);
    CHECK(mc_mkdirs(out) == MC_OK);
    snprintf(up, sizeof up, "%s/up.mp3", out);
    snprintf(absf, sizeof absf, "%s/abs.mp3", out);
    snprintf(via, sizeof via, "%s/via.mp3", out);
    snprintf(stray, sizeof stray, "%s/stray.mp3", out);
    CHECK(write_bytes(up, "u") && write_bytes(absf, "a") && write_bytes(via, "v") &&
          write_bytes(stray, "s"));
    make_old(stray);
    snprintf(link, sizeof link, "%s/Linked", b.libdir);
    int linked = make_dir_link(link, out);
    if (!linked) fprintf(stderr, "can't make a folder link; skipping that case\n");
    const char *rels[] = {"../outside/up.mp3", absf, "Linked/via.mp3"};
    for (int i = 0; i < (linked ? 3 : 2); i++) {
      char fu[MC_UID_STRLEN];
      mc_uid_new(fu);
      snprintf(sql, sizeof sql,
               "INSERT INTO files (uid, track_uid, path, format, bitrate_kbps, size_bytes,"
               " mtime_ms, source_file_uid, source_peer_uid)"
               " VALUES ('%s', '%s', '%s', 'mp3', 64, 1, 0, '%s', '%s')",
               fu, o1.uid, rels[i], o1.file, a.uid);
      CHECK(exec(mc_library_db(b.lib), sql) == SQLITE_OK);
    }
    snprintf(p, sizeof p, "%s/Stray/Album", b.libdir);
    CHECK(mc_mkdirs(p) == MC_OK);
    snprintf(p, sizeof p, "%s/Stray/Album/cover.jpg", b.libdir);
    CHECK(write_bytes(p, "c"));
    make_old(p);
    snprintf(p, sizeof p, "%s/Stray/Album/old.flac", b.libdir);
    CHECK(write_bytes(p, "f"));
    make_old(p);
    CHECK(sync_now(&a, &b, &ra, &rb) == MC_OK);
    snprintf(sql, sizeof sql, "SELECT count(*) FROM files WHERE track_uid = '%s'", o1.uid);
    CHECK(lib_int(&b, sql) == 0);
    CHECK(mc_file_exists(up) && mc_file_exists(absf) && mc_file_exists(via) &&
          mc_file_exists(stray));
    CHECK(rb.files_unknown == 2 && !mc_file_exists(p));
    snprintf(p, sizeof p, "%s/Stray", b.libdir);
    CHECK(!mc_file_exists(p));
    CHECK(lib_file_exists(&b, "Low/Things (1994)/01 Song One.opus"));
    if (linked) {
#ifdef _WIN32
      CHECK(mc_rmdir(link) == MC_OK);
#else
      CHECK(mc_remove(link) == MC_OK);
#endif
    }
    CHECK(mc_file_exists(via)); /* removing the link left its target alone */
    remove_tree(out);
  }

  /* A track deleted on B: the archive removes its file too. */
  {
    CHECK(mc_library_begin_write(b.lib) == MC_OK);
    snprintf(sql, sizeof sql, "DELETE FROM tracks WHERE uid = '%s'", t3.uid);
    CHECK(exec(mc_library_db(b.lib), sql) == SQLITE_OK);
    CHECK(mc_library_commit(b.lib) == MC_OK);
    CHECK(sync_now(&b, &a, &rb, &ra) == MC_OK);
    CHECK(!lib_file_exists(&a, t3.rel));
    snprintf(sql, sizeof sql, "SELECT count(*) FROM files WHERE track_uid = '%s'", t3.uid);
    CHECK(lib_int(&a, sql) == 0);
    CHECK(lib_file_exists(&a, t1.rel));
  }

  /* An original imported on B, wanted there as Opus: it goes to the archive first, then B
   * swaps it for an Opus copy and deletes it once the archive holds it verified. One
   * session does it all, even with B initiating: the archive takes the first file turn. */
  {
    track_ref m1;
    add_track(&b, "Low", "Things", 1994, "Mine", 9, 770, &m1);
    char imported[65];
    {
      char p[2048];
      abs_path(&b, m1.rel, p, sizeof p);
      file_sha(p, imported);
    }
    CHECK(sync_now(&b, &a, &rb, &ra) == MC_OK);
    CHECK(ra.files_received == 1 && rb.files_received == 1);
    CHECK(!lib_file_exists(&b, m1.rel));
    snprintf(sql, sizeof sql,
             "SELECT count(*) FROM files WHERE track_uid = '%s' AND format = 'opus'"
             " AND source_file_uid IS NOT NULL",
             m1.uid);
    CHECK(lib_int(&b, sql) == 1);
    snprintf(sql, sizeof sql,
             "SELECT count(*) FROM files WHERE track_uid = '%s' AND sha256 = '%s'"
             " AND source_peer_uid = '%s' AND source_file_uid IS NULL",
             m1.uid, imported, b.uid);
    CHECK(lib_int(&a, sql) == 1);
    CHECK(files_match(&b));
  }

  /* Verification. A fast check passes; a wrong recorded hash only fails a deep one, which
   * deletes the copy; the next session fetches it again. */
  {
    mc_verify_result v;
    CHECK(mc_sync_verify(b.sync, MC_VERIFY_FAST, &v) == MC_OK);
    CHECK(v.checked == 3 && v.ok == 3 && v.failed == 0);
    snprintf(sql, sizeof sql,
             "UPDATE files SET sha256 = '%064d' WHERE track_uid = '%s'", 0, t1.uid);
    CHECK(exec(mc_library_db(b.lib), sql) == SQLITE_OK);
    CHECK(mc_sync_verify(b.sync, MC_VERIFY_FAST, &v) == MC_OK);
    CHECK(v.failed == 0);
    CHECK(mc_sync_verify(b.sync, MC_VERIFY_DEEP, &v) == MC_OK);
    CHECK(v.checked == 3 && v.failed == 1 && v.deleted == 1);
    CHECK(b_files(&b, NULL) == 2);
    snprintf(sql, sizeof sql,
             "SELECT missing FROM sync_status WHERE device_uid = '%s'", b.uid);
    CHECK(group_int(&b, sql) == 1);
    CHECK(sync_now(&b, &a, &rb, &ra) == MC_OK);
    CHECK(rb.files_received == 1 && b_files(&b, NULL) == 3 && files_match(&b));

    /* A file changed on disk fails the fast check after a session, and comes back in the
     * next one. */
    char p[2048];
    snprintf(p, sizeof p, "%s/Low/Things (1994)/02 Song Two.opus", b.libdir);
    FILE *f = mc_fopen(p, "ab");
    CHECK(f != NULL);
    if (f) {
      fputs("extra", f);
      fclose(f);
    }
    CHECK(sync_now(&a, &b, &ra, &rb) == MC_OK);
    CHECK(rb.files_deleted == 1 && b_files(&b, NULL) == 2);
    CHECK(sync_now(&a, &b, &ra, &rb) == MC_OK);
    CHECK(rb.files_received == 1 && b_files(&b, NULL) == 3 && files_match(&b));

    /* A deep check on the archive records hashes of its own originals and deletes none. */
    CHECK(mc_sync_verify(a.sync, MC_VERIFY_DEEP, &v) == MC_OK);
    CHECK(v.failed == 0 && v.deleted == 0 && v.checked == 4);
    CHECK(lib_int(&a, "SELECT count(*) FROM files WHERE sha256 IS NULL") == 0);
    CHECK(files_match(&a));
  }
  CHECK(mc_sync_verify(NULL, MC_VERIFY_FAST, NULL) == MC_ERR_INVALID_ARG);

  /* An import on A swaps Song One's original for a better file, as tagger.c does: new file,
   * the files row updated in place, then the old file removed. B's Opus copy was made from
   * the old file, so it's stale: B fetches a copy of the new one and drops the old. */
  {
    char old_opus[MC_UID_STRLEN], p[2048], new_rel[256];
    snprintf(sql, sizeof sql, "SELECT uid FROM files WHERE track_uid = '%s'", t1.uid);
    query_text(mc_library_db(b.lib), sql, old_opus, sizeof old_opus);
    snprintf(new_rel, sizeof new_rel, "Low/Things (1994)/01 Song One (2).wav");
    abs_path(&a, new_rel, p, sizeof p);
    CHECK(write_wav(p, 1500, 880));
    int64_t size = 0, mtime = 0;
    CHECK(mc_file_info(p, &size, &mtime) == MC_OK);
    mc_db_album album = {0};
    album.existing_uid = things;
    mc_db_track row = {0};
    row.path = new_rel;
    row.format = "wav";
    row.bitrate_kbps = 1411;
    row.size_bytes = size;
    row.mtime_ms = mtime;
    row.duration_ms = 1500;
    row.track_uid = t1.uid;
    row.replace_file_uid = t1.file;
    CHECK(mc_import_db_write(a.lib, &album, &row, 1) == MC_OK);
    abs_path(&a, t1.rel, p, sizeof p);
    CHECK(mc_remove(p) == MC_OK);
    char new_file[MC_UID_STRLEN];
    snprintf(sql, sizeof sql, "SELECT uid FROM files WHERE track_uid = '%s'", t1.uid);
    query_text(mc_library_db(a.lib), sql, new_file, sizeof new_file);
    CHECK(new_file[0] && strcmp(new_file, t1.file) != 0);

    CHECK(sync_now(&a, &b, &ra, &rb) == MC_OK);
    CHECK(rb.files_received == 1 && rb.files_deleted == 1 && rb.files_missing == 0);
    snprintf(sql, sizeof sql,
             "SELECT count(*) FROM files f JOIN tracks t ON t.uid = f.track_uid"
             " WHERE f.track_uid = '%s' AND f.format = 'opus' AND f.source_file_uid = '%s'"
             " AND f.file_rev = t.file_rev AND t.file_rev IS NOT NULL",
             t1.uid, new_file);
    CHECK(lib_int(&b, sql) == 1);
    snprintf(sql, sizeof sql, "SELECT count(*) FROM files WHERE track_uid = '%s'", t1.uid);
    CHECK(lib_int(&b, sql) == 1);
    snprintf(sql, sizeof sql, "SELECT count(*) FROM files WHERE uid = '%s'", old_opus);
    CHECK(lib_int(&b, sql) == 0);
    /* The new copy landed beside the old one, and has its name now that's gone. */
    char b_rel[256];
    snprintf(sql, sizeof sql, "SELECT path FROM files WHERE track_uid = '%s'", t1.uid);
    query_text(mc_library_db(b.lib), sql, b_rel, sizeof b_rel);
    CHECK_TEXT(b_rel, "Low/Things (1994)/01 Song One.opus");
    CHECK(lib_file_exists(&b, b_rel));
    CHECK(files_match(&b));
    /* Settled: nothing more moves. */
    CHECK(sync_now(&a, &b, &ra, &rb) == MC_OK);
    CHECK(rb.files_received == 0 && rb.files_deleted == 0);

    /* A has lost a track B wants: B notes that it hasn't it, for the waiting tracks, and
     * forgets that once it has. */
    char aside[2064], b_two[256];
    abs_path(&a, t2.rel, p, sizeof p);
    snprintf(aside, sizeof aside, "%s.aside", p);
    CHECK(mc_rename(p, aside, 0) == MC_OK);
    snprintf(sql, sizeof sql, "SELECT path FROM files WHERE track_uid = '%s'", t2.uid);
    query_text(mc_library_db(b.lib), sql, b_two, sizeof b_two);
    char b_abs[2048];
    abs_path(&b, b_two, b_abs, sizeof b_abs);
    CHECK(mc_remove(b_abs) == MC_OK);
    snprintf(sql, sizeof sql, "DELETE FROM files WHERE track_uid = '%s'", t2.uid);
    CHECK(exec(mc_library_db(b.lib), sql) == SQLITE_OK);
    snprintf(sql, sizeof sql, "SELECT count(*) FROM peer_lacks WHERE track_uid = '%s'", t2.uid);
    CHECK(sync_now(&a, &b, &ra, &rb) == MC_OK);
    CHECK(rb.files_received == 0);
    CHECK(group_int(&b, sql) == 1);
    CHECK(mc_rename(aside, p, 0) == MC_OK);
    CHECK(sync_now(&a, &b, &ra, &rb) == MC_OK);
    CHECK(rb.files_received == 1);
    CHECK(group_int(&b, sql) == 0);
    CHECK(files_match(&b));
  }

  /* An original imported on B, its whole album deleted on A: B's sync trashes it with a record,
   * so taking it back out of the trash brings the album back rather than a sweep taking it. */
  {
    track_ref own;
    set_profile(&b, b.uid, 0, NULL); /* B keeps it: everything, originals */
    add_track(&b, "Own", "Own Album", 2001, "Own Song", 1, 880, &own);
    CHECK(sync_now(&b, &a, &rb, &ra) == MC_OK);
    CHECK(lib_file_exists(&a, own.rel) && lib_file_exists(&b, own.rel));
    char album[MC_UID_STRLEN];
    query_text(mc_library_db(a.lib), "SELECT uid FROM albums WHERE title = 'Own Album'", album,
               sizeof album);
    mc_delete_plan *dp = NULL;
    const char *albums[] = {album};
    CHECK(mc_delete_plan_new(a.lib, MC_DELETE_ALBUMS, albums, 1, &dp) == MC_OK);
    CHECK(mc_delete_run(a.lib, a.config, dp, NULL) == MC_OK);
    mc_delete_plan_free(dp);
    int binned = g_binned;
    CHECK(sync_now(&b, &a, &rb, &ra) == MC_OK);
    CHECK(!lib_file_exists(&b, own.rel) && g_binned == binned + 1);
    CHECK(lib_int(&b, "SELECT count(*) FROM albums WHERE title = 'Own Album'") == 0);
    char from[1300], back[2048];
    snprintf(from, sizeof from, "%s%c%d-01 Own Song.wav", g_bin, MC_PATH_SEP, binned);
    snprintf(back, sizeof back, "%s/%s", b.libdir, own.rel);
    char dir[2048];
    snprintf(dir, sizeof dir, "%s/Own/Own Album (2001)", b.libdir);
    CHECK(mc_mkdirs(dir) == MC_OK);
    CHECK(mc_rename(from, back, 0) == MC_OK);
    int restored = 0, tracks = 0;
    CHECK(mc_delete_restore(b.lib, b.config, &restored, &tracks) == MC_OK);
    CHECK(restored == 1 && tracks == 1);
    CHECK(lib_int(&b, "SELECT count(*) FROM albums WHERE title = 'Own Album'") == 1);
    snprintf(sql, sizeof sql, "SELECT count(*) FROM files WHERE path = '%s'", own.rel);
    CHECK(lib_int(&b, sql) == 1);
    /* A session after it keeps the file, and A has the music again. */
    CHECK(sync_now(&b, &a, &rb, &ra) == MC_OK);
    CHECK(lib_file_exists(&b, own.rel) && lib_file_exists(&a, own.rel));
  }

  /* The app stops after a session deleted rows and before it removed their files. What's left
   * isn't music to import: a sweep removes it, and so does the next session. */
  {
    track_ref t[2];
    delete_and_stop(&a, &b, "Swept", t);
    mc_orphans_args args = {.lib = b.lib, .config_dir = b.config, .settled = all_settled, .keep_music = 1};
    mc_orphans_result r;
    CHECK(mc_orphans_sweep(&args, &r) == MC_OK);
    /* Song Three, whose row was deleted by hand above, is there to offer; these aren't. */
    for (int i = 0; r.found && i < r.found->music_count; i++)
      CHECK(!strstr(r.found->music[i], "Gone"));
    mc_music_scan_free(r.found);
    CHECK(!lib_file_exists(&b, t[0].rel) && !lib_file_exists(&b, t[1].rel));
    CHECK(!lib_file_exists(&b, "Gone"));
    CHECK(lib_int(&b, "SELECT count(*) FROM dropped_files") == 0);

    /* One the user has put another file in place of since is theirs, and stays. */
    char p[2048];
    delete_and_stop(&a, &b, "Synced", t);
    abs_path(&b, t[1].rel, p, sizeof p);
    CHECK(write_wav(p, 1700, 990));
    CHECK(sync_now(&a, &b, &ra, &rb) == MC_OK);
    CHECK(rb.files_deleted == 1);
    CHECK(!lib_file_exists(&b, t[0].rel) && lib_file_exists(&b, t[1].rel));
    CHECK(lib_int(&b, "SELECT count(*) FROM dropped_files") == 0);
    CHECK(lib_int(&b, "SELECT count(*) FROM dropped_records") == 0);
  }

  /* B goes from Opus to a budget that originals fit, but its disk has room for one of them at a
   * time beside the copies they replace: they come over several sessions. */
  {
    set_profile(&b, b.uid, 64, NULL);
    CHECK(sync_now(&a, &b, &ra, &rb) == MC_OK);
    int64_t opus = lib_int(&b, "SELECT count(*) FROM files WHERE format = 'opus'");
    CHECK(opus > 1);
    mc_sync_profile *p = NULL;
    CHECK(mc_sync_get_profile(b.sync, b.uid, &p) == MC_OK);
    if (p) {
      p->format.format = MC_FORMAT_AUTO;
      p->format.bitrate_kbps = 0;
      p->budget_enabled = 1;
      p->budget_bytes = (int64_t)1 << 30;
      CHECK(mc_sync_set_profile(b.sync, b.uid, p) == MC_OK);
      mc_sync_profile_free(p);
    }
    g_room = lib_int(&a, "SELECT max(size_bytes) FROM files") + 1000;
    mc_sync_test_free_space = little_free;
    CHECK(sync_now(&a, &b, &ra, &rb) == MC_OK);
    CHECK(rb.files_received > 0 && rb.files_received < opus);
    for (int i = 0; i < 40 && lib_int(&b, "SELECT count(*) FROM files WHERE format = 'opus'") > 0; i++)
      sync_now(&a, &b, &ra, &rb);
    CHECK(lib_int(&b, "SELECT count(*) FROM files WHERE format = 'opus'") == 0);
    CHECK(files_match(&b));
    mc_sync_test_free_space = NULL;
  }

  dev_stop(&a);
  dev_stop(&b);

  check_pipeline(root);

  remove_tree(root);
  mc_shutdown();
  return TEST_RESULT();
}
