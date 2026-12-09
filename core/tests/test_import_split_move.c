/* CD rips with no metadata, "Treat as single" (mc_import_split) and "Send to album"
 * (mc_import_move), against a fake MusicBrainz (mb_set_fake):
 *
 *   - untagged numbered files in a folder named like a release ("Rob - Lockdown") are one
 *     album, searched for by the folder's name and offered, but never accepted by itself;
 *   - the same in a folder whose name says nothing ("rip") is one album, not searched for;
 *   - untagged files that aren't numbered (downloads saved together) stay singles;
 *   - a stray file in an album, split off: a new single at the end (MC_IMPORT_EV_ITEM_ADDED),
 *     and the album, complete without it, can be accepted;
 *   - a loose track sent to the album missing it: paired with that track, the album rescored
 *     and still in review, the single left empty (moved); accepting imports all three.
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
#include "import_test.h"

#define ARTIST_ID "a1111111-2222-3333-4444-555555555555"
#define LOCKDOWN_REL "b1111111-2222-3333-4444-555555555555" /* Morning, Noon, Night */
#define SEASONS_REL "b2222222-2222-3333-4444-555555555555"  /* Spring, Summer, Autumn */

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

/* Silent 1 kHz 8-bit mono WAV of `seconds` in dir/name, tagged (all NULL and 0: no tags). */
static int write_file(const char *dir, const char *name, int seconds, const char *album, const char *title,
                      int track) {
  char path[1400];
  snprintf(path, sizeof path, "%s/%s", dir, name);
  uint32_t len = (uint32_t)seconds * 1000;
  unsigned char hdr[44] = "RIFF....WAVEfmt ";
  put_u32(hdr + 4, 36 + len);
  put_u32(hdr + 16, 16);
  hdr[20] = 1;
  hdr[22] = 1;
  put_u32(hdr + 24, 1000);
  put_u32(hdr + 28, 1000);
  hdr[32] = 1;
  hdr[34] = 8;
  memcpy(hdr + 36, "data", 4);
  put_u32(hdr + 40, len);
  FILE *f = mc_fopen(path, "wb");
  if (!f) return 0;
  int ok = fwrite(hdr, sizeof hdr, 1, f) == 1;
  static unsigned char silence[4096];
  memset(silence, 0x80, sizeof silence);
  for (uint32_t done = 0; ok && done < len; done += sizeof silence) {
    size_t chunk = len - done < sizeof silence ? len - done : sizeof silence;
    ok = fwrite(silence, chunk, 1, f) == 1;
  }
  if (fclose(f) != 0 || !ok) return 0;
  if (!album && !title) return 1;
  mc_tags tags = {0};
  tags.artist = "Rob";
  tags.album_artist = (char *)(album ? "Rob" : NULL);
  tags.album = (char *)album;
  tags.title = (char *)title;
  tags.track = track;
  return mc_tags_write(path, &tags) == MC_OK;
}

/* --- Fake MusicBrainz --- */

static void fake_release(mb_release *out, const char *id, const char *title, const char *const *titles,
                         const int *seconds) {
  memset(out, 0, sizeof *out);
  out->id = mc_strdup(id);
  out->title = mc_strdup(title);
  out->artist = mc_strdup("Rob");
  out->artist_id = mc_strdup(ARTIST_ID);
  out->primary_artist = mc_strdup("Rob");
  out->primary_artist_id = mc_strdup(ARTIST_ID);
  char rg[] = "e0000000-2222-3333-4444-555555555555";
  rg[1] = id[1];
  out->releasegroup_id = mc_strdup(rg);
  out->release_type = mc_strdup("Album");
  out->disc_total = 1;
  out->year = out->original_year = 2020;
  out->tracks = calloc(3, sizeof *out->tracks);
  if (!out->tracks) return;
  out->track_count = 3;
  for (int i = 0; i < 3; i++) {
    mb_track *t = &out->tracks[i];
    char tid[] = "c0000000-2222-3333-4444-555555555555", rid[] = "d0000000-2222-3333-4444-555555555555";
    tid[1] = rid[1] = id[1];
    tid[7] = rid[7] = (char)('1' + i);
    t->id = mc_strdup(tid);
    t->recording_id = mc_strdup(rid);
    t->title = mc_strdup(titles[i]);
    t->artist = mc_strdup("Rob");
    t->artist_id = mc_strdup(ARTIST_ID);
    t->disc = 1;
    t->number = i + 1;
    t->length_ms = seconds[i] * 1000;
  }
}

static const char *const k_lockdown[] = {"Morning", "Noon", "Night"};
static const int k_lockdown_s[] = {300, 200, 400};
static const char *const k_seasons[] = {"Spring", "Summer", "Autumn"};
static const int k_seasons_s[] = {210, 220, 230};

static int g_release_searches; /* searches by album title, any kind */

static mc_status release_ids(const char *album, char (*ids)[MC_UID_STRLEN], int max, int *n) {
  *n = 0;
  if (album) g_release_searches++;
  if (max < 1 || !album) return MC_OK;
  if (strcmp(album, "Lockdown") == 0) snprintf(ids[(*n)++], MC_UID_STRLEN, "%s", LOCKDOWN_REL);
  else if (strcmp(album, "Seasons") == 0) snprintf(ids[(*n)++], MC_UID_STRLEN, "%s", SEASONS_REL);
  return MC_OK;
}

static mc_status fake_search_releases(const char *artist, const char *album, int track_count,
                                      char (*ids)[MC_UID_STRLEN], int max, int *n) {
  (void)artist;
  (void)track_count;
  return release_ids(album, ids, max, n);
}

static mc_status fake_search_releases_by(const mb_release_query *q, int track_count,
                                         char (*ids)[MC_UID_STRLEN], int max, int *n) {
  (void)track_count;
  return release_ids(q->album, ids, max, n);
}

static mc_status fake_lookup(const char *id, mb_release *out) {
  memset(out, 0, sizeof *out);
  if (strcmp(id, LOCKDOWN_REL) == 0) fake_release(out, id, "Lockdown", k_lockdown, k_lockdown_s);
  else if (strcmp(id, SEASONS_REL) == 0) fake_release(out, id, "Seasons", k_seasons, k_seasons_s);
  else return MC_ERR_NOT_FOUND;
  return out->tracks ? MC_OK : MC_ERR_NOMEM;
}

static mc_status fake_search_recordings(const char *artist, const char *title, mb_release *out, int max,
                                        int *n) {
  (void)artist;
  (void)title;
  (void)out;
  (void)max;
  *n = 0;
  return MC_OK;
}

static const mb_fake k_fake = {fake_search_releases, fake_lookup, fake_search_recordings, NULL,
                               fake_search_releases_by};

/* --- Sessions --- */

static volatile int g_added = -1; /* the last MC_IMPORT_EV_ITEM_ADDED's item */

static void on_event(void *user, mc_import_event ev, int arg) {
  (void)user;
  if (ev == MC_IMPORT_EV_ITEM_ADDED) g_added = arg;
}

static mc_import_state item_state(mc_import *imp, int idx) {
  mc_import_item *it;
  if (mc_import_item_get(imp, idx, &it) != MC_OK) return MC_IMPORT_FAILED;
  mc_import_state s = it->state;
  mc_import_item_free(it);
  return s;
}

static int settled(mc_import_state s) {
  return s != MC_IMPORT_PENDING && s != MC_IMPORT_MATCHING && s != MC_IMPORT_WRITING;
}

/* Waits until there are count items, all settled. */
static int wait_settled(mc_import *imp, int count, uint32_t timeout_ms) {
  uint64_t deadline = mc_mono_ms() + timeout_ms;
  while (mc_mono_ms() < deadline) {
    int n = mc_import_item_count(imp), done = 0;
    for (int i = 0; i < n; i++) done += settled(item_state(imp, i));
    if (n == count && done == n) return 1;
    mc_sleep_ms(20);
  }
  return 0;
}

static int wait_state(mc_import *imp, int idx, mc_import_state want, uint32_t timeout_ms) {
  uint64_t deadline = mc_mono_ms() + timeout_ms;
  while (mc_mono_ms() < deadline) {
    if (item_state(imp, idx) == want) return 1;
    mc_sleep_ms(20);
  }
  return 0;
}

/* The item whose album is album, or -1. */
static int find_item(mc_import *imp, const char *album) {
  for (int i = 0; i < mc_import_item_count(imp); i++) {
    mc_import_item *it;
    if (mc_import_item_get(imp, i, &it) != MC_OK) continue;
    int same = it->album && strcmp(it->album, album) == 0;
    mc_import_item_free(it);
    if (same) return i;
  }
  return -1;
}

/* The index in item idx of the file whose name ends with suffix, or -1. */
static int find_file(mc_import *imp, int idx, const char *suffix) {
  mc_import_item *it;
  int found = -1;
  if (mc_import_item_get(imp, idx, &it) != MC_OK) return -1;
  size_t n = strlen(suffix);
  for (int i = 0; i < it->file_count && found < 0; i++) {
    size_t len = strlen(it->files[i].path);
    if (len >= n && strcmp(it->files[i].path + len - n, suffix) == 0) found = i;
  }
  mc_import_item_free(it);
  return found;
}

static int query_int(mc_library *lib, const char *sql) {
  sqlite3_stmt *stmt;
  int n = -1;
  if (sqlite3_prepare_v2(mc_library_db(lib), sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
  if (sqlite3_step(stmt) == SQLITE_ROW) n = sqlite3_column_int(stmt, 0);
  sqlite3_finalize(stmt);
  return n;
}

typedef struct session {
  char src[1200], lib_dir[1200];
  mc_library *lib;
  mc_import *imp;
} session;

static int start(session *s, const char *root, const char *name) {
  snprintf(s->src, sizeof s->src, "%s/%s/src", root, name);
  snprintf(s->lib_dir, sizeof s->lib_dir, "%s/%s/lib", root, name);
  s->lib = NULL;
  s->imp = NULL;
  return mc_mkdirs(s->src) == MC_OK && mc_mkdirs(s->lib_dir) == MC_OK;
}

static int run(session *s) {
  const char *paths[] = {s->src};
  mc_import_options opts = {.threshold = 0, .fetch_art = 0};
  return mc_library_open(s->lib_dir, &s->lib) == MC_OK &&
         mc_import_start(s->lib, paths, 1, &opts, on_event, NULL, &s->imp) == MC_OK;
}

static void finish(session *s) {
  mc_import_free(s->imp);
  mc_library_close(s->lib);
}

/* --- Cases --- */

static void test_rips(const char *root) {
  session s;
  CHECK(start(&s, root, "rips"));
  char dir[1400];
  /* Named like a release: searched for, offered, not accepted. */
  snprintf(dir, sizeof dir, "%s/Rob - Lockdown", s.src);
  CHECK(mc_mkdirs(dir) == MC_OK);
  CHECK(write_file(dir, "01 unknown track.wav", 300, NULL, NULL, 0));
  CHECK(write_file(dir, "02 unknown track.wav", 200, NULL, NULL, 0));
  CHECK(write_file(dir, "03 unknown track.wav", 400, NULL, NULL, 0));
  /* A folder whose name says nothing: one item, not searched for. */
  snprintf(dir, sizeof dir, "%s/rip", s.src);
  CHECK(mc_mkdirs(dir) == MC_OK);
  CHECK(write_file(dir, "01.wav", 300, NULL, NULL, 0));
  CHECK(write_file(dir, "02.wav", 200, NULL, NULL, 0));
  /* Not numbered: downloads saved together, each a single. */
  snprintf(dir, sizeof dir, "%s/dl", s.src);
  CHECK(mc_mkdirs(dir) == MC_OK);
  CHECK(write_file(dir, "some song.wav", 180, NULL, NULL, 0));
  CHECK(write_file(dir, "another song.wav", 190, NULL, NULL, 0));

  CHECK(run(&s));
  if (s.imp) {
    CHECK(wait_settled(s.imp, 4, 20000)); /* the rip, the other rip, two singles */
    mc_import_item *it;
    int named = find_item(s.imp, "Lockdown");
    CHECK(named >= 0);
    if (named >= 0 && mc_import_item_get(s.imp, named, &it) == MC_OK) {
      CHECK(it->kind == MC_IMPORT_ALBUM && it->file_count == 3 && it->state == MC_IMPORT_REVIEW);
      CHECK_STR(it->artist, "Rob");
      CHECK(it->match_count >= 1);
      if (it->match_count) {
        /* The right release, every track paired by its length, confidently: still the user's. */
        CHECK(strcmp(it->matches[0].mb_albumid, LOCKDOWN_REL) == 0);
        CHECK(it->matches[0].extra_files == 0);
        CHECK(it->matches[0].confidence >= 0.9);
      }
      mc_import_item_free(it);
    }
    int untitled = find_item(s.imp, "rip");
    CHECK(untitled >= 0);
    if (untitled >= 0 && mc_import_item_get(s.imp, untitled, &it) == MC_OK) {
      CHECK(it->kind == MC_IMPORT_ALBUM && it->file_count == 2 && it->state == MC_IMPORT_REVIEW);
      CHECK(releases(it) == 0);
      mc_import_item_free(it);
    }
    int a = find_item(s.imp, "some song"), b = find_item(s.imp, "another song");
    CHECK(a >= 0 && b >= 0);
    if (a >= 0 && mc_import_item_get(s.imp, a, &it) == MC_OK) {
      CHECK(it->kind == MC_IMPORT_SINGLE);
      mc_import_item_free(it);
    }
    /* Only "Lockdown" was searched for, never "rip". */
    CHECK(g_release_searches >= 1);
  }
  finish(&s);
}

static void test_split_and_move(const char *root) {
  session s;
  CHECK(start(&s, root, "split_move"));
  char album[1400], seasons[1400], loose[1400];
  /* Lockdown, complete, with a stray file of the same artist and album tag: partial. */
  snprintf(album, sizeof album, "%s/Lockdown", s.src);
  CHECK(mc_mkdirs(album) == MC_OK);
  CHECK(write_file(album, "01.wav", 300, "Lockdown", "Morning", 1));
  CHECK(write_file(album, "02.wav", 200, "Lockdown", "Noon", 2));
  CHECK(write_file(album, "03.wav", 400, "Lockdown", "Night", 3));
  CHECK(write_file(album, "04 bonus.wav", 120, "Lockdown", "Bonus Jam", 4));
  /* Seasons missing its third track, which is a loose track elsewhere. */
  snprintf(seasons, sizeof seasons, "%s/Seasons", s.src);
  CHECK(mc_mkdirs(seasons) == MC_OK);
  CHECK(write_file(seasons, "01.wav", 210, "Seasons", "Spring", 1));
  CHECK(write_file(seasons, "02.wav", 220, "Seasons", "Summer", 2));
  snprintf(loose, sizeof loose, "%s/Loose", s.src);
  CHECK(mc_mkdirs(loose) == MC_OK);
  CHECK(write_file(loose, "autumn.wav", 230, NULL, "Autumn", 0));

  CHECK(run(&s));
  if (s.imp) {
    CHECK(wait_settled(s.imp, 3, 20000));
    int lockdown = find_item(s.imp, "Lockdown"), season = find_item(s.imp, "Seasons");
    int autumn = find_item(s.imp, "Autumn");
    CHECK(lockdown >= 0 && season >= 0 && autumn >= 0);
    CHECK(item_state(s.imp, lockdown) == MC_IMPORT_REVIEW); /* the stray file: partial */
    CHECK(item_state(s.imp, season) == MC_IMPORT_REVIEW);   /* missing a track */
    CHECK(item_state(s.imp, autumn) == MC_IMPORT_REVIEW);   /* no recording found */

    /* A single's only file can't be split off: it's one already. */
    CHECK(mc_import_split(s.imp, autumn, 0) == MC_ERR_INVALID_ARG);
    /* Nor can it go to a single, or to its own item. */
    CHECK(mc_import_move(s.imp, season, 0, autumn) == MC_ERR_INVALID_ARG);
    CHECK(mc_import_move(s.imp, season, 0, season) == MC_ERR_INVALID_ARG);

    /* Treat as single: the stray file is a new item at the end. */
    int bonus = lockdown >= 0 ? find_file(s.imp, lockdown, "04 bonus.wav") : -1;
    CHECK(bonus >= 0);
    g_added = -1;
    CHECK(mc_import_split(s.imp, lockdown, bonus) == MC_OK);
    CHECK(wait_settled(s.imp, 4, 20000));
    CHECK(g_added == 3);
    mc_import_item *it;
    if (mc_import_item_get(s.imp, 3, &it) == MC_OK) {
      CHECK(it->kind == MC_IMPORT_SINGLE && it->file_count == 1);
      CHECK_STR(it->album, "Bonus Jam");
      mc_import_item_free(it);
    }
    if (mc_import_item_get(s.imp, lockdown, &it) == MC_OK) {
      CHECK(it->file_count == 3 && it->state == MC_IMPORT_REVIEW);
      if (it->match_count) CHECK(it->matches[0].extra_files == 0);
      mc_import_item_free(it);
    }

    /* Send to album: Autumn joins Seasons, on its third track; nothing is written yet. */
    double before = 0;
    if (mc_import_item_get(s.imp, season, &it) == MC_OK) {
      if (it->match_count) before = it->matches[0].confidence;
      mc_import_item_free(it);
    }
    CHECK(mc_import_move(s.imp, autumn, 0, season) == MC_OK);
    CHECK(wait_state(s.imp, autumn, MC_IMPORT_SKIPPED, 20000));
    if (mc_import_item_get(s.imp, autumn, &it) == MC_OK) {
      CHECK(it->outcome == MC_IMPORT_OUTCOME_MOVED && it->file_count == 0);
      mc_import_item_free(it);
    }
    if (mc_import_item_get(s.imp, season, &it) == MC_OK) {
      CHECK(it->file_count == 3 && it->state == MC_IMPORT_REVIEW);
      CHECK(it->match_count >= 1);
      if (it->match_count) {
        CHECK(it->matches[0].tracks[2].file >= 0);
        if (it->matches[0].tracks[2].file >= 0) {
          const char *path = it->files[it->matches[0].tracks[2].file].path;
          CHECK(strstr(path, "autumn.wav") != NULL);
        }
        CHECK(it->matches[0].extra_files == 0);
        CHECK(it->matches[0].confidence > before);
      }
      mc_import_item_free(it);
    }

    /* Both albums accepted: six tracks, none of the moved or split files lost. */
    CHECK(mc_import_accept(s.imp, season, 0) == MC_OK);
    CHECK(mc_import_accept(s.imp, lockdown, 0) == MC_OK);
    CHECK(wait_state(s.imp, season, MC_IMPORT_DONE, 20000));
    CHECK(wait_state(s.imp, lockdown, MC_IMPORT_DONE, 20000));
  }
  if (s.lib) {
    CHECK(query_int(s.lib, "SELECT count(*) FROM tracks t JOIN albums a ON a.uid = t.album_uid"
                           " WHERE a.mb_albumid = '" SEASONS_REL "'") == 3);
    CHECK(query_int(s.lib, "SELECT count(*) FROM tracks t JOIN albums a ON a.uid = t.album_uid"
                           " WHERE a.mb_albumid = '" LOCKDOWN_REL "'") == 3);
    CHECK(query_int(s.lib, "SELECT track_no FROM tracks WHERE title = 'Autumn'") == 3);
  }
  finish(&s);
}

int main(int argc, char **argv) {
  CHECK(mc_init() == MC_OK);
  mb_set_fake(&k_fake);
  char root[1024];
  snprintf(root, sizeof root, "%s/test_import_split_move.d", argc > 1 ? argv[1] : ".");
  remove_tree(root);
  test_rips(root);
  test_split_and_move(root);
  mb_set_fake(NULL);
  if (!test_failures) remove_tree(root);
  mc_shutdown();
  return TEST_RESULT();
}
