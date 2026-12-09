/* The library folder's unknown files: the folder scan for a first run, moving files into
 * MC_OTHER_FILES_DIR, and the tidy service. See kithcore/library_tidy.h.
 *
 * Settling. A sweep after a sync session or import leaves files younger than an hour, which is
 * safe but would keep music dropped into the folder waiting that long. The service settles
 * files by watching them instead: a sweep deals with an unknown file only if the sweep before,
 * at least MC_TIDY_QUIET_MS earlier, saw it with the same size and modified time, and the
 * watcher has seen no change in the folder for MC_TIDY_QUIET_MS, and nobody in this process
 * holds the folder. A copy in progress changes the file's size (and makes events) as it goes;
 * a stalled one that then looks settled is only moved by a rename within the folder's volume,
 * which a writer that has the file open goes on writing into (on Windows the rename fails
 * while it's open without sharing, and the file waits for the next sweep). Music is only
 * offered, and imported once the user says so. So the first sweep after the start sees
 * everything for the first time and leaves it; the next, MC_TIDY_QUIET_MS later, deals with
 * what stayed the same. */
#include "library/tidy_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "kithcore/delete.h"
#include "library/folder_gate.h"
#include "library/library_internal.h"
#include "sync/orphans.h"
#include "tagger/coverart.h"
#include "tagger/tagger_internal.h"
#include "util/dir_watch.h"
#include "util/log.h"
#include "util/pathkey.h"
#include "util/platform.h"

/* The first sweep, once the app's start has settled a little; and MC_TIDY_QUIET_MS. Variables
 * for tests (tidy_internal.h). */
uint32_t mc_tidy_start_delay_ms = 3000;
uint32_t mc_tidy_quiet_ms = MC_TIDY_QUIET_MS;
#define POLL_MS 1000        /* how often the service looks at the folder gate while waiting */

/* mc_path_key(MC_OTHER_FILES_DIR). */
#define OTHER_FILES_KEY "other files"

int mc_tidy_is_other_files(const char *name) {
  return name && !strcmp(name, OTHER_FILES_KEY);
}

/* --- Scans --- */

static void releases_free(mc_music_release *r, int n) {
  for (int i = 0; r && i < n; i++) {
    free(r[i].folder);
    free(r[i].artist);
    free(r[i].album);
  }
  free(r);
}

static void paths_free(char **p, int n) {
  for (int i = 0; p && i < n; i++) free(p[i]);
  free(p);
}

void mc_music_scan_free(mc_music_scan *s) {
  if (!s) return;
  releases_free(s->releases, s->release_count);
  paths_free(s->music, s->music_count);
  paths_free(s->others, s->other_count);
  free(s);
}

static char **paths_copy(char *const *p, int n) {
  char **out = n ? calloc((size_t)n, sizeof *out) : NULL;
  for (int i = 0; out && i < n; i++)
    if (!(out[i] = mc_strdup(p[i]))) {
      paths_free(out, i);
      return NULL;
    }
  return out;
}

static mc_music_scan *scan_copy(const mc_music_scan *s) {
  mc_music_scan *c = calloc(1, sizeof *c);
  if (!c) return NULL;
  c->music = paths_copy(s->music, s->music_count);
  c->music_count = c->music ? s->music_count : 0;
  c->others = paths_copy(s->others, s->other_count);
  c->other_count = c->others ? s->other_count : 0;
  c->releases = s->release_count ? calloc((size_t)s->release_count, sizeof *c->releases) : NULL;
  int ok = c->music_count == s->music_count && c->other_count == s->other_count &&
           (c->releases || !s->release_count);
  for (int i = 0; ok && i < s->release_count; i++) {
    const mc_music_release *r = &s->releases[i];
    mc_music_release *d = &c->releases[c->release_count++];
    d->folder = mc_strdup(r->folder);
    d->artist = r->artist ? mc_strdup(r->artist) : NULL;
    d->album = r->album ? mc_strdup(r->album) : NULL;
    d->file_count = r->file_count;
    ok = d->folder && (d->artist || !r->artist) && (d->album || !r->album);
  }
  if (!ok) {
    mc_music_scan_free(c);
    return NULL;
  }
  return c;
}

typedef struct list {
  char **items;
  int count, cap;
} list;

static int list_take(list *l, char *s) {
  if (!s) return 0;
  if (l->count == l->cap) {
    int cap = l->cap ? l->cap * 2 : 256;
    char **more = realloc(l->items, (size_t)cap * sizeof *more);
    if (!more) {
      free(s);
      return 0;
    }
    l->items = more;
    l->cap = cap;
  }
  l->items[l->count++] = s;
  return 1;
}

static int cmp_str(const void *a, const void *b) {
  return strcmp(*(char *const *)a, *(char *const *)b);
}

typedef struct folder_walk {
  size_t root_len;
  list files;
  mc_scan_progress_fn progress;
  void *user;
  int seen;
  mc_status st;
} folder_walk;

static int on_scan_entry(void *user, const mc_tree_entry *e) {
  folder_walk *w = user;
  if (e->system) return 1;
  const char *rel = e->path + w->root_len;
  while (*rel == '/' || *rel == '\\') rel++;
  if (!*rel) return 0;
  char *key = mc_path_key(rel);
  if (!key) {
    w->st = MC_ERR_NOMEM;
    return -1;
  }
  int skip = mc_orphans_passed_over(key, e->is_dir);
  free(key);
  if (e->is_dir) return skip;
  if (skip) return 0;
  if (!list_take(&w->files, mc_strdup(e->path))) {
    w->st = MC_ERR_NOMEM;
    return -1;
  }
  if (w->progress && ++w->seen % 100 == 0 && w->progress(w->user, w->seen)) {
    w->st = MC_ERR_CANCELLED;
    return -1;
  }
  return 0;
}

typedef struct progress_ctx {
  mc_scan_progress_fn fn;
  void *user;
  int base, n;
} progress_ctx;

static int classify_stopping(void *user) {
  progress_ctx *p = user;
  return p->fn && ++p->n % 25 == 0 && p->fn(p->user, p->base + p->n);
}

/* The folder of path, malloc'd. */
static char *parent_of(const char *path) {
  char *d = mc_strdup(path);
  if (!d) return NULL;
  char *a = strrchr(d, '/'), *b = strrchr(d, '\\');
  char *sep = a > b ? a : b;
  if (sep) *sep = '\0';
  else d[0] = '\0';
  return d;
}

mc_status mc_folder_scan(const char *dir, mc_scan_progress_fn progress, void *user, mc_music_scan **out) {
  if (!out) return MC_ERR_INVALID_ARG;
  *out = NULL;
  char *root = dir ? mc_full_path(dir) : NULL;
  if (!root) return dir ? MC_ERR_NOMEM : MC_ERR_INVALID_ARG;
  folder_walk w = {strlen(root), {0}, progress, user, 0, MC_OK};
  mc_status st = mc_tree_walk(root, on_scan_entry, &w);
  if (w.st != MC_OK) st = w.st;
  if (st == MC_OK && w.files.count > 1) qsort(w.files.items, (size_t)w.files.count, sizeof *w.files.items, cmp_str);
  int n = w.files.count;
  int *music = st == MC_OK ? calloc((size_t)n + 1, sizeof *music) : NULL;
  if (st == MC_OK && !music) st = MC_ERR_NOMEM;
  mc_music_scan *s = st == MC_OK ? calloc(1, sizeof *s) : NULL;
  if (st == MC_OK && !s) st = MC_ERR_NOMEM;
  progress_ctx pc = {progress, user, n, 0};
  if (st == MC_OK)
    st = mc_import_classify((const char *const *)w.files.items, n, classify_stopping, &pc, music, &s->releases,
                            &s->release_count);
  /* A cover in a folder with music in it or under it goes with the music: the import takes it
   * from there. */
  list dirs = {0};
  for (int i = 0; st == MC_OK && i < n; i++) {
    if (!music[i]) continue;
    char *d = parent_of(w.files.items[i]);
    while (st == MC_OK && d && strlen(d) > w.root_len) {
      char *up = parent_of(d);
      if (!list_take(&dirs, d)) st = MC_ERR_NOMEM;
      d = up;
    }
    free(d);
  }
  if (dirs.count > 1) qsort(dirs.items, (size_t)dirs.count, sizeof *dirs.items, cmp_str);
  int music_count = 0, other_count = 0;
  for (int i = 0; st == MC_OK && i < n; i++) {
    if (music[i]) {
      music_count++;
      continue;
    }
    const char *a = strrchr(w.files.items[i], '/'), *b = strrchr(w.files.items[i], '\\');
    const char *name = (a > b ? a : b) ? (a > b ? a : b) + 1 : w.files.items[i];
    char *d = mc_coverart_is_name(name) ? parent_of(w.files.items[i]) : NULL;
    if (d && dirs.count && bsearch(&d, dirs.items, (size_t)dirs.count, sizeof *dirs.items, cmp_str)) music[i] = 2;
    else other_count++;
    free(d);
  }
  paths_free(dirs.items, dirs.count);
  if (st == MC_OK) {
    s->music = music_count ? calloc((size_t)music_count, sizeof *s->music) : NULL;
    s->others = other_count ? calloc((size_t)other_count, sizeof *s->others) : NULL;
    if ((music_count && !s->music) || (other_count && !s->others)) st = MC_ERR_NOMEM;
  }
  for (int i = 0; st == MC_OK && i < n; i++) {
    if (music[i] == 1) s->music[s->music_count++] = w.files.items[i], w.files.items[i] = NULL;
    else if (!music[i]) s->others[s->other_count++] = w.files.items[i], w.files.items[i] = NULL;
  }
  paths_free(w.files.items, n);
  free(music);
  free(root);
  if (st != MC_OK) {
    mc_music_scan_free(s);
    return st;
  }
  *out = s;
  return MC_OK;
}

/* --- Moving to Other Files --- */

/* Removes the folders abs was in, from the deepest, while they're empty; never top. */
static void prune(size_t top, char *abs) {
  for (;;) {
    char *a = strrchr(abs, '/'), *b = strrchr(abs, '\\');
    char *sep = a > b ? a : b;
    if (!sep || (size_t)(sep - abs) <= top) return;
    *sep = '\0';
    if (mc_rmdir(abs) != MC_OK) return;
  }
}

mc_status mc_other_files_move(const char *library_dir, const char *const *paths, int count, int *moved) {
  if (moved) *moved = 0;
  if (!library_dir || (count && !paths)) return MC_ERR_INVALID_ARG;
  char *root = mc_full_path(library_dir);
  if (!root) return MC_ERR_NOMEM;
  size_t top = strlen(root);
  mc_status st = MC_OK;
  for (int i = 0; i < count; i++) {
    char *full = mc_full_path(paths[i]);
    char *rel = full && strlen(full) > top + 1 && !strncmp(full, root, top) &&
                        (full[top] == '/' || full[top] == '\\')
                    ? mc_strdup(full + top + 1)
                    : NULL;
    for (char *p = rel; p && *p; p++)
      if (*p == '\\') *p = '/';
    char *key = rel ? mc_path_key(rel) : NULL, *slash = key ? strchr(key, '/') : NULL;
    if (slash) *slash = '\0';
    char *to = NULL;
    if (!key || mc_tidy_is_other_files(key)) {
      st = MC_ERR_INVALID_ARG;
    } else if (!(to = mc_orphans_move_aside(root, full, rel))) {
      st = MC_ERR_IO;
    } else {
      if (moved) ++*moved;
      prune(top, full);
    }
    free(to);
    free(key);
    free(rel);
    free(full);
  }
  free(root);
  return st;
}

/* --- The service --- */

typedef struct snap {
  char *key;
  int64_t size, mtime;
} snap;

typedef struct snaps {
  snap *items;
  int count, cap;
} snaps;

static void snaps_clear(snaps *s) {
  for (int i = 0; i < s->count; i++) free(s->items[i].key);
  free(s->items);
  memset(s, 0, sizeof *s);
}

static int snap_cmp(const void *a, const void *b) {
  return strcmp(((const snap *)a)->key, ((const snap *)b)->key);
}

struct mc_tidy {
  struct mc_tidy *next; /* in g_running */
  char *dir, *config;
  mc_tidy_music_fn on_music;
  void *user;
  mc_thread thread;
  int started;
  mc_dir_watch *watch;
  char *config_rel; /* the config folder's key in the library, if it's inside; else NULL */

  mc_mutex lock;
  mc_cond wake; /* without a watcher */
  /* Guarded by lock. */
  int stop;
  int offering;            /* an offer is out, unanswered */
  int poke;                /* look again soon: an answer came */
  list offered;            /* keys of the music in the offer out */
  list declined;           /* keys of music the user said no to, sorted */
  mc_music_scan *from_sweep; /* music a sync session's or import's sweep found, to offer */

  /* The service's thread only. */
  snaps before, now;
};

/* Every service running, for mc_tidy_note_sweep(). The folder gate's kind of lock: a few
 * instructions under it. */
static char g_spin;
static mc_tidy *g_running;

static void reg_lock(void) {
  while (__atomic_test_and_set(&g_spin, __ATOMIC_ACQUIRE)) mc_sleep_ms(0);
}

static void reg_unlock(void) {
  __atomic_clear(&g_spin, __ATOMIC_RELEASE);
}

static void wake_up(mc_tidy *t) {
  if (t->watch) mc_dir_watch_wake(t->watch);
  mc_cond_broadcast(&t->wake);
}

void mc_tidy_note_sweep(const char *dir, const mc_music_scan *found) {
  if (!dir || !found || !found->music_count) return;
  mc_music_scan *copy = NULL;
  reg_lock();
  for (mc_tidy *t = g_running; t; t = t->next) {
    if (!mc_same_path(t->dir, dir)) continue;
    if (!copy) copy = scan_copy(found);
    if (!copy) break;
    mc_mutex_lock(&t->lock);
    mc_music_scan_free(t->from_sweep);
    t->from_sweep = copy;
    copy = NULL;
    wake_up(t);
    mc_mutex_unlock(&t->lock);
    break;
  }
  reg_unlock();
  mc_music_scan_free(copy);
}

static int is_stopping(void *user) {
  mc_tidy *t = user;
  mc_mutex_lock(&t->lock);
  int stop = t->stop;
  mc_mutex_unlock(&t->lock);
  return stop;
}

/* Whether a change at rel doesn't call for a sweep: the app's own files and folders. */
static int ignore_change(void *user, const char *rel) {
  mc_tidy *t = user;
  char *key = mc_path_key(rel);
  if (!key) return 0;
  int skip = 0;
  /* Any part of the path the sweep passes over by name, the database at the top above all
   * (played tracks write it all the time), and the config folder if it's in here. */
  char *part = key;
  for (char *slash; !skip; part = slash + 1) {
    slash = strchr(part, '/');
    if (slash) *slash = '\0';
    /* The last part may be a file or a folder: the watcher doesn't always say. */
    skip = mc_orphans_passed_over(key, 1) || (!slash && mc_orphans_passed_over(key, 0));
    if (slash) *slash = '/';
    if (!slash) break;
  }
  if (!skip && t->config_rel) {
    size_t n = strlen(t->config_rel);
    skip = !strncmp(key, t->config_rel, n) && (key[n] == '/' || !key[n]);
  }
  free(key);
  return skip;
}

/* The sweep's settled(): seen the same at the sweep before. */
static int settled(void *user, const char *key, int64_t size, int64_t mtime) {
  mc_tidy *t = user;
  if (t->now.count == t->now.cap) {
    int cap = t->now.cap ? t->now.cap * 2 : 256;
    snap *more = realloc(t->now.items, (size_t)cap * sizeof *more);
    if (!more) return 0;
    t->now.items = more;
    t->now.cap = cap;
  }
  char *copy = mc_strdup(key);
  if (!copy) return 0;
  t->now.items[t->now.count++] = (snap){copy, size, mtime};
  snap want = {(char *)key, 0, 0};
  const snap *was = t->before.count ? bsearch(&want, t->before.items, (size_t)t->before.count, sizeof want, snap_cmp) : NULL;
  return was && was->size == size && was->mtime == mtime;
}

static int has(const list *sorted, const char *s) {
  return sorted->count && bsearch(&s, sorted->items, (size_t)sorted->count, sizeof s, cmp_str) != NULL;
}

/* Offers found unless an offer is out, or the user declined all of it before. */
static void offer(mc_tidy *t, const mc_music_scan *found) {
  list keys = {0};
  int fresh = 0;
  for (int i = 0; i < found->music_count; i++) {
    char *key = mc_path_key(found->music[i]);
    if (!list_take(&keys, key)) break;
  }
  mc_mutex_lock(&t->lock);
  for (int i = 0; i < keys.count && !fresh; i++) fresh = !has(&t->declined, keys.items[i]);
  int go = fresh && !t->offering && !t->stop && keys.count == found->music_count;
  if (go) {
    t->offering = 1;
    paths_free(t->offered.items, t->offered.count);
    t->offered = keys;
    memset(&keys, 0, sizeof keys);
  }
  mc_mutex_unlock(&t->lock);
  paths_free(keys.items, keys.count);
  if (go) {
    mc_log("kithcore: tidy: offering %d music files in %d releases\n", found->music_count, found->release_count);
    t->on_music(t->user, found);
  }
}

/* One sweep. 1 if it should run again once things are quiet: it was kept from finishing, or
 * left files that hadn't settled. */
static int sweep(mc_tidy *t, mc_library *lib) {
  int archive = 0;
  if (!mc_orphans_may_sweep(t->config, &archive)) return 0;
  mc_delete_restore(lib, t->config, NULL, NULL);
  mc_orphans_args a = {lib, t->config, 0, 0, is_stopping, t, settled, 1};
  mc_orphans_result r;
  snaps_clear(&t->now);
  mc_status st = mc_orphans_sweep(&a, &r);
  if (st == MC_OK || st == MC_ERR_INVALID_ARG) {
    snaps_clear(&t->before);
    t->before = t->now;
    memset(&t->now, 0, sizeof t->now);
    if (t->before.count > 1) qsort(t->before.items, (size_t)t->before.count, sizeof *t->before.items, snap_cmp);
  }
  if (r.found) offer(t, r.found);
  mc_music_scan_free(r.found);
  return st == MC_ERR_LOCKED || st == MC_ERR_IN_USE || r.young > 0;
}

static void tidy_thread(void *arg) {
  mc_tidy *t = arg;
  mc_library *lib = NULL;
  if (mc_library_open_internal(t->dir, &lib) != MC_OK) {
    mc_log("kithcore: tidy: couldn't open the library in %s\n", t->dir);
    return;
  }
  uint64_t start = mc_mono_ms() + mc_tidy_start_delay_ms;
  uint64_t quiet_since = start > mc_tidy_quiet_ms ? start - mc_tidy_quiet_ms : 0, last_sweep = 0;
  int need = 1, streak = 0; /* sweeps in a row that left files unsettled: they come less often */
  for (;;) {
    uint64_t now = mc_mono_ms();
    uint64_t due = quiet_since + mc_tidy_quiet_ms, gap = (uint64_t)mc_tidy_quiet_ms << (streak < 5 ? streak : 5);
    if (last_sweep && last_sweep + gap > due) due = last_sweep + gap;
    uint32_t wait = POLL_MS;
    if (need && due > now && due - now < wait) wait = (uint32_t)(due - now);
    if (need && due <= now) wait = 0;
    int changed = 0;
    if (wait) {
      if (t->watch) {
        changed = mc_dir_watch_wait(t->watch, wait);
      } else {
        mc_mutex_lock(&t->lock);
        if (!t->stop && !t->poke && !t->from_sweep) mc_cond_wait_ms(&t->wake, &t->lock, wait);
        mc_mutex_unlock(&t->lock);
      }
    }
    mc_mutex_lock(&t->lock);
    int stop = t->stop, poke = t->poke;
    mc_music_scan *from_sweep = t->from_sweep;
    t->from_sweep = NULL;
    t->poke = 0;
    if (from_sweep) {
      /* A sync session's or import's sweep: what was declined may be asked about again. */
      paths_free(t->declined.items, t->declined.count);
      memset(&t->declined, 0, sizeof t->declined);
    }
    mc_mutex_unlock(&t->lock);
    if (stop) {
      mc_music_scan_free(from_sweep);
      break;
    }
    if (from_sweep) offer(t, from_sweep);
    mc_music_scan_free(from_sweep);
    now = mc_mono_ms();
    if (changed) {
      need = 1;
      quiet_since = now;
    }
    if (poke) need = 1, streak = 0;
    if (mc_folder_holds(t->dir)) {
      if (need) quiet_since = now; /* someone's at work: quiet only counts once they've gone */
      continue;
    }
    /* due was worked out before the wait; a change since moved quiet_since, so the next turn
     * works it out again. Sweeping now would catch a copy part-way and offer only what had
     * finished. */
    if (need && !changed && now >= due) {
      need = sweep(t, lib);
      last_sweep = mc_mono_ms();
      streak = need ? streak + 1 : 0;
      if (need) quiet_since = last_sweep;
    }
  }
  mc_library_close(lib);
}

mc_status mc_tidy_start(const char *library_dir, const char *config_dir, mc_tidy_music_fn on_music, void *user,
                        mc_tidy **out) {
  if (!out) return MC_ERR_INVALID_ARG;
  *out = NULL;
  if (!library_dir || !config_dir || !on_music) return MC_ERR_INVALID_ARG;
  mc_tidy *t = calloc(1, sizeof *t);
  if (!t) return MC_ERR_NOMEM;
  mc_mutex_init(&t->lock);
  mc_cond_init(&t->wake);
  t->dir = mc_strdup(library_dir);
  t->config = mc_strdup(config_dir);
  t->on_music = on_music;
  t->user = user;
  if (!t->dir || !t->config) {
    mc_tidy_stop(t);
    return MC_ERR_NOMEM;
  }
  /* The config folder inside the library folder, by its key there. */
  char *lib_full = mc_full_path(library_dir), *cfg_full = mc_full_path(config_dir);
  size_t n = lib_full ? strlen(lib_full) : 0;
  if (lib_full && cfg_full && strlen(cfg_full) > n + 1 && !strncmp(cfg_full, lib_full, n) &&
      (cfg_full[n] == '/' || cfg_full[n] == '\\'))
    t->config_rel = mc_path_key(cfg_full + n + 1);
  free(lib_full);
  free(cfg_full);
  t->watch = mc_dir_watch_start(library_dir, ignore_change, t);
  if (!t->watch) mc_log("kithcore: tidy: can't watch %s; it's only looked at when the app starts\n", library_dir);
  reg_lock();
  for (mc_tidy *o = g_running; o; o = o->next)
    if (mc_same_path(o->dir, library_dir)) {
      reg_unlock();
      mc_tidy_stop(t);
      return MC_ERR_INVALID_ARG;
    }
  t->next = g_running;
  g_running = t;
  reg_unlock();
  if (mc_thread_start(&t->thread, tidy_thread, t) != MC_OK) {
    mc_tidy_stop(t);
    return MC_ERR_NOMEM;
  }
  t->started = 1;
  *out = t;
  return MC_OK;
}

void mc_tidy_answered(mc_tidy *t, int imported) {
  if (!t) return;
  mc_mutex_lock(&t->lock);
  if (t->offering && !imported) {
    for (int i = 0; i < t->offered.count; i++) {
      list_take(&t->declined, t->offered.items[i]);
      t->offered.items[i] = NULL;
    }
    if (t->declined.count > 1)
      qsort(t->declined.items, (size_t)t->declined.count, sizeof *t->declined.items, cmp_str);
  }
  paths_free(t->offered.items, t->offered.count);
  memset(&t->offered, 0, sizeof t->offered);
  t->offering = 0;
  t->poke = 1; /* music that came while the question was up is asked about next */
  wake_up(t);
  mc_mutex_unlock(&t->lock);
}

void mc_tidy_stop(mc_tidy *t) {
  if (!t) return;
  reg_lock();
  for (mc_tidy **at = &g_running; *at; at = &(*at)->next)
    if (*at == t) {
      *at = t->next;
      break;
    }
  reg_unlock();
  mc_mutex_lock(&t->lock);
  t->stop = 1;
  wake_up(t);
  mc_mutex_unlock(&t->lock);
  if (t->started) mc_thread_join(&t->thread);
  mc_dir_watch_stop(t->watch);
  mc_music_scan_free(t->from_sweep);
  paths_free(t->offered.items, t->offered.count);
  paths_free(t->declined.items, t->declined.count);
  snaps_clear(&t->before);
  snaps_clear(&t->now);
  free(t->config_rel);
  free(t->dir);
  free(t->config);
  mc_cond_destroy(&t->wake);
  mc_mutex_destroy(&t->lock);
  free(t);
}
