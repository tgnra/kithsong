/* The library folder's unknown files beyond the sweep itself (kithcore/library_tidy.h): the
 * first run's folder scan, moving files into Other Files, imports passing Other Files over, and
 * the tidy service: settling, the folder gate, offering music once, and asking again. The
 * sweep's own cases are in test_orphans.c. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <utime.h>

#include "kithcore/kithcore.h"
#include "library/folder_gate.h"
#include "library/library_internal.h"
#include "library/tidy_internal.h"
#include "util/dir_watch.h"
#include "util/platform.h"
#include "test.h"

static char g_root[1024];
static int g_case;

/* --- Files --- */

static void make_old(const char *path) {
#ifdef _WIN32
  wchar_t *w = mc_win_path(path);
  struct _utimbuf t = {1000000000, 1000000000};
  CHECK(w && _wutime(w, &t) == 0);
  free(w);
#else
  struct utimbuf t = {1000000000, 1000000000};
  CHECK(utime(path, &t) == 0);
#endif
}

static void parent_dirs(const char *abs) {
  char *dir = mc_strdup(abs);
  char *sep = strrchr(dir, '/'), *back = strrchr(dir, '\\');
  if (back > sep) sep = back;
  if (sep) *sep = '\0';
  CHECK(mc_mkdirs(dir) == MC_OK);
  free(dir);
}

static void put_at(const char *abs, const char *text) {
  parent_dirs(abs);
  FILE *o = mc_fopen(abs, "wb");
  CHECK(o != NULL);
  if (o) {
    fputs(text, o);
    fclose(o);
  }
}

static void put_u32(unsigned char *p, uint32_t v) {
  for (int i = 0; i < 4; i++) p[i] = (unsigned char)(v >> (8 * i));
}

/* A WAV at abs with these tags; album may be NULL for a loose track. */
static void song_at(const char *abs, const char *album, int track) {
  enum { DATA_LEN = 1600 };
  unsigned char hdr[44] = "RIFF....WAVEfmt ";
  put_u32(hdr + 4, 36 + DATA_LEN);
  put_u32(hdr + 16, 16);
  hdr[20] = 1;
  hdr[22] = 1;
  put_u32(hdr + 24, 8000);
  put_u32(hdr + 28, 16000);
  hdr[32] = 2;
  hdr[34] = 16;
  memcpy(hdr + 36, "data", 4);
  put_u32(hdr + 40, DATA_LEN);
  parent_dirs(abs);
  FILE *f = mc_fopen(abs, "wb");
  CHECK(f != NULL);
  if (!f) return;
  static const unsigned char silence[DATA_LEN];
  CHECK(fwrite(hdr, sizeof hdr, 1, f) == 1 && fwrite(silence, sizeof silence, 1, f) == 1);
  fclose(f);
  mc_tags tags = {0};
  tags.artist = "Someone";
  tags.album_artist = album ? "Someone" : NULL;
  tags.title = "A Song";
  tags.album = (char *)album;
  tags.track = track;
  CHECK(mc_tags_write(abs, &tags) == MC_OK);
}

static char *in(const char *dir, const char *rel) {
  size_t n = strlen(dir) + strlen(rel) + 2;
  char *p = malloc(n);
  snprintf(p, n, "%s/%s", dir, rel);
  return p;
}

static void put(const char *dir, const char *rel) {
  char *p = in(dir, rel);
  put_at(p, rel);
  make_old(p);
  free(p);
}

static void song(const char *dir, const char *rel, const char *album, int track) {
  char *p = in(dir, rel);
  song_at(p, album, track);
  make_old(p);
  free(p);
}

static int there(const char *dir, const char *rel) {
  char *p = in(dir, rel);
  int yes = mc_file_exists(p);
  free(p);
  return yes;
}

static void new_case(char *dir, size_t cap) {
  snprintf(dir, cap, "%s/%d", g_root, ++g_case);
  CHECK(mc_mkdirs(dir) == MC_OK);
}

/* Whether one of paths ends in tail, whatever the separators. */
static int listed(char **paths, int n, const char *tail) {
  size_t t = strlen(tail);
  for (int i = 0; i < n; i++) {
    size_t p = strlen(paths[i]);
    if (p < t) continue;
    int same = 1;
    for (size_t k = 0; k < t && same; k++) {
      char a = paths[i][p - t + k], b = tail[k];
      same = a == b || ((a == '/' || a == '\\') && (b == '/' || b == '\\'));
    }
    if (same) return 1;
  }
  return 0;
}

/* --- The folder scan --- */

static int g_cancel_at;
static int progress(void *user, int seen) {
  (void)user;
  return g_cancel_at && seen >= g_cancel_at;
}

static void test_folder_scan(void) {
  char dir[1100];
  new_case(dir, sizeof dir);
  song(dir, "Artist/Album/01.wav", "Album", 1);
  song(dir, "Artist/Album/02.wav", "Album", 2);
  put(dir, "Artist/Album/cover.jpg");
  put(dir, "Artist/Album/booklet.pdf");
  song(dir, "Box/Set/CD1/01.wav", "Set Disc 1", 1);
  song(dir, "Box/Set/CD2/01.wav", "Set Disc 2", 1);
  song(dir, "loose.wav", NULL, 0);
  put(dir, "notes.txt");
  put(dir, ".hidden");
  put(dir, "fake.mp3");
  /* What the sweep would leave alone anyway. */
  put(dir, "desktop.ini");
  put(dir, "Artist/.directory");
  put(dir, "Other Files/old.txt");
  put(dir, "$RECYCLE.BIN/x.mp3");

  mc_music_scan *s = NULL;
  CHECK(mc_folder_scan(dir, progress, NULL, &s) == MC_OK && s);
  if (s) {
    CHECK(s->music_count == 5 && s->release_count == 3);
    CHECK(listed(s->music, s->music_count, "Album/01.wav") && listed(s->music, s->music_count, "loose.wav"));
    CHECK(s->other_count == 4);
    CHECK(listed(s->others, s->other_count, "booklet.pdf") && listed(s->others, s->other_count, "notes.txt"));
    CHECK(listed(s->others, s->other_count, ".hidden") && listed(s->others, s->other_count, "fake.mp3"));
    CHECK(!listed(s->others, s->other_count, "cover.jpg") && !listed(s->others, s->other_count, "old.txt"));
    int files = 0;
    for (int i = 0; i < s->release_count; i++) files += s->releases[i].file_count;
    CHECK(files == 5);
    for (int i = 1; i < s->music_count; i++) CHECK(strcmp(s->music[i - 1], s->music[i]) < 0);
  }
  /* Moving the others: each where it was in Other Files, the folders they leave go, music
   * stays. A name taken there gets " (2)". */
  put(dir, "Other Files/notes.txt");
  int moved = 0;
  CHECK(s && mc_other_files_move(dir, (const char *const *)s->others, s->other_count, &moved) == MC_OK && moved == 4);
  CHECK(there(dir, "Other Files/Artist/Album/booklet.pdf") && there(dir, "Other Files/notes (2).txt"));
  CHECK(there(dir, "Other Files/notes.txt") && there(dir, "Other Files/.hidden"));
  CHECK(!there(dir, "notes.txt") && there(dir, "Artist/Album/01.wav") && there(dir, "Artist/Album/cover.jpg"));
  mc_music_scan_free(s);
  /* Not from inside Other Files, nor from outside the folder. */
  char *inside = in(dir, "Other Files/old.txt");
  const char *one[] = {inside};
  CHECK(mc_other_files_move(dir, one, 1, &moved) == MC_ERR_INVALID_ARG && moved == 0 && there(dir, "Other Files/old.txt"));
  free(inside);
  one[0] = g_root;
  CHECK(mc_other_files_move(dir, one, 1, &moved) == MC_ERR_INVALID_ARG);

  /* Cancelled by progress; an empty folder; none at all. */
  g_cancel_at = 1;
  for (int i = 0; i < 120; i++) {
    char rel[32];
    snprintf(rel, sizeof rel, "many/%d.txt", i);
    put(dir, rel);
  }
  s = NULL;
  CHECK(mc_folder_scan(dir, progress, NULL, &s) == MC_ERR_CANCELLED && !s);
  g_cancel_at = 0;
  char empty[1100];
  new_case(empty, sizeof empty);
  CHECK(mc_folder_scan(empty, NULL, NULL, &s) == MC_OK && s && !s->music_count && !s->other_count && !s->release_count);
  mc_music_scan_free(s);
  s = NULL;
  CHECK(mc_folder_scan("no/such/folder", NULL, NULL, &s) == MC_ERR_NOT_FOUND && !s);
}

/* --- Imports pass Other Files over --- */

static void test_import_skips_other_files(void) {
  char dir[1100];
  new_case(dir, sizeof dir);
  mc_library *lib = NULL;
  CHECK(mc_library_open(dir, &lib) == MC_OK);
  song(dir, "Other Files/set aside.wav", NULL, 0);
  song(dir, "Inbox/new.wav", NULL, 0);
  mc_import_options as_is = {.fetch_art = 0, .skip_tagging = 1};
  const char *paths[] = {dir};
  mc_import *imp = NULL;
  CHECK(mc_import_start(lib, paths, 1, &as_is, NULL, NULL, &imp) == MC_OK);
  uint64_t deadline = mc_mono_ms() + 20000;
  int done = 0;
  while (!done && mc_mono_ms() < deadline) {
    mc_import_item *it = NULL;
    if (mc_import_item_count(imp) == 1 && mc_import_item_get(imp, 0, &it) == MC_OK) {
      done = it->state == MC_IMPORT_DONE;
      mc_import_item_free(it);
    }
    if (!done) mc_sleep_ms(10);
  }
  CHECK(done && mc_import_item_count(imp) == 1);
  mc_import_free(imp);
  CHECK(there(dir, "Other Files/set aside.wav") && !there(dir, "Inbox/new.wav"));
  /* Given Other Files itself, it's imported. */
  char *other = in(dir, "Other Files");
  paths[0] = other;
  CHECK(mc_import_start(lib, paths, 1, &as_is, NULL, NULL, &imp) == MC_OK);
  deadline = mc_mono_ms() + 20000;
  while (mc_import_item_count(imp) < 1 && mc_mono_ms() < deadline) mc_sleep_ms(10);
  CHECK(mc_import_item_count(imp) == 1);
  mc_import_free(imp);
  free(other);
  mc_library_close(lib);
}

/* --- The service --- */

typedef struct offers {
  mc_mutex lock;
  int count;
  int last_files, last_releases;
} offers;

static offers g_offers;

static void on_music(void *user, const mc_music_scan *found) {
  (void)user;
  mc_mutex_lock(&g_offers.lock);
  g_offers.count++;
  g_offers.last_files = found->music_count;
  g_offers.last_releases = found->release_count;
  mc_mutex_unlock(&g_offers.lock);
}

static int offer_count(void) {
  mc_mutex_lock(&g_offers.lock);
  int n = g_offers.count;
  mc_mutex_unlock(&g_offers.lock);
  return n;
}

static int wait_offers(int n, int ms) {
  uint64_t deadline = mc_mono_ms() + (uint64_t)ms;
  while (offer_count() < n && mc_mono_ms() < deadline) mc_sleep_ms(20);
  return offer_count() >= n;
}

static int wait_there(const char *dir, const char *rel, int ms) {
  uint64_t deadline = mc_mono_ms() + (uint64_t)ms;
  while (!there(dir, rel) && mc_mono_ms() < deadline) mc_sleep_ms(20);
  return there(dir, rel);
}

/* A library of ten known files in dir/lib, with its config folder at dir/config. */
static mc_library *known_library(char *lib_dir, size_t lcap, char *config, size_t ccap) {
  char dir[1100];
  new_case(dir, sizeof dir);
  snprintf(lib_dir, lcap, "%s/lib", dir);
  snprintf(config, ccap, "%s/config", dir);
  CHECK(mc_mkdirs(lib_dir) == MC_OK && mc_mkdirs(config) == MC_OK);
  mc_library *lib = NULL;
  CHECK(mc_library_open(lib_dir, &lib) == MC_OK);
  sqlite3 *db = mc_library_db(lib);
  sqlite3_exec(db, "PRAGMA foreign_keys = OFF", NULL, NULL, NULL);
  for (int i = 0; i < 10; i++) {
    char rel[64], sql[256];
    snprintf(rel, sizeof rel, "Artist/Album/%02d Song.flac", i);
    put(lib_dir, rel);
    snprintf(sql, sizeof sql,
             "INSERT INTO files (uid, track_uid, path, format) VALUES ('f%d-%d', 'track', '%s', 'flac')", g_case, i, rel);
    CHECK(sqlite3_exec(db, sql, NULL, NULL, NULL) == SQLITE_OK);
  }
  return lib;
}

static void test_service(void) {
  mc_tidy_start_delay_ms = 50;
  mc_tidy_quiet_ms = 300;
  char lib_dir[1200], config[1200];
  mc_library *lib = known_library(lib_dir, sizeof lib_dir, config, sizeof config);
  song(lib_dir, "Dropped/Album/01.wav", "Dropped", 1);
  put(lib_dir, "junk.txt");
  mc_tidy *t = NULL;
  CHECK(mc_tidy_start(lib_dir, config, on_music, NULL, &t) == MC_OK);
  /* One per folder. */
  mc_tidy *again = NULL;
  CHECK(mc_tidy_start(lib_dir, config, on_music, NULL, &again) == MC_ERR_INVALID_ARG && !again);

  /* At the start, once things have settled: the music offered, the junk moved. */
  CHECK(wait_offers(1, 10000) && g_offers.last_files == 1 && g_offers.last_releases == 1);
  CHECK(wait_there(lib_dir, "Other Files/junk.txt", 10000));
  CHECK(there(lib_dir, "Dropped/Album/01.wav"));
  /* Not again while the question is up, whatever else happens. */
  put(lib_dir, "more junk.txt");
  CHECK(wait_there(lib_dir, "Other Files/more junk.txt", 10000));
  mc_sleep_ms(800);
  CHECK(offer_count() == 1);

  /* Declined: the same music isn't offered again, as files come and go. */
  mc_tidy_answered(t, 0);
  put(lib_dir, "still more.txt");
  CHECK(wait_there(lib_dir, "Other Files/still more.txt", 10000));
  mc_sleep_ms(1000);
  CHECK(offer_count() == 1);
  /* More music arriving: offered, all of it. */
  char *second = in(lib_dir, "Dropped/Album/02.wav");
  song_at(second, "Dropped", 2);
  free(second);
  CHECK(wait_offers(2, 10000) && g_offers.last_files == 2);
  /* Declined again; a sync session's or import's sweep asks again about it all. */
  mc_tidy_answered(t, 0);
  mc_sleep_ms(1000);
  CHECK(offer_count() == 2);
  mc_music_scan found = {0};
  char *paths[2] = {in(lib_dir, "Dropped/Album/01.wav"), in(lib_dir, "Dropped/Album/02.wav")};
  found.music = paths;
  found.music_count = 2;
  mc_tidy_note_sweep(lib_dir, &found);
  CHECK(wait_offers(3, 5000));
  free(paths[0]);
  free(paths[1]);
  mc_tidy_answered(t, 1);

  /* A file being written isn't touched until it's stayed the same for a while. */
  char *growing = in(lib_dir, "growing.bin");
  put_at(growing, "x");
  for (int i = 0; i < 20; i++) {
    FILE *o = mc_fopen(growing, "ab");
    if (o) {
      fputs("more bytes", o);
      fclose(o);
    }
    mc_sleep_ms(100);
    CHECK(mc_file_exists(growing));
  }
  free(growing);
  CHECK(wait_there(lib_dir, "Other Files/growing.bin", 10000));

  /* Someone at work in the folder: nothing's touched until they've gone. */
  mc_folder_hold(lib_dir);
  put(lib_dir, "while held.txt");
  mc_sleep_ms(1500);
  CHECK(there(lib_dir, "while held.txt"));
  mc_folder_release(lib_dir);
  CHECK(wait_there(lib_dir, "Other Files/while held.txt", 10000));

  /* The library's own writes and Other Files don't count as changes. */
  mc_sleep_ms(1000);
  int before = offer_count();
  put(lib_dir, "Other Files/put there by hand.txt");
  CHECK(mc_library_meta_set(lib, "tidy-test", "x") == MC_OK);
  mc_sleep_ms(1000);
  CHECK(offer_count() == before && there(lib_dir, "Other Files/put there by hand.txt"));

  mc_tidy_stop(t);
  mc_tidy_stop(NULL);
  mc_library_close(lib);

  /* A library that knows nothing yet: music is still offered, nothing is moved. */
  char dir[1100];
  new_case(dir, sizeof dir);
  char cfg[1200];
  snprintf(cfg, sizeof cfg, "%s/config", dir);
  char *empty = in(dir, "lib");
  CHECK(mc_mkdirs(cfg) == MC_OK && mc_library_open(empty, &lib) == MC_OK);
  song(empty, "First/01.wav", "First", 1);
  put(empty, "readme.txt");
  int had = offer_count();
  CHECK(mc_tidy_start(empty, cfg, on_music, NULL, &t) == MC_OK);
  CHECK(wait_offers(had + 1, 10000));
  CHECK(there(empty, "readme.txt"));
  mc_tidy_stop(t);
  mc_library_close(lib);
  free(empty);
}

/* Music dropped in over a moment, into a folder long quiet, is offered whole: the first change
 * doesn't set off a sweep straight away, which would see the first part settled first (it
 * offered one file of two). */
static void test_service_burst(void) {
  mc_tidy_start_delay_ms = 50;
  mc_tidy_quiet_ms = 600;
  char lib_dir[1200], config[1200];
  mc_library *lib = known_library(lib_dir, sizeof lib_dir, config, sizeof config);
  int had = offer_count();
  mc_tidy *t = NULL;
  CHECK(mc_tidy_start(lib_dir, config, on_music, NULL, &t) == MC_OK);
  mc_sleep_ms(2500); /* the start's sweeps done, and long quiet since */
  CHECK(offer_count() == had);
  /* Each album written beside the library and moved in whole, as a fast copy lands. */
  char *stage = in(lib_dir, "../stage");
  song(stage, "One/01.wav", "One", 1);
  song(stage, "Two/01.wav", "Two", 1);
  char *from = in(stage, "One"), *to = in(lib_dir, "One");
  CHECK(mc_rename(from, to, 0) == MC_OK);
  free(from);
  free(to);
  mc_sleep_ms(200);
  from = in(stage, "Two"), to = in(lib_dir, "Two");
  CHECK(mc_rename(from, to, 0) == MC_OK);
  free(from);
  free(to);
  free(stage);
  CHECK(wait_offers(had + 1, 10000));
  CHECK(g_offers.last_files == 2 && g_offers.last_releases == 2);
  mc_tidy_stop(t);
  mc_library_close(lib);
}

/* A folder renamed in the library is watched on as what it's called now, so what's put in a
 * folder made in it later is seen. (Where folders can't be watched there's nothing to test.) */
static void test_watch_renamed(void) {
  char dir[1200];
  new_case(dir, sizeof dir);
  char *before = in(dir, "Before"), *after = in(dir, "After"), *inner = in(dir, "After/Inner");
  CHECK(mc_mkdirs(before) == MC_OK);
  mc_dir_watch *w = mc_dir_watch_start(dir, NULL, NULL);
  if (w) {
    CHECK(mc_rename(before, after, 0) == MC_OK);
    CHECK(mc_dir_watch_wait(w, 5000) == 1);
    while (mc_dir_watch_wait(w, 100)) {}
    CHECK(mc_mkdirs(inner) == MC_OK);
    CHECK(mc_dir_watch_wait(w, 5000) == 1);
    while (mc_dir_watch_wait(w, 100)) {}
    put(dir, "After/Inner/new.txt");
    CHECK(mc_dir_watch_wait(w, 5000) == 1);
    mc_dir_watch_stop(w);
  }
  free(before);
  free(after);
  free(inner);
}

static int stop_copy(void *user, int64_t done) {
  (void)user;
  (void)done;
  return 1;
}

static int file_is(const char *path, const char *want) {
  char got[64] = "";
  FILE *f = mc_fopen(path, "rb");
  if (!f) return 0;
  size_t n = fread(got, 1, sizeof got - 1, f);
  fclose(f);
  got[n] = '\0';
  return !strcmp(got, want);
}

static void count_entry(void *user, const char *name, int is_dir) {
  (void)name;
  (void)is_dir;
  ++*(int *)user;
}

/* Copying over a file replaces it, and a copy that fails or is cancelled leaves it alone. */
static void test_copy_over(void) {
  char dir[1200];
  new_case(dir, sizeof dir);
  char *src = in(dir, "src"), *dst = in(dir, "dst"), *folder = in(dir, "folder");
  put_at(src, "new");
  put_at(dst, "the old one");
  CHECK(mc_mkdirs(folder) == MC_OK);
  CHECK(mc_copy_file_watched(src, dst, 1, stop_copy, NULL) == MC_ERR_CANCELLED);
  CHECK(file_is(dst, "the old one"));
  CHECK(mc_copy_file(folder, dst, 1) == MC_ERR_IO); /* opens, but can't be read */
  CHECK(file_is(dst, "the old one"));
  CHECK(mc_copy_file(src, dst, 1) == MC_OK);
  CHECK(file_is(dst, "new") && file_is(src, "new"));
  int n = 0;
  CHECK(mc_list_dir(dir, count_entry, &n) == MC_OK);
  CHECK(n == 3); /* nothing left behind */
  free(src);
  free(dst);
  free(folder);
}

int main(int argc, char **argv) {
  CHECK(mc_init() == MC_OK);
  mc_mutex_init(&g_offers.lock);
  snprintf(g_root, sizeof g_root, "%s/test_tidy.d", argc > 1 ? argv[1] : ".");
  mc_remove_tree(g_root);
  test_folder_scan();
  test_import_skips_other_files();
  test_service();
  test_service_burst();
  test_watch_renamed();
  test_copy_over();
  mc_remove_tree(g_root);
  return TEST_RESULT();
}
