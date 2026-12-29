#include "cover.h"

#include <glib/gstdio.h>
#include <math.h>

#include "kithcore/library.h"

/* Decoded covers kept for scrolling back: about three screens of a big window at 2x. */
enum { CACHE_BYTES = 96 * 1024 * 1024 };
/* Covers decoded at once after cover_full_speed(); before it, one. */
enum { DECODE_THREADS = 10 };

typedef struct entry {
  char *key; /* "<size>:<path>" */
  GdkTexture *texture; /* NULL if decoding failed */
  gint64 mtime;        /* of the file when decoded; a newer one is decoded again */
  size_t bytes;
  GList *link; /* in s.lru, most recently used first */
} entry;

typedef struct job {
  char *path;
  char *key;
  int size;
  gint64 mtime;
  cover_done done;
  gpointer user;
} job;

static struct {
  GHashTable *cache; /* key -> entry */
  GQueue lru;
  size_t bytes;
  GThreadPool *pool; /* runs decode_task() on GTasks, in the order they're asked for */
  gboolean full_speed;
  guint loading; /* decodes asked for and not back yet */
} s;

/* Covers found before, by folder. The album grid asks for every album's on every reload
 * (after each import item, sync burst or edit), and listing a folder costs far more than a
 * stat, so a cover found once is believed while its file is still there. A folder without
 * one is listed again each time: that's where a cover may yet arrive. */
static GHashTable *found_covers;

char *cover_path(const char *dir) {
  if (!dir) return NULL;
  if (!found_covers) found_covers = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, g_free);
  const char *known = g_hash_table_lookup(found_covers, dir);
  if (known && g_file_test(known, G_FILE_TEST_IS_REGULAR)) return g_strdup(known);
  char *path = mc_coverart_find(dir);
  char *copy = g_strdup(path);
  mc_free(path);
  if (copy) g_hash_table_insert(found_covers, g_strdup(dir), g_strdup(copy));
  else g_hash_table_remove(found_covers, dir);
  return copy;
}

gint64 cover_mtime(const char *path) {
  GStatBuf st;
  return path && g_stat(path, &st) == 0 ? (gint64)st.st_mtime : -1;
}

static void entry_free(gpointer data) {
  entry *e = data;
  g_clear_object(&e->texture);
  g_free(e->key);
  g_free(e);
}

static void ensure_cache(void) {
  if (!s.cache) s.cache = g_hash_table_new_full(g_str_hash, g_str_equal, NULL, entry_free);
}

static void remove_entry(entry *e) {
  g_queue_delete_link(&s.lru, e->link);
  s.bytes -= e->bytes;
  g_hash_table_remove(s.cache, e->key); /* frees e */
}

static void cache_put(char *key, GdkTexture *texture, gint64 mtime) {
  ensure_cache();
  entry *old = g_hash_table_lookup(s.cache, key);
  if (old) remove_entry(old);

  entry *e = g_new0(entry, 1);
  e->key = key;
  e->texture = texture ? g_object_ref(texture) : NULL;
  e->mtime = mtime;
  e->bytes = texture ? (size_t)gdk_texture_get_width(texture) * (size_t)gdk_texture_get_height(texture) * 4 : 0;
  g_queue_push_head(&s.lru, e);
  e->link = s.lru.head;
  s.bytes += e->bytes;
  g_hash_table_insert(s.cache, e->key, e);

  while (s.bytes > CACHE_BYTES && s.lru.tail && s.lru.tail->data != e) remove_entry(s.lru.tail->data);
}

static char *cache_key(const char *path, int size) {
  return g_strdup_printf("%d:%s", size, path);
}

gboolean cover_lookup(const char *dir, int size, GdkTexture **texture) {
  *texture = NULL;
  if (!s.cache) return FALSE;
  char *path = cover_path(dir);
  gboolean found = cover_lookup_file(path, size, texture);
  g_free(path);
  return found;
}

gboolean cover_lookup_file(const char *path, int size, GdkTexture **texture) {
  *texture = NULL;
  if (!s.cache || !path) return FALSE;
  char *key = cache_key(path, size);
  entry *e = g_hash_table_lookup(s.cache, key);
  gboolean found = e && e->mtime == cover_mtime(path);
  if (found) {
    g_queue_unlink(&s.lru, e->link);
    g_queue_push_head_link(&s.lru, e->link);
    *texture = e->texture ? g_object_ref(e->texture) : NULL;
  }
  g_free(key);
  return found;
}

/* --- Decoding (worker thread) --- */

/* w x h scaled so the short side is size. */
static void scaled_size(int w, int h, int size, int *sw, int *sh) {
  double scale = (double)size / (double)MIN(w, h);
  *sw = MAX(size, (int)floor(w * scale + 0.5));
  *sh = MAX(size, (int)floor(h * scale + 0.5));
}

/* The middle of scaled, size x size. Takes scaled. */
static GdkTexture *crop(GdkPixbuf *scaled, int size) {
  /* The loader may round differently; crop whatever came out. */
  int sw = gdk_pixbuf_get_width(scaled), sh = gdk_pixbuf_get_height(scaled);
  int side = MIN(MIN(sw, sh), size);
  GdkPixbuf *square = gdk_pixbuf_new(GDK_COLORSPACE_RGB, gdk_pixbuf_get_has_alpha(scaled), 8, side, side);
  GdkTexture *texture = NULL;
  if (square) {
    gdk_pixbuf_copy_area(scaled, (sw - side) / 2, (sh - side) / 2, side, side, square, 0, 0);
    GBytes *bytes = gdk_pixbuf_read_pixel_bytes(square);
    texture = gdk_memory_texture_new(side, side,
                                     gdk_pixbuf_get_has_alpha(square) ? GDK_MEMORY_R8G8B8A8 : GDK_MEMORY_R8G8B8,
                                     bytes, (gsize)gdk_pixbuf_get_rowstride(square));
    g_bytes_unref(bytes);
    g_object_unref(square);
  }
  g_object_unref(scaled);
  return texture;
}

/* gdk-pixbuf's JPEG loader does most of the downscaling while decoding, which is what makes
 * this fast. */
static GdkTexture *decode(const char *path, int size) {
  int w = 0, h = 0, sw, sh;
  if (!gdk_pixbuf_get_file_info(path, &w, &h) || w <= 0 || h <= 0 || size <= 0) return NULL;
  scaled_size(w, h, size, &sw, &sh);
  GdkPixbuf *scaled = gdk_pixbuf_new_from_file_at_scale(path, sw, sh, FALSE, NULL);
  return scaled ? crop(scaled, size) : NULL;
}

static void on_size_prepared(GdkPixbufLoader *loader, int w, int h, gpointer data) {
  int sw, sh;
  if (w <= 0 || h <= 0) return;
  scaled_size(w, h, GPOINTER_TO_INT(data), &sw, &sh);
  gdk_pixbuf_loader_set_size(loader, sw, sh);
}

GdkTexture *cover_decode_bytes(GBytes *image, int size) {
  if (!image || size <= 0) return NULL;
  GdkPixbufLoader *loader = gdk_pixbuf_loader_new();
  g_signal_connect(loader, "size-prepared", G_CALLBACK(on_size_prepared), GINT_TO_POINTER(size));
  gsize len = 0;
  const guchar *data = g_bytes_get_data(image, &len);
  gboolean ok = gdk_pixbuf_loader_write(loader, data, len, NULL);
  ok = gdk_pixbuf_loader_close(loader, NULL) && ok; /* closed either way */
  GdkPixbuf *scaled = ok ? gdk_pixbuf_loader_get_pixbuf(loader) : NULL;
  GdkTexture *texture = scaled ? crop(g_object_ref(scaled), size) : NULL;
  g_object_unref(loader);
  return texture;
}

static void job_free(gpointer data) {
  job *j = data;
  g_free(j->path);
  g_free(j->key);
  g_free(j);
}

/* Takes the pool's reference to the task. */
static void decode_task(gpointer data, gpointer user) {
  (void)user;
  GTask *task = data;
  job *j = g_task_get_task_data(task);
  if (g_cancellable_is_cancelled(g_task_get_cancellable(task))) {
    g_task_return_pointer(task, NULL, NULL); /* never started: nothing to cache */
  } else {
    GdkTexture *texture = decode(j->path, j->size);
    g_task_return_pointer(task, texture ? texture : (gpointer)g_object_new(G_TYPE_OBJECT, NULL), g_object_unref);
  }
  g_object_unref(task);
}

gboolean cover_loading(void) {
  return s.loading > 0;
}

void cover_full_speed(void) {
  s.full_speed = TRUE;
  if (s.pool) g_thread_pool_set_max_threads(s.pool, DECODE_THREADS, NULL);
}

/* On the UI thread. A plain GObject stands for "decoded, but failed". */
static void decode_done(GObject *source, GAsyncResult *result, gpointer user) {
  (void)source;
  (void)user;
  s.loading--;
  GTask *task = G_TASK(result);
  job *j = g_task_get_task_data(task);
  GObject *obj = g_task_propagate_pointer(task, NULL);
  if (!obj) return; /* skipped */
  GdkTexture *texture = GDK_IS_TEXTURE(obj) ? GDK_TEXTURE(obj) : NULL;
  cache_put(g_strdup(j->key), texture, j->mtime);
  GCancellable *cancellable = g_task_get_cancellable(task);
  if (j->done && !g_cancellable_is_cancelled(cancellable)) j->done(texture, j->user);
  g_object_unref(obj);
}

void cover_load(const char *dir, int size, GCancellable *cancellable, cover_done done, gpointer user) {
  char *path = cover_path(dir);
  cover_load_file(path, size, cancellable, done, user);
  g_free(path);
}

void cover_load_file(const char *path, int size, GCancellable *cancellable, cover_done done, gpointer user) {
  if (!path) {
    if (done) done(NULL, user);
    return;
  }
  job *j = g_new0(job, 1);
  j->path = g_strdup(path);
  j->key = cache_key(path, size);
  j->size = size;
  j->mtime = cover_mtime(path);
  j->done = done;
  j->user = user;
  GTask *task = g_task_new(NULL, cancellable, decode_done, NULL);
  g_task_set_check_cancellable(task, FALSE); /* a finished decode is cached even if unwanted */
  g_task_set_task_data(task, j, job_free);
  if (!s.pool) s.pool = g_thread_pool_new(decode_task, NULL, s.full_speed ? DECODE_THREADS : 1, FALSE, NULL);
  s.loading++;
  g_thread_pool_push(s.pool, task, NULL);
}

GdkTexture *cover_get(const char *dir, int size, GCancellable *cancellable, cover_done done,
                      gpointer user) {
  GdkTexture *texture = NULL;
  if (cover_lookup(dir, size, &texture)) return texture;
  cover_load(dir, size, cancellable, done, user);
  return NULL;
}

GdkTexture *cover_get_file(const char *path, int size, GCancellable *cancellable, cover_done done,
                           gpointer user) {
  GdkTexture *texture = NULL;
  if (cover_lookup_file(path, size, &texture)) return texture;
  cover_load_file(path, size, cancellable, done, user);
  return NULL;
}

void cover_cache_free(void) {
  g_clear_pointer(&found_covers, g_hash_table_destroy);
  if (!s.cache) return;
  g_queue_clear(&s.lru);
  g_hash_table_destroy(s.cache);
  s.cache = NULL;
  s.bytes = 0;
}

GtkWidget *cover_frame_new(int size, int icon_size, GtkWidget **picture) {
  GtkWidget *frame = gtk_overlay_new();
  gtk_widget_add_css_class(frame, "album-cover");
  gtk_widget_set_overflow(frame, GTK_OVERFLOW_HIDDEN);
  gtk_widget_set_size_request(frame, size, size);
  gtk_widget_set_halign(frame, GTK_ALIGN_CENTER);
  gtk_widget_set_valign(frame, GTK_ALIGN_CENTER);
  GtkWidget *note = gtk_image_new_from_icon_name("folder-music-symbolic");
  gtk_image_set_pixel_size(GTK_IMAGE(note), icon_size);
  gtk_widget_add_css_class(note, "dim-label");
  gtk_overlay_set_child(GTK_OVERLAY(frame), note);
  *picture = gtk_picture_new();
  gtk_picture_set_content_fit(GTK_PICTURE(*picture), GTK_CONTENT_FIT_COVER);
  gtk_picture_set_can_shrink(GTK_PICTURE(*picture), TRUE); /* overlays don't size the frame */
  gtk_overlay_add_overlay(GTK_OVERLAY(frame), *picture);
  return frame;
}
