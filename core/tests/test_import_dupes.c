/* Duplicates through the import thread, without the network (skip_tagging, so as-is): a
 * better copy of an album swaps in tagged as the library's tracks, not with its own tags, and
 * importing the same source files again is recognised by their source hash although the
 * library's copies were tagged since. dupes.c's rules themselves are in test_dupes.c. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kithcore/kithcore.h"
#include "kithcore/tagger.h"
#include "library/library_internal.h"
#include "tagger/musicbrainz.h"
#include "test.h"
#include "util/platform.h"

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
    if (n.items[i][0] == 'd') remove_tree(path);
    else mc_remove(path);
  }
  free(n.items);
  mc_rmdir(dir);
}

static void put_u32(unsigned char *p, uint32_t v) {
  for (int i = 0; i < 4; i++) p[i] = (unsigned char)(v >> (8 * i));
}

/* A tenth of a second of silent 8 kHz mono WAV at bits per sample, tagged. */
static int write_track(const char *path, int bits, const char *album, const char *title, int track) {
  uint32_t data_len = 800 * (uint32_t)bits / 8;
  unsigned char hdr[44] = "RIFF....WAVEfmt ";
  put_u32(hdr + 4, 36 + data_len);
  put_u32(hdr + 16, 16);
  hdr[20] = 1; /* PCM */
  hdr[22] = 1; /* mono */
  put_u32(hdr + 24, 8000);
  put_u32(hdr + 28, 8000 * (uint32_t)bits / 8);
  hdr[32] = (unsigned char)(bits / 8);
  hdr[34] = (unsigned char)bits;
  memcpy(hdr + 36, "data", 4);
  put_u32(hdr + 40, data_len);
  FILE *f = mc_fopen(path, "wb");
  if (!f) return 0;
  int ok = fwrite(hdr, sizeof hdr, 1, f) == 1;
  for (uint32_t i = 0; ok && i < data_len; i++) ok = fputc(0, f) != EOF;
  if (fclose(f) != 0 || !ok) return 0;

  mc_tags tags = {0};
  tags.artist = "Nobody";
  tags.album = (char *)album;
  tags.title = (char *)title;
  tags.track = track;
  return mc_tags_write(path, &tags) == MC_OK;
}

/* An album of two tracks in dir. */
static int write_album(const char *dir, int bits, const char *album, const char *first,
                       const char *second) {
  char path[1400];
  if (mc_mkdirs(dir) != MC_OK) return 0;
  snprintf(path, sizeof path, "%s/01.wav", dir);
  if (!write_track(path, bits, album, first, 1)) return 0;
  snprintf(path, sizeof path, "%s/02.wav", dir);
  return write_track(path, bits, album, second, 2);
}

/* Imports dir as-is and waits for its one item to settle; returns it (free it). */
static mc_import_item *import(mc_library *lib, const char *dir) {
  const char *paths[] = {dir};
  mc_import_options opts = {.skip_tagging = 1};
  mc_import *imp = NULL;
  if (mc_import_start(lib, paths, 1, &opts, NULL, NULL, &imp) != MC_OK) return NULL;
  mc_import_item *it = NULL;
  uint64_t deadline = mc_mono_ms() + 20000;
  while (mc_mono_ms() < deadline) {
    if (mc_import_item_count(imp) == 1 && mc_import_item_get(imp, 0, &it) == MC_OK) {
      if (it->state == MC_IMPORT_DONE || it->state == MC_IMPORT_SKIPPED ||
          it->state == MC_IMPORT_FAILED)
        break;
      mc_import_item_free(it);
      it = NULL;
    }
    mc_sleep_ms(20);
  }
  mc_import_free(imp);
  return it;
}

/* A tagged track of ms milliseconds of noise, unlike any other. */
static int write_noise(const char *path, int bits, int ms, const char *artist, const char *album,
                       const char *title, int track) {
  static uint32_t noise = 1;
  char dir[1400];
  snprintf(dir, sizeof dir, "%s", path);
  *strrchr(dir, '/') = '\0';
  if (mc_mkdirs(dir) != MC_OK || !write_track(path, bits, "-", "-", 1)) return 0;
  uint32_t data_len = (uint32_t)(8 * ms * bits / 8);
  unsigned char hdr[44] = "RIFF....WAVEfmt ";
  put_u32(hdr + 4, 36 + data_len);
  put_u32(hdr + 16, 16);
  hdr[20] = 1;
  hdr[22] = 1;
  put_u32(hdr + 24, 8000);
  put_u32(hdr + 28, 8000 * (uint32_t)bits / 8);
  hdr[32] = (unsigned char)(bits / 8);
  hdr[34] = (unsigned char)bits;
  memcpy(hdr + 36, "data", 4);
  put_u32(hdr + 40, data_len);
  FILE *f = mc_fopen(path, "wb");
  if (!f) return 0;
  int ok = fwrite(hdr, sizeof hdr, 1, f) == 1;
  for (uint32_t i = 0; ok && i < data_len; i++) {
    noise = noise * 1103515245u + 12345u;
    ok = fputc((int)(noise >> 16 & 255), f) != EOF;
  }
  if (fclose(f) != 0 || !ok) return 0;
  mc_tags tags = {0};
  tags.artist = (char *)artist;
  tags.album = (char *)album;
  tags.title = (char *)title;
  tags.track = track;
  return mc_tags_write(path, &tags) == MC_OK;
}

#define REL_ID "11111111-2222-3333-4444-555555555555"

static mc_status fake_search(const char *artist, const char *album, int track_count,
                             char (*ids)[MC_UID_STRLEN], int max, int *n) {
  (void)artist, (void)album, (void)track_count, (void)max;
  memcpy(ids[0], REL_ID, MC_UID_STRLEN);
  *n = 1;
  return MC_OK;
}

/* A release of one track, a minute long. */
static mc_status fake_lookup(const char *id, mb_release *out) {
  memset(out, 0, sizeof *out);
  if (strcmp(id, REL_ID)) return MC_ERR_NOT_FOUND;
  out->id = mc_strdup(REL_ID);
  out->title = mc_strdup("Mixes");
  out->artist = mc_strdup("Band");
  out->primary_artist = mc_strdup("Band");
  out->disc_total = 1;
  if (!(out->tracks = calloc(2, sizeof *out->tracks))) return MC_ERR_NOMEM;
  out->track_count = 2;
  for (int i = 0; i < 2; i++) {
    mb_track *t = &out->tracks[i];
    t->id = mc_strdup(i ? "31111112-2222-3333-4444-555555555555" : "31111111-2222-3333-4444-555555555555");
    t->recording_id = mc_strdup(i ? "41111112-2222-3333-4444-555555555555" : "41111111-2222-3333-4444-555555555555");
    t->title = mc_strdup(i ? "Other" : "Mix");
    t->artist = mc_strdup("Band");
    t->disc = 1;
    t->number = i + 1;
    t->length_ms = 60000;
  }
  return MC_OK;
}

static const mb_fake k_fake = {fake_search, fake_lookup, NULL, NULL, NULL};

static int wait_state(mc_import *imp, mc_import_state state) {
  uint64_t deadline = mc_mono_ms() + 20000;
  while (mc_mono_ms() < deadline) {
    mc_import_item *it = NULL;
    int ok = mc_import_item_get(imp, 0, &it) == MC_OK && it->state == state;
    mc_import_item_free(it);
    if (ok) return 1;
    mc_sleep_ms(20);
  }
  return 0;
}

static int query_int(mc_library *lib, const char *sql);

/* What must be kept apart, or found again, by its tags alone and by a match. */
static void test_apart(const char *root) {
  char libdir[1100], path[1400], dir[1200];
  snprintf(libdir, sizeof libdir, "%s/lib2", root);
  CHECK(mc_mkdirs(libdir) == MC_OK);
  mc_library *lib = NULL;
  CHECK(mc_library_open(libdir, &lib) == MC_OK);
  if (!lib) return;
#define TRACK(name, ...) \
  CHECK(snprintf(path, sizeof path, "%s/%s", root, name) > 0 && write_noise(path, __VA_ARGS__))
#define FOLDER(name) (snprintf(dir, sizeof dir, "%s/%s", root, name), dir)

  /* Two demos of one artist, the second longer and in better quality. */
  TRACK("d1/x.wav", 16, 1000, "Me", NULL, "Demo", 0);
  TRACK("d2/x.wav", 24, 30000, "Me", NULL, "Demo", 0);
  mc_import_item_free(import(lib, FOLDER("d1")));
  mc_import_item *it = import(lib, FOLDER("d2"));
  CHECK(it && it->state == MC_IMPORT_DONE && it->replaced_files == 0);
  mc_import_item_free(it);
  CHECK(query_int(lib, "SELECT count(*) FROM tracks WHERE title = 'Demo'") == 2);

  /* A compilation with no album artist; an album with one guest. */
  TRACK("va/1.wav", 16, 100, "ABBA", "Hits", "Waterloo", 1);
  TRACK("va/2.wav", 16, 100, "Queen", "Hits", "Bicycle", 2);
  TRACK("va/3.wav", 16, 100, "Toto", "Hits", "Africa", 3);
  mc_import_item_free(import(lib, FOLDER("va")));
  CHECK(query_int(lib, "SELECT count(*) FROM albums al JOIN artists ar ON ar.uid = al.artist_uid"
                       " WHERE al.title = 'Hits' AND ar.name = 'Various Artists'") == 1);
  CHECK(query_int(lib, "SELECT count(*) FROM files WHERE path LIKE 'Various Artists/Hits/%'") == 3);
  TRACK("guest/1.wav", 16, 100, "Solo feat. Guest", "Guests", "One", 1);
  TRACK("guest/2.wav", 16, 100, "Solo", "Guests", "Two", 2);
  TRACK("guest/3.wav", 16, 100, "Solo", "Guests", "Three", 3);
  mc_import_item_free(import(lib, FOLDER("guest")));
  CHECK(query_int(lib, "SELECT count(*) FROM albums al JOIN artists ar ON ar.uid = al.artist_uid"
                       " JOIN album_artists aa ON aa.album_uid = al.uid"
                       " WHERE al.title = 'Guests' AND ar.name = 'Solo'") == 1);
  /* Every track with another guest. */
  TRACK("all/1.wav", 16, 100, "Host feat. A", "All Guests", "One", 1);
  TRACK("all/2.wav", 16, 100, "Host feat. B", "All Guests", "Two", 2);
  mc_import_item_free(import(lib, FOLDER("all")));
  CHECK(query_int(lib, "SELECT count(*) FROM albums al JOIN artists ar ON ar.uid = al.artist_uid"
                       " WHERE al.title = 'All Guests' AND ar.name = 'Host'") == 1);

  /* The missing track of an album added, then the item accepted again: the others are still
   * in the library, and aren't copied beside themselves. */
  TRACK("l1/1.wav", 16, 100, "Band", "LL", "A", 1);
  TRACK("l1/2.wav", 16, 100, "Band", "LL", "B", 2);
  TRACK("l2/1.wav", 16, 100, "Band", "LL", "A", 1);
  TRACK("l2/2.wav", 16, 100, "Band", "LL", "B", 2);
  TRACK("l2/3.wav", 16, 100, "Band", "LL", "C", 3);
  mc_import_item_free(import(lib, FOLDER("l1")));
  const char *paths[] = {FOLDER("l2")};
  mc_import_options as_is = {.skip_tagging = 1}, tagged = {0};
  mc_import *imp = NULL;
  int before = query_int(lib, "SELECT count(*) FROM tracks");
  CHECK(mc_import_start(lib, paths, 1, &as_is, NULL, NULL, &imp) == MC_OK);
  if (imp) {
    CHECK(wait_state(imp, MC_IMPORT_DONE));
    CHECK(query_int(lib, "SELECT count(*) FROM tracks") == before + 1);
    CHECK(mc_import_accept_as_is(imp, 0) == MC_OK);
    mc_sleep_ms(300);
    CHECK(wait_state(imp, MC_IMPORT_DONE));
    CHECK(query_int(lib, "SELECT count(*) FROM tracks") == before + 1);
    CHECK(query_int(lib, "SELECT count(*) FROM albums WHERE title = 'LL'") == 1);
    CHECK(mc_import_item_get(imp, 0, &it) == MC_OK && it->outcome == MC_IMPORT_OUTCOME_ADDED &&
          it->duplicate_files == 2);
    mc_import_item_free(it);
    mc_import_free(imp);
  }

  /* Two files of other lengths than the track both matched: the second goes beside the
   * first, not over it. */
  mb_set_fake(&k_fake);
  TRACK("m1/1.wav", 16, 1000, "Band", "Mixes", "Mix", 1);
  TRACK("m2/1.wav", 16, 2000, "Band", "Mixes", "Mix", 1);
  for (int k = 0; k < 2; k++) {
    paths[0] = FOLDER(k ? "m2" : "m1");
    imp = NULL;
    CHECK(mc_import_start(lib, paths, 1, &tagged, NULL, NULL, &imp) == MC_OK);
    if (!imp) continue;
    CHECK(wait_state(imp, MC_IMPORT_REVIEW));
    CHECK(mc_import_accept(imp, 0, 0) == MC_OK);
    CHECK(wait_state(imp, MC_IMPORT_DONE));
    mc_import_free(imp);
  }

  /* A match applied, then the existing tags kept instead: the library's copy gets the tags it
   * came with back, and none of the match's ids stay. */
  mb_set_fake(&k_fake);
  TRACK("w/1.wav", 16, 1500, "Tribute", "Mixes", "Mix (ours)", 1);
  paths[0] = FOLDER("w");
  imp = NULL;
  CHECK(mc_import_start(lib, paths, 1, &tagged, NULL, NULL, &imp) == MC_OK);
  if (imp) {
    CHECK(wait_state(imp, MC_IMPORT_REVIEW));
    CHECK(mc_import_accept(imp, 0, 0) == MC_OK);
    CHECK(wait_state(imp, MC_IMPORT_DONE));
    CHECK(mc_import_accept_as_is(imp, 0) == MC_OK);
    mc_sleep_ms(300);
    CHECK(wait_state(imp, MC_IMPORT_DONE));
    mc_import_free(imp);
    CHECK(query_int(lib, "SELECT count(*) FROM tracks WHERE title = 'Mix (ours)'") == 1);
    snprintf(path, sizeof path, "%s/Tribute/Mixes/01 Mix (ours).wav", libdir);
    mc_tags t;
    CHECK(mc_tags_read(path, &t) == MC_OK);
    CHECK_STR(t.artist, "Tribute");
    CHECK_STR(t.title, "Mix (ours)");
    CHECK(!t.mb_albumid && !t.mb_trackid && !t.mb_releasetrackid && !t.album_artist && t.track == 1);
    mc_tags_clear(&t);
  }

  /* The library's own files given to the import: left alone, whatever MusicBrainz says. */
  CHECK(sqlite3_exec(mc_library_db(lib), "UPDATE tracks SET title = 'Corrected' WHERE title = 'Mix (ours)'", NULL,
                     NULL, NULL) == SQLITE_OK);
  before = query_int(lib, "SELECT count(*) FROM tracks");
  char ours[1400];
  snprintf(ours, sizeof ours, "%s/Tribute", libdir);
  paths[0] = ours;
  imp = NULL;
  CHECK(mc_import_start(lib, paths, 1, &tagged, NULL, NULL, &imp) == MC_OK);
  if (imp) {
    CHECK(wait_state(imp, MC_IMPORT_SKIPPED));
    CHECK(mc_import_item_get(imp, 0, &it) == MC_OK && it->outcome == MC_IMPORT_OUTCOME_DUPLICATE &&
          it->duplicate_files == 1 && it->error);
    mc_import_item_free(it);
    mc_import_free(imp);
  }
  CHECK(query_int(lib, "SELECT count(*) FROM tracks") == before);
  CHECK(query_int(lib, "SELECT count(*) FROM tracks WHERE title = 'Corrected'") == 1);

  /* Music in a format that can't be played isn't left out without a word: one item a folder. */
  CHECK(mc_mkdirs(FOLDER("tak")) == MC_OK);
  for (int k = 1; k < 3; k++) {
    snprintf(path, sizeof path, "%s/tak/%d.Tak", root, k);
    FILE *f = mc_fopen(path, "wb");
    CHECK(f && fclose(f) == 0);
  }
  it = import(lib, dir);
  CHECK(it && it->state == MC_IMPORT_FAILED && it->error && strstr(it->error, "TAK"));
  mc_import_item_free(it);

  /* Two artists' albums of one title, saved into one folder. */
  TRACK("gh/a1.wav", 16, 100, "Abba", "Greatest Hits", "Waterloo", 1);
  TRACK("gh/a2.wav", 16, 100, "Abba", "Greatest Hits", "Fernando", 2);
  TRACK("gh/q1.wav", 16, 100, "Queen", "Greatest Hits", "Bohemian Rhapsody", 1);
  TRACK("gh/q2.wav", 16, 100, "Queen", "Greatest Hits", "Bicycle Race", 2);
  paths[0] = FOLDER("gh");
  imp = NULL;
  CHECK(mc_import_start(lib, paths, 1, &as_is, NULL, NULL, &imp) == MC_OK);
  if (imp) {
    CHECK(wait_state(imp, MC_IMPORT_DONE));
    CHECK(mc_import_item_count(imp) == 2);
    for (int w = 0; w < 500 && query_int(lib, "SELECT count(*) FROM albums WHERE title = 'Greatest Hits'") < 2; w++)
      mc_sleep_ms(20);
    mc_import_free(imp);
  }
  CHECK(query_int(lib, "SELECT count(*) FROM albums WHERE title = 'Greatest Hits'") == 2);
  /* One tracklist by two artists is one album, and so are two discs. */
  TRACK("sp/1.wav", 16, 100, "Ann", "Split", "One", 1);
  TRACK("sp/2.wav", 16, 100, "Ann", "Split", "Two", 2);
  TRACK("sp/3.wav", 16, 100, "Bob", "Split", "Three", 3);
  TRACK("sp/4.wav", 16, 100, "Bob", "Split", "Four", 4);
  mc_import_item_free(import(lib, FOLDER("sp")));
  CHECK(query_int(lib, "SELECT count(*) FROM albums WHERE title = 'Split'") == 1);

  mb_set_fake(NULL);
  CHECK(query_int(lib, "SELECT count(DISTINCT duration_ms) FROM tracks WHERE title = 'Mix'") == 2);
  CHECK(query_int(lib, "SELECT count(*) FROM albums WHERE title = 'Mixes'") == 2); /* Band's and Tribute's */
  mc_library_close(lib);
}

static int query_int(mc_library *lib, const char *sql) {
  sqlite3_stmt *stmt;
  int n = -1;
  if (sqlite3_prepare_v2(mc_library_db(lib), sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
  if (sqlite3_step(stmt) == SQLITE_ROW) n = sqlite3_column_int(stmt, 0);
  sqlite3_finalize(stmt);
  return n;
}

int main(int argc, char **argv) {
  CHECK(mc_init() == MC_OK);
  char root[1024], src1[1100], src2[1100], libdir[1100], path[1400];
  snprintf(root, sizeof root, "%s/test_import_dupes.d", argc > 1 ? argv[1] : ".");
  remove_tree(root);
  snprintf(src1, sizeof src1, "%s/src1/Album", root);
  snprintf(src2, sizeof src2, "%s/src2/Album", root);
  snprintf(libdir, sizeof libdir, "%s/lib", root);
  CHECK(mc_mkdirs(libdir) == MC_OK);
  CHECK(write_album(src1, 16, "Dupe Album", "First", "Second"));
  /* The same album in 24 bits, tagged differently. */
  CHECK(write_album(src2, 24, "DUPE ALBUM", "FIRST", "SECOND"));

  mc_library *lib = NULL;
  CHECK(mc_library_open(libdir, &lib) == MC_OK);
  if (!lib) return TEST_RESULT();

  mc_import_item *it = import(lib, src1);
  CHECK(it && it->state == MC_IMPORT_DONE && it->outcome == MC_IMPORT_OUTCOME_NONE);
  mc_import_item_free(it);
  /* Imported from outside: each file knows the hash of what it was imported from. */
  CHECK(query_int(lib, "SELECT count(*) FROM files WHERE length(source_sha256) = 64") == 2);

  /* The better copy replaces it, tagged as the library's tracks, under their names. */
  it = import(lib, src2);
  CHECK(it && it->state == MC_IMPORT_DONE && it->outcome == MC_IMPORT_OUTCOME_REPLACED &&
        it->replaced_files == 2);
  mc_import_item_free(it);
  CHECK(query_int(lib, "SELECT count(*) FROM tracks") == 2);
  CHECK(query_int(lib, "SELECT count(*) FROM albums WHERE title = 'Dupe Album'") == 1);
  CHECK(query_int(lib, "SELECT count(*) FROM tracks WHERE title IN ('First', 'Second')") == 2);
  snprintf(path, sizeof path, "%s/Nobody/Dupe Album/01 First.wav", libdir);
  mc_tags tags;
  CHECK(mc_tags_read(path, &tags) == MC_OK);
  CHECK_STR(tags.title, "First");
  CHECK_STR(tags.album, "Dupe Album");
  CHECK(tags.track == 1 && tags.track_total == 2);
  CHECK(tags.bits_per_sample == 24); /* the new file */
  mc_tags_clear(&tags);
  snprintf(path, sizeof path, "%s/Nobody/Dupe Album/02 Second.wav", libdir);
  CHECK(mc_tags_read(path, &tags) == MC_OK);
  CHECK_STR(tags.title, "Second");
  mc_tags_clear(&tags);
  CHECK(query_int(lib, "SELECT count(*) FROM files WHERE length(source_sha256) = 64") == 2);

  /* A folder put inside the library by hand records what it was, as one from outside does. */
  char inside[1200];
  snprintf(inside, sizeof inside, "%s/Dropped", libdir);
  CHECK(write_album(inside, 16, "Dropped Album", "Third", "Fourth"));
  it = import(lib, inside);
  CHECK(it && it->state == MC_IMPORT_DONE);
  mc_import_item_free(it);
  CHECK(query_int(lib, "SELECT count(*) FROM files") == 4);
  CHECK(query_int(lib, "SELECT count(*) FROM files WHERE length(source_sha256) = 64") == 4);
  CHECK(sqlite3_exec(mc_library_db(lib),
                     "DELETE FROM files WHERE track_uid IN (SELECT uid FROM tracks WHERE title IN ('Third', 'Fourth'));"
                     "DELETE FROM tracks WHERE title IN ('Third', 'Fourth');"
                     "DELETE FROM albums WHERE title = 'Dropped Album'",
                     NULL, NULL, NULL) == SQLITE_OK);

  /* Renamed in the library, the album isn't found by name any more, and the copies' bytes
   * differ from src2's since they were tagged: only the source hashes know them. */
  CHECK(sqlite3_exec(mc_library_db(lib), "UPDATE albums SET title = 'Renamed'", NULL, NULL,
                     NULL) == SQLITE_OK);
  it = import(lib, src2);
  CHECK(it && it->state == MC_IMPORT_SKIPPED && it->outcome == MC_IMPORT_OUTCOME_DUPLICATE &&
        it->duplicate_files == 2);
  mc_import_item_free(it);
  CHECK(query_int(lib, "SELECT count(*) FROM tracks") == 2);

  mc_library_close(lib);
  test_apart(root);
  remove_tree(root);
  mc_shutdown();
  return TEST_RESULT();
}
