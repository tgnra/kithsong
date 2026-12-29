#include "util/audio_format.h"

#include <ctype.h>
#include <stddef.h>
#include <string.h>

enum { LOSSLESS, LOSSY, EITHER };

#define LOSSLESS_KBPS 400

static const struct {
  const char *ext;
  int loss;
  int basic;
} k_formats[] = {
  {"flac", LOSSLESS, 1}, {"mp3", LOSSY, 1},     {"opus", LOSSY, 1},    {"wav", LOSSLESS, 1},
  {"aif", LOSSLESS, 1},  {"aiff", LOSSLESS, 1}, {"m4a", EITHER, 0},    {"m4b", EITHER, 0},
  {"aac", LOSSY, 0},     {"ogg", LOSSY, 0},     {"oga", LOSSY, 0},     {"wma", EITHER, 0},
  {"ape", LOSSLESS, 0},  {"wv", LOSSLESS, 0},   {"mpc", LOSSY, 0},     {"tta", LOSSLESS, 0},
  {"dsf", LOSSLESS, 0},  {"dff", LOSSLESS, 0},
};

static int same_ci(const char *a, const char *b) {
  for (; *a && *b; a++, b++)
    if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
  return *a == *b;
}

static int find(const char *ext) {
  for (size_t i = 0; ext && i < sizeof k_formats / sizeof *k_formats; i++)
    if (same_ci(ext, k_formats[i].ext)) return (int)i;
  return -1;
}

static const char *extension(const char *path) {
  const char *dot = path ? strrchr(path, '.') : NULL;
  return dot && !strchr(dot, '/') && !strchr(dot, '\\') ? dot + 1 : NULL;
}

const char *mc_audio_format_ext(const char *ext) {
  int i = find(ext);
  return i < 0 ? NULL : k_formats[i].ext;
}

const char *mc_audio_format(const char *path) {
  return mc_audio_format_ext(extension(path));
}

const char *mc_audio_format_unplayable(const char *path) {
  static const char *const exts[] = {"ALAC", "TAK", "MKA"};
  const char *ext = extension(path);
  for (size_t i = 0; ext && i < sizeof exts / sizeof *exts; i++)
    if (same_ci(ext, exts[i])) return exts[i];
  return NULL;
}

int mc_audio_format_lossy(const char *format, int bitrate_kbps) {
  int i = find(format);
  if (i < 0) return 0;
  return k_formats[i].loss == LOSSY || (k_formats[i].loss == EITHER && bitrate_kbps < LOSSLESS_KBPS);
}

int mc_audio_format_basic(const char *format) {
  int i = find(format);
  return i >= 0 && k_formats[i].basic;
}
