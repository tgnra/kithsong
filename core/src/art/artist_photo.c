/* Artists' photos from Wikimedia Commons. See kithcore/artist_photo.h.
 *
 * Wikimedia's API etiquette (https://meta.wikimedia.org/wiki/User-Agent_policy, and the API's
 * own guidelines): a User-Agent that says who's asking and how to reach them, which every
 * request of ours has (net/http.c, as MusicBrainz requires the same), and requests made one
 * after another rather than at once. Thumbnails are asked for at one of the widths Commons
 * keeps ready (960), so none has to be made just for us. */
#include "art/artist_photo_internal.h"
#include "util/log.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <sqlite3.h>
#include <stb_image.h>
#include <stb_image_write.h>
#include <yyjson.h>

#include "kithcore/i18n.h"
#include "library/library_internal.h"
#include "tagger/coverart.h"
#include "tagger/musicbrainz.h"
#include "util/platform.h"

#define WIKIDATA_API "https://www.wikidata.org/w/api.php"
#define COMMONS_API "https://commons.wikimedia.org/w/api.php"
#define THUMB_WIDTH 960
#define JPEG_QUALITY 88
#define MAX_TEXT 300 /* bytes of an author's name kept */
#define SIDECAR_VERSION 1
#define DAY_MS (24ull * 60 * 60 * 1000)

/* One request at a time to Wikimedia, a second apart: well within what they ask. */
static mc_ratelimit g_wm_rate;
static ap_http_fn g_fake;

static uint32_t g_kick_ms = 5000;
static uint32_t g_offline_ms = 15u * 60u * 1000u;
/* A finished pass looks again this much later, for misses come due and the like. */
#define IDLE_MS (6u * 60u * 60u * 1000u)

void mc_artist_photo_global_init(void) {
  mc_ratelimit_init(&g_wm_rate, 1000);
}

void ap_set_http_fake(ap_http_fn get) {
  g_fake = get;
}

void ap_set_delays(uint32_t kick_ms, uint32_t offline_ms) {
  g_kick_ms = kick_ms;
  g_offline_ms = offline_ms;
}

/* --- Paths --- */

static char *join3(const char *a, const char *b, const char *c) {
  size_t len = strlen(a) + strlen(b) + strlen(c) + 3;
  char *s = malloc(len);
  if (s) snprintf(s, len, "%s%c%s%c%s", a, MC_PATH_SEP, b, MC_PATH_SEP, c);
  return s;
}

/* <config_dir>/artist-photos/<library uid>, malloc'd. */
static char *cache_dir(const char *config_dir, const char *library_uid) {
  return join3(config_dir, MC_ARTIST_PHOTO_DIR, library_uid);
}

/* <cache dir>/<artist uid><ext>, malloc'd. */
static char *cache_file(const char *dir, const char *artist_uid, const char *ext) {
  size_t len = strlen(dir) + strlen(artist_uid) + strlen(ext) + 2;
  char *s = malloc(len);
  if (s) snprintf(s, len, "%s%c%s%s", dir, MC_PATH_SEP, artist_uid, ext);
  return s;
}

/* Artist uids go into file names: only a uid's characters. */
static int uid_ok(const char *uid) {
  if (!uid || !*uid || strlen(uid) >= MC_UID_STRLEN) return 0;
  for (const char *p = uid; *p; p++)
    if (!((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || *p == '-')) return 0;
  return 1;
}

static char *photo_file(const char *config_dir, const char *library_uid, const char *artist_uid) {
  char *dir = cache_dir(config_dir, library_uid);
  char *path = dir ? cache_file(dir, artist_uid, ".jpg") : NULL;
  free(dir);
  return path;
}

char *mc_artist_photo_path(mc_library *lib, const char *config_dir, const char *artist_uid) {
  if (!lib || !config_dir || !uid_ok(artist_uid)) return NULL;
  char *path = photo_file(config_dir, mc_library_uid(lib), artist_uid);
  if (path && !mc_file_exists(path)) {
    free(path);
    path = NULL;
  }
  return path;
}

/* --- Files --- */

static char *read_all(const char *path, size_t *len) {
  FILE *f = mc_fopen(path, "rb");
  if (!f) return NULL;
  char *buf = NULL;
  size_t n = 0, cap = 0;
  for (;;) {
    if (n + 4096 + 1 > cap) {
      cap = cap ? cap * 2 : 8192;
      if (cap > (1u << 20)) break; /* a sidecar is a few hundred bytes */
      char *grown = realloc(buf, cap);
      if (!grown) break;
      buf = grown;
    }
    size_t got = fread(buf + n, 1, cap - n - 1, f);
    n += got;
    if (got == 0) {
      fclose(f);
      buf[n] = '\0';
      *len = n;
      return buf;
    }
  }
  fclose(f);
  free(buf);
  return NULL;
}

/* Writes data to path by way of a temp file beside it, so a reader never sees half of it. */
static mc_status write_atomic(const char *path, const void *data, size_t len) {
  uint8_t r[4];
  if (mc_random_bytes(r, sizeof r) != MC_OK) return MC_ERR_IO;
  size_t tlen = strlen(path) + 16;
  char *tmp = malloc(tlen);
  if (!tmp) return MC_ERR_NOMEM;
  snprintf(tmp, tlen, "%s.%02x%02x%02x%02x.tmp", path, r[0], r[1], r[2], r[3]);
  mc_status st = MC_ERR_IO;
  FILE *f = mc_fopen(tmp, "wb");
  if (f) {
    int ok = fwrite(data, 1, len, f) == len;
    if (fclose(f) == 0 && ok) st = mc_rename(tmp, path, 1);
    if (st != MC_OK) mc_remove(tmp);
  }
  free(tmp);
  return st;
}

/* --- The sidecar --- */

typedef struct sidecar {
  int found;
  int64_t checked_ms;
  char *mbid;
  char *file; /* the Commons file, without "File:" */
  char *author, *license, *license_url, *source_url;
} sidecar;

static void sidecar_clear(sidecar *s) {
  free(s->mbid);
  free(s->file);
  free(s->author);
  free(s->license);
  free(s->license_url);
  free(s->source_url);
  memset(s, 0, sizeof *s);
}

static char *json_str(yyjson_val *obj, const char *key) {
  const char *v = yyjson_get_str(yyjson_obj_get(obj, key));
  return v && *v ? mc_strdup(v) : NULL;
}

/* MC_ERR_NOT_FOUND if there's none, MC_ERR_FORMAT if it can't be read as one. */
static mc_status sidecar_read(const char *path, sidecar *out) {
  memset(out, 0, sizeof *out);
  size_t len = 0;
  char *text = read_all(path, &len);
  if (!text) return mc_file_exists(path) ? MC_ERR_IO : MC_ERR_NOT_FOUND;
  yyjson_doc *doc = yyjson_read(text, len, 0);
  free(text);
  yyjson_val *root = doc ? yyjson_doc_get_root(doc) : NULL;
  if (!yyjson_is_obj(root)) {
    yyjson_doc_free(doc);
    return MC_ERR_FORMAT;
  }
  out->found = yyjson_get_bool(yyjson_obj_get(root, "found"));
  out->checked_ms = yyjson_get_sint(yyjson_obj_get(root, "checked_ms"));
  if (!out->checked_ms) out->checked_ms = (int64_t)yyjson_get_uint(yyjson_obj_get(root, "checked_ms"));
  out->mbid = json_str(root, "mbid");
  out->file = json_str(root, "file");
  out->author = json_str(root, "author");
  out->license = json_str(root, "license");
  out->license_url = json_str(root, "license_url");
  out->source_url = json_str(root, "source_url");
  yyjson_doc_free(doc);
  return MC_OK;
}

static void add_str(yyjson_mut_doc *doc, yyjson_mut_val *obj, const char *key, const char *v) {
  if (v && *v) yyjson_mut_obj_add_str(doc, obj, key, v);
}

static mc_status sidecar_write(const char *path, const sidecar *s) {
  yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
  if (!doc) return MC_ERR_NOMEM;
  yyjson_mut_val *root = yyjson_mut_obj(doc);
  yyjson_mut_doc_set_root(doc, root);
  yyjson_mut_obj_add_int(doc, root, "v", SIDECAR_VERSION);
  yyjson_mut_obj_add_bool(doc, root, "found", s->found != 0);
  yyjson_mut_obj_add_sint(doc, root, "checked_ms", s->checked_ms);
  add_str(doc, root, "mbid", s->mbid);
  add_str(doc, root, "file", s->file);
  add_str(doc, root, "author", s->author);
  add_str(doc, root, "license", s->license);
  add_str(doc, root, "license_url", s->license_url);
  add_str(doc, root, "source_url", s->source_url);
  size_t len = 0;
  char *text = yyjson_mut_write(doc, YYJSON_WRITE_PRETTY, &len);
  yyjson_mut_doc_free(doc);
  if (!text) return MC_ERR_NOMEM;
  mc_status st = write_atomic(path, text, len);
  free(text);
  return st;
}

/* --- What frontends read --- */

void mc_artist_photo_info_free(mc_artist_photo_info *info) {
  if (!info) return;
  free(info->path);
  free(info->author);
  free(info->license);
  free(info->license_url);
  free(info->source_url);
  free(info);
}

mc_status mc_artist_photo_get(mc_library *lib, const char *config_dir, const char *artist_uid,
                              mc_artist_photo_info **out) {
  if (!out) return MC_ERR_INVALID_ARG;
  *out = NULL;
  if (!lib || !config_dir || !uid_ok(artist_uid)) return MC_ERR_INVALID_ARG;
  char *dir = cache_dir(config_dir, mc_library_uid(lib));
  char *jpg = dir ? cache_file(dir, artist_uid, ".jpg") : NULL;
  char *json = dir ? cache_file(dir, artist_uid, ".json") : NULL;
  free(dir);
  mc_status st = jpg && json ? MC_OK : MC_ERR_NOMEM;
  sidecar s = {0};
  if (st == MC_OK && !mc_file_exists(jpg)) st = MC_ERR_NOT_FOUND;
  if (st == MC_OK && (st = sidecar_read(json, &s)) == MC_OK && !s.found) st = MC_ERR_NOT_FOUND;
  free(json);
  mc_artist_photo_info *info = st == MC_OK ? calloc(1, sizeof *info) : NULL;
  if (st == MC_OK && !info) st = MC_ERR_NOMEM;
  if (info) {
    info->path = jpg;
    jpg = NULL;
    info->author = s.author;
    info->license = s.license;
    info->license_url = s.license_url;
    info->source_url = s.source_url;
    s.author = s.license = s.license_url = s.source_url = NULL;
    *out = info;
  }
  free(jpg);
  sidecar_clear(&s);
  return st;
}

char *mc_artist_photo_credit(const mc_artist_photo_info *info) {
  const char *author = info && info->author && *info->author ? info->author : NULL;
  const char *license = info && info->license && *info->license ? info->license : NULL;
  if (author && license) return mc_format_alloc(mc_str(MC_STR_ARTIST_PHOTO_CREDIT), MC_S(author), MC_S(license));
  return mc_format_alloc(mc_str(MC_STR_ARTIST_PHOTO_CREDIT_ONE),
                         MC_S(author ? author : license ? license : "Wikimedia Commons"));
}

/* --- Text --- */

static size_t put_utf8(char *out, uint32_t c) {
  if (c < 0x80) {
    out[0] = (char)c;
    return 1;
  }
  if (c < 0x800) {
    out[0] = (char)(0xC0 | (c >> 6));
    out[1] = (char)(0x80 | (c & 0x3F));
    return 2;
  }
  if (c < 0x10000) {
    out[0] = (char)(0xE0 | (c >> 12));
    out[1] = (char)(0x80 | ((c >> 6) & 0x3F));
    out[2] = (char)(0x80 | (c & 0x3F));
    return 3;
  }
  out[0] = (char)(0xF0 | (c >> 18));
  out[1] = (char)(0x80 | ((c >> 12) & 0x3F));
  out[2] = (char)(0x80 | ((c >> 6) & 0x3F));
  out[3] = (char)(0x80 | (c & 0x3F));
  return 4;
}

/* The entity at s ("&amp;" and the like), as a code point, with *len its length; 0 if it isn't
 * one known. */
static uint32_t entity(const char *s, size_t *len) {
  static const struct {
    const char *name;
    uint32_t c;
  } named[] = {{"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&apos;", '\''},
               {"&nbsp;", ' '}, {"&ndash;", 0x2013}, {"&mdash;", 0x2014}, {"&copy;", 0xA9}};
  for (size_t i = 0; i < sizeof named / sizeof named[0]; i++) {
    size_t n = strlen(named[i].name);
    if (!strncmp(s, named[i].name, n)) {
      *len = n;
      return named[i].c;
    }
  }
  if (s[1] != '#') return 0;
  int hex = s[2] == 'x' || s[2] == 'X';
  const char *p = s + (hex ? 3 : 2);
  uint32_t c = 0;
  int digits = 0;
  for (; digits < 8; p++, digits++) {
    int d = *p >= '0' && *p <= '9' ? *p - '0'
            : hex && *p >= 'a' && *p <= 'f' ? *p - 'a' + 10
            : hex && *p >= 'A' && *p <= 'F' ? *p - 'A' + 10
                                             : -1;
    if (d < 0) break;
    c = c * (hex ? 16u : 10u) + (uint32_t)d;
  }
  if (!digits || *p != ';' || c == 0 || c > 0x10FFFF || (c >= 0xD800 && c <= 0xDFFF)) return 0;
  *len = (size_t)(p + 1 - s);
  return c;
}

char *ap_html_text(const char *html) {
  if (!html) return NULL;
  size_t cap = strlen(html) + 1;
  char *out = malloc(cap < 8 ? 8 : cap);
  if (!out) return NULL;
  size_t n = 0;
  int space = 0;
  for (const char *s = html; *s;) {
    char buf[4];
    size_t blen = 0;
    if (*s == '<') {
      const char *end = strchr(s, '>');
      if (!end) break;
      /* A line break or a new block reads as a space. */
      space = 1;
      s = end + 1;
      continue;
    }
    if (*s == '&') {
      size_t elen = 0;
      uint32_t c = entity(s, &elen);
      if (c) {
        s += elen;
        if (c == ' ') {
          space = 1;
          continue;
        }
        blen = put_utf8(buf, c);
      }
    }
    if (!blen) {
      if (*s == ' ' || *s == '\t' || *s == '\n' || *s == '\r') {
        space = 1;
        s++;
        continue;
      }
      buf[0] = *s++;
      blen = 1;
    }
    if (space && n) {
      if (n + 1 >= cap) break;
      out[n++] = ' ';
    }
    space = 0;
    if (n + blen >= cap) break; /* an entity is never shorter decoded than written */
    memcpy(out + n, buf, blen);
    n += blen;
  }
  /* Cut long ones at a character's start. */
  if (n > MAX_TEXT) {
    n = MAX_TEXT;
    while (n > 0 && ((unsigned char)out[n] & 0xC0) == 0x80) n--;
    while (n > 0 && out[n - 1] == ' ') n--;
  }
  out[n] = '\0';
  if (!n) {
    free(out);
    return NULL;
  }
  return out;
}

/* --- Parsing Wikimedia's answers --- */

mc_status ap_wikidata_image_parse(const char *json, size_t len, char *out, size_t cap) {
  if (cap) out[0] = '\0';
  yyjson_doc *doc = yyjson_read(json, len, 0);
  if (!doc) return MC_ERR_FORMAT;
  yyjson_val *claims = yyjson_obj_get(yyjson_obj_get(yyjson_doc_get_root(doc), "claims"), "P18");
  const char *best = NULL;
  int best_rank = 0; /* 2 preferred, 1 normal */
  size_t idx, max;
  yyjson_val *c;
  yyjson_arr_foreach(claims, idx, max, c) {
    const char *rank = yyjson_get_str(yyjson_obj_get(c, "rank"));
    int r = rank && !strcmp(rank, "preferred") ? 2 : rank && !strcmp(rank, "deprecated") ? 0 : 1;
    yyjson_val *snak = yyjson_obj_get(c, "mainsnak");
    const char *value = yyjson_get_str(yyjson_obj_get(yyjson_obj_get(snak, "datavalue"), "value"));
    if (r > best_rank && value && *value && !strchr(value, '/')) {
      best = value;
      best_rank = r;
    }
  }
  mc_status st = MC_ERR_NOT_FOUND;
  if (best && strlen(best) < cap) {
    memcpy(out, best, strlen(best) + 1);
    st = MC_OK;
  }
  yyjson_doc_free(doc);
  return st;
}

void ap_commons_clear(ap_commons *c) {
  free(c->thumb_url);
  free(c->source_url);
  free(c->author);
  free(c->license);
  free(c->license_url);
  memset(c, 0, sizeof *c);
}

static char *meta_value(yyjson_val *meta, const char *key) {
  return json_str(yyjson_obj_get(meta, key), "value");
}

static int is_https(const char *url) {
  return url && !strncmp(url, "https://", 8);
}

mc_status ap_commons_parse(const char *json, size_t len, ap_commons *out) {
  memset(out, 0, sizeof *out);
  yyjson_doc *doc = yyjson_read(json, len, 0);
  if (!doc) return MC_ERR_FORMAT;
  yyjson_val *pages = yyjson_obj_get(yyjson_obj_get(yyjson_doc_get_root(doc), "query"), "pages");
  /* formatversion=2 gives an array; the older form an object by page id. */
  yyjson_val *page = yyjson_is_arr(pages) ? yyjson_arr_get_first(pages) : NULL;
  if (yyjson_is_obj(pages)) {
    yyjson_obj_iter it = yyjson_obj_iter_with(pages);
    yyjson_val *key = yyjson_obj_iter_next(&it);
    page = key ? yyjson_obj_iter_get_val(key) : NULL;
  }
  yyjson_val *info = yyjson_arr_get_first(yyjson_obj_get(page, "imageinfo"));
  mc_status st = MC_ERR_NOT_FOUND;
  if (info && !yyjson_obj_get(page, "missing")) {
    out->thumb_url = json_str(info, "thumburl");
    if (!out->thumb_url) out->thumb_url = json_str(info, "url");
    out->source_url = json_str(info, "descriptionurl");
    yyjson_val *meta = yyjson_obj_get(info, "extmetadata");
    char *html = meta_value(meta, "Artist");
    if (!html) html = meta_value(meta, "Attribution");
    out->author = ap_html_text(html);
    free(html);
    html = meta_value(meta, "LicenseShortName");
    out->license = ap_html_text(html);
    free(html);
    out->license_url = meta_value(meta, "LicenseUrl");
    /* Only links of the web's own kind are kept: they're handed to a browser. */
    if (out->license_url && strncmp(out->license_url, "https://", 8) && strncmp(out->license_url, "http://", 7)) {
      free(out->license_url);
      out->license_url = NULL;
    }
    st = is_https(out->thumb_url) && is_https(out->source_url) ? MC_OK : MC_ERR_FORMAT;
    if (st != MC_OK) ap_commons_clear(out);
  }
  yyjson_doc_free(doc);
  return st;
}

/* --- The image --- */

typedef struct mem_sink {
  unsigned char *data;
  size_t len, cap;
  int failed;
} mem_sink;

static void sink_write(void *user, void *data, int size) {
  mem_sink *s = user;
  if (s->failed || size <= 0) return;
  if (s->len + (size_t)size > s->cap) {
    size_t cap = s->cap ? s->cap : 65536;
    while (cap < s->len + (size_t)size) cap *= 2;
    unsigned char *grown = realloc(s->data, cap);
    if (!grown) {
      s->failed = 1;
      return;
    }
    s->data = grown;
    s->cap = cap;
  }
  memcpy(s->data + s->len, data, (size_t)size);
  s->len += (size_t)size;
}

mc_status ap_square(const mc_buffer *img, mc_buffer *out) {
  out->data = NULL;
  out->len = 0;
  const char *ext = NULL;
  if (mc_coverart_check(img, &ext) != MC_OK) return MC_ERR_FORMAT;
  int w = 0, h = 0, comp = 0;
  stbi_uc *px = stbi_load_from_memory((const stbi_uc *)img->data, (int)img->len, &w, &h, &comp, 4);
  if (!px) return MC_ERR_FORMAT;
  /* The middle across; down, a fifth of the way from the top of what's spare, so a portrait
   * keeps its head. */
  int side = w < h ? w : h;
  int x0 = (w - side) / 2, y0 = (h - side) / 5;
  int size = side < MC_ARTIST_PHOTO_SIZE ? side : MC_ARTIST_PHOTO_SIZE;
  unsigned char *sq = malloc((size_t)size * (size_t)size * 3);
  if (!sq) {
    stbi_image_free(px);
    return MC_ERR_NOMEM;
  }
  /* Each output pixel averages the source pixels under it; see-through ones count as white. */
  for (int ty = 0; ty < size; ty++) {
    int sy0 = y0 + (int)((int64_t)ty * side / size), sy1 = y0 + (int)((int64_t)(ty + 1) * side / size);
    if (sy1 <= sy0) sy1 = sy0 + 1;
    for (int tx = 0; tx < size; tx++) {
      int sx0 = x0 + (int)((int64_t)tx * side / size), sx1 = x0 + (int)((int64_t)(tx + 1) * side / size);
      if (sx1 <= sx0) sx1 = sx0 + 1;
      uint32_t sum[3] = {0, 0, 0};
      for (int y = sy0; y < sy1; y++) {
        const stbi_uc *p = px + ((size_t)y * (size_t)w + (size_t)sx0) * 4;
        for (int x = sx0; x < sx1; x++, p += 4)
          for (int c = 0; c < 3; c++) sum[c] += (p[c] * p[3] + 255u * (255u - p[3]) + 127u) / 255u;
      }
      uint32_t n = (uint32_t)((sy1 - sy0) * (sx1 - sx0));
      unsigned char *o = sq + ((size_t)ty * (size_t)size + (size_t)tx) * 3;
      for (int c = 0; c < 3; c++) o[c] = (unsigned char)((sum[c] + n / 2) / n);
    }
  }
  stbi_image_free(px);
  mem_sink sink = {0};
  int ok = stbi_write_jpg_to_func(sink_write, &sink, size, size, 3, sq, JPEG_QUALITY);
  free(sq);
  if (!ok || sink.failed || !sink.len) {
    free(sink.data);
    return ok ? MC_ERR_NOMEM : MC_ERR_FORMAT;
  }
  out->data = (char *)sink.data;
  out->len = sink.len;
  return MC_OK;
}

/* --- Requests --- */

/* GETs url from Wikimedia, a request at a time. MC_ERR_NOT_FOUND for a 404, MC_ERR_NET for a
 * failure that may pass (no network, Wikimedia busy or asking us to slow down). */
static mc_status wm_get(const char *url, mc_buffer *body, const mc_http_cancel *cancel) {
  body->data = NULL;
  body->len = 0;
  long http = 0;
  mc_status st;
  if (g_fake) {
    st = g_fake(url, body, &http, cancel);
  } else {
    if (mc_ratelimit_wait_cancel(&g_wm_rate, cancel)) return MC_ERR_NET;
    st = mc_http_get_cancel(url, body, &http, cancel, NULL, 0);
  }
  mb_trace("GET %s -> %s %ld", url, st == MC_OK ? "HTTP" : "failed", http);
  if (st != MC_OK) {
    mc_buffer_free(body);
    return st;
  }
  if (http == 200) return MC_OK;
  mc_buffer_free(body);
  if (http == 404 || http == 410) return MC_ERR_NOT_FOUND;
  mc_log("kithcore: artist photos: HTTP %ld for %s\n", http, url);
  return http == 429 || http >= 500 ? MC_ERR_NET : MC_ERR_NOT_FOUND;
}

/* The Commons file Wikidata item qid names as its image, into file. */
static mc_status wikidata_image(const char *qid, char *file, size_t cap, const mc_http_cancel *cancel) {
  char url[256];
  snprintf(url, sizeof url, WIKIDATA_API "?action=wbgetclaims&format=json&property=P18&entity=%s", qid);
  mc_buffer body;
  mc_status st = wm_get(url, &body, cancel);
  if (st != MC_OK) return st;
  st = ap_wikidata_image_parse(body.data, body.len, file, cap);
  mc_buffer_free(&body);
  return st == MC_ERR_FORMAT ? MC_ERR_NOT_FOUND : st;
}

static mc_status commons_info(const char *file, ap_commons *out, const mc_http_cancel *cancel) {
  memset(out, 0, sizeof *out);
  size_t tlen = strlen(file) + 6;
  char *title = malloc(tlen);
  if (!title) return MC_ERR_NOMEM;
  snprintf(title, tlen, "File:%s", file);
  char *esc = mc_url_escape(title);
  free(title);
  if (!esc) return MC_ERR_NOMEM;
  size_t ulen = strlen(esc) + 256;
  char *url = malloc(ulen);
  if (!url) {
    free(esc);
    return MC_ERR_NOMEM;
  }
  snprintf(url, ulen,
           COMMONS_API "?action=query&format=json&formatversion=2&prop=imageinfo"
                       "&iiprop=url%%7Cextmetadata&iiurlwidth=%d"
                       "&iiextmetadatafilter=Artist%%7CAttribution%%7CLicenseShortName%%7CLicenseUrl"
                       "&titles=%s",
           THUMB_WIDTH, esc);
  free(esc);
  mc_buffer body;
  mc_status st = wm_get(url, &body, cancel);
  free(url);
  if (st != MC_OK) return st;
  st = ap_commons_parse(body.data, body.len, out);
  mc_buffer_free(&body);
  return st == MC_ERR_FORMAT ? MC_ERR_NOT_FOUND : st;
}

/* --- Looking one artist up --- */

/* Finds artist mbid's photo: *img the square JPEG, *meta where it's from. */
static mc_status find_photo(const char *mbid, mc_buffer *img, sidecar *meta, const mc_http_cancel *cancel) {
  mb_call call = {.cancel = cancel};
  mb_artist_links links;
  mc_status st = mb_lookup_artist_links(mbid, &links, &call);
  if (st == MC_ERR_INVALID_ARG) st = MC_ERR_NOT_FOUND; /* not an id: never will be found */
  if (st != MC_OK) return st;

  char file[256] = "";
  if (links.wikidata[0]) {
    st = wikidata_image(links.wikidata, file, sizeof file, cancel);
    if (st != MC_OK && st != MC_ERR_NOT_FOUND) return st;
  }
  if (!file[0]) snprintf(file, sizeof file, "%s", links.commons_file);
  if (!file[0]) return MC_ERR_NOT_FOUND;

  ap_commons info;
  if ((st = commons_info(file, &info, cancel)) != MC_OK) return st;
  mc_buffer raw;
  st = wm_get(info.thumb_url, &raw, cancel);
  if (st == MC_OK) {
    st = ap_square(&raw, img);
    if (st != MC_OK) st = st == MC_ERR_NOMEM ? st : MC_ERR_NOT_FOUND; /* not a JPEG or PNG */
    mc_buffer_free(&raw);
  }
  if (st == MC_OK) {
    meta->file = mc_strdup(file);
    meta->author = info.author;
    meta->license = info.license;
    meta->license_url = info.license_url;
    meta->source_url = info.source_url;
    info.author = info.license = info.license_url = info.source_url = NULL;
  }
  ap_commons_clear(&info);
  return st;
}

mc_status ap_fetch_one(mc_library *lib, const char *config_dir, const char *artist_uid,
                       const char *mbid, const mc_http_cancel *cancel, int *changed) {
  if (changed) *changed = 0;
  if (!lib || !config_dir || !uid_ok(artist_uid) || !mbid) return MC_ERR_INVALID_ARG;
  char *dir = cache_dir(config_dir, mc_library_uid(lib));
  char *jpg = dir ? cache_file(dir, artist_uid, ".jpg") : NULL;
  char *json = dir ? cache_file(dir, artist_uid, ".json") : NULL;
  mc_status st = jpg && json ? mc_mkdirs(dir) : MC_ERR_NOMEM;
  free(dir);

  mc_buffer img = {0};
  sidecar meta = {0};
  if (st == MC_OK) st = find_photo(mbid, &img, &meta, cancel);
  int had = jpg && mc_file_exists(jpg);
  if (st == MC_OK || st == MC_ERR_NOT_FOUND) {
    mc_status found = st;
    meta.found = found == MC_OK;
    meta.checked_ms = (int64_t)mc_wall_ms();
    meta.mbid = mc_strdup(mbid);
    /* The photo first and the sidecar after, so a sidecar saying found always has one. */
    if (found == MC_OK) st = write_atomic(jpg, img.data, img.len);
    else if (had) mc_remove(jpg);
    if (st == MC_OK || found == MC_ERR_NOT_FOUND) {
      mc_status written = sidecar_write(json, &meta);
      if (found == MC_OK) st = written;
    }
    if (changed) *changed = found == MC_OK ? st == MC_OK : had;
  }
  mc_buffer_free(&img);
  sidecar_clear(&meta);
  free(jpg);
  free(json);
  return st;
}

/* --- The worker --- */

typedef struct uid_vec {
  char (*items)[MC_UID_STRLEN];
  int count, cap;
} uid_vec;

static int uid_vec_push(uid_vec *v, const char *uid) {
  for (int i = 0; i < v->count; i++)
    if (!strcmp(v->items[i], uid)) return 1;
  if (v->count == v->cap) {
    int cap = v->cap ? v->cap * 2 : 8;
    void *grown = realloc(v->items, (size_t)cap * sizeof *v->items);
    if (!grown) return 0;
    v->items = grown;
    v->cap = cap;
  }
  snprintf(v->items[v->count++], MC_UID_STRLEN, "%s", uid);
  return 1;
}

struct mc_artist_photos {
  char *lib_dir;
  char *config_dir;
  mc_artist_photo_fn changed;
  void *user;
  mc_mutex lock;
  mc_cond cond;
  int stop;
  uint64_t wake_at; /* mc_mono_ms() at which to look for artists; 0 for not until kicked */
  uid_vec retry;    /* artists to look up again now */
  int retry_misses; /* every miss to be forgotten */
  int passes;       /* finished, for tests */
  mc_thread thread;
};

static int stopping(void *user) {
  mc_artist_photos *ap = user;
  mc_mutex_lock(&ap->lock);
  int stop = ap->stop;
  mc_mutex_unlock(&ap->lock);
  return stop;
}

/* Whether the artist needs looking up, by what's saved. */
static int due(const char *dir, const char *uid, const char *mbid, uint64_t now_wall) {
  char *json = cache_file(dir, uid, ".json");
  sidecar s;
  mc_status st = json ? sidecar_read(json, &s) : MC_ERR_NOMEM;
  int is_due = 1;
  if (st == MC_OK) {
    if (!s.mbid || strcmp(s.mbid, mbid)) is_due = 1; /* their id was edited */
    else if (!s.found) is_due = now_wall >= (uint64_t)s.checked_ms + MC_ARTIST_PHOTO_RECHECK_DAYS * DAY_MS;
    else {
      char *jpg = cache_file(dir, uid, ".jpg");
      is_due = !jpg || !mc_file_exists(jpg);
      free(jpg);
    }
    sidecar_clear(&s);
  } else if (st == MC_ERR_NOMEM || st == MC_ERR_IO) {
    is_due = 0;
  }
  free(json);
  return is_due;
}

typedef struct name_list {
  char **items;
  int count, cap;
} name_list;

static void collect_json(void *user, const char *name, int is_dir) {
  name_list *l = user;
  size_t n = strlen(name);
  if (is_dir || n < 6 || strcmp(name + n - 5, ".json")) return;
  if (l->count == l->cap) {
    int cap = l->cap ? l->cap * 2 : 64;
    char **grown = realloc(l->items, (size_t)cap * sizeof *grown);
    if (!grown) return;
    l->items = grown;
    l->cap = cap;
  }
  char *copy = mc_strdup(name);
  if (copy) l->items[l->count++] = copy;
}

/* Forgets every miss saved in dir, so the next pass asks about them again. Listed first, then
 * deleted, so the listing isn't changed under it. */
static void drop_misses(const char *dir) {
  name_list l = {0};
  mc_list_dir(dir, collect_json, &l);
  for (int i = 0; i < l.count; i++) {
    size_t len = strlen(dir) + strlen(l.items[i]) + 2;
    char *path = malloc(len);
    sidecar s;
    if (path) snprintf(path, len, "%s%c%s", dir, MC_PATH_SEP, l.items[i]);
    if (path && sidecar_read(path, &s) == MC_OK) {
      if (!s.found) mc_remove(path);
      sidecar_clear(&s);
    }
    free(path);
    free(l.items[i]);
  }
  free(l.items);
}

/* The artists to look up, in order: (uid, mbid) pairs of those with an id and something here.
 * uids (count n) first, if given, whatever's saved for them. */
typedef struct candidate {
  char uid[MC_UID_STRLEN];
  char *mbid;
} candidate;

static void free_candidates(candidate *c, int n) {
  for (int i = 0; i < n; i++) free(c[i].mbid);
  free(c);
}

#define ARTIST_HERE                                                                                   \
  "(EXISTS (SELECT 1 FROM track_artists ta JOIN files f ON f.track_uid = ta.track_uid"                \
  "         WHERE ta.artist_uid = ar.uid)"                                                             \
  " OR EXISTS (SELECT 1 FROM album_artists aa JOIN tracks t ON t.album_uid = aa.album_uid"            \
  "            JOIN files f ON f.track_uid = t.uid WHERE aa.artist_uid = ar.uid)"                      \
  " OR EXISTS (SELECT 1 FROM tracks t JOIN files f ON f.track_uid = t.uid WHERE t.artist_uid = ar.uid))"

static mc_status list_candidates(mc_library *lib, const char *only_uid, candidate **out, int *n) {
  *out = NULL;
  *n = 0;
  const char *sql = only_uid ? "SELECT ar.uid, ar.mb_artistid FROM artists ar WHERE ar.uid = ?1"
                             : "SELECT ar.uid, ar.mb_artistid FROM artists ar"
                               " WHERE coalesce(ar.mb_artistid, '') <> '' AND " ARTIST_HERE
                               " ORDER BY coalesce(ar.sort_name, ar.name) COLLATE NOCASE, ar.uid";
  sqlite3_stmt *stmt = NULL;
  if (sqlite3_prepare_v2(mc_library_db(lib), sql, -1, &stmt, NULL) != SQLITE_OK) return MC_ERR_DB;
  if (only_uid) sqlite3_bind_text(stmt, 1, only_uid, -1, SQLITE_TRANSIENT);
  candidate *c = NULL;
  int count = 0, cap = 0, rc;
  mc_status st = MC_OK;
  while ((rc = sqlite3_step(stmt)) == SQLITE_ROW) {
    const char *uid = (const char *)sqlite3_column_text(stmt, 0);
    const char *mbid = (const char *)sqlite3_column_text(stmt, 1);
    if (!uid || !uid_ok(uid)) continue;
    if (count == cap) {
      cap = cap ? cap * 2 : 64;
      candidate *grown = realloc(c, (size_t)cap * sizeof *grown);
      if (!grown) {
        st = MC_ERR_NOMEM;
        break;
      }
      c = grown;
    }
    snprintf(c[count].uid, sizeof c[count].uid, "%s", uid);
    c[count].mbid = mbid && *mbid ? mc_strdup(mbid) : NULL;
    count++;
  }
  if (st == MC_OK && rc != SQLITE_DONE && rc != SQLITE_ROW) st = MC_ERR_DB;
  sqlite3_finalize(stmt);
  if (st != MC_OK) {
    free_candidates(c, count);
    return st;
  }
  *out = c;
  *n = count;
  return MC_OK;
}

static void tell(mc_artist_photos *ap, const char *uid) {
  if (ap->changed) ap->changed(ap->user, uid);
}

/* An artist asked for again who has no id now: whatever's saved goes. */
static void drop_saved(mc_artist_photos *ap, const char *dir, const char *uid) {
  char *jpg = cache_file(dir, uid, ".jpg");
  char *json = cache_file(dir, uid, ".json");
  int had = jpg && mc_file_exists(jpg);
  if (jpg) mc_remove(jpg);
  if (json) mc_remove(json);
  free(jpg);
  free(json);
  if (had) tell(ap, uid);
}

/* One look through the library. MC_ERR_NET if it stopped on a network failure. */
static mc_status run_pass(mc_artist_photos *ap, mc_library *lib) {
  mc_http_cancel cancel = {stopping, ap};
  char *dir = cache_dir(ap->config_dir, mc_library_uid(lib));
  if (!dir) return MC_ERR_NOMEM;
  mc_status st = MC_OK;

  for (;;) {
    /* Artists asked for again come first, one at a time, as they may come while a pass runs. */
    char uid[MC_UID_STRLEN] = "";
    int misses = 0;
    mc_mutex_lock(&ap->lock);
    if (ap->retry.count) {
      snprintf(uid, sizeof uid, "%s", ap->retry.items[0]);
      memmove(ap->retry.items, ap->retry.items + 1, (size_t)(--ap->retry.count) * sizeof *ap->retry.items);
    }
    misses = ap->retry_misses;
    ap->retry_misses = 0;
    int stop = ap->stop;
    mc_mutex_unlock(&ap->lock);
    if (stop) break;
    if (misses) drop_misses(dir);
    if (!uid[0]) break;
    candidate *c = NULL;
    int n = 0;
    if (list_candidates(lib, uid, &c, &n) == MC_OK && n == 1) {
      if (!c[0].mbid) {
        drop_saved(ap, dir, uid);
      } else {
        int changed = 0;
        st = ap_fetch_one(lib, ap->config_dir, uid, c[0].mbid, &cancel, &changed);
        if (changed) tell(ap, uid);
      }
    }
    free_candidates(c, n);
    if (st == MC_ERR_NET) {
      /* Asked for again, so it's still wanted once the network's back. */
      mc_mutex_lock(&ap->lock);
      uid_vec_push(&ap->retry, uid);
      mc_mutex_unlock(&ap->lock);
      free(dir);
      return st;
    }
    st = MC_OK;
  }

  candidate *c = NULL;
  int n = 0;
  if (list_candidates(lib, NULL, &c, &n) != MC_OK) {
    free(dir);
    return MC_ERR_DB;
  }
  uint64_t now = mc_wall_ms();
  for (int i = 0; i < n && !stopping(ap); i++) {
    /* One asked for again meanwhile goes first: next pass, which starts at once. */
    mc_mutex_lock(&ap->lock);
    int retry = ap->retry.count > 0 || ap->retry_misses;
    mc_mutex_unlock(&ap->lock);
    if (retry) break;
    if (!due(dir, c[i].uid, c[i].mbid, now)) continue;
    int changed = 0;
    st = ap_fetch_one(lib, ap->config_dir, c[i].uid, c[i].mbid, &cancel, &changed);
    if (changed) tell(ap, c[i].uid);
    if (st == MC_ERR_NET) break;
    if (st != MC_OK && st != MC_ERR_NOT_FOUND)
      mc_log("kithcore: artist photos: %s: %s\n", c[i].uid, mc_status_str(st));
    st = MC_OK;
  }
  free_candidates(c, n);
  free(dir);
  return st;
}

static void worker(void *arg) {
  mc_artist_photos *ap = arg;
  mc_thread_background();
  for (;;) {
    mc_mutex_lock(&ap->lock);
    for (;;) {
      if (ap->stop) break;
      uint64_t now = mc_mono_ms();
      if (ap->wake_at && now >= ap->wake_at) break;
      uint64_t wait = ap->wake_at ? ap->wake_at - now : 60000;
      mc_cond_wait_ms(&ap->cond, &ap->lock, (uint32_t)(wait > 60000 ? 60000 : wait));
    }
    int stop = ap->stop;
    ap->wake_at = 0;
    mc_mutex_unlock(&ap->lock);
    if (stop) break;

    mc_library *lib = NULL;
    mc_status st = mc_library_open_internal(ap->lib_dir, &lib);
    if (st == MC_OK) {
      st = run_pass(ap, lib);
      mc_library_close(lib);
    }
    mc_mutex_lock(&ap->lock);
    uint64_t next = mc_mono_ms() + (st == MC_ERR_NET ? g_offline_ms : IDLE_MS);
    /* A kick or retry while it ran is kept: whichever comes first. */
    if (!ap->wake_at || next < ap->wake_at) ap->wake_at = next;
    ap->passes++;
    mc_cond_broadcast(&ap->cond);
    mc_mutex_unlock(&ap->lock);
  }
}

mc_status mc_artist_photos_new(mc_library *lib, const char *config_dir, mc_artist_photo_fn changed,
                               void *user, mc_artist_photos **out) {
  if (!out) return MC_ERR_INVALID_ARG;
  *out = NULL;
  if (!lib || !config_dir) return MC_ERR_INVALID_ARG;
  mc_artist_photos *ap = calloc(1, sizeof *ap);
  if (!ap) return MC_ERR_NOMEM;
  ap->lib_dir = mc_strdup(mc_library_dir(lib));
  ap->config_dir = mc_strdup(config_dir);
  ap->changed = changed;
  ap->user = user;
  if (!ap->lib_dir || !ap->config_dir) {
    free(ap->lib_dir);
    free(ap->config_dir);
    free(ap);
    return MC_ERR_NOMEM;
  }
  mc_mutex_init(&ap->lock);
  mc_cond_init(&ap->cond);
  ap->wake_at = mc_mono_ms() + g_kick_ms; /* not in the way of the app's start */
  mc_status st = mc_thread_start(&ap->thread, worker, ap);
  if (st != MC_OK) {
    mc_cond_destroy(&ap->cond);
    mc_mutex_destroy(&ap->lock);
    free(ap->lib_dir);
    free(ap->config_dir);
    free(ap);
    return st;
  }
  *out = ap;
  return MC_OK;
}

void mc_artist_photos_free(mc_artist_photos *ap) {
  if (!ap) return;
  mc_mutex_lock(&ap->lock);
  ap->stop = 1;
  mc_cond_broadcast(&ap->cond);
  mc_mutex_unlock(&ap->lock);
  mc_thread_join(&ap->thread);
  mc_cond_destroy(&ap->cond);
  mc_mutex_destroy(&ap->lock);
  free(ap->retry.items);
  free(ap->lib_dir);
  free(ap->config_dir);
  free(ap);
}

int ap_wait_pass(mc_artist_photos *ap, int after, uint32_t timeout_ms) {
  uint64_t end = mc_mono_ms() + timeout_ms;
  mc_mutex_lock(&ap->lock);
  while (ap->passes <= after && mc_mono_ms() < end) mc_cond_wait_ms(&ap->cond, &ap->lock, 50);
  int passes = ap->passes;
  mc_mutex_unlock(&ap->lock);
  return passes;
}

void mc_artist_photos_kick(mc_artist_photos *ap) {
  if (!ap) return;
  mc_mutex_lock(&ap->lock);
  uint64_t at = mc_mono_ms() + g_kick_ms;
  if (!ap->wake_at || at < ap->wake_at) ap->wake_at = at;
  mc_cond_broadcast(&ap->cond);
  mc_mutex_unlock(&ap->lock);
}

mc_status mc_artist_photos_retry(mc_artist_photos *ap, const char *artist_uid) {
  if (!ap || (artist_uid && !uid_ok(artist_uid))) return MC_ERR_INVALID_ARG;
  mc_mutex_lock(&ap->lock);
  int ok = 1;
  if (artist_uid) ok = uid_vec_push(&ap->retry, artist_uid);
  else ap->retry_misses = 1;
  uint64_t now = mc_mono_ms();
  if (!ap->wake_at || now < ap->wake_at) ap->wake_at = now;
  mc_cond_broadcast(&ap->cond);
  mc_mutex_unlock(&ap->lock);
  return ok ? MC_OK : MC_ERR_NOMEM;
}
