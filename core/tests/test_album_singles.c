/* An album the user treats as singles (mc_album_flags.singles): however many tracks it has,
 * they're listed as singles, and the album is left out of every album listing, search and
 * the counts of albums. Never a mix while it is, and back as it was once it isn't. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kithcore/kithcore.h"
#include "library/library_internal.h"
#include "search/search_internal.h"
#include "test.h"
#include "util/platform.h"

#define LONG_MS (MC_MIX_MIN_MS + 60000)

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

static mc_library *open_new(const char *scratch, const char *name, char *path, size_t cap) {
  snprintf(path, cap, "%s/test_album_singles_%s.d", scratch, name);
  remove_tree(path);
  mc_library *lib = NULL;
  CHECK(mc_library_open(path, &lib) == MC_OK);
  return lib;
}

/* Writes as an edit would, so it's logged. */
static void logged(mc_library *lib, const char *sql) {
  CHECK(mc_library_begin_write(lib) == MC_OK);
  int rc = sqlite3_exec(mc_library_db(lib), sql, NULL, NULL, NULL);
  if (rc != SQLITE_OK) fprintf(stderr, "%s: %s\n", sql, mc_library_errmsg(lib));
  CHECK(rc == SQLITE_OK);
  CHECK(mc_library_commit(lib) == MC_OK);
}

static int in_albums(mc_library *lib, const char *title) {
  mc_album_list *list = NULL;
  int found = 0;
  CHECK(mc_library_list_albums(lib, &list) == MC_OK);
  for (int i = 0; list && i < list->count; i++) found += !strcmp(list->items[i].title, title);
  mc_album_list_free(list);
  return found;
}

static int in_artist_albums(mc_library *lib, const char *artist, const char *title) {
  mc_album_list *list = NULL;
  int found = 0;
  CHECK(mc_library_list_artist_albums(lib, artist, &list) == MC_OK);
  for (int i = 0; list && i < list->count; i++) found += !strcmp(list->items[i].title, title);
  mc_album_list_free(list);
  return found;
}

static int singles_count(mc_library *lib, const char *artist) {
  mc_track_list *list = NULL;
  CHECK(mc_library_list_artist_singles(lib, artist, &list) == MC_OK);
  int n = list ? list->count : -1;
  mc_track_list_free(list);
  return n;
}

static int smart_tracks(mc_library *lib) {
  mc_track_list *list = NULL;
  CHECK(mc_smart_preview_tracks(lib, "{\"v\":1,\"match\":{\"field\":\"singles\",\"op\":\"is\",\"value\":true}}",
                                &list) == MC_OK);
  int n = list ? list->count : -1;
  mc_track_list_free(list);
  return n;
}

static int smart_albums(mc_library *lib, const char *title) {
  mc_album_list *list = NULL;
  CHECK(mc_smart_preview_albums(lib, "{\"v\":1,\"match\":{\"field\":\"singles\",\"op\":\"is\",\"value\":true}}",
                                &list) == MC_OK);
  int found = 0;
  for (int i = 0; list && i < list->count; i++) found += !strcmp(list->items[i].title, title);
  mc_album_list_free(list);
  return found;
}

static int album_hits(mc_library *lib, const char *query, const char *title) {
  CHECK(mc_library_search_prepare(lib) == MC_OK);
  mc_search_wait(lib);
  mc_search_results *res = NULL;
  CHECK(mc_library_search(lib, query, 0, &res) == MC_OK);
  int n = 0;
  for (int i = 0; res && i < res->count; i++)
    n += res->items[i].kind == MC_SEARCH_ALBUM && !strcmp(res->items[i].name, title);
  mc_search_results_free(res);
  return n;
}

/* Sets singles alone, as the dialog does: what the album says, with that changed. */
static void set_singles(mc_library *lib, const char *album, int singles) {
  mc_album_flags f;
  CHECK(mc_album_flags_get(lib, album, &f) == MC_OK);
  f.singles = singles;
  CHECK(mc_album_flags_set(lib, album, &f) == MC_OK);
}

/* A pack of three singles, a real album of two, and a one-track single. */
static void seed(mc_library *lib) {
  logged(lib, "INSERT INTO artists (uid, name) VALUES ('ar1', 'Sasha Vale');"
              "INSERT INTO albums (uid, title, artist_uid, year) VALUES"
              " ('alp', 'Pocket Pack', 'ar1', 2010), ('alr', 'Harbour Album', 'ar1', 2011),"
              " ('als', 'Lone Single', 'ar1', 2012);"
              "INSERT INTO tracks (uid, album_uid, artist_uid, title, duration_ms) VALUES"
              " ('p1', 'alp', 'ar1', 'First', 200000), ('p2', 'alp', 'ar1', 'Second', 200000),"
              " ('p3', 'alp', 'ar1', 'Third', 200000),"
              " ('r1', 'alr', 'ar1', 'Bay', 200000), ('r2', 'alr', 'ar1', 'Quay', 200000),"
              " ('s1', 'als', 'ar1', 'Lone Single', 200000);");
}

static void test_listing(const char *scratch) {
  char path[1024];
  mc_library *lib = open_new(scratch, "listing", path, sizeof path);
  if (!lib) return;
  seed(lib);

  /* As it is before: an album of three. */
  CHECK(in_albums(lib, "Pocket Pack") == 1);
  CHECK(singles_count(lib, "ar1") == 1);
  mc_album_flags f;
  CHECK(mc_album_flags_get(lib, "alp", &f) == MC_OK);
  CHECK(!f.singles);

  set_singles(lib, "alp", 1);
  CHECK(mc_album_flags_get(lib, "alp", &f) == MC_OK);
  CHECK(f.singles && !f.mix);

  CHECK(in_albums(lib, "Pocket Pack") == 0);
  CHECK(in_albums(lib, "Harbour Album") == 1);
  CHECK(in_artist_albums(lib, "ar1", "Pocket Pack") == 0);
  CHECK(in_artist_albums(lib, "ar1", "Harbour Album") == 1);
  CHECK(album_hits(lib, "Pocket Pack", "Pocket Pack") == 0);
  CHECK(album_hits(lib, "Harbour", "Harbour Album") == 1);

  /* Its three tracks are the artist's singles, with the lone one. */
  CHECK(singles_count(lib, "ar1") == 4);
  CHECK(smart_tracks(lib) == 4);
  CHECK(smart_albums(lib, "Pocket Pack") == 1);
  CHECK(smart_albums(lib, "Harbour Album") == 0);

  /* Counted as its tracks: three singles, not one. */
  mc_library_stats stats;
  CHECK(mc_library_read_stats(lib, &stats) == MC_OK);
  CHECK(stats.all.albums == 1);
  CHECK(stats.all.singles == 4);

  /* And back. */
  set_singles(lib, "alp", 0);
  CHECK(in_albums(lib, "Pocket Pack") == 1);
  CHECK(singles_count(lib, "ar1") == 1);
  CHECK(album_hits(lib, "Pocket Pack", "Pocket Pack") == 1);
  CHECK(mc_library_read_stats(lib, &stats) == MC_OK);
  CHECK(stats.all.albums == 2);
  CHECK(stats.all.singles == 1);
  mc_library_close(lib);
}

/* An album that's a mix, chosen or by its length, isn't one while it's treated as singles,
 * and is again after. */
static void test_over_mix(const char *scratch) {
  char path[1024];
  mc_library *lib = open_new(scratch, "mix", path, sizeof path);
  if (!lib) return;
  char sql[512];
  snprintf(sql, sizeof sql,
           "INSERT INTO artists (uid, name) VALUES ('ar1', 'Sasha Vale');"
           "INSERT INTO albums (uid, title, artist_uid, mix) VALUES ('alm', 'Chosen Mix', 'ar1', 1),"
           " ('all', 'Long Set', 'ar1', 0);"
           "INSERT INTO tracks (uid, album_uid, artist_uid, title, duration_ms) VALUES"
           " ('m1', 'alm', 'ar1', 'Part One', 200000), ('m2', 'alm', 'ar1', 'Part Two', 200000),"
           " ('l1', 'all', 'ar1', 'Long Set', %d);",
           LONG_MS);
  logged(lib, sql);
  CHECK(in_albums(lib, "Chosen Mix") == 1);
  CHECK(in_albums(lib, "Long Set") == 1);
  CHECK(singles_count(lib, "ar1") == 0);

  set_singles(lib, "alm", 1);
  set_singles(lib, "all", 1);
  mc_album_flags f;
  CHECK(mc_album_flags_get(lib, "alm", &f) == MC_OK);
  CHECK(f.singles && !f.mix);
  CHECK(in_albums(lib, "Chosen Mix") == 0);
  CHECK(in_albums(lib, "Long Set") == 0);
  CHECK(singles_count(lib, "ar1") == 3);
  /* Its tracks aren't the album's to be a mix of now. */
  mc_track_mix tm;
  CHECK(mc_track_mix_get(lib, "l1", &tm) == MC_OK);
  CHECK(!tm.can_set && !tm.mix);

  /* The mix choice was kept, and the length still counts. */
  set_singles(lib, "alm", 0);
  set_singles(lib, "all", 0);
  CHECK(mc_album_flags_get(lib, "alm", &f) == MC_OK);
  CHECK(!f.singles && f.mix && f.mix_by_hand);
  CHECK(mc_album_flags_get(lib, "all", &f) == MC_OK);
  CHECK(!f.singles && f.mix && !f.mix_by_hand);
  CHECK(in_albums(lib, "Chosen Mix") == 1);
  CHECK(in_albums(lib, "Long Set") == 1);
  CHECK(singles_count(lib, "ar1") == 0);
  mc_library_close(lib);
}

/* Set by hand only: logged when set, and not when a new album's 0 says nothing. */
static void test_logged(const char *scratch) {
  char path[1024];
  mc_library *lib = open_new(scratch, "logged", path, sizeof path);
  if (!lib) return;
  seed(lib);
  sqlite3 *db = mc_library_db(lib);
  const char *count_sql = "SELECT count(*) FROM changelog WHERE entity = 'albums' AND field = 'singles'";
  sqlite3_stmt *stmt;
  int n = -1;
  if (sqlite3_prepare_v2(db, count_sql, -1, &stmt, NULL) == SQLITE_OK) {
    if (sqlite3_step(stmt) == SQLITE_ROW) n = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
  }
  CHECK(n == 0);
  set_singles(lib, "alp", 1);
  n = -1;
  if (sqlite3_prepare_v2(db, count_sql, -1, &stmt, NULL) == SQLITE_OK) {
    if (sqlite3_step(stmt) == SQLITE_ROW) n = sqlite3_column_int(stmt, 0);
    sqlite3_finalize(stmt);
  }
  CHECK(n == 1);
  mc_library_close(lib);
}

int main(int argc, char **argv) {
  const char *scratch = argc > 1 ? argv[1] : ".";
  CHECK(mc_init() == MC_OK);
  test_listing(scratch);
  test_over_mix(scratch);
  test_logged(scratch);
  return TEST_RESULT();
}
