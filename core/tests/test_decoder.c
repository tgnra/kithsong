/* The player's decoder (playback/decoder.h): PCM comes back bit for bit, seeks land on the
 * sample, an Opus copy's length and tail are right, and every codec it needs is built in. Also
 * the list of formats (util/audio_format.h). */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>

#include "kithcore/kithcore.h"
#include "kithcore/transcode.h"
#include "playback/decoder.h"
#include "test.h"
#include "util/audio_format.h"
#include "util/platform.h"

#define RATE 44100
#define FRAMES (RATE * 12 + 77)

static void put(FILE *f, uint32_t v, int bytes, int big) {
  for (int i = 0; i < bytes; i++) fputc((int)(v >> (8 * (big ? bytes - 1 - i : i)) & 0xff), f);
}

/* Left and right differ, and no two stretches are alike. */
static int32_t sample(int64_t i, int c) {
  return (int32_t)((double)INT32_MAX * 0.7 * sin((double)i * (c ? 0.031 : 0.047) + 3.0 * sin((double)i * 1e-5)));
}

/* A stereo WAV, or an AIFF, of the test signal; its samples are sample() cut to bits. */
static void write_pcm(const char *path, int bits, int aiff) {
  FILE *f = mc_fopen(path, "wb");
  CHECK(f != NULL);
  if (!f) return;
  uint32_t data = (uint32_t)FRAMES * 2 * (uint32_t)bits / 8;
  if (aiff) {
    fputs("FORM", f), put(f, 4 + 26 + 16 + data, 4, 1), fputs("AIFFCOMM", f);
    put(f, 18, 4, 1), put(f, 2, 2, 1), put(f, FRAMES, 4, 1), put(f, (uint32_t)bits, 2, 1);
    put(f, 0x400eac44, 4, 1), put(f, 0, 4, 1), put(f, 0, 2, 1); /* 44100 as an 80-bit float */
    fputs("SSND", f), put(f, 8 + data, 4, 1), put(f, 0, 4, 1), put(f, 0, 4, 1);
  } else {
    fputs("RIFF", f), put(f, 36 + data, 4, 0), fputs("WAVEfmt ", f), put(f, 16, 4, 0);
    put(f, 1, 2, 0), put(f, 2, 2, 0), put(f, RATE, 4, 0), put(f, (uint32_t)(RATE * 2 * bits / 8), 4, 0);
    put(f, (uint32_t)(2 * bits / 8), 2, 0), put(f, (uint32_t)bits, 2, 0), fputs("data", f), put(f, data, 4, 0);
  }
  for (int64_t i = 0; i < FRAMES; i++)
    for (int c = 0; c < 2; c++) put(f, (uint32_t)(sample(i, c) >> (32 - bits)), bits / 8, aiff);
  fclose(f);
}

/* Whether n frames of got are the signal from frame at on. */
static int matches(const float *got, uint64_t n, uint64_t at, int bits) {
  for (uint64_t i = 0; i < n; i++)
    for (int c = 0; c < 2; c++) {
      double want = (double)(sample((int64_t)(at + i), c) >> (32 - bits)) / (double)(1u << (bits - 1));
      if (fabs((double)got[i * 2 + (uint64_t)c] - want) > 1e-7) return 0;
    }
  return 1;
}

static void test_pcm(const char *path, int bits, int aiff) {
  write_pcm(path, bits, aiff);
  mc_decoder *d = NULL;
  CHECK(mc_decoder_open(path, &d) == MC_OK);
  if (!d) return;
  CHECK(mc_decoder_channels(d) == 2 && mc_decoder_rate(d) == RATE && mc_decoder_length(d) == FRAMES);
  static float buf[5000 * 2];
  uint64_t at = 0, n;
  int same = 1;
  while ((n = mc_decoder_read(d, buf, 5000)) > 0) {
    same = same && matches(buf, n, at, bits);
    at += n;
  }
  CHECK(same && at == FRAMES);
  static const uint64_t places[] = {0, 1, 4095, 4097, 200003, FRAMES - 10, FRAMES};
  for (size_t i = 0; i < sizeof places / sizeof *places; i++) {
    uint64_t left = FRAMES - places[i], want = left < 300 ? left : 300;
    mc_decoder_seek(d, places[i]);
    n = mc_decoder_read(d, buf, 300);
    CHECK(n == want && matches(buf, n, places[i], bits));
  }
  CHECK(!mc_decoder_failed(d));
  mc_decoder_close(d);
}

/* Opus isn't exact, so a seek is checked against the same place in a straight decode. */
static void test_opus(const char *wav, const char *dir) {
  char *path = NULL;
  mc_transcode_opts opts = {.format = MC_FORMAT_OPUS, .bitrate_kbps = 128};
  CHECK(mc_transcode_cached(dir, "0192f1e4-7c3a-7b21-9d4e-1f2a3b4c5d70", wav, &opts, &path) == MC_OK);
  mc_decoder *d = NULL;
  CHECK(path && mc_decoder_open(path, &d) == MC_OK);
  if (!d) return;
  uint64_t length = mc_decoder_length(d), total = 0, n;
  CHECK(mc_decoder_rate(d) == 48000 && llabs((long long)length - (long long)FRAMES * 48000 / RATE) < 100);
  float *all = malloc((size_t)(length + 9600) * 2 * sizeof *all);
  CHECK(all != NULL);
  while (all && total < length + 4800 && (n = mc_decoder_read(d, all + total * 2, 4800)) > 0) total += n;
  CHECK(total == length);
  static const uint64_t back[] = {500000, 100000, 47000, 9000, 1000}; /* from the end */
  for (size_t i = 0; all && i < sizeof back / sizeof *back; i++) {
    uint64_t at = length - back[i], want = back[i] < 2000 ? back[i] : 2000;
    float buf[2000 * 2];
    mc_decoder_seek(d, at);
    CHECK(mc_decoder_read(d, buf, 2000) == want);
    double off = 0;
    for (uint64_t k = 0; k < want * 2; k++) off = fmax(off, fabs((double)(buf[k] - all[at * 2 + k])));
    CHECK(off < 0.05);
  }
  free(all);
  mc_decoder_close(d);
  mc_free(path);
}

static void test_codecs(void) {
  static const enum AVCodecID ids[] = {
    AV_CODEC_ID_FLAC, AV_CODEC_ID_MP3, AV_CODEC_ID_MP2, AV_CODEC_ID_OPUS, AV_CODEC_ID_VORBIS, AV_CODEC_ID_AAC,
    AV_CODEC_ID_ALAC, AV_CODEC_ID_WAVPACK, AV_CODEC_ID_APE, AV_CODEC_ID_MUSEPACK7, AV_CODEC_ID_MUSEPACK8,
    AV_CODEC_ID_TTA, AV_CODEC_ID_WMAV1, AV_CODEC_ID_WMAV2, AV_CODEC_ID_WMAPRO, AV_CODEC_ID_WMALOSSLESS,
    AV_CODEC_ID_DST, AV_CODEC_ID_DSD_LSBF_PLANAR, AV_CODEC_ID_DSD_MSBF, AV_CODEC_ID_PCM_S24BE,
    AV_CODEC_ID_PCM_F32LE, AV_CODEC_ID_PCM_F64LE, AV_CODEC_ID_ADPCM_MS};
  for (size_t i = 0; i < sizeof ids / sizeof *ids; i++) CHECK(avcodec_find_decoder(ids[i]) != NULL);
}

static void test_formats(void) {
  CHECK_STR(mc_audio_format("/a/b.c/Song.FLAC"), "flac");
  CHECK_STR(mc_audio_format("Song.m4a"), "m4a");
  CHECK(!mc_audio_format("/a.flac/song") && !mc_audio_format("song.txt") && !mc_audio_format("flac"));
  CHECK_STR(mc_audio_format_unplayable("x.tak"), "TAK");
  CHECK(!mc_audio_format_unplayable("x.m4a") && !mc_audio_format_unplayable("x.jpg"));
  CHECK(mc_audio_format_lossy("MP3", 0) && mc_audio_format_lossy("ogg", 500) && !mc_audio_format_lossy("ape", 200));
  CHECK(mc_audio_format_lossy("m4a", 256) && mc_audio_format_lossy("m4a", 0) && !mc_audio_format_lossy("m4a", 900));
  CHECK(mc_audio_format_basic("opus") && !mc_audio_format_basic("m4a"));
}

int main(int argc, char **argv) {
  const char *base = argc > 1 ? argv[1] : ".";
  char wav[1024], path[1024], cache[1024];
  mc_init();
  snprintf(wav, sizeof wav, "%s%cdecoder-16.wav", base, MC_PATH_SEP);
  test_pcm(wav, 16, 0);
  snprintf(cache, sizeof cache, "%s%cdecoder-cache", base, MC_PATH_SEP);
  test_opus(wav, cache);
  mc_remove(wav);
  snprintf(path, sizeof path, "%s%cdecoder-24.wav", base, MC_PATH_SEP);
  test_pcm(path, 24, 0);
  mc_remove(path);
  snprintf(path, sizeof path, "%s%cdecoder-24.aiff", base, MC_PATH_SEP);
  test_pcm(path, 24, 1);
  mc_remove(path);
  test_codecs();
  test_formats();
  mc_decoder *d = NULL;
  CHECK(mc_decoder_open("nothing.flac", &d) == MC_ERR_IO && !d);
  CHECK(mc_decoder_open("nothing.txt", &d) == MC_ERR_FORMAT && !d);
  mc_shutdown();
  return TEST_RESULT();
}
