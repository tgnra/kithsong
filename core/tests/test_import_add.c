/* Adding to an import in progress (mc_import_add), and keeping existing tags (as-is), against a
 * fake MusicBrainz (mb_set_fake) whose lookups can be held up:
 *
 *   - an item told to keep its tags while it's waiting is never looked up, and one that's being
 *     looked up is imported with them, though what's found would have been accepted;
 *   - folders added while another item is matched, or once the session is idle, join it at the
 *     end, an event each, and are matched; files waiting there already aren't added again;
 *   - what an as-is import works out (title, track number, album, album artist) is written to the
 *     library's copies, beside the tags they had; the originals stay as they were;
 *   - one of a release's discs told to keep its tags isn't joined with the others, whether they're
 *     disc folders being looked up together or it's waiting for them, and is written once;
 *   - a file sent from another album, or numbered by the user, has no more of the old one's tags;
 *   - a match undone by keeping the existing tags leaves what was worked out, not the match's.
 */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kithcore/kithcore.h"
#include "kithcore/tagger.h"
#include "library/library_internal.h"
#include "tagger/import_db.h"
#include "tagger/musicbrainz.h"
#include "tagger/tagger_internal.h"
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

static char g_root[1024];

/* A second of 1 kHz 8-bit mono WAV, unlike any other, at name under the test's folder; no tags
 * if artist and album are NULL. */
static int track(const char *name, const char *artist, const char *album, const char *title, int number) {
  static uint32_t noise = 1;
  char path[1400], dir[1400];
  snprintf(path, sizeof path, "%s/%s", g_root, name);
  snprintf(dir, sizeof dir, "%s", path);
  *strrchr(dir, '/') = '\0';
  if (mc_mkdirs(dir) != MC_OK) return 0;
  unsigned char hdr[44] = "RIFF....WAVEfmt ";
  put_u32(hdr + 4, 1036);
  put_u32(hdr + 16, 16);
  hdr[20] = hdr[22] = hdr[32] = 1;
  put_u32(hdr + 24, 1000);
  put_u32(hdr + 28, 1000);
  hdr[34] = 8;
  memcpy(hdr + 36, "data", 4);
  put_u32(hdr + 40, 1000);
  FILE *f = mc_fopen(path, "wb");
  if (!f) return 0;
  int ok = fwrite(hdr, sizeof hdr, 1, f) == 1;
  for (int i = 0; ok && i < 1000; i++) {
    noise = noise * 1103515245u + 12345u;
    ok = fputc((int)(noise >> 16 & 255), f) != EOF;
  }
  if (fclose(f) != 0 || !ok) return 0;
  if (!artist && !album) return 1;
  mc_tags tags = {.artist = (char *)artist, .album = (char *)album, .title = (char *)title, .track = number};
  return mc_tags_write(path, &tags) == MC_OK;
}

/* --- Fake MusicBrainz: any album is a release of its title by Band, of two tracks; one
 * called "Discs" or "Twin" something, of two discs of two --- */

static mc_mutex g_lock;
static int g_hold;     /* lookups wait */
static int g_free;     /* but for this many */
static int g_searches; /* releases searched for */
static char g_album[64];

static void set_hold_after(int hold, int let_through) {
  mc_mutex_lock(&g_lock);
  g_free = let_through;
  g_hold = hold;
  mc_mutex_unlock(&g_lock);
}

static void set_hold(int hold) {
  set_hold_after(hold, 0);
}

static int searches(void) {
  mc_mutex_lock(&g_lock);
  int n = g_searches;
  mc_mutex_unlock(&g_lock);
  return n;
}

/* An id of kind (a digit) for the album searched for last: each album is a release of its own. */
static char *fake_id(int kind) {
  unsigned sum = 0;
  for (const char *c = g_album; *c; c++) sum = sum * 31 + (unsigned char)*c;
  char id[MC_UID_STRLEN];
  snprintf(id, sizeof id, "%d%07x-2222-3333-4444-555555555555", kind, sum & 0xfffffff);
  return mc_strdup(id);
}

static mc_status fake_search(const char *artist, const char *album, int track_count, char (*ids)[MC_UID_STRLEN],
                             int max, int *n) {
  (void)artist, (void)track_count, (void)max;
  mc_mutex_lock(&g_lock);
  g_searches++;
  int let_through = g_free > 0 && g_free--;
  snprintf(g_album, sizeof g_album, "%s", album ? album : "");
  mc_mutex_unlock(&g_lock);
  for (int held = !let_through, w = 0; held && w < 1000; w++) {
    mc_mutex_lock(&g_lock);
    held = g_hold;
    mc_mutex_unlock(&g_lock);
    if (held) mc_sleep_ms(10);
  }
  char *id = fake_id(1);
  snprintf(ids[0], MC_UID_STRLEN, "%s", id);
  free(id);
  *n = 1;
  return MC_OK;
}

static mc_status fake_lookup(const char *id, mb_release *out) {
  memset(out, 0, sizeof *out);
  out->id = mc_strdup(id);
  out->title = mc_strdup(g_album);
  out->artist = mc_strdup("Band");
  out->primary_artist = mc_strdup("Band");
  int discs = !strncmp(g_album, "Discs", 5) || !strncmp(g_album, "Twin", 4) ? 2 : 1;
  static const char *const titles[] = {"One", "Two", "Three", "Four"};
  out->disc_total = discs;
  out->track_count = discs * 2;
  if (!(out->tracks = calloc((size_t)out->track_count, sizeof *out->tracks))) return MC_ERR_NOMEM;
  for (int i = 0; i < out->track_count; i++) {
    mb_track *t = &out->tracks[i];
    t->id = fake_id(2 + 2 * i);
    t->recording_id = fake_id(3 + 2 * i);
    t->title = mc_strdup(titles[i]);
    t->artist = mc_strdup("Band");
    t->disc = i / 2 + 1;
    t->number = i % 2 + 1;
    t->length_ms = 1000;
  }
  return MC_OK;
}

static const mb_fake k_fake = {fake_search, fake_lookup, NULL, NULL, NULL};

/* --- The session --- */

static int g_added[32], g_added_count, g_idles;

static void on_event(void *user, mc_import_event ev, int arg) {
  (void)user;
  mc_mutex_lock(&g_lock);
  if (ev == MC_IMPORT_EV_ITEM_ADDED && g_added_count < 32) g_added[g_added_count++] = arg;
  if (ev == MC_IMPORT_EV_IDLE) g_idles++;
  mc_mutex_unlock(&g_lock);
}

static int idles(void) {
  mc_mutex_lock(&g_lock);
  int n = g_idles;
  mc_mutex_unlock(&g_lock);
  return n;
}

static mc_import_item *get(mc_import *imp, int idx) {
  mc_import_item *it = NULL;
  return mc_import_item_get(imp, idx, &it) == MC_OK ? it : NULL;
}

static int find(mc_import *imp, const char *album) {
  int n = mc_import_item_count(imp), found = -1;
  for (int i = 0; i < n && found < 0; i++) {
    mc_import_item *it = get(imp, i);
    if (it && it->album && !strcmp(it->album, album)) found = i;
    mc_import_item_free(it);
  }
  return found;
}

static int wait_state(mc_import *imp, int idx, mc_import_state state) {
  for (int w = 0; w < 1000; w++) {
    mc_import_item *it = get(imp, idx);
    int ok = it && it->state == state;
    mc_import_item_free(it);
    if (ok) return 1;
    mc_sleep_ms(10);
  }
  return 0;
}

static int wait_idles(int n) {
  for (int w = 0; w < 1000 && idles() < n; w++) mc_sleep_ms(10);
  return idles() >= n;
}

static int query_int(mc_library *lib, const char *sql) {
  sqlite3_stmt *stmt;
  int n = -1;
  if (sqlite3_prepare_v2(mc_library_db(lib), sql, -1, &stmt, NULL) != SQLITE_OK) return -1;
  if (sqlite3_step(stmt) == SQLITE_ROW) n = sqlite3_column_int(stmt, 0);
  sqlite3_finalize(stmt);
  return n;
}

/* The tags of a file under the test's folder. */
static int read_tags(const char *name, mc_tags *t) {
  char path[1400];
  snprintf(path, sizeof path, "%s/%s", g_root, name);
  memset(t, 0, sizeof *t);
  return mc_tags_read(path, t) == MC_OK;
}

static void test_session(mc_library *lib) {
  CHECK(track("src/First/01.wav", "Band", "First", "One", 1) && track("src/First/02.wav", "Band", "First", "Two", 2));
  CHECK(track("src/Second/01.wav", "Band", "Second", "One", 1) && track("src/Second/02.wav", "Band", "Second", "Two", 2));
  CHECK(track("more/Third/01.wav", "Band", "Third", "One", 1) && track("more/Third/02.wav", "Band", "Third", "Two", 2));
  /* Never accepted by itself: it's half the release. */
  CHECK(track("more/Fourth/01.wav", "Band", "Fourth", "One", 1));
  CHECK(track("late/Fifth/01.wav", "Band", "Fifth", "One", 1) && track("late/Fifth/02.wav", "Band", "Fifth", "Two", 2));

  char src[1100], more[1100], late[1100], nothing[1100];
  snprintf(src, sizeof src, "%s/src", g_root);
  snprintf(more, sizeof more, "%s/more", g_root);
  snprintf(late, sizeof late, "%s/late", g_root);
  snprintf(nothing, sizeof nothing, "%s/nothing", g_root);
  CHECK(mc_mkdirs(nothing) == MC_OK);
  const char *paths[] = {src}, *more_paths[] = {more}, *late_paths[] = {late}, *no_paths[] = {nothing};
  mc_import *imp = NULL;
  set_hold(1);
  CHECK(mc_import_start(lib, paths, 1, &(mc_import_options){0}, on_event, NULL, &imp) == MC_OK);
  if (!imp) return;
  CHECK(wait_state(imp, 0, MC_IMPORT_MATCHING));
  for (int w = 0; w < 1000 && !searches(); w++) mc_sleep_ms(10);
  /* First is being looked up, Second waits. */
  CHECK(mc_import_accept_as_is(imp, 0) == MC_OK && mc_import_accept_as_is(imp, 1) == MC_OK);
  CHECK(mc_import_skip(imp, 1) == MC_ERR_INVALID_ARG); /* only that */
  CHECK(mc_import_add(imp, more_paths, 1) == MC_OK);
  CHECK(mc_import_add(imp, NULL, 0) == MC_ERR_INVALID_ARG);
  CHECK(mc_import_busy(imp));
  set_hold(0);
  CHECK(wait_idles(1) && !mc_import_busy(imp));
  CHECK(mc_import_item_count(imp) == 4 && g_added_count == 2 && g_added[0] == 2 && g_added[1] == 3);
  for (int i = 0; i < 2; i++) {
    mc_import_item *it = get(imp, i);
    CHECK(it && it->state == MC_IMPORT_DONE && it->chosen < 0);
    mc_import_item_free(it);
  }
  int third = find(imp, "Third"), fourth = find(imp, "Fourth");
  mc_import_item *it = get(imp, third);
  CHECK(it && it->state == MC_IMPORT_DONE && it->chosen == 0 && it->file_count == 2);
  mc_import_item_free(it);
  it = get(imp, fourth);
  CHECK(it && it->state == MC_IMPORT_REVIEW && it->file_count == 1);
  mc_import_item_free(it);
  mc_tags t;
  CHECK(read_tags("lib/Band/First/01 One.wav", &t));
  CHECK(!t.mb_albumid && !t.mb_trackid && !t.album_artist); /* nothing to add: nothing written */
  mc_tags_clear(&t);

  /* Idle now. The same folder again: Third is imported, so it's found to be in the library, and
   * Fourth is waiting still. */
  int before = idles();
  CHECK(mc_import_add(imp, more_paths, 1) == MC_OK && wait_idles(before + 1));
  CHECK(mc_import_item_count(imp) == 5);
  it = get(imp, 4);
  CHECK(it && it->state == MC_IMPORT_SKIPPED && it->outcome == MC_IMPORT_OUTCOME_DUPLICATE);
  mc_import_item_free(it);
  /* No music in it: only idle again. Then an album, matched like the rest. */
  before = idles();
  CHECK(mc_import_add(imp, no_paths, 1) == MC_OK && wait_idles(before + 1) && mc_import_item_count(imp) == 5);
  CHECK(mc_import_add(imp, late_paths, 1) == MC_OK && wait_idles(before + 2));
  it = get(imp, 5);
  CHECK(it && it->state == MC_IMPORT_DONE && it->chosen == 0 && it->file_count == 2);
  mc_import_item_free(it);
  mc_import_free(imp);
  CHECK(query_int(lib, "SELECT count(*) FROM tracks") == 8);
  CHECK(query_int(lib, "SELECT count(*) FROM albums WHERE title = 'Fifth' AND mb_albumid IS NOT NULL") == 1);
}

static void test_inferred(mc_library *lib) {
  /* An album's files with no titles or numbers but in their names, one with no tags at all; one
   * by a guest; one with a genre to keep. */
  CHECK(track("tags/Album/01 alpha.wav", "Solo", "Album", NULL, 0));
  CHECK(track("tags/Album/02 beta.wav", NULL, NULL, NULL, 0));
  CHECK(track("tags/Album/03 gamma.wav", "Solo feat. Guest", "Album", "Gamma (ours)", 0));
  CHECK(track("tags/Album/04 delta.wav", "Solo", "Album", "Delta", 9));
  char path[1400];
  snprintf(path, sizeof path, "%s/tags/Album/01 alpha.wav", g_root);
  CHECK(mc_tags_write(path, &(mc_tags){.genre = "Dub", .year = 1999}) == MC_OK);
  CHECK(track("tags/Loose/Someone - Song.wav", NULL, NULL, NULL, 0));

  char dir[1100];
  snprintf(dir, sizeof dir, "%s/tags", g_root);
  const char *paths[] = {dir};
  mc_import *imp = NULL;
  CHECK(mc_import_start(lib, paths, 1, &(mc_import_options){.skip_tagging = 1}, on_event, NULL, &imp) == MC_OK);
  if (!imp) return;
  int before = idles();
  CHECK(wait_idles(before + 1) || find(imp, "Album") >= 0);
  int album = find(imp, "Album");
  CHECK(album >= 0 && wait_state(imp, album, MC_IMPORT_DONE));
  int song = find(imp, "Song");
  CHECK(song >= 0 && wait_state(imp, song, MC_IMPORT_DONE));

  mc_tags t;
  CHECK(read_tags("lib/Solo/Album (1999)/01 alpha.wav", &t));
  CHECK_STR(t.title, "alpha");
  CHECK_STR(t.album, "Album");
  CHECK_STR(t.artist, "Solo");
  CHECK_STR(t.genre, "Dub");
  CHECK(t.track == 1 && t.year == 1999 && !t.album_artist);
  mc_tags_clear(&t);
  CHECK(read_tags("lib/Solo/Album (1999)/02 beta.wav", &t));
  CHECK_STR(t.title, "beta");
  CHECK_STR(t.album, "Album");
  CHECK_STR(t.album_artist, "Solo");
  CHECK(t.track == 2);
  mc_tags_clear(&t);
  CHECK(read_tags("lib/Solo/Album (1999)/03 Gamma (ours).wav", &t));
  CHECK_STR(t.title, "Gamma (ours)"); /* a title it has stays */
  CHECK_STR(t.artist, "Solo feat. Guest");
  CHECK_STR(t.album_artist, "Solo");
  CHECK(t.track == 3);
  mc_tags_clear(&t);
  CHECK(read_tags("lib/Solo/Album (1999)/09 Delta.wav", &t));
  CHECK(t.track == 9 && !t.album_artist); /* and so does a number */
  mc_tags_clear(&t);
  CHECK(read_tags("lib/Someone/Song.wav", &t));
  CHECK_STR(t.title, "Song");
  CHECK_STR(t.artist, "Someone");
  CHECK(!t.album && !t.track);
  mc_tags_clear(&t);
  CHECK(query_int(lib, "SELECT count(*) FROM tracks t JOIN artists a ON a.uid = t.artist_uid"
                       " WHERE t.title = 'Song' AND a.name = 'Someone'") == 1);
  /* The originals are never changed. */
  CHECK(read_tags("tags/Album/02 beta.wav", &t));
  CHECK(!t.title && !t.album && !t.track);
  mc_tags_clear(&t);
  mc_import_free(imp);
}

static int g_writes; /* items written to the library */

static mc_status count_write(mc_library *lib, const mc_db_album *album, const mc_db_track *tracks, int count) {
  mc_mutex_lock(&g_lock);
  g_writes++;
  mc_mutex_unlock(&g_lock);
  return mc_import_db_write(lib, album, tracks, count);
}

/* Two folders that are a release's two discs, and as-is for one of them (keep) while the search
 * after let_through others waits: it's imported alone, once, and the other stays its own. */
static void test_disc(mc_library *lib, const char *name, const char *album1, const char *album2, int let_through,
                      int keep) {
  char f[4][200], dir[1300];
  snprintf(f[0], sizeof f[0], "%s/%s A/01.wav", name, album1);
  snprintf(f[1], sizeof f[1], "%s/%s A/02.wav", name, album1);
  snprintf(f[2], sizeof f[2], "%s/%s B/01.wav", name, album2);
  snprintf(f[3], sizeof f[3], "%s/%s B/02.wav", name, album2);
  CHECK(track(f[0], "Band", album1, "One", 1) && track(f[1], "Band", album1, "Two", 2));
  CHECK(track(f[2], "Band", album2, "Three", 1) && track(f[3], "Band", album2, "Four", 2));
  snprintf(dir, sizeof dir, "%s/%s", g_root, name);
  const char *paths[] = {dir};
  mc_import *imp = NULL;
  int before = idles(), searched = searches();
  set_hold_after(1, let_through);
  mc_import_set_db_write(count_write);
  g_writes = 0;
  CHECK(mc_import_start(lib, paths, 1, &(mc_import_options){0}, on_event, NULL, &imp) == MC_OK);
  if (!imp) return;
  for (int w = 0; w < 1000 && searches() <= searched + let_through; w++) mc_sleep_ms(10);
  CHECK(mc_import_accept_as_is(imp, keep) == MC_OK);
  set_hold(0);
  CHECK(wait_idles(before + 1) && mc_import_item_count(imp) == 2);
  mc_import_item *it = get(imp, keep), *other = get(imp, !keep);
  CHECK(it && it->state == MC_IMPORT_DONE && it->chosen < 0 && it->file_count == 2);
  CHECK(other && other->state == MC_IMPORT_REVIEW && other->file_count == 2);
  CHECK(g_writes == 1);
  mc_import_item_free(it);
  mc_import_item_free(other);
  mc_import_free(imp);
  mc_import_set_db_write(NULL);
}

/* A file of another album sent to this one, whose own file the user numbers anew. */
static void test_moved(mc_library *lib) {
  CHECK(track("move/Away/02.wav", "Mover", "Away", "Went", 2) && track("move/Home/03.wav", "Mover", "Home", "Stayed", 3));
  char path[1400];
  snprintf(path, sizeof path, "%s/move/Away/02.wav", g_root);
  mc_tags with = {.album_artist = "Various Artists", .mb_albumid = "11111111-2222-3333-4444-555555555555",
                  .track = 2, .track_total = 5};
  CHECK(mc_tags_write(path, &with) == MC_OK);
  snprintf(path, sizeof path, "%s/move/Home/03.wav", g_root);
  CHECK(mc_tags_write(path, &(mc_tags){.track = 3, .track_total = 12}) == MC_OK);
  char dir[1100];
  snprintf(dir, sizeof dir, "%s/move", g_root);
  const char *paths[] = {dir};
  mc_import *imp = NULL;
  int before = idles();
  CHECK(mc_import_start(lib, paths, 1, &(mc_import_options){0}, on_event, NULL, &imp) == MC_OK);
  if (!imp) return;
  CHECK(wait_idles(before + 1));
  int home = find(imp, "Home"), away = find(imp, "Away");
  CHECK(mc_import_move(imp, away, 0, home) == MC_OK && wait_idles(before + 2));
  mc_import_item *it = get(imp, home);
  int own = 0, stayed = 0;
  while (it && own < it->match_count && !it->matches[own].existing_tags) own++;
  while (it && stayed < it->file_count && strcmp(it->files[stayed].title, "Stayed")) stayed++;
  CHECK(it && it->file_count == 2 && own < it->match_count && stayed < 2);
  mc_import_item_free(it);
  CHECK(mc_import_assign(imp, home, own, 0, home, stayed) == MC_OK && wait_idles(before + 3));
  CHECK(mc_import_accept(imp, home, own) == MC_OK && wait_idles(before + 4));
  mc_tags t;
  CHECK(read_tags("lib/Mover/Home/01 Stayed.wav", &t));
  CHECK(t.track == 1 && t.track_total == 12);
  mc_tags_clear(&t);
  CHECK(read_tags("lib/Mover/Home/02 Went.wav", &t));
  CHECK_STR(t.album, "Home");
  CHECK_STR(t.album_artist, "Mover");
  CHECK(t.track == 2 && !t.mb_albumid);
  mc_tags_clear(&t);
  mc_import_free(imp);
}

/* A match, then the existing tags after all: without the match's, with what's worked out. */
static void test_undone(mc_library *lib) {
  CHECK(track("undo/01 intro.wav", "Other", "Undone", NULL, 0) && track("undo/02 outro.wav", NULL, NULL, NULL, 0));
  char dir[1100];
  snprintf(dir, sizeof dir, "%s/undo", g_root);
  const char *paths[] = {dir};
  mc_import *imp = NULL;
  int before = idles();
  CHECK(mc_import_start(lib, paths, 1, &(mc_import_options){0}, on_event, NULL, &imp) == MC_OK);
  if (!imp) return;
  CHECK(wait_idles(before + 1));
  mc_import_item *it = get(imp, 0);
  int rel = 0;
  while (it && rel < it->match_count && it->matches[rel].existing_tags) rel++;
  CHECK(it && it->file_count == 2 && rel < it->match_count);
  int state = it ? (int)it->state : -1;
  mc_import_item_free(it);
  if (state == MC_IMPORT_REVIEW) CHECK(mc_import_accept(imp, 0, rel) == MC_OK && wait_idles(before + 2));
  mc_tags t;
  CHECK(read_tags("lib/Band/Undone/02 Two.wav", &t));
  CHECK(t.mb_albumid != NULL);
  mc_tags_clear(&t);
  before = idles();
  CHECK(mc_import_accept_as_is(imp, 0) == MC_OK && wait_idles(before + 1));
  CHECK(read_tags("lib/Other/Undone/02 outro.wav", &t));
  CHECK_STR(t.title, "outro");
  CHECK_STR(t.album, "Undone");
  CHECK_STR(t.album_artist, "Other");
  CHECK(t.track == 2 && !t.artist && !t.mb_albumid && !t.mb_trackid);
  mc_tags_clear(&t);
  mc_import_free(imp);
}

int main(int argc, char **argv) {
  CHECK(mc_init() == MC_OK);
  mc_mutex_init(&g_lock);
  mb_set_fake(&k_fake);
  snprintf(g_root, sizeof g_root, "%s/test_import_add.d", argc > 1 ? argv[1] : ".");
  remove_tree(g_root);
  char lib_dir[1100];
  snprintf(lib_dir, sizeof lib_dir, "%s/lib", g_root);
  CHECK(mc_mkdirs(lib_dir) == MC_OK);
  mc_library *lib = NULL;
  CHECK(mc_library_open(lib_dir, &lib) == MC_OK);
  if (lib) {
    test_session(lib);
    test_inferred(lib);
    test_undone(lib);
    test_disc(lib, "join1", "Discs Disc1", "Discs Disc2", 0, 0);
    test_disc(lib, "join2", "Discs Disc1", "Discs Disc2", 0, 1);
    test_disc(lib, "held", "Twin", "Twin", 1, 0);
    test_moved(lib);
    mc_library_close(lib);
  }
  mb_set_fake(NULL);
  if (!test_failures) remove_tree(g_root);
  mc_mutex_destroy(&g_lock);
  mc_shutdown();
  return TEST_RESULT();
}
