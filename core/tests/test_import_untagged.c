/* Importing files with few or no tags against a fake MusicBrainz (mb_set_fake):
 *
 *   - an album whose files have an album tag but no titles or track numbers, which are only
 *     in the file names ("02 2_beta.wav"), and one file with no tags at all: one album item
 *     of three files, matched by the titles from the names and accepted;
 *   - an untagged loose file whose name is the title of a recording with no length: only the
 *     title to go by, so it's left in review, not accepted however well the title matches;
 *   - an untagged file in a folder with two albums: it's not either's, so it's a single;
 *   - an album like the first whose release isn't on MusicBrainz, only another's of a like
 *     title with other songs on it: in review, the files shown on the tracks of their
 *     numbers (by_number), and imported as-is with the numbers and titles of their names;
 *   - an album on no release whose untagged file has no number either, so sorts first: the
 *     "Existing tags" match has its two numbered files on their tracks (33%), the user puts
 *     the third on track 3 (50%, still in review), unmatches one and puts it back, and
 *     imports it, numbered so;
 *   - the same imported as-is: all under the album, not the untagged file's no album;
 *   - an untagged rip in a folder not named like a release: as-is, its files are loose.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "library/library_internal.h"
#include "kithcore/kithcore.h"
#include "tagger/musicbrainz.h"
#include "util/platform.h"
#include "test.h"

#define ARTIST_ID "a1111111-2222-3333-4444-555555555555"
#define OTHER_ID "a2222222-2222-3333-4444-555555555555"
#define LOCKDOWN_REL "b1111111-2222-3333-4444-555555555555" /* "Lockdown", three tracks */
#define LIBATIONS_REL "b2222222-2222-3333-4444-555555555555" /* someone else's "Libations" */
#define SESSIONS_REL "b3333333-2222-3333-4444-555555555555"  /* someone else's "The Sessions" */

/* --- Files --- */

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

/* A tenth of a second of silent 8 kHz mono WAV in dir/name, with these tags (NULL: none).
 * With all three NULL it has no tags at all. */
static int write_track(const char *dir, const char *name, const char *artist, const char *album,
                       const char *title) {
  char path[1300];
  snprintf(path, sizeof path, "%s/%s", dir, name);
  enum { DATA_LEN = 1600 };
  unsigned char hdr[44] = "RIFF....WAVEfmt ";
  put_u32(hdr + 4, 36 + DATA_LEN);
  put_u32(hdr + 16, 16);
  hdr[20] = 1; /* PCM */
  hdr[22] = 1; /* mono */
  put_u32(hdr + 24, 8000);
  put_u32(hdr + 28, 16000);
  hdr[32] = 2;
  hdr[34] = 16;
  memcpy(hdr + 36, "data", 4);
  put_u32(hdr + 40, DATA_LEN);
  FILE *f = mc_fopen(path, "wb");
  if (!f) return 0;
  /* Silence, but no two files alike: identical ones would be duplicates of each other. */
  static unsigned serial;
  unsigned char silence[DATA_LEN] = {0};
  silence[0] = (unsigned char)++serial;
  int ok = fwrite(hdr, sizeof hdr, 1, f) == 1 && fwrite(silence, sizeof silence, 1, f) == 1;
  if (fclose(f) != 0 || !ok) return 0;
  if (!artist && !album && !title) return 1;

  mc_tags tags = {0};
  tags.artist = (char *)artist;
  tags.album_artist = (char *)(album ? artist : NULL);
  tags.album = (char *)album;
  tags.title = (char *)title;
  return mc_tags_write(path, &tags) == MC_OK;
}

/* --- Fake MusicBrainz --- */

static void fake_track(mb_track *t, char rel, int i, const char *title, const char *artist,
                       const char *artist_id) {
  char tid[] = "c0000000-2222-3333-4444-555555555555", rid[] = "d0000000-2222-3333-4444-555555555555";
  tid[1] = rid[1] = rel;
  tid[7] = rid[7] = (char)('1' + i);
  t->id = mc_strdup(tid);
  t->recording_id = mc_strdup(rid);
  t->title = mc_strdup(title);
  t->artist = mc_strdup(artist);
  t->artist_id = mc_strdup(artist_id);
  t->disc = 1;
  t->number = i + 1;
  t->length_ms = 0; /* unknown */
}

static void fake_release(mb_release *out, const char *id, const char *title, const char *artist,
                         const char *artist_id) {
  memset(out, 0, sizeof *out);
  out->id = mc_strdup(id);
  out->title = mc_strdup(title);
  out->artist = mc_strdup(artist);
  out->artist_id = mc_strdup(artist_id);
  out->primary_artist = mc_strdup(artist);
  out->primary_artist_id = mc_strdup(artist_id);
  char rg[] = "e0000000-2222-3333-4444-555555555555";
  rg[1] = id[1];
  out->releasegroup_id = mc_strdup(rg);
  out->release_type = mc_strdup("Album");
  out->disc_total = 1;
  out->year = out->original_year = 2020;
}

static mc_status fake_search_releases(const char *artist, const char *album, int track_count,
                                      char (*ids)[MC_UID_STRLEN], int max, int *n) {
  (void)artist;
  (void)track_count;
  *n = 0;
  if (max >= 1 && album && strcmp(album, "Lockdown") == 0) {
    snprintf(ids[0], MC_UID_STRLEN, "%s", LOCKDOWN_REL);
    *n = 1;
  }
  if (max >= 1 && album && strcmp(album, "Sessions") == 0) {
    snprintf(ids[0], MC_UID_STRLEN, "%s", SESSIONS_REL);
    *n = 1;
  }
  return MC_OK;
}

static mc_status fake_lookup(const char *id, mb_release *out) {
  memset(out, 0, sizeof *out);
  if (strcmp(id, SESSIONS_REL) == 0) {
    static const char *const others[] = {"End of Days", "Re-establish", "Re-emerge"};
    fake_release(out, id, "The Sessions", "Someone Else", OTHER_ID);
    out->tracks = calloc(3, sizeof *out->tracks);
    if (!out->tracks) return MC_ERR_NOMEM;
    out->track_count = 3;
    for (int i = 0; i < 3; i++) fake_track(&out->tracks[i], '3', i, others[i], "Someone Else", OTHER_ID);
    return MC_OK;
  }
  if (strcmp(id, LOCKDOWN_REL) != 0) return MC_ERR_NOT_FOUND;
  static const char *const titles[] = {"Alpha", "Beta", "Gamma"};
  fake_release(out, id, "Lockdown", "Rob", ARTIST_ID);
  out->tracks = calloc(3, sizeof *out->tracks);
  if (!out->tracks) return MC_ERR_NOMEM;
  out->track_count = 3;
  for (int i = 0; i < 3; i++) fake_track(&out->tracks[i], '1', i, titles[i], "Rob", ARTIST_ID);
  return MC_OK;
}

/* Only "Libations": someone else's, on a release of theirs, with no length. */
static mc_status fake_search_recordings(const char *artist, const char *title, mb_release *out, int max,
                                        int *n) {
  (void)artist;
  *n = 0;
  if (max < 1 || !title || strcmp(title, "Libations") != 0) return MC_OK;
  fake_release(out, LIBATIONS_REL, "The Legend", "Someone Else", OTHER_ID);
  out->is_single = 1;
  out->tracks = calloc(1, sizeof *out->tracks);
  if (!out->tracks) return MC_ERR_NOMEM;
  out->track_count = 1;
  fake_track(&out->tracks[0], '2', 0, "Libations", "Someone Else", OTHER_ID);
  *n = 1;
  return MC_OK;
}

static const mb_fake k_fake = {fake_search_releases, fake_lookup, fake_search_recordings, NULL, NULL};

/* --- Sessions --- */

static mc_import_state item_state(mc_import *imp, int idx) {
  mc_import_item *it;
  if (mc_import_item_get(imp, idx, &it) != MC_OK) return MC_IMPORT_FAILED;
  mc_import_state s = it->state;
  mc_import_item_free(it);
  return s;
}

/* Waits until every item has left PENDING, MATCHING and WRITING, or timeout_ms passes. */
static int wait_settled(mc_import *imp, int count, uint32_t timeout_ms) {
  uint64_t deadline = mc_mono_ms() + timeout_ms;
  while (mc_mono_ms() < deadline) {
    int n = mc_import_item_count(imp), settled = 0;
    for (int i = 0; i < n; i++) {
      mc_import_state s = item_state(imp, i);
      settled += s != MC_IMPORT_PENDING && s != MC_IMPORT_MATCHING && s != MC_IMPORT_WRITING;
    }
    if (n == count && settled == n) return 1;
    mc_sleep_ms(20);
  }
  return 0;
}

/* The item whose album (a single's title) is title, or -1. */
static int find_item(mc_import *imp, const char *title) {
  for (int i = 0; i < mc_import_item_count(imp); i++) {
    mc_import_item *it;
    if (mc_import_item_get(imp, i, &it) != MC_OK) continue;
    int same = it->album && strcmp(it->album, title) == 0;
    mc_import_item_free(it);
    if (same) return i;
  }
  return -1;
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
  mb_set_fake(&k_fake);
  char root[1024], src[1100], album[1200], loose[1200], mixed[1200], sessions[1200], takes[1200], demos[1200],
    scratch[1200], lib_dir[1100];
  snprintf(root, sizeof root, "%s/test_import_untagged.d", argc > 1 ? argv[1] : ".");
  remove_tree(root);
  snprintf(src, sizeof src, "%s/src", root);
  snprintf(album, sizeof album, "%s/Rob/Lockdown", src);
  snprintf(loose, sizeof loose, "%s/Loose", src);
  snprintf(mixed, sizeof mixed, "%s/Mixed", src);
  snprintf(sessions, sizeof sessions, "%s/Rob/Sessions", src);
  snprintf(takes, sizeof takes, "%s/Rob/Takes", src);
  snprintf(demos, sizeof demos, "%s/Rob/Demos", src);
  snprintf(scratch, sizeof scratch, "%s/scratch", src);
  snprintf(lib_dir, sizeof lib_dir, "%s/lib", root);
  CHECK(mc_mkdirs(album) == MC_OK && mc_mkdirs(loose) == MC_OK && mc_mkdirs(mixed) == MC_OK && mc_mkdirs(sessions) == MC_OK && mc_mkdirs(takes) == MC_OK &&
        mc_mkdirs(demos) == MC_OK && mc_mkdirs(scratch) == MC_OK &&
        mc_mkdirs(lib_dir) == MC_OK);

  /* An album tag but no titles or numbers; the third file has no tags at all. */
  CHECK(write_track(album, "01 1_alpha.wav", "Rob", "Lockdown", NULL));
  CHECK(write_track(album, "02 2_beta.wav", "Rob", "Lockdown", NULL));
  CHECK(write_track(album, "03 gamma.wav", NULL, NULL, NULL));
  CHECK(write_track(loose, "Libations.wav", NULL, NULL, NULL));
  CHECK(write_track(mixed, "one.wav", "Rob", "First", "One"));
  CHECK(write_track(mixed, "two.wav", "Rob", "Second", "Two"));
  CHECK(write_track(mixed, "Stray.wav", NULL, NULL, NULL));
  CHECK(write_track(sessions, "01 1_no face.wav", "Rob", "Sessions", NULL));
  CHECK(write_track(sessions, "02 2_fingerwave.wav", "Rob", "Sessions", NULL));
  CHECK(write_track(sessions, "03 hush babe.wav", NULL, NULL, NULL));
  CHECK(write_track(takes, "01 1_one.wav", "Rob", "Takes", NULL));
  CHECK(write_track(takes, "02 2_two.wav", "Rob", "Takes", NULL));
  CHECK(write_track(takes, "three.wav", NULL, NULL, NULL));
  CHECK(write_track(demos, "01 first demo.wav", "Rob", "Demos", NULL));
  CHECK(write_track(demos, "second demo.wav", NULL, NULL, NULL));
  CHECK(write_track(scratch, "01 x.wav", NULL, NULL, NULL));
  CHECK(write_track(scratch, "02 y.wav", NULL, NULL, NULL));

  mc_library *lib = NULL;
  mc_import *imp = NULL;
  const char *paths[] = {src};
  mc_import_options opts = {.threshold = 0, .fetch_art = 0};
  CHECK(mc_library_open(lib_dir, &lib) == MC_OK);
  CHECK(lib && mc_import_start(lib, paths, 1, &opts, NULL, NULL, &imp) == MC_OK);
  if (imp) {
    /* Lockdown (three files), Libations, First, Second, Stray, Sessions (three), Takes
     * (three), Demos (two) and scratch (two). */
    CHECK(wait_settled(imp, 9, 20000));
    CHECK(mc_import_item_count(imp) == 9);

    int lockdown = find_item(imp, "Lockdown");
    CHECK(lockdown >= 0 && item_state(imp, lockdown) == MC_IMPORT_DONE);
    mc_import_item *it;
    if (lockdown >= 0 && mc_import_item_get(imp, lockdown, &it) == MC_OK) {
      CHECK(it->kind == MC_IMPORT_ALBUM && it->file_count == 3);
      mc_import_item_free(it);
    }

    /* The title is all there is to go by: not accepted, even though it matches exactly. */
    int libations = find_item(imp, "Libations");
    CHECK(libations >= 0 && item_state(imp, libations) == MC_IMPORT_REVIEW);
    if (libations >= 0 && mc_import_item_get(imp, libations, &it) == MC_OK) {
      CHECK(it->kind == MC_IMPORT_SINGLE && it->match_count == 1);
      mc_import_item_free(it);
    }

    /* Two albums in its folder: the untagged file is neither's. */
    int stray = find_item(imp, "Stray");
    CHECK(stray >= 0);
    if (stray >= 0 && mc_import_item_get(imp, stray, &it) == MC_OK) {
      CHECK(it->kind == MC_IMPORT_SINGLE && it->file_count == 1);
      mc_import_item_free(it);
    }
    CHECK(find_item(imp, "First") >= 0 && find_item(imp, "Second") >= 0);

    /* Nothing of someone else's release agrees but the numbers: in review, each file shown
     * on its number's track, by number only, numbered and titled by its name. */
    int sess = find_item(imp, "Sessions");
    CHECK(sess >= 0 && item_state(imp, sess) == MC_IMPORT_REVIEW);
    if (sess >= 0 && mc_import_item_get(imp, sess, &it) == MC_OK) {
      static const char *const titles[] = {"no face", "fingerwave", "hush babe"};
      CHECK(it->kind == MC_IMPORT_ALBUM && it->file_count == 3 && it->match_count >= 1);
      for (int i = 0; i < it->file_count && i < 3; i++) {
        CHECK(it->files[i].track == i + 1);
        CHECK_STR(it->files[i].title, titles[i]);
      }
      /* The release, listed after "Existing tags" (50%: every file has its number). */
      int rel = 0;
      while (rel < it->match_count && it->matches[rel].existing_tags) rel++;
      CHECK(rel == 1);
      if (rel < it->match_count) {
        const mc_import_match *m = &it->matches[rel];
        CHECK(m->track_count == 3 && m->extra_files == 0 && m->confidence < 0.5);
        CHECK(!m->tracks[0].by_number);
        /* The first pairs as it is (number and artist); the others are on theirs by number. */
        for (int j = 0; j < m->track_count; j++) CHECK(m->tracks[j].file == j);
        for (int j = 1; j < m->track_count; j++) CHECK(m->tracks[j].by_number);
      }
      mc_import_item_free(it);
      CHECK(mc_import_accept_as_is(imp, sess) == MC_OK);
      uint64_t deadline = mc_mono_ms() + 20000;
      while (mc_mono_ms() < deadline && item_state(imp, sess) != MC_IMPORT_DONE) mc_sleep_ms(20);
      CHECK(item_state(imp, sess) == MC_IMPORT_DONE);
    }

    /* No release: only "Existing tags", "three.wav" first and on no track. */
    int tk = find_item(imp, "Takes");
    CHECK(tk >= 0 && item_state(imp, tk) == MC_IMPORT_REVIEW);
    if (tk >= 0 && mc_import_item_get(imp, tk, &it) == MC_OK) {
      CHECK(it->kind == MC_IMPORT_ALBUM && it->file_count == 3 && !it->as_is_loose);
      CHECK(it->match_count == 1);
      if (it->match_count == 1) {
        const mc_import_match *m = &it->matches[0];
        CHECK(m->existing_tags && m->track_count == 3 && m->extra_files == 1);
        CHECK_STR(m->album, "Takes");
        CHECK(m->confidence > 0.33 && m->confidence < 0.34);
        CHECK(m->track_count == 3 && m->tracks[0].file == 1 && m->tracks[1].file == 2 && m->tracks[2].file < 0);
        if (m->track_count == 3) CHECK_STR(m->tracks[1].title, "two");
      }
      CHECK_STR(it->files[0].title, "three");
      mc_import_item_free(it);
    }
    /* Waits for the queue to empty (the item stays in review). */
    #define SETTLE()                                                   \
      do {                                                             \
        for (int w = 0; w < 50; w++) mc_sleep_ms(20);                  \
      } while (0)
    CHECK(tk >= 0 && mc_import_assign(imp, tk, 0, 2, tk, 0) == MC_OK);
    SETTLE();
    CHECK(tk >= 0 && item_state(imp, tk) == MC_IMPORT_REVIEW);
    if (tk >= 0 && mc_import_item_get(imp, tk, &it) == MC_OK) {
      const mc_import_match *m = it->match_count ? &it->matches[0] : NULL;
      CHECK(m && m->confidence > 0.49 && m->confidence < 0.51 && m->extra_files == 0);
      CHECK(m && m->track_count == 3 && m->tracks[2].file == 0);
      if (m && m->track_count == 3) CHECK_STR(m->tracks[2].title, "three");
      mc_import_item_free(it);
    }
    /* Unmatched, "one" leaves track 1, and is put back. */
    CHECK(tk >= 0 && mc_import_unmatch(imp, tk, 0, 1) == MC_OK);
    SETTLE();
    if (tk >= 0 && mc_import_item_get(imp, tk, &it) == MC_OK) {
      const mc_import_match *m = it->match_count ? &it->matches[0] : NULL;
      CHECK(m && m->tracks[0].file < 0 && m->extra_files == 1);
      mc_import_item_free(it);
    }
    CHECK(tk >= 0 && mc_import_assign(imp, tk, 0, 0, tk, 1) == MC_OK);
    SETTLE();
    CHECK(tk >= 0 && mc_import_accept(imp, tk, 0) == MC_OK);
    for (int w = 0; w < 1000 && tk >= 0 && item_state(imp, tk) != MC_IMPORT_DONE; w++) mc_sleep_ms(20);
    CHECK(tk >= 0 && item_state(imp, tk) == MC_IMPORT_DONE);
    if (tk >= 0 && mc_import_item_get(imp, tk, &it) == MC_OK) {
      CHECK(it->chosen == 0);
      mc_import_item_free(it);
    }

    /* As-is with the untagged, unnumbered file first: the album is still the album. */
    int dm = find_item(imp, "Demos");
    CHECK(dm >= 0 && mc_import_accept_as_is(imp, dm) == MC_OK);
    for (int w = 0; w < 1000 && dm >= 0 && item_state(imp, dm) != MC_IMPORT_DONE; w++) mc_sleep_ms(20);

    /* A rip in "scratch": nothing names an album, so as-is its files would be loose. */
    int sc = find_item(imp, "scratch");
    CHECK(sc >= 0);
    if (sc >= 0 && mc_import_item_get(imp, sc, &it) == MC_OK) {
      CHECK(it->kind == MC_IMPORT_ALBUM && it->file_count == 2 && it->as_is_loose);
      mc_import_item_free(it);
    }
    mc_import_free(imp);
  }

  if (lib) {
    /* The album's three tracks, numbered and titled as on the release; nothing else came in. */
    CHECK(query_int(lib, "SELECT count(*) FROM tracks") == 11);
    /* Takes, numbered as placed. */
    CHECK(query_int(lib, "SELECT track_no FROM tracks WHERE title = 'three'") == 3);
    CHECK(query_int(lib, "SELECT track_no FROM tracks WHERE title = 'one'") == 1);
    CHECK(query_int(lib, "SELECT count(*) FROM tracks t JOIN albums a ON a.uid = t.album_uid"
                         " WHERE a.title = 'Takes'") == 3);
    /* Demos as-is: both under it; the unnumbered one has no number. */
    CHECK(query_int(lib, "SELECT count(*) FROM tracks t JOIN albums a ON a.uid = t.album_uid"
                         " WHERE a.title = 'Demos'") == 2);
    CHECK(query_int(lib, "SELECT count(*) FROM tracks WHERE title = 'second demo' AND track_no IS NULL") == 1);
    CHECK(query_int(lib, "SELECT count(*) FROM tracks t JOIN albums a ON a.uid = t.album_uid"
                         " WHERE a.mb_albumid = '" LOCKDOWN_REL "'") == 3);
    CHECK(query_int(lib, "SELECT track_no FROM tracks WHERE title = 'Gamma'") == 3);
    CHECK(query_int(lib, "SELECT track_no FROM tracks WHERE title = 'Beta'") == 2);
    /* Sessions as-is: the numbers and titles of the names, the untagged file's too. */
    CHECK(query_int(lib, "SELECT track_no FROM tracks WHERE title = 'no face'") == 1);
    CHECK(query_int(lib, "SELECT track_no FROM tracks WHERE title = 'fingerwave'") == 2);
    CHECK(query_int(lib, "SELECT track_no FROM tracks WHERE title = 'hush babe'") == 3);
    CHECK(query_int(lib, "SELECT count(*) FROM tracks t JOIN albums a ON a.uid = t.album_uid"
                         " WHERE a.title = 'Sessions'") == 3);
    mc_library_close(lib);
  }
  char path[1400];
  snprintf(path, sizeof path, "%s/Rob/Lockdown (2020)/03 Gamma.wav", lib_dir);
  CHECK(mc_file_exists(path));
  snprintf(path, sizeof path, "%s/Rob/Sessions/03 hush babe.wav", lib_dir);
  CHECK(mc_file_exists(path));

  mb_set_fake(NULL);
  if (!test_failures) remove_tree(root);
  mc_shutdown();
  return TEST_RESULT();
}
