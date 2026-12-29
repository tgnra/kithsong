/* The audio files Kithsong takes, by their extension: the ones decoder.c plays, tag_io.cpp tags
 * and sync carries. The frontends' own lists (the Android importer's and the smart list editors')
 * go by this one. */
#ifndef MC_UTIL_AUDIO_FORMAT_H
#define MC_UTIL_AUDIO_FORMAT_H

/* path's lowercase extension if it's one of them ("flac", "m4a"), else NULL. Static. */
const char *mc_audio_format(const char *path);
/* The same for an extension by itself, in any case. */
const char *mc_audio_format_ext(const char *ext);
/* In capitals, the extension of music that isn't, for saying so ("TAK"), else NULL. */
const char *mc_audio_format_unplayable(const char *path);

/* Whether a file of this format is lossy. M4A and WMA can be either: there the bitrate
 * (0 if unknown) tells, as lossy ones stay under 400 kbps and lossless ones hardly do. */
int mc_audio_format_lossy(const char *format, int bitrate_kbps);
/* Whether versions up to 1.0.7 know the format, and so take such a file in a sync. */
int mc_audio_format_basic(const char *format);

#endif
