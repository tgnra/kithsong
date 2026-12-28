/* Scoring for the importer: how far a MusicBrainz candidate is from the files' existing
 * tags. Distances run from 0 (identical) to 1 (nothing in common); confidence = 1 - distance.
 * Pure functions, no I/O. */
#ifndef MC_TAGGER_MATCH_H
#define MC_TAGGER_MATCH_H

#include "kithcore/tagger.h"
#include "tagger/musicbrainz.h"

/* Normalised edit distance. Ignores case, punctuation, common Latin accents, a leading
 * "The", DJ-mix markers like "(Mixed)", digit 0 for letter O and, if that brings the strings
 * closer, suffixes like "(Remastered)" or "～Subtitle", and a translation or a ": Subtitle"
 * added to one of them (each at a cost of 0.1). Returns -1 if either string is missing,
 * meaning "unknown, don't count it". */
double mc_string_distance(const char *a, const char *b);

/* mc_string_distance for album titles, which also allows the same words in another order (at
 * a cost of 0.05) and one title quoted in the other, "「Title」" (0.1). */
double mc_album_distance(const char *a, const char *b);

/* Distance between one file and one release track. */
double mc_track_distance(const mc_tags *file, const mb_track *track, int abs_index);

/* Minimum-cost assignment of rows to columns (Hungarian algorithm). cost is rows x cols,
 * row-major; any shape. out[row] receives the column, or -1 if the row is unassigned (only
 * possible when rows > cols). */
mc_status mc_assign(const double *cost, int rows, int cols, int *out);

/* Whether release track i is left out when scoring audio files: a video (a DVD-Video's
 * tracks, say) on a release that has audio tracks too. A left-out track isn't missing when
 * no file has it, and mc_score_release pairs no file with it. */
int mc_track_left_out(const mb_release *rel, int i);

typedef struct mc_release_score {
  double distance;
  int missing; /* release tracks with no file, left-out ones aside */
  int extra;   /* files with no release track */
  /* Too little agrees to accept it by itself, however it scores: no artist could be
   * compared, or fewer than half the files agree with their tracks by title (or by length
   * and number), the album title isn't the release's, or only one side is a live or an
   * instrumental version, and the files aren't tagged with this release. Or a file is on
   * another track than the one its title names. */
  int weak;
} mc_release_score;

/* Scores a release against a group of files and fills map[file] with the release track
 * index, or -1. album/artist are the group's existing tags (may be NULL). */
mc_status mc_score_release(const mb_release *rel, const mc_tags *files, int file_count,
                           const char *album, const char *artist, int *map,
                           mc_release_score *out);

/* Scores a release against files already assigned to its tracks (map as filled by
 * mc_score_release, or changed by the user): the same distance, without the assignment, and
 * every pair in map counts however far apart they are. */
mc_status mc_score_release_map(const mb_release *rel, const mc_tags *files, int file_count,
                               const char *album, const char *artist, const int *map,
                               mc_release_score *out);

/* Pairs each unpaired file (map[i] == -1) that has a track number with the track of that
 * number, if no file has it: on the file's disc (or the release's only one), or counting
 * straight through. Such a pair is stored as MC_BY_NUMBER(track), below -1, so whatever
 * reads map as "paired if >= 0" (scoring, completeness, mc_best_free_track) still takes the
 * file as unpaired: a release that needs them is no better for them, and never complete. For
 * showing the user where the files would go, and writing them there if the user accepts. */
#define MC_BY_NUMBER(track) (-2 - (track))
/* The track a map entry puts its file on, paired or by number, or -1. */
#define MC_MAP_TRACK(v) ((v) >= 0 ? (v) : (v) <= -2 ? -2 - (v) : -1)
void mc_fill_by_number(const mb_release *rel, const mc_tags *files, int file_count, int *map);

/* Scores a one-track release (a recording found for a loose track) against one file. */
double mc_score_recording(const mb_release *rec, const mc_tags *file);

/* Whether too little was compared to accept a recording by itself, however it scores:
 * one of title, artist and length couldn't be (missing on one side, or a placeholder). A
 * common title with a length that fits, or an artist of the same name, isn't enough. Nor
 * is a recording that's a live or an instrumental version when the file isn't, or the other
 * way round. */
int mc_recording_weak(const mb_release *rec, const mc_tags *file);

/* Values that say nothing ("Unknown Artist", MusicBrainz's "[unknown]", "Track 01",
 * "Untitled", "Unknown Album"), which scoring treats as missing. */
int mc_placeholder_artist(const char *artist);
int mc_placeholder_title(const char *title);
int mc_placeholder_album(const char *album);

/* The release track that suits file best among those no file in map (file_count long) has,
 * left-out tracks aside, if it's close enough for mc_score_release to pair them; else -1.
 * For a file put back into an item (mc_import_put_back). */
int mc_best_free_track(const mb_release *rel, const mc_tags *file, const int *map, int file_count);

#endif
