#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L /* fseeko */
#endif

#include "playback/decoder.h"

#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>

#include "util/audio_format.h"
#include "util/platform.h"

#define IO_BUFFER (64 * 1024)
/* Packets in a row that don't decode before a file counts as over. */
#define MAX_BAD_PACKETS 1000
#define OGG_TAIL_S 8 /* longer than an Ogg page lasts */

struct mc_decoder {
  FILE *file;
  AVIOContext *io;
  AVFormatContext *in;
  AVCodecContext *codec;
  AVPacket *packet;
  AVFrame *frame; /* decoded, of which used samples have been handed out */
  int stream, used, have_frame;
  int draining; /* the file is read to its end; the codec may have more */
  unsigned channels, rate;
  uint64_t length;
  int64_t origin; /* the file's first sample in the timestamps, in samples */
  int64_t preroll; /* samples to decode ahead of a seek's target for it to sound as it should */
  int ogg;
};

int mc_decoder_supports(const char *path) {
  return mc_audio_format(path) != NULL;
}

/* --- The file ---
 * Read through these rather than opened by FFmpeg, so that it's opened with
 * mc_fopen_shared(): a track can be tagged or moved while it plays, on Windows too. */

static int file_seek(FILE *f, int64_t offset, int whence) {
#ifdef _WIN32
  return _fseeki64(f, offset, whence);
#else
  return fseeko(f, (off_t)offset, whence);
#endif
}

static int64_t file_tell(FILE *f) {
#ifdef _WIN32
  return _ftelli64(f);
#else
  return (int64_t)ftello(f);
#endif
}

static int io_read(void *user, uint8_t *out, int bytes) {
  size_t got = fread(out, 1, (size_t)bytes, user);
  if (got) return (int)got;
  return ferror((FILE *)user) ? AVERROR(EIO) : AVERROR_EOF;
}

static int64_t io_seek(void *user, int64_t offset, int whence) {
  FILE *f = user;
  whence &= ~AVSEEK_FORCE;
  if (whence == AVSEEK_SIZE) {
    int64_t at = file_tell(f), size;
    if (at < 0 || file_seek(f, 0, SEEK_END) != 0) return AVERROR(EIO);
    size = file_tell(f);
    return file_seek(f, at, SEEK_SET) == 0 ? size : AVERROR(EIO);
  }
  return file_seek(f, offset, whence) == 0 ? file_tell(f) : AVERROR(EIO);
}

/* --- Decoding --- */

/* The timestamp ts in samples, from the file's first. */
static int64_t to_samples(const mc_decoder *d, int64_t ts) {
  return av_rescale_q(ts, d->in->streams[d->stream]->time_base, (AVRational){1, (int)d->rate}) - d->origin;
}

/* The next packet of the track. 0 at the end, or once reading fails. */
static int next_packet(mc_decoder *d) {
  while (av_read_frame(d->in, d->packet) >= 0) {
    if (d->packet->stream_index == d->stream) return 1;
    av_packet_unref(d->packet);
  }
  return 0;
}

/* The next stretch of samples, into frame. 0 at the end. Damaged stretches are passed over. */
static int next_frame(mc_decoder *d) {
  d->have_frame = d->used = 0;
  for (int bad = 0; bad < MAX_BAD_PACKETS;) {
    av_frame_unref(d->frame);
    int err = avcodec_receive_frame(d->codec, d->frame);
    if (err >= 0) {
      if (d->frame->nb_samples <= 0) continue;
      return d->have_frame = 1;
    }
    if (err == AVERROR_EOF) return 0;
    if (err != AVERROR(EAGAIN)) {
      bad++;
      continue;
    }
    if (d->draining) return 0;
    if (!next_packet(d)) {
      d->draining = 1;
      avcodec_send_packet(d->codec, NULL);
      continue;
    }
    if (avcodec_send_packet(d->codec, d->packet) < 0) bad++;
    av_packet_unref(d->packet);
  }
  return 0;
}

#define SAMPLES(type, expr)                                                             \
  for (int c = 0; c < channels; c++) {                                                  \
    int from = c < have ? c : have - 1, step = planar ? 1 : have;                       \
    const type *s = (const type *)(const void *)f->extended_data[planar ? from : 0];    \
    s += planar ? at : (ptrdiff_t)at * have + from;                                     \
    for (int i = 0; i < n; i++, s += step) out[(ptrdiff_t)i * channels + c] = (expr);   \
  }                                                                                     \
  break

/* n samples of f from at on, as interleaved f32. Channels past f's own repeat its last. */
static void convert(const AVFrame *f, int at, int n, int channels, float *out) {
  int have = f->ch_layout.nb_channels, planar = 0;
  switch ((enum AVSampleFormat)f->format) {
    case AV_SAMPLE_FMT_U8P: planar = 1; /* fall through */
    case AV_SAMPLE_FMT_U8: SAMPLES(uint8_t, (float)(*s - 128) / 128.0f);
    case AV_SAMPLE_FMT_S16P: planar = 1; /* fall through */
    case AV_SAMPLE_FMT_S16: SAMPLES(int16_t, (float)*s / 32768.0f);
    case AV_SAMPLE_FMT_S32P: planar = 1; /* fall through */
    case AV_SAMPLE_FMT_S32: SAMPLES(int32_t, (float)((double)*s / 2147483648.0));
    case AV_SAMPLE_FMT_FLTP: planar = 1; /* fall through */
    case AV_SAMPLE_FMT_FLT: SAMPLES(float, *s);
    case AV_SAMPLE_FMT_DBLP: planar = 1; /* fall through */
    case AV_SAMPLE_FMT_DBL: SAMPLES(double, (float)*s);
    default: memset(out, 0, (size_t)n * (size_t)channels * sizeof *out);
  }
}

/* --- Opening --- */

static int is_codec(const mc_decoder *d, enum AVCodecID id) {
  return d->codec->codec_id == id;
}

/* How far ahead of a seek's target decoding has to start: lossy codecs build each stretch on
 * the ones before it. */
static int64_t preroll_of(const mc_decoder *d) {
  switch (d->codec->codec_id) {
    case AV_CODEC_ID_OPUS: return d->rate / 10; /* RFC 7845 asks for 80 ms */
    case AV_CODEC_ID_MP3:
    case AV_CODEC_ID_MP2:
    case AV_CODEC_ID_MP1: return 10 * 1152; /* the bit reservoir */
    case AV_CODEC_ID_AAC:
    case AV_CODEC_ID_VORBIS: return 4 * 2048;
    case AV_CODEC_ID_WMAV1:
    case AV_CODEC_ID_WMAV2:
    case AV_CODEC_ID_WMAPRO: return 4 * 8192;
    case AV_CODEC_ID_MUSEPACK7:
    case AV_CODEC_ID_MUSEPACK8: return 32 * 1152;
    case AV_CODEC_ID_DSD_LSBF:
    case AV_CODEC_ID_DSD_MSBF:
    case AV_CODEC_ID_DSD_LSBF_PLANAR:
    case AV_CODEC_ID_DSD_MSBF_PLANAR: return 1024; /* its filter */
    default: return 0;
  }
}

static mc_status open_input(mc_decoder *d, const char *path) {
  unsigned char *buffer = av_malloc(IO_BUFFER);
  d->io = buffer ? avio_alloc_context(buffer, IO_BUFFER, 0, d->file, io_read, NULL, io_seek) : NULL;
  if (!d->io) {
    av_free(buffer);
    return MC_ERR_NOMEM;
  }
  d->in = avformat_alloc_context();
  d->packet = av_packet_alloc();
  d->frame = av_frame_alloc();
  if (!d->in || !d->packet || !d->frame) return MC_ERR_NOMEM;
  d->in->pb = d->io;
  d->in->flags |= AVFMT_FLAG_CUSTOM_IO;
  /* path is only for telling formats apart; on failure it frees d->in. */
  if (avformat_open_input(&d->in, path, NULL, NULL) < 0) return MC_ERR_IO;
  if (avformat_find_stream_info(d->in, NULL) < 0) return MC_ERR_IO;
  d->stream = av_find_best_stream(d->in, AVMEDIA_TYPE_AUDIO, -1, -1, NULL, 0);
  if (d->stream < 0) return MC_ERR_IO;
  for (unsigned i = 0; i < d->in->nb_streams; i++) /* covers, chapters */
    if ((int)i != d->stream) d->in->streams[i]->discard = AVDISCARD_ALL;

  const AVStream *stream = d->in->streams[d->stream];
  const AVCodec *codec = avcodec_find_decoder(stream->codecpar->codec_id);
  if (!codec) return MC_ERR_IO;
  if (!(d->codec = avcodec_alloc_context3(codec))) return MC_ERR_NOMEM;
  d->codec->pkt_timebase = stream->time_base;
  d->codec->thread_count = 1;
  if (avcodec_parameters_to_context(d->codec, stream->codecpar) < 0 || avcodec_open2(d->codec, codec, NULL) < 0)
    return MC_ERR_IO;

  /* The first samples say what the rest is like: AAC's real rate, for one, isn't in its headers.
   * What the codec trims off the start is gone by now. */
  if (!next_frame(d) || d->frame->sample_rate <= 0 || d->frame->ch_layout.nb_channels <= 0) return MC_ERR_IO;
  d->rate = (unsigned)d->frame->sample_rate;
  d->channels = (unsigned)d->frame->ch_layout.nb_channels;
  if (d->frame->pts != AV_NOPTS_VALUE) d->origin = to_samples(d, d->frame->pts);

  d->ogg = !strcmp(d->in->iformat->name, "ogg");
  /* Not a guess from the bitrate: without a header saying, counting means decoding the file. */
  if (stream->duration != AV_NOPTS_VALUE && d->in->duration_estimation_method != AVFMT_DURATION_FROM_BITRATE) {
    int64_t start = stream->start_time != AV_NOPTS_VALUE ? stream->start_time : 0;
    int64_t end = to_samples(d, start + stream->duration);
    /* Ogg's count for Opus has in it the samples trimmed off the start. */
    if (d->ogg && is_codec(d, AV_CODEC_ID_OPUS)) end -= stream->codecpar->initial_padding;
    if (end > 0) d->length = (uint64_t)end;
  }
  d->preroll = preroll_of(d);
  return MC_OK;
}

mc_status mc_decoder_open(const char *path, mc_decoder **out) {
  if (!path || !out) return MC_ERR_INVALID_ARG;
  *out = NULL;
  if (!mc_decoder_supports(path)) return MC_ERR_FORMAT;
  mc_decoder *d = calloc(1, sizeof *d);
  if (!d) return MC_ERR_NOMEM;
  av_log_set_level(AV_LOG_QUIET);
  mc_status st = (d->file = mc_fopen_shared(path)) ? open_input(d, path) : MC_ERR_IO;
  if (st != MC_OK) {
    mc_decoder_close(d);
    return st;
  }
  *out = d;
  return MC_OK;
}

void mc_decoder_close(mc_decoder *d) {
  if (!d) return;
  avcodec_free_context(&d->codec);
  avformat_close_input(&d->in);
  if (d->io) av_free(d->io->buffer); /* not always the one it was given */
  avio_context_free(&d->io);
  av_packet_free(&d->packet);
  av_frame_free(&d->frame);
  if (d->file) fclose(d->file);
  free(d);
}

unsigned mc_decoder_channels(const mc_decoder *d) {
  return d->channels;
}

unsigned mc_decoder_rate(const mc_decoder *d) {
  return d->rate;
}

uint64_t mc_decoder_length(const mc_decoder *d) {
  return d->length;
}

uint64_t mc_decoder_read(mc_decoder *d, float *out, uint64_t frames) {
  uint64_t done = 0;
  while (done < frames) {
    if ((!d->have_frame || d->used >= d->frame->nb_samples) && !next_frame(d)) break;
    uint64_t n = (uint64_t)(d->frame->nb_samples - d->used);
    if (n > frames - done) n = frames - done;
    convert(d->frame, d->used, (int)n, (int)d->channels, out + done * d->channels);
    d->used += (int)n;
    done += n;
  }
  return done;
}

int mc_decoder_failed(const mc_decoder *d) {
  return d->file && ferror(d->file);
}

/* Drops samples up to target, given where the frame there is starts. */
static void drop_until(mc_decoder *d, int64_t at, int64_t target) {
  while (d->have_frame) {
    if (at + d->frame->nb_samples > target) {
      d->used = target > at ? (int)(target - at) : 0;
      return;
    }
    at += d->frame->nb_samples;
    if (!next_frame(d)) return;
  }
}

/* From a place before frame, decoding what's between and dropping it. Exact, but for the formats
 * whose files don't say exactly where they are (WMA, Musepack 8, FLAC in Ogg, ADPCM in WAV),
 * where it can be off by up to 30 ms. */
void mc_decoder_seek(mc_decoder *d, uint64_t frame) {
  if (d->length && frame > d->length) frame = d->length;
  if (frame > INT64_MAX / 2) frame = INT64_MAX / 2;
  const AVStream *stream = d->in->streams[d->stream];
  const AVRational samples = {1, (int)d->rate};
  int64_t target = (int64_t)frame, from = target - d->preroll;
  /* In an Ogg file's last page the demuxer can't tell its place, so it starts well before. */
  int64_t last = (int64_t)d->length - OGG_TAIL_S * (int64_t)d->rate;
  if (d->ogg && from > last) from = last;
  int start = from <= 0;
  int64_t ts = av_rescale_q(from + d->origin, samples, stream->time_base);
  if (start || av_seek_frame(d->in, d->stream, ts, AVSEEK_FLAG_BACKWARD) < 0) {
    /* Before 0 if it can: what a codec needs ahead of the first sample may have been put there. */
    if (av_seek_frame(d->in, d->stream, start && from < 0 ? ts : INT64_MIN / 4, AVSEEK_FLAG_BACKWARD) < 0 &&
        av_seek_frame(d->in, d->stream, 0, AVSEEK_FLAG_BACKWARD) < 0 &&
        av_seek_frame(d->in, d->stream, 0, AVSEEK_FLAG_BYTE) < 0)
      return;
  }
  avcodec_flush_buffers(d->codec);
  av_packet_unref(d->packet);
  d->draining = 0;
  if (!next_frame(d)) return;
  drop_until(d, d->frame->pts != AV_NOPTS_VALUE ? to_samples(d, d->frame->pts) : 0, target);
}
