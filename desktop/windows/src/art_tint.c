#define COBJMACROS
#include "art_tint.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

#include "cover.h"
#include "kithcore/artcolors.h"
#include "theme.h"

enum {
  PX = 128,        /* the cover is looked at this big, as on Linux and Android */
  CACHE_SIZE = 32, /* covers whose colours are remembered: plenty for a queue */
  FADE_MS = 700,   /* from one set of colours to the next */
  ARRIVE_MS = 250, /* the first colours, from clear */
  SNAP_MS = 150,   /* colours this soon after starting are taken at once */
  FRAME_MS = 16,   /* a fade's steps */
  CELL = 16,       /* the tint is worked out every CELL pixels and smoothed between: it's that soft */
  CELL_SHIFT = 4,
  FADE_TIMER = 1,
};
#define WM_APP_FOUND (WM_APP + 1) /* lParam: a job, done */

/* On top of the core's toning (mc_art_glows(): dark tone 30 or light tone 86, chroma at most
 * 40, alpha 0.8 at a glow's centre), which already keeps the theme's text readable on the
 * glows' colours whatever the cover: Windows 11 keeps its backdrop quiet, and Mica should
 * still show through, so the glows are weaker, and where they overlap they're held to
 * MAX_ALPHA. Whatever is between the frame and a glow's colour reads as well as both do. */
#define STRENGTH 0.75f  /* the glows' alpha, times the core's */
#define MAX_ALPHA 0.7f  /* the most the tint covers of the backdrop, anywhere */
#define GLOW_RADIUS 0.75f /* of the window's longer side, as mc_art_glows() says */

typedef struct rgba {
  float r, g, b, a; /* straight, 0 to 1 */
} rgba;

typedef struct cached {
  wchar_t *dir;
  mc_art_color colors[MC_ART_COLORS_MAX];
  int count;
  unsigned used; /* when last used: the least recent goes first */
} cached;

typedef struct job {
  wchar_t *dir;
  unsigned gen;
  HWND reply;
  mc_art_color colors[MC_ART_COLORS_MAX];
  int count;
} job;

static struct {
  HWND wnd, msgs; /* the main window; a message-only one, for fades and found colours */
  void (*invalidate)(void);
  DWORD started; /* GetTickCount() at art_tint_init */

  wchar_t *dir;   /* the cover's folder; NULL for none */
  unsigned gen;   /* goes up with each change of dir: a find for an older one is only remembered */
  mc_art_color colors[MC_ART_COLORS_MAX]; /* the colours shown, which may still be the last cover's */
  int count;

  /* Glows: shown is from + (to - from) * eased progress. A clear glow has alpha 0. */
  rgba from[MC_ART_GLOWS], to[MC_ART_GLOWS];
  float progress;
  DWORD fade_start, fade_ms;
  BOOL lit; /* has had colours, so new ones change rather than arrive */

  /* The tint, premultiplied, at every CELL pixels of the main window's client area, in 1/256ths
   * of a level (0 to 255 * 256) for smooth gradients: (map_w x map_h) x 4 (b, g, r, a). */
  int *map, *row; /* row: one row of the map, smoothed between two */
  int map_w, map_h, client_w, client_h;
  BOOL map_stale, map_any;

  cached cache[CACHE_SIZE];
  unsigned uses;
} t;

static void request_paint(void) {
  t.map_stale = TRUE;
  if (t.invalidate) t.invalidate();
}

/* --- Colours, found off the UI thread and remembered --- */

static void job_free(job *j) {
  free(j->dir);
  free(j);
}

static void CALLBACK find_work(PTP_CALLBACK_INSTANCE instance, void *data) {
  (void)instance;
  job *j = data;
  HRESULT co = CoInitializeEx(NULL, COINIT_MULTITHREADED);
  IWICImagingFactory *wic = NULL;
  if (SUCCEEDED(CoCreateInstance(&CLSID_WICImagingFactory, NULL, CLSCTX_INPROC_SERVER, &IID_IWICImagingFactory,
                                 (void **)&wic))) {
    const uint32_t *px = NULL;
    HBITMAP bmp = cover_decode(wic, j->dir, PX, 0, &px);
    uint8_t *rgba_px = bmp && px ? malloc((size_t)PX * PX * 4) : NULL;
    if (rgba_px) {
      /* Premultiplied BGRA to RGBA: the same for the opaque pixels, the only ones counted. */
      for (size_t i = 0; i < (size_t)PX * PX; i++) {
        uint32_t p = px[i];
        rgba_px[i * 4] = (uint8_t)(p >> 16);
        rgba_px[i * 4 + 1] = (uint8_t)(p >> 8);
        rgba_px[i * 4 + 2] = (uint8_t)p;
        rgba_px[i * 4 + 3] = (uint8_t)(p >> 24);
      }
      j->count = mc_art_colors(rgba_px, PX, PX, (size_t)PX * 4, j->colors);
      free(rgba_px);
    }
    if (bmp) DeleteObject(bmp);
    IWICImagingFactory_Release(wic);
  }
  if (SUCCEEDED(co)) CoUninitialize();
  if (!PostMessageW(j->reply, WM_APP_FOUND, 0, (LPARAM)j)) job_free(j); /* gone: nobody to tell */
}

static cached *cache_find(const wchar_t *dir) {
  for (int i = 0; i < CACHE_SIZE; i++)
    if (t.cache[i].dir && !wcscmp(t.cache[i].dir, dir)) return &t.cache[i];
  return NULL;
}

static void cache_put(const wchar_t *dir, const mc_art_color *colors, int count) {
  cached *e = cache_find(dir);
  if (!e) {
    e = &t.cache[0];
    for (int i = 0; i < CACHE_SIZE && e->dir; i++)
      if (!t.cache[i].dir || t.cache[i].used < e->used) e = &t.cache[i];
    free(e->dir);
    e->dir = _wcsdup(dir);
    if (!e->dir) return;
  }
  memcpy(e->colors, colors, sizeof *colors * (size_t)count);
  e->count = count;
  e->used = ++t.uses;
}

static void cache_drop(const wchar_t *dir) {
  cached *e = cache_find(dir);
  if (!e) return;
  free(e->dir);
  memset(e, 0, sizeof *e);
}

static void find(const wchar_t *dir) {
  job *j = t.msgs ? calloc(1, sizeof *j) : NULL;
  if (!j) return;
  j->dir = _wcsdup(dir);
  j->gen = t.gen;
  j->reply = t.msgs;
  if (!j->dir || !TrySubmitThreadpoolCallback(find_work, j, NULL)) job_free(j);
}

/* --- Fading --- */

static rgba rgba_of(uint32_t argb) {
  return (rgba){(float)((argb >> 16) & 255) / 255.0f, (float)((argb >> 8) & 255) / 255.0f,
                (float)(argb & 255) / 255.0f, (float)(argb >> 24) / 255.0f};
}

static rgba mix(const rgba *a, const rgba *b, float k) {
  return (rgba){a->r + (b->r - a->r) * k, a->g + (b->g - a->g) * k, a->b + (b->b - a->b) * k,
                a->a + (b->a - a->a) * k};
}

/* Ease in and out, cubic, as Linux's fade. */
static float eased(float p) {
  if (p < 0.5f) return 4.0f * p * p * p;
  float q = -2.0f * p + 2.0f;
  return 1.0f - q * q * q / 2.0f;
}

static void shown_glows(rgba out[MC_ART_GLOWS]) {
  float k = eased(t.progress);
  for (int i = 0; i < MC_ART_GLOWS; i++) out[i] = mix(&t.from[i], &t.to[i], k);
}

/* Moves to the glows of t.colors: at once when asked, while the window can't be seen, or just
 * after starting; otherwise in a fade, a quick one if it was clear. */
static void retarget(BOOL at_once) {
  uint32_t glows[MC_ART_GLOWS];
  BOOL lit = !theme.high_contrast && t.count > 0 && mc_art_glows(t.colors, t.count, theme.dark, glows) == MC_ART_GLOWS;
  rgba shown[MC_ART_GLOWS];
  shown_glows(shown);
  for (int i = 0; i < MC_ART_GLOWS; i++) {
    rgba target = lit ? rgba_of(glows[i]) : shown[i];
    if (!lit) target.a = 0;
    /* A glow that comes or goes keeps its colour while its alpha changes. */
    if (shown[i].a <= 0.0f) {
      shown[i] = target;
      shown[i].a = 0;
    }
    t.from[i] = shown[i];
    t.to[i] = target;
  }
  DWORD now = GetTickCount();
  BOOL visible = t.wnd && IsWindowVisible(t.wnd) && !IsIconic(t.wnd);
  if (at_once || !visible || now - t.started < SNAP_MS) {
    t.progress = 1;
    if (t.msgs) KillTimer(t.msgs, FADE_TIMER);
  } else {
    t.progress = 0;
    t.fade_start = now;
    t.fade_ms = t.lit ? FADE_MS : ARRIVE_MS;
    if (t.msgs) SetTimer(t.msgs, FADE_TIMER, FRAME_MS, NULL);
    else t.progress = 1;
  }
  if (lit) t.lit = TRUE;
  request_paint();
}

static void fade_step(void) {
  DWORD gone = GetTickCount() - t.fade_start;
  if (gone >= t.fade_ms) {
    t.progress = 1;
    KillTimer(t.msgs, FADE_TIMER);
  } else {
    t.progress = (float)gone / (float)t.fade_ms;
  }
  request_paint();
}

static void on_found(job *j) {
  cache_put(j->dir, j->colors, j->count);
  if (j->gen == t.gen) {
    memcpy(t.colors, j->colors, sizeof t.colors);
    t.count = j->count;
    retarget(FALSE);
  }
  job_free(j);
}

static LRESULT CALLBACK msgs_proc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp) {
  switch (msg) {
    case WM_TIMER:
      if (wp == FADE_TIMER) fade_step();
      return 0;
    case WM_APP_FOUND:
      on_found((job *)lp);
      return 0;
  }
  return DefWindowProcW(wnd, msg, wp, lp);
}

/* --- Public --- */

void art_tint_init(HWND wnd, void (*invalidate)(void)) {
  t.wnd = wnd;
  t.invalidate = invalidate;
  t.started = GetTickCount();
  t.progress = 1;
  WNDCLASSEXW wc = {.cbSize = sizeof wc, .lpfnWndProc = msgs_proc, .hInstance = GetModuleHandleW(NULL),
                    .lpszClassName = L"kithsong_art_tint"};
  RegisterClassExW(&wc);
  t.msgs = CreateWindowExW(0, wc.lpszClassName, NULL, 0, 0, 0, 0, 0, HWND_MESSAGE, NULL, wc.hInstance, NULL);
  if (t.dir) find(t.dir); /* a cover set before there was anywhere to hear of its colours */
}

void art_tint_free(void) {
  if (t.msgs) DestroyWindow(t.msgs); /* finds still running drop their results */
  free(t.dir);
  free(t.map);
  free(t.row);
  for (int i = 0; i < CACHE_SIZE; i++) free(t.cache[i].dir);
  memset(&t, 0, sizeof t);
}

void art_tint_set_cover(const wchar_t *cover_dir) {
  if (cover_dir ? t.dir && !wcscmp(t.dir, cover_dir) : !t.dir) return;
  free(t.dir);
  t.dir = cover_dir ? _wcsdup(cover_dir) : NULL;
  t.gen++;
  cached *e = t.dir ? cache_find(t.dir) : NULL;
  if (e) {
    e->used = ++t.uses;
    memcpy(t.colors, e->colors, sizeof t.colors);
    t.count = e->count;
  } else if (t.dir) {
    find(t.dir); /* the last cover's colours stay until these are found */
    return;
  } else {
    t.count = 0;
  }
  retarget(FALSE);
}

void art_tint_art_changed(void) {
  if (!t.dir) return;
  cache_drop(t.dir);
  t.gen++;
  find(t.dir);
}

void art_tint_theme_changed(void) {
  retarget(TRUE);
}

BOOL art_tint_shown(void) {
  if (!t.wnd || theme.high_contrast) return FALSE;
  rgba shown[MC_ART_GLOWS];
  shown_glows(shown);
  for (int i = 0; i < MC_ART_GLOWS; i++)
    if (shown[i].a > 0.001f) return TRUE;
  return FALSE;
}

/* --- Drawing --- */

/* Works out the tint at every CELL pixels, if it or the window's size changed. FALSE if there's
 * none to draw. */
static BOOL prepare(void) {
  if (!art_tint_shown()) return FALSE;
  RECT client;
  GetClientRect(t.wnd, &client);
  int w = client.right, h = client.bottom;
  if (w <= 0 || h <= 0) return FALSE;
  if (w != t.client_w || h != t.client_h || !t.map) {
    int mw = w / CELL + 2, mh = h / CELL + 2;
    int *map = malloc((size_t)mw * (size_t)mh * 4 * sizeof *map), *row = malloc((size_t)mw * 4 * sizeof *row);
    if (!map || !row) {
      free(map);
      free(row);
      return FALSE;
    }
    free(t.map);
    free(t.row);
    t.map = map;
    t.row = row;
    t.map_w = mw;
    t.map_h = mh;
    t.client_w = w;
    t.client_h = h;
    t.map_stale = TRUE;
  }
  if (!t.map_stale) return t.map_any;
  t.map_stale = FALSE;
  t.map_any = FALSE;

  rgba glows[MC_ART_GLOWS];
  float cx[MC_ART_GLOWS], cy[MC_ART_GLOWS];
  shown_glows(glows);
  for (int i = 0; i < MC_ART_GLOWS; i++) {
    mc_art_glow_center(i, &cx[i], &cy[i]);
    cx[i] *= (float)w;
    cy[i] *= (float)h;
    glows[i].a *= STRENGTH;
  }
  float radius = GLOW_RADIUS * (float)(w > h ? w : h);
  for (int y = 0; y < t.map_h; y++)
    for (int x = 0; x < t.map_w; x++) {
      /* Each glow a radial gradient from its colour to clear, over the ones before: as the
       * Linux backdrop draws them. */
      float r = 0, g = 0, b = 0, a = 0, px = (float)(x * CELL), py = (float)(y * CELL);
      for (int i = 0; i < MC_ART_GLOWS; i++) {
        if (glows[i].a <= 0.0f) continue;
        float k = 1.0f - hypotf(px - cx[i], py - cy[i]) / radius;
        if (k <= 0.0f) continue;
        float ga = glows[i].a * k;
        r = glows[i].r * ga + r * (1.0f - ga);
        g = glows[i].g * ga + g * (1.0f - ga);
        b = glows[i].b * ga + b * (1.0f - ga);
        a = ga + a * (1.0f - ga);
      }
      if (a > MAX_ALPHA) {
        float k = MAX_ALPHA / a;
        r *= k, g *= k, b *= k, a = MAX_ALPHA;
      }
      int *node = t.map + ((size_t)y * (size_t)t.map_w + (size_t)x) * 4;
      node[0] = (int)lroundf(b * 65280.0f);
      node[1] = (int)lroundf(g * 65280.0f);
      node[2] = (int)lroundf(r * 65280.0f);
      node[3] = (int)lroundf(a * 65280.0f);
      if (node[3] > 0) t.map_any = TRUE;
    }
  return t.map_any;
}

/* Where a window's client area is in the main window's. */
typedef struct offset {
  int x, y;
} offset;

static offset offset_of(HWND from) {
  POINT pt = {0, 0};
  if (from && from != t.wnd) MapWindowPoints(from, t.wnd, &pt, 1);
  return (offset){pt.x, pt.y};
}

static int clamp_int(int v, int lo, int hi) {
  return v < lo ? lo : v > hi ? hi : v;
}

/* A 4 x 4 ordered dither, in 1/16ths of a level: the tint's gradients are long and faint, and
 * would band in whole levels. */
static const int BAYER[4][4] = {{0, 8, 2, 10}, {12, 4, 14, 6}, {3, 11, 1, 9}, {15, 7, 13, 5}};

static void tint_row(void *data, int x, int y, int n, uint32_t *out) {
  const offset *o = data;
  int wy = clamp_int(y + o->y, 0, t.client_h - 1), my = wy >> CELL_SHIFT, fy = wy & (CELL - 1);
  int x0 = clamp_int(x + o->x, 0, t.client_w - 1), x1 = clamp_int(x + o->x + n - 1, 0, t.client_w - 1);
  /* The map's row at wy, smoothed between the two around it, for the columns needed. */
  const int *above = t.map + (size_t)my * (size_t)t.map_w * 4, *below = above + (size_t)t.map_w * 4;
  for (int i = (x0 >> CELL_SHIFT) * 4, end = ((x1 >> CELL_SHIFT) + 2) * 4; i < end; i++)
    t.row[i] = (above[i] * (CELL - fy) + below[i] * fy) >> CELL_SHIFT;

  COLORREF frame = theme.frame;
  BOOL mica = theme.mica;
  for (int k = 0; k < n; k++) {
    int wx = clamp_int(x + o->x + k, 0, t.client_w - 1), fx = wx & (CELL - 1);
    const int *left = t.row + (wx >> CELL_SHIFT) * 4, *right = left + 4;
    int dither = BAYER[wy & 3][wx & 3] * 16 + 8, c[4];
    for (int ch = 0; ch < 4; ch++) {
      int v = ((left[ch] * (CELL - fx) + right[ch] * fx) >> CELL_SHIFT) + dither;
      c[ch] = v >> 8 > 255 ? 255 : v >> 8;
    }
    if (mica) { /* the tint alone, over Mica: premultiplied, so no channel above alpha */
      for (int ch = 0; ch < 3; ch++)
        if (c[ch] > c[3]) c[ch] = c[3];
      out[k] = (uint32_t)c[3] << 24 | (uint32_t)c[2] << 16 | (uint32_t)c[1] << 8 | (uint32_t)c[0];
    } else { /* over the frame colour */
      int rest = 255 - c[3];
      int b = c[0] + (GetBValue(frame) * rest + 127) / 255, g = c[1] + (GetGValue(frame) * rest + 127) / 255,
          r = c[2] + (GetRValue(frame) * rest + 127) / 255;
      out[k] = 0xFF000000u | (uint32_t)(r > 255 ? 255 : r) << 16 | (uint32_t)(g > 255 ? 255 : g) << 8 |
               (uint32_t)(b > 255 ? 255 : b);
    }
  }
}

void art_tint_clear(canvas *c, const RECT *r, HWND from) {
  if (!prepare()) {
    canvas_clear(c, r, theme.frame, theme.mica ? 0 : 255);
    return;
  }
  offset o = offset_of(from);
  canvas_shader shader = {tint_row, &o};
  canvas_clear_shaded(c, r, &shader);
}

void art_tint_round_corners(canvas *c, const RECT *r, int radius, int corners, HWND from) {
  if (!prepare()) {
    canvas_round_corners(c, r, radius, corners, theme.frame, theme.mica ? 0 : 255);
    return;
  }
  offset o = offset_of(from);
  canvas_shader shader = {tint_row, &o};
  canvas_round_corners_shaded(c, r, radius, corners, &shader);
}
