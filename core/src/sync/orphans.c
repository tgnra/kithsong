/* The orphan sweep. See orphans.h.
 *
 * What the app keeps under the library folder, and how each is kept from the sweep:
 *  - tracks' originals and transcodes: files rows, the only thing that counts as "known";
 *  - what a set-aside library's rows name: merging libraries when pairing (up to v0.9.4) left
 *    tracks it couldn't bring in where they were, out of the library, and they may be the only
 *    copy anywhere (see known_snapshot);
 *  - files of tracks another device deleted, which sync has still to remove (dropped_files in
 *    library.db): a sweep removes those first (mc_transfer_drop_left()), and leaves alone any
 *    it couldn't, rather than offer to import what was just deleted;
 *  - covers: cover/folder/front .jpg/.jpeg/.png (mc_coverart_is_name()) in a folder with a
 *    known file in or under it. There's no row for one, and the album's folder is all that
 *    ties it to anything;
 *  - library.db and anything "library.db-*" at the top (-wal, -shm, -journal);
 *  - library-before-merge-*.db at the top, those set-aside copies, and their -wal or -shm;
 *  - ".merge-restore" at the top, the folder that undoing such a merge worked in;
 *  - ".kithsong-*" anywhere: an edit's copies and backups, the artist refresh's copies (up to
 *    v0.9.4), the library move's write probe, a source run's marker (kithcore/source_run.h). Some have an
 *    edit's journal to answer to, and one kept needlessly costs a little space, where a backup
 *    deleted loses a track;
 *  - the config folder, should the user have put it inside: sync.db, deleted.db, settings.json,
 *    transcode-cache, playlist art and the rest. Sitting at the library
 *    folder itself it's refused outright, since those names could then be anywhere at the top;
 *  - MC_OTHER_FILES_DIR at the top, where the sweep itself puts what it moves.
 * Nothing else is the app's: logs go to stderr, and thumbnails and art caches live in the config
 * or cache folder. In-flight files need no name of their own: a ".part" being received, a
 * "cover.jpg.tmp" being written and an import's copy all belong to someone holding the folder
 * (library/folder_gate.h), so no sweep runs beside them, and they're too young for one anyway.
 * One left by a crash is an orphan like any other.
 *
 * Of the orphans, on desktops, audio files the importer can take (mc_import_classify()) are
 * music: left where they are and offered for importing, with any cover in a folder that has
 * music in or under it, as the import takes the cover from there. The rest are moved into
 * MC_OTHER_FILES_DIR. Android deletes them all, music too.
 *
 * What isn't the app's or the user's to lose, so it's left alone: desktop.ini, KDE's .directory,
 * whatever has Windows' system attribute, and at the top a volume's own folders ($RECYCLE.BIN, System Volume
 * Information, lost+found, and .Trash or .Trash-1000, which mc_trash() itself fills when the
 * library is at the top of a drive). Links and junctions are neither followed nor touched.
 *
 * The order is what makes a file added meanwhile safe. The walk comes first and the rows are
 * read after it, so a file seen in the walk with a row by then is known. Only once the walk has
 * finished without an error is anything judged. Then before each removal the folder must still
 * be free, and the file must still have no row and be as the walk saw it. That last check is
 * also what stands between two apps on one library (config folders differ, so each instance
 * claim passes), which the gate can't see. */
#include "sync/orphans.h"
#include "util/log.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef __ANDROID__
#include <android/log.h>
#endif

#include "kithcore/delete.h"
#include "library/edit_internal.h"
#include "library/folder_gate.h"
#include "sync/archive.h"
#include "sync/sync_db.h"
#include "sync/sync_internal.h"
#include "sync/transfer.h"
#include "library/tidy_internal.h"
#include "tagger/coverart.h"
#include "tagger/tagger_internal.h"
#include "util/db_open.h"
#include "util/pathkey.h"
#include "util/platform.h"

/* What merging libraries when pairing left in the library folder, up to v0.9.4: the copies set
 * aside, "library-before-merge-YYYY-MM-DD.db", and the folder undoing a merge worked in. */
#define OLD_MERGE_PREFIX "library-before-merge-"
#define OLD_MERGE_RESTORE_DIR ".merge-restore"

#ifdef __ANDROID__
int mc_orphans_permanent = 1;
#else
int mc_orphans_permanent = 0;
#endif
int mc_orphans_test_mtime_only = 0;

static mc_status rename_aside(const char *src, const char *dst) {
  return mc_rename(src, dst, 0);
}
mc_status (*mc_orphans_move)(const char *src, const char *dst) = rename_aside;

static const char *log_name(void) {
  return mc_orphans_permanent ? MC_ORPHANS_LOG_REMOVED : MC_ORPHANS_LOG_MOVED;
}

/* A line of the sweep's, on stderr with the rest of core's and, on Android, where stderr goes
 * nowhere, in logcat. */
static void say(const char *fmt, ...) {
  char line[2200];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(line, sizeof line, fmt, ap);
  va_end(ap);
  mc_log("kithcore: orphans: %s\n", line);
#ifdef __ANDROID__
  __android_log_print(ANDROID_LOG_INFO, "kithsong-orphans", "%s", line);
#endif
}

/* --- Lists --- */

typedef struct strs {
  char **items;
  int count, cap;
} strs;

static int strs_take(strs *l, char *s) {
  if (!s) return 0;
  if (l->count == l->cap) {
    int cap = l->cap ? l->cap * 2 : 256;
    char **more = realloc(l->items, (size_t)cap * sizeof *more);
    if (!more) {
      free(s);
      return 0;
    }
    l->items = more;
    l->cap = cap;
  }
  l->items[l->count++] = s;
  return 1;
}

static void strs_clear(strs *l) {
  for (int i = 0; i < l->count; i++) free(l->items[i]);
  free(l->items);
  memset(l, 0, sizeof *l);
}

static int str_cmp(const void *a, const void *b) {
  return strcmp(*(char *const *)a, *(char *const *)b);
}

/* Sorts, for strs_has(), and drops repeats. */
static void strs_sort(strs *l) {
  if (l->count > 1) qsort(l->items, (size_t)l->count, sizeof *l->items, str_cmp);
  int n = 0;
  for (int i = 0; i < l->count; i++) {
    if (n && !strcmp(l->items[n - 1], l->items[i])) free(l->items[i]);
    else l->items[n++] = l->items[i];
  }
  l->count = n;
}

static int strs_has(const strs *l, const char *s) {
  return l->count && bsearch(&s, l->items, (size_t)l->count, sizeof *l->items, str_cmp) != NULL;
}

/* --- What's in the folder --- */

typedef struct found {
  char *rel, *key;
  int64_t newest_ms, mtime_ms;
} found;

typedef struct scan {
  mc_library *lib;
  const mc_orphans_args *args;
  found *files;
  int count, cap;
  strs snapshots; /* the set-aside libraries' file names */
  mc_status st;
} scan;

static void scan_clear(scan *s) {
  for (int i = 0; i < s->count; i++) {
    free(s->files[i].rel);
    free(s->files[i].key);
  }
  free(s->files);
  strs_clear(&s->snapshots);
}

static int starts_with(const char *s, const char *prefix) {
  return !strncmp(s, prefix, strlen(prefix));
}

/* A folder at the top of a drive that's the volume's. name is folded (mc_path_key()). */
static int volume_folder(const char *name) {
  return !strcmp(name, "$recycle.bin") || !strcmp(name, "system volume information") ||
         !strcmp(name, "lost+found") || !strcmp(name, ".trash") || starts_with(name, ".trash-");
}

int mc_orphans_passed_over(const char *key, int is_dir) {
  const char *slash = strrchr(key, '/');
  const char *name = slash ? slash + 1 : key;
  int top = !slash;
  if (starts_with(name, ".kithsong-")) return 1;
  if (is_dir) return top && (volume_folder(name) || !strcmp(name, OLD_MERGE_RESTORE_DIR) || mc_tidy_is_other_files(name));
  return !strcmp(name, "desktop.ini") || !strcmp(name, ".directory") ||
         (top && (starts_with(name, OLD_MERGE_PREFIX) || !strcmp(name, MC_LIBRARY_DB_NAME) ||
                  starts_with(name, MC_LIBRARY_DB_NAME "-")));
}

static int on_entry(void *user, const mc_tree_entry *e) {
  scan *s = user;
  if (s->args->stopping && s->args->stopping(s->args->user)) {
    s->st = MC_ERR_IN_USE;
    return -1;
  }
  if (e->system) return 1; /* the OS's; for a file, 1 is the same as 0 */
  char *rel = mc_library_relpath(s->lib, e->path);
  char *key = rel ? mc_path_key(rel) : NULL;
  if (!key) {
    free(rel);
    s->st = MC_ERR_NOMEM;
    return -1;
  }
  const char *slash = strrchr(key, '/');
  const char *name = slash ? slash + 1 : key;
  int top = !slash, leave = 0;
  if (e->is_dir) {
    leave = mc_same_path(e->path, s->args->config_dir) || mc_orphans_passed_over(key, 1);
    free(rel);
    free(key);
    return leave;
  }
  if (top && starts_with(name, OLD_MERGE_PREFIX)) {
    size_t n = strlen(name);
    if (n > 3 && !strcmp(name + n - 3, ".db") && !strs_take(&s->snapshots, mc_strdup(rel))) {
      free(rel);
      free(key);
      s->st = MC_ERR_NOMEM;
      return -1;
    }
    leave = 1;
  }
  leave = leave || mc_orphans_passed_over(key, 0);
  if (leave) {
    free(rel);
    free(key);
    return 0;
  }
  if (s->count == s->cap) {
    int cap = s->cap ? s->cap * 2 : 1024;
    found *more = realloc(s->files, (size_t)cap * sizeof *more);
    if (!more) {
      free(rel);
      free(key);
      s->st = MC_ERR_NOMEM;
      return -1;
    }
    s->files = more;
    s->cap = cap;
  }
  s->files[s->count++] = (found){rel, key, e->newest_ms, e->mtime_ms};
  return 0;
}

/* --- What the library knows --- */

typedef struct known {
  strs rows;   /* keys of this library's files rows */
  strs others; /* keys of what set-aside libraries' rows name, and of files sync is to remove */
  strs dirs;   /* keys of every folder holding either, at any depth */
} known;

static void known_clear(known *k) {
  strs_clear(&k->rows);
  strs_clear(&k->others);
  strs_clear(&k->dirs);
}

/* Adds every folder above key. */
static int add_dirs(known *k, const char *key) {
  for (const char *p = strchr(key, '/'); p; p = strchr(p + 1, '/')) {
    size_t n = (size_t)(p - key);
    char *dir = malloc(n + 1);
    if (!dir) return 0;
    memcpy(dir, key, n);
    dir[n] = '\0';
    if (!strs_take(&k->dirs, dir)) return 0;
  }
  return 1;
}

/* Every path in table, into list. */
static mc_status read_paths(sqlite3 *db, const char *table, known *k, strs *list) {
  char sql[64];
  snprintf(sql, sizeof sql, "SELECT path FROM %s", table);
  sqlite3_stmt *stmt;
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK)
    return MC_ERR_DB;
  mc_status st = MC_OK;
  int rc;
  while (st == MC_OK && (rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    const char *path = (const char *)sqlite3_column_text(stmt, 0);
    if (!path) continue;
    char *key = mc_path_key(path);
    if (!key || !add_dirs(k, key) || !strs_take(list, key)) st = MC_ERR_NOMEM;
  }
  if (st == MC_OK && rc != SQLITE_DONE) st = MC_ERR_DB;
  sqlite3_finalize(stmt);
  return st;
}

/* A made-up library for profiling, most of whose rows have no file: it says nothing of what a
 * folder should hold. */
#define STRESS_META "stress_library"

/* Whether an edit's swap (it may need its files put back) is unfinished, or this is a stress
 * library, under the caller's read transaction: the rows don't say where things are, or mean
 * to. -1 on an error. */
static int unsettled(sqlite3 *db) {
  sqlite3_stmt *stmt;
  if (sqlite3_prepare_v2(db,
                         "SELECT 1 FROM meta WHERE key IN ('" MC_EDIT_SWAP_META "', '" STRESS_META "')"
                         " AND coalesce(value, '') <> ''",
                         -1, &stmt, NULL) != SQLITE_OK)
    return -1;
  int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  return rc == SQLITE_ROW ? 1 : rc == SQLITE_DONE ? 0 : -1;
}

/* The rows of a set-aside library. A copy that can't be read may be the only word on files a
 * merge left behind, so that's an error, not a copy to skip. */
static mc_status known_snapshot(mc_library *lib, const char *name, known *k) {
  char *abs = mc_library_abspath(lib, name);
  sqlite3 *db = NULL;
  mc_status st = abs ? MC_ERR_DB : MC_ERR_NOMEM;
  if (abs && mc_db_open(abs, &db, SQLITE_OPEN_READONLY) == SQLITE_OK) {
    sqlite3_busy_timeout(db, 5000);
    st = read_paths(db, "files", k, &k->others);
  }
  sqlite3_close_v2(db);
  free(abs);
  return st;
}

/* --- What's kept of it ---
 * stderr is gone with a desktop app's window and never reaches the user, and a sweep's first run
 * on an old install can take a lot. So two files in the config folder: orphans-moved.log, a line
 * for each file moved, from where to where (on Android orphans-removed.log, for knowing what was
 * lost); and orphans-found.txt, written afresh by each sweep that got as far as judging, whether
 * it then moved them, only reported them or refused, with the music it left to offer, so what a
 * sweep would take can be read before it does. */

/* Past this the log becomes its name and .old, replacing the one before. */
#define RECORD_MAX_BYTES ((int64_t)1 << 20)

static char *record_path(const char *config_dir, const char *name) {
  size_t n = strlen(config_dir) + strlen(name) + 2;
  char *path = malloc(n);
  if (path) snprintf(path, n, "%s%c%s", config_dir, MC_PATH_SEP, name);
  return path;
}

static void stamp(char out[24]) {
  time_t now = (time_t)(mc_wall_ms() / 1000);
  struct tm *t = gmtime(&now);
  if (!t || !strftime(out, 24, "%Y-%m-%dT%H:%M:%SZ", t)) snprintf(out, 24, "?");
}

static void record_removal(const char *config_dir, const char *how, const char *abs, const char *to) {
  char old_name[64];
  snprintf(old_name, sizeof old_name, "%s.old", log_name());
  char *path = record_path(config_dir, log_name()), *old = record_path(config_dir, old_name);
  int64_t size = 0, mtime = 0;
  if (path && old && mc_file_info(path, &size, &mtime) == MC_OK && size > RECORD_MAX_BYTES)
    mc_rename(path, old, 1);
  FILE *f = path ? mc_fopen(path, "ab") : NULL;
  if (f) {
    char when[24];
    stamp(when);
    if (to) fprintf(f, "%s\t%s\t%s\t%s\n", when, how, abs, to);
    else fprintf(f, "%s\t%s\t%s\n", when, how, abs);
    fclose(f);
  }
  free(path);
  free(old);
}

/* What each file found turned out to be. */
enum { ORPHAN_NOT = 0, ORPHAN_OTHER, ORPHAN_MUSIC, ORPHAN_COVER };

static void record_found(const char *config_dir, const char *dir, const char *verdict, const scan *s,
                         const int *orphan, const mc_orphans_result *r) {
  char *path = record_path(config_dir, MC_ORPHANS_FOUND);
  FILE *f = path ? mc_fopen(path, "wb") : NULL;
  if (f) {
    char when[24];
    stamp(when);
    fprintf(f, "%s\t%s\n%s: %d known, %d orphans, %d music, %d too new\n", when, dir, verdict, r->known,
            r->orphans, r->music, r->young);
    for (int i = 0; i < s->count; i++)
      if (orphan[i] == ORPHAN_OTHER) fprintf(f, "%s\n", s->files[i].rel);
    if (r->music) fprintf(f, "music, left to import:\n");
    for (int i = 0; i < s->count; i++)
      if (orphan[i] == ORPHAN_MUSIC || orphan[i] == ORPHAN_COVER) fprintf(f, "%s\n", s->files[i].rel);
    fclose(f);
  }
  free(path);
}

/* --- Removing --- */

static int row_names(mc_library *lib, const char *rel) {
  sqlite3_stmt *stmt;
  /* Any error says yes: then nothing goes. */
  if (sqlite3_prepare_v2(mc_library_db(lib), "SELECT 1 FROM files WHERE path = ?1 COLLATE NOCASE",
                         -1, &stmt, NULL) != SQLITE_OK)
    return 1;
  sqlite3_bind_text(stmt, 1, rel, -1, SQLITE_STATIC);
  int rc = sqlite3_step(stmt);
  sqlite3_finalize(stmt);
  return rc != SQLITE_DONE;
}

/* The folders abs was in, from the deepest, for as long as they're empty. Never the top. */
static void prune_up(mc_library *lib, char *abs) {
  size_t top = strlen(mc_library_dir(lib));
  for (;;) {
    char *sep = strrchr(abs, MC_PATH_SEP);
    if (!sep || (size_t)(sep - abs) <= top) return;
    *sep = '\0';
    if (mc_rmdir(abs) != MC_OK) return;
    say("removed the empty folder %s", abs + top + 1);
  }
}

/* Where a file at rel goes in MC_OTHER_FILES_DIR: there at rel, or with " (n)" before its
 * extension if that's taken. malloc'd, or NULL. */
static char *aside_path(const char *library_dir, const char *rel, int n) {
  const char *name = strrchr(rel, '/');
  name = name ? name + 1 : rel;
  const char *dot = strrchr(name, '.');
  if (!dot || dot == name) dot = name + strlen(name);
  size_t stem = (size_t)(dot - rel), len = strlen(library_dir) + sizeof MC_OTHER_FILES_DIR + strlen(rel) + 24;
  char *out = malloc(len);
  if (!out) return NULL;
  if (n < 2) snprintf(out, len, "%s/%s/%s", library_dir, MC_OTHER_FILES_DIR, rel);
  else snprintf(out, len, "%s/%s/%.*s (%d)%s", library_dir, MC_OTHER_FILES_DIR, (int)stem, rel, n, dot);
#ifdef _WIN32
  for (char *p = out; *p; p++)
    if (*p == '/') *p = '\\';
#endif
  return out;
}

char *mc_orphans_move_aside(const char *library_dir, const char *abs, const char *rel) {
  for (int n = 1; n < 1000; n++) {
    char *to = aside_path(library_dir, rel, n);
    if (!to) return NULL;
    if (mc_file_exists(to)) {
      free(to);
      continue;
    }
    char *dir = mc_strdup(to), *sep = dir ? strrchr(dir, MC_PATH_SEP) : NULL;
    if (sep) *sep = '\0';
    mc_status st = dir && mc_mkdirs(dir) == MC_OK ? mc_orphans_move(abs, to) : MC_ERR_IO;
    free(dir);
    if (st == MC_OK) return to;
    int taken = mc_file_exists(to); /* someone else took the name meanwhile: try the next */
    free(to);
    if (!taken) return NULL;
  }
  return NULL;
}

/* 1 if f went, 0 if it's still there and that's fine, -1 if it couldn't be moved or removed. */
static int remove_one(mc_library *lib, const char *config_dir, const found *f) {
  char *abs = mc_transfer_deletable_path(lib, f->rel);
  if (!abs) return -1;
  int64_t size = 0, mtime = 0;
  int went = 0;
  char *to = NULL;
  if (row_names(lib, f->rel) || mc_file_info(abs, &size, &mtime) != MC_OK || mtime != f->mtime_ms) {
    say("left %s: it changed during the sweep", f->rel);
  } else if (mc_orphans_permanent ? mc_remove(abs) == MC_OK : (to = mc_orphans_move_aside(mc_library_dir(lib), abs, f->rel)) != NULL) {
    const char *how = mc_orphans_permanent ? "deleted" : "moved to " MC_OTHER_FILES_DIR;
    say("%s: %s", how, f->rel);
    record_removal(config_dir, how, abs, to);
    prune_up(lib, abs);
    went = 1;
  } else {
    /* Never deleted instead: on a desktop nothing of the user's is. */
    say("couldn't %s %s; it stays until the next sweep", mc_orphans_permanent ? "remove" : "move", f->rel);
    went = -1;
  }
  free(to);
  free(abs);
  return went;
}

/* --- The sweep --- */

static mc_status refuse(mc_status st, const char *why, const char *dir) {
  say("not sweeping %s: %s", dir, why);
  return st;
}

/* The rows, read after the walk and at one moment. */
static mc_status read_known(mc_library *lib, const scan *s, known *k) {
  sqlite3 *db = mc_library_db(lib);
  if (sqlite3_exec(db, "BEGIN", NULL, NULL, NULL) != SQLITE_OK) return MC_ERR_DB;
  int open = unsettled(db);
  mc_status st = open < 0 ? MC_ERR_DB : open ? MC_ERR_LOCKED : read_paths(db, "files", k, &k->rows);
  if (st == MC_OK) st = read_paths(db, "dropped_files", k, &k->others);
  sqlite3_exec(db, "COMMIT", NULL, NULL, NULL);
  for (int i = 0; st == MC_OK && i < s->snapshots.count; i++)
    st = known_snapshot(lib, s->snapshots.items[i], k);
  if (st == MC_OK) {
    strs_sort(&k->rows);
    strs_sort(&k->others);
    strs_sort(&k->dirs);
  }
  return st;
}

/* Whether nothing explains f, by the keys. */
static int is_orphan(const known *k, const found *f) {
  if (strs_has(&k->rows, f->key) || strs_has(&k->others, f->key)) return 0;
  char *slash = strrchr(f->key, '/');
  if (!slash) return !mc_coverart_is_name(f->key) || !k->rows.count;
  if (!mc_coverart_is_name(slash + 1)) return 1;
  *slash = '\0';
  int kept = strs_has(&k->dirs, f->key);
  *slash = '/';
  return !kept;
}

static int stopping_of(void *user) {
  const mc_orphans_args *a = user;
  return a->stopping && a->stopping(a->user);
}

/* Sorts the orphans (ORPHAN_OTHER on entry) into music, covers kept beside it, and the rest;
 * *found gets the music. Desktops only. */
static mc_status classify(const mc_orphans_args *a, const scan *s, int *orphan, mc_music_scan **music_out) {
  *music_out = NULL;
  int n = 0;
  for (int i = 0; i < s->count; i++) n += orphan[i] == ORPHAN_OTHER;
  if (!n) return MC_OK;
  char **paths = calloc((size_t)n, sizeof *paths);
  int *at = calloc((size_t)n, sizeof *at), *music = calloc((size_t)n, sizeof *music);
  mc_status st = paths && at && music ? MC_OK : MC_ERR_NOMEM;
  int k = 0;
  for (int i = 0; i < s->count && st == MC_OK; i++) {
    if (orphan[i] != ORPHAN_OTHER) continue;
    at[k] = i;
    if (!(paths[k++] = mc_library_abspath(a->lib, s->files[i].rel))) st = MC_ERR_NOMEM;
  }
  mc_music_release *releases = NULL;
  int release_count = 0;
  if (st == MC_OK)
    st = mc_import_classify((const char *const *)paths, n, stopping_of, (void *)a, music, &releases, &release_count);
  if (st == MC_ERR_CANCELLED) st = MC_ERR_IN_USE;
  /* The folders music is in, and every folder above them: a cover in one stays for the import. */
  known dirs = {0};
  int count = 0;
  for (int j = 0; j < n && st == MC_OK; j++) {
    if (!music[j]) continue;
    orphan[at[j]] = ORPHAN_MUSIC;
    count++;
    if (!add_dirs(&dirs, s->files[at[j]].key)) st = MC_ERR_NOMEM;
  }
  if (st == MC_OK && count) {
    strs_sort(&dirs.dirs);
    for (int j = 0; j < n; j++) {
      char *key = s->files[at[j]].key, *slash = strrchr(key, '/');
      if (music[j] || !slash || !mc_coverart_is_name(slash + 1)) continue;
      *slash = '\0';
      if (strs_has(&dirs.dirs, key)) orphan[at[j]] = ORPHAN_COVER;
      *slash = '/';
    }
  }
  known_clear(&dirs);
  mc_music_scan *out = st == MC_OK && count ? calloc(1, sizeof *out) : NULL;
  if (out && !(out->music = calloc((size_t)count, sizeof *out->music))) {
    free(out);
    out = NULL;
  }
  if (st == MC_OK && count && !out) st = MC_ERR_NOMEM;
  if (out) {
    for (int j = 0; j < n; j++)
      if (music[j]) out->music[out->music_count++] = paths[j], paths[j] = NULL;
    out->releases = releases;
    out->release_count = release_count;
    releases = NULL;
    *music_out = out;
  }
  for (int j = 0; j < release_count && releases; j++) {
    free(releases[j].folder);
    free(releases[j].artist);
    free(releases[j].album);
  }
  free(releases);
  for (int j = 0; paths && j < n; j++) free(paths[j]);
  free(paths);
  free(at);
  free(music);
  return st;
}

/* Whether f has settled enough to be dealt with: by its age, or by the caller's say. */
static int settled(const mc_orphans_args *a, const found *f, int64_t cutoff) {
  if (!a->settled) return (mc_orphans_test_mtime_only ? f->mtime_ms : f->newest_ms) < cutoff;
  char *abs = mc_library_abspath(a->lib, f->rel);
  int64_t size = 0, mtime = 0;
  int ok = abs && mc_file_info(abs, &size, &mtime) == MC_OK && a->settled(a->user, f->key, size, mtime);
  free(abs);
  return ok;
}

/* Whether the sweep may remove another file. */
typedef struct go_on {
  const mc_orphans_args *a;
  mc_folder_watch *w;
} go_on;

static int may_go(void *user) {
  go_on *g = user;
  return !(g->a->stopping && g->a->stopping(g->a->user)) && mc_folder_watch_clear(g->w);
}

static mc_status sweep_watched(const mc_orphans_args *a, mc_folder_watch *w, mc_orphans_result *r) {
  mc_library *lib = a->lib;
  const char *dir = mc_library_dir(lib);
  char *db = mc_library_abspath(lib, MC_LIBRARY_DB_NAME);
  int here = db && mc_file_exists(db);
  free(db);
  /* A drive that didn't mount leaves an empty folder, or none: the open handle wouldn't tell. */
  if (!here) return refuse(MC_ERR_NOT_FOUND, "library.db isn't in the folder", dir);
  mc_transfer_drop_left(lib, a->config_dir, may_go, &(go_on){a, w});

  int64_t cutoff = (int64_t)mc_wall_ms() - MC_ORPHANS_GRACE_MS;
  scan s = {.lib = lib, .args = a, .st = MC_OK};
  known k = {0};
  int *orphan = NULL;
  mc_status st = mc_tree_walk(dir, on_entry, &s);
  if (st != MC_OK || s.st != MC_OK) {
    if (s.st != MC_OK) st = s.st;
    if (st != MC_ERR_IN_USE) refuse(st, "the folder couldn't be walked whole", dir);
    goto done;
  }
  st = read_known(lib, &s, &k);
  if (st != MC_OK) {
    refuse(st, st == MC_ERR_LOCKED ? "an edit is unfinished, or it's a stress library" : "the library couldn't be read", dir);
    goto done;
  }
  if (!(orphan = calloc((size_t)s.count + 1, sizeof *orphan))) {
    st = MC_ERR_NOMEM;
    goto done;
  }
  for (int i = 0; i < s.count; i++) {
    const found *f = &s.files[i];
    if (strs_has(&k.rows, f->key)) r->known++;
    if (!is_orphan(&k, f)) continue;
    if (!settled(a, f, cutoff)) r->young++;
    else orphan[i] = ORPHAN_OTHER, r->orphans++;
  }
  /* Music first: what's offered is offered whatever the guards then say of moving. */
  mc_music_scan *music = NULL;
  if (!mc_orphans_permanent && (st = classify(a, &s, orphan, &music)) != MC_OK) {
    if (st != MC_ERR_IN_USE) refuse(st, "its files couldn't be sorted", dir);
    goto done;
  }
  int others = 0;
  for (int i = 0; i < s.count; i++) {
    r->music += orphan[i] == ORPHAN_MUSIC || orphan[i] == ORPHAN_COVER;
    others += orphan[i] == ORPHAN_OTHER;
  }
  int too_many = (int64_t)others > (int64_t)r->known * MC_ORPHANS_MAX_PER_KNOWN;
  const char *verb = mc_orphans_permanent ? "removed" : "moved";
  char verdict[64];
  if (!k.rows.count || !r->known || too_many) snprintf(verdict, sizeof verdict, "refused, nothing %s", verb);
  else if (a->report_only) snprintf(verdict, sizeof verdict, "reported only, nothing removed");
  else snprintf(verdict, sizeof verdict, mc_orphans_permanent ? "being removed" : "being moved to " MC_OTHER_FILES_DIR);
  record_found(a->config_dir, dir, verdict, &s, orphan, r);
  if (!others) {
    if (music) say("%s: %d known, %d music files to offer", dir, r->known, music->music_count);
  } else if (!k.rows.count) {
    st = refuse(MC_ERR_INVALID_ARG, "the library knows no files", dir);
  } else if (!r->known) {
    st = refuse(MC_ERR_INVALID_ARG, "none of the library's files are in the folder", dir);
  } else if (too_many) {
    say("%d orphans to %d known files", others, r->known);
    st = refuse(MC_ERR_INVALID_ARG, "orphans outnumber known files", dir);
  } else {
    for (int i = 0; i < s.count && st == MC_OK; i++) {
      if (orphan[i] != ORPHAN_OTHER) continue;
      if (a->report_only) {
        say("unknown file in the library folder: %s", s.files[i].rel);
      } else if (a->stopping && a->stopping(a->user)) {
        st = MC_ERR_IN_USE;
      } else if (!mc_folder_watch_clear(w)) {
        st = refuse(MC_ERR_LOCKED, "something started working in the folder; stopped", dir);
      } else {
        int went = remove_one(lib, a->config_dir, &s.files[i]);
        if (went > 0) r->removed++;
        else if (went < 0) r->failed++;
      }
    }
    say("%s: %d known, %d orphans, %d music, %d %s, %d failed, %d too new", dir, r->known, r->orphans,
        r->music, r->removed, verb, r->failed, r->young);
  }
  /* Music is offered only from a sweep that got this far whole, guards or not. */
  if (music && (st == MC_OK || st == MC_ERR_INVALID_ARG)) {
    if (a->keep_music) r->found = music, music = NULL;
    else mc_tidy_note_sweep(dir, music);
  }
  mc_music_scan_free(music);
done:
  free(orphan);
  known_clear(&k);
  scan_clear(&s);
  return st;
}

mc_status mc_orphans_sweep(const mc_orphans_args *a, mc_orphans_result *out) {
  mc_orphans_result r;
  memset(&r, 0, sizeof r);
  if (out) *out = r;
  if (!a || !a->lib || !a->config_dir) return MC_ERR_INVALID_ARG;
  const char *dir = mc_library_dir(a->lib);
  if (mc_same_path(dir, a->config_dir))
    return refuse(MC_ERR_INVALID_ARG, "it's also the config folder", dir);
  mc_folder_watch *w = mc_folder_watch_begin(dir, a->own_holds);
  if (!w) return refuse(MC_ERR_LOCKED, "something else is working in the folder", dir);
  mc_status st = sweep_watched(a, w, &r);
  mc_folder_watch_end(w);
  if (out) *out = r;
  else mc_music_scan_free(r.found);
  return st;
}

/* Whether two paths are the same place or one is inside the other, by mc_path_key(). */
static int overlap(const char *a, const char *b) {
  char *fa = mc_full_path(a), *fb = mc_full_path(b);
  char *ka = fa ? mc_path_key(fa) : NULL, *kb = fb ? mc_path_key(fb) : NULL;
  /* Unsure counts as overlapping. */
  int yes = 1;
  if (ka && kb) {
    size_t la = strlen(ka), lb = strlen(kb), n = la < lb ? la : lb;
    const char *longer = la < lb ? kb : ka;
    yes = !strncmp(ka, kb, n) && (la == lb || longer[n] == '/');
  }
  free(fa);
  free(fb);
  free(ka);
  free(kb);
  return yes;
}

int mc_orphans_may_sweep(const char *config, int *archive) {
  if (archive) *archive = 0;
  size_t n = strlen(config) + sizeof MC_SYNC_DB_NAME + 1;
  char *path = malloc(n);
  if (!path) return 0;
  snprintf(path, n, "%s%c%s", config, MC_PATH_SEP, MC_SYNC_DB_NAME);
  int go = 1;
  mc_sync_db *sdb = NULL;
  if (mc_file_exists(path)) {
    go = mc_sync_db_open(config, &sdb) == MC_OK;
    if (go && mc_sync_db_group_uid(sdb)) {
      sqlite3 *db = mc_sync_db_handle(sdb);
      const char *me = mc_sync_db_device_uid(sdb);
      if (archive) *archive = mc_archive_is(db, me) != 0; /* an error too */
      go = mc_profile_chosen(sdb) == 1;
    }
    mc_sync_db_close(sdb);
  }
  free(path);
  return go;
}

void mc_orphans_after_import(mc_library *lib, const char *const *sources, int source_count,
                             int own_holds, int (*stopping)(void *user), void *user) {
  const char *dir = mc_library_dir(lib);
  for (int i = 0; i < source_count; i++)
    if (overlap(sources[i], dir)) {
      refuse(MC_ERR_INVALID_ARG, "the import came from inside it", dir);
      return;
    }
  char *config = mc_folder_config(dir);
  if (!config) {
    refuse(MC_ERR_INVALID_ARG, "sync isn't running on it, so there's no config folder", dir);
    return;
  }
  int archive = 0;
  if (!mc_orphans_may_sweep(config, &archive)) {
    refuse(MC_ERR_LOCKED, "this device's profile isn't chosen yet", dir);
  } else {
    mc_delete_restore(lib, config, NULL, NULL);
    mc_orphans_args a = {lib, config, mc_orphans_permanent && MC_ORPHANS_ARCHIVE_ONLY_REPORTS && archive,
                         own_holds, stopping, user, NULL, 0};
    mc_orphans_sweep(&a, NULL);
  }
  free(config);
}
