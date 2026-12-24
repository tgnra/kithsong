/* See dir_watch.h. */
#if defined(__linux__) && !defined(__ANDROID__)
#define _GNU_SOURCE /* inotify_init1's flags, eventfd */
#endif
#include "util/dir_watch.h"

#include <stdlib.h>
#include <string.h>

#include "util/log.h"
#include "util/platform.h"

#if defined(__linux__) && !defined(__ANDROID__)

#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <unistd.h>

#define EVENTS (IN_CREATE | IN_DELETE | IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_FROM | IN_MOVED_TO | IN_ATTRIB)

typedef struct watched {
  int wd;
  char *rel; /* "" for the root */
} watched;

struct mc_dir_watch {
  int fd, wake;
  char *root;
  mc_dir_watch_ignore_fn ignore;
  void *user;
  watched *dirs;
  int count, cap;
  int full_said; /* the system's limit on watches was reached, and logged */
};

static char *join(const char *a, const char *b) {
  size_t n = strlen(a) + strlen(b) + 2;
  char *out = malloc(n);
  if (out) {
    if (*a) snprintf(out, n, "%s/%s", a, b);
    else snprintf(out, n, "%s", b);
  }
  return out;
}

static int ignored(mc_dir_watch *w, const char *rel) {
  return *rel && w->ignore && w->ignore(w->user, rel);
}

static void add_one(mc_dir_watch *w, const char *rel) {
  char *abs = *rel ? join(w->root, rel) : mc_strdup(w->root);
  int wd = abs ? inotify_add_watch(w->fd, abs, EVENTS | IN_ONLYDIR | IN_DONT_FOLLOW | IN_EXCL_UNLINK) : -1;
  free(abs);
  if (wd < 0) {
    if (errno == ENOSPC && !w->full_said) {
      w->full_said = 1;
      mc_log("kithcore: dir_watch: out of inotify watches; changes in some folders won't be seen\n");
    }
    return;
  }
  for (int i = 0; i < w->count; i++)
    if (w->dirs[i].wd == wd) { /* already: inotify gives the same one again, also after a rename */
      char *moved = strcmp(w->dirs[i].rel, rel) ? mc_strdup(rel) : NULL;
      if (moved) {
        free(w->dirs[i].rel);
        w->dirs[i].rel = moved;
      }
      return;
    }
  if (w->count == w->cap) {
    int cap = w->cap ? w->cap * 2 : 64;
    watched *more = realloc(w->dirs, (size_t)cap * sizeof *more);
    if (!more) return;
    w->dirs = more;
    w->cap = cap;
  }
  char *copy = mc_strdup(rel);
  if (!copy) return;
  w->dirs[w->count++] = (watched){wd, copy};
}

typedef struct adding {
  mc_dir_watch *w;
  size_t root_len;
} adding;

static int on_dir(void *user, const mc_tree_entry *e) {
  adding *a = user;
  if (!e->is_dir) return 0;
  const char *rel = e->path + a->root_len;
  while (*rel == '/') rel++;
  if (ignored(a->w, rel)) return 1;
  add_one(a->w, rel);
  return 0;
}

/* Watches rel and every folder under it. */
static void add_tree(mc_dir_watch *w, const char *rel) {
  if (ignored(w, rel)) return;
  add_one(w, rel);
  char *abs = *rel ? join(w->root, rel) : mc_strdup(w->root);
  if (!abs) return;
  adding a = {w, strlen(w->root)};
  mc_tree_walk(abs, on_dir, &a); /* a folder that's gone meanwhile is fine */
  free(abs);
}

static const char *rel_of(mc_dir_watch *w, int wd) {
  for (int i = 0; i < w->count; i++)
    if (w->dirs[i].wd == wd) return w->dirs[i].rel;
  return NULL;
}

static void forget(mc_dir_watch *w, int wd) {
  for (int i = 0; i < w->count; i++)
    if (w->dirs[i].wd == wd) {
      free(w->dirs[i].rel);
      w->dirs[i] = w->dirs[--w->count];
      return;
    }
}

mc_dir_watch *mc_dir_watch_start(const char *root, mc_dir_watch_ignore_fn ignore, void *user) {
  mc_dir_watch *w = calloc(1, sizeof *w);
  if (!w) return NULL;
  w->fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
  w->wake = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  w->root = mc_full_path(root);
  w->ignore = ignore;
  w->user = user;
  if (w->fd >= 0 && w->wake >= 0 && w->root) add_tree(w, "");
  if (w->fd < 0 || w->wake < 0 || !w->root || !w->count) {
    mc_dir_watch_stop(w);
    return NULL;
  }
  return w;
}

/* Reads what's waiting; 1 if any of it counts. */
static int drain(mc_dir_watch *w) {
  int changed = 0;
  char buf[16384] __attribute__((aligned(__alignof__(struct inotify_event))));
  for (;;) {
    ssize_t n = read(w->fd, buf, sizeof buf);
    if (n <= 0) break;
    for (char *p = buf; p < buf + n;) {
      const struct inotify_event *ev = (const struct inotify_event *)p;
      p += sizeof *ev + ev->len;
      if (ev->mask & IN_Q_OVERFLOW) {
        changed = 1;
        continue;
      }
      if (ev->mask & IN_IGNORED) {
        forget(w, ev->wd);
        continue;
      }
      const char *dir = rel_of(w, ev->wd);
      if (!dir) continue;
      char *rel = ev->len ? join(dir, ev->name) : mc_strdup(dir);
      if (!rel) {
        changed = 1;
        continue;
      }
      if (!ignored(w, rel)) {
        changed = 1;
        if ((ev->mask & IN_ISDIR) && (ev->mask & (IN_CREATE | IN_MOVED_TO))) add_tree(w, rel);
      }
      free(rel);
    }
  }
  return changed;
}

int mc_dir_watch_wait(mc_dir_watch *w, uint32_t ms) {
  struct pollfd p[2] = {{w->fd, POLLIN, 0}, {w->wake, POLLIN, 0}};
  int n = poll(p, 2, ms > INT_MAX ? INT_MAX : (int)ms);
  if (n <= 0) return 0;
  if (p[1].revents) {
    uint64_t v;
    if (read(w->wake, &v, sizeof v) < 0) v = 0;
  }
  return p[0].revents ? drain(w) : 0;
}

void mc_dir_watch_wake(mc_dir_watch *w) {
  uint64_t one = 1;
  if (w && write(w->wake, &one, sizeof one) < 0) return;
}

void mc_dir_watch_stop(mc_dir_watch *w) {
  if (!w) return;
  if (w->fd >= 0) close(w->fd);
  if (w->wake >= 0) close(w->wake);
  for (int i = 0; i < w->count; i++) free(w->dirs[i].rel);
  free(w->dirs);
  free(w->root);
  free(w);
}

#elif defined(_WIN32)

#include <windows.h>

#define BUF_BYTES 65536
#define FILTER                                                                                    \
  (FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME | FILE_NOTIFY_CHANGE_SIZE |         \
   FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_CREATION)

struct mc_dir_watch {
  HANDLE dir, wake;
  OVERLAPPED ov;
  DWORD *buf; /* DWORD-aligned, as the records must be */
  int reading;
  mc_dir_watch_ignore_fn ignore;
  void *user;
};

static int start_read(mc_dir_watch *w) {
  ResetEvent(w->ov.hEvent);
  w->reading = ReadDirectoryChangesW(w->dir, w->buf, BUF_BYTES, TRUE, FILTER, NULL, &w->ov, NULL) != 0;
  return w->reading;
}

mc_dir_watch *mc_dir_watch_start(const char *root, mc_dir_watch_ignore_fn ignore, void *user) {
  mc_dir_watch *w = calloc(1, sizeof *w);
  wchar_t *path = mc_win_path(root);
  if (!w || !path) {
    free(w);
    free(path);
    return NULL;
  }
  w->ignore = ignore;
  w->user = user;
  w->dir = CreateFileW(path, FILE_LIST_DIRECTORY, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                       OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, NULL);
  free(path);
  w->wake = CreateEventW(NULL, FALSE, FALSE, NULL);
  w->ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
  w->buf = malloc(BUF_BYTES);
  if (w->dir == INVALID_HANDLE_VALUE || !w->wake || !w->ov.hEvent || !w->buf || !start_read(w)) {
    mc_dir_watch_stop(w);
    return NULL;
  }
  return w;
}

static char *narrow_rel(const WCHAR *name, DWORD bytes) {
  int wn = (int)(bytes / sizeof(WCHAR));
  int n = WideCharToMultiByte(CP_UTF8, 0, name, wn, NULL, 0, NULL, NULL);
  char *s = n > 0 ? malloc((size_t)n + 1) : NULL;
  if (!s) return NULL;
  WideCharToMultiByte(CP_UTF8, 0, name, wn, s, n, NULL, NULL);
  s[n] = '\0';
  for (char *p = s; *p; p++)
    if (*p == '\\') *p = '/';
  return s;
}

/* What the finished read brought; 1 if any of it counts. */
static int take(mc_dir_watch *w) {
  DWORD bytes = 0;
  w->reading = 0;
  if (!GetOverlappedResult(w->dir, &w->ov, &bytes, FALSE) || bytes == 0) return 1; /* lost count */
  int changed = 0;
  const char *p = (const char *)w->buf;
  for (;;) {
    const FILE_NOTIFY_INFORMATION *fi = (const FILE_NOTIFY_INFORMATION *)p;
    char *rel = narrow_rel(fi->FileName, fi->FileNameLength);
    if (!rel || !w->ignore || !w->ignore(w->user, rel)) changed = 1;
    free(rel);
    if (!fi->NextEntryOffset) break;
    p += fi->NextEntryOffset;
  }
  return changed;
}

int mc_dir_watch_wait(mc_dir_watch *w, uint32_t ms) {
  if (!w->reading && !start_read(w)) {
    /* The folder has gone, say: there's nothing to wait on but the wake. */
    WaitForSingleObject(w->wake, ms);
    return 0;
  }
  HANDLE h[2] = {w->ov.hEvent, w->wake};
  DWORD got = WaitForMultipleObjects(2, h, FALSE, ms);
  if (got != WAIT_OBJECT_0) return 0;
  int changed = take(w);
  start_read(w);
  return changed;
}

void mc_dir_watch_wake(mc_dir_watch *w) {
  if (w) SetEvent(w->wake);
}

void mc_dir_watch_stop(mc_dir_watch *w) {
  if (!w) return;
  if (w->dir != INVALID_HANDLE_VALUE && w->dir) {
    if (w->reading) {
      CancelIoEx(w->dir, &w->ov);
      DWORD bytes;
      GetOverlappedResult(w->dir, &w->ov, &bytes, TRUE);
    }
    CloseHandle(w->dir);
  }
  if (w->wake) CloseHandle(w->wake);
  if (w->ov.hEvent) CloseHandle(w->ov.hEvent);
  free(w->buf);
  free(w);
}

#else

mc_dir_watch *mc_dir_watch_start(const char *root, mc_dir_watch_ignore_fn ignore, void *user) {
  (void)root, (void)ignore, (void)user;
  return NULL;
}

int mc_dir_watch_wait(mc_dir_watch *w, uint32_t ms) {
  (void)w, (void)ms;
  return 0;
}

void mc_dir_watch_wake(mc_dir_watch *w) {
  (void)w;
}

void mc_dir_watch_stop(mc_dir_watch *w) {
  (void)w;
}

#endif
