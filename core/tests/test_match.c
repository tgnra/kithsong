/* Scoring used by the importer: string distance, assignment, release and recording scores. */
#include <math.h>
#include <string.h>

#include "kithcore/kithcore.h"
#include "tagger/match.h"
#include "tagger/musicbrainz.h"
#include "test.h"

#define NEAR(a, b) (fabs((a) - (b)) < 1e-9)

static void test_strings(void) {
  CHECK(NEAR(mc_string_distance("Abbey Road", "Abbey Road"), 0));
  CHECK(NEAR(mc_string_distance("AC/DC", "acdc"), 0));
  CHECK(NEAR(mc_string_distance("Bj\xC3\xB6rk", "Bjork"), 0));       /* Björk */
  CHECK(NEAR(mc_string_distance("The Beatles", "Beatles"), 0));
  CHECK(NEAR(mc_string_distance("Simon & Garfunkel", "Simon and Garfunkel"), 0));
  CHECK(NEAR(mc_string_distance("Don\xE2\x80\x99t Stop", "Don't Stop"), 0)); /* curly quote */

  double remaster = mc_string_distance("Help! (Remastered 2009)", "Help!");
  CHECK(remaster > 0 && remaster <= 0.1 + 1e-9);
  CHECK(mc_string_distance("Song - 2011 Remaster", "Song") <= 0.1 + 1e-9);

  CHECK(mc_string_distance("Abbey Road", "Let It Be") > 0.5);
  CHECK(mc_string_distance("Paranoid Android", "Paranoid Androd") < 0.1);

  CHECK(mc_string_distance(NULL, "x") < 0);
  CHECK(mc_string_distance("", "x") < 0);
  /* Only punctuation: compared exactly. */
  CHECK(NEAR(mc_string_distance("...", "..."), 0));
  CHECK(NEAR(mc_string_distance("...", "!!!"), 1));
  /* Non-Latin scripts are compared as code points. */
  CHECK(NEAR(mc_string_distance("\xE6\x9D\xB1\xE4\xBA\xAC", "\xE6\x9D\xB1\xE4\xBA\xAC"), 0));
}

/* Decorative dashes and tildes, subtitles and added translations in album titles. */
static void test_title_decorations(void) {
  /* SHARPNELSOUND COLLECTION -壱- */
  CHECK(NEAR(mc_string_distance("SHARPNELSOUND COLLECTION -\xE5\xA3\xB1-", "SHARPNELSOUND COLLECTION \xE5\xA3\xB1"), 0));
  CHECK(NEAR(mc_string_distance("YONDERDOME Decade -10 Years of DJ SHARPNEL-",
                                "YONDERDOME Decade ~10 Years of DJ SHARPNEL~"), 0));
  CHECK(NEAR(mc_string_distance("HARDDRIVE 150BPM \xEF\xBD\x9ELIFE IS GAME VOLUME.2.0", /* ～ */
                                "HARDDRIVE 150BPM \xE3\x80\x9CLIFE IS GAME VOLUME.2.0"), 0)); /* 〜 */
  CHECK(NEAR(mc_string_distance("SEX -Sound of EXtreme-", "S.E.X. Sound of EXtreme"), 0));
  /* Hyphens inside words are still only punctuation. */
  CHECK(NEAR(mc_string_distance("X-RATED", "X RATED"), 0));
  CHECK(NEAR(mc_string_distance("Kill'em All", "Killem All"), 0));
  CHECK(mc_string_distance("AIRWAVE-08", "AIRWAVE-09") > 0);

  /* A subtitle set off by a tilde or wrapped in dashes is a suffix, like "(Remastered)". */
  double sub = mc_string_distance("S.E.X. -Sound of EXtreme-", "S.E.X.");
  CHECK(sub > 0 && sub <= 0.1 + 1e-9);
  sub = mc_string_distance("BOSS ON PARADE ~XXX meets GABBA~", "BOSS ON PARADE");
  CHECK(sub > 0 && sub <= 0.1 + 1e-9);
  sub = mc_string_distance("HARDDRIVE 150BPM \xEF\xBD\x9ELIFE IS GAME", "HARDDRIVE 150BPM");
  CHECK(sub > 0 && sub <= 0.1 + 1e-9);
  /* Not a hyphen inside a word, nor one that only opens. */
  CHECK(mc_string_distance("X-RATED", "X") > 0.5);
  CHECK(mc_string_distance("TRACK -X", "TRACK") > 0.1 + 1e-9);

  /* アニメガバイト ANIME GABBA IT!: the title plus a translation in another script. */
  const char *anime = "\xE3\x82\xA2\xE3\x83\x8B\xE3\x83\xA1\xE3\x82\xAC\xE3\x83\x90\xE3\x82\xA4\xE3\x83\x88";
  char with[128];
  snprintf(with, sizeof with, "%s ANIME GABBA IT!", anime);
  double tr = mc_string_distance(with, anime);
  CHECK(tr > 0 && tr <= 0.1 + 1e-9);
  CHECK(NEAR(mc_string_distance(anime, with), tr));
  snprintf(with, sizeof with, "Anime Gabba %s", anime); /* and the other way round */
  tr = mc_string_distance(with, "Anime Gabba");
  CHECK(tr > 0 && tr <= 0.1 + 1e-9);
  /* Two titles that share only the first word aren't the same plus a translation. */
  snprintf(with, sizeof with, "%s ANIME", anime);
  char other[128];
  snprintf(other, sizeof other, "%s GABBA", anime);
  CHECK(mc_string_distance(with, other) > 0.2);
  /* Releases that really differ: more words in the same script, or a number. */
  CHECK(mc_string_distance("SPEEDCORE DANDY", "SPEEDCORE DANDY XXX") > 0.15);
  CHECK(mc_string_distance("SPF INFINI", "SPF INFINI 2") >= 0.1 - 1e-9);
  snprintf(with, sizeof with, "%s 2", anime);
  CHECK(mc_string_distance(with, anime) > 0.1 + 1e-9);
}

/* DJ-mix markers on track titles, and digit 0 for letter O. */
static void test_title_mix_markers(void) {
  CHECK(NEAR(mc_string_distance("Intro (Mixed)", "Intro"), 0));
  CHECK(NEAR(mc_string_distance("Nucl3ar Pow3r (Mixed)", "Nucl3ar Pow3r"), 0));
  CHECK(NEAR(mc_string_distance("Lalala (Want Somebody) (Paul Copping Remix - Mixed)",
                                "Lalala (Want Somebody) (Paul Copping remix)"), 0));
  CHECK(NEAR(mc_string_distance("Out of Time - Mixed", "Out of Time"), 0));
  CHECK(NEAR(mc_string_distance("Euphoria [Mixed Version]", "Euphoria"), 0));
  CHECK(NEAR(mc_string_distance("Tirrenia (Original Mix)", "Tirrenia"), 0));
  CHECK(NEAR(mc_string_distance("Coral Daze (Mixed) [Mixed]", "Coral Daze"), 0));
  /* A remix is still a suffix that costs something, and a title that is only "Mixed" stays. */
  double remix = mc_string_distance("Song (Extended Mix)", "Song");
  CHECK(remix > 0 && remix <= 0.1 + 1e-9);
  CHECK(mc_string_distance("Mixed", "Mixer") > 0);
  CHECK(mc_string_distance("Song (Mixed Feelings)", "Song") > 0);

  CHECK(NEAR(mc_string_distance("H20 (Mixed)", "H2O"), 0));
  CHECK(mc_string_distance("H20", "H2") > 0);
}

/* A subtitle after a colon, a title quoted in the other, and words in another order. */
static void test_title_subtitles(void) {
  double sub = mc_string_distance("DupleX EP: 204 vs SHARPNEL", "DupleX EP");
  CHECK(sub > 0 && sub <= 0.1 + 1e-9);
  CHECK(NEAR(mc_string_distance("DupleX EP", "DupleX EP: 204 vs SHARPNEL"), sub));
  /* 別名：おにぎりトラックス, with a fullwidth colon */
  sub = mc_string_distance("\xE5\x88\xA5\xE5\x90\x8D\xEF\xBC\x9A\xE3\x81\x8A\xE3\x81\xAB\xE3\x81\x8E\xE3\x82\x8A",
                           "\xE5\x88\xA5\xE5\x90\x8D");
  CHECK(sub > 0 && sub <= 0.1 + 1e-9);
  CHECK(mc_string_distance("Title: Subtitle: More", "Title: Subtitle") <= 0.1 + 1e-9);
  /* A colon inside a word ("Re:Mix", "12:00") isn't one. */
  CHECK(mc_string_distance("Re:Mix", "Re") > 0.5);
  /* Only one side's: movements of one work stay apart. */
  CHECK(mc_string_distance("Op. 5: I. Allegro", "Op. 5: II. Adagio") > 0.3);
  /* Numbering after the colon is another release, compared in full. */
  CHECK(mc_string_distance("Title: Part 2", "Title") > 0.25);
  CHECK(mc_string_distance("Title: Vol. 2", "Title") > 0.25);
  CHECK(mc_string_distance("Title: Volume II", "Title") > 0.25);
  CHECK(mc_string_distance("Title: Disc Two", "Title") > 0.25);
  CHECK(mc_string_distance("Title: Vol. 2 (Remastered)", "Title") > 0.25);
  CHECK(mc_string_distance("SPF INFINI: 2", "SPF INFINI") >= 0.1 - 1e-9);
  CHECK(mc_string_distance("Title: Part 1", "Title: Part 2") > 0);

  /* 未収録作品集 「別名：おにぎりトラックス」1998-2001 vs 別名おにぎりトラックス */
  const char *onigiri = "\xE5\x88\xA5\xE5\x90\x8D\xE3\x81\x8A\xE3\x81\xAB\xE3\x81\x8E\xE3\x82\x8A"
                        "\xE3\x83\x88\xE3\x83\xA9\xE3\x83\x83\xE3\x82\xAF\xE3\x82\xB9";
  const char *collected = "\xE6\x9C\xAA\xE5\x8F\x8E\xE9\x8C\xB2\xE4\xBD\x9C\xE5\x93\x81\xE9\x9B\x86 "
                          "\xE3\x80\x8C\xE5\x88\xA5\xE5\x90\x8D\xEF\xBC\x9A\xE3\x81\x8A\xE3\x81\xAB"
                          "\xE3\x81\x8E\xE3\x82\x8A\xE3\x83\x88\xE3\x83\xA9\xE3\x83\x83\xE3\x82\xAF"
                          "\xE3\x82\xB9\xE3\x80\x8D" "1998-2001";
  double q = mc_album_distance(collected, onigiri);
  CHECK(q > 0 && q <= 0.1 + 1e-9);
  CHECK(NEAR(mc_album_distance(onigiri, collected), q));
  CHECK(mc_string_distance(collected, onigiri) > 0.3); /* album titles only */
  q = mc_album_distance("Best of \xE2\x80\x9CThe Wall\xE2\x80\x9D", "The Wall"); /* “” */
  CHECK(q > 0 && q <= 0.1 + 1e-9);
  q = mc_album_distance("Songs from \"Rocky\" (OST)", "Rocky");
  CHECK(q > 0 && q <= 0.1 + 1e-9);
  /* The whole of the other title must be what's quoted. */
  CHECK(mc_album_distance("Songs from \xE3\x80\x8E" "Foo\xE3\x80\x8F", "Foo Bar") > 0.2);
  CHECK(mc_album_distance("Songs from \xE3\x80\x8E" "Foo Bar\xE3\x80\x8F", "Foo") > 0.2);
  CHECK(mc_album_distance("Songs from \"Foo", "Foo") > 0.2); /* not closed */

  double order = mc_album_distance("SHOCKWAVE GREATEST HITS 1994-2002 MEGAMIX!!!",
                                   "SHOCKWAVE GREATEST HITS MEGAMIX 1994-2002");
  CHECK(order > 0 && order <= 0.05 + 1e-9);
  CHECK(mc_string_distance("SHOCKWAVE GREATEST HITS 1994-2002 MEGAMIX!!!",
                           "SHOCKWAVE GREATEST HITS MEGAMIX 1994-2002") > 0.1); /* album titles only */
  CHECK(NEAR(mc_album_distance("Abbey Road", "Abbey Road"), 0));
  /* Most words in common isn't the same words. */
  CHECK(mc_album_distance("SPEEDCORE DANDY", "SPEEDCORE DANDY XXX") > 0.15);
  CHECK(mc_album_distance("SPF INFINI", "SPF INFINI 2") >= 0.1 - 1e-9);
  CHECK(mc_album_distance("Hits Greatest", "Greatest Hits Hits") > 0.1);
  /* Numbers in another order are another release. */
  CHECK(mc_album_distance("Part 1 Chapter 2", "Part 2 Chapter 1") > 0.1);
  /* One word is no order. */
  CHECK(mc_album_distance("Abc", "Cba") > 0.5);
}

static void test_assign(void) {
  /* Optimum is 0->1, 1->0, 2->2 (cost 1 + 2 + 2 = 5). */
  const double square[] = {4, 1, 3,
                           2, 0, 5,
                           3, 2, 2};
  int out[3];
  CHECK(mc_assign(square, 3, 3, out) == MC_OK);
  CHECK(out[0] == 1 && out[1] == 0 && out[2] == 2);

  /* Fewer rows than columns: every row assigned, to distinct columns. */
  const double wide[] = {9, 1, 9,
                         1, 9, 9};
  CHECK(mc_assign(wide, 2, 3, out) == MC_OK);
  CHECK(out[0] == 1 && out[1] == 0);

  /* More rows than columns: the costliest row is left out. */
  const double tall[] = {1, 9,
                         9, 1,
                         5, 5};
  CHECK(mc_assign(tall, 3, 2, out) == MC_OK);
  CHECK(out[0] == 0 && out[1] == 1 && out[2] == -1);

  CHECK(mc_assign(NULL, 0, 0, out) == MC_OK);
}

static mb_track track(int number, const char *title, int length_ms) {
  mb_track t = {0};
  t.number = number;
  t.disc = 1;
  t.title = (char *)title;
  t.artist = "Low";
  t.length_ms = length_ms;
  return t;
}

static mc_tags file(int number, const char *title, int length_ms) {
  mc_tags f = {0};
  f.track = number;
  f.title = (char *)title;
  f.artist = "Low";
  f.album = "Things We Lost in the Fire";
  f.duration_ms = length_ms;
  f.year = 2001;
  return f;
}

static void test_release(void) {
  mb_track tracks[] = {track(1, "Sunflower", 274000), track(2, "Whore", 214000),
                       track(3, "Dinosaur Act", 381000)};
  mb_release rel = {0};
  rel.title = "Things We Lost in the Fire";
  rel.artist = "Low";
  rel.year = 2001;
  rel.tracks = tracks;
  rel.track_count = 3;

  /* Shuffled, slightly different lengths and an unnumbered file: still a clean match. */
  mc_tags files[] = {file(3, "Dinosaur Act", 383000), file(1, "Sunflower", 274500),
                     file(0, "Whore", 213000)};
  int map[3];
  mc_release_score s;
  CHECK(mc_score_release(&rel, files, 3, "Things We Lost in the Fire", "Low", map, &s) == MC_OK);
  CHECK(map[0] == 2 && map[1] == 0 && map[2] == 1);
  CHECK(s.missing == 0 && s.extra == 0);
  CHECK(s.distance < 0.02);

  /* One track missing: matched, but flagged (the importer never auto-accepts these). */
  CHECK(mc_score_release(&rel, files, 2, "Things We Lost in the Fire", "Low", map, &s) == MC_OK);
  CHECK(s.missing == 1 && s.extra == 0);
  CHECK(s.distance > 0.08);

  /* An unrelated file is left unmatched rather than forced onto a track. */
  mc_tags stray[] = {file(1, "Sunflower", 274000), file(2, "Whore", 214000),
                     file(3, "Dinosaur Act", 381000), file(4, "Completely Different Song", 95000)};
  stray[3].artist = "Someone Else";
  int map4[4];
  CHECK(mc_score_release(&rel, stray, 4, "Things We Lost in the Fire", "Low", map4, &s) == MC_OK);
  CHECK(map4[3] == -1);
  CHECK(s.extra == 1 && s.missing == 0);

  /* The same map scores the same; a pair the user makes counts however far apart. */
  mc_release_score again;
  CHECK(mc_score_release_map(&rel, stray, 4, "Things We Lost in the Fire", "Low", map4, &again) == MC_OK);
  CHECK(again.distance == s.distance && again.extra == 1 && again.missing == 0);
  rel.track_count = 4;
  mb_track four[4] = {tracks[0], tracks[1], tracks[2], track(4, "Bonus", 200000)};
  rel.tracks = four;
  CHECK(mc_score_release(&rel, stray, 4, "Things We Lost in the Fire", "Low", map4, &s) == MC_OK);
  CHECK(map4[3] == -1 && s.missing == 1 && s.extra == 1);
  map4[3] = 3;
  CHECK(mc_score_release_map(&rel, stray, 4, "Things We Lost in the Fire", "Low", map4, &again) == MC_OK);
  CHECK(again.missing == 0 && again.extra == 0 && again.distance < s.distance);
  rel.tracks = tracks;
  rel.track_count = 3;

  /* A different album title alone is enough to fall below the default 0.9 threshold. */
  mc_release_score right, wrong;
  mc_score_release(&rel, files, 3, "Things We Lost in the Fire", "Low", map, &right);
  rel.title = "Secret Name";
  mc_score_release(&rel, files, 3, "Things We Lost in the Fire", "Low", map, &wrong);
  CHECK(wrong.distance > 0.1);
  CHECK(right.distance < 0.02);

  /* A compilation credited to "V.A." counts as Various Artists. */
  rel.title = "Things We Lost in the Fire";
  rel.artist = "V.A.";
  CHECK(mc_score_release(&rel, files, 3, "Things We Lost in the Fire", "Various Artists", map, &s) == MC_OK);
  CHECK(s.distance < 0.02);
}

/* A release lookup's shape, cut down: a CD-R with the audio and a DVD-R Video whose tracks
 * are videos, though only one of the recordings says so (as on "SPF INFINI" by TDJ). */
#define TRACK(n, title, ms, video)                                                             \
  "{\"id\":\"3" #n "111111-2222-3333-4444-555555555555\",\"position\":" #n ",\"title\":\"" title \
  "\",\"length\":" #ms ",\"recording\":{\"id\":\"4" #n "111111-2222-3333-4444-555555555555\","  \
  "\"video\":" video "}}"
static const char k_cd_dvd_json[] =
  "{\"id\":\"85248da0-ab70-4310-8b51-878dbc11aaf4\",\"title\":\"SPF INFINI\",\"date\":\"2021\","
  "\"artist-credit\":[{\"name\":\"TDJ\",\"artist\":{\"id\":\"11111111-2222-3333-4444-555555555555\","
  "\"name\":\"TDJ\",\"sort-name\":\"TDJ\"}}],"
  "\"media\":["
  "{\"position\":1,\"format\":\"CD-R\",\"tracks\":["
  TRACK(1, "Intro", 85000, "false") "," TRACK(2, "Nucl3ar Pow3r", 139000, "false") ","
  TRACK(3, "H20", 264000, "false") "]},"
  "{\"position\":2,\"format\":\"DVD-R Video\",\"tracks\":["
  TRACK(1, "Intro", 85000, "false") "," TRACK(2, "H20", 264000, "true") "]}]}";

/* Plain "DVD"s: video when a recording on it is flagged as one, else audio. */
static const char k_dvd_json[] =
  "{\"id\":\"95248da0-ab70-4310-8b51-878dbc11aaf4\",\"title\":\"Live\","
  "\"media\":["
  "{\"position\":1,\"format\":\"DVD\",\"tracks\":["
  TRACK(1, "One", 200000, "false") "," TRACK(2, "Two", 200000, "true") "]},"
  "{\"position\":2,\"format\":\"DVD\",\"tracks\":[" TRACK(1, "Three", 200000, "false") "]}]}";

static void test_video_discs(void) {
  mb_release rel;
  CHECK(mb_release_parse(k_cd_dvd_json, sizeof k_cd_dvd_json - 1, &rel) == MC_OK);
  CHECK_STR(rel.format, "CD-R + DVD-R Video");
  /* Kept as MusicBrainz has them: two discs, five tracks, the DVD's numbered on it. */
  CHECK(rel.disc_total == 2 && rel.track_count == 5);
  if (rel.track_count == 5) {
    for (int j = 0; j < 3; j++) CHECK(!rel.tracks[j].video && !mc_track_left_out(&rel, j));
    for (int j = 3; j < 5; j++) CHECK(rel.tracks[j].video && mc_track_left_out(&rel, j));
    CHECK(rel.tracks[3].disc == 2 && rel.tracks[3].number == 1);
  }

  /* The CD's files match it fully: the DVD's tracks aren't missing, nor paired with a file,
   * though their titles and lengths are the CD's. */
  mc_tags files[] = {file(1, "Intro", 85000), file(2, "Nucl3ar Pow3r", 139000),
                     file(3, "H20", 264000)};
  for (int i = 0; i < 3; i++) files[i].artist = "TDJ", files[i].album = "SPF INFINI", files[i].year = 2021;
  int map[3];
  mc_release_score s;
  CHECK(mc_score_release(&rel, files, 3, "SPF INFINI", "TDJ", map, &s) == MC_OK);
  CHECK(map[0] == 0 && map[1] == 1 && map[2] == 2);
  CHECK(s.missing == 0 && s.extra == 0);
  CHECK(s.distance < 0.02);

  /* A CD track without its file is still missing. */
  CHECK(mc_score_release(&rel, files, 2, "SPF INFINI", "TDJ", map, &s) == MC_OK);
  CHECK(s.missing == 1 && s.extra == 0);

  /* A file the user pairs with a video is paired, and the CD track it isn't stays missing. */
  int user[3] = {0, 1, 4};
  CHECK(mc_score_release_map(&rel, files, 3, "SPF INFINI", "TDJ", user, &s) == MC_OK);
  CHECK(s.missing == 1 && s.extra == 0);

  /* All video (the sound of a concert DVD): scored against it as usual. */
  for (int j = 0; j < 3; j++) rel.tracks[j].video = 1;
  CHECK(!mc_track_left_out(&rel, 0) && !mc_track_left_out(&rel, 4));
  CHECK(mc_score_release(&rel, files, 3, "SPF INFINI", "TDJ", map, &s) == MC_OK);
  CHECK(s.missing == 2 && s.extra == 0);
  mb_release_clear(&rel);

  CHECK(mb_release_parse(k_dvd_json, sizeof k_dvd_json - 1, &rel) == MC_OK);
  CHECK(rel.track_count == 3);
  if (rel.track_count == 3) CHECK(rel.tracks[0].video && rel.tracks[1].video && !rel.tracks[2].video);
  mb_release_clear(&rel);
}

/* "SHARPNELSOUND COLLECTION 壱": credited to Various Artists, tagged with the label. */
static void test_various(void) {
  mb_track tracks[] = {track(1, "BLUE NOAH", 335000), track(2, "Kill'em All", 209000),
                       track(3, "PANTS", 358000)};
  tracks[0].artist = "Neon Genesis Gabbangelion";
  tracks[1].artist = tracks[2].artist = "DJ SHARPNEL";
  mb_credit_part va = {"Various Artists", "89ad4ac3-39f7-470e-963a-56509c546377", "Various Artists",
                       NULL, NULL};
  mb_release rel = {0};
  rel.title = "SHARPNELSOUND COLLECTION \xE5\xA3\xB1";
  rel.artist = "Various Artists";
  rel.credit = (mb_credit){&va, 1};
  rel.year = 2004;
  rel.tracks = tracks;
  rel.track_count = 3;

  const char *album = "SHARPNELSOUND COLLECTION -\xE5\xA3\xB1-";
  mc_tags files[] = {file(1, "BLUE NOAH", 335000), file(2, "Kill'em All", 209000),
                     file(3, "PANTS", 358000)};
  for (int i = 0; i < 3; i++) files[i].artist = tracks[i].artist, files[i].album = (char *)album, files[i].year = 2004;
  int map[3];
  mc_release_score s;
  CHECK(mc_score_release(&rel, files, 3, album, "SHARPNELSOUND", map, &s) == MC_OK);
  CHECK(s.missing == 0 && s.extra == 0);
  CHECK(s.distance < 0.02);

  /* A DJ with Various Artists is a compilation too. */
  mb_credit_part dj_va[] = {
    {"DJ SHARPNEL", "11111111-2222-3333-4444-555555555555", "DJ SHARPNEL", " & ", NULL},
    {"V.A.", "89ad4ac3-39f7-470e-963a-56509c546377", "Various Artists", NULL, NULL}};
  rel.artist = "DJ SHARPNEL & V.A.";
  rel.credit = (mb_credit){dj_va, 2};
  CHECK(mc_score_release(&rel, files, 3, album, "SHARPNELSOUND", map, &s) == MC_OK);
  CHECK(s.distance < 0.02);

  /* An ordinary album with the wrong album artist is still penalised. */
  mb_credit_part dj = dj_va[0];
  dj.join = NULL;
  rel.artist = "DJ SHARPNEL";
  rel.credit = (mb_credit){&dj, 1};
  mc_release_score right;
  CHECK(mc_score_release(&rel, files, 3, album, "DJ SHARPNEL", map, &right) == MC_OK);
  CHECK(mc_score_release(&rel, files, 3, album, "SHARPNELSOUND", map, &s) == MC_OK);
  CHECK(right.distance < 0.02);
  CHECK(s.distance > right.distance + 0.05);
}

/* Two labels, and an artist credited under another name than their own. */
static const char k_labels_json[] =
  "{\"id\":\"r1\",\"title\":\"EARLY STYLE OF OTAKUSPEEDVIBE 1996\xE2\x86\x92" "1998\","
  "\"artist-credit\":[{\"name\":\"PROJECT GABBANGELION\",\"joinphrase\":\"\","
  "\"artist\":{\"id\":\"a1\",\"name\":\"Project Gabbangelion\",\"sort-name\":\"Project Gabbangelion\"}}],"
  "\"label-info\":[{\"catalog-number\":\"SRPC-0011\",\"label\":{\"name\":\"Other Label\"}},"
  "{\"catalog-number\":\"SRPC-0011\",\"label\":{\"name\":\"SHARPNELSOUND\"}}],"
  "\"media\":[{\"position\":1,\"tracks\":[{\"id\":\"t1\",\"position\":1,\"title\":\"lol it out\","
  "\"length\":349000,\"recording\":{\"id\":\"rec1\"}},{\"id\":\"t2\",\"position\":2,"
  "\"title\":\"Gabba Mt.Fuji\",\"length\":235000,\"recording\":{\"id\":\"rec2\"}}]}]}";

/* "EARLY STYLE OF OTAKUSPEEDVIBE": by PROJECT GABBANGELION, tagged with its label. */
static void test_label(void) {
  mb_release rel = {0};
  CHECK(mb_release_parse(k_labels_json, sizeof k_labels_json - 1, &rel) == MC_OK);
  CHECK_STR(rel.label, "Other Label");
  CHECK(rel.label_count == 2);
  if (rel.label_count == 2) CHECK_STR(rel.labels[1], "SHARPNELSOUND");
  CHECK(rel.credit.count == 1);
  if (rel.credit.count == 1) CHECK_STR(rel.credit.parts[0].artist_name, "Project Gabbangelion");

  mc_tags files[] = {file(1, "lol it out", 349000), file(2, "Gabba Mt.Fuji", 235000)};
  for (int i = 0; i < 2; i++) files[i].artist = "jea", files[i].album = rel.title;
  int map[2];
  mc_release_score s, right;
  CHECK(mc_score_release(&rel, files, 2, rel.title, "PROJECT GABBANGELION", map, &right) == MC_OK);
  CHECK(right.distance < 0.02);
  /* Any of its labels, the second one too. */
  CHECK(mc_score_release(&rel, files, 2, rel.title, "SHARPNELSOUND", map, &s) == MC_OK);
  CHECK(s.missing == 0 && s.extra == 0);
  CHECK(s.distance < 0.02);

  /* Some other label, or a label with an artist after it, is still a wrong album artist. */
  CHECK(mc_score_release(&rel, files, 2, rel.title, "MAD BLAST TRAXX", map, &s) == MC_OK);
  CHECK(s.distance > 0.1);
  CHECK(mc_score_release(&rel, files, 2, rel.title, "SHARPNELSOUND (m1dy)", map, &s) == MC_OK);
  CHECK(s.distance > 0.1);
  mb_release_clear(&rel);

  /* Hand-made releases with only the first label set. */
  mb_track tracks[] = {track(1, "lol it out", 349000)};
  tracks[0].artist = "jea";
  mb_release one = {0};
  one.title = "EARLY STYLE";
  one.artist = "PROJECT GABBANGELION";
  one.label = "SHARPNELSOUND";
  one.tracks = tracks;
  one.track_count = 1;
  CHECK(mc_score_release(&one, files, 1, "EARLY STYLE", "SHARPNELSOUND", map, &s) == MC_OK);
  CHECK(s.distance < 0.02);
}

/* "DupleX EP": credited to ニワプネル, sort name Niwapnel; and a person's "Last, First". */
static void test_sort_names(void) {
  mb_track tracks[] = {track(1, "DupleX", 381000), track(2, "SimpleX", 309000)};
  tracks[0].artist = tracks[1].artist = "Niwapnel";
  mb_credit_part niwapnel = {"\xE3\x83\x8B\xE3\x83\xAF\xE3\x83\x97\xE3\x83\x8D\xE3\x83\xAB", "a2",
                             "Niwapnel", NULL, NULL};
  mb_release rel = {0};
  rel.title = "DupleX EP";
  rel.artist = niwapnel.name;
  rel.credit = (mb_credit){&niwapnel, 1};
  rel.tracks = tracks;
  rel.track_count = 2;

  mc_tags files[] = {file(1, "DupleX", 381000), file(2, "SimpleX", 309000)};
  for (int i = 0; i < 2; i++) files[i].artist = "Niwapnel", files[i].album = "DupleX EP";
  int map[2];
  mc_release_score s;
  CHECK(mc_score_release(&rel, files, 2, "DupleX EP", "Niwapnel", map, &s) == MC_OK);
  CHECK(s.distance < 0.02);
  CHECK(mc_score_release(&rel, files, 2, "DupleX EP", "Somebody Else", map, &s) == MC_OK);
  CHECK(s.distance > 0.1);

  /* The artist's own name, when credited under another. */
  niwapnel.sort_name = NULL;
  niwapnel.artist_name = "Niwapnel";
  CHECK(mc_score_release(&rel, files, 2, "DupleX EP", "Niwapnel", map, &s) == MC_OK);
  CHECK(s.distance < 0.02);

  /* "Smith, John" turned around; and in a credit of two, each artist's own form. */
  mb_credit_part people[] = {{"J. Smith", "a3", "Smith, John", " & ", NULL},
                             {"Jane Doe", "a4", "Doe, Jane", NULL, NULL}};
  rel.artist = "J. Smith";
  rel.credit = (mb_credit){people, 1};
  people[0].join = NULL;
  CHECK(mc_score_release(&rel, files, 2, "DupleX EP", "John Smith", map, &s) == MC_OK);
  CHECK(s.distance < 0.02);
  people[0].join = " & ";
  rel.artist = "J. Smith & Jane Doe";
  rel.credit = (mb_credit){people, 2};
  CHECK(mc_score_release(&rel, files, 2, "DupleX EP", "John Smith & Jane Doe", map, &s) == MC_OK);
  CHECK(s.distance < 0.02);
  /* One of the two isn't the whole credit. */
  CHECK(mc_score_release(&rel, files, 2, "DupleX EP", "John Smith", map, &s) == MC_OK);
  CHECK(s.distance > 0.05);

  /* Track artists the same way. */
  tracks[0].artist = niwapnel.name;
  tracks[0].credit = (mb_credit){&niwapnel, 1};
  CHECK(NEAR(mc_track_distance(&files[0], &tracks[0], 0), 0));
}

static void test_recording(void) {
  mb_track t = track(1, "Hey Ya!", 235000);
  t.artist = "OutKast";
  mb_release rec = {0};
  rec.tracks = &t;
  rec.track_count = 1;
  rec.is_single = 1;

  mc_tags f = {0};
  f.title = "Hey Ya";
  f.artist = "Outkast";
  f.duration_ms = 236000;
  CHECK(mc_score_recording(&rec, &f) < 0.02);

  f.title = "Roses";
  CHECK(mc_score_recording(&rec, &f) > 0.2);

  /* No title tag at all counts against the candidate instead of being ignored. */
  f.title = NULL;
  CHECK(mc_score_recording(&rec, &f) > 0.3);

  /* Title, artist and length all compared: enough to accept. */
  f.title = "Hey Ya";
  CHECK(!mc_recording_weak(&rec, &f));

  /* A recording with no length doesn't beat one whose length agrees, and with nothing to
   * compare the length with it isn't accepted by itself (an artist of the same name and a
   * title are not enough), though it still scores high for the review. */
  mb_track unknown = t;
  unknown.length_ms = 0;
  mb_release rec_unknown = rec;
  rec_unknown.tracks = &unknown;
  double known = mc_score_recording(&rec, &f), without = mc_score_recording(&rec_unknown, &f);
  CHECK(without > known);
  CHECK(without < 0.1);
  CHECK(mc_recording_weak(&rec_unknown, &f));

  /* An untagged file (a title from its name): who it's by is unknown, so a title and a
   * length that fits aren't enough. */
  f.artist = NULL;
  CHECK(mc_recording_weak(&rec_unknown, &f));
  CHECK(mc_score_recording(&rec_unknown, &f) > 0.05);
  CHECK(mc_recording_weak(&rec, &f));

  /* Placeholders count as missing, on either side. */
  f.artist = "Unknown Artist";
  CHECK(mc_recording_weak(&rec, &f));
  f.artist = "Outkast";
  t.artist = "[unknown]";
  CHECK(mc_recording_weak(&rec, &f));
  t.artist = "OutKast";
  f.title = "Track 01";
  CHECK(mc_recording_weak(&rec, &f));
}

/* A release track with no length costs a little, against one whose length agrees. */
static void test_track_unknown_length(void) {
  mc_tags f = file(1, "Words", 300000);
  f.artist = "Low";
  mb_track known = track(1, "Words", 301000), unknown = track(1, "Words", 0);
  double with = mc_track_distance(&f, &known, 0), without = mc_track_distance(&f, &unknown, 0);
  CHECK(NEAR(with, 0));
  CHECK(without > with);
  CHECK(without < 0.05);
  /* A file with no length of its own: nothing to compare, so no cost. */
  f.duration_ms = 0;
  CHECK(NEAR(mc_track_distance(&f, &unknown, 0), 0));
}

static void test_placeholders(void) {
  static const char *const artists[] = {"Unknown Artist", "unknown", "[unknown]", "<Unknown>", "[anonymous]",
                                        "No Artist", " Artist ", NULL};
  for (int i = 0; artists[i]; i++) CHECK(mc_placeholder_artist(artists[i]));
  static const char *const real_artists[] = {"Rob", "Unknown Mortal Orchestra", "The Unknown", "Artist Vs Poet",
                                             NULL};
  for (int i = 0; real_artists[i]; i++) CHECK(!mc_placeholder_artist(real_artists[i]));
  CHECK(!mc_placeholder_artist(NULL));

  static const char *const titles[] = {"Track 01", "track 1", "Track_3", "Audio Track 12", "Untitled", "Untitled 2",
                                       "Piste 4", "Titel 7", NULL};
  for (int i = 0; titles[i]; i++) CHECK(mc_placeholder_title(titles[i]));
  static const char *const real_titles[] = {"Title", "Unknown", "Track 1 (Remix) by Somebody", "Trackside",
                                            "Untitled (How Does It Feel)", "1979", "Fingerwave", NULL};
  for (int i = 0; real_titles[i]; i++) CHECK(!mc_placeholder_title(real_titles[i]));

  CHECK(mc_placeholder_album("Unknown Album"));
  CHECK(mc_placeholder_album("Untitled"));
  CHECK(!mc_placeholder_album("Lockdown"));
}

/* Files whose titles and numbers are swapped (INVISIBLE TRIGGER's tracks 18 and 20, 3:48 and
 * 3:44, tagged the other way round): within the length grace the tags would pair them, but
 * each file's length fits the other's track, so they trade. Lengths a few seconds off with
 * nothing to trade with, or fitting two tracks, leave the pairing alone. */
static void test_swapped_lengths(void) {
  mb_track tracks[] = {track(1, "Sunflower", 274000), track(2, "Whore", 228000),
                       track(3, "Dinosaur Act", 224000), track(4, "Like a Forest", 180000)};
  mb_release rel = {0};
  rel.title = "Things We Lost in the Fire";
  rel.artist = "Low";
  rel.year = 2001;
  rel.tracks = tracks;
  rel.track_count = 4;

  mc_tags files[] = {file(1, "Sunflower", 274000), file(2, "Whore", 224000),
                     file(3, "Dinosaur Act", 228000), file(4, "Like a Forest", 184000)};
  int map[4];
  mc_release_score s;
  CHECK(mc_score_release(&rel, files, 4, "Things We Lost in the Fire", "Low", map, &s) == MC_OK);
  CHECK(map[0] == 0 && map[1] == 2 && map[2] == 1 && map[3] == 3);
  CHECK(s.missing == 0 && s.extra == 0);
  /* MusicBrainz's lengths can be the ones that are wrong, so the user decides, even when the
   * files are tagged with the release. */
  CHECK(s.weak);
  rel.id = "11111111-1111-4111-8111-111111111111";
  for (int i = 0; i < 4; i++) files[i].mb_albumid = rel.id;
  CHECK(mc_score_release(&rel, files, 4, "Things We Lost in the Fire", "Low", map, &s) == MC_OK && s.weak);
  for (int i = 0; i < 4; i++) files[i].mb_albumid = NULL;

  /* Only one file off: nothing to trade with. */
  files[1].duration_ms = 228000;
  files[2].duration_ms = 232000;
  CHECK(mc_score_release(&rel, files, 4, "Things We Lost in the Fire", "Low", map, &s) == MC_OK);
  CHECK(map[0] == 0 && map[1] == 1 && map[2] == 2 && map[3] == 3);

  /* Two files off, but one doesn't fit the other's track: no move that closes up. */
  files[1].duration_ms = 224000;
  files[2].duration_ms = 236000;
  CHECK(mc_score_release(&rel, files, 4, "Things We Lost in the Fire", "Low", map, &s) == MC_OK);
  CHECK(map[1] == 1 && map[2] == 2);
}

/* Whether files, tagged album, would be left to the user on rel. */
static int album_weak(const mb_release *rel, const mc_tags *files, const char *album) {
  int map[3];
  mc_release_score s;
  CHECK(mc_score_release(rel, files, 3, album, "Low", map, &s) == MC_OK);
  CHECK(map[0] == 0 && map[1] == 1 && map[2] == 2);
  return s.weak;
}

/* Matches that score well but may be another album, or another version of it. */
static void test_doubtful(void) {
  mb_track tracks[] = {track(1, "Sunflower", 274000), track(2, "Whore", 228000), track(3, "Dinosaur Act", 224000)};
  mb_release rel = {0};
  rel.id = "11111111-1111-4111-8111-111111111111";
  rel.title = "Now That's What I Call Music 42";
  rel.artist = "Low";
  rel.tracks = tracks;
  rel.track_count = 3;
  mc_tags files[] = {file(1, "Sunflower", 274000), file(2, "Whore", 228000), file(3, "Dinosaur Act", 224000)};

  /* The album's title: a typo or an edition is fine, another number or title isn't. */
  CHECK(!album_weak(&rel, files, "Now That's What I Call Music 42"));
  CHECK(!album_weak(&rel, files, "Now Thats What I Cal Music 42"));
  CHECK(!album_weak(&rel, files, "Now That's What I Call Music 42 (2011 Remaster)"));
  CHECK(!album_weak(&rel, files, NULL));
  CHECK(!album_weak(&rel, files, "Unknown Album"));
  CHECK(album_weak(&rel, files, "Now That's What I Call Music 43"));
  CHECK(album_weak(&rel, files, "Now That's What I Call Christmas 42"));
  for (int i = 0; i < 3; i++) files[i].mb_albumid = rel.id;
  CHECK(!album_weak(&rel, files, "Now That's What I Call Music 43")); /* tagged with it */
  for (int i = 0; i < 3; i++) files[i].mb_albumid = NULL;

  /* Live on one side only. */
  rel.title = "Trust";
  CHECK(!album_weak(&rel, files, "Trust"));
  CHECK(album_weak(&rel, files, "Trust (Live)"));
  files[1].title = "Whore (live at the Bowl)";
  CHECK(album_weak(&rel, files, "Trust"));
  tracks[1].note = "live, 2001-02-03: The Bowl"; /* MusicBrainz's way of saying so */
  CHECK(!album_weak(&rel, files, "Trust"));
  tracks[1].note = NULL;
  rel.live = 1;
  CHECK(!album_weak(&rel, files, "Trust"));
  files[1].title = "Whore"; /* a live album whose tags don't say so */
  CHECK(!album_weak(&rel, files, "Trust"));
  rel.live = 0;
  tracks[1].title = "Whore (instrumental)";
  CHECK(album_weak(&rel, files, "Trust"));
  files[1].title = "Whore (Off Vocal)";
  CHECK(!album_weak(&rel, files, "Trust") || mc_string_distance(files[1].title, tracks[1].title) > 0.25);
  /* A word of the title on both sides says nothing, nor part of a word. */
  tracks[1].title = files[1].title = "Live Forever";
  CHECK(!album_weak(&rel, files, "Trust"));
  files[1].title = "Olive Tree";
  tracks[1].title = "Olive Trees";
  CHECK(!album_weak(&rel, files, "Trust"));

  /* A recording, which has no album to say it for it. */
  mb_track one[] = {track(1, "Sunflower", 274000)};
  mb_release rec = {0};
  rec.title = "Things We Lost in the Fire";
  rec.artist = "Low";
  rec.tracks = one;
  rec.track_count = 1;
  mc_tags lone = file(0, "Sunflower", 274000);
  CHECK(!mc_recording_weak(&rec, &lone));
  one[0].note = "live, 2001-02-03";
  CHECK(mc_recording_weak(&rec, &lone));
  lone.title = "Sunflower (Live)";
  CHECK(!mc_recording_weak(&rec, &lone));
  one[0].note = NULL;
  CHECK(mc_recording_weak(&rec, &lone));
  rec.live = 1;
  CHECK(!mc_recording_weak(&rec, &lone));
}

int main(void) {
  test_strings();
  test_title_decorations();
  test_title_mix_markers();
  test_title_subtitles();
  test_assign();
  test_release();
  test_swapped_lengths();
  test_doubtful();
  test_video_discs();
  test_various();
  test_label();
  test_sort_names();
  test_recording();
  test_track_unknown_length();
  test_placeholders();
  return TEST_RESULT();
}
