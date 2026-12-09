/* Poorly tagged files must never be imported as something they aren't. Each case is a folder
 * of files and what a fake MusicBrainz (mb_set_fake) offers for them, and every search
 * returns every candidate the case has, however little it fits, as a fuzzy search might.
 * "Never" cases offer only a wrong candidate that looks plausible, and nothing may be
 * imported automatically: every item waits in review. "Accept" cases are the controls, the
 * right release or recording with ordinary gaps in the data, which must still be imported
 * by themselves, so the rules that stop the first kind don't stop everything.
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

/* The cases leave trailing fields out (no disc, no item count) on purpose. */
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"

/* --- Cases --- */

typedef struct case_file {
  const char *name; /* file name, with any subfolder ("CD2/03.wav") */
  const char *artist, *album_artist, *album, *title;
  int track;
  int seconds;
  int disc; /* 0: none */
} case_file;

typedef struct case_track {
  const char *title, *artist; /* artist NULL: the release's */
  int seconds;                /* 0: unknown, as MusicBrainz often has */
  int disc;                   /* 0: the first */
} case_track;

typedef struct case_release {
  const char *title, *artist;
  int recording; /* a recording search result (one track), not a release */
  case_track tracks[8];
} case_release;

enum { NEVER, ACCEPT };

typedef struct test_case {
  const char *name;
  int expect;
  case_file files[12];
  case_release rels[3];
  int items; /* how many items the files make, or 0 not to check */
} test_case;

/* The [unknown] special-purpose artist, which MusicBrainz credits thousands of
 * recordings to: no artist at all. */
#define MB_UNKNOWN "[unknown]"

static const test_case k_cases[] = {
    /* An untagged file whose name is a recording's title, the recording with no length: the
     * title is all there is (the case that started this). */
    {"no artist, recording with no length",
     NEVER,
     {{"libations.wav", NULL, NULL, NULL, NULL, 0, 506}},
     {{"The Legend", "JaHipster", 1, {{"Libations", NULL, 0}}}}},

    /* Untagged, and the recording's length even agrees: a common title and a length within
     * the grace say nothing about who it's by. */
    {"no artist, common title, length agrees",
     NEVER,
     {{"01 Intro.wav", NULL, NULL, NULL, NULL, 0, 62}},
     {{"Some Album", "Some Band", 1, {{"Intro", NULL, 60}}}}},

    /* Placeholder tags, against MusicBrainz's own placeholder artist. */
    {"Unknown Artist single vs [unknown]",
     NEVER,
     {{"Track 01.wav", "Unknown Artist", NULL, NULL, "Track 01", 1, 200}},
     {{"Some Tape", MB_UNKNOWN, 1, {{"Track 01", NULL, 200}}}}},

    {"Unknown Album vs [unknown]'s Unknown Album",
     NEVER,
     {{"01.wav", "Unknown Artist", "Unknown Artist", "Unknown Album", "Track 1", 1, 180},
      {"02.wav", "Unknown Artist", "Unknown Artist", "Unknown Album", "Track 2", 2, 200},
      {"03.wav", "Unknown Artist", "Unknown Artist", "Unknown Album", "Track 3", 3, 220}},
     {{"Unknown Album", MB_UNKNOWN, 0, {{"Track 1", NULL, 180}, {"Track 2", NULL, 200}, {"Track 3", NULL, 220}}}}},

    /* Album and artist agree (another artist of the same name, a common title), but the
     * titles are placeholders and MusicBrainz has no lengths: nothing about the tracks. */
    {"placeholder titles, same-name artist",
     NEVER,
     {{"Track 01.wav", "Rob", "Rob", "Demo", NULL, 1, 180},
      {"Track 02.wav", "Rob", "Rob", "Demo", NULL, 2, 200},
      {"Track 03.wav", "Rob", "Rob", "Demo", NULL, 3, 220},
      {"Track 04.wav", "Rob", "Rob", "Demo", NULL, 4, 240}},
     {{"Demo", "Rob", 0, {{"Stay", NULL, 0}, {"Go", NULL, 0}, {"Wait", NULL, 0}, {"Run", NULL, 0}}}}},

    /* A tagging tool that put the album title in every title. */
    {"every title the album's",
     NEVER,
     {{"a.wav", "Rob", "Rob", "Lockdown", "Lockdown", 0, 300},
      {"b.wav", "Rob", "Rob", "Lockdown", "Lockdown", 0, 200},
      {"c.wav", "Rob", "Rob", "Lockdown", "Lockdown", 0, 400}},
     {{"Lockdown", "Rob", 0, {{"Morning", NULL, 0}, {"Noon", NULL, 0}, {"Night", NULL, 0}}}}},

    /* Self-titled by tags, and MusicBrainz has a self-titled album by an artist of that
     * name with other songs. */
    {"album tag is the artist, other songs",
     NEVER,
     {{"01.wav", "Rob", "Rob", "Rob", "Fingerwave", 1, 300},
      {"02.wav", "Rob", "Rob", "Rob", "Acre Lane", 2, 200},
      {"03.wav", "Rob", "Rob", "Rob", "Darkling", 3, 400}},
     {{"Rob", "Rob", 0, {{"Hello", NULL, 0}, {"Goodbye", NULL, 0}, {"Again", NULL, 0}}}}},

    /* A long file (a jam, a mix) named like a song by an artist of the same name, which
     * MusicBrainz has with no length. */
    {"13-minute file vs a song with no length",
     NEVER,
     {{"cyclonopedia.wav", "Rob", NULL, NULL, "Cyclonopedia", 0, 780}},
     {{"Cyclonopedia", "Rob", 1, {{"Cyclonopedia", NULL, 0}}}}},

    /* A compilation tagged with placeholder titles and no track artists. */
    {"compilation with placeholder titles",
     NEVER,
     {{"01.wav", NULL, "Various Artists", "Best of 2020", "Track 1", 1, 180},
      {"02.wav", NULL, "Various Artists", "Best of 2020", "Track 2", 2, 200},
      {"03.wav", NULL, "Various Artists", "Best of 2020", "Track 3", 3, 220}},
     {{"Best of 2020", "Various Artists", 0, {{"Shine", "A", 0}, {"Rain", "B", 0}, {"Fall", "C", 0}}}}},

    /* The right album, with an unrelated download saved beside it: it joins the album, which
     * is then partial. */
    {"album folder with a stray download",
     NEVER,
     {{"01.wav", "Rob", "Rob", "Lockdown", "Morning", 1, 300},
      {"02.wav", "Rob", "Rob", "Lockdown", "Noon", 2, 200},
      {"03.wav", "Rob", "Rob", "Lockdown", "Night", 3, 400},
      {"some other song.wav", NULL, NULL, NULL, NULL, 0, 250}},
     {{"Lockdown", "Rob", 0, {{"Morning", NULL, 300}, {"Noon", NULL, 200}, {"Night", NULL, 400}}}}},

    /* A short name that's the start of another artist's. */
    {"artist name inside another's",
     NEVER,
     {{"hush.wav", "Rob", NULL, NULL, "Hush", 0, 200}},
     {{"Hush", "Rob Zombie", 1, {{"Hush", NULL, 200}}}}},

    /* Files named only by number, with album tags and no titles. */
    {"number-only file names, no titles",
     NEVER,
     {{"01.wav", "Rob", "Rob", "Demo", NULL, 0, 180},
      {"02.wav", "Rob", "Rob", "Demo", NULL, 0, 200},
      {"03.wav", "Rob", "Rob", "Demo", NULL, 0, 220}},
     {{"Demo", "Rob", 0, {{"Stay", NULL, 0}, {"Go", NULL, 0}, {"Wait", NULL, 0}}}}},

    /* A placeholder album title with real songs: the album title says nothing, and the
     * songs aren't these. */
    {"Unknown Album, other songs",
     NEVER,
     {{"01.wav", "Rob", "Rob", "Unknown Album", "Fingerwave", 1, 300},
      {"02.wav", "Rob", "Rob", "Unknown Album", "Acre Lane", 2, 200}},
     {{"Unknown Album", "Rob", 0, {{"Hello", NULL, 0}, {"Goodbye", NULL, 0}}}}},

    /* An "album" used as a playlist: the user's own album tag on songs from all over. A
     * compilation of that name has two of them and two others: partial, so it waits. */
    {"album tag used as a playlist",
     NEVER,
     {{"01.wav", "Alpha", "Various Artists", "Summer Hits", "Sunny", 1, 200},
      {"02.wav", "Beta", "Various Artists", "Summer Hits", "Beach", 2, 210},
      {"03.wav", "Gamma", "Various Artists", "Summer Hits", "Waves", 3, 220},
      {"04.wav", "Delta", "Various Artists", "Summer Hits", "Sand", 4, 230}},
     {{"Summer Hits", "Various Artists", 0,
       {{"Sunny", "Alpha", 200}, {"Beach", "Beta", 210}, {"Other", "Zeta", 220}, {"Another", "Eta", 230}}}}},

    /* A CD rip with no metadata: numbered files called "unknown track". Nothing to say what
     * they are, whatever MusicBrainz has by that name. */
    {"CD rip with no metadata",
     NEVER,
     {{"01 unknown track.wav", NULL, NULL, NULL, NULL, 0, 200},
      {"02 unknown track.wav", NULL, NULL, NULL, NULL, 0, 210},
      {"03 unknown track.wav", NULL, NULL, NULL, NULL, 0, 220}},
     {{"Unknown", MB_UNKNOWN, 1, {{"Unknown Track", NULL, 200}}},
      {"Unknown Album", MB_UNKNOWN, 0,
       {{"Unknown Track", NULL, 200}, {"Unknown Track", NULL, 210}, {"Unknown Track", NULL, 220}}}}},

    /* --- Controls --- */

    {"control: a song called 1979",
     ACCEPT,
     {{"1979.wav", "The Smashing Pumpkins", NULL, NULL, "1979", 0, 266}},
     {{"1979", "The Smashing Pumpkins", 1, {{"1979", NULL, 265}}}}},

    /* Titles in another script than MusicBrainz has: lengths and numbers agree instead. */
    {"control: titles in another script, lengths and numbers agree",
     ACCEPT,
     {{"01.wav", "Niwapnel", "Niwapnel", "Abunai", "\xe5\xa4\x9c", 1, 300},
      {"02.wav", "Niwapnel", "Niwapnel", "Abunai", "\xe6\x9c\x9d", 2, 200},
      {"03.wav", "Niwapnel", "Niwapnel", "Abunai", "\xe6\x98\xbc", 3, 400}},
     {{"Abunai", "Niwapnel", 0, {{"Yoru", NULL, 301}, {"Asa", NULL, 199}, {"Hiru", NULL, 402}}}}},


    {"control: single, artist, title and length agree",
     ACCEPT,
     {{"hush.wav", "Rob", NULL, NULL, "Hush", 0, 200}},
     {{"Hush", "Rob", 1, {{"Hush", NULL, 203}}}}},

    {"control: untagged single, artist and title from the name",
     ACCEPT,
     {{"Rob - Hush.wav", NULL, NULL, NULL, NULL, 0, 200}},
     {{"Hush", "Rob", 1, {{"Hush", NULL, 198}}}}},

    {"control: tagged album, MusicBrainz has no lengths",
     ACCEPT,
     {{"01.wav", "Rob", "Rob", "Lockdown", "Morning", 1, 300},
      {"02.wav", "Rob", "Rob", "Lockdown", "Noon", 2, 200},
      {"03.wav", "Rob", "Rob", "Lockdown", "Night", 3, 400}},
     {{"Lockdown", "Rob", 0, {{"Morning", NULL, 0}, {"Noon", NULL, 0}, {"Night", NULL, 0}}}}},

    {"control: album a few seconds longer each (padding)",
     ACCEPT,
     {{"01.wav", "Rob", "Rob", "Lockdown", "Morning", 1, 304},
      {"02.wav", "Rob", "Rob", "Lockdown", "Noon", 2, 205},
      {"03.wav", "Rob", "Rob", "Lockdown", "Night", 3, 403}},
     {{"Lockdown", "Rob", 0, {{"Morning", NULL, 300}, {"Noon", NULL, 200}, {"Night", NULL, 400}}}}},

    {"control: album titles only in the names, one file untagged",
     ACCEPT,
     {{"01 1_morning.wav", "Rob", "Rob", "Lockdown", NULL, 0, 300},
      {"02 2_noon.wav", "Rob", "Rob", "Lockdown", NULL, 0, 200},
      {"03 night.wav", NULL, NULL, NULL, NULL, 0, 400}},
     {{"Lockdown", "Rob", 0, {{"Morning", NULL, 300}, {"Noon", NULL, 200}, {"Night", NULL, 400}}}}},

    /* A folder with an album and two singles of other artists, tagged but with no album:
     * they're not the album's. */
    {"control: album and singles in one folder",
     ACCEPT,
     {{"01.wav", "Rob", "Rob", "Lockdown", "Morning", 1, 300},
      {"02.wav", "Rob", "Rob", "Lockdown", "Noon", 2, 200},
      {"03.wav", "Rob", "Rob", "Lockdown", "Night", 3, 400},
      {"Someone - Hush.wav", "Someone", NULL, NULL, "Hush", 0, 250},
      {"Other - Glow.wav", "Other", NULL, NULL, "Glow", 0, 260}},
     {{"Lockdown", "Rob", 0, {{"Morning", NULL, 300}, {"Noon", NULL, 200}, {"Night", NULL, 400}}},
      {"Hush", "Someone", 1, {{"Hush", NULL, 251}}},
      {"Glow", "Other", 1, {{"Glow", NULL, 259}}}},
     3},

    /* Disc folders: one album of two discs, numbered per disc, one file untagged. */
    {"control: disc1 and disc2 folders",
     ACCEPT,
     {{"Disc1/01.wav", "Rob", "Rob", "Big Album", "One", 1, 200, 1},
      {"Disc1/02.wav", "Rob", "Rob", "Big Album", "Two", 2, 210, 1},
      {"Disc1/03.wav", "Rob", "Rob", "Big Album", "Three", 3, 220, 1},
      {"Disc2/01.wav", "Rob", "Rob", "Big Album", "Four", 1, 230, 2},
      {"Disc2/02.wav", "Rob", "Rob", "Big Album", "Five", 2, 240, 2},
      {"Disc2/03 six.wav", NULL, NULL, NULL, NULL, 0, 250, 0}},
     {{"Big Album", "Rob", 0,
       {{"One", NULL, 200, 1}, {"Two", NULL, 210, 1}, {"Three", NULL, 220, 1},
        {"Four", NULL, 230, 2}, {"Five", NULL, 240, 2}, {"Six", NULL, 250, 2}}}},
     1},

    /* The same with no disc tags: the folders are all that say which disc. */
    {"control: disc folders, no disc tags",
     ACCEPT,
     {{"CD1/01.wav", "Rob", "Rob", "Big Album", "One", 1, 200},
      {"CD1/02.wav", "Rob", "Rob", "Big Album", "Two", 2, 210},
      {"CD2/01.wav", "Rob", "Rob", "Big Album", "Four", 1, 230},
      {"CD2/02.wav", "Rob", "Rob", "Big Album", "Five", 2, 240}},
     {{"Big Album", "Rob", 0, {{"One", NULL, 200, 1}, {"Two", NULL, 210, 1}, {"Four", NULL, 230, 2}, {"Five", NULL, 240, 2}}}},
     1},

    {"control: compilation with titles and track artists",
     ACCEPT,
     {{"01.wav", "A", "Various Artists", "Best of 2020", "Shine", 1, 180},
      {"02.wav", "B", "Various Artists", "Best of 2020", "Rain", 2, 200},
      {"03.wav", "C", "Various Artists", "Best of 2020", "Fall", 3, 220}},
     {{"Best of 2020", "Various Artists", 0, {{"Shine", "A", 0}, {"Rain", "B", 0}, {"Fall", "C", 0}}}}},
};

#define CASE_COUNT ((int)(sizeof k_cases / sizeof k_cases[0]))

static int file_count(const test_case *c) {
  int n = 0;
  while (n < 12 && c->files[n].name) n++;
  return n;
}

static int rel_count(const test_case *c) {
  int n = 0;
  while (n < 3 && c->rels[n].title) n++;
  return n;
}

static int track_count(const case_release *r) {
  int n = 0;
  while (n < 8 && r->tracks[n].title) n++;
  return n;
}

/* --- Fake MusicBrainz, serving the case being run --- */

static const test_case *g_case;

static void rel_id(int r, char out[MC_UID_STRLEN]) {
  snprintf(out, MC_UID_STRLEN, "b%07u-2222-3333-4444-555555555555", (unsigned)(r + 1) % 10000000u);
}

static void artist_id(const char *name, char out[MC_UID_STRLEN]) {
  unsigned h = 5381;
  for (const char *p = name; *p; p++) h = h * 33 + (unsigned char)*p;
  snprintf(out, MC_UID_STRLEN, "a%07u-2222-3333-4444-555555555555", h % 10000000u);
}

static void build(int r, mb_release *out) {
  const case_release *cr = &g_case->rels[r];
  char id[MC_UID_STRLEN], aid[MC_UID_STRLEN];
  rel_id(r, id);
  artist_id(cr->artist, aid);
  memset(out, 0, sizeof *out);
  out->id = mc_strdup(id);
  out->title = mc_strdup(cr->title);
  out->artist = mc_strdup(cr->artist);
  out->artist_id = mc_strdup(aid);
  out->primary_artist = mc_strdup(cr->artist);
  out->primary_artist_id = mc_strdup(aid);
  char rg[] = "e0000000-2222-3333-4444-555555555555";
  rg[7] = (char)('1' + r);
  out->releasegroup_id = mc_strdup(rg);
  out->release_type = mc_strdup(cr->recording ? "Single" : "Album");
  out->year = out->original_year = 2020;
  out->is_single = cr->recording;
  int n = track_count(cr);
  out->disc_total = 1;
  for (int i = 0; i < n; i++)
    if (cr->tracks[i].disc > out->disc_total) out->disc_total = cr->tracks[i].disc;
  out->tracks = calloc((size_t)n, sizeof *out->tracks);
  if (!out->tracks) return;
  out->track_count = n;
  for (int i = 0; i < n; i++) {
    mb_track *t = &out->tracks[i];
    const char *artist = cr->tracks[i].artist ? cr->tracks[i].artist : cr->artist;
    char tid[] = "c0000000-2222-3333-4444-555555555555", rid[] = "d0000000-2222-3333-4444-555555555555", taid[MC_UID_STRLEN];
    tid[6] = rid[6] = (char)('1' + r);
    tid[7] = rid[7] = (char)('1' + i);
    artist_id(artist, taid);
    t->id = mc_strdup(tid);
    t->recording_id = mc_strdup(rid);
    t->title = mc_strdup(cr->tracks[i].title);
    t->artist = mc_strdup(artist);
    t->artist_id = mc_strdup(taid);
    t->disc = cr->tracks[i].disc ? cr->tracks[i].disc : 1;
    int number = 1;
    for (int j = 0; j < i; j++) number += (cr->tracks[j].disc ? cr->tracks[j].disc : 1) == t->disc;
    t->number = number;
    t->length_ms = cr->tracks[i].seconds * 1000;
  }
}

static mc_status releases(char (*ids)[MC_UID_STRLEN], int max, int *n) {
  *n = 0;
  for (int r = 0; r < rel_count(g_case) && *n < max; r++)
    if (!g_case->rels[r].recording) rel_id(r, ids[(*n)++]);
  return MC_OK;
}

static mc_status fake_search_releases(const char *artist, const char *album, int track_count,
                                      char (*ids)[MC_UID_STRLEN], int max, int *n) {
  (void)artist;
  (void)album;
  (void)track_count;
  return releases(ids, max, n);
}

static mc_status fake_search_releases_by(const mb_release_query *q, int track_count,
                                         char (*ids)[MC_UID_STRLEN], int max, int *n) {
  (void)q;
  (void)track_count;
  return releases(ids, max, n);
}

static mc_status fake_lookup(const char *id, mb_release *out) {
  memset(out, 0, sizeof *out);
  for (int r = 0; r < rel_count(g_case); r++) {
    char want[MC_UID_STRLEN];
    rel_id(r, want);
    if (strcmp(id, want) == 0) {
      build(r, out);
      return out->tracks ? MC_OK : MC_ERR_NOMEM;
    }
  }
  return MC_ERR_NOT_FOUND;
}

static mc_status fake_search_recordings(const char *artist, const char *title, mb_release *out, int max,
                                        int *n) {
  (void)artist;
  (void)title;
  *n = 0;
  for (int r = 0; r < rel_count(g_case) && *n < max; r++)
    if (g_case->rels[r].recording) build(r, &out[(*n)++]);
  return MC_OK;
}

static const mb_fake k_fake = {fake_search_releases, fake_lookup, fake_search_recordings, NULL,
                               fake_search_releases_by};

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

/* Silent 1 kHz 8-bit mono WAV of the file's length (a kilobyte a second), with its tags. */
static int write_file(const char *dir, const case_file *cf) {
  char path[1400];
  snprintf(path, sizeof path, "%s/%s", dir, cf->name);
  char *sep = strrchr(path, '/');
  if (sep && sep > path + strlen(dir)) { /* a subfolder */
    *sep = '\0';
    int made = mc_mkdirs(path) == MC_OK;
    *sep = '/';
    if (!made) return 0;
  }
  uint32_t len = (uint32_t)cf->seconds * 1000;
  unsigned char hdr[44] = "RIFF....WAVEfmt ";
  put_u32(hdr + 4, 36 + len);
  put_u32(hdr + 16, 16);
  hdr[20] = 1; /* PCM */
  hdr[22] = 1; /* mono */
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
  if (!cf->artist && !cf->album_artist && !cf->album && !cf->title && !cf->track && !cf->disc) return 1;
  mc_tags tags = {0};
  tags.artist = (char *)cf->artist;
  tags.album_artist = (char *)cf->album_artist;
  tags.album = (char *)cf->album;
  tags.title = (char *)cf->title;
  tags.track = cf->track;
  tags.disc = cf->disc;
  return mc_tags_write(path, &tags) == MC_OK;
}

/* --- Sessions --- */

static mc_import_state item_state(mc_import *imp, int idx) {
  mc_import_item *it;
  if (mc_import_item_get(imp, idx, &it) != MC_OK) return MC_IMPORT_FAILED;
  mc_import_state s = it->state;
  mc_import_item_free(it);
  return s;
}

/* Waits until every item has left PENDING, MATCHING and WRITING, or timeout_ms passes. */
static int wait_settled(mc_import *imp, uint32_t timeout_ms) {
  uint64_t deadline = mc_mono_ms() + timeout_ms;
  while (mc_mono_ms() < deadline) {
    int n = mc_import_item_count(imp), settled = 0;
    for (int i = 0; i < n; i++) {
      mc_import_state s = item_state(imp, i);
      settled += s != MC_IMPORT_PENDING && s != MC_IMPORT_MATCHING && s != MC_IMPORT_WRITING;
    }
    if (n > 0 && settled == n) return 1;
    mc_sleep_ms(20);
  }
  return 0;
}

static int run_case(const char *root, int index) {
  const test_case *c = &k_cases[index];
  g_case = c;
  char dir[1100], src[1200], lib_dir[1200];
  snprintf(dir, sizeof dir, "%s/case%02d", root, index);
  snprintf(src, sizeof src, "%s/src/Folder", dir);
  snprintf(lib_dir, sizeof lib_dir, "%s/lib", dir);
  if (mc_mkdirs(src) != MC_OK || mc_mkdirs(lib_dir) != MC_OK) return 0;
  for (int i = 0; i < file_count(c); i++)
    if (!write_file(src, &c->files[i])) {
      fprintf(stderr, "case \"%s\": couldn't write %s\n", c->name, c->files[i].name);
      return 0;
    }

  mc_library *lib = NULL;
  mc_import *imp = NULL;
  const char *paths[] = {src};
  mc_import_options opts = {.threshold = 0, .fetch_art = 0};
  int ok = 0;
  if (mc_library_open(lib_dir, &lib) == MC_OK &&
      mc_import_start(lib, paths, 1, &opts, NULL, NULL, &imp) == MC_OK && wait_settled(imp, 20000)) {
    int n = mc_import_item_count(imp), done = 0, review = 0;
    for (int i = 0; i < n; i++) {
      mc_import_state s = item_state(imp, i);
      done += s == MC_IMPORT_DONE;
      review += s == MC_IMPORT_REVIEW;
    }
    ok = (c->expect == NEVER ? done == 0 && review == n : done == n) && (!c->items || n == c->items);
    if (!ok)
      fprintf(stderr, "FAILED case \"%s\": %d item(s), %d imported, %d in review (wanted %s%s)\n", c->name, n,
              done, review, c->expect == NEVER ? "all in review" : "all imported",
              c->items && n != c->items ? ", and a different number of items" : "");
  } else {
    fprintf(stderr, "FAILED case \"%s\": the import didn't start or settle\n", c->name);
  }
  mc_import_free(imp);
  mc_library_close(lib);
  return ok;
}

int main(int argc, char **argv) {
  CHECK(mc_init() == MC_OK);
  mb_set_fake(&k_fake);
  char root[1024];
  snprintf(root, sizeof root, "%s/test_import_never_accept.d", argc > 1 ? argv[1] : ".");
  remove_tree(root);
  const char *only = getenv("NEVER_ACCEPT_CASE"); /* a case's index, to run it alone */
  for (int i = 0; i < CASE_COUNT; i++) {
    if (only && *only && atoi(only) != i) continue;
    CHECK(run_case(root, i));
  }
  mb_set_fake(NULL);
  if (!test_failures) remove_tree(root);
  mc_shutdown();
  return TEST_RESULT();
}
