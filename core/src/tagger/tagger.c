/* Import pipeline (see docs/tagging-rules.md), all on one core-owned thread:
 *   1. walk the folders and read existing tags (tag_io.cpp)
 *   2. group files into items: albums by release id, then album tag and folder; files with
 *      no album tag are singles
 *   3. look up candidates on MusicBrainz (musicbrainz.c) and score them (match.c)
 *   4. auto-accept confident matches; leave the rest in REVIEW for the user, an album
 *      lacking discs of its release once the items that may be them are matched. While
 *      MusicBrainz can't be reached, items skip 3 and go straight to REVIEW; with tagging
 *      skipped, they're imported as they are.
 *   5. on accept: compare with what the library has (dupes.c: skip duplicates, or swap in a
 *      better release), copy (or, inside the library, move) the files into the library
 *      folder (organize.c), write tags, add a cover (coverart.c), then library rows
 *      (import_db.c)
 * After matching, the thread stays alive to work through the user's review decisions.
 */
#include "kithcore/tagger.h"
#include "kithcore/i18n.h"
#include "kithcore/library_archive.h"

#include <ctype.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "library/folder_gate.h"
#include "sync/orphans.h"
#include "library/edit_internal.h"
#include "library/library_internal.h"
#include "tagger/coverart.h"
#include "tagger/credit.h"
#include "tagger/dupes.h"
#include "tagger/import_db.h"
#include "tagger/match.h"
#include "tagger/musicbrainz.h"
#include "tagger/organize.h"
#include "tagger/search_keys.h"
#include "tagger/tagger_internal.h"
#include "tagger/unzip.h"
#include "util/pathkey.h"
#include "util/platform.h"

#define DEFAULT_THRESHOLD 0.9
#define RELEASE_LOOKUPS 3   /* full release lookups per album; each costs a second */
#define RECORDING_RESULTS 5
/* Offline check: connecting to MusicBrainz. Enough for two lost SYNs, resent after 1 s and
 * 2 s more, which its servers see often enough to call an import offline at 3 s. */
#define PROBE_TIMEOUT_MS 8000
#define PROBE_INTERVAL_MS 30000 /* while offline, how often to check again */
/* Extended search (docs/tagging-rules.md): it runs by itself when the best candidate's
 * confidence, scored with the search keys, is below POOR_CONFIDENCE, and costs at most
 * WIDE_SEARCHES searches plus WIDE_LOOKUPS release lookups, i.e. about 10 s at
 * MusicBrainz's 1 request/second. */
#define POOR_CONFIDENCE 0.75
#define WIDE_SEARCHES 4
#define WIDE_LOOKUPS 6
/* Disc folders (join_discs) that the title and album artist don't find are searched for
 * with the extended search's keys, at most JOIN_SEARCHES searches plus JOIN_LOOKUPS
 * release lookups more. */
#define JOIN_SEARCHES 3
#define JOIN_LOOKUPS 4

typedef struct file_entry {
  char *path;
  mc_tags tags;
  char *name_title; /* from the file name, where tags has no title (guess_names) */
  int name_track;   /* likewise for the track number, or 0 */
  int64_t size;
  int64_t mtime_ms;
  int retagged; /* its copy in the library has other tags than these: a match's, or some made up
                 * for what these lack (write_item) */
} file_entry;

static void guess_names(file_entry *f);

typedef struct candidate {
  mb_release rel;
  int from_recording; /* a recording search result (rel has one track) */
  int weak;           /* too little agrees to accept it by itself (mc_recording_weak, mc_release_score) */
  double distance;
  int missing;
  int extra;
  int *map; /* item file -> release track index, or -1 */
  char *album, *artist; /* a release's distance was scored with these (see rescore_map) */
  /* The user unmatched a file (mc_import_unmatch): the files are where they were put, and
   * no longer go on the tracks of their numbers (map_with_numbers). */
  int no_fill;
} candidate;

/* The "Existing tags" match's index among an item's candidates (see build_own). */
#define OWN_MATCH (-2)
/* What core_match gives for a match index that names no match. */
#define NO_MATCH (-100)

typedef struct item {
  mc_import_kind kind;
  mc_import_state state;
  char *folder;
  char *artist;
  char *album; /* album tag, or the track title for a single */
  int *files;  /* indices into mc_import.files, in disc/track order */
  int file_count;
  candidate *cands; /* best first */
  int cand_count;
  int chosen;
  char *error;
  int unreachable; /* in REVIEW because MusicBrainz couldn't be reached */
  int searched_wider; /* the candidates include an extended search's */
  mc_import_outcome outcome; /* guarded by lock, like state */
  int replaced, duplicates;
  /* Untagged files grouped by their folder, a CD rip with no metadata (group_files): never
   * accepted by itself, as nothing but a folder name says what it is. rip_untitled: the
   * folder's name doesn't look like a release, so it's shown but not searched for. */
  int rip, rip_untitled;
  /* Some of its files are the library's already (skip_known): never accepted by itself, as
   * that would write over what the user may have corrected since. */
  int known;
  /* The user asked for its existing tags while it was waiting or being looked up: whatever the
   * lookup finds isn't used. Guarded by lock. */
  int as_is;
  /* Disc folders (see join_discs): the disc this item looks like, and the first item of the
   * discs it seems to be one of, or -1. Only the import thread uses them. */
  int disc, disc_set;
  /* Other discs (see defer_for_discs): waiting in PENDING for items that may be the rest of
   * its best release, and how many discs it's made of if items were joined into it, so or
   * as disc folders (1 until they're counted). Only the import thread uses them. */
  int held, joined;
  /* Files the user removed from the import (mc_import_remove), guarded like files. */
  struct removed_file *removed;
  int removed_count;
  /* The "Existing tags" match of an album in review (build_own): a release made of the
   * files' own album, artist and track numbers, never accepted by itself. Its map is for the
   * files own_files lists (own_n of them); when they're not the item's files any more it's
   * made again (refresh_own). own_pos is where it's listed among the candidates, fixed
   * while they are, as matches are referred to by index. Guarded by lock, like cands. */
  candidate own;
  int *own_files, own_n, own_pos;
} item;

/* A file removed from an item, and the track it had in each candidate that paired it, by the
 * candidate's release id (a recording's id for a recording), so putting it back can pair it
 * again even if the candidates were searched again meanwhile. */
typedef struct removed_pair {
  char *key;
  int from_recording;
  int track;
} removed_pair;

typedef struct removed_file {
  int file; /* index into mc_import.files */
  removed_pair *pairs;
  int pair_count;
} removed_file;

/* REQ_RETRY matches an item waiting on MusicBrainz again (see auto_match), once it's back or
 * tagging is skipped; it does nothing if the item has moved on meanwhile. */
typedef enum req_kind {
  REQ_UNMATCH, REQ_ACCEPT, REQ_AS_IS, REQ_SKIP, REQ_SEARCH, REQ_RETRY, REQ_ASSIGN, REQ_WIDER, REQ_REMOVE, REQ_PUT_BACK,
  REQ_SPLIT, REQ_MOVE,
  REQ_ADD /* for no item: more paths to import (mc_import_add) */
} req_kind;

typedef struct request {
  req_kind kind;
  int item;
  int match;
  int while_waiting; /* REQ_AS_IS: the item's as_is was set with it, and says if it's still to do */
  int track, from_item, file; /* REQ_ASSIGN; file for REQ_REMOVE and REQ_SPLIT, the removed index
                               * for REQ_PUT_BACK; from_item and file for REQ_MOVE (item: to) */
  /* What the indices meant when it was queued (note_targets), as requests before it may move
   * files and sort matches: the file (into mc_import.files, or -1), the match by its
   * pair_key(), and the track of an "Existing tags" match. */
  int file_id;
  char *match_key;
  int match_recording;
  int own_disc, own_number;
  char *artist;
  char *title;
  char **paths; /* REQ_ADD */
  int path_count;
  struct request *next;
} request;

struct mc_import {
  char *lib_dir;
  char **paths;
  int path_count;
  double threshold;
  int fetch_art;
  mc_import_fn callback;
  void *user;
  mc_thread thread;
  int thread_started;
  mc_http_cancel http_cancel; /* gives up on the network once cancelled (cancel_check) */

  mc_mutex lock;
  mc_cond wake;
  /* Guarded by lock. */
  int cancel;
  int working;      /* there are items to match or a request in hand: an idle is still to come */
  int skip_tagging; /* import as-is from now on */
  int offline;      /* MusicBrainz was unreachable at the last check */
  char offline_why[160]; /* why, in English (mb_reachable_why), or "" */
  mc_import_slow slow;   /* why matching is slow (MC_IMPORT_EV_SLOW) */
  uint64_t next_probe_ms; /* while offline: when to check again */
  request *head, *tail;
  /* Item state, error, chosen and candidates are guarded by lock once items are published,
   * and so are an item's files (mc_import_assign moves files between items). They change only
   * on the import thread, which can read them without the lock. Everything else about items
   * and files is written only before publishing, except what join_discs and join_held change
   * (an item's album, files' disc tags) and where a written file is now (write_item), under
   * the lock too. */
  item *items;
  int item_count, item_cap; /* items grows only on the import thread (split_file), under lock */

  file_entry *files;
  int file_count, file_cap;

  /* Zips (see "Zips" in tagger.h): where they're extracted, the session's own folder in it
   * (created with the first zip, deleted by mc_import_free), what all of them may hold, the
   * zips found in the path being scanned, and the zips that couldn't be extracted, which
   * become failed items (as do audio files with long paths that couldn't be read: see
   * scan_file). Only touched on the import thread, and by mc_import_free. */
  char *staging_parent;
  char *staging;
  mc_unzip_budget zip_budget;
  char **found_zips;
  int found_zip_count, found_zip_cap;
  int in_zip; /* scanning what a zip held: zips in it stay as they are */
  struct zip_failure {
    char *path;
    char *error;
  } *zip_failures;
  int zip_failure_count;

  /* On the library folder (folder_gate.h) from the start until every item is settled, and again
   * while a settled item is worked on: nothing sweeps while the user still has a decision to
   * make. Only touched on the import thread once it's started, and by mc_import_free. */
  int holding;
  int swept; /* the sweep after this import has been done, or decided against */
  /* The key (mc_path_key()) of the library's MC_OTHER_FILES_DIR and a '/', while scanning a
   * path it's inside of, so its files are passed over; else NULL. Import thread only. */
  char *other_files;
  int matched; /* items before this one have had their turn (match_new). Import thread only. */
  /* Set on the short-lived session that scans paths added to this one (add_paths), which has no
   * lock, thread or callback of its own: the session it's for. */
  struct mc_import *adding_to;
};

static void emit(mc_import *imp, mc_import_event ev, int arg) {
  if (imp->callback) imp->callback(imp->user, ev, arg);
}

/* mb_call.slow for the session's lookups: reports a change in why they're slow. */
static void set_slow(void *user, int why) {
  mc_import *imp = user;
  mc_mutex_lock(&imp->lock);
  int changed = imp->slow != (mc_import_slow)why;
  imp->slow = (mc_import_slow)why;
  mc_mutex_unlock(&imp->lock);
  if (changed) emit(imp, MC_IMPORT_EV_SLOW, why);
}

static int cancelled(mc_import *imp) {
  if (imp->adding_to) imp = imp->adding_to;
  mc_mutex_lock(&imp->lock);
  int c = imp->cancel;
  mc_mutex_unlock(&imp->lock);
  return c;
}

static int refresh_own(mc_import *imp, item *it);

static void set_state(mc_import *imp, int idx, mc_import_state state, const char *error) {
  mc_mutex_lock(&imp->lock);
  item *it = &imp->items[idx];
  it->state = state;
  it->unreachable = 0;
  free(it->error);
  it->error = mc_strdup(error);
  refresh_own(imp, it);
  mc_mutex_unlock(&imp->lock);
  emit(imp, MC_IMPORT_EV_ITEM_CHANGED, idx);
}

/* Puts an item in review because MusicBrainz couldn't be reached; why (NULL or "": not
 * known) says what went wrong, in English. */
static void set_unreachable(mc_import *imp, int idx, const char *why) {
  char *error = why && *why ? mc_format_alloc(mc_str(MC_STR_IMPORT_ERROR_UNREACHABLE_WHY), MC_S(why))
                            : mc_strdup(mc_str(MC_STR_IMPORT_ERROR_UNREACHABLE));
  mc_mutex_lock(&imp->lock);
  item *it = &imp->items[idx];
  it->state = MC_IMPORT_REVIEW;
  it->unreachable = 1;
  free(it->error);
  it->error = error;
  refresh_own(imp, it);
  mc_mutex_unlock(&imp->lock);
  emit(imp, MC_IMPORT_EV_ITEM_CHANGED, idx);
}

/* Puts an item in review, why (or NULL) saying what for. One whose discs were joined goes on
 * saying so, whatever a search of the user's then makes of it. */
static void set_review(mc_import *imp, int idx, const char *why) {
  int n = imp->items[idx].joined;
  if (!n) {
    set_state(imp, idx, MC_IMPORT_REVIEW, why);
    return;
  }
  char *joined = mc_format_alloc(mc_str_plural(MC_STR_IMPORT_JOINED_DISCS, n), MC_D(n));
  char *both = joined && why ? mc_format_alloc("{0} {1}", MC_S(joined), MC_S(why)) : NULL;
  set_state(imp, idx, MC_IMPORT_REVIEW, both ? both : joined);
  mc_free(both);
  mc_free(joined);
}

/* Whether item idx is to keep its existing tags, whatever a lookup finds. */
static int wants_as_is(mc_import *imp, int idx) {
  mc_mutex_lock(&imp->lock);
  int as_is = imp->skip_tagging || imp->items[idx].as_is;
  mc_mutex_unlock(&imp->lock);
  return as_is;
}

static int skipping_tags(mc_import *imp) {
  mc_mutex_lock(&imp->lock);
  int skip = imp->skip_tagging;
  mc_mutex_unlock(&imp->lock);
  return skip;
}

/* --- Scan --- */

static const char *extension(const char *path) {
  const char *dot = strrchr(path, '.');
  const char *sep = strrchr(path, MC_PATH_SEP);
  const char *slash = strrchr(path, '/');
  if (slash > sep) sep = slash;
  return dot && dot > (sep ? sep : path) ? dot + 1 : "";
}

/* The lowercase extension of an audio file the player decodes (decoder.c): "flac", "mp3",
 * ..., or NULL for other files. */
static const char *audio_format(const char *path) {
  static const char *const exts[] = {"flac", "mp3", "opus", "wav", "aif", "aiff", NULL};
  const char *ext = extension(path);
  for (const char *const *e = exts; *e; e++) {
    size_t i = 0;
    while ((*e)[i] && tolower((unsigned char)ext[i]) == (*e)[i]) i++;
    if (!(*e)[i] && !ext[i]) return *e;
  }
  return NULL;
}

/* The extension, in capitals, of music the player can't play, or NULL for any other file. */
static const char *unplayable_format(const char *path) {
  static const char *const exts[] = {"M4A", "M4B", "AAC", "ALAC", "OGG", "OGA", "WMA", "APE", "WV",
                                     "MPC", "TTA", "TAK", "DSF", "DFF", "MKA", NULL};
  const char *ext = extension(path);
  for (const char *const *e = exts; *e; e++) {
    size_t i = 0;
    while ((*e)[i] && toupper((unsigned char)ext[i]) == (*e)[i]) i++;
    if (!(*e)[i] && !ext[i]) return *e;
  }
  return NULL;
}

static void add_zip_failure(mc_import *imp, const char *path, const char *error);
static void note_unplayable(mc_import *imp, const char *path, const char *format);
static int note_zip(mc_import *imp, const char *path);

/* Whether path, being scanned, is in the library's MC_OTHER_FILES_DIR. */
static int in_other_files(mc_import *imp, const char *path) {
  if (!imp->other_files || imp->in_zip) return 0;
  char *full = mc_full_path(path), *key = full ? mc_path_key(full) : NULL;
  int in = key && !strncmp(key, imp->other_files, strlen(imp->other_files));
  free(full);
  free(key);
  return in;
}

static int scan_file(void *user, const char *path) {
  mc_import *imp = user;
  if (cancelled(imp)) return 1;
  if (in_other_files(imp, path)) return 0;
  if (!audio_format(path)) {
    const char *unplayable = unplayable_format(path);
    if (unplayable) note_unplayable(imp, path, unplayable);
    return !imp->in_zip && mc_unzip_is_zip(path) ? note_zip(imp, path) : 0;
  }

  if (imp->file_count == imp->file_cap) {
    int cap = imp->file_cap ? imp->file_cap * 2 : 256;
    file_entry *grown = realloc(imp->files, (size_t)cap * sizeof *grown);
    if (!grown) return 1;
    imp->files = grown;
    imp->file_cap = cap;
  }
  /* Too big for this build (32-bit Android, platform.h): a failed item saying so, before
   * TagLib, which can't read past 2 GiB there, is let near it. */
  int64_t size = 0, mtime_ms = 0;
  if (mc_file_info(path, &size, &mtime_ms) == MC_OK && mc_file_too_big(size)) {
    add_zip_failure(imp, path, mc_str(MC_STR_IMPORT_ERROR_TOO_BIG));
    return 0;
  }
  file_entry *f = &imp->files[imp->file_count];
  memset(f, 0, sizeof *f);
  if (mc_tags_read(path, &f->tags) != MC_OK) {
    /* Not readable as audio: ignored, unless its path is past what Windows allows by default,
     * which may be why; then it's a failed item, not dropped without a word. */
    if (mc_long_path(path)) add_zip_failure(imp, path, mc_str(MC_STR_IMPORT_ERROR_LONG_PATH));
    return 0;
  }
  if (!(f->path = mc_strdup(path))) {
    mc_tags_clear(&f->tags);
    return 1;
  }
  mc_file_info(path, &f->size, &f->mtime_ms);
  guess_names(f);
  imp->file_count++;
  if (imp->file_count % 25 == 0) emit(imp, MC_IMPORT_EV_SCANNING, imp->file_count);
  return 0;
}

/* strcmp() of two paths, but on Windows '/' is '\\': what's given may have either, and a scan
 * adds the latter. */
static int path_cmp(const char *a, const char *b) {
#ifdef _WIN32
  for (;; a++, b++) {
    unsigned char x = *a == '/' ? '\\' : (unsigned char)*a, y = *b == '/' ? '\\' : (unsigned char)*b;
    if (x != y) return x < y ? -1 : 1;
    if (!x) return 0;
  }
#else
  return strcmp(a, b);
#endif
}

static int compare_paths(const void *a, const void *b) {
  return path_cmp(((const file_entry *)a)->path, ((const file_entry *)b)->path);
}

/* --- Grouping --- */

static const char *last_sep(const char *path) {
  const char *a = strrchr(path, '/'), *b = strrchr(path, '\\');
  return a > b ? a : b;
}

static char *dirname_of(const char *path) {
  const char *sep = last_sep(path);
  if (!sep) return mc_strdup("");
  size_t n = (size_t)(sep - path);
  char *d = malloc(n + 1);
  if (d) {
    memcpy(d, path, n);
    d[n] = '\0';
  }
  return d;
}

/* "CD1", "Disc 2", "disk_03": a disc folder inside an album folder. */
static int is_disc_folder(const char *name) {
  static const char *const prefixes[] = {"cd", "disc", "disk", NULL};
  for (const char *const *p = prefixes; *p; p++) {
    size_t n = strlen(*p), i = 0;
    while (i < n && tolower((unsigned char)name[i]) == (*p)[i]) i++;
    if (i < n) continue;
    const char *s = name + n;
    while (*s == ' ' || *s == '_' || *s == '-' || *s == '.') s++;
    if (!isdigit((unsigned char)*s)) continue;
    while (isdigit((unsigned char)*s)) s++;
    if (!*s) return 1;
  }
  return 0;
}

/* The folder that holds an album: the file's folder, or its parent for disc folders. */
static char *album_folder(const char *path) {
  char *dir = dirname_of(path);
  if (!dir) return NULL;
  const char *sep = last_sep(dir);
  if (sep && is_disc_folder(sep + 1)) dir[sep - dir] = '\0';
  return dir;
}

static int same_text(const char *a, const char *b) {
  return a && b && mc_string_distance(a, b) == 0.0;
}

/* Most frequent non-empty value of a tag field across an item's files, and whether every
 * file that has the field agrees. */
static const char *common_tag(mc_import *imp, const int *files, int n, size_t offset, int *all_same) {
  const char *best = NULL;
  int best_count = 0;
  *all_same = 1;
  for (int i = 0; i < n; i++) {
    const char *v = *(char **)((char *)&imp->files[files[i]].tags + offset);
    if (!v) continue;
    int count = 0;
    for (int j = 0; j < n; j++) {
      const char *w = *(char **)((char *)&imp->files[files[j]].tags + offset);
      if (w && strcmp(v, w) == 0) count++;
      else if (w) *all_same = 0;
    }
    if (count > best_count) best = v, best_count = count;
  }
  return best;
}

static const mc_tags *item_tags(mc_import *imp, const item *it, int i) {
  return &imp->files[it->files[i]].tags;
}

static int is_name_sep(char c) {
  return c == ' ' || c == '.' || c == '-' || c == '_';
}

/* A leading number and the separators after it ("03 - ", "2_"): returns where the rest
 * starts and sets *n, or returns s and leaves *n alone if there isn't one. */
static char *skip_number(char *s, int *n, int *digits) {
  char *p = s;
  int v = 0;
  while (isdigit((unsigned char)*p)) {
    if (v < 100000) v = v * 10 + (*p - '0');
    p++;
  }
  if (p == s || !is_name_sep(*p)) return s;
  *n = v;
  *digits = (int)(p - s);
  while (is_name_sep(*p)) p++;
  return p;
}

/* Title (and maybe artist) from a file name like "03 - Artist - Title.mp3", for files
 * without tags, and the track number it starts with (track may be NULL). The number can be
 * there twice, as some exports have it ("02 2_Title"). Four digits or more are a year or
 * part of the title, not a track. */
static void guess_from_filename(const char *path, char **artist, char **title, int *track) {
  const char *sep = last_sep(path);
  const char *name = sep ? sep + 1 : path;
  const char *ext = strrchr(name, '.');
  size_t len = ext ? (size_t)(ext - name) : strlen(name);
  char *stem = malloc(len + 1);
  if (!stem) return;
  memcpy(stem, name, len);
  stem[len] = '\0';

  int number = 0, digits = 0;
  char *s = skip_number(stem, &number, &digits);
  /* A name that's only a number ("07.mp3") is a track number with no title. */
  size_t d = strspn(stem, "0123456789");
  if (d > 0 && d <= 3 && !stem[d]) {
    if (track) *track = atoi(stem);
    free(stem);
    return;
  }
  if (s != stem) {
    int again = -1, again_digits = 0;
    char *after = skip_number(s, &again, &again_digits);
    if (again == number && *after) s = after;
    if (track && digits <= 3 && number > 0) *track = number;
  }
  char *dash = strstr(s, " - ");
  if (dash && !*artist) {
    *dash = '\0';
    *artist = mc_strdup(s);
    s = dash + 3;
  }
  if (*s) *title = mc_strdup(s);
  free(stem);
}

/* What the file name says where the tags have no title or track number (name_title,
 * name_track): for matching (match_tags), and for an import as-is, which writes them to the
 * library's copy (infer_tags). tags stays what the file came with. */
static void guess_names(file_entry *f) {
  if (f->tags.title && f->tags.track) return;
  char *artist = f->tags.artist, *title = NULL; /* an artist tag: no artist in the name */
  int track = 0;
  guess_from_filename(f->path, &artist, &title, &track);
  if (artist != f->tags.artist) free(artist);
  if (!f->tags.title) f->name_title = title;
  else free(title);
  if (!f->tags.track) f->name_track = track;
}

static void file_entry_clear(file_entry *f) {
  free(f->path);
  free(f->name_title);
  mc_tags_clear(&f->tags);
}

/* A file's tags for matching: a shallow copy, with the file name's title and track number
 * where the tags have none. */
static mc_tags match_tags(const mc_import *imp, int file) {
  const file_entry *f = &imp->files[file];
  mc_tags t = f->tags;
  if (!t.title) t.title = f->name_title;
  if (!t.track) t.track = f->name_track;
  return t;
}

static int file_track(const file_entry *f) {
  return f->tags.track ? f->tags.track : f->name_track;
}

static int file_order(const file_entry *a, const file_entry *b) {
  if (a->tags.disc != b->tags.disc) return a->tags.disc < b->tags.disc ? -1 : 1;
  int ta = file_track(a), tb = file_track(b);
  if (ta != tb) return ta < tb ? -1 : 1;
  return strcmp(a->path, b->path);
}

/* Insertion sort of an item's files by disc, track, path; items are small. */
static void sort_item_files(mc_import *imp, item *it) {
  for (int i = 1; i < it->file_count; i++) {
    int v = it->files[i], j = i;
    while (j > 0 && file_order(&imp->files[it->files[j - 1]], &imp->files[v]) > 0) {
      it->files[j] = it->files[j - 1];
      j--;
    }
    it->files[j] = v;
  }
}

typedef struct item_list {
  item *items;
  int count, cap;
} item_list;

static void item_init(item *it, mc_import_kind kind, const char *folder) {
  memset(it, 0, sizeof *it);
  it->kind = kind;
  it->chosen = -1;
  it->disc_set = -1;
  it->folder = mc_strdup(folder);
}

static item *add_item(item_list *l, mc_import_kind kind, const char *folder) {
  if (l->count == l->cap) {
    int n = l->cap ? l->cap * 2 : 64;
    item *grown = realloc(l->items, (size_t)n * sizeof *grown);
    if (!grown) return NULL;
    l->items = grown;
    l->cap = n;
  }
  item *it = &l->items[l->count++];
  item_init(it, kind, folder);
  return it;
}

/* A single's artist and title (its album, for display and the search): its tags, else its
 * file name, else (a name that's only a number) the file name as it is. */
static void name_single(mc_import *imp, item *it) {
  const file_entry *f = &imp->files[it->files[0]];
  it->artist = mc_strdup(f->tags.artist);
  it->album = mc_strdup(f->tags.title);
  if (!it->album) guess_from_filename(f->path, &it->artist, &it->album, NULL);
  if (!it->album) {
    const char *sep = last_sep(f->path), *name = sep ? sep + 1 : f->path;
    const char *ext = strrchr(name, '.');
    size_t len = ext && ext > name ? (size_t)(ext - name) : strlen(name);
    if ((it->album = malloc(len + 1))) {
      memcpy(it->album, name, len);
      it->album[len] = '\0';
    }
  }
}

/* No tags at all to say what a file is. */
static int untagged(const file_entry *f) {
  const mc_tags *t = &f->tags;
  return !t->artist && !t->album_artist && !t->album && !t->title && !t->mb_albumid && !t->mb_trackid;
}

/* A rip's artist and album from its folder's name, when it looks like a release ("Artist -
 * Title", "Label (Artist) - Title", or with a catalogue number); else the folder's name, shown
 * but not searched for (rip_untitled), since a folder called "rip" or "CD" says nothing. */
static void name_rip(item *it) {
  const char *sep = it->folder ? last_sep(it->folder) : NULL;
  const char *name = sep ? sep + 1 : it->folder ? it->folder : "";
  mc_folder_name fn;
  mc_folder_name_parse(name, &fn);
  if (fn.title && (fn.prefix || fn.paren || fn.catno_count)) {
    it->album = mc_strdup(fn.title);
    it->artist = mc_strdup(fn.paren ? fn.paren : fn.prefix);
  } else {
    it->album = mc_strdup(name);
    it->rip_untitled = 1;
  }
  mc_folder_name_clear(&fn);
}

/* Two albums of one title in one folder ("Greatest Hits" by two artists, saved together) have
 * one key. The files with files[first]'s are told apart by who they're by, if that makes albums
 * of them: each artist has two files or more, numbered without a clash, and a number that
 * another's file in the same folder has too. A compilation has neither: one file an artist, or
 * one tracklist. Not files of one MusicBrainz release. Marks the keys of all but the first. */
static mc_status split_namesakes(mc_import *imp, char **keys, int n, int first) {
  int count = 0, parts = 0, clash = 0, whole = 0;
  for (int j = first; j < n; j++) count += keys[j] && strcmp(keys[first], keys[j]) == 0;
  if (count < 4) return MC_OK;
  int *at = malloc((size_t)count * sizeof *at), *part = malloc((size_t)count * sizeof *part);
  int *size = calloc((size_t)count, sizeof *size);
  mc_status st = at && part && size ? MC_OK : MC_ERR_NOMEM;
  for (int j = first, k = 0; st == MC_OK && j < n; j++)
    if (keys[j] && strcmp(keys[first], keys[j]) == 0) at[k++] = j;
  for (int i = 0; st == MC_OK && i < count && !whole; i++) {
    const file_entry *f = &imp->files[at[i]];
    const char *by = f->tags.album_artist ? f->tags.album_artist : f->tags.artist;
    char *dir = dirname_of(f->path);
    if (!by || !dir) whole = 1;
    part[i] = -1;
    for (int j = 0; j < i && !whole; j++) {
      const file_entry *g = &imp->files[at[j]];
      int same = same_text(by, g->tags.album_artist ? g->tags.album_artist : g->tags.artist);
      if (same) part[i] = part[j];
      else if (f->tags.mb_albumid && g->tags.mb_albumid && !strcmp(f->tags.mb_albumid, g->tags.mb_albumid)) whole = 1;
      if (!file_track(f) || file_track(f) != file_track(g) || f->tags.disc != g->tags.disc) continue;
      char *other = dirname_of(g->path);
      int beside = other && dir && strcmp(dir, other) == 0;
      free(other);
      if (beside && same) whole = 1;
      if (beside && !same) clash = 1;
    }
    free(dir);
    if (part[i] < 0) part[i] = parts++;
    size[part[i]]++;
  }
  if (parts < 2 || !clash) whole = 1;
  for (int p = 0; st == MC_OK && p < parts && !whole; p++) whole = size[p] < 2;
  for (int i = 0; st == MC_OK && i < count && !whole; i++) {
    if (!part[i]) continue;
    size_t len = strlen(keys[at[i]]) + 16;
    char *key = malloc(len);
    if (!key) {
      st = MC_ERR_NOMEM;
      break;
    }
    snprintf(key, len, "%s\x1f%d", keys[at[i]], part[i]);
    free(keys[at[i]]);
    keys[at[i]] = key;
  }
  free(at);
  free(part);
  free(size);
  return st;
}

/* Builds the items into *out, which the caller publishes once complete. */
static mc_status group_files(mc_import *imp, item_list *out) {
  int n = imp->file_count;
  char **keys = calloc((size_t)n + 1, sizeof *keys);
  int *item_of = malloc(((size_t)n + 1) * sizeof *item_of);
  char **folders = calloc((size_t)n + 1, sizeof *folders);
  mc_status st = MC_ERR_NOMEM;
  if (!keys || !item_of || !folders) goto done;

  /* Key each file by album folder + album tag (or release id if there's no album tag).
   * Files with neither are singles. The folder keeps two copies of one album apart. */
  for (int i = 0; i < n; i++) {
    const mc_tags *t = &imp->files[i].tags;
    char *folder = folders[i] = album_folder(imp->files[i].path);
    if (!folder) goto done;
    if (t->album || t->mb_albumid) {
      const char *v = t->album ? t->album : t->mb_albumid;
      size_t len = strlen(folder) + strlen(v) + 5; /* "\x1f" "al:" and the NUL */
      if ((keys[i] = malloc(len))) {
        snprintf(keys[i], len, "%s\x1f%s:%s", folder, t->album ? "al" : "id", v);
        for (char *k = keys[i]; *k; k++) *k = (char)tolower((unsigned char)*k);
      }
    }
    item_of[i] = -1;
  }

  for (int i = 0; i < n; i++) {
    int first = keys[i] != NULL;
    for (int j = 0; j < i && first; j++) first = !keys[j] || strcmp(keys[i], keys[j]) != 0;
    if (first && split_namesakes(imp, keys, n, i) != MC_OK) goto done;
  }

  /* A file with neither, in the album folder of exactly one album, is that album's: an
   * album whose files are only partly tagged stays together. Not when the folder has two
   * albums or none (loose tracks saved together), nor to a lone file that is a single (its
   * album is its title), nor when it's tagged with another artist (a single saved beside
   * the album). item_of holds the album file each one joins, for now. */
  for (int i = 0; i < n; i++) {
    if (keys[i]) continue;
    const char *own = imp->files[i].tags.artist;
    int with = -1, members = 0;
    for (int j = 0; j < n && with != -2; j++) {
      if (!keys[j] || strcmp(folders[i], folders[j]) != 0) continue;
      if (with < 0) with = j;
      else if (strcmp(keys[with], keys[j]) != 0) with = -2;
      members++;
    }
    if (with < 0) continue;
    const mc_tags *t = &imp->files[with].tags;
    if (members == 1 && same_text(t->album, t->title)) continue;
    if (own && *own && !same_text(own, t->artist) && !same_text(own, t->album_artist)) continue;
    item_of[i] = with;
  }
  for (int i = 0; i < n; i++) {
    if (item_of[i] < 0) continue;
    if (!(keys[i] = mc_strdup(keys[item_of[i]]))) goto done;
    item_of[i] = -1;
  }

  /* A CD rip with no metadata ("01 unknown track.wav", ...): files with no tags at all and no
   * album to join, two or more in one album folder, every one numbered by its name and no
   * two of a folder with the same number, are one album (rip). A folder of untagged files
   * that aren't numbered so (downloads saved together) stays singles. item_of marks them: -2
   * a rip's file, -3 one whose folder can't be. */
  for (int i = 0; i < n; i++) {
    if (keys[i] || !untagged(&imp->files[i]) || !imp->files[i].name_track) continue;
    int count = 0, clash = 0;
    char *dir = dirname_of(imp->files[i].path);
    for (int j = 0; dir && j < n; j++) {
      if (keys[j] || !untagged(&imp->files[j]) || strcmp(folders[i], folders[j]) != 0) continue;
      if (!imp->files[j].name_track) {
        clash = 1; /* an unnumbered untagged file beside them */
        break;
      }
      count++;
      if (j != i && imp->files[j].name_track == imp->files[i].name_track) {
        char *other = dirname_of(imp->files[j].path);
        clash = !other || strcmp(dir, other) == 0;
        free(other);
        if (clash) break;
      }
    }
    free(dir);
    item_of[i] = count >= 2 && !clash ? -2 : -3;
  }
  for (int i = 0; i < n; i++) {
    if (item_of[i] != -2) continue;
    for (int j = 0; j < n; j++)
      if (item_of[j] == -3 && strcmp(folders[i], folders[j]) == 0) item_of[i] = -3;
  }
  int *rip = calloc((size_t)n + 1, sizeof *rip);
  if (!rip) goto done;
  for (int i = 0; i < n; i++) {
    if (item_of[i] == -2) {
      size_t len = strlen(folders[i]) + 5;
      if (!(keys[i] = malloc(len))) {
        free(rip);
        goto done;
      }
      snprintf(keys[i], len, "%s\x1frip", folders[i]);
      rip[i] = 1;
    }
    item_of[i] = -1;
  }

  for (int i = 0; i < n; i++) {
    if (item_of[i] >= 0) continue;
    char *folder = keys[i] ? album_folder(imp->files[i].path) : dirname_of(imp->files[i].path);
    item *it = add_item(out, keys[i] ? MC_IMPORT_ALBUM : MC_IMPORT_SINGLE, folder);
    free(folder);
    st = MC_ERR_NOMEM;
    if (!it) {
      free(rip);
      goto done;
    }
    int idx = out->count - 1;
    it->rip = rip[i];

    int members = 1;
    if (keys[i])
      for (int j = i + 1; j < n; j++) members += keys[j] && strcmp(keys[i], keys[j]) == 0;
    if (!(it->files = malloc((size_t)members * sizeof *it->files))) {
      free(it->folder);
      out->count--;
      free(rip);
      goto done;
    }
    for (int j = i; j < n && it->file_count < members; j++) {
      if (j == i || (keys[i] && keys[j] && strcmp(keys[i], keys[j]) == 0)) {
        it->files[it->file_count++] = j;
        item_of[j] = idx;
      }
    }
    sort_item_files(imp, it);

    const mc_tags *first = item_tags(imp, it, 0);
    /* A lone file whose album is named after the track is a single. */
    if (it->kind == MC_IMPORT_ALBUM && it->file_count == 1 && same_text(first->album, first->title))
      it->kind = MC_IMPORT_SINGLE;

    int same;
    if (it->kind == MC_IMPORT_SINGLE) {
      name_single(imp, it);
    } else if (it->rip) {
      name_rip(it);
    } else {
      const char *aa = common_tag(imp, it->files, it->file_count, offsetof(mc_tags, album_artist), &same);
      const char *a = common_tag(imp, it->files, it->file_count, offsetof(mc_tags, artist), &same);
      it->artist = mc_strdup(aa ? aa : same ? a : "Various Artists");
      it->album = mc_strdup(common_tag(imp, it->files, it->file_count, offsetof(mc_tags, album), &same));
    }
  }
  free(rip);
  st = MC_OK;

done:
  for (int i = 0; i < n; i++) {
    if (keys) free(keys[i]);
    if (folders) free(folders[i]);
  }
  free(keys);
  free(folders);
  free(item_of);
  return st;
}

/* The album an item looks like one disc of: its album tag without a disc suffix ("Title
 * Disc1"), or its album tag when its folder's name has one ("Title CD2"). Returns the title
 * (malloc'd) and sets *disc, or returns NULL. */
static char *disc_album(const item *it, int *disc) {
  size_t len;
  *disc = 0;
  if (it->kind != MC_IMPORT_ALBUM || !it->album || !it->folder) return NULL;
  if ((*disc = mc_disc_suffix(it->album, &len))) {
    char *title = malloc(len + 1);
    if (title) {
      memcpy(title, it->album, len);
      title[len] = '\0';
    }
    return title;
  }
  const char *sep = last_sep(it->folder);
  if ((*disc = mc_disc_suffix(sep ? sep + 1 : it->folder, &len))) return mc_strdup(it->album);
  return NULL;
}

/* Whether two items' folders are the same or side by side in one folder. */
static int side_by_side(const char *a, const char *b) {
  if (strcmp(a, b) == 0) return 1;
  const char *sa = last_sep(a), *sb = last_sep(b);
  return sa && sb && sa - a == sb - b && strncmp(a, b, (size_t)(sa - a)) == 0;
}

/* Marks the items that look like the discs of one album: the same title once the disc is
 * taken off, side by side, each a different disc. join_discs asks MusicBrainz about them. */
static void find_disc_sets(item_list *l) {
  char **titles = calloc((size_t)l->count + 1, sizeof *titles);
  if (!titles) return;
  for (int i = 0; i < l->count; i++) titles[i] = disc_album(&l->items[i], &l->items[i].disc);
  for (int i = 0; i < l->count; i++) {
    item *first = &l->items[i];
    if (!titles[i] || first->disc_set != -1) continue;
    int members = 1, clash = 0;
    for (int j = i + 1; j < l->count; j++) {
      item *other = &l->items[j];
      if (!titles[j] || other->disc_set != -1 || !same_text(titles[i], titles[j]) ||
          !side_by_side(first->folder, other->folder))
        continue;
      for (int k = i; k < j; k++) clash |= (k == i || l->items[k].disc_set == i) && l->items[k].disc == other->disc;
      other->disc_set = i;
      members++;
    }
    /* Two copies of a disc: leave them all apart (-2 until the end, so they stay out). */
    for (int j = i + 1; j < l->count && clash; j++)
      if (l->items[j].disc_set == i) l->items[j].disc_set = -2;
    if (members >= 2) first->disc_set = clash ? -2 : i;
  }
  for (int i = 0; i < l->count; i++) {
    if (l->items[i].disc_set == -2) l->items[i].disc_set = -1;
    free(titles[i]);
  }
  free(titles);
}

/* --- Classifying (tagger_internal.h) --- */

/* Whether the importer takes path as music: what scan_file() takes, outside a zip, as long as
 * it has audio. */
static int classify_file(mc_import *imp, const char *path) {
  if (!audio_format(path)) return 0;
  int64_t size = 0, mtime_ms = 0;
  if (mc_file_info(path, &size, &mtime_ms) != MC_OK || mc_file_too_big(size)) return 0;
  if (imp->file_count == imp->file_cap) {
    int cap = imp->file_cap ? imp->file_cap * 2 : 256;
    file_entry *grown = realloc(imp->files, (size_t)cap * sizeof *grown);
    if (!grown) return -1;
    imp->files = grown;
    imp->file_cap = cap;
  }
  file_entry *f = &imp->files[imp->file_count];
  memset(f, 0, sizeof *f);
  if (mc_tags_read(path, &f->tags) != MC_OK) return 0;
  /* TagLib reads tags from what has none of the audio (a text file named .mp3, say), which an
   * import would take and fail to play: music has audio properties too. */
  if (f->tags.sample_rate <= 0 && f->tags.duration_ms <= 0) {
    mc_tags_clear(&f->tags);
    return 0;
  }
  if (!(f->path = mc_strdup(path))) {
    mc_tags_clear(&f->tags);
    return -1;
  }
  f->size = size;
  f->mtime_ms = mtime_ms;
  guess_names(f);
  imp->file_count++;
  return 1;
}

mc_status mc_import_classify(const char *const *paths, int count, int (*stopping)(void *user), void *user,
                             int *music, mc_music_release **releases, int *release_count) {
  *releases = NULL;
  *release_count = 0;
  mc_import imp;
  memset(&imp, 0, sizeof imp);
  item_list l = {0};
  mc_status st = MC_OK;
  for (int i = 0; i < count && st == MC_OK; i++) {
    if (stopping && stopping(user)) st = MC_ERR_CANCELLED;
    int got = st == MC_OK ? classify_file(&imp, paths[i]) : 0;
    if (got < 0) st = MC_ERR_NOMEM;
    music[i] = got > 0;
  }
  if (st == MC_OK && imp.file_count) {
    if (imp.file_count > 1) qsort(imp.files, (size_t)imp.file_count, sizeof *imp.files, compare_paths);
    st = group_files(&imp, &l);
  }
  if (st == MC_OK && l.count) {
    find_disc_sets(&l);
    mc_music_release *out = calloc((size_t)l.count, sizeof *out);
    if (!out) st = MC_ERR_NOMEM;
    int n = 0, *slot = out ? malloc((size_t)l.count * sizeof *slot) : NULL;
    if (out && !slot) st = MC_ERR_NOMEM;
    for (int i = 0; st == MC_OK && i < l.count; i++) {
      const item *it = &l.items[i];
      /* A disc of a set counts with the set's first. */
      if (it->disc_set >= 0 && it->disc_set != i) {
        slot[i] = slot[it->disc_set];
        out[slot[i]].file_count += it->file_count;
        continue;
      }
      slot[i] = n;
      mc_music_release *r = &out[n++];
      r->folder = mc_strdup(it->folder);
      r->artist = it->artist ? mc_strdup(it->artist) : NULL;
      r->album = it->album ? mc_strdup(it->album) : NULL;
      r->file_count = it->file_count;
      if (!r->folder) st = MC_ERR_NOMEM;
    }
    free(slot);
    if (st == MC_OK) {
      *releases = out;
      *release_count = n;
    } else if (out) {
      for (int i = 0; i < n; i++) {
        free(out[i].folder);
        free(out[i].artist);
        free(out[i].album);
      }
      free(out);
    }
  }
  for (int i = 0; i < l.count; i++) {
    free(l.items[i].folder);
    free(l.items[i].artist);
    free(l.items[i].album);
    free(l.items[i].files);
  }
  free(l.items);
  for (int i = 0; i < imp.file_count; i++) file_entry_clear(&imp.files[i]);
  free(imp.files);
  return st;
}

/* --- Matching --- */

static void candidate_clear(candidate *c) {
  mb_release_clear(&c->rel);
  free(c->map);
  free(c->album);
  free(c->artist);
}

/* Remembers the album title and artist a candidate's distance was scored with. */
static void scored_with(candidate *c, const char *album, const char *artist) {
  free(c->album);
  free(c->artist);
  c->album = mc_strdup(album);
  c->artist = mc_strdup(artist);
}

static void candidates_free(candidate *c, int n) {
  for (int i = 0; i < n; i++) candidate_clear(&c[i]);
  free(c);
}

/* --- The "Existing tags" match (mc_import_match.existing_tags) --- */

/* Whether the item's "Existing tags" match is for the files it has now. */
static int own_valid(const item *it) {
  return it->own_n > 0 && it->own_n == it->file_count &&
         memcmp(it->own_files, it->files, (size_t)it->file_count * sizeof *it->files) == 0;
}

/* The candidate a core match index names (OWN_MATCH: "Existing tags"), or NULL. */
static candidate *cand_of(item *it, int match) {
  if (match == OWN_MATCH) return own_valid(it) ? &it->own : NULL;
  return match >= 0 && match < it->cand_count ? &it->cands[match] : NULL;
}

/* A match index as the frontends have it (mc_import_item.matches, where "Existing tags" is
 * listed among the candidates at own_pos) as a core one, or NO_MATCH. Lock held. */
static int core_match(const item *it, int match) {
  if (own_valid(it)) {
    if (match == it->own_pos) return OWN_MATCH;
    if (match > it->own_pos) match--;
  }
  return match >= 0 && match < it->cand_count ? match : NO_MATCH;
}

/* The other way: where a core match index is listed, or -1. */
static int public_match(const item *it, int match) {
  if (!own_valid(it)) return match >= 0 && match < it->cand_count ? match : -1;
  if (match == OWN_MATCH) return it->own_pos;
  if (match < 0 || match >= it->cand_count) return -1;
  return match >= it->own_pos ? match + 1 : match;
}

/* Lists "Existing tags" after the candidates that score at least as well. Lock held. */
static void place_own(item *it) {
  int pos = 0;
  while (pos < it->cand_count && it->cands[pos].distance <= it->own.distance + 1e-9) pos++;
  it->own_pos = pos;
}

/* Half the confidence for every file on a track: 50% when each has its number, so a real
 * release that fits beats it, but one that doesn't fit doesn't. */
static void score_own(item *it) {
  candidate *c = &it->own;
  int placed = 0;
  for (int i = 0; i < it->own_n; i++) placed += c->map[i] >= 0;
  c->distance = 1.0 - 0.5 * (it->own_n ? (double)placed / it->own_n : 0.0);
  c->missing = c->rel.track_count - placed;
  c->extra = it->own_n - placed;
}

static void clear_own(item *it) {
  candidate_clear(&it->own);
  memset(&it->own, 0, sizeof it->own);
  free(it->own_files);
  it->own_files = NULL;
  it->own_n = it->own_pos = 0;
}

static const mc_tags *item_tags(mc_import *imp, const item *it, int i);
static int file_track(const file_entry *f);
static char *as_is_artist(mc_import *imp, const item *it, const mc_tags **by);

/* A track number too big to be one ("2020"): not one to make that many tracks for. */
#define OWN_MAX_TRACK 199

/* Makes the item's "Existing tags" match: its album and artist as the files have them, and
 * for each disc as many tracks as the highest number on it (or as it has files, if that's
 * more), each file on the track of its number (from its tags or its name) unless another
 * file has it. Files with none, or whose number is taken, are left for the user to place.
 * Only for an album. Lock held. */
static void build_own(mc_import *imp, item *it) {
  clear_own(it);
  int n = it->file_count;
  if (it->kind != MC_IMPORT_ALBUM || n == 0) return;
  int discs = 1;
  for (int i = 0; i < n; i++) {
    int d = item_tags(imp, it, i)->disc;
    if (d > discs && d < 100) discs = d;
  }
  int *size = calloc((size_t)discs + 1, sizeof *size), *start = calloc((size_t)discs + 2, sizeof *start);
  int *map = malloc((size_t)n * sizeof *map), *files = malloc((size_t)n * sizeof *files);
  candidate *c = &it->own;
  if (!size || !start || !map || !files) goto fail;
  int *count = start; /* files per disc first, then where each disc's tracks start */
  for (int i = 0; i < n; i++) {
    int d = item_tags(imp, it, i)->disc;
    if (d < 1 || d > discs) d = 1;
    int t = file_track(&imp->files[it->files[i]]);
    if (t > 0 && t <= OWN_MAX_TRACK && t > size[d]) size[d] = t;
    count[d]++;
  }
  int total = 0;
  for (int d = 1; d <= discs; d++) {
    if (count[d] > size[d]) size[d] = count[d];
    start[d] = total;
    total += size[d];
  }
  if (!(c->rel.tracks = calloc((size_t)total + 1, sizeof *c->rel.tracks))) goto fail;
  c->rel.track_count = total;
  for (int d = 1; d <= discs; d++)
    for (int k = 0; k < size[d]; k++) {
      c->rel.tracks[start[d] + k].disc = d;
      c->rel.tracks[start[d] + k].number = k + 1;
    }
  for (int i = 0; i < n; i++) {
    int d = item_tags(imp, it, i)->disc;
    if (d < 1 || d > discs) d = 1;
    int t = file_track(&imp->files[it->files[i]]);
    map[i] = -1;
    if (t < 1 || t > size[d]) continue;
    int j = start[d] + t - 1, taken = 0;
    for (int k = 0; k < i && !taken; k++) taken = map[k] == j;
    if (!taken) map[i] = j;
  }
  c->rel.title = mc_strdup(it->album);
  const mc_tags *by;
  c->rel.artist = as_is_artist(imp, it, &by);
  if (!c->rel.artist) c->rel.artist = mc_strdup(it->artist);
  c->rel.disc_total = discs;
  c->weak = 1;
  c->map = map;
  memcpy(files, it->files, (size_t)n * sizeof *files);
  it->own_files = files;
  it->own_n = n;
  score_own(it);
  place_own(it);
  free(size);
  free(start);
  return;
fail:
  free(size);
  free(start);
  free(map);
  free(files);
  clear_own(it);
}

/* Makes "Existing tags" again if the item's files changed since, for an album in review.
 * Returns nonzero if it did. Lock held. */
static int refresh_own(mc_import *imp, item *it) {
  if (it->kind != MC_IMPORT_ALBUM || it->state != MC_IMPORT_REVIEW || own_valid(it)) return 0;
  build_own(imp, it);
  return 1;
}

/* Best first. Ties go to the earliest original release, so a remaster or a compilation
 * appearance of the same song doesn't win over the original. */
static int compare_candidates(const void *a, const void *b) {
  const candidate *ca = a, *cb = b;
  if (ca->distance < cb->distance - 1e-6) return -1;
  if (ca->distance > cb->distance + 1e-6) return 1;
  int ya = ca->rel.original_year ? ca->rel.original_year : 9999;
  int yb = cb->rel.original_year ? cb->rel.original_year : 9999;
  return (ya > yb) - (ya < yb);
}

typedef struct cand_list {
  candidate *c;
  int n, cap;
  mc_status net; /* first error, a network one before others, for the "why are there no candidates" message */
  char why[160]; /* and what it was, if MC_ERR_NET (mb_call) */
  mb_call call;  /* for every lookup filling the list */
} cand_list;

/* An empty list whose lookups give up once the session is cancelled. */
static cand_list cand_list_for(mc_import *imp) {
  cand_list l = {0};
  l.call.cancel = &imp->http_cancel;
  l.call.slow = set_slow;
  l.call.slow_user = imp;
  return l;
}

static candidate *cand_push(cand_list *l) {
  if (l->n == l->cap) {
    int cap = l->cap ? l->cap * 2 : 8;
    candidate *grown = realloc(l->c, (size_t)cap * sizeof *grown);
    if (!grown) return NULL;
    l->c = grown;
    l->cap = cap;
  }
  candidate *c = &l->c[l->n++];
  memset(c, 0, sizeof *c);
  return c;
}

static void note_error(cand_list *l, mc_status st) {
  if (st == MC_OK || st == MC_ERR_NOT_FOUND || l->net == MC_ERR_NET) return;
  /* An id in the tags that isn't one mustn't hide that MusicBrainz couldn't be reached. */
  if (l->net != MC_OK && st != MC_ERR_NET) return;
  l->net = st;
  if (st == MC_ERR_NET) snprintf(l->why, sizeof l->why, "%s", l->call.why);
}

static int have_release(const cand_list *l, const char *id) {
  for (int i = 0; i < l->n; i++)
    if (!l->c[i].from_recording && strcmp(l->c[i].rel.id, id) == 0) return 1;
  return 0;
}

static int have_recording(const cand_list *l, const char *id) {
  for (int i = 0; i < l->n; i++)
    if (l->c[i].from_recording && strcmp(l->c[i].rel.tracks[0].recording_id, id) == 0) return 1;
  return 0;
}

static void add_release(mc_import *imp, const item *it, const mc_tags *tags, const char *artist,
                        const char *album, const char *id, cand_list *l) {
  if (have_release(l, id) || cancelled(imp)) return;
  mb_release rel;
  mc_status st = mb_lookup_release(id, &rel, &l->call);
  note_error(l, st);
  if (st != MC_OK) return;
  candidate *c = cand_push(l);
  int *map = malloc((size_t)it->file_count * sizeof *map);
  mc_release_score score;
  if (!c || !map ||
      mc_score_release(&rel, tags, it->file_count, album, artist, map, &score) != MC_OK) {
    if (c) l->n--;
    free(map);
    mb_release_clear(&rel);
    return;
  }
  c->rel = rel;
  c->map = map;
  c->distance = score.distance;
  c->missing = score.missing;
  c->extra = score.extra;
  c->weak = score.weak;
  scored_with(c, album, artist);
}

static void add_recording(mb_release *rel, const mc_tags *file, cand_list *l) {
  candidate *c = NULL;
  int *map = NULL;
  if (rel->track_count != 1 || have_recording(l, rel->tracks[0].recording_id) ||
      !(map = malloc(sizeof *map)) || !(c = cand_push(l))) {
    free(map);
    mb_release_clear(rel);
    return;
  }
  map[0] = 0;
  c->rel = *rel;
  c->from_recording = 1;
  c->map = map;
  c->distance = mc_score_recording(rel, file);
  c->weak = mc_recording_weak(rel, file);
}

static void search_releases(mc_import *imp, const item *it, const mc_tags *tags,
                            const char *artist, const char *album, cand_list *l) {
  /* Files already tagged with one release: look that up first. */
  const char *tagged = tags[0].mb_albumid;
  for (int i = 1; i < it->file_count && tagged; i++)
    if (!tags[i].mb_albumid || strcmp(tags[i].mb_albumid, tagged) != 0) tagged = NULL;
  if (tagged) add_release(imp, it, tags, artist, album, tagged, l);

  if (album && !cancelled(imp)) {
    char ids[RELEASE_LOOKUPS][MC_UID_STRLEN];
    int n = 0;
    const char *search_artist = artist && mc_string_distance(artist, "Various Artists") != 0.0 ? artist : NULL;
    mc_status st = mb_search_releases(search_artist, album, it->file_count, ids, RELEASE_LOOKUPS, &n,
                                      &l->call);
    note_error(l, st);
    for (int i = 0; i < n; i++) add_release(imp, it, tags, artist, album, ids[i], l);
  }
}

static void search_recordings(mc_import *imp, const mc_tags *file, const char *artist,
                              const char *title, cand_list *l) {
  mb_release rel;
  if (file->mb_trackid && !cancelled(imp)) {
    mc_status st = mb_lookup_recording(file->mb_trackid, &rel, &l->call);
    note_error(l, st);
    if (st == MC_OK) add_recording(&rel, file, l);
  }
  if (title && !cancelled(imp)) {
    mb_release found[RECORDING_RESULTS];
    int n = 0;
    mc_status st = mb_search_recordings(artist, title, found, RECORDING_RESULTS, &n, &l->call);
    note_error(l, st);
    for (int i = 0; i < n; i++) add_recording(&found[i], file, l);
  }
}

static int should_accept(const item *it, const candidate *c, double threshold) {
  if (1.0 - c->distance < threshold) return 0;
  /* A rip has only its folder's name and its files' lengths to go by: the user decides. */
  if (it->rip || it->known) return 0;
  /* Never one that too little agrees with, however it scores: a common title with a length
   * that fits, an artist of the same name, placeholders ("Unknown Artist", "Track 01"), or
   * an album whose tracks disagree. */
  if (c->weak) return 0;
  if (c->from_recording) return 1;
  /* Never auto-accept a partial match: missing tracks or files that would be left out. */
  return c->missing == 0 && c->extra == 0;
}

/* --- Extended search ---
 *
 * For albums the normal search can't place, typically because the album artist tag names
 * a label or circle ("SHARPNELSOUND") rather than the artist: searches MusicBrainz again
 * with other keys from the files and the folder name (search_keys.h). Every release
 * candidate, the normal search's too and whether or not the extended search runs, is
 * scored with whichever of those keys fits it best. */

/* Whether the candidates (sorted) are poor enough to search more widely by default. Albums
 * and one-file items both get it: a lone file may be a whole release, such as a DJ mix. */
static int poor_match(const mc_import *imp, const item *it, const cand_list *l) {
  if (l->n == 0) return 1;
  return !should_accept(it, &l->c[0], imp->threshold) && 1.0 - l->c[0].distance < POOR_CONFIDENCE;
}

static int known_release(const item *also, const cand_list *l, const char *id) {
  if (have_release(l, id)) return 1;
  for (int i = 0; also && i < also->cand_count; i++)
    if (!also->cands[i].from_recording && strcmp(also->cands[i].rel.id, id) == 0) return 1;
  return 0;
}

/* Rescores a release candidate, its files on the tracks they're on (where the user may have
 * put them), with the best fitting album title and artist among the item's own and the
 * keys'. */
static void rescore(const item *it, const mc_tags *tags, const mc_search_keys *k, candidate *c) {
  if (c->from_recording) return;
  const char *albums[3] = {it->album, k->album, k->folder_album};
  const char *artists[2 + MC_KEYS_MAX] = {it->artist, k->various ? "Various Artists" : NULL};
  for (int i = 0; i < k->artist_count; i++) artists[2 + i] = k->artists[i];
  for (int a = 0; a < 3; a++) {
    if (!albums[a] || (a && same_text(albums[a], albums[0]))) continue;
    for (int r = 0; r < 2 + k->artist_count; r++) {
      if (!artists[r]) continue;
      mc_release_score score;
      if (mc_score_release_map(&c->rel, tags, it->file_count, albums[a], artists[r], c->map, &score) == MC_OK &&
          score.distance < c->distance) {
        c->distance = score.distance;
        c->weak = score.weak;
        scored_with(c, albums[a], artists[r]);
      }
    }
  }
}

/* Scores a candidate again from its map as it is now, after mc_import_assign changed it:
 * the pairs it has, scored with the album title and artist it was scored with before. */
static void rescore_map(mc_import *imp, const item *it, candidate *c) {
  mc_tags *tags = malloc(((size_t)it->file_count + 1) * sizeof *tags);
  if (!tags) return;
  for (int i = 0; i < it->file_count; i++) tags[i] = match_tags(imp, it->files[i]);
  if (c->from_recording) {
    c->distance = 1.0;
    c->weak = 1;
    for (int i = 0; i < it->file_count; i++)
      if (c->map[i] == 0) {
        c->distance = mc_score_recording(&c->rel, &tags[i]);
        c->weak = mc_recording_weak(&c->rel, &tags[i]);
      }
  } else {
    mc_release_score score;
    if (mc_score_release_map(&c->rel, tags, it->file_count, c->album, c->artist, c->map, &score) == MC_OK) {
      c->distance = score.distance;
      c->missing = score.missing;
      c->extra = score.extra;
      c->weak = score.weak;
    }
  }
  free(tags);
}

static int any_accepted(const mc_import *imp, const item *it, const cand_list *l) {
  for (int i = 0; i < l->n; i++)
    if (should_accept(it, &l->c[i], imp->threshold)) return 1;
  return 0;
}

typedef struct wide_query {
  mb_release_query q;
  int lookups; /* how many of its hits to look up, at most */
} wide_query;

/* Runs the extended search's queries, most specific first, into l (skipping releases in l
 * or in also's candidates), until the budget is spent or a candidate would be accepted.
 * searched_artist is the artist the normal search used, if any. Returns nonzero if it ran
 * to the end, zero if it was cancelled or lost the network. */
static int wide_search(mc_import *imp, const item *it, const mc_tags *tags, const mc_search_keys *k,
                       const char *searched_artist, cand_list *l, const item *also) {
  wide_query plan[6];
  int np = 0;
  const char *const *labels = (const char *const *)k->labels;
  if (k->catno_count)
    plan[np++] = (wide_query){{.catnos = (const char *const *)k->catnos, .catno_count = k->catno_count}, 3};
  if (k->album) {
    if (k->artist_count && !same_text(k->artists[0], searched_artist))
      plan[np++] = (wide_query){{.album = k->album, .artist = k->artists[0]}, 2};
    if (k->label_count)
      plan[np++] = (wide_query){{.album = k->album, .labels = labels, .label_count = k->label_count}, 2};
    if (searched_artist) plan[np++] = (wide_query){{.album = k->album}, 2};
    if (k->artist_count > 1) plan[np++] = (wide_query){{.album = k->album, .artist = k->artists[1]}, 2};
  }
  if (k->folder_album) plan[np++] = (wide_query){{.album = k->folder_album}, 2};

  int searches = 0, lookups = 0;
  for (int i = 0; i < np && searches < WIDE_SEARCHES && lookups < WIDE_LOOKUPS; i++) {
    if (cancelled(imp)) return 0;
    char ids[8][MC_UID_STRLEN];
    int n = 0;
    mc_status st = mb_search_releases_by(&plan[i].q, it->file_count, ids, 8, &n, &l->call);
    searches++;
    note_error(l, st);
    if (st == MC_ERR_NET) return 0;
    for (int j = 0, taken = 0; j < n && taken < plan[i].lookups && lookups < WIDE_LOOKUPS; j++) {
      if (known_release(also, l, ids[j])) continue;
      int before = l->n;
      add_release(imp, it, tags, it->artist, it->album, ids[j], l);
      lookups++;
      taken++;
      if (l->n > before) rescore(it, tags, k, &l->c[l->n - 1]);
      if (cancelled(imp) || l->net == MC_ERR_NET) return 0;
    }
    if (any_accepted(imp, it, l)) break;
  }
  return 1;
}

static void item_keys(mc_import *imp, const item *it, const mc_tags *tags, mc_search_keys *k) {
  const char **paths = malloc((size_t)it->file_count * sizeof *paths);
  for (int i = 0; paths && i < it->file_count; i++) paths[i] = imp->files[it->files[i]].path;
  /* A single's album is its title; the release it may be is in its album tag. */
  const char *album = it->kind == MC_IMPORT_SINGLE ? tags[0].album : it->album;
  mc_search_keys_build(it->folder, tags, paths, it->file_count, album, it->artist, k);
  free(paths);
  /* A loose track's folder is often just where it was saved ("Downloads"): its name is a
   * release title only if it looks like one, "Artist - Title" or with a catalogue number. */
  if (it->kind == MC_IMPORT_SINGLE && !album && it->folder) {
    const char *sep = last_sep(it->folder);
    mc_folder_name fn;
    mc_folder_name_parse(sep ? sep + 1 : it->folder, &fn);
    if (!fn.prefix && !fn.paren && !fn.catno_count) {
      free(k->album);
      k->album = NULL;
    }
    mc_folder_name_clear(&fn);
  }
}

static const char *searched_artist(const item *it) {
  return it->artist && mc_string_distance(it->artist, "Various Artists") != 0.0 ? it->artist : NULL;
}

/* Rescores the normal search's candidates in l with the item's keys, so an album artist
 * tag naming a label ("Label (Artist)") doesn't hold back the right release, then runs the
 * extended search if they're still poor and may_search. Returns nonzero if the extended
 * search ran to the end. */
static int widen(mc_import *imp, const item *it, const mc_tags *tags, cand_list *l,
                 int may_search) {
  mc_search_keys k;
  item_keys(imp, it, tags, &k);
  for (int i = 0; i < l->n; i++) rescore(it, tags, &k, &l->c[i]);
  if (l->n > 1) qsort(l->c, (size_t)l->n, sizeof *l->c, compare_candidates);
  int done = 0;
  if (may_search && poor_match(imp, it, l)) {
    done = wide_search(imp, it, tags, &k, searched_artist(it), l, NULL); /* rescores its own */
    if (l->n > 1) qsort(l->c, (size_t)l->n, sizeof *l->c, compare_candidates);
  }
  mc_search_keys_clear(&k);
  return done;
}

/* The user asked for an extended search: its candidates join the item's, never accepted
 * by themselves. Returns nonzero if it found nothing because of a network error. */
static int widen_item(mc_import *imp, int idx) {
  item *it = &imp->items[idx];
  set_state(imp, idx, MC_IMPORT_MATCHING, NULL);
  mc_tags *tags = malloc((size_t)it->file_count * sizeof *tags);
  double *dist = malloc(((size_t)it->cand_count + 1) * sizeof *dist);
  candidate *with = calloc((size_t)it->cand_count + 1, sizeof *with); /* what rescore chose */
  if (!tags || !dist || !with) {
    free(tags);
    free(dist);
    free(with);
    set_review(imp, idx, NULL);
    return 0;
  }
  for (int i = 0; i < it->file_count; i++) tags[i] = match_tags(imp, it->files[i]);

  /* Only this thread changes an item's candidates, so it can read them without the lock. */
  mc_search_keys k;
  item_keys(imp, it, tags, &k);
  cand_list l = cand_list_for(imp);
  int done = wide_search(imp, it, tags, &k, searched_artist(it), &l, it);
  for (int i = 0; i < it->cand_count; i++) {
    candidate c = it->cands[i];
    c.album = c.artist = NULL; /* the item's own, until the lock is held */
    rescore(it, tags, &k, &c);
    dist[i] = c.distance;
    with[i].album = c.album;
    with[i].artist = c.artist;
    with[i].weak = c.weak;
  }
  mc_search_keys_clear(&k);
  free(tags);

  mc_mutex_lock(&imp->lock);
  const candidate *was = it->chosen >= 0 && it->chosen < it->cand_count ? &it->cands[it->chosen] : NULL;
  char *chosen_id = was ? mc_strdup(was->rel.id) : NULL;
  int chosen_rec = was ? was->from_recording : 0;
  for (int i = 0; i < it->cand_count; i++) {
    it->cands[i].distance = dist[i];
    if (!with[i].album && !with[i].artist) continue; /* rescore kept the old score */
    free(it->cands[i].album);
    free(it->cands[i].artist);
    it->cands[i].album = with[i].album;
    it->cands[i].artist = with[i].artist;
    it->cands[i].weak = with[i].weak;
  }
  free(with);
  candidate *grown = l.n ? realloc(it->cands, (size_t)(it->cand_count + l.n) * sizeof *grown) : it->cands;
  if (grown) {
    memcpy(grown + it->cand_count, l.c, (size_t)l.n * sizeof *l.c);
    it->cands = grown;
    it->cand_count += l.n;
    free(l.c);
  } else {
    candidates_free(l.c, l.n);
  }
  if (it->cand_count > 1) qsort(it->cands, (size_t)it->cand_count, sizeof *it->cands, compare_candidates);
  place_own(it);
  if (chosen_id) {
    for (int i = 0; i < it->cand_count; i++)
      if (it->cands[i].from_recording == chosen_rec && it->cands[i].rel.id &&
          strcmp(it->cands[i].rel.id, chosen_id) == 0)
        it->chosen = i;
  }
  it->searched_wider = done;
  int none = it->cand_count == 0;
  mc_mutex_unlock(&imp->lock);
  free(chosen_id);
  free(dist);

  set_state(imp, idx, MC_IMPORT_REVIEW, none ? mc_str(MC_STR_IMPORT_ERROR_NO_MATCHES) : NULL);
  return !done && l.net == MC_ERR_NET;
}

static void write_item(mc_import *imp, mc_library *lib, int idx, int match);
static int defer_for_discs(mc_import *imp, int idx);

static void probe(mc_import *imp);

/* --- Trace (KITHSONG_TAGGER_TRACE, see musicbrainz.h) --- */

static void trace_length(int ms, char *out, size_t n) {
  if (ms > 0) snprintf(out, n, "%d:%02d", ms / 60000, ms / 1000 % 60);
  else snprintf(out, n, "?:??");
}

static void trace_item(const item *it, int idx, const mc_tags *tags, const char *artist,
                       const char *title) {
  if (!mb_tracing()) return;
  mb_trace("=== item %d: %s, %d file%s, folder \"%s\"", idx,
           it->kind == MC_IMPORT_ALBUM ? "album" : "single", it->file_count,
           it->file_count == 1 ? "" : "s", it->folder ? it->folder : "");
  mb_trace("    searching artist \"%s\", %s \"%s\"", artist ? artist : "", it->kind == MC_IMPORT_ALBUM ? "album" : "title",
           title ? title : "");
  for (int i = 0; i < it->file_count; i++) {
    const mc_tags *t = &tags[i];
    char len[16];
    trace_length(t->duration_ms, len, sizeof len);
    mb_trace("    file %d: %d.%02d \"%s\" by \"%s\" (%s) album \"%s\" / \"%s\"%s%s%s%s", i, t->disc,
             t->track, t->title ? t->title : "", t->artist ? t->artist : "", len,
             t->album ? t->album : "", t->album_artist ? t->album_artist : "",
             t->mb_albumid ? " release " : "", t->mb_albumid ? t->mb_albumid : "",
             t->catalog ? " cat " : "", t->catalog ? t->catalog : "");
  }
}

#define TRACE_CANDIDATES 8

static void trace_candidates(const item *it, const mc_tags *tags, const cand_list *l, int wide,
                             const char *decision) {
  if (!mb_tracing()) return;
  mb_trace("    %d candidate%s%s", l->n, l->n == 1 ? "" : "s", wide ? " (after the extended search)" : "");
  for (int c = 0; c < l->n && c < TRACE_CANDIDATES; c++) {
    const candidate *k = &l->c[c];
    const mb_release *r = &k->rel;
    mb_trace("    #%d %5.1f%% %s \"%s\" by \"%s\" %d %s %s %s, %d tracks, missing %d, extra %d, id %s%s%s%s%s",
             c + 1, (1.0 - k->distance) * 100, k->from_recording ? "recording on" : "release",
             r->title ? r->title : "", r->artist ? r->artist : "", r->year,
             r->country ? r->country : "-", r->format ? r->format : "-",
             r->release_type ? r->release_type : "-", r->track_count, k->missing, k->extra,
             r->id ? r->id : "", k->album || k->artist ? ", scored as \"" : "", k->artist ? k->artist : "",
             k->album || k->artist ? "\" - \"" : "", k->album ? k->album : "");
    if (c > 0 || !k->map) continue;
    /* How the best one paired the files with its tracks. */
    for (int i = 0; i < it->file_count; i++) {
      char flen[16], tlen[16];
      trace_length(tags[i].duration_ms, flen, sizeof flen);
      int t = k->map[i];
      if (t < 0 || t >= r->track_count) {
        mb_trace("         file %d \"%s\" (%s) -> no track", i, tags[i].title ? tags[i].title : "", flen);
        continue;
      }
      const mb_track *tr = &r->tracks[t];
      trace_length(tr->length_ms, tlen, sizeof tlen);
      mb_trace("         file %d \"%s\" (%s) -> %d.%02d \"%s\" by \"%s\" (%s)", i,
               tags[i].title ? tags[i].title : "", flen, tr->disc, tr->number, tr->title ? tr->title : "",
               tr->artist ? tr->artist : "", tlen);
    }
  }
  if (l->n > TRACE_CANDIDATES) mb_trace("    ... and %d more", l->n - TRACE_CANDIDATES);
  if (l->net != MC_OK) mb_trace("    network error %d: %s", (int)l->net, l->why);
  mb_trace("    -> %s", decision);
}

/* Finds and scores candidates for an item. artist/title override the item's own tags (a
 * search the user typed); such results are never auto-accepted. Returns nonzero if nothing
 * was found because a request failed with a network error. */
static int match_item(mc_import *imp, mc_library *lib, int idx, const char *artist,
                       const char *title) {
  item *it = &imp->items[idx];
  int manual = artist || title;
  if (!manual) {
    artist = it->artist;
    /* A rip named only by a folder like "rip" has nothing to search for (name_rip). */
    title = it->rip_untitled ? NULL : it->album;
  }
  set_state(imp, idx, MC_IMPORT_MATCHING, NULL);

  mc_tags *tags = malloc((size_t)it->file_count * sizeof *tags);
  if (!tags) {
    set_state(imp, idx, MC_IMPORT_FAILED, mc_str(MC_STR_IMPORT_ERROR_NOMEM));
    return 0;
  }
  for (int i = 0; i < it->file_count; i++) tags[i] = match_tags(imp, it->files[i]);
  trace_item(it, idx, tags, artist, title);

  /* For a single, score against the search terms where the tags have nothing (a title
   * guessed from the file name) or the user typed something else. */
  mc_tags scored = tags[0];
  if (it->kind == MC_IMPORT_SINGLE) {
    if (artist && *artist && (manual || !scored.artist)) scored.artist = (char *)artist;
    if (title && *title && (manual || !scored.title)) scored.title = (char *)title;
  }

  cand_list l = cand_list_for(imp);
  int wide = 0;
  if (it->kind == MC_IMPORT_ALBUM) {
    search_releases(imp, it, tags, artist, title, &l);
    /* A lone file could also be one track off a release: offer it as a single too. */
    if (it->file_count == 1) search_recordings(imp, &tags[0], tags[0].artist, tags[0].title, &l);
  } else {
    search_recordings(imp, &scored, artist, title, &l);
  }
  if (l.n > 1) qsort(l.c, (size_t)l.n, sizeof *l.c, compare_candidates);
  /* Score with the keys' artists and titles too, and if that's still nothing good, search
   * more widely before deciding. A lookup that failed even after its retries (musicbrainz.c)
   * doesn't stop that, unless MusicBrainz can't be reached: the release it would have found
   * may turn up another way, by catalogue number say. */
  int reachable = 1;
  if (l.net == MC_ERR_NET) {
    probe(imp);
    reachable = !mc_import_offline(imp);
  }
  if (!manual && !it->rip_untitled && !wants_as_is(imp, idx)) wide = widen(imp, it, tags, &l, reachable);

  int unreachable = l.n == 0 && l.net == MC_ERR_NET;
  const char *why = l.n == 0 && !unreachable ? mc_str(MC_STR_IMPORT_ERROR_NO_MATCHES) : NULL;
  int accept = !manual && l.n > 0 && !wants_as_is(imp, idx) && should_accept(it, &l.c[0], imp->threshold);
  if (mb_tracing()) {
    char decision[160];
    if (accept) snprintf(decision, sizeof decision, "accepted #1");
    else if (unreachable) snprintf(decision, sizeof decision, "review: couldn't reach MusicBrainz");
    else if (manual) snprintf(decision, sizeof decision, "review: the user's own search");
    else if (l.n == 0) snprintf(decision, sizeof decision, "review: no candidates");
    else
      snprintf(decision, sizeof decision, "review: #1 is %.1f%% (threshold %.0f%%)%s", (1.0 - l.c[0].distance) * 100,
               imp->threshold * 100,
               it->rip ? ", and a rip with no tags is never accepted"
               : it->known ? ", and some of its files are in the library already"
               : l.c[0].missing || l.c[0].extra ? ", and partial matches are never accepted"
               : l.c[0].weak ? ", and too little agrees to accept it by itself"
                                                              : "");
    trace_candidates(it, tags, &l, wide, decision);
  }
  free(tags);

  mc_mutex_lock(&imp->lock);
  candidates_free(it->cands, it->cand_count);
  it->cands = l.c;
  it->cand_count = l.n;
  it->searched_wider = wide;
  place_own(it);
  mc_mutex_unlock(&imp->lock);

  if (accept) write_item(imp, lib, idx, 0);
  else if (unreachable) set_unreachable(imp, idx, l.why);
  /* Some discs of a release whose others may be still to come: not for the user yet. */
  else if (manual || wants_as_is(imp, idx) || !defer_for_discs(imp, idx)) set_review(imp, idx, why);
  else mb_trace("    -> not yet: held for its other discs, or joined to a held one");
  return unreachable;
}

/* --- Writing --- */

static int disc_track_total(const mb_release *rel, int disc) {
  int n = 0;
  for (int i = 0; i < rel->track_count; i++) n += rel->tracks[i].disc == disc;
  return n;
}

/* The index of track want in rel's tracklist: by release track id, else the first with its
 * recording; -1 if it isn't there. */
static int release_track_of(const mb_release *rel, const mb_track *want) {
  for (int i = 0; want->id && i < rel->track_count; i++)
    if (rel->tracks[i].id && strcmp(rel->tracks[i].id, want->id) == 0) return i;
  for (int i = 0; want->recording_id && i < rel->track_count; i++)
    if (rel->tracks[i].recording_id && strcmp(rel->tracks[i].recording_id, want->recording_id) == 0)
      return i;
  return -1;
}

/* A recording found on its own (a candidate from_recording) is credited to one of its
 * releases (see mb_search_recordings). Looks up that whole release into *full, so the file
 * is tagged and filed as its track there like any album track, and returns which track it
 * is; -1, with *full empty, if the release can't be looked up or hasn't the recording. */
static int lookup_lone_release(mc_import *imp, const candidate *c, mb_release *full) {
  memset(full, 0, sizeof *full);
  if (!c->from_recording || !c->rel.id || c->rel.track_count != 1 || cancelled(imp)) return -1;
  mb_call call = {&imp->http_cancel, "", set_slow, imp};
  if (mb_lookup_release(c->rel.id, full, &call) != MC_OK) return -1;
  int i = release_track_of(full, &c->rel.tracks[0]);
  if (i < 0) mb_release_clear(full);
  return i;
}

/* Library rows for a file, from its tags as they are now. The caller sets the paths. */
static void track_from_tags(const file_entry *f, mc_db_track *t) {
  memset(t, 0, sizeof *t);
  t->format = audio_format(f->path);
  t->size_bytes = f->size;
  t->mtime_ms = f->mtime_ms;
  t->bitrate_kbps = f->tags.bitrate_kbps;
  t->duration_ms = f->tags.duration_ms;
  t->genre = f->tags.genre;
  t->title = f->tags.title;
  t->artist.name = f->tags.artist;
  t->artist.mb_artistid = f->tags.mb_artistid;
  t->track_no = f->tags.track;
  t->disc_no = f->tags.disc;
  t->year = f->tags.year;
  t->mb_trackid = f->tags.mb_trackid;
  t->mb_releasetrackid = f->tags.mb_releasetrackid;
  t->mb_albumid = f->tags.mb_albumid;
}

/* --- Artist credits (docs/tagging-rules.md, "Artist credits") --- */

/* What a write allocates for its rows and tags, freed when it ends. */
typedef struct pool {
  void **p;
  int n, cap;
} pool;

/* Takes ownership of v; NULL (and v freed) when out of memory. */
static void *pool_add(pool *pl, void *v) {
  if (!v) return NULL;
  if (pl->n == pl->cap) {
    int cap = pl->cap ? pl->cap * 2 : 16;
    void **more = realloc(pl->p, (size_t)cap * sizeof *more);
    if (!more) {
      free(v);
      return NULL;
    }
    pl->p = more;
    pl->cap = cap;
  }
  return pl->p[pl->n++] = v;
}

static void pool_free(pool *pl) {
  for (int i = 0; i < pl->n; i++) free(pl->p[i]);
  free(pl->p);
}

static char *pool_range(pool *pl, const char *b, size_t n) {
  char *s = malloc(n + 1);
  if (!s) return NULL;
  memcpy(s, b, n);
  s[n] = '\0';
  return pool_add(pl, s);
}

/* A MusicBrainz credit as rows, as it is; NULL if it has no parts. */
static const mc_db_credit_part *mb_credit_rows(pool *pl, const mb_credit *c) {
  if (!c->count) return NULL;
  mc_db_credit_part *parts = pool_add(pl, calloc((size_t)c->count, sizeof *parts));
  for (int i = 0; parts && i < c->count; i++)
    parts[i] = (mc_db_credit_part){{c->parts[i].name, c->parts[i].sort_name, c->parts[i].id},
                                   c->parts[i].join};
  return parts;
}

/* The credit's names (ids: its ids) one per line, for ARTISTS and the id tags; with no
 * parts, the one artist given, and "" for none, which removes the tag. */
static char *credit_tag(pool *pl, const mb_credit *c, int ids, const char *one) {
  if (!c->count) return one ? (char *)one : "";
  size_t len = 1;
  for (int i = 0; i < c->count; i++) {
    const char *s = ids ? c->parts[i].id : c->parts[i].name;
    len += (s ? strlen(s) : 0) + 1;
  }
  char *out = pool_add(pl, malloc(len));
  if (!out) return NULL;
  out[0] = '\0';
  for (int i = 0; i < c->count; i++) {
    const char *s = ids ? c->parts[i].id : c->parts[i].name;
    if (!s) continue;
    if (*out) strcat(out, "\n");
    strcat(out, s);
  }
  return out;
}

/* Lines of a '\n'-separated tag, at most max; returns how many. */
static int tag_lines(const char *s, const char **b, size_t *len, int max) {
  int n = 0;
  while (s && *s && n < max) {
    const char *nl = strchr(s, '\n');
    size_t m = nl ? (size_t)(nl - s) : strlen(s);
    if (m) {
      b[n] = s;
      len[n++] = m;
    }
    s += m + (nl ? 1 : 0);
  }
  return n;
}

static const char *find_nocase(const char *s, const char *name, size_t len) {
  for (; *s; s++) {
    size_t k = 0;
    while (k < len && s[k] && tolower((unsigned char)s[k]) == tolower((unsigned char)name[k])) k++;
    if (k == len) return s;
  }
  return NULL;
}

#define MAX_CREDIT 32

/* The rows for a credit as a file's tags have it: from ARTISTS-style tags (names, with ids
 * when there are as many), else split from the credit string against the library's artists.
 * Returns the number of parts; 0 when the credit is one artist, the credit itself. */
static int tag_credit_rows(mc_library *lib, pool *pl, const char *credit, const char *names,
                           const char *ids, const mc_db_credit_part **out) {
  *out = NULL;
  if (!credit || !*credit) return 0;
  const char *nb[MAX_CREDIT], *ib[MAX_CREDIT];
  size_t nl[MAX_CREDIT], il[MAX_CREDIT];
  int n = tag_lines(names, nb, nl, MAX_CREDIT), ni = tag_lines(ids, ib, il, MAX_CREDIT);
  mc_credit_split split = {0};
  if (!n) {
    if (mc_credit_split_text(credit, mc_credit_known_in_library, lib, &split) != MC_OK) return 0;
    n = split.count < MAX_CREDIT ? split.count : MAX_CREDIT;
    for (int i = 0; i < n; i++) {
      nb[i] = split.parts[i].name;
      nl[i] = strlen(nb[i]);
    }
  }
  int count = 0;
  const char *cb = credit, *ce = credit + strlen(credit);
  while (cb < ce && isspace((unsigned char)*cb)) cb++;
  while (ce > cb && isspace((unsigned char)ce[-1])) ce--;
  /* One artist under its own name: the credit alone. */
  if (n > 1 || (n == 1 && (nl[0] != (size_t)(ce - cb) || find_nocase(cb, nb[0], nl[0]) != cb))) {
    mc_db_credit_part *parts = pool_add(pl, calloc((size_t)n, sizeof *parts));
    /* Join phrases: what is between the names in the credit, when they're there in order. */
    const char *at = credit, *pos[MAX_CREDIT];
    int in_order = 1;
    for (int i = 0; i < n && in_order; i++) {
      pos[i] = find_nocase(at, nb[i], nl[i]);
      if (!pos[i]) in_order = 0;
      else at = pos[i] + nl[i];
    }
    for (int i = 0; parts && i < n; i++) {
      parts[i].artist.name = pool_range(pl, nb[i], nl[i]);
      if (ni == n) parts[i].artist.mb_artistid = pool_range(pl, ib[i], il[i]);
      if (i + 1 < n) {
        const char *jb = in_order ? pos[i] + nl[i] : NULL;
        size_t jl = in_order ? (size_t)(pos[i + 1] - jb) : 0;
        parts[i].join = jl ? pool_range(pl, jb, jl) : "; ";
      }
      if (!parts[i].artist.name) parts = NULL;
    }
    if (parts) {
      *out = parts;
      count = n;
    }
  }
  mc_credit_split_clear(&split);
  return count;
}

/* Tests watch what an import writes (tagger/tagger_internal.h). */
static mc_import_db_write_fn g_db_write = mc_import_db_write;

void mc_import_set_db_write(mc_import_db_write_fn fn) {
  g_db_write = fn ? fn : mc_import_db_write;
}

/* --- Placing files in the library --- */

/* One file on its way into the library folder. */
typedef struct placement {
  file_entry *f;
  mc_tags tags; /* what to write; only used when write_tags is set */
  int write_tags;
  int own_tags; /* as-is: tags are the file's own put back after a match's, or what those lack */
  int inferred; /* own_tags, and some of tags aren't the file's (infer_tags) */
  /* For a file of a track the library has but not its original: a file already at its place
   * that is that track's is replaced, not kept beside it (place_files). Else NULL. */
  const char *releasetrackid;
  char *src_rel;  /* the file's current path in the library, or NULL if it's outside */
  char *dest_rel; /* where it goes, relative to the library folder */
  char *dest_abs;
  enum { OP_NONE, OP_COPIED, OP_MOVED, OP_REPLACED } op;
  /* Swapping out a library file (dupes.h): it's at old_rel, and the new one is meant for
   * final_rel, which may be old_rel itself; until the old file is gone, the new one waits
   * at dest_rel. */
  int swap;
  const char *old_rel;
  char *final_rel;
  int mb_length_ms; /* the matched track's length on MusicBrainz, or 0 */
} placement;

static void placements_free(placement *p, int n) {
  for (int i = 0; i < n; i++) {
    free(p[i].src_rel);
    free(p[i].dest_rel);
    free(p[i].dest_abs);
    free(p[i].final_rel);
  }
  free(p);
}

/* t as mc_tags_write() makes a file have just those: what t hasn't got is removed. It shares t's
 * strings. */
static mc_tags whole_tags(const mc_tags *t) {
  mc_tags w = *t;
  char **const texts[] = {&w.title, &w.artist, &w.album, &w.album_artist, &w.genre, &w.mb_trackid,
                          &w.mb_releasetrackid, &w.mb_albumid, &w.mb_artistid, &w.mb_albumartistid,
                          &w.mb_releasegroupid, &w.artists, &w.album_artists, &w.mb_artistids,
                          &w.mb_albumartistids};
  for (size_t i = 0; i < sizeof texts / sizeof texts[0]; i++)
    if (!*texts[i]) *texts[i] = "";
  int *const numbers[] = {&w.year, &w.original_year, &w.track, &w.disc};
  for (size_t i = 0; i < sizeof numbers / sizeof numbers[0]; i++)
    if (!*numbers[i]) *numbers[i] = -1;
  return w;
}

static char *join_rel(const char *dir, const char *name) {
  if (!dir || !name) return NULL;
  size_t len = strlen(dir) + strlen(name) + 2;
  char *out = malloc(len);
  if (out) snprintf(out, len, "%s/%s", dir, name);
  return out;
}

/* File name without folder or extension, for files with no title tag. */
static char *file_stem(const char *path) {
  const char *sep = last_sep(path);
  const char *name = sep ? sep + 1 : path;
  const char *dot = strrchr(name, '.');
  size_t len = dot && dot > name ? (size_t)(dot - name) : strlen(name);
  char *s = malloc(len + 1);
  if (s) {
    memcpy(s, name, len);
    s[len] = '\0';
  }
  return s;
}

/* "name (2).ext", "name (3).ext", ... : the first that doesn't exist yet. */
static char *unique_path(const char *abs) {
  const char *sep = last_sep(abs);
  const char *dot = strrchr(abs, '.');
  if (!dot || (sep && dot < sep)) dot = abs + strlen(abs);
  size_t base = (size_t)(dot - abs), len = strlen(abs) + 16;
  char *out = malloc(len);
  for (int n = 2; out && n < 1000; n++) {
    snprintf(out, len, "%.*s (%d)%s", (int)base, abs, n, dot);
    if (!mc_file_exists(out)) return out;
  }
  free(out);
  return NULL;
}

typedef struct dir_scan {
  int others; /* entries that aren't cover images */
} dir_scan;

static void count_non_covers(void *user, const char *name, int is_dir) {
  dir_scan *s = user;
  const char *dot = strrchr(name, '.');
  int cover = !is_dir && dot && (strncmp(name, "cover.", 6) == 0) &&
              (strcmp(dot, ".jpg") == 0 || strcmp(dot, ".png") == 0);
  if (!cover) s->others++;
}

/* Removes dir and then its parents while they're empty (or hold nothing but a cover we
 * wrote), never going above the library folder. For folders left behind by moves. */
static void prune_dirs(mc_library *lib, char *dir) {
  while (dir) {
    char *rel = mc_library_relpath(lib, dir);
    if (!rel) break; /* the library folder itself, or outside it */
    free(rel);
    dir_scan s = {0};
    if (mc_list_dir(dir, count_non_covers, &s) != MC_OK || s.others) break;
    char *cover;
    while ((cover = mc_coverart_find(dir))) {
      int removed = mc_remove(cover) == MC_OK;
      free(cover);
      if (!removed) break;
    }
    if (mc_rmdir(dir) != MC_OK) break;
    char *parent = dirname_of(dir);
    free(dir);
    dir = parent;
  }
  free(dir);
}

/* Puts each file at its destination: a copy for files from outside the library, a move for
 * files already in it. */
static const char *place_files(mc_import *imp, mc_library *lib, placement *p, int n) {
  for (int i = 0; i < n; i++) {
    placement *pl = &p[i];
    const char *src = pl->f->path;
    pl->src_rel = mc_library_relpath(lib, src);
    pl->dest_abs = mc_library_abspath(lib, pl->dest_rel);
    if (!pl->dest_abs) return mc_str(MC_STR_IMPORT_ERROR_NOMEM);
    if (strcmp(src, pl->dest_abs) == 0) continue; /* already in place */

    char *dir = dirname_of(pl->dest_abs);
    mc_status st = dir ? mc_mkdirs(dir) : MC_ERR_NOMEM;
    free(dir);
    if (st != MC_OK) return mc_str(MC_STR_IMPORT_ERROR_MKDIR);

    if (mc_same_path(src, pl->dest_abs)) {
      /* Only the letter case differs: rename in place. */
      if (mc_rename(src, pl->dest_abs, 0) != MC_OK) return mc_str(MC_STR_IMPORT_ERROR_RENAME);
      pl->op = OP_MOVED;
      continue;
    }
    if (mc_file_exists(pl->dest_abs)) {
      if (!pl->swap && !pl->src_rel &&
          mc_import_db_is_track_at(lib, pl->dest_rel, pl->releasetrackid)) {
        /* A copy of the track whose original this is: replaced. */
        if (mc_copy_file(src, pl->dest_abs, 1) != MC_OK) return mc_str(MC_STR_IMPORT_ERROR_COPY);
        pl->op = OP_REPLACED;
        continue;
      }
      char *unique = unique_path(pl->dest_abs);
      char *unique_rel = unique ? mc_library_relpath(lib, unique) : NULL;
      if (!unique_rel) {
        free(unique);
        return mc_str(MC_STR_IMPORT_ERROR_NO_NAME);
      }
      free(pl->dest_abs);
      free(pl->dest_rel);
      pl->dest_abs = unique;
      pl->dest_rel = unique_rel;
    }
    if (pl->src_rel) {
      if (mc_rename(src, pl->dest_abs, 0) != MC_OK) return mc_str(MC_STR_IMPORT_ERROR_MOVE);
      pl->op = OP_MOVED;
    } else {
      if (cancelled(imp)) return mc_str(MC_STR_IMPORT_ERROR_CANCELLED);
      if (mc_copy_file(src, pl->dest_abs, 0) != MC_OK)
        return mc_str(MC_STR_IMPORT_ERROR_COPY_FULL);
      pl->op = OP_COPIED;
      mc_clear_read_only(pl->dest_abs); /* the copy of a read-only file is, and gets tagged */
    }
  }
  return NULL;
}

/* Reverses place_files after a later step failed. Replaced copies can't be restored, but
 * they held the same track. */
static void unplace_files(mc_library *lib, placement *p, int n) {
  for (int i = 0; i < n; i++) {
    placement *pl = &p[i];
    if (pl->op == OP_COPIED) mc_remove(pl->dest_abs);
    else if (pl->op == OP_MOVED) mc_rename(pl->dest_abs, pl->f->path, 0);
    if (pl->op == OP_COPIED || pl->op == OP_MOVED) prune_dirs(lib, dirname_of(pl->dest_abs));
    pl->op = OP_NONE;
  }
}

/* The cover next to the files an item came from (source_dir, the first file's folder): for
 * files in a disc folder ("Album/CD1"), the album folder's above it, which is the whole
 * album's, else the disc folder's own. NULL if there's none. */
static char *source_cover(const char *source_dir) {
  if (!source_dir) return NULL;
  const char *sep = last_sep(source_dir);
  char *cover = NULL;
  if (sep && is_disc_folder(sep + 1)) {
    char *parent = dirname_of(source_dir);
    cover = parent ? mc_coverart_find(parent) : NULL;
    free(parent);
  }
  return cover ? cover : mc_coverart_find(source_dir);
}

/* Copies a cover file into dir as cover.jpg or cover.png; the copy's path, or NULL if that
 * failed. */
static char *copy_cover(const char *source, const char *dir) {
  const char *ext = strrchr(source, '.');
  size_t len = strlen(dir) + 16;
  char *dest = malloc(len);
  if (!dest) return NULL;
  snprintf(dest, len, "%s%ccover%s", dir, MC_PATH_SEP,
           ext && (strcmp(ext, ".png") == 0 || strcmp(ext, ".PNG") == 0) ? ".png" : ".jpg");
  if (mc_copy_file(source, dest, 0) == MC_OK) return dest;
  free(dest);
  return NULL;
}

/* A cover the user chose stays the album's, whatever the import brings: the album's folder here
 * gets it, from another folder of the album's if need be, and nothing is downloaded. If this
 * device hasn't got it yet the folder stays as it is, for sync to bring it. Returns its hash. */
static const char *chosen_cover(mc_library *lib, const char *dir, const char *uid, const char *chosen,
                                char hash[MC_ART_HASH_LEN]) {
  char *there = mc_coverart_find(dir);
  char have[MC_ART_HASH_LEN];
  if (!there || mc_coverart_hash(there, have) != MC_OK || strcmp(have, chosen)) {
    char *file = mc_edit_chosen_cover(lib, uid, chosen);
    mc_buffer image = {NULL, 0};
    const char *ext = NULL;
    if (file && mc_coverart_read_file(file, &image) == MC_OK && (ext = mc_coverart_ext(&image)))
      mc_coverart_replace(dir, &image, ext);
    mc_buffer_free(&image);
    free(file);
  }
  free(there);
  strcpy(hash, chosen);
  return hash;
}

/* Makes sure the album folder has a cover (see "Cover art" in docs/tagging-rules.md). One
 * that's there already is kept, and so is one brought from inside the library (the old
 * folder of a whole release that moves, files moved within the library). Otherwise the
 * local cover, the one in the folder the files came from (source_cover()), else the first
 * picture embedded in one of the files (p, n of them), is used unless it's low resolution
 * (MC_COVER_LOW_RES) and a download is bigger; with no local cover, a download is. For a
 * single (a loose file), the picture embedded in it comes before the folder's cover: the
 * picture is the file's own, where the folder may hold any number of loose files. A match
 * downloads by its release; an item imported as-is by the MusicBrainz ids in its tags, if it
 * has any. Nothing is downloaded for local art that's big enough, or whose size its header
 * doesn't give. Returns the cover's hash in hash, or NULL if the album has none. Failures
 * here never fail the import. */
static const char *ensure_cover(mc_import *imp, mc_library *lib, const mc_db_album *album,
                                const char *album_rel, const char *source_dir, const placement *p,
                                int n, int single, const mb_release *rel, char hash[MC_ART_HASH_LEN]) {
  char *dir = mc_library_abspath(lib, album_rel);
  if (!dir) return NULL;
  char chosen_uid[MC_UID_STRLEN], chosen[MC_ART_HASH_LEN];
  if (mc_import_db_chosen_art(lib, album, chosen_uid, chosen)) {
    const char *kept = chosen_cover(lib, dir, chosen_uid, chosen, hash);
    free(dir);
    return kept;
  }
  char *cover = mc_coverart_find(dir);

  char *source = !cover ? source_cover(source_dir) : NULL;
  char *source_rel = source ? mc_library_relpath(lib, source) : NULL;
  if (source_rel) {
    cover = copy_cover(source, dir);
  } else if (!cover) {
    /* The embedded picture, or the source file's bytes (only to measure them). */
    mc_buffer image = {NULL, 0};
    const char *ext = NULL;
    if (single && n > 0 && mc_coverart_read_embedded(p[0].dest_abs, &image, &ext) == MC_OK) {
      free(source);
      source = NULL;
    }
    if (source) mc_coverart_read_file(source, &image);
    for (int i = 0; i < n && !source && !image.data; i++)
      mc_coverart_read_embedded(p[i].dest_abs, &image, &ext);
    int local = source || image.data;
    int side = image.data ? mc_coverart_short_side(&image) : 0;
    if (source) mc_buffer_free(&image);

    int ids = album->mb_albumid || album->mb_releasegroupid;
    if ((!local || (side > 0 && side < MC_COVER_LOW_RES)) && (rel || ids) && imp->fetch_art &&
        !cancelled(imp)) {
      /* Names (for iTunes, which matches by name) only for a match: as-is tags could say
       * anything. album's ids are the release's for a match. */
      mc_buffer img;
      const char *img_ext;
      if (mc_coverart_fetch(album->mb_albumid, album->mb_releasegroupid, rel ? rel->artist : NULL,
                            rel ? rel->title : NULL, &img, &img_ext, &imp->http_cancel) == MC_OK) {
        /* Never swapped for one that isn't bigger. */
        if (!local || mc_coverart_short_side(&img) > side) {
          free(source);
          source = NULL;
          mc_buffer_free(&image);
          image = img;
          ext = img_ext;
        } else {
          mc_buffer_free(&img);
        }
      }
    }
    if (source) cover = copy_cover(source, dir);
    else if (image.data && mc_coverart_save(dir, &image, ext) == MC_OK) cover = mc_coverart_find(dir);
    mc_buffer_free(&image);
  }
  free(source_rel);
  free(source);

  const char *result = cover && mc_coverart_hash(cover, hash) == MC_OK ? hash : NULL;
  free(cover);
  free(dir);
  return result;
}

static const char *base_name(const char *rel) {
  const char *slash = strrchr(rel, '/');
  return slash ? slash + 1 : rel;
}

/* old_rel with the extension of format: where a swapped-in file goes. */
static char *swap_path(const char *old_rel, const char *format) {
  const char *name = base_name(old_rel), *dot = strrchr(name, '.');
  size_t stem = dot && dot > name ? (size_t)(dot - old_rel) : strlen(old_rel);
  size_t len = stem + strlen(format) + 2;
  char *out = malloc(len);
  if (out) snprintf(out, len, "%.*s.%s", (int)stem, old_rel, format);
  return out;
}

/* Files from inside the library aren't compared with it, but one that's no file of the
 * library's yet (a folder put there by hand, say) still records what it came from. One the
 * library has keeps its own hash. hashes: one for each of the files, pointed to by rows. */
static void hash_sources(mc_library *lib, mc_db_track *rows, const placement *places, int count,
                         char (*hashes)[MC_SHA256_STRLEN]) {
  sqlite3_stmt *known = NULL;
  if (sqlite3_prepare_v2(mc_library_db(lib), "SELECT 1 FROM files WHERE path = ?1", -1, &known, NULL) != SQLITE_OK)
    return;
  for (int i = 0; i < count; i++) {
    char *rel = mc_library_relpath(lib, places[i].f->path);
    sqlite3_reset(known);
    sqlite3_bind_text(known, 1, rel, -1, SQLITE_STATIC);
    int have = rel && sqlite3_step(known) == SQLITE_ROW;
    sqlite3_reset(known);
    free(rel);
    if (!have && mc_sha256_file(places[i].f->path, hashes[i]) == MC_OK) rows[i].source_sha256 = hashes[i];
  }
  sqlite3_finalize(known);
}

/* Compares the item's files from outside the library with it (dupes.c) and drops, retargets
 * or redirects them to suit; matched says the item has a MusicBrainz match (for a whole
 * release, see dupes.h). Its files that are inside already (it was imported before) are only
 * filed anew, in the same album. Returns the new count; *planned is set when the comparison
 * ran. */
static int apply_dupes(mc_import *imp, const item *it, mc_library *lib, mc_db_album *album,
                       mc_db_track *rows, placement *places, int count, int matched, pool *owned,
                       mc_dupe_plan *dp, int *planned) {
  *planned = 0;
  if (count <= 0) return count;
  /* Files inside after those from outside; places' order means nothing else. */
  int all = count, inside = 0;
  for (int i = 0; i < count;) {
    char *rel = mc_library_relpath(lib, places[i].f->path);
    if (rel) {
      placement pl = places[i];
      mc_db_track row = rows[i];
      count--, inside++;
      places[i] = places[count], rows[i] = rows[count];
      places[count] = pl, rows[count] = row;
    } else {
      i++;
    }
    free(rel);
  }
  if (inside) {
    char (*hashes)[MC_SHA256_STRLEN] = pool_add(owned, calloc((size_t)inside, sizeof *hashes));
    if (hashes) hash_sources(lib, rows + count, places + count, inside, hashes);
  }
  const char **own = pool_add(owned, calloc((size_t)it->file_count + 1, sizeof *own));
  mc_dupe_in *in = calloc((size_t)count + 1, sizeof *in);
  if (!count || !in || !own) {
    free(in);
    return all;
  }
  /* With those the match has no track for. */
  int own_count = 0;
  for (int i = 0; i < it->file_count; i++) {
    char *rel = pool_add(owned, mc_library_relpath(lib, imp->files[it->files[i]].path));
    if (rel) own[own_count++] = rel;
  }
  for (int i = 0; i < count; i++) {
    const file_entry *f = places[i].f;
    in[i].row = &rows[i];
    in[i].src_path = f->path;
    in[i].size = f->size;
    in[i].quality = (mc_audio_quality){audio_format(f->path), f->tags.bitrate_kbps,
                                       f->tags.sample_rate, f->tags.bits_per_sample};
    in[i].mb_length_ms = places[i].mb_length_ms;
  }
  mc_status st = mc_dupes_plan_item(lib, album, in, count, own, own_count, matched, dp);
  free(in);
  if (st != MC_OK) return all; /* import without comparing */
  *planned = 1;

  if (dp->album_uid[0]) album->existing_uid = dp->album_uid;
  album->update_existing = dp->whole;
  const char *album_dir = dp->whole ? NULL : dp->album_dir;
  int kept = 0;
  static mc_dupe_decision refiled; /* MC_DUPE_IMPORT */
  for (int i = 0; i < all; i++) {
    mc_dupe_decision *d = i < count ? &dp->d[i] : &refiled;
    placement pl = places[i];
    mc_db_track row = rows[i];
    if (d->action == MC_DUPE_SKIP) {
      free(pl.dest_rel);
      continue;
    }
    if (d->action == MC_DUPE_SWAP || d->action == MC_DUPE_ATTACH) {
      row.track_uid = d->track_uid;
      row.update_track = dp->whole;
    }
    if (d->action == MC_DUPE_ATTACH) pl.releasetrackid = row.mb_releasetrackid;
    if (i < count) row.source_sha256 = d->source_sha256[0] ? d->source_sha256 : NULL;
    if (d->has_tags) { /* a copy of the library's track: tagged as it */
      pl.tags = d->tags;
      pl.write_tags = 1;
      pl.own_tags = pl.inferred = 0;
    }
    /* An item imported as it is keeps its tags, so only a match's are changed. */
    int joining = d->action == MC_DUPE_IMPORT && dp->has_album_tags && pl.write_tags && !pl.own_tags;
    if (joining) mc_dupes_join_album(dp, &row, &pl.tags);
    char *dest = NULL;
    if (d->action == MC_DUPE_SWAP) {
      row.replace_file_uid = d->file_uid;
      pl.swap = 1;
      pl.old_rel = d->old_path;
      /* The old name, or for a whole release the match's. */
      pl.final_rel = dp->whole ? mc_strdup(pl.dest_rel)
                               : swap_path(d->old_path, audio_format(pl.f->path));
      dest = mc_strdup(pl.final_rel);
    } else if (album_dir && pl.dest_rel) {
      char *name = d->has_tags || joining ? mc_track_file(pl.tags.title, pl.tags.disc, pl.tags.disc_total,
                                                          pl.tags.track, audio_format(pl.f->path))
                                          : NULL;
      dest = join_rel(album_dir, name ? name : base_name(pl.dest_rel));
      free(name);
    }
    if (dest || d->action == MC_DUPE_SWAP) {
      free(pl.dest_rel);
      pl.dest_rel = dest; /* NULL when out of memory, which the caller reports */
    }
    places[kept] = pl;
    rows[kept] = row;
    kept++;
  }
  return kept;
}

/* After the rows are saved: the swapped-out files go to the trash, and then new files
 * waiting next to them take their names (all old ones first, as a whole release's new names
 * can be other tracks' old ones), and folders left empty go. A file that can't be trashed
 * stays where it is, no longer in the library (sync's reconcile treats it as an unknown
 * file). */
static void finish_swaps(mc_library *lib, placement *p, int n) {
  for (int i = 0; i < n; i++)
    if (p[i].swap) mc_dupes_finish_swap(lib, p[i].old_rel, NULL, &p[i].dest_rel, &p[i].dest_abs);
  for (int i = 0; i < n; i++)
    if (p[i].swap) mc_dupes_finish_swap(lib, NULL, p[i].final_rel, &p[i].dest_rel, &p[i].dest_abs);
  for (int i = 0; i < n; i++) {
    char *old = p[i].swap ? mc_library_abspath(lib, p[i].old_rel) : NULL;
    if (old) prune_dirs(lib, dirname_of(old));
    free(old);
  }
}

/* Whether a lone track that would have no album gets one of its title instead: a mix and a
 * cover are an album's, so one long enough to be a mix gets one for the flag to be on, and
 * one with a picture embedded for the picture to be its cover (see "Singles" in
 * docs/tagging-rules.md). */
static int needs_own_album(mc_import *imp, const item *it) {
  if (it->file_count != 1) return 0;
  const file_entry *f = &imp->files[it->files[0]];
  if (f->tags.duration_ms >= MC_MIX_MIN_MS) return 1;
  mc_buffer pic;
  const char *ext;
  if (mc_coverart_read_embedded(f->path, &pic, &ext) != MC_OK) return 0;
  mc_buffer_free(&pic);
  return 1;
}

/* Whether file i of an album is tagged with another one, which it was sent here from
 * (mc_import_move): it doesn't say whose this album is, nor its year or ids. */
static int from_elsewhere(mc_import *imp, const item *it, int i) {
  const char *album = item_tags(imp, it, i)->album;
  return it->kind == MC_IMPORT_ALBUM && !it->joined && album && it->album && !same_text(album, it->album);
}

/* The album an import as-is files the item's tracks under, NULL for none, and in *lead the
 * file whose tags give its artist, year and ids: an album grouped by its tag or its folder
 * keeps that album, whichever file is first (an untagged one sorts first when it has no
 * number either); a rip whose folder isn't named like a release has none to keep. A lone
 * file with none may still get one (needs_own_album). Lock held, or the import thread. */
static const char *as_is_album(mc_import *imp, const item *it, const mc_tags **lead) {
  *lead = item_tags(imp, it, 0);
  int at = -1;
  for (int i = 0; i < it->file_count; i++)
    if (item_tags(imp, it, i)->album && (at < 0 || (from_elsewhere(imp, it, at) && !from_elsewhere(imp, it, i)))) at = i;
  if (at >= 0) *lead = item_tags(imp, it, at);
  if (it->joined) return it->album;
  if (it->kind == MC_IMPORT_ALBUM && !it->rip_untitled && it->album) return it->album;
  return (*lead)->album;
}

/* The artist before any "feat." in a file's artist tag, malloc'd. */
static char *main_artist(const char *artist) {
  mc_credit_split split = {0};
  char *name = NULL;
  if (mc_credit_split_text(artist, NULL, NULL, &split) == MC_OK && split.count) name = mc_strdup(split.parts[0].name);
  mc_credit_split_clear(&split);
  return name ? name : mc_strdup(artist);
}

/* Who an album is by where its lead file names no album artist: the album artist other files
 * name, else the artist all of them have, else the one that at least half of them are by,
 * alone or with guests, else Various Artists. Malloc'd, NULL if none has an artist. *by is
 * the tags it's from, or NULL if it's no file's whole tag. */
static char *as_is_artist(mc_import *imp, const item *it, const mc_tags **by) {
  int same, n = 0, best = -1, most = 0, tie = 0;
  char *name = NULL;
  /* Only the album's own files say, if it has any with an artist. */
  item ours = *it;
  int *files = malloc(((size_t)it->file_count + 1) * sizeof *files), own = 0, named = 0;
  for (int i = 0; files && i < it->file_count; i++) {
    if (from_elsewhere(imp, it, i)) continue;
    files[own++] = it->files[i];
    named |= item_tags(imp, it, i)->album_artist || item_tags(imp, it, i)->artist;
  }
  if (named) {
    ours.files = files;
    ours.file_count = own;
    it = &ours;
  }
  const char *whose = common_tag(imp, it->files, it->file_count, offsetof(mc_tags, album_artist), &same);
  if (!whose) {
    whose = common_tag(imp, it->files, it->file_count, offsetof(mc_tags, artist), &same);
    if (!whose) {
      *by = NULL;
      free(files);
      return NULL;
    }
    char **names = same ? NULL : calloc((size_t)it->file_count, sizeof *names);
    for (int i = 0; names && i < it->file_count; i++)
      if (item_tags(imp, it, i)->artist && (names[i] = main_artist(item_tags(imp, it, i)->artist))) n++;
    for (int i = 0; names && i < it->file_count; i++) {
      int count = 0, seen = 0;
      for (int j = 0; j < it->file_count; j++)
        if (same_text(names[i], names[j])) count++, seen |= j < i;
      if (seen || count < most) continue;
      tie = count == most;
      most = count;
      best = i;
    }
    if (names) {
      int one = best >= 0 && 2 * most >= n && !tie;
      whose = NULL;
      for (int i = 0; one && !whose && i < it->file_count; i++) /* a tag saying just that */
        if (same_text(item_tags(imp, it, i)->artist, names[best])) whose = item_tags(imp, it, i)->artist;
      if (!whose) name = mc_strdup(one ? names[best] : "Various Artists");
    }
    for (int i = 0; names && i < it->file_count; i++) free(names[i]);
    free(names);
  }
  *by = NULL;
  for (int i = 0; whose && i < it->file_count && !*by; i++) {
    const mc_tags *t = item_tags(imp, it, i);
    if (t->album_artist == whose || t->artist == whose) *by = t;
  }
  free(files);
  return whose ? mc_strdup(whose) : name;
}

/* What an import as-is knows of a file that its own tags don't say, so that the library's copy
 * says it too: the title and track number from its name or the user's numbering, the album (and
 * whose it is) from the files it came with. t is its library row, disc_total the album's number
 * of discs. Sets only those fields of *tags, and returns how many. What the file has is kept,
 * but for an album or a number that the user, or the discs joined, made another. */
static int infer_tags(const item *it, const file_entry *f, const mc_db_album *album, const mc_db_track *t,
                      int disc_total, mc_tags *tags) {
  int n = 0;
  if (!f->tags.title && t->title) tags->title = (char *)t->title, n++;
  if (!f->tags.artist && t->artist.name) tags->artist = (char *)t->artist.name, n++;
  if (album->no_album) return n;
  int other = f->tags.album && !same_text(f->tags.album, album->title); /* sent here from another */
  if (!f->tags.album || strcmp(f->tags.album, album->title)) tags->album = (char *)album->title, n++;
  /* Whose album it is, where the file's artist isn't who. */
  const char *by = f->tags.album_artist ? f->tags.album_artist : f->tags.artist;
  if (album->artist.name && (!by || (strcmp(by, album->artist.name) &&
                                     (!f->tags.album_artist || (other && !it->joined))))) {
    tags->album_artist = (char *)album->artist.name;
    n++;
    if (f->tags.album_artist) /* the other album's, with its ids */
      tags->album_artists = tags->mb_albumartistid = tags->mb_albumartistids = "";
  }
  if (other && !it->joined && (f->tags.mb_albumid || f->tags.mb_releasegroupid))
    tags->mb_albumid = tags->mb_releasegroupid = tags->mb_releasetrackid = "", n++;
  if (t->track_no > 0 && t->track_no != f->tags.track) {
    tags->track = t->track_no;
    if (!other && t->track_no <= f->tags.track_total) tags->track_total = f->tags.track_total; /* else it'd go */
    n++;
  }
  /* join_discs numbers the discs in f->tags, which the file itself needn't say. */
  if (t->disc_no > 0 && (it->joined || t->disc_no != f->tags.disc)) {
    tags->disc = t->disc_no;
    if (disc_total > 0) tags->disc_total = disc_total;
    n++;
  }
  return n;
}

/* Puts the fields infer_tags() set in from over those in to. */
static void overlay_tags(mc_tags *to, const mc_tags *from) {
#define OVER(field) if (from->field) to->field = from->field
  OVER(title);
  OVER(artist);
  OVER(album);
  OVER(album_artist);
  OVER(album_artists);
  OVER(mb_albumartistid);
  OVER(mb_albumartistids);
  OVER(mb_albumid);
  OVER(mb_releasegroupid);
  OVER(mb_releasetrackid);
  OVER(track);
  OVER(track_total);
  OVER(disc);
  OVER(disc_total);
#undef OVER
}

/* Applies a candidate (or the existing tags, if match < 0): files are copied or moved into
 * place, tagged, given a cover, and only then recorded in the library. A failure at any step
 * puts the files back. Runs on the import thread. */
static int *map_with_numbers(mc_import *imp, const item *it, const candidate *c);

static void write_item(mc_import *imp, mc_library *lib, int idx, int match) {
  item *it = &imp->items[idx];
  mc_mutex_lock(&imp->lock);
  it->chosen = match;
  if (match < 0) it->as_is = 0; /* asked for as a match was about to be written, it's still to do */
  it->outcome = MC_IMPORT_OUTCOME_NONE;
  it->replaced = it->duplicates = 0;
  mc_mutex_unlock(&imp->lock);
  set_state(imp, idx, MC_IMPORT_WRITING, NULL);

  /* Candidates only change on this thread, so they're stable for the whole write. */
  const candidate *c = match >= 0 ? &it->cands[match] : NULL;
  /* "Existing tags": as-is, numbered as the user placed the files. */
  const candidate *own = match == OWN_MATCH && own_valid(it) ? &it->own : NULL;
  const mb_release *rel = c ? &c->rel : NULL;
  const char *error = NULL;
  char hash[MC_ART_HASH_LEN];
  char *album_rel = NULL, *source_dir = NULL;
  mc_db_track *rows = calloc((size_t)it->file_count, sizeof *rows);
  placement *places = calloc((size_t)it->file_count, sizeof *places);
  int count = 0;
  if (!rows || !places) {
    free(rows);
    free(places);
    set_state(imp, idx, MC_IMPORT_FAILED, mc_str(MC_STR_IMPORT_ERROR_NOMEM));
    return;
  }
  /* A cover next to the original files is worth keeping. */
  source_dir = dirname_of(imp->files[it->files[0]].path);

  mc_db_album album = {0};
  pool owned = {0}; /* credit rows and tags */
  mb_release full;
  int lone = c ? lookup_lone_release(imp, c, &full) : -1;
  /* Numbered files no track took go on their number's track, as the review showed them. */
  int *numbered = c ? map_with_numbers(imp, it, c) : NULL;
  const int *map = numbered ? numbered : c ? c->map : NULL;
  int *lone_map = lone >= 0 ? malloc((size_t)it->file_count * sizeof *lone_map) : NULL;
  if (lone_map) {
    /* The file the recording was matched to is that track of the full release. */
    for (int i = 0; i < it->file_count; i++) lone_map[i] = c->map[i] >= 0 ? lone : -1;
    rel = &full;
    map = lone_map;
  } else if (lone >= 0) {
    mb_release_clear(&full);
    lone = -1;
  }
  if (rel) {
    /* A recording whose release couldn't be looked up keeps what the search had: the
     * release's title and ids, but no tracklist or album artist, for which its first
     * credited artist stands in. A recording on no release has no album, but for one long
     * enough to be a mix or with a picture embedded, which gets one of its title, as a file
     * imported as-is does (needs_own_album()). */
    int partial = c->from_recording && lone < 0;
    album.no_album = !rel->id || !rel->title;
    album.title = rel->title;
    album.artist = partial ? (mc_db_artist){rel->primary_artist, rel->primary_artist_sort, rel->primary_artist_id}
                           : (mc_db_artist){rel->artist, rel->artist_sort, rel->artist_id};
    album.year = rel->year;
    album.original_year = rel->original_year;
    album.disc_total = rel->disc_total;
    album.mb_albumid = rel->id;
    album.mb_releasegroupid = rel->releasegroup_id;
    int own_album = album.no_album && map[0] >= 0 && rel->tracks[map[0]].title && needs_own_album(imp, it);
    if (own_album) {
      const mb_track *tr = &rel->tracks[map[0]];
      album.no_album = 0;
      album.title = tr->title;
      if (!album.artist.name) album.artist = (mc_db_artist){tr->artist, NULL, tr->artist_id};
      album.year = rel->original_year ? rel->original_year : rel->year;
      album.mb_albumid = album.mb_releasegroupid = NULL;
    }
    /* Folders stay under the whole credit; the credit's artists are rows and tags. */
    if (!album.no_album) album_rel = mc_album_dir(album.artist.name, album.title, album.year);
    static const mb_credit no_credit;
    const mb_credit *album_credit = partial ? &no_credit : &rel->credit;
    album.credit = mb_credit_rows(&owned, album_credit);
    album.credit_count = album.credit ? album_credit->count : 0;
    char *album_artists = credit_tag(&owned, album_credit, 0, album.artist.name);
    char *album_artist_ids = credit_tag(&owned, album_credit, 1, album.artist.mb_artistid);
    if (!album_artists || !album_artist_ids || (album_credit->count && !album.credit))
      error = mc_str(MC_STR_IMPORT_ERROR_NOMEM);

    for (int i = 0; i < it->file_count && !error; i++) {
      int on = MC_MAP_TRACK(map[i]);
      if (on < 0) continue; /* left untouched; the UI shows it as unmatched */
      file_entry *f = &imp->files[it->files[i]];
      const mb_track *tr = &rel->tracks[on];
      placement *pl = &places[count];
      mc_db_track *t = &rows[count];
      count++;

      mc_tags tags = {0};
      tags.title = tr->title;
      tags.artist = tr->artist;
      tags.mb_trackid = tr->recording_id;
      tags.mb_releasetrackid = tr->id;
      tags.mb_artistid = tr->artist_id ? tr->artist_id : "";
      tags.artists = credit_tag(&owned, &tr->credit, 0, tr->artist);
      tags.mb_artistids = credit_tag(&owned, &tr->credit, 1, tr->artist_id);
      tags.original_year = rel->original_year;
      char *name;
      if (album.no_album) {
        /* No release, so no album tags either. */
        tags.album = tags.album_artist = tags.mb_albumartistid = "";
        tags.album_artists = tags.mb_albumartistids = "";
        tags.mb_albumid = tags.mb_releasegroupid = "";
        tags.year = rel->original_year ? rel->original_year : rel->year;
        char *dir = mc_artist_dir(tr->artist ? tr->artist : album.artist.name);
        name = mc_track_file(tr->title, 0, 0, 0, audio_format(f->path));
        pl->dest_rel = join_rel(dir, name);
        free(dir);
      } else {
        tags.album = (char *)album.title;
        tags.album_artist = (char *)album.artist.name;
        tags.mb_albumartistid = album.artist.mb_artistid ? (char *)album.artist.mb_artistid : "";
        tags.album_artists = album_artists;
        tags.mb_albumartistids = album_artist_ids;
        tags.mb_albumid = own_album ? "" : rel->id;
        tags.mb_releasegroupid = own_album ? "" : rel->releasegroup_id;
        tags.year = album.year;
        tags.track = tr->number;
        tags.track_total = partial ? 0 : disc_track_total(rel, tr->disc);
        tags.disc = tr->disc;
        tags.disc_total = rel->disc_total;
        name = mc_track_file(tr->title, tr->disc, rel->disc_total, tr->number, audio_format(f->path));
        pl->dest_rel = join_rel(album_rel, name);
      }
      free(name);
      pl->f = f;
      pl->tags = tags;
      pl->write_tags = 1;
      pl->mb_length_ms = tr->length_ms;

      track_from_tags(f, t);
      t->title = tr->title;
      t->artist = (mc_db_artist){tr->artist, NULL, tr->artist_id};
      t->credit = mb_credit_rows(&owned, &tr->credit);
      t->credit_count = t->credit ? tr->credit.count : 0;
      if (!tags.artists || !tags.mb_artistids || (tr->credit.count && !t->credit))
        error = mc_str(MC_STR_IMPORT_ERROR_NOMEM);
      t->track_no = album.no_album ? 0 : tr->number;
      t->disc_no = album.no_album ? 0 : tr->disc;
      t->year = tags.year;
      t->mb_trackid = tr->recording_id;
      t->mb_releasetrackid = tr->id;
      t->mb_albumid = rel->id;
    }
  } else {
    /* As-is: file the tracks under their existing tags; with no album tag, under no album. */
    const mc_tags *first;
    album.title = as_is_album(imp, it, &first);
    if (own && own->rel.title) album.title = own->rel.title;
    album.no_album = !album.title;
    /* One long track, or one bringing a picture, with no album tag gets an album of its
     * title (needs_own_album()). */
    if (album.no_album && needs_own_album(imp, it)) {
      album.title = first->title ? first->title : it->album;
      album.no_album = !album.title;
    }
    /* Whose tags say who the album is by: the lead file's album artist, else as_is_artist(). */
    const mc_tags *by = first;
    const char *whose = NULL;
    if (!album.no_album && !first->album_artist && !(whose = pool_add(&owned, as_is_artist(imp, it, &by)))) by = first;
    album.artist.name = whose ? whose : first->album_artist ? first->album_artist : first->artist ? first->artist : it->artist;
    if (by) {
      album.artist.mb_artistid = by->mb_albumartistid;
      album.credit_count = by->album_artist
        ? tag_credit_rows(lib, &owned, album.artist.name, by->album_artists, by->mb_albumartistids, &album.credit)
        : by->artist ? tag_credit_rows(lib, &owned, album.artist.name, by->artists, by->mb_artistids, &album.credit)
                     : tag_credit_rows(lib, &owned, album.artist.name, NULL, NULL, &album.credit);
    }
    if (album.credit_count > 1) album.artist.mb_artistid = NULL; /* the first artist's, not the credit's */
    album.year = first->year;
    album.original_year = first->original_year;
    album.disc_total = first->disc_total;
    album.mb_albumid = first->mb_albumid;
    album.mb_releasegroupid = first->mb_releasegroupid;
    if (!album.no_album) album_rel = mc_album_dir(album.artist.name, album.title, album.year);

    for (int i = 0; i < it->file_count; i++, count++) {
      file_entry *f = &imp->files[it->files[i]];
      mc_db_track *t = &rows[count];
      track_from_tags(f, t);
      if (!t->artist.name && it->kind == MC_IMPORT_SINGLE) t->artist.name = it->artist; /* from the file name */
      t->credit_count = tag_credit_rows(lib, &owned, t->artist.name, f->tags.artists, f->tags.mb_artistids, &t->credit);
      if (t->credit_count > 1) t->artist.mb_artistid = NULL;
      /* What the file name says where the tags don't: "02 2_fingerwave.mp3" is track 2,
       * "fingerwave"; a single's number isn't one of an album's. Written to the library's
       * copy too (infer_tags). */
      if (!t->title) t->title = f->name_title;
      if (own) {
        /* The track the user left it on, or none: a file they unmatched has no number. */
        int on = own->map[i];
        t->track_no = on >= 0 ? own->rel.tracks[on].number : 0;
        if (on >= 0 && own->rel.disc_total > 1) t->disc_no = own->rel.tracks[on].disc;
      } else if (!t->track_no && !album.no_album && it->kind == MC_IMPORT_ALBUM) {
        t->track_no = f->name_track;
      }
      if (!t->title && it->kind == MC_IMPORT_SINGLE) t->title = it->album; /* from the file name */
      int disc_total = own && own->rel.disc_total > 1 ? own->rel.disc_total : f->tags.disc_total;
      char *stem = t->title ? NULL : file_stem(f->path);
      const char *title = t->title ? t->title : stem;
      if (album.no_album) {
        char *dir = mc_artist_dir(t->artist.name ? t->artist.name : album.artist.name);
        char *name = mc_track_file(title, 0, 0, 0, audio_format(f->path));
        places[count].dest_rel = join_rel(dir, name);
        free(dir);
        free(name);
      } else {
        char *name = mc_track_file(title, t->disc_no, disc_total, t->track_no, audio_format(f->path));
        places[count].dest_rel = join_rel(album_rel, name);
        free(name);
      }
      free(stem);
      places[count].f = f;
      /* Its own tags, with what they lack. Written before with others (a match's, say): the tags
       * to keep are those it came with. */
      mc_tags inferred = {0};
      places[count].inferred = infer_tags(it, f, &album, t, disc_total, &inferred) > 0;
      if (inferred.mb_albumid) t->mb_albumid = t->mb_releasetrackid = NULL; /* another album's */
      if (f->retagged) places[count].tags = whole_tags(&f->tags);
      overlay_tags(&places[count].tags, &inferred);
      places[count].write_tags = f->retagged || places[count].inferred;
      places[count].own_tags = 1;
    }
  }
  if (!error && count == 0) error = mc_str(MC_STR_IMPORT_ERROR_NO_FILES);

  /* Already in the library? Skip, or swap in the better release (see tagger.h). */
  mc_dupe_plan dp = {0};
  int planned = 0;
  if (!error) count = apply_dupes(imp, it, lib, &album, rows, places, count, rel != NULL, &owned, &dp, &planned);
  int all_dupes = planned && count == 0;
  const char *cover_dir = planned && dp.album_dir && !dp.whole ? dp.album_dir : album_rel;
  if (planned && dp.whole && dp.album_dir) {
    /* A whole release may move folder: it keeps the old cover if it brings none. */
    char *found = source_cover(source_dir);
    if (!found) {
      free(source_dir);
      source_dir = mc_library_abspath(lib, dp.album_dir);
    }
    free(found);
  }

  /* join_rel and the path builders return NULL only when out of memory. */
  for (int i = 0; i < count && !error; i++)
    if (!places[i].dest_rel || (places[i].swap && !places[i].final_rel))
      error = mc_str(MC_STR_IMPORT_ERROR_NOMEM);
  if (!error && !all_dupes) error = place_files(imp, lib, places, count);

  /* The tags of files that aren't fresh copies, to put back if a later step fails. */
  mc_tags *before = calloc((size_t)count + 1, sizeof *before);
  int *saved = calloc((size_t)count + 1, sizeof *saved);
  if (!before || !saved) error = error ? error : mc_str(MC_STR_IMPORT_ERROR_NOMEM);
  for (int i = 0; i < count && !error; i++) {
    if (!places[i].write_tags) continue;
    if (places[i].op == OP_NONE || places[i].op == OP_MOVED)
      saved[i] = mc_tags_read(places[i].dest_abs, &before[i]) == MC_OK;
    if (mc_tags_write(places[i].dest_abs, &places[i].tags) != MC_OK)
      error = mc_str(MC_STR_IMPORT_ERROR_WRITE_TAGS);
  }

  if (!error && !all_dupes) {
    if (!album.no_album) album.art_hash = ensure_cover(imp, lib, &album, cover_dir, source_dir, places, count,
                                                      it->kind == MC_IMPORT_SINGLE, rel, hash);
    for (int i = 0; i < count; i++) {
      mc_db_track *t = &rows[i];
      t->path = places[i].dest_rel;
      t->old_path = places[i].op == OP_MOVED ? places[i].src_rel : NULL;
      mc_file_info(places[i].dest_abs, &t->size_bytes, &t->mtime_ms);
    }
    if (g_db_write(lib, &album, rows, count) != MC_OK) error = mc_str(MC_STR_IMPORT_ERROR_SAVE);
  }

  for (int i = 0; saved && i < count; i++) {
    if (!saved[i]) continue;
    mc_tags tags = whole_tags(&before[i]);
    if (error) mc_tags_write(places[i].dest_abs, &tags);
    mc_tags_clear(&before[i]);
  }
  free(before);
  free(saved);

  if (error) {
    unplace_files(lib, places, count);
  } else {
    for (int i = 0; i < count; i++)
      if (places[i].write_tags) places[i].f->retagged = !places[i].own_tags || places[i].inferred;
    finish_swaps(lib, places, count);
    /* Done: tidy up folders that moves emptied, and remember where each file is now, so
     * choosing another match later moves it again instead of copying it a second time. */
    for (int i = 0; i < count; i++) {
      placement *pl = &places[i];
      if (pl->op == OP_MOVED) prune_dirs(lib, dirname_of(pl->f->path));
      char *now = mc_strdup(pl->dest_abs);
      if (now) {
        mc_mutex_lock(&imp->lock); /* mc_import_item_get copies it */
        free(pl->f->path);
        pl->f->path = now;
        mc_mutex_unlock(&imp->lock);
      }
    }
  }
  mc_import_outcome outcome = MC_IMPORT_OUTCOME_NONE;
  if (!error && planned)
    outcome = dp.swaps ? MC_IMPORT_OUTCOME_REPLACED
              : all_dupes ? MC_IMPORT_OUTCOME_DUPLICATE
              : dp.skips  ? MC_IMPORT_OUTCOME_ADDED
                          : MC_IMPORT_OUTCOME_NONE;
  mc_mutex_lock(&imp->lock);
  it->outcome = outcome;
  it->replaced = !error && planned ? dp.swaps : 0;
  it->duplicates = !error && planned ? dp.skips : 0;
  mc_mutex_unlock(&imp->lock);

  placements_free(places, count);
  pool_free(&owned);
  mc_dupe_plan_free(&dp);
  free(rows);
  free(album_rel);
  free(source_dir);
  if (lone >= 0) mb_release_clear(&full);
  free(lone_map);
  free(numbered);
  set_state(imp, idx, error ? MC_IMPORT_FAILED : all_dupes ? MC_IMPORT_SKIPPED : MC_IMPORT_DONE,
            all_dupes ? mc_str(MC_STR_IMPORT_DUPLICATE_HINT) : error);
}

/* --- Requests from the UI --- */

static void request_free(request *r) {
  for (int i = 0; i < r->path_count; i++) free(r->paths[i]);
  free(r->paths);
  free(r->match_key);
  free(r->artist);
  free(r->title);
  free(r);
}

static const char *pair_key(const candidate *c);

/* Notes what r's file and match indices refer to now, and queues it. The caller holds
 * imp->lock and has checked them. */
static void queue_locked(mc_import *imp, request *r) {
  item *it = &imp->items[r->item];
  r->file_id = -1;
  switch (r->kind) {
    case REQ_UNMATCH: case REQ_REMOVE: case REQ_SPLIT: r->file_id = it->files[r->file]; break;
    case REQ_ASSIGN: case REQ_MOVE: r->file_id = imp->items[r->from_item].files[r->file]; break;
    case REQ_PUT_BACK: r->file_id = it->removed[r->file].file; break;
    default: break;
  }
  int by_match = r->kind == REQ_ACCEPT || r->kind == REQ_ASSIGN || r->kind == REQ_UNMATCH;
  const candidate *c = by_match ? cand_of(it, r->match) : NULL;
  if (c && r->match == OWN_MATCH && r->kind == REQ_ASSIGN) {
    r->own_disc = c->rel.tracks[r->track].disc;
    r->own_number = c->rel.tracks[r->track].number;
  } else if (c && r->match != OWN_MATCH) {
    r->match_key = mc_strdup(pair_key(c));
    r->match_recording = c->from_recording;
  }
  if (imp->tail) imp->tail->next = r;
  else imp->head = r;
  imp->tail = r;
  mc_cond_broadcast(&imp->wake);
}

static int is_match(const candidate *c, const request *r) {
  const char *key = pair_key(c);
  return key && c->from_recording == r->match_recording && !strcmp(key, r->match_key);
}

/* Points r's file and match indices at what they meant when it was queued, as requests
 * before it may have changed them. Returns zero if that's gone, or the item can't be done
 * this to any more, and the request is dropped. */
static int find_targets(mc_import *imp, request *r) {
  mc_mutex_lock(&imp->lock);
  item *it = &imp->items[r->item];
  int ok = 1;
  if (r->file_id >= 0) {
    const item *in = r->kind == REQ_ASSIGN || r->kind == REQ_MOVE ? &imp->items[r->from_item] : it;
    int n = r->kind == REQ_PUT_BACK ? in->removed_count : in->file_count;
    r->file = -1;
    for (int i = 0; i < n && r->file < 0; i++)
      if ((r->kind == REQ_PUT_BACK ? in->removed[i].file : in->files[i]) == r->file_id) r->file = i;
    ok = r->file >= 0;
  } else {
    /* All its files went to other items, or it's imported: too late to skip. */
    ok = it->file_count > 0 && !(r->kind == REQ_SKIP && it->state == MC_IMPORT_DONE);
  }
  if (ok && r->match_key && !(r->match < it->cand_count && is_match(&it->cands[r->match], r))) {
    r->match = NO_MATCH;
    for (int i = 0; i < it->cand_count && r->match < 0; i++)
      if (is_match(&it->cands[i], r)) r->match = i;
    ok = r->match >= 0;
  }
  /* The user decided about an item that has begun waiting for its other discs meanwhile. */
  if (ok && (r->kind == REQ_ACCEPT || r->kind == REQ_AS_IS || r->kind == REQ_SKIP || r->kind == REQ_SEARCH ||
             r->kind == REQ_WIDER))
    it->held = 0;
  mc_mutex_unlock(&imp->lock);
  return ok;
}

/* Appends a request for an item; the caller holds imp->lock. */
static mc_status push_request_locked(mc_import *imp, req_kind kind, int idx) {
  request *r = calloc(1, sizeof *r);
  if (!r) return MC_ERR_NOMEM;
  r->kind = kind;
  r->item = idx;
  r->match = -1;
  r->file_id = -1;
  if (imp->tail) imp->tail->next = r;
  else imp->head = r;
  imp->tail = r;
  mc_cond_broadcast(&imp->wake);
  return MC_OK;
}

/* --- Offline --- */

static void set_offline(mc_import *imp, int offline, const char *why) {
  mc_mutex_lock(&imp->lock);
  int changed = imp->offline != offline;
  imp->offline = offline;
  snprintf(imp->offline_why, sizeof imp->offline_why, "%s", offline ? why : "");
  if (offline) imp->next_probe_ms = mc_mono_ms() + PROBE_INTERVAL_MS;
  /* Back online: match the items that were waiting on MusicBrainz after all, unless tagging
   * is being skipped (then they were queued as-is already). */
  for (int i = 0; changed && !offline && !imp->skip_tagging && i < imp->item_count; i++)
    if (imp->items[i].state == MC_IMPORT_REVIEW && imp->items[i].unreachable)
      push_request_locked(imp, REQ_RETRY, i);
  mc_mutex_unlock(&imp->lock);
  if (offline) set_slow(imp, MC_IMPORT_SLOW_NONE); /* being offline says it instead */
  if (changed) emit(imp, MC_IMPORT_EV_OFFLINE, offline);
}

/* Checks whether MusicBrainz can be reached, and reports a change. */
static void probe(mc_import *imp) {
  char why[sizeof imp->offline_why] = "";
  mc_status st = mb_reachable_why(PROBE_TIMEOUT_MS, &imp->http_cancel, why, sizeof why);
  if (!cancelled(imp)) set_offline(imp, st != MC_OK, why);
}

/* While offline, checks again once the interval has passed. Returns nonzero if online. */
static int online(mc_import *imp) {
  mc_mutex_lock(&imp->lock);
  int due = imp->offline && mc_mono_ms() >= imp->next_probe_ms;
  mc_mutex_unlock(&imp->lock);
  if (due) probe(imp);
  return !mc_import_offline(imp);
}

/* Files in the library folder that are its tracks' already: an item of nothing else is skipped
 * before anything is looked up, since importing it again (the library folder dropped on the
 * app, say) would write MusicBrainz's data over the user's corrections. They can still search
 * for it, or correct the album in the library. Looks at the items from index from on. */
static void skip_known(mc_import *imp, mc_library *lib, int from) {
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(mc_library_db(lib), "SELECT 1 FROM files WHERE path = ?1 AND track_uid IS NOT NULL", -1,
                         &stmt, NULL) != SQLITE_OK)
    return;
  for (int i = from; i < imp->item_count; i++) {
    item *it = &imp->items[i];
    int known = 0;
    if (it->state != MC_IMPORT_PENDING) continue;
    for (int k = 0; k < it->file_count; k++) {
      char *rel = mc_library_relpath(lib, imp->files[it->files[k]].path);
      if (!rel) continue;
      sqlite3_bind_text(stmt, 1, rel, -1, SQLITE_STATIC);
      known += sqlite3_step(stmt) == SQLITE_ROW;
      sqlite3_reset(stmt);
      free(rel);
    }
    it->known = known > 0;
    if (!known || known < it->file_count) continue;
    mc_mutex_lock(&imp->lock);
    it->outcome = MC_IMPORT_OUTCOME_DUPLICATE;
    it->duplicates = known;
    mc_mutex_unlock(&imp->lock);
    set_state(imp, i, MC_IMPORT_SKIPPED, mc_str(MC_STR_IMPORT_DUPLICATE_HINT));
  }
  sqlite3_finalize(stmt);
}

/* Matches an item without the user: as-is with tagging skipped, straight to review while
 * offline, else against MusicBrainz. */
static void auto_match(mc_import *imp, mc_library *lib, int idx) {
  if (wants_as_is(imp, idx)) write_item(imp, lib, idx, -1);
  else if (!online(imp)) {
    char why[sizeof imp->offline_why];
    mc_mutex_lock(&imp->lock);
    snprintf(why, sizeof why, "%s", imp->offline_why);
    mc_mutex_unlock(&imp->lock);
    set_unreachable(imp, idx, why);
  }
  else if (match_item(imp, lib, idx, NULL, NULL)) {
    probe(imp); /* a network error: offline? */
    /* Tagging was skipped while this item was being looked up. */
    if (skipping_tags(imp)) write_item(imp, lib, idx, -1);
  }
}

/* --- Disc folders ---
 *
 * An album tag or folder name with the disc in it ("Title Disc1", "Title Disc2") makes an
 * item per disc. find_disc_sets marks the items that look like one album's discs; here
 * MusicBrainz has to agree before they're joined: a release of that title with as many discs,
 * each disc taking most of one item's files. */

/* How many of a release's discs files go on: 2CD + DVD-Video is two (see mc_track_left_out). */
static int audio_discs(const mb_release *rel) {
  int n = 0;
  for (int d = 1; d <= rel->disc_total; d++)
    for (int i = 0; i < rel->track_count; i++)
      if (rel->tracks[i].disc == d && !mc_track_left_out(rel, i)) {
        n++;
        break;
      }
  return n;
}

/* Whether every disc item has at least half its files on its own disc of the release. */
static int discs_fit(const mb_release *rel, const int *map, const int *members, int n, const item *items) {
  for (int m = 0, at = 0; m < n; m++) {
    const item *it = &items[members[m]];
    int on_disc = 0;
    for (int i = 0; i < it->file_count; i++, at++)
      on_disc += map[at] >= 0 && rel->tracks[map[at]].disc == it->disc;
    if (on_disc * 2 < it->file_count) return 0;
  }
  return 1;
}

/* A disc set taken as one item, for looking up and scoring its releases. */
typedef struct disc_set {
  const item *joined; /* the first item with all the files, in disc order, and the title */
  const mc_tags *tags;
  const mc_search_keys *k;
  const int *members; /* the items, in disc order */
  int n;
  char tried[RELEASE_LOOKUPS + JOIN_LOOKUPS][MC_UID_STRLEN]; /* looked up already */
  int tried_count;
} disc_set;

/* Looks up release id and adds it to l if it has a disc per item and every item's files fit
 * their disc, scored with the set's title and album artist, then the keys' best fit.
 * Returns zero if it was looked up already, so cost nothing. */
static int add_disc_release(mc_import *imp, disc_set *s, const char *id, cand_list *l) {
  for (int i = 0; i < s->tried_count; i++)
    if (strcmp(s->tried[i], id) == 0) return 0;
  if (s->tried_count < (int)(sizeof s->tried / sizeof *s->tried)) memcpy(s->tried[s->tried_count++], id, MC_UID_STRLEN);
  const item *it = s->joined;
  mb_release rel;
  mc_status st = mb_lookup_release(id, &rel, &l->call);
  note_error(l, st);
  if (st != MC_OK) return 1;
  candidate *c = audio_discs(&rel) == s->n ? cand_push(l) : NULL;
  int *map = malloc((size_t)it->file_count * sizeof *map);
  mc_release_score score;
  if (!c || !map || mc_score_release(&rel, s->tags, it->file_count, it->album, it->artist, map, &score) != MC_OK ||
      !discs_fit(&rel, map, s->members, s->n, imp->items)) {
    if (c) l->n--;
    free(map);
    mb_release_clear(&rel);
    return 1;
  }
  c->rel = rel;
  c->map = map;
  c->distance = score.distance;
  c->missing = score.missing;
  c->extra = score.extra;
  c->weak = score.weak;
  scored_with(c, it->album, it->artist);
  rescore(it, s->tags, s->k, c); /* "Label" as the album artist mustn't cost the right one */
  return 1;
}

/* When the title and album artist find nothing (the album artist tag names a label, say),
 * searches as the extended search would: by the catalogue numbers, then the title with
 * each other artist, until the budget is spent or a candidate would be accepted. searched
 * is the artist the first search used, if any. */
static void join_search(mc_import *imp, disc_set *s, const char *searched, cand_list *l) {
  const mc_search_keys *k = s->k;
  wide_query plan[1 + MC_KEYS_MAX];
  int np = 0;
  if (k->catno_count)
    plan[np++] = (wide_query){{.catnos = (const char *const *)k->catnos, .catno_count = k->catno_count}, 3};
  for (int i = 0; i < k->artist_count; i++)
    if (!same_text(k->artists[i], searched))
      plan[np++] = (wide_query){{.album = s->joined->album, .artist = k->artists[i]}, 2};

  int searches = 0, lookups = 0;
  for (int i = 0; i < np && searches < JOIN_SEARCHES && lookups < JOIN_LOOKUPS; i++) {
    if (cancelled(imp)) return;
    char ids[8][MC_UID_STRLEN];
    int found = 0;
    mc_status st = mb_search_releases_by(&plan[i].q, s->joined->file_count, ids, 8, &found, &l->call);
    searches++;
    note_error(l, st);
    if (st == MC_ERR_NET) return;
    for (int j = 0, taken = 0; j < found && taken < plan[i].lookups && lookups < JOIN_LOOKUPS; j++) {
      if (!add_disc_release(imp, s, ids[j], l)) continue;
      lookups++;
      taken++;
      if (cancelled(imp) || l->net == MC_ERR_NET) return;
    }
    if (any_accepted(imp, s->joined, l)) break;
  }
}

/* The disc set's fate is settled: its items go their own ways from here on. */
static void end_disc_set(mc_import *imp, int set) {
  for (int i = set; i < imp->item_count; i++)
    if (imp->items[i].disc_set == set) imp->items[i].disc_set = -1;
}

/* Joins item idx's disc set (see above) into its first item if MusicBrainz knows the album:
 * all the files move there, the other items are skipped as moved, and the joined item waits
 * for the user however good its match. Returns nonzero if idx was joined; else (no set,
 * offline, nothing on MusicBrainz) the items stay as they were, to be matched one by one. */
static int join_discs(mc_import *imp, int idx) {
  int set = imp->items[idx].disc_set;
  if (set < 0 || wants_as_is(imp, idx)) return 0;
  /* Tried until MusicBrainz has answered. Unreachable, the set stays, and its items go to
   * review for that reason, to come back here once it's back (REQ_RETRY). */
  int members[64], n = 0, files = 0, first = -1;
  for (int i = set; i < imp->item_count; i++) {
    item *it = &imp->items[i];
    if (it->disc_set != set) continue;
    int waiting = it->state == MC_IMPORT_PENDING || (it->state == MC_IMPORT_REVIEW && it->unreachable);
    if (!waiting || it->held || n == 64 || wants_as_is(imp, i)) continue;
    if (first < 0) first = i;
    int j = n++;
    while (j > 0 && imp->items[members[j - 1]].disc > it->disc) members[j] = members[j - 1], j--;
    members[j] = i;
    files += it->file_count;
  }
  if (n < 2 || skipping_tags(imp)) {
    end_disc_set(imp, set);
    return 0;
  }
  if (!online(imp) || cancelled(imp)) return 0;

  item *lead = &imp->items[first];
  int disc;
  char *title = disc_album(lead, &disc);
  mc_tags *tags = malloc((size_t)files * sizeof *tags);
  int *order = malloc((size_t)files * sizeof *order);
  if (!title || !tags || !order) {
    free(title);
    free(tags);
    free(order);
    return 0;
  }
  /* The files in disc order, numbered by their item's disc where their tags don't say. */
  for (int m = 0, at = 0; m < n; m++) {
    const item *it = &imp->items[members[m]];
    for (int i = 0; i < it->file_count; i++, at++) {
      order[at] = it->files[i];
      tags[at] = match_tags(imp, order[at]);
      if (!tags[at].disc) tags[at].disc = it->disc;
    }
  }
  set_state(imp, idx, MC_IMPORT_MATCHING, NULL);

  /* The set as one item (read only): its keys come from all the discs' files. */
  item joined = *lead;
  joined.files = order;
  joined.file_count = files;
  joined.album = title;
  mc_search_keys k;
  item_keys(imp, &joined, tags, &k);
  disc_set s = {.joined = &joined, .tags = tags, .k = &k, .members = members, .n = n};

  const char *artist = searched_artist(lead);
  char ids[RELEASE_LOOKUPS][MC_UID_STRLEN];
  int found = 0;
  cand_list l = cand_list_for(imp);
  note_error(&l, mb_search_releases(artist, title, files, ids, RELEASE_LOOKUPS, &found, &l.call));
  for (int h = 0; h < found && !cancelled(imp) && l.net != MC_ERR_NET; h++) add_disc_release(imp, &s, ids[h], &l);
  if (l.n == 0 && l.net != MC_ERR_NET) join_search(imp, &s, artist, &l);
  mc_search_keys_clear(&k);
  free(tags);
  if (l.n > 0 || l.net != MC_ERR_NET) end_disc_set(imp, set);
  if (l.n == 0) {
    free(title);
    free(order);
    free(l.c);
    return 0; /* idx is matched on its own now, which starts by setting its state */
  }
  if (l.n > 1) qsort(l.c, (size_t)l.n, sizeof *l.c, compare_candidates);

  mc_mutex_lock(&imp->lock);
  /* The user asked meanwhile for one of the discs to keep its tags: it's not joined, and the rest
   * aren't the whole album. */
  int as_is = 0;
  for (int m = 0; m < n; m++) as_is |= imp->items[members[m]].as_is;
  if (as_is) {
    mc_mutex_unlock(&imp->lock);
    candidates_free(l.c, l.n);
    free(title);
    free(order);
    return 0;
  }
  int last_disc = imp->items[members[n - 1]].disc;
  for (int m = 0, at = 0; m < n; m++) {
    item *it = &imp->items[members[m]];
    for (int i = 0; i < it->file_count; i++, at++) {
      mc_tags *t = &imp->files[order[at]].tags;
      if (!t->disc) t->disc = it->disc;
      if (!t->disc_total) t->disc_total = last_disc;
    }
    if (it == lead) continue;
    free(it->files);
    it->files = NULL;
    it->file_count = 0;
    it->state = MC_IMPORT_SKIPPED;
    it->outcome = MC_IMPORT_OUTCOME_MOVED;
    it->unreachable = 0;
    free(it->error);
    it->error = NULL;
  }
  free(lead->files);
  lead->files = order;
  lead->file_count = files;
  free(lead->album);
  lead->album = title;
  candidates_free(lead->cands, lead->cand_count);
  lead->cands = l.c;
  lead->cand_count = l.n;
  place_own(lead);
  lead->joined = n;
  mc_mutex_unlock(&imp->lock);

  for (int m = 0; m < n; m++)
    if (members[m] != first) emit(imp, MC_IMPORT_EV_ITEM_CHANGED, members[m]);
  set_review(imp, first, NULL);
  return 1;
}

/* --- Other discs ---
 *
 * An item can be only some discs of the release it matches best, its other discs grouped
 * apart (another folder, another album tag) and not matched yet. Rather than ask the user
 * about part of an album, the item is held: it stays in PENDING, saying it's waiting for its
 * other discs, while items that may be them are still to be matched. An item whose
 * candidates have the same release, with its files on discs the held item has none on, is
 * joined into it as disc folders are (see join_discs). The held item goes to review once
 * its discs are all there, or once no item that may be them is left to match: at the end of
 * the matching at the latest. */

#define MAX_DISCS 64

typedef uint64_t disc_mask; /* bit d - 1 for disc d */

static disc_mask disc_bit(int disc) {
  return disc >= 1 && disc <= MAX_DISCS ? (disc_mask)1 << (disc - 1) : 0;
}

static int disc_count(disc_mask m) {
  int n = 0;
  for (; m; m &= m - 1) n++;
  return n;
}

/* The discs of a release that files go on: not a DVD-Video beside the CD (see
 * mc_track_left_out), which nothing waits for. */
static disc_mask release_discs(const mb_release *rel) {
  disc_mask m = 0;
  for (int i = 0; i < rel->track_count; i++)
    if (!mc_track_left_out(rel, i)) m |= disc_bit(rel->tracks[i].disc);
  return m;
}

/* The discs of a release candidate that its map puts a file on. */
static disc_mask discs_with_files(const candidate *c, int file_count) {
  disc_mask m = 0;
  for (int i = 0; c->map && i < file_count; i++)
    if (c->map[i] >= 0 && c->map[i] < c->rel.track_count) m |= disc_bit(c->rel.tracks[c->map[i]].disc);
  return m;
}

/* The discs of an item's best candidate that it has no file on, if that's a release. */
static disc_mask lacking_discs(const item *it) {
  if (it->kind != MC_IMPORT_ALBUM || it->cand_count == 0 || it->cands[0].from_recording) return 0;
  const candidate *c = &it->cands[0];
  disc_mask have = discs_with_files(c, it->file_count);
  return have ? release_discs(&c->rel) & ~have : 0;
}

/* The title an item's album tag names, without a disc ("Title Disc2": "Title"); malloc'd. */
static char *album_title(const item *it) {
  int disc;
  char *title = disc_album(it, &disc);
  return title ? title : mc_strdup(it->album);
}

/* Whether item `other` may be discs that item idx's best candidate has and idx lacks: an album
 * not matched yet, with no more files than those discs have tracks, whose files carry that
 * release's id or whose title (without a disc) is idx's or the release's. */
static int may_be_other_discs(mc_import *imp, int idx, int other) {
  const item *it = &imp->items[idx], *o = &imp->items[other];
  if (other == idx || o->state != MC_IMPORT_PENDING || o->held || o->kind != MC_IMPORT_ALBUM ||
      o->file_count == 0)
    return 0;
  disc_mask lacking = lacking_discs(it);
  if (!lacking) return 0;
  const mb_release *rel = &it->cands[0].rel;
  int room = 0;
  for (int i = 0; i < rel->track_count; i++)
    room += (disc_bit(rel->tracks[i].disc) & lacking) != 0 && !mc_track_left_out(rel, i);
  if (o->file_count > room) return 0;
  for (int i = 0; rel->id && i < o->file_count; i++) {
    const char *id = imp->files[o->files[i]].tags.mb_albumid;
    if (id && strcmp(id, rel->id) == 0) return 1;
  }
  char *mine = album_title(it), *theirs = album_title(o);
  int same = same_text(theirs, mine) || same_text(theirs, rel->title);
  free(mine);
  free(theirs);
  return same;
}

static int other_discs_pending(mc_import *imp, int idx) {
  for (int i = 0; i < imp->item_count; i++)
    if (may_be_other_discs(imp, idx, i)) return 1;
  return 0;
}

/* Holds item idx (see above), or updates how many discs it's waiting for. */
static void hold(mc_import *imp, int idx) {
  int lacking = disc_count(lacking_discs(&imp->items[idx]));
  imp->items[idx].held = 1;
  char *why = mc_format_alloc(mc_str_plural(MC_STR_IMPORT_WAITING_FOR_DISCS, lacking), MC_D(lacking));
  set_state(imp, idx, MC_IMPORT_PENDING, why);
  mc_free(why);
}

/* Puts a held item in review after all, saying so if other discs were joined into it. */
static void unhold(mc_import *imp, int idx) {
  item *it = &imp->items[idx];
  it->held = 0;
  if (it->joined) {
    int n = it->cand_count ? disc_count(discs_with_files(&it->cands[0], it->file_count)) : 0;
    it->joined = n < 2 ? 2 : n;
  }
  set_review(imp, idx, NULL);
}

/* Puts the held items whose other discs can't come any more in review; with all, every one. */
static void release_held(mc_import *imp, int all) {
  for (int i = 0; i < imp->item_count; i++)
    if (imp->items[i].held && (all || !other_discs_pending(imp, i))) unhold(imp, i);
}

static int release_candidate(const item *it, const char *id) {
  for (int i = 0; id && i < it->cand_count; i++)
    if (!it->cands[i].from_recording && it->cands[i].rel.id && strcmp(it->cands[i].rel.id, id) == 0)
      return i;
  return -1;
}

/* Whether item b is discs that held item a lacks: b's candidate for a's best release (its
 * index into *k) pairs at least half of b's files, all on discs a has no file on. */
static int fits_held(const item *a, const item *b, int *k) {
  const candidate *ca = &a->cands[0];
  if ((*k = release_candidate(b, ca->rel.id)) < 0) return 0;
  const candidate *cb = &b->cands[*k];
  disc_mask have = discs_with_files(ca, a->file_count), adds = discs_with_files(cb, b->file_count);
  int paired = 0;
  for (int i = 0; i < b->file_count; i++) paired += cb->map[i] >= 0;
  return adds && !(adds & have) && paired * 2 >= b->file_count;
}

/* Scores release candidate c against the files in tags, with the better of the album title
 * and artist given and those it was scored with, into *out (its map malloc'd). */
static int score_joined(const candidate *c, const mc_tags *tags, int n, const char *album,
                        const char *artist, candidate *out) {
  memset(out, 0, sizeof *out);
  out->distance = 2.0;
  int *map = malloc((size_t)n * sizeof *map);
  if (!map || !(out->map = malloc((size_t)n * sizeof *out->map))) {
    free(map);
    return 0;
  }
  const char *albums[2] = {album, c->album}, *artists[2] = {artist, c->artist};
  for (int t = 0; t < 2; t++) {
    if (t && !albums[t] && !artists[t]) continue;
    mc_release_score score;
    if (mc_score_release(&c->rel, tags, n, albums[t], artists[t], map, &score) != MC_OK ||
        score.distance >= out->distance)
      continue;
    out->distance = score.distance;
    out->missing = score.missing;
    out->extra = score.extra;
    out->weak = score.weak;
    memcpy(out->map, map, (size_t)n * sizeof *map);
    scored_with(out, albums[t], artists[t]);
  }
  free(map);
  if (out->distance > 1.0) {
    candidate_clear(out);
    return 0;
  }
  return 1;
}

/* Joins item b into held item a: a gets b's files, in disc order (a file with no disc tag
 * takes the disc of the track it was paired with; b's candidate k says b's), and as
 * candidates the releases of both scored against all of them; b is skipped as moved.
 * Returns zero, with nothing changed, when out of memory, or if the user has asked for either to
 * keep its existing tags. */
static int join_held(mc_import *imp, int ai, int bi, int k) {
  item *a = &imp->items[ai], *b = &imp->items[bi];
  int files = a->file_count + b->file_count, sources = a->cand_count + b->cand_count;
  int *order = malloc((size_t)files * sizeof *order);
  mc_tags *tags = malloc((size_t)files * sizeof *tags);
  candidate *scored = calloc((size_t)sources, sizeof *scored);
  char *title = album_title(a);
  if (!order || !tags || !scored || !title) {
    free(order);
    free(tags);
    free(scored);
    free(title);
    return 0;
  }

  mc_mutex_lock(&imp->lock);
  int as_is = a->as_is || b->as_is;
  for (int m = 0; m < 2 && !as_is; m++) {
    const item *it = m ? b : a;
    const candidate *c = m ? &b->cands[k] : &a->cands[0];
    for (int i = 0; i < it->file_count; i++) {
      mc_tags *t = &imp->files[it->files[i]].tags;
      if (!t->disc && c->map[i] >= 0) t->disc = c->rel.tracks[c->map[i]].disc;
    }
  }
  mc_mutex_unlock(&imp->lock);
  for (int i = 0; i < files; i++) {
    int f = i < a->file_count ? a->files[i] : b->files[i - a->file_count], at;
    for (at = i; at > 0 && file_order(&imp->files[order[at - 1]], &imp->files[f]) > 0; at--) order[at] = order[at - 1];
    order[at] = f;
  }
  for (int i = 0; i < files; i++) tags[i] = match_tags(imp, order[i]);

  /* Each release once, whichever item found it; recordings were for one file, not these. */
  int n = 0;
  for (int s = 0; s < sources; s++) {
    const candidate *c = s < a->cand_count ? &a->cands[s] : &b->cands[s - a->cand_count];
    int seen = c->from_recording || !c->rel.id;
    for (int j = 0; j < s && !seen; j++) {
      const candidate *o = j < a->cand_count ? &a->cands[j] : &b->cands[j - a->cand_count];
      seen = !o->from_recording && o->rel.id && strcmp(o->rel.id, c->rel.id) == 0;
    }
    if (!seen && score_joined(c, tags, files, title, a->artist, &scored[s])) n++;
    else scored[s].distance = -1.0; /* not taken */
  }
  free(tags);
  candidate *cands = n ? malloc((size_t)n * sizeof *cands) : NULL;
  mc_mutex_lock(&imp->lock);
  as_is |= a->as_is || b->as_is;
  if (!n || !cands || as_is) {
    mc_mutex_unlock(&imp->lock);
    free(cands);
    for (int s = 0; s < sources; s++)
      if (scored[s].distance >= 0) candidate_clear(&scored[s]);
    free(scored);
    free(order);
    free(title);
    return 0;
  }
  for (int s = 0, at = 0; s < sources; s++) {
    candidate *c = s < a->cand_count ? &a->cands[s] : &b->cands[s - a->cand_count];
    if (scored[s].distance < 0) {
      candidate_clear(c);
      continue;
    }
    candidate *to = &cands[at++];
    *to = scored[s];
    to->rel = c->rel; /* moves over */
    free(c->map);
    free(c->album);
    free(c->artist);
  }
  free(scored);
  if (n > 1) qsort(cands, (size_t)n, sizeof *cands, compare_candidates);
  free(a->cands);
  a->cands = cands;
  a->cand_count = n;
  place_own(a);
  free(a->files);
  a->files = order;
  a->file_count = files;
  free(a->album);
  a->album = title;
  a->joined = 1;
  free(b->cands);
  b->cands = NULL;
  b->cand_count = 0;
  free(b->files);
  b->files = NULL;
  b->file_count = 0;
  b->state = MC_IMPORT_SKIPPED;
  b->outcome = MC_IMPORT_OUTCOME_MOVED;
  free(b->error);
  b->error = NULL;
  mc_mutex_unlock(&imp->lock);
  emit(imp, MC_IMPORT_EV_ITEM_CHANGED, bi);

  /* Still lacking discs that may come: held on, else for the user (never accepted as is,
   * like joined disc folders). */
  if (lacking_discs(a) && other_discs_pending(imp, ai)) hold(imp, ai);
  else unhold(imp, ai);
  return 1;
}

/* For an album about to wait for the user: joins it into a held item whose other discs it
 * is, or holds it while its own may still come (see above). Returns nonzero if it did. */
static int defer_for_discs(mc_import *imp, int idx) {
  const item *it = &imp->items[idx];
  if (it->kind != MC_IMPORT_ALBUM || it->cand_count == 0) return 0;
  for (int i = 0; i < imp->item_count; i++) {
    int k;
    if (i != idx && imp->items[i].held && imp->items[i].cand_count &&
        fits_held(&imp->items[i], it, &k) && join_held(imp, i, idx, k))
      return 1;
  }
  if (!lacking_discs(it) || !other_discs_pending(imp, idx)) return 0;
  hold(imp, idx);
  return 1;
}

static int busy(mc_import_state s) {
  return s == MC_IMPORT_PENDING || s == MC_IMPORT_MATCHING || s == MC_IMPORT_WRITING;
}

/* Counts a candidate's missing tracks and extra files from its map (as
 * mc_score_release_map does: left-out tracks aren't missing). */
static void recount(candidate *c, int file_count) {
  int matched = 0, tracks = 0;
  for (int j = 0; j < c->rel.track_count; j++) tracks += !mc_track_left_out(&c->rel, j);
  c->missing = tracks;
  for (int i = 0; i < file_count; i++) {
    matched += c->map[i] >= 0;
    c->missing -= c->map[i] >= 0 && !mc_track_left_out(&c->rel, c->map[i]);
  }
  c->extra = file_count - matched;
}

/* Takes file `file` out of item `from`'s files and its candidates' maps: returns its index
 * into mc_import.files. The caller holds the lock and rescores what's left. */
static int take_file_locked(mc_import *imp, int from, int file) {
  item *b = &imp->items[from];
  int taken = b->files[file];
  int rest = b->file_count - file - 1;
  memmove(&b->files[file], &b->files[file + 1], (size_t)rest * sizeof *b->files);
  for (int k = 0; k < b->cand_count; k++) {
    int *map = b->cands[k].map;
    memmove(&map[file], &map[file + 1], (size_t)rest * sizeof *map);
  }
  b->file_count--;
  for (int k = 0; k < b->cand_count; k++) recount(&b->cands[k], b->file_count);
  return taken;
}

/* Moves file `file` of item `from` to the end of item `to`'s files, unmatched in every
 * candidate of `to`. The caller holds the lock. Returns the file's index in `to`, or -1 when
 * out of memory (nothing has moved then). */
static int move_file_locked(mc_import *imp, int to, int from, int file) {
  item *a = &imp->items[to];
  int n = a->file_count + 1;
  int *files = realloc(a->files, (size_t)n * sizeof *files);
  if (!files) return -1;
  a->files = files;
  for (int k = 0; k < a->cand_count; k++) {
    int *map = realloc(a->cands[k].map, (size_t)n * sizeof *map);
    if (!map) return -1; /* the maps that grew are only bigger */
    a->cands[k].map = map;
  }
  a->files[a->file_count] = take_file_locked(imp, from, file);
  for (int k = 0; k < a->cand_count; k++) a->cands[k].map[a->file_count] = -1;
  a->file_count = n;
  for (int k = 0; k < a->cand_count; k++) recount(&a->cands[k], n);
  return n - 1;
}

/* An item left with no files once they've all gone to others. The caller holds the lock. */
static void left_empty(item *it) {
  it->state = MC_IMPORT_SKIPPED;
  it->outcome = MC_IMPORT_OUTCOME_MOVED;
  it->unreachable = 0;
  free(it->error);
  it->error = NULL;
}

static int own_track(const candidate *c, int disc, int number) {
  for (int j = 0; j < c->rel.track_count; j++)
    if (c->rel.tracks[j].disc == disc && c->rel.tracks[j].number == number) return j;
  return -1;
}

/* REQ_ASSIGN (mc_import_assign): the file becomes the track, then the item is written. */
static void assign_file(mc_import *imp, mc_library *lib, const request *r) {
  mc_mutex_lock(&imp->lock);
  item *it = &imp->items[r->item];
  item *from = &imp->items[r->from_item];
  /* Checked when queued, but requests before this one may have changed the items. */
  const candidate *was = cand_of(it, r->match);
  int own = r->match == OWN_MATCH;
  int track = own && was ? own_track(was, r->own_disc, r->own_number) : r->track;
  int ok = !busy(it->state) && !busy(from->state) && was && track >= 0 && track < was->rel.track_count &&
           r->file >= 0 && r->file < from->file_count;
  int file = r->file;
  if (ok && r->from_item != r->item) {
    file = move_file_locked(imp, r->item, r->from_item, r->file);
    ok = file >= 0;
    if (ok && from->file_count == 0) left_empty(from);
    if (ok && own) {
      build_own(imp, it); /* for the files it has now, which can make it longer */
      ok = own_valid(it);
      if (ok) track = own_track(&it->own, r->own_disc, r->own_number);
    }
    ok = ok && track >= 0 && track < cand_of(it, r->match)->rel.track_count;
  }
  if (ok) {
    candidate *c = cand_of(it, r->match);
    for (int i = 0; i < it->file_count; i++)
      if (c->map[i] == track) c->map[i] = -1; /* the file that was on it stays, unmatched */
    c->map[file] = track;
    if (own) score_own(it);
    else recount(c, it->file_count);
    /* Scored again with the files as they are now, so a match that was low only for want of
     * this track goes up. The order stays: matches are referred to by index. */
    for (int k = 0; k < it->cand_count; k++) rescore_map(imp, it, &it->cands[k]);
    for (int k = 0; r->from_item != r->item && k < from->cand_count; k++) rescore_map(imp, from, &from->cands[k]);
  }
  mc_mutex_unlock(&imp->lock);
  if (!ok) return;
  if (r->from_item != r->item) emit(imp, MC_IMPORT_EV_ITEM_CHANGED, r->from_item);
  /* "Existing tags" waits for the user to number the rest and use it; a release is used. */
  if (own) emit(imp, MC_IMPORT_EV_ITEM_CHANGED, r->item);
  else write_item(imp, lib, r->item, r->match);
}

/* REQ_UNMATCH: the file leaves the track it's on in that match, for the user to put on
 * another. In a release, the files on tracks only by their numbers stay where they are, as
 * the user placed them, and no file goes on its number's track any more. */
static void unmatch_file(mc_import *imp, const request *r) {
  mc_mutex_lock(&imp->lock);
  item *it = &imp->items[r->item];
  candidate *c = cand_of(it, r->match);
  int ok = c && !c->from_recording && it->state == MC_IMPORT_REVIEW && r->file >= 0 && r->file < it->file_count;
  if (ok && r->match != OWN_MATCH && !c->no_fill) {
    int *numbered = map_with_numbers(imp, it, c);
    for (int i = 0; numbered && i < it->file_count; i++) c->map[i] = MC_MAP_TRACK(numbered[i]);
    free(numbered);
    c->no_fill = 1;
  }
  if (ok) {
    c->map[r->file] = -1;
    if (r->match == OWN_MATCH) score_own(it);
    else {
      recount(c, it->file_count);
      rescore_map(imp, it, c);
    }
  }
  mc_mutex_unlock(&imp->lock);
  if (ok) emit(imp, MC_IMPORT_EV_ITEM_CHANGED, r->item);
}

/* --- Removing files (mc_import_remove, mc_import_put_back) --- */

static const char *pair_key(const candidate *c) {
  if (c->from_recording) return c->rel.track_count > 0 ? c->rel.tracks[0].recording_id : NULL;
  return c->rel.id;
}

static void removed_free(removed_file *r) {
  for (int i = 0; i < r->pair_count; i++) free(r->pairs[i].key);
  free(r->pairs);
}

static int removable(const item *it, int file) {
  return it->state == MC_IMPORT_REVIEW && file >= 0 && file < it->file_count;
}

static int can_put_back(const item *it, int removed) {
  int open = it->state == MC_IMPORT_REVIEW ||
             (it->state == MC_IMPORT_SKIPPED && it->outcome == MC_IMPORT_OUTCOME_REMOVED);
  return open && removed >= 0 && removed < it->removed_count;
}

/* REQ_REMOVE: file `file` leaves the item's files for its removed list, and the candidates
 * are scored again without it. */
static void remove_file(mc_import *imp, const request *r) {
  mc_mutex_lock(&imp->lock);
  item *it = &imp->items[r->item];
  int ok = removable(it, r->file);
  removed_file *list = ok ? realloc(it->removed, ((size_t)it->removed_count + 1) * sizeof *list) : NULL;
  ok = list != NULL;
  if (ok) {
    it->removed = list;
    removed_file *rf = &list[it->removed_count];
    rf->file = it->files[r->file];
    rf->pair_count = 0;
    rf->pairs = calloc((size_t)it->cand_count + 1, sizeof *rf->pairs);
    for (int k = 0; rf->pairs && k < it->cand_count; k++) {
      const candidate *c = &it->cands[k];
      const char *key = pair_key(c);
      if (c->map[r->file] < 0 || !key) continue;
      removed_pair *p = &rf->pairs[rf->pair_count];
      if (!(p->key = mc_strdup(key))) continue;
      p->from_recording = c->from_recording;
      p->track = c->map[r->file];
      rf->pair_count++;
    }
    it->removed_count++;

    int rest = it->file_count - r->file - 1;
    memmove(&it->files[r->file], &it->files[r->file + 1], (size_t)rest * sizeof *it->files);
    for (int k = 0; k < it->cand_count; k++) {
      int *map = it->cands[k].map;
      memmove(&map[r->file], &map[r->file + 1], (size_t)rest * sizeof *map);
    }
    it->file_count--;
    for (int k = 0; k < it->cand_count; k++) {
      recount(&it->cands[k], it->file_count);
      rescore_map(imp, it, &it->cands[k]);
    }
    if (it->file_count == 0) {
      it->state = MC_IMPORT_SKIPPED;
      it->outcome = MC_IMPORT_OUTCOME_REMOVED;
    }
  }
  mc_mutex_unlock(&imp->lock);
  if (ok) emit(imp, MC_IMPORT_EV_ITEM_CHANGED, r->item);
}

/* The track removed file rf should have in candidate c when it's put back as file `at` of
 * the item (whose map has no pair for it yet), or -1. */
static int put_back_track(mc_import *imp, const item *it, const candidate *c, const removed_file *rf, int at) {
  const char *key = pair_key(c);
  int want = -1;
  for (int i = 0; key && i < rf->pair_count; i++)
    if (rf->pairs[i].from_recording == c->from_recording && strcmp(rf->pairs[i].key, key) == 0)
      want = rf->pairs[i].track;
  if (want >= c->rel.track_count) want = -1;
  for (int i = 0; want >= 0 && i < it->file_count; i++)
    if (i != at && c->map[i] == want) want = -1; /* taken since */
  if (want >= 0) return want;
  mc_tags file_tags = match_tags(imp, rf->file);
  const mc_tags *tags = &file_tags;
  if (c->from_recording) {
    for (int i = 0; i < it->file_count; i++)
      if (i != at && c->map[i] == 0) return -1;
    return c->rel.track_count > 0 ? 0 : -1;
  }
  return mc_best_free_track(&c->rel, tags, c->map, it->file_count);
}

/* REQ_PUT_BACK: removed file `file` goes back among the item's files, paired again. */
static void put_back_file(mc_import *imp, const request *r) {
  mc_mutex_lock(&imp->lock);
  item *it = &imp->items[r->item];
  int ok = can_put_back(it, r->file);
  int n = it->file_count + 1;
  int *files = ok ? realloc(it->files, (size_t)n * sizeof *files) : NULL;
  ok = files != NULL;
  if (ok) it->files = files;
  for (int k = 0; ok && k < it->cand_count; k++) {
    int *map = realloc(it->cands[k].map, (size_t)n * sizeof *map);
    if (!map) ok = 0; /* the arrays that grew are only bigger */
    else it->cands[k].map = map;
  }
  if (ok) {
    removed_file rf = it->removed[r->file];
    int at = 0;
    while (at < it->file_count && file_order(&imp->files[it->files[at]], &imp->files[rf.file]) <= 0) at++;
    int rest = it->file_count - at;
    memmove(&it->files[at + 1], &it->files[at], (size_t)rest * sizeof *it->files);
    it->files[at] = rf.file;
    for (int k = 0; k < it->cand_count; k++) {
      int *map = it->cands[k].map;
      memmove(&map[at + 1], &map[at], (size_t)rest * sizeof *map);
      map[at] = -1;
    }
    it->file_count = n;
    for (int k = 0; k < it->cand_count; k++) {
      candidate *c = &it->cands[k];
      c->map[at] = put_back_track(imp, it, c, &rf, at);
      recount(c, n);
      rescore_map(imp, it, c);
    }
    removed_free(&rf);
    memmove(&it->removed[r->file], &it->removed[r->file + 1],
            (size_t)(it->removed_count - r->file - 1) * sizeof *it->removed);
    it->removed_count--;
    if (it->state == MC_IMPORT_SKIPPED) {
      it->state = MC_IMPORT_REVIEW;
      it->outcome = MC_IMPORT_OUTCOME_NONE;
    }
  }
  mc_mutex_unlock(&imp->lock);
  if (ok) emit(imp, MC_IMPORT_EV_ITEM_CHANGED, r->item);
}

/* --- Treat as single, send to album (mc_import_split, mc_import_move) --- */

static int splittable(const item *it, int file) {
  return it->state == MC_IMPORT_REVIEW && file >= 0 && file < it->file_count &&
         (it->file_count > 1 || it->kind == MC_IMPORT_ALBUM);
}

static int movable(const mc_import *imp, int from, int file, int to) {
  if (from < 0 || from >= imp->item_count || to < 0 || to >= imp->item_count || from == to) return 0;
  const item *a = &imp->items[from], *b = &imp->items[to];
  return a->state == MC_IMPORT_REVIEW && b->state == MC_IMPORT_REVIEW && b->kind == MC_IMPORT_ALBUM &&
         file >= 0 && file < a->file_count;
}

/* The track of candidate c that the item's file at `at` (mc_import.files[file]) suits best
 * among those no other file has, or -1. */
static int free_track(mc_import *imp, const item *it, const candidate *c, int file, int at) {
  if (c->from_recording) {
    for (int i = 0; i < it->file_count; i++)
      if (i != at && c->map[i] == 0) return -1;
    return c->rel.track_count > 0 ? 0 : -1;
  }
  mc_tags tags = match_tags(imp, file);
  return mc_best_free_track(&c->rel, &tags, c->map, it->file_count);
}

/* REQ_SPLIT: the file becomes a single of its own, searched for as one. A lone file of an
 * album item becomes a single where it is; otherwise it's a new item at the end. */
static void split_file(mc_import *imp, mc_library *lib, const request *r) {
  mc_mutex_lock(&imp->lock);
  int ok = splittable(&imp->items[r->item], r->file), idx = -1;
  if (ok && imp->items[r->item].file_count == 1) {
    item *it = &imp->items[r->item];
    candidates_free(it->cands, it->cand_count);
    it->cands = NULL;
    it->cand_count = 0;
    it->chosen = -1;
    clear_own(it);
    it->kind = MC_IMPORT_SINGLE;
    it->rip = it->rip_untitled = it->searched_wider = it->unreachable = 0;
    it->joined = 0; /* one file is no album of joined discs any more */
    free(it->artist);
    free(it->album);
    free(it->error);
    it->artist = it->album = it->error = NULL;
    name_single(imp, it);
    it->state = MC_IMPORT_PENDING;
    idx = r->item;
  } else if (ok) {
    if (imp->item_count == imp->item_cap) {
      int cap = imp->item_cap ? imp->item_cap * 2 : 16;
      item *grown = realloc(imp->items, (size_t)cap * sizeof *grown);
      if (grown) {
        imp->items = grown;
        imp->item_cap = cap;
      }
    }
    int *files = imp->item_count < imp->item_cap ? malloc(sizeof *files) : NULL;
    ok = files != NULL;
    if (ok) {
      int file = take_file_locked(imp, r->item, r->file);
      item *src = &imp->items[r->item];
      for (int k = 0; k < src->cand_count; k++) rescore_map(imp, src, &src->cands[k]);
      char *dir = dirname_of(imp->files[file].path);
      idx = imp->item_count;
      item *it = &imp->items[idx];
      item_init(it, MC_IMPORT_SINGLE, dir);
      free(dir);
      it->files = files;
      it->files[0] = file;
      it->file_count = 1;
      name_single(imp, it);
      it->state = MC_IMPORT_PENDING;
      imp->item_count++;
    }
  }
  mc_mutex_unlock(&imp->lock);
  if (!ok) return;
  if (idx != r->item) {
    emit(imp, MC_IMPORT_EV_ITEM_ADDED, idx);
    emit(imp, MC_IMPORT_EV_ITEM_CHANGED, r->item);
  }
  emit(imp, MC_IMPORT_EV_ITEM_CHANGED, idx);
  auto_match(imp, lib, idx);
}

/* REQ_MOVE: the file joins another album in review, each of its candidates pairing it with
 * the free track it suits best, and both are scored again. Neither is written. */
static void move_file(mc_import *imp, const request *r) {
  mc_mutex_lock(&imp->lock);
  int ok = movable(imp, r->from_item, r->file, r->item);
  if (ok) {
    int at = move_file_locked(imp, r->item, r->from_item, r->file);
    ok = at >= 0;
    if (ok) {
      item *to = &imp->items[r->item], *from = &imp->items[r->from_item];
      for (int k = 0; k < to->cand_count; k++) {
        candidate *c = &to->cands[k];
        c->map[at] = free_track(imp, to, c, to->files[at], at);
        recount(c, to->file_count);
      }
      for (int k = 0; k < to->cand_count; k++) rescore_map(imp, to, &to->cands[k]);
      for (int k = 0; k < from->cand_count; k++) rescore_map(imp, from, &from->cands[k]);
      if (from->file_count == 0) left_empty(from);
    }
  }
  mc_mutex_unlock(&imp->lock);
  if (!ok) return;
  emit(imp, MC_IMPORT_EV_ITEM_CHANGED, r->from_item);
  emit(imp, MC_IMPORT_EV_ITEM_CHANGED, r->item);
}

static void add_paths(mc_import *imp, mc_library *lib, request *r);

static void handle_request(mc_import *imp, mc_library *lib, request *r) {
  if (r->kind == REQ_ADD) {
    add_paths(imp, lib, r);
    return;
  }
  if (r->while_waiting) { /* done already, when the item's turn came? */
    mc_mutex_lock(&imp->lock);
    int as_is = imp->items[r->item].as_is;
    mc_mutex_unlock(&imp->lock);
    if (!as_is) return;
  }
  if (!lib) {
    set_state(imp, r->item, MC_IMPORT_FAILED, mc_str(MC_STR_LIBRARY_OPEN_FAILED));
    return;
  }
  if (!find_targets(imp, r)) return;
  switch (r->kind) {
    case REQ_ACCEPT: {
      mc_mutex_lock(&imp->lock);
      int ok = cand_of(&imp->items[r->item], r->match) != NULL;
      mc_mutex_unlock(&imp->lock);
      if (ok) write_item(imp, lib, r->item, r->match);
      break;
    }
    case REQ_AS_IS: write_item(imp, lib, r->item, -1); break;
    case REQ_SKIP: set_state(imp, r->item, MC_IMPORT_SKIPPED, NULL); break;
    case REQ_SEARCH:
      if (match_item(imp, lib, r->item, r->artist, r->title)) probe(imp);
      break;
    case REQ_ASSIGN: assign_file(imp, lib, r); break;
    case REQ_UNMATCH: unmatch_file(imp, r); break;
    case REQ_REMOVE: remove_file(imp, r); break;
    case REQ_PUT_BACK: put_back_file(imp, r); break;
    case REQ_SPLIT: split_file(imp, lib, r); break;
    case REQ_MOVE: move_file(imp, r); break;
    case REQ_ADD: break; /* above */
    case REQ_WIDER:
      /* The frontends offer it only while online; if that changed meanwhile, wait. */
      if (online(imp) && widen_item(imp, r->item)) probe(imp);
      break;
    case REQ_RETRY: {
      /* Only if nothing else happened to the item since it was queued. */
      mc_mutex_lock(&imp->lock);
      const item *it = &imp->items[r->item];
      int waiting = it->state == MC_IMPORT_REVIEW && it->unreachable;
      mc_mutex_unlock(&imp->lock);
      if (waiting && !join_discs(imp, r->item)) auto_match(imp, lib, r->item);
      break;
    }
  }
  /* Files moved between items, removed or put back: their "Existing tags" match again. */
  for (int i = 0; i < imp->item_count; i++) {
    mc_mutex_lock(&imp->lock);
    int remade = refresh_own(imp, &imp->items[i]);
    mc_mutex_unlock(&imp->lock);
    if (remade) emit(imp, MC_IMPORT_EV_ITEM_CHANGED, i);
  }
}

/* Takes the next request, or NULL. With wait, blocks until there is one or the session is
 * cancelled; while offline it also checks every so often whether MusicBrainz is back. */
static request *next_request(mc_import *imp, int wait) {
  mc_mutex_lock(&imp->lock);
  while (wait && !imp->cancel && !imp->head) {
    if (!imp->offline || imp->skip_tagging) {
      mc_cond_wait(&imp->wake, &imp->lock);
      continue;
    }
    uint64_t now = mc_mono_ms();
    if (now < imp->next_probe_ms) {
      mc_cond_wait_ms(&imp->wake, &imp->lock, (uint32_t)(imp->next_probe_ms - now));
      continue;
    }
    mc_mutex_unlock(&imp->lock);
    probe(imp); /* queues retries if MusicBrainz is back */
    mc_mutex_lock(&imp->lock);
  }
  request *r = imp->cancel ? NULL : imp->head;
  if (r) {
    imp->working = 1;
    imp->head = r->next;
    if (!imp->head) imp->tail = NULL;
  }
  mc_mutex_unlock(&imp->lock);
  return r;
}

static void drain_requests(mc_import *imp, mc_library *lib) {
  request *r;
  while ((r = next_request(imp, 0))) {
    handle_request(imp, lib, r);
    request_free(r);
  }
}

/* --- Zips --- */

static int cancel_check(void *user) {
  return cancelled(user);
}

/* Keeps a zip found while scanning, to extract once the path it's in is walked. Non-zero to
 * stop the walk (out of memory). */
static int note_zip(mc_import *imp, const char *path) {
  if (imp->found_zip_count == imp->found_zip_cap) {
    int cap = imp->found_zip_cap ? imp->found_zip_cap * 2 : 8;
    char **grown = realloc(imp->found_zips, (size_t)cap * sizeof *grown);
    if (!grown) return 1;
    imp->found_zips = grown;
    imp->found_zip_cap = cap;
  }
  if (!(imp->found_zips[imp->found_zip_count] = mc_strdup(path))) return 1;
  imp->found_zip_count++;
  return 0;
}

static int compare_path_strings(const void *a, const void *b) {
  return path_cmp(*(char *const *)a, *(char *const *)b);
}

static const char *zip_file_name(const char *path) {
  const char *sep = last_sep(path);
  return sep ? sep + 1 : path;
}

/* Creates the session's staging folder, once. */
static const char *staging_root(mc_import *imp) {
  if (imp->staging) return imp->staging;
  char *parent = imp->staging_parent ? mc_strdup(imp->staging_parent) : mc_temp_dir();
  if (!parent) return NULL;
  for (int attempt = 0; attempt < 8 && !imp->staging; attempt++) {
    unsigned char rnd[6];
    if (mc_random_bytes(rnd, sizeof rnd) != MC_OK) break;
    size_t n = strlen(parent) + 32;
    char *dir = malloc(n);
    if (!dir) break;
    snprintf(dir, n, "%s%ckithsong-import-%02x%02x%02x%02x%02x%02x", parent, MC_PATH_SEP, rnd[0],
             rnd[1], rnd[2], rnd[3], rnd[4], rnd[5]);
    if (!mc_file_exists(dir) && mc_mkdirs(dir) == MC_OK) imp->staging = dir;
    else free(dir);
  }
  free(parent);
  return imp->staging;
}

static void add_zip_failure(mc_import *imp, const char *path, const char *error) {
  struct zip_failure *grown =
      realloc(imp->zip_failures, (size_t)(imp->zip_failure_count + 1) * sizeof *grown);
  if (!grown) return;
  imp->zip_failures = grown;
  grown[imp->zip_failure_count].path = mc_strdup(path);
  grown[imp->zip_failure_count].error = mc_strdup(error);
  imp->zip_failure_count++;
}

/* path is music in a format (its extension) that can't be played: a failed item for its folder,
 * once for each format. */
static void note_unplayable(mc_import *imp, const char *path, const char *format) {
  char *dir = dirname_of(path);
  char *why = mc_format_alloc(mc_str(MC_STR_IMPORT_ERROR_FORMAT), MC_S(format));
  int noted = 0;
  for (int i = 0; dir && why && i < imp->zip_failure_count && !noted; i++) {
    const struct zip_failure *z = &imp->zip_failures[i];
    noted = z->path && z->error && strcmp(z->path, dir) == 0 && strcmp(z->error, why) == 0;
  }
  if (dir && why && !noted) add_zip_failure(imp, dir, why);
  free(dir);
  mc_free(why);
}

/* Extracts the zip at path into the staging folder, returning the folder to scan (malloc'd),
 * or NULL with a failure noted. */
static char *stage_zip(mc_import *imp, const char *path) {
  /* A Kithsong library export isn't music: it's refused before anything is extracted, or
   * checked against the limits below, which it would likely exceed (it's the whole library).
   * Only its directory and manifest are read. */
  mc_archive_info info = {0};
  mc_library_archive_info(path, &info);
  if (info.is_export) {
    add_zip_failure(imp, path, mc_str(MC_STR_IMPORT_ERROR_LIBRARY_EXPORT));
    return NULL;
  }
  const char *root = staging_root(imp);
  if (!root) {
    add_zip_failure(imp, path, mc_str(MC_STR_IMPORT_ERROR_ZIP_WRITE));
    return NULL;
  }
  const char *name = zip_file_name(path);
  int stem = (int)(strlen(name) - 4); /* without ".zip" */
  size_t n = strlen(root) + (size_t)stem + 16;
  char *dest = malloc(n);
  if (!dest) {
    add_zip_failure(imp, path, mc_str(MC_STR_IMPORT_ERROR_NOMEM));
    return NULL;
  }
  /* Two zips of the same name get a folder each. */
  snprintf(dest, n, "%s%c%.*s", root, MC_PATH_SEP, stem, name);
  for (int i = 2; mc_file_exists(dest) && i < 1000; i++)
    snprintf(dest, n, "%s%c%.*s (%d)", root, MC_PATH_SEP, stem, name, i);

  mc_unzip_stats stats;
  mc_unzip_result r = mc_unzip(path, dest, MC_UNZIP_MAX_BYTES, &imp->zip_budget, cancel_check, imp, &stats);
  /* Files too big for this build stay in the zip. Audio is a failed item under the zip's path,
   * as scan_file() makes of one outside a zip; anything else, which isn't imported, goes
   * unremarked. */
  for (int i = 0; r == MC_UNZIP_OK && i < stats.too_big_count; i++) {
    if (!audio_format(stats.too_big[i])) continue;
    char *where = mc_format_alloc("{0}/{1}", MC_S(path), MC_S(stats.too_big[i]));
    add_zip_failure(imp, where ? where : path, mc_str(MC_STR_IMPORT_ERROR_TOO_BIG));
    mc_free(where);
  }
  mc_unzip_stats_free(&stats);
  if (r == MC_UNZIP_OK) return dest;
  mc_remove_tree(dest);
  free(dest);
  char *text = NULL;
  switch (r) {
    case MC_UNZIP_TOO_BIG:
      text = mc_format_alloc(mc_str(MC_STR_IMPORT_ERROR_ZIP_TOO_BIG), MC_D(MC_UNZIP_MAX_BYTES >> 30));
      add_zip_failure(imp, path, text ? text : mc_str(MC_STR_IMPORT_ERROR_ZIP_BAD));
      mc_free(text);
      break;
    case MC_UNZIP_SESSION_FULL:
      text = mc_format_alloc(mc_str(MC_STR_IMPORT_ERROR_ZIP_SESSION_TOO_BIG), MC_D(imp->zip_budget.max >> 30));
      add_zip_failure(imp, path, text ? text : mc_str(MC_STR_IMPORT_ERROR_ZIP_BAD));
      mc_free(text);
      break;
    case MC_UNZIP_NO_SPACE: add_zip_failure(imp, path, mc_str(MC_STR_IMPORT_ERROR_ZIP_SPACE)); break;
    case MC_UNZIP_WRITE: add_zip_failure(imp, path, mc_str(MC_STR_IMPORT_ERROR_ZIP_WRITE)); break;
    case MC_UNZIP_NOMEM: add_zip_failure(imp, path, mc_str(MC_STR_IMPORT_ERROR_NOMEM)); break;
    case MC_UNZIP_CANCELLED: break;
    default: add_zip_failure(imp, path, mc_str(MC_STR_IMPORT_ERROR_ZIP_BAD)); break;
  }
  return NULL;
}

/* Scans one of the paths the session was given, then extracts and scans the zips it is or
 * holds (a folder that happens to end in .zip is a folder). In name order, so which zips fit
 * within the session's limit doesn't depend on how the folder lists them. One level deep:
 * zips that come out of a zip aren't extracted. */
static void scan_path(mc_import *imp, const char *path) {
  /* MC_OTHER_FILES_DIR is passed over in a scan of the library folder or a folder holding it,
   * not when it's what was given (or inside it). */
  char *full = mc_full_path(path), *key = full ? mc_path_key(full) : NULL;
  size_t n = imp->lib_dir ? strlen(imp->lib_dir) : 0;
  char *other = n ? malloc(n + sizeof MC_OTHER_FILES_DIR + 2) : NULL;
  if (other) snprintf(other, n + sizeof MC_OTHER_FILES_DIR + 2, "%s/%s", imp->lib_dir, MC_OTHER_FILES_DIR);
  char *other_full = other ? mc_full_path(other) : NULL, *other_key = other_full ? mc_path_key(other_full) : NULL;
  if (key && other_key) {
    size_t k = strlen(key), o = strlen(other_key);
    int holds = k < o && !strncmp(other_key, key, k) && (other_key[k] == '/' || (k && key[k - 1] == '/'));
    char *with_sep = holds ? malloc(o + 2) : NULL;
    if (with_sep) snprintf(with_sep, o + 2, "%s/", other_key);
    imp->other_files = with_sep;
  }
  free(full);
  free(key);
  free(other);
  free(other_full);
  free(other_key);
  mc_walk(path, scan_file, imp);
  free(imp->other_files);
  imp->other_files = NULL;
  if (imp->found_zip_count > 1)
    qsort(imp->found_zips, (size_t)imp->found_zip_count, sizeof *imp->found_zips, compare_path_strings);
  imp->in_zip = 1;
  for (int i = 0; i < imp->found_zip_count; i++) {
    char *dir = cancelled(imp) ? NULL : stage_zip(imp, imp->found_zips[i]);
    if (dir) mc_walk(dir, scan_file, imp);
    free(dir);
    free(imp->found_zips[i]);
  }
  imp->found_zip_count = 0;
  imp->in_zip = 0;
}

/* Adds an item for each zip that couldn't be extracted: no files, failed with the reason. */
static void add_zip_items(mc_import *imp, item_list *l) {
  for (int i = 0; i < imp->zip_failure_count; i++) {
    const char *path = imp->zip_failures[i].path ? imp->zip_failures[i].path : "";
    item *it = add_item(l, MC_IMPORT_ALBUM, path);
    if (!it) return;
    it->state = MC_IMPORT_FAILED;
    it->album = mc_strdup(zip_file_name(path));
    it->error = mc_strdup(imp->zip_failures[i].error);
  }
}

static int import_stopping(void *user) {
  return cancelled(user);
}

/* Once nothing is left to decide (each item imported, skipped or failed, nothing queued): the
 * folder is let go, and if the import went all the way, swept. An item in review, waiting for
 * its other discs or for MusicBrainz isn't settled, and its files may be in the library folder
 * with no row yet. A failed item's are left for the user to look at. On the import thread. */
static void settle(mc_import *imp, mc_library *lib) {
  mc_mutex_lock(&imp->lock);
  int done = 0, failed = 0, open = imp->cancel || imp->head;
  for (int i = 0; i < imp->item_count && !open; i++) {
    mc_import_state state = imp->items[i].state;
    if (state == MC_IMPORT_DONE) done++;
    else if (state == MC_IMPORT_FAILED) failed++;
    else if (state != MC_IMPORT_SKIPPED) open = 1;
  }
  mc_mutex_unlock(&imp->lock);
  if (open) return;
  if (lib && done && !failed && !imp->swept) {
    imp->swept = 1;
    mc_orphans_after_import(lib, (const char *const *)imp->paths, imp->path_count, 1,
                            import_stopping, imp);
  }
  if (imp->holding) {
    mc_folder_release(imp->lib_dir);
    imp->holding = 0;
  }
}

/* Scans the session's paths into its files, in path order. */
static void scan_all(mc_import *imp) {
  for (int i = 0; i < imp->path_count && !cancelled(imp); i++) scan_path(imp, imp->paths[i]);
  if (imp->file_count < 2) return;
  qsort(imp->files, (size_t)imp->file_count, sizeof *imp->files, compare_paths);
  /* A file given twice, by itself and by its folder, is still one file. */
  int n = 1;
  for (int i = 1; i < imp->file_count; i++) {
    if (!compare_paths(&imp->files[n - 1], &imp->files[i])) file_entry_clear(&imp->files[i]);
    else imp->files[n++] = imp->files[i];
  }
  imp->file_count = n;
}

/* The paths of the files that items not settled yet have, or had until the user removed them,
 * sorted; *n of them. NULL if there are none (or out of memory). The strings are the files'. */
static const char **waiting_paths(const mc_import *imp, int *n) {
  *n = 0;
  const char **paths = malloc(((size_t)imp->file_count + 1) * sizeof *paths);
  for (int i = 0; paths && i < imp->item_count; i++) {
    const item *it = &imp->items[i];
    if (it->state == MC_IMPORT_DONE || it->state == MC_IMPORT_SKIPPED || it->state == MC_IMPORT_FAILED) continue;
    for (int k = 0; k < it->file_count && *n < imp->file_count; k++) paths[(*n)++] = imp->files[it->files[k]].path;
    for (int k = 0; k < it->removed_count && *n < imp->file_count; k++)
      paths[(*n)++] = imp->files[it->removed[k].file].path;
  }
  if (*n > 1) qsort(paths, (size_t)*n, sizeof *paths, compare_path_strings);
  return paths;
}

/* REQ_ADD: scans more paths and adds their items at the end, for match_new() to match. They're
 * scanned and grouped by themselves, in a session made just for that, so that what the
 * frontends can see of this one changes in one go. Files that are waiting here already (a
 * folder dropped twice) are left out. */
static void add_paths(mc_import *imp, mc_library *lib, request *r) {
  mc_import sub;
  memset(&sub, 0, sizeof sub);
  sub.adding_to = imp;
  sub.lib_dir = imp->lib_dir;
  sub.paths = r->paths;
  sub.path_count = r->path_count;
  sub.staging_parent = imp->staging_parent;
  sub.staging = imp->staging; /* shared, and so is what zips may hold */
  sub.zip_budget = imp->zip_budget;
  scan_all(&sub);
  imp->staging = sub.staging;
  imp->zip_budget = sub.zip_budget;
  int n = 0, waiting = 0;
  const char **have = waiting_paths(imp, &waiting);
  for (int i = 0; i < sub.file_count; i++) {
    const char *path = sub.files[i].path;
    if (waiting && bsearch(&path, have, (size_t)waiting, sizeof *have, compare_path_strings)) file_entry_clear(&sub.files[i]);
    else sub.files[n++] = sub.files[i];
  }
  free(have);
  sub.file_count = n;
  item_list staged = {0};
  if (!cancelled(imp)) {
    group_files(&sub, &staged);
    find_disc_sets(&staged);
    add_zip_items(&sub, &staged);
  }

  /* The sweep after the import looks at where all of it came from. */
  char **paths = realloc(imp->paths, (size_t)(imp->path_count + r->path_count) * sizeof *paths);
  if (paths) imp->paths = paths;
  mc_mutex_lock(&imp->lock);
  file_entry *files = realloc(imp->files, (size_t)(imp->file_count + n + 1) * sizeof *files);
  if (files) {
    imp->files = files;
    imp->file_cap = imp->file_count + n + 1;
  }
  item *items = realloc(imp->items, (size_t)(imp->item_count + staged.count + 1) * sizeof *items);
  if (items) {
    imp->items = items;
    imp->item_cap = imp->item_count + staged.count + 1;
  }
  int ok = paths && files && items, first = imp->item_count;
  if (ok) {
    for (int i = 0; i < staged.count; i++) {
      item *it = &staged.items[i];
      for (int k = 0; k < it->file_count; k++) it->files[k] += imp->file_count;
      if (it->disc_set >= 0) it->disc_set += first;
      imp->items[first + i] = *it;
    }
    if (n) memcpy(&imp->files[imp->file_count], sub.files, (size_t)n * sizeof *sub.files);
    imp->file_count += n;
    imp->item_count += staged.count;
  }
  mc_mutex_unlock(&imp->lock);
  if (ok) {
    for (int i = 0; i < r->path_count; i++) imp->paths[imp->path_count++] = r->paths[i];
    r->path_count = 0;
    imp->swept = 0;
    for (int i = first; i < imp->item_count; i++) emit(imp, MC_IMPORT_EV_ITEM_ADDED, i);
    if (lib) skip_known(imp, lib, first);
  } else {
    for (int i = 0; i < staged.count; i++) {
      free(staged.items[i].folder);
      free(staged.items[i].artist);
      free(staged.items[i].album);
      free(staged.items[i].files);
      free(staged.items[i].error);
    }
    for (int i = 0; i < n; i++) file_entry_clear(&sub.files[i]);
  }
  free(staged.items);
  free(sub.files);
  for (int i = 0; i < sub.zip_failure_count; i++) {
    free(sub.zip_failures[i].path);
    free(sub.zip_failures[i].error);
  }
  free(sub.zip_failures);
  free(sub.found_zips);
}

/* Matches the items that haven't had their turn, those added meanwhile (add_paths) too: albums
 * first, then one-file items (loose tracks, mixes), so the albums reach the review first;
 * otherwise in the order they were grouped. */
static void match_new(mc_import *imp, mc_library *lib) {
  if (imp->matched >= imp->item_count) return;
  while (imp->matched < imp->item_count && !cancelled(imp)) {
    int from = imp->matched, grouped = imp->item_count - from;
    int *order = malloc(((size_t)grouped + 1) * sizeof *order);
    for (int pass = 0, n = 0; order && pass < 2; pass++)
      for (int i = from; i < from + grouped; i++)
        if ((imp->items[i].file_count == 1) == pass) order[n++] = i;
    for (int k = 0; k < grouped && !cancelled(imp); k++) {
      int i = order ? order[k] : from + k;
      drain_requests(imp, lib); /* the user's decisions come before more matching */
      /* A zip that couldn't be extracted, a disc joined to another (join_discs), or a file split
       * off, which split_file matched itself. */
      if (imp->items[i].state != MC_IMPORT_PENDING || imp->items[i].held) continue;
      if (!lib) set_state(imp, i, MC_IMPORT_FAILED, mc_str(MC_STR_LIBRARY_OPEN_FAILED));
      else if (!join_discs(imp, i)) auto_match(imp, lib, i);
      release_held(imp, 0); /* those whose other discs can't come any more */
    }
    free(order);
    imp->matched = from + grouped;
  }
  /* Albums whose other discs never came wait for the user last. */
  if (!cancelled(imp)) release_held(imp, 1);
}

/* Says that there's nothing left to do, unless something was queued meanwhile. */
static void go_idle(mc_import *imp, mc_library *lib) {
  mc_mutex_lock(&imp->lock);
  int idle = !imp->head && !imp->cancel;
  if (idle) imp->working = 0;
  mc_mutex_unlock(&imp->lock);
  if (!idle) return;
  set_slow(imp, MC_IMPORT_SLOW_NONE); /* nothing's being looked up any more */
  emit(imp, MC_IMPORT_EV_IDLE, 0);
  settle(imp, lib);
}

static void import_thread(void *arg) {
  mc_import *imp = arg;
  mc_library *lib = NULL;
  if (mc_library_open_internal(imp->lib_dir, &lib) != MC_OK) lib = NULL;
  scan_all(imp);
  emit(imp, MC_IMPORT_EV_SCANNING, imp->file_count);

  /* Items are built privately, then published under the lock in one go. On allocation
   * failure, whatever was grouped so far is still imported. */
  item_list staged = {0};
  group_files(imp, &staged);
  find_disc_sets(&staged);
  add_zip_items(imp, &staged);
  mc_mutex_lock(&imp->lock);
  imp->items = staged.items;
  imp->item_count = staged.count;
  imp->item_cap = staged.cap;
  mc_mutex_unlock(&imp->lock);
  emit(imp, MC_IMPORT_EV_SCANNED, imp->item_count);

  if (lib) skip_known(imp, lib, 0);

  /* One quick check up front, so an offline import says so before the first item. */
  if (lib && imp->item_count && !skipping_tags(imp) && !cancelled(imp)) probe(imp);

  match_new(imp, lib);
  go_idle(imp, lib);

  request *r;
  while ((r = next_request(imp, 1))) {
    if (!imp->holding) { /* a settled item taken up again */
      mc_folder_hold(imp->lib_dir);
      imp->holding = 1;
    }
    handle_request(imp, lib, r);
    request_free(r);
    match_new(imp, lib); /* what mc_import_add brought */
    go_idle(imp, lib);
  }
  mc_library_close(lib);
}

/* --- Public API --- */

mc_status mc_import_start(mc_library *lib, const char *const *paths, int path_count,
                          const mc_import_options *opts, mc_import_fn callback, void *user,
                          mc_import **out) {
  if (!lib || !paths || path_count <= 0 || !out) return MC_ERR_INVALID_ARG;
  *out = NULL;
  mc_import *imp = calloc(1, sizeof *imp);
  if (!imp) return MC_ERR_NOMEM;
  mc_mutex_init(&imp->lock);
  mc_cond_init(&imp->wake);
  imp->threshold = opts && opts->threshold > 0 ? opts->threshold : DEFAULT_THRESHOLD;
  imp->fetch_art = opts ? opts->fetch_art : 1;
  imp->skip_tagging = opts ? opts->skip_tagging : 0;
  imp->working = 1;
  imp->staging_parent = opts && opts->staging_dir ? mc_strdup(opts->staging_dir) : NULL;
  imp->zip_budget.max = mc_unzip_session_max_bytes;
  imp->callback = callback;
  imp->user = user;
  imp->http_cancel = (mc_http_cancel){cancel_check, imp};
  imp->lib_dir = mc_strdup(mc_library_dir(lib));
  imp->paths = calloc((size_t)path_count, sizeof *imp->paths);
  mc_status st = imp->lib_dir && imp->paths ? MC_OK : MC_ERR_NOMEM;
  for (int i = 0; i < path_count && st == MC_OK; i++) {
    if (!(imp->paths[i] = mc_strdup(paths[i]))) st = MC_ERR_NOMEM;
    imp->path_count = i + 1;
  }
  if (st == MC_OK) {
    mc_folder_hold(imp->lib_dir);
    imp->holding = 1;
    if ((st = mc_thread_start(&imp->thread, import_thread, imp)) == MC_OK) imp->thread_started = 1;
  }
  if (st != MC_OK) {
    mc_import_free(imp);
    return st;
  }
  *out = imp;
  return MC_OK;
}

void mc_import_free(mc_import *imp) {
  if (!imp) return;
  mc_mutex_lock(&imp->lock);
  imp->cancel = 1;
  mc_cond_broadcast(&imp->wake);
  mc_mutex_unlock(&imp->lock);
  if (imp->thread_started) mc_thread_join(&imp->thread);
  if (imp->holding) mc_folder_release(imp->lib_dir);

  for (request *r = imp->head, *next; r; r = next) {
    next = r->next;
    request_free(r);
  }
  for (int i = 0; i < imp->item_count; i++) {
    item *it = &imp->items[i];
    free(it->folder);
    free(it->artist);
    free(it->album);
    free(it->files);
    free(it->error);
    candidates_free(it->cands, it->cand_count);
    clear_own(it);
    for (int k = 0; k < it->removed_count; k++) removed_free(&it->removed[k]);
    free(it->removed);
  }
  free(imp->items);
  for (int i = 0; i < imp->file_count; i++) file_entry_clear(&imp->files[i]);
  free(imp->files);
  for (int i = 0; i < imp->path_count; i++) free(imp->paths[i]);
  free(imp->paths);
  /* The extracted zips: their files are in the library now, or weren't wanted. */
  if (imp->staging) mc_remove_tree(imp->staging);
  free(imp->staging);
  free(imp->staging_parent);
  for (int i = 0; i < imp->zip_failure_count; i++) {
    free(imp->zip_failures[i].path);
    free(imp->zip_failures[i].error);
  }
  free(imp->zip_failures);
  for (int i = 0; i < imp->found_zip_count; i++) free(imp->found_zips[i]);
  free(imp->found_zips);
  free(imp->lib_dir);
  mc_cond_destroy(&imp->wake);
  mc_mutex_destroy(&imp->lock);
  free(imp);
}

/* --- A session of fixed items (tagger_internal.h) --- */

static void fixed_thread(void *arg) {
  mc_import *imp = arg;
  emit(imp, MC_IMPORT_EV_SCANNING, imp->file_count);
  emit(imp, MC_IMPORT_EV_SCANNED, imp->item_count);
  for (int i = 0; i < imp->item_count && !cancelled(imp); i++) emit(imp, MC_IMPORT_EV_ITEM_CHANGED, i);
}

/* A snapshot's file as the session's own. */
static mc_status fixed_file(mc_import *imp, const mc_import_file *f) {
  if (imp->file_count == imp->file_cap) {
    int cap = imp->file_cap ? imp->file_cap * 2 : 32;
    file_entry *grown = realloc(imp->files, (size_t)cap * sizeof *grown);
    if (!grown) return MC_ERR_NOMEM;
    imp->files = grown;
    imp->file_cap = cap;
  }
  file_entry *e = &imp->files[imp->file_count++];
  memset(e, 0, sizeof *e);
  e->path = mc_strdup(f->path);
  e->tags.title = mc_strdup(f->title);
  e->tags.artist = mc_strdup(f->artist);
  e->tags.track = f->track;
  e->tags.disc = f->disc;
  e->tags.duration_ms = f->duration_ms;
  if (!e->path) return MC_ERR_NOMEM;
  guess_names(e);
  return MC_OK;
}

/* A snapshot's match as a candidate of an item with file_count files. */
static mc_status fixed_candidate(const mc_import_match *m, int file_count, candidate *c) {
  memset(c, 0, sizeof *c);
  mb_release *rel = &c->rel;
  rel->id = mc_strdup(m->mb_albumid);
  rel->title = mc_strdup(m->album);
  rel->artist = mc_strdup(m->album_artist);
  rel->primary_artist = mc_strdup(m->album_artist);
  rel->release_type = mc_strdup(m->release_type);
  rel->country = mc_strdup(m->country);
  rel->label = mc_strdup(m->label);
  rel->catalog = mc_strdup(m->catalog);
  rel->format = mc_strdup(m->format);
  rel->year = rel->original_year = m->year;
  rel->is_single = m->is_single;
  c->from_recording = m->is_single;
  c->distance = 1.0 - m->confidence;
  c->extra = m->extra_files;
  c->map = malloc(((size_t)file_count + 1) * sizeof *c->map);
  rel->tracks = calloc((size_t)m->track_count + 1, sizeof *rel->tracks);
  if (!c->map || !rel->tracks) return MC_ERR_NOMEM;
  for (int i = 0; i < file_count; i++) c->map[i] = -1;
  rel->track_count = m->track_count;
  for (int j = 0; j < m->track_count; j++) {
    const mc_import_match_track *t = &m->tracks[j];
    rel->tracks[j].title = mc_strdup(t->title);
    rel->tracks[j].artist = mc_strdup(t->artist);
    rel->tracks[j].disc = t->disc;
    rel->tracks[j].number = t->number;
    rel->tracks[j].length_ms = t->length_ms;
    if (t->file >= 0 && t->file < file_count) c->map[t->file] = j;
    else c->missing++;
  }
  return MC_OK;
}

mc_status mc_import_start_fixed(const mc_import_item *items, int count, mc_import_fn callback,
                                void *user, mc_import **out) {
  if (!items || count <= 0 || !out) return MC_ERR_INVALID_ARG;
  *out = NULL;
  mc_import *imp = calloc(1, sizeof *imp);
  if (!imp) return MC_ERR_NOMEM;
  mc_mutex_init(&imp->lock);
  mc_cond_init(&imp->wake);
  imp->threshold = DEFAULT_THRESHOLD;
  imp->callback = callback;
  imp->user = user;
  imp->items = calloc((size_t)count, sizeof *imp->items);
  imp->item_cap = count;
  mc_status st = imp->items ? MC_OK : MC_ERR_NOMEM;
  for (int k = 0; k < count && st == MC_OK; k++) {
    const mc_import_item *src = &items[k];
    item *it = &imp->items[imp->item_count++];
    it->kind = src->kind;
    it->state = src->state;
    it->folder = mc_strdup(src->folder);
    it->artist = mc_strdup(src->artist);
    it->album = mc_strdup(src->album);
    it->error = mc_strdup(src->error);
    it->chosen = src->chosen;
    it->searched_wider = src->searched_wider;
    it->unreachable = src->unreachable;
    it->outcome = src->outcome;
    it->replaced = src->replaced_files;
    it->duplicates = src->duplicate_files;
    it->disc_set = -1;
    it->joined = 1;
    if (src->file_count && !(it->files = calloc((size_t)src->file_count, sizeof *it->files))) st = MC_ERR_NOMEM;
    for (int i = 0; i < src->file_count && st == MC_OK; i++) {
      it->files[i] = imp->file_count;
      if ((st = fixed_file(imp, &src->files[i])) == MC_OK) it->file_count++;
    }
    if (st == MC_OK && src->match_count &&
        !(it->cands = calloc((size_t)src->match_count, sizeof *it->cands)))
      st = MC_ERR_NOMEM;
    for (int i = 0; i < src->match_count && st == MC_OK; i++) {
      st = fixed_candidate(&src->matches[i], src->file_count, &it->cands[i]);
      it->cand_count++;
    }
  }
  if (st == MC_OK && (st = mc_thread_start(&imp->thread, fixed_thread, imp)) == MC_OK) imp->thread_started = 1;
  if (st != MC_OK) {
    mc_import_free(imp);
    return st;
  }
  *out = imp;
  return MC_OK;
}

int mc_import_item_count(mc_import *imp) {
  if (!imp) return 0;
  mc_mutex_lock(&imp->lock);
  int n = imp->item_count;
  mc_mutex_unlock(&imp->lock);
  return n;
}

/* A copy of c's map (malloc'd, NULL when out of memory) with the files that no track took
 * but that are numbered put on the track of their number where it's free, as
 * MC_BY_NUMBER(track): where they'd go if the user accepts it (mc_fill_by_number). Not for a
 * recording, which has the one track. */
static int *map_with_numbers(mc_import *imp, const item *it, const candidate *c) {
  int n = it->file_count;
  int *map = malloc(((size_t)n + 1) * sizeof *map);
  mc_tags *tags = malloc(((size_t)n + 1) * sizeof *tags);
  if (map && tags) {
    memcpy(map, c->map, (size_t)n * sizeof *map);
    for (int i = 0; i < n; i++) tags[i] = match_tags(imp, it->files[i]);
    if (!c->from_recording && !c->no_fill) mc_fill_by_number(&c->rel, tags, n, map);
  } else {
    free(map);
    map = NULL;
  }
  free(tags);
  return map;
}

static void copy_match(mc_import *imp, const item *it, const candidate *c, mc_import_match *m) {
  const mb_release *rel = &c->rel;
  /* A recording's release isn't looked up until it's written (see lookup_lone_release), so
   * its first credited artist stands in for the release's. */
  m->album = mc_strdup(rel->title);
  m->album_artist = mc_strdup(rel->is_single ? rel->primary_artist : rel->artist);
  m->release = mc_strdup(rel->title);
  m->country = mc_strdup(rel->country);
  m->label = mc_strdup(rel->label);
  m->catalog = mc_strdup(rel->catalog);
  m->format = mc_strdup(rel->format);
  m->release_type = mc_strdup(rel->release_type);
  m->mb_albumid = mc_strdup(rel->id);
  m->year = rel->year;
  m->is_single = rel->is_single;
  m->confidence = c->distance < 0 ? 1.0 : c->distance > 1 ? 0.0 : 1.0 - c->distance;
  /* Files that would go nowhere: those numbered go on their number's track if it's free. */
  int *map = map_with_numbers(imp, it, c);
  m->extra_files = 0;
  for (int i = 0; i < it->file_count; i++) m->extra_files += MC_MAP_TRACK(map ? map[i] : c->map[i]) < 0;

  if (!(m->tracks = calloc((size_t)rel->track_count, sizeof *m->tracks))) {
    free(map);
    return;
  }
  m->track_count = rel->track_count;
  for (int j = 0; j < rel->track_count; j++) {
    const mb_track *t = &rel->tracks[j];
    mc_import_match_track *mt = &m->tracks[j];
    mt->title = mc_strdup(t->title);
    mt->artist = mc_strdup(t->artist);
    mt->disc = t->disc;
    mt->number = t->number;
    mt->length_ms = t->length_ms;
    mt->file = -1;
    for (int i = 0; i < it->file_count; i++) {
      int v = map ? map[i] : c->map[i];
      if (MC_MAP_TRACK(v) != j) continue;
      mt->file = i;
      mt->by_number = v != j;
    }
  }
  free(map);
}

/* The "Existing tags" match as the frontends see it: each track titled as the file on it
 * says, or untitled and missing. */
static void copy_own(mc_import *imp, const item *it, mc_import_match *m) {
  const candidate *c = &it->own;
  const mc_tags *lead;
  as_is_album(imp, it, &lead);
  m->existing_tags = 1;
  m->album = mc_strdup(c->rel.title);
  m->album_artist = mc_strdup(c->rel.artist);
  m->year = lead->year;
  m->confidence = 1.0 - c->distance;
  m->extra_files = c->extra;
  if (!(m->tracks = calloc((size_t)c->rel.track_count + 1, sizeof *m->tracks))) return;
  m->track_count = c->rel.track_count;
  for (int j = 0; j < c->rel.track_count; j++) {
    mc_import_match_track *mt = &m->tracks[j];
    mt->disc = c->rel.tracks[j].disc;
    mt->number = c->rel.tracks[j].number;
    mt->file = -1;
    for (int i = 0; i < it->file_count; i++) {
      if (c->map[i] != j) continue;
      mc_tags tags = match_tags(imp, it->files[i]);
      mt->file = i;
      mt->title = mc_strdup(tags.title);
      mt->artist = mc_strdup(tags.artist ? tags.artist : c->rel.artist);
      mt->length_ms = tags.duration_ms;
    }
  }
}

static void copy_file(const file_entry *f, mc_import_file *sf) {
  sf->path = mc_strdup(f->path);
  /* Where the tags have no title or number, what the file name says (guess_names()). */
  sf->title = mc_strdup(f->tags.title ? f->tags.title : f->name_title);
  sf->artist = mc_strdup(f->tags.artist);
  sf->track = f->tags.track ? f->tags.track : f->name_track;
  sf->disc = f->tags.disc;
  sf->duration_ms = f->tags.duration_ms;
}

static void free_files(mc_import_file *files, int n) {
  for (int i = 0; i < n; i++) {
    free(files[i].path);
    free(files[i].title);
    free(files[i].artist);
  }
  free(files);
}

mc_status mc_import_item_get(mc_import *imp, int idx, mc_import_item **out) {
  if (!imp || !out) return MC_ERR_INVALID_ARG;
  *out = NULL;
  mc_import_item *snap = calloc(1, sizeof *snap);
  if (!snap) return MC_ERR_NOMEM;

  mc_mutex_lock(&imp->lock);
  if (idx < 0 || idx >= imp->item_count) {
    mc_mutex_unlock(&imp->lock);
    free(snap);
    return MC_ERR_INVALID_ARG;
  }
  const item *it = &imp->items[idx];
  snap->kind = it->kind;
  snap->state = it->state;
  snap->folder = mc_strdup(it->folder);
  snap->artist = mc_strdup(it->artist);
  snap->album = mc_strdup(it->album);
  snap->chosen = public_match(it, it->chosen);
  snap->searched_wider = it->searched_wider;
  snap->unreachable = it->unreachable;
  snap->error = mc_strdup(it->error);
  snap->outcome = it->outcome;
  snap->replaced_files = it->replaced;
  snap->duplicate_files = it->duplicates;
  if ((snap->files = calloc((size_t)it->file_count, sizeof *snap->files))) {
    snap->file_count = it->file_count;
    for (int i = 0; i < it->file_count; i++) copy_file(&imp->files[it->files[i]], &snap->files[i]);
  }
  if (it->removed_count && (snap->removed = calloc((size_t)it->removed_count, sizeof *snap->removed))) {
    snap->removed_count = it->removed_count;
    for (int i = 0; i < it->removed_count; i++) copy_file(&imp->files[it->removed[i].file], &snap->removed[i]);
  }
  /* "Existing tags" among the candidates, at own_pos. */
  int own = own_valid(it), count = it->cand_count + own;
  if (count && (snap->matches = calloc((size_t)count, sizeof *snap->matches))) {
    snap->match_count = count;
    for (int i = 0; i < it->cand_count; i++)
      copy_match(imp, it, &it->cands[i], &snap->matches[public_match(it, i)]);
    if (own) copy_own(imp, it, &snap->matches[it->own_pos]);
  }
  if (it->file_count > 1) {
    const mc_tags *lead;
    snap->as_is_loose = !as_is_album(imp, it, &lead);
  }
  mc_mutex_unlock(&imp->lock);

  *out = snap;
  return MC_OK;
}

void mc_import_item_free(mc_import_item *s) {
  if (!s) return;
  free_files(s->files, s->file_count);
  free_files(s->removed, s->removed_count);
  for (int i = 0; i < s->match_count; i++) {
    mc_import_match *m = &s->matches[i];
    char *strs[] = {m->album, m->album_artist, m->release, m->country, m->label,
                    m->catalog, m->format, m->release_type, m->mb_albumid};
    for (size_t k = 0; k < sizeof strs / sizeof strs[0]; k++) free(strs[k]);
    for (int j = 0; j < m->track_count; j++) {
      free(m->tracks[j].title);
      free(m->tracks[j].artist);
    }
    free(m->tracks);
  }
  free(s->matches);
  free(s->folder);
  free(s->artist);
  free(s->album);
  free(s->error);
  free(s);
}

/* match (REQ_ACCEPT) is as the frontends have it. */
static mc_status enqueue(mc_import *imp, req_kind kind, int idx, int match, const char *artist,
                         const char *title) {
  if (!imp) return MC_ERR_INVALID_ARG;
  request *r = calloc(1, sizeof *r);
  if (!r) return MC_ERR_NOMEM;
  r->kind = kind;
  r->item = idx;
  r->match = match;
  r->artist = artist && *artist ? mc_strdup(artist) : NULL;
  r->title = title && *title ? mc_strdup(title) : NULL;

  mc_mutex_lock(&imp->lock);
  mc_status st = MC_OK;
  if (idx < 0 || idx >= imp->item_count) {
    st = MC_ERR_INVALID_ARG;
  } else {
    /* Busy items can't be changed, but one that isn't being written yet can be told to keep its
     * tags; a finished one can be re-tagged but not un-imported. */
    /* Nor one whose files all went to another item (mc_import_assign). */
    mc_import_state s = imp->items[idx].state;
    int waiting = kind == REQ_AS_IS && (s == MC_IMPORT_PENDING || s == MC_IMPORT_MATCHING);
    if ((busy(s) && !waiting) || (s == MC_IMPORT_DONE && kind == REQ_SKIP) || imp->items[idx].file_count == 0)
      st = MC_ERR_INVALID_ARG;
    if (kind == REQ_ACCEPT && (r->match = core_match(&imp->items[idx], match)) == NO_MATCH)
      st = MC_ERR_INVALID_ARG;
    if (st == MC_OK && waiting) r->while_waiting = imp->items[idx].as_is = 1; /* what's being looked up isn't used */
  }
  if (st == MC_OK) queue_locked(imp, r);
  mc_mutex_unlock(&imp->lock);
  if (st != MC_OK) request_free(r);
  return st;
}

mc_status mc_import_add(mc_import *imp, const char *const *paths, int path_count) {
  if (!imp || !imp->lib_dir || !paths || path_count <= 0) return MC_ERR_INVALID_ARG;
  request *r = calloc(1, sizeof *r);
  if (!r) return MC_ERR_NOMEM;
  r->kind = REQ_ADD;
  r->item = -1;
  r->file_id = -1;
  mc_status st = (r->paths = calloc((size_t)path_count, sizeof *r->paths)) ? MC_OK : MC_ERR_NOMEM;
  for (int i = 0; i < path_count && st == MC_OK; i++) {
    if (!(r->paths[i] = mc_strdup(paths[i]))) st = MC_ERR_NOMEM;
    else r->path_count = i + 1;
  }
  if (st != MC_OK) {
    request_free(r);
    return st;
  }
  mc_mutex_lock(&imp->lock);
  if (imp->tail) imp->tail->next = r;
  else imp->head = r;
  imp->tail = r;
  mc_cond_broadcast(&imp->wake);
  mc_mutex_unlock(&imp->lock);
  return MC_OK;
}

mc_status mc_import_accept(mc_import *imp, int idx, int match) {
  if (!imp) return MC_ERR_INVALID_ARG;
  return enqueue(imp, REQ_ACCEPT, idx, match, NULL, NULL);
}

mc_status mc_import_unmatch(mc_import *imp, int idx, int match, int file) {
  if (!imp) return MC_ERR_INVALID_ARG;
  request *r = calloc(1, sizeof *r);
  if (!r) return MC_ERR_NOMEM;
  r->kind = REQ_UNMATCH;
  r->item = idx;
  r->file = file;
  mc_mutex_lock(&imp->lock);
  mc_status st = MC_ERR_INVALID_ARG;
  if (idx >= 0 && idx < imp->item_count) {
    item *it = &imp->items[idx];
    r->match = core_match(it, match);
    candidate *c = cand_of(it, r->match);
    if (c && !c->from_recording && it->state == MC_IMPORT_REVIEW && file >= 0 && file < it->file_count) st = MC_OK;
  }
  if (st == MC_OK) queue_locked(imp, r);
  mc_mutex_unlock(&imp->lock);
  if (st != MC_OK) request_free(r);
  return st;
}

mc_status mc_import_accept_as_is(mc_import *imp, int idx) {
  return enqueue(imp, REQ_AS_IS, idx, -1, NULL, NULL);
}

mc_status mc_import_skip(mc_import *imp, int idx) {
  return enqueue(imp, REQ_SKIP, idx, -1, NULL, NULL);
}

mc_status mc_import_search(mc_import *imp, int idx, const char *artist, const char *title) {
  if (!title || !*title) return MC_ERR_INVALID_ARG;
  return enqueue(imp, REQ_SEARCH, idx, -1, artist, title);
}

mc_status mc_import_assign(mc_import *imp, int idx, int match, int track, int from_item, int file) {
  if (!imp) return MC_ERR_INVALID_ARG;
  request *r = calloc(1, sizeof *r);
  if (!r) return MC_ERR_NOMEM;
  r->kind = REQ_ASSIGN;
  r->item = idx;
  r->track = track;
  r->from_item = from_item;
  r->file = file;

  mc_mutex_lock(&imp->lock);
  mc_status st = MC_ERR_INVALID_ARG;
  if (idx >= 0 && idx < imp->item_count && from_item >= 0 && from_item < imp->item_count) {
    item *it = &imp->items[idx];
    const item *from = &imp->items[from_item];
    r->match = core_match(it, match);
    const candidate *c = cand_of(it, r->match);
    if (!busy(it->state) && !busy(from->state) && c && track >= 0 && track < c->rel.track_count && file >= 0 &&
        file < from->file_count)
      st = MC_OK;
  }
  if (st == MC_OK) queue_locked(imp, r);
  mc_mutex_unlock(&imp->lock);
  if (st != MC_OK) request_free(r);
  return st;
}

static mc_status enqueue_file(mc_import *imp, req_kind kind, int idx, int file) {
  if (!imp) return MC_ERR_INVALID_ARG;
  request *r = calloc(1, sizeof *r);
  if (!r) return MC_ERR_NOMEM;
  r->kind = kind;
  r->item = idx;
  r->file = file;

  mc_mutex_lock(&imp->lock);
  mc_status st = MC_ERR_INVALID_ARG;
  if (idx >= 0 && idx < imp->item_count) {
    const item *it = &imp->items[idx];
    int fits = kind == REQ_REMOVE ? removable(it, file) : kind == REQ_SPLIT ? splittable(it, file) : can_put_back(it, file);
    if (fits) st = MC_OK;
  }
  if (st == MC_OK) queue_locked(imp, r);
  mc_mutex_unlock(&imp->lock);
  if (st != MC_OK) request_free(r);
  return st;
}

mc_status mc_import_remove(mc_import *imp, int idx, int file) {
  return enqueue_file(imp, REQ_REMOVE, idx, file);
}

mc_status mc_import_put_back(mc_import *imp, int idx, int removed) {
  return enqueue_file(imp, REQ_PUT_BACK, idx, removed);
}

mc_status mc_import_split(mc_import *imp, int idx, int file) {
  return enqueue_file(imp, REQ_SPLIT, idx, file);
}

mc_status mc_import_move(mc_import *imp, int from_item, int file, int to_item) {
  if (!imp) return MC_ERR_INVALID_ARG;
  request *r = calloc(1, sizeof *r);
  if (!r) return MC_ERR_NOMEM;
  r->kind = REQ_MOVE;
  r->item = to_item;
  r->from_item = from_item;
  r->file = file;
  mc_mutex_lock(&imp->lock);
  mc_status st = movable(imp, from_item, file, to_item) ? MC_OK : MC_ERR_INVALID_ARG;
  if (st == MC_OK) queue_locked(imp, r);
  mc_mutex_unlock(&imp->lock);
  if (st != MC_OK) request_free(r);
  return st;
}

static int folder_within(const char *dir, const char *root) {
  size_t n = root ? strlen(root) : 0;
  if (!dir || !n || strncmp(dir, root, n) != 0) return 0;
  return dir[n] == '\0' || dir[n] == '/' || dir[n] == '\\';
}

int mc_import_related(mc_import *imp, int idx, int *out, int max) {
  if (!imp) return 0;
  int n = 0;
  mc_mutex_lock(&imp->lock);
  if (idx >= 0 && idx < imp->item_count) {
    const char *root = imp->items[idx].folder;
    for (int i = 0; i < imp->item_count; i++) {
      const item *it = &imp->items[i];
      /* An item with no files is left out, unless they were removed and can be put back. */
      int empty = it->file_count == 0 && !(it->outcome == MC_IMPORT_OUTCOME_REMOVED && it->removed_count);
      if (i == idx || empty || !folder_within(it->folder, root)) continue;
      if (out && n < max) out[n] = i;
      n++;
    }
  }
  mc_mutex_unlock(&imp->lock);
  return n;
}

mc_status mc_import_search_wider(mc_import *imp, int idx) {
  return enqueue(imp, REQ_WIDER, idx, -1, NULL, NULL);
}

mc_status mc_import_skip_tagging(mc_import *imp) {
  if (!imp) return MC_ERR_INVALID_ARG;
  mc_status st = MC_OK;
  mc_mutex_lock(&imp->lock);
  if (!imp->skip_tagging) {
    imp->skip_tagging = 1;
    for (int i = 0; i < imp->item_count && st == MC_OK; i++)
      if (imp->items[i].state == MC_IMPORT_REVIEW && imp->items[i].unreachable)
        st = push_request_locked(imp, REQ_RETRY, i); /* as-is now */
    mc_cond_broadcast(&imp->wake); /* the thread may be waiting to check the network again */
  }
  mc_mutex_unlock(&imp->lock);
  return st;
}

mc_status mc_import_retry_unreachable(mc_import *imp) {
  if (!imp) return MC_ERR_INVALID_ARG;
  mc_status st = MC_OK;
  mc_mutex_lock(&imp->lock);
  if (!imp->skip_tagging) {
    for (int i = 0; i < imp->item_count && st == MC_OK; i++)
      if (imp->items[i].state == MC_IMPORT_REVIEW && imp->items[i].unreachable)
        st = push_request_locked(imp, REQ_RETRY, i);
    imp->next_probe_ms = 0; /* while offline, check again before the first of them */
    mc_cond_broadcast(&imp->wake);
  }
  mc_mutex_unlock(&imp->lock);
  return st;
}

int mc_import_busy(mc_import *imp) {
  if (!imp) return 0;
  mc_mutex_lock(&imp->lock);
  int more = imp->working || imp->head;
  mc_mutex_unlock(&imp->lock);
  return more;
}

int mc_import_offline(mc_import *imp) {
  if (!imp) return 0;
  mc_mutex_lock(&imp->lock);
  int offline = imp->offline;
  mc_mutex_unlock(&imp->lock);
  return offline;
}

mc_import_slow mc_import_slow_reason(mc_import *imp) {
  if (!imp) return MC_IMPORT_SLOW_NONE;
  mc_mutex_lock(&imp->lock);
  mc_import_slow slow = imp->slow;
  mc_mutex_unlock(&imp->lock);
  return slow;
}
