/* Artists' photos (kithcore/artist_photo.h) against fake MusicBrainz and Wikimedia: reading
 * their answers, the square cut, one artist looked up (found, missing, offline), the credit,
 * and the worker: who it looks up, that a miss isn't asked about again, retrying, and waiting
 * out a network failure. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sqlite3.h>
#include <stb_image.h>
#include <stb_image_write.h>

#include "art/artist_photo_internal.h"
#include "kithcore/kithcore.h"
#include "library/library_internal.h"
#include "tagger/musicbrainz.h"
#include "test.h"
#include "util/platform.h"

#define A_FOUND "0192f1e4-7c3a-7b21-9d4e-00000000000a" /* Wikidata item with an image */
#define A_IMAGE "0192f1e4-7c3a-7b21-9d4e-00000000000b" /* no Wikidata, a Commons image link */
#define A_NONE "0192f1e4-7c3a-7b21-9d4e-00000000000c"  /* nothing */
#define A_AWAY "0192f1e4-7c3a-7b21-9d4e-00000000000d"  /* nothing of theirs here */
#define A_NOID "0192f1e4-7c3a-7b21-9d4e-00000000000e"  /* no MusicBrainz id */

#define MB_FOUND "a74b1b7f-71a5-4011-9441-d0b5e4122711"
#define MB_IMAGE "b74b1b7f-71a5-4011-9441-d0b5e4122711"
#define MB_NONE "c74b1b7f-71a5-4011-9441-d0b5e4122711"
#define MB_AWAY "d74b1b7f-71a5-4011-9441-d0b5e4122711"

static int exec(sqlite3 *db, const char *sql) {
  char *err = NULL;
  int rc = sqlite3_exec(db, sql, NULL, NULL, &err);
  if (rc != SQLITE_OK) fprintf(stderr, "sql: %s\n", err ? err : "?");
  sqlite3_free(err);
  return rc;
}

/* --- Images --- */

typedef struct img {
  unsigned char *data;
  size_t len;
} img;

static void img_write(void *user, void *data, int size) {
  img *t = user;
  unsigned char *more = realloc(t->data, t->len + (size_t)size);
  if (!more) return;
  memcpy(more + t->len, data, (size_t)size);
  t->data = more;
  t->len += (size_t)size;
}

/* A w x h PNG, red down to row red_rows, blue below. */
static img make_png(int w, int h, int red_rows) {
  img t = {NULL, 0};
  unsigned char *px = malloc((size_t)w * h * 3);
  if (!px) return t;
  for (int y = 0; y < h; y++)
    for (int x = 0; x < w; x++) {
      unsigned char *p = px + ((size_t)y * w + x) * 3;
      p[0] = y < red_rows ? 255 : 0;
      p[1] = 0;
      p[2] = y < red_rows ? 0 : 255;
    }
  stbi_write_png_to_func(img_write, &t, w, h, 3, px, w * 3);
  free(px);
  return t;
}

/* --- Fakes --- */

static mc_mutex lock;
static int mb_calls, wm_calls, offline;
static char last_commons_url[1024];
static img photo_png;

static mc_status fake_links(const char *mbid, mb_artist_links *out) {
  mc_mutex_lock(&lock);
  mb_calls++;
  int off = offline;
  mc_mutex_unlock(&lock);
  if (off) return MC_ERR_NET;
  if (!strcmp(mbid, MB_FOUND)) snprintf(out->wikidata, sizeof out->wikidata, "Q42");
  else if (!strcmp(mbid, MB_IMAGE)) snprintf(out->commons_file, sizeof out->commons_file, "Band_live.png");
  else if (!strcmp(mbid, MB_AWAY)) snprintf(out->wikidata, sizeof out->wikidata, "Q42");
  else if (strcmp(mbid, MB_NONE)) return MC_ERR_NOT_FOUND;
  return MC_OK;
}

static mc_status reply(mc_buffer *body, const char *text, size_t len) {
  body->data = malloc(len + 1);
  if (!body->data) return MC_ERR_NOMEM;
  memcpy(body->data, text, len);
  body->data[len] = '\0';
  body->len = len;
  return MC_OK;
}

static const char k_commons[] =
  "{\"batchcomplete\":true,\"query\":{\"pages\":[{\"ns\":6,\"title\":\"File:X\",\"imageinfo\":[{"
  "\"thumburl\":\"https://upload.wikimedia.org/thumb/x.png\","
  "\"url\":\"https://upload.wikimedia.org/x.png\","
  "\"descriptionurl\":\"https://commons.wikimedia.org/wiki/File:X\","
  "\"extmetadata\":{\"Artist\":{\"value\":\"<a href=\\\"//commons.wikimedia.org/wiki/User:J\\\">Jane &amp; Joe</a>\"},"
  "\"LicenseShortName\":{\"value\":\"CC BY-SA 4.0\"},"
  "\"LicenseUrl\":{\"value\":\"https://creativecommons.org/licenses/by-sa/4.0\"}}}]}]}}";

static mc_status fake_get(const char *url, mc_buffer *body, long *http, const mc_http_cancel *cancel) {
  (void)cancel;
  mc_mutex_lock(&lock);
  wm_calls++;
  int off = offline;
  if (strstr(url, "commons.wikimedia.org/w/api.php")) snprintf(last_commons_url, sizeof last_commons_url, "%s", url);
  mc_mutex_unlock(&lock);
  if (off) return MC_ERR_NET;
  *http = 200;
  if (strstr(url, "wikidata.org") && strstr(url, "entity=Q42")) {
    static const char j[] =
      "{\"claims\":{\"P18\":[{\"mainsnak\":{\"datavalue\":{\"value\":\"Old one.jpg\"}},\"rank\":\"deprecated\"},"
      "{\"mainsnak\":{\"datavalue\":{\"value\":\"A b (2010).png\"}},\"rank\":\"normal\"}]}}";
    return reply(body, j, sizeof j - 1);
  }
  if (strstr(url, "wikidata.org")) {
    static const char j[] = "{\"claims\":{}}";
    return reply(body, j, sizeof j - 1);
  }
  if (strstr(url, "commons.wikimedia.org/w/api.php")) return reply(body, k_commons, sizeof k_commons - 1);
  if (!strcmp(url, "https://upload.wikimedia.org/thumb/x.png"))
    return reply(body, (const char *)photo_png.data, photo_png.len);
  *http = 404;
  return reply(body, "", 0);
}

static void counts(int *mb, int *wm) {
  mc_mutex_lock(&lock);
  *mb = mb_calls;
  *wm = wm_calls;
  mc_mutex_unlock(&lock);
}

static void set_offline(int on) {
  mc_mutex_lock(&lock);
  offline = on;
  mc_mutex_unlock(&lock);
}

/* --- Parsing --- */

static void test_parse(void) {
  static const char mb[] =
    "{\"id\":\"x\",\"relations\":["
    "{\"type\":\"wikidata\",\"ended\":true,\"url\":{\"resource\":\"https://www.wikidata.org/wiki/Q1\"}},"
    "{\"type\":\"official homepage\",\"url\":{\"resource\":\"https://example.org/\"}},"
    "{\"type\":\"image\",\"url\":{\"resource\":\"https://commons.wikimedia.org/wiki/File:Thom_Yorke%2C_2010.jpg\"}},"
    "{\"type\":\"wikidata\",\"url\":{\"resource\":\"https://www.wikidata.org/wiki/Q44190\"}}]}";
  mb_artist_links links;
  CHECK(mb_artist_links_parse(mb, sizeof mb - 1, &links) == MC_OK);
  CHECK_STR(links.wikidata, "Q44190"); /* the ended one is passed over */
  CHECK_STR(links.commons_file, "Thom_Yorke,_2010.jpg");
  static const char bad[] =
    "{\"relations\":[{\"type\":\"wikidata\",\"url\":{\"resource\":\"https://www.wikidata.org/wiki/P18\"}},"
    "{\"type\":\"image\",\"url\":{\"resource\":\"https://example.org/wiki/File:x.jpg\"}}]}";
  CHECK(mb_artist_links_parse(bad, sizeof bad - 1, &links) == MC_OK);
  CHECK(links.wikidata[0] == '\0' && links.commons_file[0] == '\0');
  CHECK(mb_artist_links_parse("nope", 4, &links) == MC_ERR_FORMAT);

  char file[256];
  static const char wd[] =
    "{\"claims\":{\"P18\":[{\"mainsnak\":{\"datavalue\":{\"value\":\"a.jpg\"}},\"rank\":\"normal\"},"
    "{\"mainsnak\":{\"datavalue\":{\"value\":\"b.jpg\"}},\"rank\":\"preferred\"},"
    "{\"mainsnak\":{\"datavalue\":{\"value\":\"c.jpg\"}},\"rank\":\"normal\"}]}}";
  CHECK(ap_wikidata_image_parse(wd, sizeof wd - 1, file, sizeof file) == MC_OK);
  CHECK(!strcmp(file, "b.jpg"));
  static const char wd_none[] = "{\"claims\":{}}";
  CHECK(ap_wikidata_image_parse(wd_none, sizeof wd_none - 1, file, sizeof file) == MC_ERR_NOT_FOUND);
  static const char wd_err[] = "{\"error\":{\"code\":\"no-such-entity\"}}";
  CHECK(ap_wikidata_image_parse(wd_err, sizeof wd_err - 1, file, sizeof file) == MC_ERR_NOT_FOUND);

  ap_commons c;
  CHECK(ap_commons_parse(k_commons, sizeof k_commons - 1, &c) == MC_OK);
  CHECK_STR(c.thumb_url, "https://upload.wikimedia.org/thumb/x.png");
  CHECK_STR(c.source_url, "https://commons.wikimedia.org/wiki/File:X");
  CHECK_STR(c.author, "Jane & Joe");
  CHECK_STR(c.license, "CC BY-SA 4.0");
  CHECK_STR(c.license_url, "https://creativecommons.org/licenses/by-sa/4.0");
  ap_commons_clear(&c);
  static const char missing[] = "{\"query\":{\"pages\":[{\"title\":\"File:Y\",\"missing\":true}]}}";
  CHECK(ap_commons_parse(missing, sizeof missing - 1, &c) == MC_ERR_NOT_FOUND);
  /* The older form, pages by id, and a thumbnail that isn't https: refused. */
  static const char old[] =
    "{\"query\":{\"pages\":{\"12\":{\"imageinfo\":[{\"url\":\"http://x/y.jpg\","
    "\"descriptionurl\":\"https://commons.wikimedia.org/wiki/File:Y\"}]}}}}";
  CHECK(ap_commons_parse(old, sizeof old - 1, &c) == MC_ERR_FORMAT);

  char *t = ap_html_text("  <span class=\"x\">Ann&eacute;e &#233;t&#xE9;</span><br/>\n &lt;3 &amp;&nbsp;co ");
  CHECK_STR(t, "Ann&eacute;e \xC3\xA9t\xC3\xA9 <3 & co");
  free(t);
  CHECK(ap_html_text("<b> </b>") == NULL);
  char longer[1200];
  memset(longer, 'a', sizeof longer - 1);
  longer[sizeof longer - 1] = '\0';
  t = ap_html_text(longer);
  CHECK(t && strlen(t) <= 300);
  free(t);
}

/* --- The square --- */

static void test_square(void) {
  /* 200 x 600, red for the top 100 rows: the cut starts a fifth of the 400 spare rows down
   * (80), so its top 20 rows are red and the rest blue. */
  img portrait = make_png(200, 600, 100);
  mc_buffer in = {(char *)portrait.data, portrait.len}, out;
  CHECK(ap_square(&in, &out) == MC_OK);
  int w = 0, h = 0, comp = 0;
  unsigned char *px = out.data ? stbi_load_from_memory((unsigned char *)out.data, (int)out.len, &w, &h, &comp, 3) : NULL;
  CHECK(px && w == 200 && h == 200);
  if (px && w == 200 && h == 200) {
    CHECK(px[(5 * 200 + 100) * 3] > 200 && px[(5 * 200 + 100) * 3 + 2] < 60);    /* row 5: red */
    CHECK(px[(100 * 200 + 100) * 3] < 60 && px[(100 * 200 + 100) * 3 + 2] > 200); /* row 100: blue */
  }
  stbi_image_free(px);
  mc_buffer_free(&out);
  free(portrait.data);

  /* Big and wide: cut to its height, then scaled down to MC_ARTIST_PHOTO_SIZE. */
  img wide = make_png(1500, 1000, 0);
  in = (mc_buffer){(char *)wide.data, wide.len};
  CHECK(ap_square(&in, &out) == MC_OK);
  CHECK(out.data && stbi_info_from_memory((unsigned char *)out.data, (int)out.len, &w, &h, &comp) &&
        w == MC_ARTIST_PHOTO_SIZE && h == MC_ARTIST_PHOTO_SIZE);
  mc_buffer_free(&out);
  free(wide.data);

  in = (mc_buffer){"GIF89a....", 10};
  CHECK(ap_square(&in, &out) == MC_ERR_FORMAT);
}

/* --- One artist --- */

static mc_library *make_library(const char *scratch, const char *name) {
  char path[1024];
  snprintf(path, sizeof path, "%s/%s", scratch, name);
  mc_remove_tree(path);
  mc_library *lib = NULL;
  if (mc_library_open(path, &lib) != MC_OK) return NULL;
  sqlite3 *db = mc_library_db(lib);
  int rc = exec(db,
                "INSERT INTO artists (uid, name, sort_name, mb_artistid) VALUES"
                " ('" A_FOUND "', 'Found', NULL, '" MB_FOUND "'),"
                " ('" A_IMAGE "', 'Image', NULL, '" MB_IMAGE "'),"
                " ('" A_NONE "', 'None', NULL, '" MB_NONE "'),"
                " ('" A_AWAY "', 'Away', NULL, '" MB_AWAY "'),"
                " ('" A_NOID "', 'No id', NULL, NULL);"
                "INSERT INTO albums (uid, title, artist_uid) VALUES ('al1', 'Al', '" A_FOUND "');"
                "INSERT INTO album_artists (uid, album_uid, artist_uid, position) VALUES"
                " ('aa1', 'al1', '" A_FOUND "', 0);"
                "INSERT INTO tracks (uid, album_uid, artist_uid, title) VALUES"
                " ('t1', 'al1', NULL, '1'), ('t2', NULL, '" A_IMAGE "', '2'),"
                " ('t3', NULL, '" A_NONE "', '3'), ('t4', NULL, '" A_AWAY "', '4'),"
                " ('t5', NULL, '" A_NOID "', '5');"
                "INSERT INTO track_artists (uid, track_uid, artist_uid, position) VALUES"
                " ('ta3', 't3', '" A_NONE "', 0);"
                "INSERT INTO files (uid, track_uid, path, format) VALUES"
                " ('f1', 't1', 'a/1.flac', 'flac'), ('f2', 't2', 'a/2.flac', 'flac'),"
                " ('f3', 't3', 'a/3.flac', 'flac'), ('f5', 't5', 'a/5.flac', 'flac');");
  CHECK(rc == SQLITE_OK);
  return lib;
}

static void test_fetch_one(const char *scratch) {
  mc_library *lib = make_library(scratch, "test_artist_photo_one.d");
  CHECK(lib != NULL);
  if (!lib) return;
  char config[1024];
  snprintf(config, sizeof config, "%s/test_artist_photo_one.config", scratch);
  mc_remove_tree(config);

  CHECK(mc_artist_photo_path(lib, config, A_FOUND) == NULL);
  mc_artist_photo_info *info = NULL;
  CHECK(mc_artist_photo_get(lib, config, A_FOUND, &info) == MC_ERR_NOT_FOUND && !info);

  int changed = 0;
  CHECK(ap_fetch_one(lib, config, A_FOUND, MB_FOUND, NULL, &changed) == MC_OK && changed);
  /* The normal claim over the deprecated one, its title escaped for the URL. */
  CHECK(strstr(last_commons_url, "titles=File%3AA%20b%20%282010%29.png") != NULL);
  CHECK(strstr(last_commons_url, "iiurlwidth=960") != NULL);
  char *path = mc_artist_photo_path(lib, config, A_FOUND);
  CHECK(path != NULL);
  char want[1200];
  snprintf(want, sizeof want, "%s%c" MC_ARTIST_PHOTO_DIR "%c%s%c" A_FOUND ".jpg", config, MC_PATH_SEP, MC_PATH_SEP,
           mc_library_uid(lib), MC_PATH_SEP);
  CHECK(path && !strcmp(path, want));
  mc_free(path);
  CHECK(mc_artist_photo_get(lib, config, A_FOUND, &info) == MC_OK && info);
  if (info) {
    CHECK(info->path && !strcmp(info->path, want));
    CHECK_STR(info->author, "Jane & Joe");
    CHECK_STR(info->license, "CC BY-SA 4.0");
    CHECK_STR(info->source_url, "https://commons.wikimedia.org/wiki/File:X");
    char *credit = mc_artist_photo_credit(info);
    CHECK_STR(credit, "Photo: Jane & Joe, CC BY-SA 4.0");
    mc_free(credit);
    free(info->license);
    info->license = NULL;
    credit = mc_artist_photo_credit(info);
    CHECK_STR(credit, "Photo: Jane & Joe");
    mc_free(credit);
    mc_artist_photo_info_free(info);
  }
  char *credit = mc_artist_photo_credit(NULL);
  CHECK_STR(credit, "Photo: Wikimedia Commons");
  mc_free(credit);

  /* The image link MusicBrainz has, for an artist with no Wikidata item. */
  CHECK(ap_fetch_one(lib, config, A_IMAGE, MB_IMAGE, NULL, &changed) == MC_OK && changed);
  CHECK(strstr(last_commons_url, "titles=File%3ABand_live.png") != NULL);

  /* Nothing to find: a miss, saved, and no photo. */
  CHECK(ap_fetch_one(lib, config, A_NONE, MB_NONE, NULL, &changed) == MC_ERR_NOT_FOUND && !changed);
  CHECK(mc_artist_photo_path(lib, config, A_NONE) == NULL);
  CHECK(mc_artist_photo_get(lib, config, A_NONE, &info) == MC_ERR_NOT_FOUND);
  /* Not an id at all: a miss too, without asking. */
  int mb0, wm0, mb1, wm1;
  counts(&mb0, &wm0);
  CHECK(ap_fetch_one(lib, config, A_NOID, "not an id", NULL, &changed) == MC_ERR_NOT_FOUND);

  /* Offline: nothing changes, and the photo already there stays. */
  set_offline(1);
  CHECK(ap_fetch_one(lib, config, A_FOUND, MB_FOUND, NULL, &changed) == MC_ERR_NET && !changed);
  set_offline(0);
  path = mc_artist_photo_path(lib, config, A_FOUND);
  CHECK(path != NULL);
  mc_free(path);
  counts(&mb1, &wm1);
  CHECK(mb1 == mb0 + 1 && wm1 == wm0);

  /* The id changed and the new one has nothing: the photo goes. */
  CHECK(ap_fetch_one(lib, config, A_FOUND, MB_NONE, NULL, &changed) == MC_ERR_NOT_FOUND && changed);
  CHECK(mc_artist_photo_path(lib, config, A_FOUND) == NULL);

  CHECK(mc_artist_photo_path(lib, config, "../x") == NULL);
  CHECK(mc_artist_photo_get(lib, config, "../x", &info) == MC_ERR_INVALID_ARG);
  mc_library_close(lib);
}

/* --- The worker --- */

typedef struct told {
  mc_mutex lock;
  int count;
  char last[MC_UID_STRLEN];
} told;

static void on_changed(void *user, const char *uid) {
  told *t = user;
  mc_mutex_lock(&t->lock);
  t->count++;
  snprintf(t->last, sizeof t->last, "%s", uid);
  mc_mutex_unlock(&t->lock);
}

static int told_count(told *t) {
  mc_mutex_lock(&t->lock);
  int n = t->count;
  mc_mutex_unlock(&t->lock);
  return n;
}

static void test_worker(const char *scratch) {
  mc_library *lib = make_library(scratch, "test_artist_photo_worker.d");
  CHECK(lib != NULL);
  if (!lib) return;
  char config[1024];
  snprintf(config, sizeof config, "%s/test_artist_photo_worker.config", scratch);
  mc_remove_tree(config);
  ap_set_delays(50, 1500);
  told t = {0};
  mc_mutex_init(&t.lock);

  /* Each step waits for the worker to finish a pass (ap_wait_pass()), however slow it is on a
   * busy machine, its thread being a background one. */
  int mb0, wm0, mb, wm, pass;
  counts(&mb0, &wm0);
  mc_artist_photos *ap = NULL;
  CHECK(mc_artist_photos_new(lib, config, on_changed, &t, &ap) == MC_OK && ap);
  if (!ap) return;
  pass = ap_wait_pass(ap, 0, 30000);
  CHECK(pass == 1);
  /* Found, Image and None, who have something here and an id; not Away or No id. */
  counts(&mb, &wm);
  CHECK(mb - mb0 == 3);
  CHECK(told_count(&t) == 2);
  char *p = mc_artist_photo_path(lib, config, A_FOUND);
  CHECK(p != NULL);
  mc_free(p);
  p = mc_artist_photo_path(lib, config, A_IMAGE);
  CHECK(p != NULL);
  mc_free(p);
  CHECK(mc_artist_photo_path(lib, config, A_AWAY) == NULL);

  /* Kicked: the photos are there and the miss is remembered, so nothing is asked. */
  mc_artist_photos_kick(ap);
  pass = ap_wait_pass(ap, pass, 30000);
  int mb2, wm2;
  counts(&mb2, &wm2);
  CHECK(mb2 == mb && wm2 == wm);

  /* Misses forgotten: None is asked about again, and only None. */
  CHECK(mc_artist_photos_retry(ap, NULL) == MC_OK);
  pass = ap_wait_pass(ap, pass, 30000);
  counts(&mb, &wm);
  CHECK(mb == mb2 + 1);

  /* One artist again, photo and all. */
  CHECK(mc_artist_photos_retry(ap, A_FOUND) == MC_OK);
  pass = ap_wait_pass(ap, pass, 30000);
  int mb3, wm3;
  counts(&mb3, &wm3);
  CHECK(mb3 == mb + 1 && wm3 == wm + 3); /* Wikidata, Commons, the thumbnail */
  CHECK(told_count(&t) == 3);
  CHECK(mc_artist_photos_retry(ap, "nope/") == MC_ERR_INVALID_ARG);

  /* Offline: a new artist's lookup fails and is left for later, then made once it's back. */
  sqlite3 *db = mc_library_db(lib);
  CHECK(exec(db, "INSERT INTO files (uid, track_uid, path, format) VALUES ('f4', 't4', 'a/4.flac', 'flac')") == SQLITE_OK);
  set_offline(1);
  mc_artist_photos_kick(ap);
  pass = ap_wait_pass(ap, pass, 30000);
  CHECK(mc_artist_photo_path(lib, config, A_AWAY) == NULL);
  int mb4, wm4;
  counts(&mb4, &wm4);
  CHECK(mb4 == mb3 + 1); /* gave up at the first failure, rather than going on to the next */
  set_offline(0);
  /* No kick: the worker tries again by itself once the wait (1.5 s here) is over. */
  pass = ap_wait_pass(ap, pass, 30000);
  CHECK(told_count(&t) == 4);
  p = mc_artist_photo_path(lib, config, A_AWAY);
  CHECK(p != NULL);
  mc_free(p);

  /* No id any more: retrying drops what was saved. */
  CHECK(exec(db, "UPDATE artists SET mb_artistid = NULL WHERE uid = '" A_FOUND "'") == SQLITE_OK);
  CHECK(mc_artist_photos_retry(ap, A_FOUND) == MC_OK);
  pass = ap_wait_pass(ap, pass, 30000);
  CHECK(told_count(&t) == 5);
  CHECK(mc_artist_photo_path(lib, config, A_FOUND) == NULL);

  uint64_t t0 = mc_mono_ms();
  mc_artist_photos_free(ap);
  CHECK(mc_mono_ms() - t0 < 2000);
  mc_artist_photos_free(NULL);
  mc_mutex_destroy(&t.lock);
  mc_library_close(lib);
}

int main(int argc, char **argv) {
  const char *scratch = argc > 1 ? argv[1] : ".";
  if (mc_init() != MC_OK) return 1;
  mc_mutex_init(&lock);
  photo_png = make_png(300, 400, 120);
  mb_set_artist_links_fake(fake_links);
  ap_set_http_fake(fake_get);

  test_parse();
  test_square();
  test_fetch_one(scratch);
  test_worker(scratch);

  ap_set_http_fake(NULL);
  mb_set_artist_links_fake(NULL);
  free(photo_png.data);
  mc_shutdown();
  return TEST_RESULT();
}
