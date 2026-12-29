#ifndef _WIN32
#define _POSIX_C_SOURCE 200809L
#define _DEFAULT_SOURCE /* realpath */
#endif

#include "util/platform.h"

#include "util/hex.h"

#if defined(__ANDROID__) && !defined(__LP64__)
int64_t mc_max_file_bytes = MC_32BIT_MAX_FILE_BYTES;
#else
int64_t mc_max_file_bytes = 0;
#endif

int mc_file_too_big(int64_t size) {
  return mc_max_file_bytes > 0 && size >= mc_max_file_bytes;
}

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <bcrypt.h>
#include <shellapi.h>
#include <process.h>
#include <fcntl.h>
#include <io.h>
#else
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <stdio.h>
#include <unistd.h>
#endif

#ifdef _WIN32

uint64_t mc_wall_ms(void) {
  FILETIME ft;
  GetSystemTimePreciseAsFileTime(&ft);
  uint64_t t100ns = ((uint64_t)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
  return t100ns / 10000u - UINT64_C(11644473600000); /* 1601 -> 1970 */
}

uint64_t mc_mono_ms(void) {
  return GetTickCount64();
}

uint64_t mc_thread_cpu_ms(void) {
  FILETIME created, exited, kernel, user;
  if (!GetThreadTimes(GetCurrentThread(), &created, &exited, &kernel, &user)) return 0;
  uint64_t k = ((uint64_t)kernel.dwHighDateTime << 32) | kernel.dwLowDateTime;
  uint64_t u = ((uint64_t)user.dwHighDateTime << 32) | user.dwLowDateTime;
  return (k + u) / 10000u;
}

void mc_sleep_ms(uint32_t ms) {
  Sleep(ms);
}

int mc_cpu_count(void) {
  SYSTEM_INFO si;
  GetSystemInfo(&si);
  return si.dwNumberOfProcessors > 0 ? (int)si.dwNumberOfProcessors : 1;
}

mc_status mc_random_bytes(void *buf, size_t len) {
  if (len > ULONG_MAX) return MC_ERR_INVALID_ARG;
  NTSTATUS st = BCryptGenRandom(NULL, (PUCHAR)buf, (ULONG)len, BCRYPT_USE_SYSTEM_PREFERRED_RNG);
  return st == 0 ? MC_OK : MC_ERR_IO;
}

void mc_mutex_init(mc_mutex *mutex) {
  InitializeSRWLock((PSRWLOCK)&mutex->srw);
}

void mc_mutex_destroy(mc_mutex *mutex) {
  (void)mutex; /* SRW locks need no cleanup */
}

void mc_mutex_lock(mc_mutex *mutex) {
  AcquireSRWLockExclusive((PSRWLOCK)&mutex->srw);
}

void mc_mutex_unlock(mc_mutex *mutex) {
  ReleaseSRWLockExclusive((PSRWLOCK)&mutex->srw);
}

void mc_cond_init(mc_cond *cond) {
  InitializeConditionVariable((PCONDITION_VARIABLE)&cond->cv);
}

void mc_cond_destroy(mc_cond *cond) {
  (void)cond;
}

void mc_cond_wait(mc_cond *cond, mc_mutex *mutex) {
  SleepConditionVariableSRW((PCONDITION_VARIABLE)&cond->cv, (PSRWLOCK)&mutex->srw, INFINITE, 0);
}

void mc_cond_wait_ms(mc_cond *cond, mc_mutex *mutex, uint32_t ms) {
  SleepConditionVariableSRW((PCONDITION_VARIABLE)&cond->cv, (PSRWLOCK)&mutex->srw, ms, 0);
}

void mc_cond_broadcast(mc_cond *cond) {
  WakeAllConditionVariable((PCONDITION_VARIABLE)&cond->cv);
}

typedef struct thread_start {
  void (*fn)(void *);
  void *arg;
} thread_start;

static unsigned __stdcall thread_trampoline(void *p) {
  thread_start s = *(thread_start *)p;
  free(p);
  s.fn(s.arg);
  return 0;
}

mc_status mc_thread_start(mc_thread *thread, void (*fn)(void *), void *arg) {
  thread_start *s = malloc(sizeof *s);
  if (!s) return MC_ERR_NOMEM;
  s->fn = fn;
  s->arg = arg;
  uintptr_t h = _beginthreadex(NULL, 0, thread_trampoline, s, 0, NULL);
  if (!h) {
    free(s);
    return MC_ERR_NOMEM;
  }
  thread->handle = (void *)h;
  return MC_OK;
}

void mc_thread_join(mc_thread *thread) {
  WaitForSingleObject(thread->handle, INFINITE);
  CloseHandle(thread->handle);
}

void mc_thread_detach(mc_thread *thread) {
  CloseHandle(thread->handle);
}

void mc_thread_background(void) {
  /* Background mode lowers the thread's disk and memory priority along with its CPU's. */
  SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
}

void mc_thread_foreground(void) {
  SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
}

/* UTF-8 -> UTF-16, malloc'd. */
static wchar_t *widen(const char *s) {
  int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, NULL, 0);
  if (n <= 0) return NULL;
  wchar_t *w = malloc((size_t)n * sizeof *w);
  if (w) MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, s, -1, w, n);
  return w;
}

/* Paths this long or longer get the \\?\ prefix: MAX_PATH, less the 12 characters that
 * CreateDirectory keeps for an 8.3 file name inside. */
#define LONG_PATH_LEN (MAX_PATH - 12)

/* w (malloc'd, taken over) ready for the wide file calls: as it is if it's short, else made
 * absolute and given the \\?\ prefix, which lifts MAX_PATH even when the process isn't
 * long-path aware or Windows' long paths are off. The prefix skips Windows' own clean-up of
 * the path, so GetFullPathName does that first ("/" to "\", "." and ".." parts). */
static wchar_t *extend(wchar_t *w) {
  if (!w) return NULL;
  size_t len = wcslen(w);
  int drive = len >= 3 && w[1] == L':' && (w[2] == L'\\' || w[2] == L'/');
  int unc = len >= 2 && (w[0] == L'\\' || w[0] == L'/') && (w[1] == L'\\' || w[1] == L'/');
  if ((drive || unc) && len < LONG_PATH_LEN) return w;
  if (!wcsncmp(w, L"\\\\?\\", 4) || !wcsncmp(w, L"\\\\.\\", 4)) return w; /* already past MAX_PATH */
  DWORD n = GetFullPathNameW(w, 0, NULL, NULL);
  wchar_t *full = n ? malloc(n * sizeof *full) : NULL;
  if (!full || GetFullPathNameW(w, n, full, NULL) >= n || wcslen(full) < LONG_PATH_LEN) {
    free(full); /* short once absolute, or left for the call itself to fail on */
    return w;
  }
  len = wcslen(full);
  wchar_t *out = malloc((len + 9) * sizeof *out);
  if (out) {
    if (full[0] == L'\\' && full[1] == L'\\') swprintf(out, len + 9, L"\\\\?\\UNC\\%ls", full + 2);
    else swprintf(out, len + 9, L"\\\\?\\%ls", full);
  }
  free(full);
  free(w);
  return out;
}

wchar_t *mc_win_path(const char *path) {
  return path ? extend(widen(path)) : NULL;
}

int mc_long_path(const char *path) {
  wchar_t *w = path ? widen(path) : NULL;
  DWORD n = w ? GetFullPathNameW(w, 0, NULL, NULL) : 0;
  free(w);
  return n > MAX_PATH; /* n counts the NUL */
}

static char *narrow(const wchar_t *w) {
  int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, NULL, 0, NULL, NULL);
  if (n <= 0) return NULL;
  char *s = malloc((size_t)n);
  if (s) WideCharToMultiByte(CP_UTF8, 0, w, -1, s, n, NULL, NULL);
  return s;
}

char *mc_open_path(const char *path) {
  wchar_t *w = mc_win_path(path);
  char *s = w ? narrow(w) : NULL;
  free(w);
  return s;
}

/* Returns non-zero if fn asked to stop. */
static int walk_dir(const wchar_t *dir, mc_walk_fn fn, void *user) {
  size_t len = wcslen(dir);
  wchar_t *pattern = malloc((len + 3) * sizeof *pattern);
  if (!pattern) return 0;
  memcpy(pattern, dir, len * sizeof *pattern);
  wcscpy(pattern + len, L"\\*");
  /* Only the search gets the prefix: the paths handed to fn stay as the caller wrote them. */
  if (!(pattern = extend(pattern))) return 0;

  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileExW(pattern, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL,
                              FIND_FIRST_EX_LARGE_FETCH);
  free(pattern);
  if (h == INVALID_HANDLE_VALUE) return 0;

  int stop = 0;
  do {
    if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
    if (fd.dwFileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM)) continue;
    size_t name_len = wcslen(fd.cFileName);
    wchar_t *full = malloc((len + name_len + 2) * sizeof *full);
    if (!full) break;
    memcpy(full, dir, len * sizeof *full);
    full[len] = L'\\';
    memcpy(full + len + 1, fd.cFileName, (name_len + 1) * sizeof *full);

    /* Don't follow junctions or symlinks: they can loop. */
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) {
    } else if (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) {
      stop = walk_dir(full, fn, user);
    } else {
      char *utf8 = narrow(full);
      if (utf8) stop = fn(user, utf8);
      free(utf8);
    }
    free(full);
  } while (!stop && FindNextFileW(h, &fd));
  FindClose(h);
  return stop;
}

mc_status mc_walk(const char *path, mc_walk_fn fn, void *user) {
  wchar_t *w = widen(path);
  if (!w) return MC_ERR_INVALID_ARG;
  size_t len = wcslen(w);
  while (len > 3 && (w[len - 1] == L'\\' || w[len - 1] == L'/')) w[--len] = L'\0';

  mc_status st = MC_OK;
  wchar_t *ext = mc_win_path(path);
  DWORD attrs = ext ? GetFileAttributesW(ext) : INVALID_FILE_ATTRIBUTES;
  free(ext);
  if (attrs == INVALID_FILE_ATTRIBUTES) st = MC_ERR_NOT_FOUND;
  else if (attrs & FILE_ATTRIBUTE_DIRECTORY) walk_dir(w, fn, user);
  else fn(user, path);
  free(w);
  return st;
}

static int64_t filetime_ms(FILETIME t) {
  uint64_t t100ns = ((uint64_t)t.dwHighDateTime << 32) | t.dwLowDateTime;
  return (int64_t)(t100ns / 10000u - UINT64_C(11644473600000));
}

static mc_status tree_dir(const wchar_t *dir, mc_tree_fn fn, void *user) {
  size_t len = wcslen(dir);
  char *here = narrow(dir);
  if (!here) return MC_ERR_NOMEM;
  int fail = mc_tree_test_fail && strstr(here, mc_tree_test_fail);
  free(here);
  if (fail) return MC_ERR_IO;
  wchar_t *pattern = malloc((len + 3) * sizeof *pattern);
  if (!pattern) return MC_ERR_NOMEM;
  memcpy(pattern, dir, len * sizeof *pattern);
  wcscpy(pattern + len, L"\\*");
  if (!(pattern = extend(pattern))) return MC_ERR_NOMEM;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileExW(pattern, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL,
                              FIND_FIRST_EX_LARGE_FETCH);
  free(pattern);
  if (h == INVALID_HANDLE_VALUE) return MC_ERR_IO;

  mc_status st = MC_OK;
  do {
    if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
    /* Links, junctions, cloud placeholders: none of them is ever gone into or reported. */
    if (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) continue;
    size_t name_len = wcslen(fd.cFileName);
    wchar_t *full = malloc((len + name_len + 2) * sizeof *full);
    if (!full) {
      st = MC_ERR_NOMEM;
      break;
    }
    memcpy(full, dir, len * sizeof *full);
    full[len] = L'\\';
    memcpy(full + len + 1, fd.cFileName, (name_len + 1) * sizeof *full);
    char *utf8 = narrow(full);
    if (!utf8) {
      st = MC_ERR_NOMEM;
    } else {
      int64_t written = filetime_ms(fd.ftLastWriteTime), made = filetime_ms(fd.ftCreationTime);
      int is_dir = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
      mc_tree_entry e = {utf8, is_dir, (fd.dwFileAttributes & FILE_ATTRIBUTE_SYSTEM) != 0,
                         written > made ? written : made, written};
      int r = fn(user, &e);
      if (r < 0) st = MC_ERR_IN_USE;
      else if (is_dir && r == 0) st = tree_dir(full, fn, user);
    }
    free(utf8);
    free(full);
  } while (st == MC_OK && FindNextFileW(h, &fd));
  if (st == MC_OK && GetLastError() != ERROR_NO_MORE_FILES) st = MC_ERR_IO;
  FindClose(h);
  return st;
}

mc_status mc_tree_walk(const char *root, mc_tree_fn fn, void *user) {
  wchar_t *ext = mc_win_path(root);
  DWORD attrs = ext ? GetFileAttributesW(ext) : INVALID_FILE_ATTRIBUTES;
  free(ext);
  if (attrs == INVALID_FILE_ATTRIBUTES) return MC_ERR_NOT_FOUND;
  if (!(attrs & FILE_ATTRIBUTE_DIRECTORY)) return MC_ERR_IO;
  wchar_t *w = widen(root);
  if (!w) return MC_ERR_INVALID_ARG;
  mc_status st = tree_dir(w, fn, user);
  free(w);
  return st;
}

FILE *mc_fopen(const char *path, const char *mode) {
  wchar_t *wpath = mc_win_path(path), *wmode = widen(mode);
  FILE *f = wpath && wmode ? _wfopen(wpath, wmode) : NULL;
  free(wpath);
  free(wmode);
  return f;
}

int mc_file_flush(FILE *f) {
  return fflush(f) == 0 && _commit(_fileno(f)) == 0 ? 0 : -1;
}

FILE *mc_fopen_shared(const char *path) {
  wchar_t *w = mc_win_path(path);
  HANDLE h = w ? CreateFileW(w, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                             OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL)
               : INVALID_HANDLE_VALUE;
  free(w);
  if (h == INVALID_HANDLE_VALUE) return NULL;
  int fd = _open_osfhandle((intptr_t)h, _O_RDONLY | _O_BINARY);
  if (fd < 0) {
    CloseHandle(h);
    return NULL;
  }
  FILE *f = _fdopen(fd, "rb");
  if (!f) _close(fd); /* which closes the handle */
  return f;
}

mc_status mc_mkdirs(const char *path) {
  wchar_t *w = mc_win_path(path);
  if (!w) return MC_ERR_INVALID_ARG;
  /* Create each prefix in turn; failures on existing parents are expected. */
  for (wchar_t *p = w + 1; *p; p++) {
    if (*p != L'\\' && *p != L'/') continue;
    wchar_t c = *p;
    *p = L'\0';
    CreateDirectoryW(w, NULL);
    *p = c;
  }
  BOOL ok = CreateDirectoryW(w, NULL) || GetLastError() == ERROR_ALREADY_EXISTS;
  if (!ok) { /* a drive's root is there, but says access denied */
    DWORD attrs = GetFileAttributesW(w);
    ok = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY);
  }
  free(w);
  return ok ? MC_OK : MC_ERR_IO;
}

mc_status mc_list_dir(const char *dir, mc_list_fn fn, void *user) {
  wchar_t *w = widen(dir);
  if (!w) return MC_ERR_INVALID_ARG;
  size_t len = wcslen(w);
  wchar_t *pattern = malloc((len + 3) * sizeof *pattern);
  if (!pattern) {
    free(w);
    return MC_ERR_NOMEM;
  }
  memcpy(pattern, w, len * sizeof *pattern);
  wcscpy(pattern + len, L"\\*");
  free(w);
  if (!(pattern = extend(pattern))) return MC_ERR_NOMEM;

  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileExW(pattern, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
  free(pattern);
  if (h == INVALID_HANDLE_VALUE) return MC_ERR_NOT_FOUND;
  do {
    if (wcscmp(fd.cFileName, L".") == 0 || wcscmp(fd.cFileName, L"..") == 0) continue;
    char *name = narrow(fd.cFileName);
    if (name) fn(user, name, (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0);
    free(name);
  } while (FindNextFileW(h, &fd));
  FindClose(h);
  return MC_OK;
}

int mc_file_exists(const char *path) {
  wchar_t *w = mc_win_path(path);
  if (!w) return 0;
  DWORD attrs = GetFileAttributesW(w);
  free(w);
  return attrs != INVALID_FILE_ATTRIBUTES;
}

int mc_is_link(const char *path) {
  wchar_t *w = mc_win_path(path);
  if (!w) return 0;
  WIN32_FIND_DATAW fd;
  HANDLE h = FindFirstFileExW(w, FindExInfoBasic, &fd, FindExSearchNameMatch, NULL, 0);
  free(w);
  if (h == INVALID_HANDLE_VALUE) return 0;
  FindClose(h);
  /* Other reparse points (cloud placeholders, dedup) keep the file where it is. */
  DWORD tag = fd.dwReserved0;
  return (fd.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
         (tag == IO_REPARSE_TAG_SYMLINK || tag == IO_REPARSE_TAG_MOUNT_POINT);
}

typedef struct copy_watch {
  mc_copy_fn fn;
  void *user;
} copy_watch;

static DWORD CALLBACK copy_progress(LARGE_INTEGER total, LARGE_INTEGER done, LARGE_INTEGER stream_total,
                                    LARGE_INTEGER stream_done, DWORD stream, DWORD reason, HANDLE from,
                                    HANDLE to, LPVOID data) {
  (void)total;
  (void)stream_total;
  (void)stream_done;
  (void)stream;
  (void)reason;
  (void)from;
  (void)to;
  copy_watch *w = data;
  return w->fn(w->user, done.QuadPart) ? PROGRESS_CANCEL : PROGRESS_CONTINUE;
}

static mc_status copy_to(const char *src, const char *dst, int overwrite, mc_copy_fn fn, void *user) {
  wchar_t *ws = mc_win_path(src), *wd = mc_win_path(dst);
  copy_watch w = {fn, user};
  BOOL ok = ws && wd && CopyFileExW(ws, wd, fn ? copy_progress : NULL, &w, NULL,
                                    overwrite ? 0 : COPY_FILE_FAIL_IF_EXISTS);
  DWORD err = ok ? ERROR_SUCCESS : GetLastError();
  free(ws);
  free(wd);
  return ok ? MC_OK : err == ERROR_REQUEST_ABORTED ? MC_ERR_CANCELLED : MC_ERR_IO;
}

mc_status mc_rename(const char *src, const char *dst, int replace) {
  wchar_t *ws = mc_win_path(src), *wd = mc_win_path(dst);
  DWORD flags = MOVEFILE_COPY_ALLOWED | (replace ? MOVEFILE_REPLACE_EXISTING : 0);
  BOOL ok = ws && wd && MoveFileExW(ws, wd, flags);
  free(ws);
  free(wd);
  return ok ? MC_OK : MC_ERR_IO;
}

mc_status mc_remove(const char *path) {
  wchar_t *w = mc_win_path(path);
  BOOL ok = w && DeleteFileW(w);
  free(w);
  return ok ? MC_OK : MC_ERR_IO;
}

int mc_file_in_use(const char *path) {
  wchar_t *w = mc_win_path(path);
  if (!w) return 0;
  /* Asking for what a rename needs, while sharing everything: only a handle that doesn't let
   * others delete refuses. */
  HANDLE h = CreateFileW(w, DELETE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                         OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  DWORD err = h == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
  if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
  free(w);
  return err == ERROR_SHARING_VIOLATION || err == ERROR_LOCK_VIOLATION;
}

mc_status mc_clear_read_only(const char *path) {
  wchar_t *w = mc_win_path(path);
  if (!w) return MC_ERR_NOMEM;
  DWORD attr = GetFileAttributesW(w);
  BOOL ok = attr != INVALID_FILE_ATTRIBUTES &&
            (!(attr & FILE_ATTRIBUTE_READONLY) || SetFileAttributesW(w, attr & ~FILE_ATTRIBUTE_READONLY));
  free(w);
  return ok ? MC_OK : MC_ERR_IO;
}

static mc_status shell_recycle(const wchar_t *full) {
  /* SHFileOperation wants an absolute path ending in two NULs. */
  wchar_t from[MAX_PATH + 1];
  size_t n = wcslen(full);
  if (n >= MAX_PATH) return MC_ERR_IO;
  memcpy(from, full, n * sizeof *from);
  from[n] = from[n + 1] = L'\0';
  SHFILEOPSTRUCTW op = {0};
  op.wFunc = FO_DELETE;
  op.pFrom = from;
  op.fFlags = FOF_ALLOWUNDO | FOF_NOCONFIRMATION | FOF_SILENT | FOF_NOERRORUI;
  int rc = SHFileOperationW(&op);
  return rc == 0 && !op.fAnyOperationsAborted ? MC_OK : MC_ERR_IO;
}

mc_status (*mc_win_recycle)(const wchar_t *full) = shell_recycle;

/* Room to leave for a file's name, at the least, when looking for a folder to recycle it from. */
#define RECYCLE_MIN_NAME 64

/* The shell has no way past MAX_PATH: the prefix means nothing to it. So a file at a long path
 * moves up into a folder made for it, in the deepest parent that leaves room, and goes to the
 * Recycle Bin from there, under its own name (cut short if it must be). Restoring it puts it
 * in that folder, not where it was, which beats not having it in the Recycle Bin at all. */
static mc_status recycle_long(const wchar_t *full) {
  const wchar_t *last = wcsrchr(full, L'\\');
  if (!last) return MC_ERR_IO;
  const wchar_t *name = last + 1;
  wchar_t *dir = _wcsdup(full), hold[MAX_PATH], moved[MAX_PATH];
  if (!dir) return MC_ERR_NOMEM;
  mc_status st = MC_ERR_IO;
  for (wchar_t *sep; (sep = wcsrchr(dir, L'\\')) != NULL;) {
    *sep = L'\0';
    size_t len = wcslen(dir);
    if (len + 32 + RECYCLE_MIN_NAME >= MAX_PATH) continue;
    swprintf(hold, MAX_PATH, L"%ls\\kithsong-trash-%lx", dir, (unsigned long)GetTickCount());
    if (!CreateDirectoryW(hold, NULL)) continue;

    size_t room = MAX_PATH - 2 - wcslen(hold), n = wcslen(name);
    const wchar_t *dot = wcsrchr(name, L'.');
    size_t tail = dot && n - (size_t)(dot - name) < RECYCLE_MIN_NAME / 2 ? n - (size_t)(dot - name) : 0;
    swprintf(moved, MAX_PATH, L"%ls\\%.*ls%ls", hold, (int)(n <= room ? n - tail : room - tail), name, name + n - tail);
    wchar_t *from = extend(_wcsdup(full));
    if (from && MoveFileW(from, moved)) {
      st = mc_win_recycle(moved);
      if (st != MC_OK) MoveFileW(moved, from);
    }
    free(from);
    RemoveDirectoryW(hold);
    break;
  }
  free(dir);
  return st;
}

void mc_set_trash_handler(mc_trash_fn fn, void *user) {
  (void)fn;
  (void)user;
}

mc_status mc_trash(const char *path) {
  wchar_t *w = widen(path);
  if (!w) return MC_ERR_NOMEM;
  DWORD n = GetFullPathNameW(w, 0, NULL, NULL);
  wchar_t *full = n ? malloc(n * sizeof *full) : NULL;
  mc_status st = n ? MC_ERR_NOMEM : MC_ERR_IO;
  if (full) {
    DWORD got = GetFullPathNameW(w, n, full, NULL);
    st = got == 0 || got >= n ? MC_ERR_IO : got < MAX_PATH ? mc_win_recycle(full) : recycle_long(full);
  }
  free(full);
  free(w);
  return st;
}

mc_status mc_rmdir(const char *path) {
  wchar_t *w = mc_win_path(path);
  BOOL ok = w && RemoveDirectoryW(w);
  free(w);
  return ok ? MC_OK : MC_ERR_IO;
}

int mc_same_path(const char *a, const char *b) {
  wchar_t *wa = widen(a), *wb = widen(b);
  int same = wa && wb && CompareStringOrdinal(wa, -1, wb, -1, TRUE) == CSTR_EQUAL;
  free(wa);
  free(wb);
  return same;
}

mc_status mc_rename_in_place(const char *src, const char *dst) {
  wchar_t *ws = mc_win_path(src), *wd = mc_win_path(dst);
  BOOL ok = ws && wd && MoveFileExW(ws, wd, 0); /* no MOVEFILE_COPY_ALLOWED */
  free(ws);
  free(wd);
  return ok ? MC_OK : MC_ERR_IO;
}

/* A volume path without the \\?\ prefix that a long path's keeps: "\\?\C:\" as "C:\". */
static const wchar_t *unprefixed(const wchar_t *v) {
  return wcsncmp(v, L"\\\\?\\", 4) || wcsncmp(v + 5, L":\\", 2) ? v : v + 4;
}

int mc_same_volume(const char *a, const char *b) {
  wchar_t *wa = mc_win_path(a), *wb = mc_win_path(b), va[MAX_PATH], vb[MAX_PATH];
  int same = wa && wb && GetVolumePathNameW(wa, va, MAX_PATH) && GetVolumePathNameW(wb, vb, MAX_PATH) &&
             CompareStringOrdinal(unprefixed(va), -1, unprefixed(vb), -1, TRUE) == CSTR_EQUAL;
  free(wa);
  free(wb);
  return same;
}

char *mc_full_path(const char *path) {
  wchar_t *w = widen(path);
  if (!w) return NULL;
  DWORD n = GetFullPathNameW(w, 0, NULL, NULL);
  wchar_t *full = n ? malloc(n * sizeof *full) : NULL;
  char *out = NULL;
  if (full && GetFullPathNameW(w, n, full, NULL) < n) {
    size_t len = wcslen(full);
    while (len > 3 && full[len - 1] == L'\\') full[--len] = L'\0'; /* but keep "C:\" */
    out = narrow(full);
  }
  free(full);
  free(w);
  return out;
}

char *mc_real_path(const char *path) {
  wchar_t *w = path && *path ? mc_win_path(path) : NULL;
  if (!w) return NULL;
  HANDLE h = CreateFileW(w, 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                         FILE_FLAG_BACKUP_SEMANTICS /* for a folder */, NULL);
  free(w);
  if (h == INVALID_HANDLE_VALUE) return NULL;
  const DWORD flags = FILE_NAME_NORMALIZED | VOLUME_NAME_DOS;
  DWORD n = GetFinalPathNameByHandleW(h, NULL, 0, flags);
  wchar_t *full = n ? malloc(n * sizeof *full) : NULL;
  char *out = NULL;
  if (full && GetFinalPathNameByHandleW(h, full, n, flags) < n) {
    const wchar_t *p = full; /* it comes with \\?\ or \\?\UNC\ in front */
    if (!wcsncmp(full, L"\\\\?\\UNC\\", 8)) {
      full[6] = L'\\';
      p = full + 6;
    } else if (!wcsncmp(full, L"\\\\?\\", 4)) {
      p = full + 4;
    }
    out = narrow(p);
  }
  free(full);
  CloseHandle(h);
  return out;
}

char *mc_exe_path(void) {
  for (DWORD cap = 1024; cap <= 65536; cap *= 2) {
    wchar_t *w = malloc(cap * sizeof *w);
    if (!w) return NULL;
    DWORD n = GetModuleFileNameW(NULL, w, cap);
    char *out = n && n < cap ? narrow(w) : NULL;
    free(w);
    if (out || !n) return out;
  }
  return NULL;
}

mc_status mc_volume_flush(const char *dir) {
  (void)dir;
  return MC_OK;
}

mc_status mc_file_info(const char *path, int64_t *size, int64_t *mtime_ms) {
  wchar_t *w = mc_win_path(path);
  if (!w) return MC_ERR_INVALID_ARG;
  WIN32_FILE_ATTRIBUTE_DATA fad;
  BOOL ok = GetFileAttributesExW(w, GetFileExInfoStandard, &fad);
  free(w);
  if (!ok) return MC_ERR_NOT_FOUND;
  *size = (int64_t)(((uint64_t)fad.nFileSizeHigh << 32) | fad.nFileSizeLow);
  uint64_t t100ns = ((uint64_t)fad.ftLastWriteTime.dwHighDateTime << 32) |
                    fad.ftLastWriteTime.dwLowDateTime;
  *mtime_ms = (int64_t)(t100ns / 10000u - UINT64_C(11644473600000));
  return MC_OK;
}

mc_status mc_touch(const char *path) {
  wchar_t *w = mc_win_path(path);
  if (!w) return MC_ERR_INVALID_ARG;
  HANDLE h = CreateFileW(w, FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                         NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  free(w);
  if (h == INVALID_HANDLE_VALUE) return MC_ERR_NOT_FOUND;
  FILETIME now;
  GetSystemTimeAsFileTime(&now);
  BOOL ok = SetFileTime(h, NULL, NULL, &now);
  CloseHandle(h);
  return ok ? MC_OK : MC_ERR_IO;
}

mc_status mc_free_space(const char *path, int64_t *out) {
  if (!path || !out) return MC_ERR_INVALID_ARG;
  wchar_t *w = mc_win_path(path);
  if (!w) return MC_ERR_INVALID_ARG;
  ULARGE_INTEGER avail;
  BOOL ok = GetDiskFreeSpaceExW(w, &avail, NULL, NULL);
  free(w);
  if (!ok) return MC_ERR_IO;
  *out = (int64_t)avail.QuadPart;
  return MC_OK;
}

char *mc_temp_dir(void) {
  wchar_t w[MAX_PATH + 2];
  DWORD n = GetTempPathW(MAX_PATH + 1, w);
  if (n == 0 || n > MAX_PATH + 1) return NULL;
  while (n > 3 && (w[n - 1] == L'\\' || w[n - 1] == L'/')) w[--n] = L'\0';
  return narrow(w);
}

mc_status mc_hostname(char *out, size_t cap) {
  if (!out || !cap) return MC_ERR_INVALID_ARG;
  out[0] = '\0';
  wchar_t name[256];
  DWORD n = sizeof name / sizeof name[0];
  if (!GetComputerNameExW(ComputerNameDnsHostname, name, &n)) return MC_ERR_IO;
  char *s = narrow(name);
  if (!s) return MC_ERR_NOMEM;
  size_t len = strlen(s);
  if (len >= cap) len = cap - 1;
  memcpy(out, s, len);
  out[len] = '\0';
  free(s);
  return MC_OK;
}

#else

static uint64_t timespec_ms(clockid_t clock) {
  struct timespec ts;
  clock_gettime(clock, &ts);
  return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

uint64_t mc_wall_ms(void) {
  return timespec_ms(CLOCK_REALTIME);
}

uint64_t mc_mono_ms(void) {
  return timespec_ms(CLOCK_MONOTONIC);
}

uint64_t mc_thread_cpu_ms(void) {
  return timespec_ms(CLOCK_THREAD_CPUTIME_ID);
}

void mc_sleep_ms(uint32_t ms) {
  struct timespec ts = {(time_t)(ms / 1000u), (long)(ms % 1000u) * 1000000L};
  while (nanosleep(&ts, &ts) == -1 && errno == EINTR) {
  }
}

int mc_cpu_count(void) {
  long n = sysconf(_SC_NPROCESSORS_ONLN);
  return n > 0 ? (int)n : 1;
}

mc_status mc_random_bytes(void *buf, size_t len) {
  int fd = open("/dev/urandom", O_RDONLY | O_CLOEXEC);
  if (fd < 0) return MC_ERR_IO;
  unsigned char *p = buf;
  while (len > 0) {
    ssize_t n = read(fd, p, len);
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) {
      close(fd);
      return MC_ERR_IO;
    }
    p += n;
    len -= (size_t)n;
  }
  close(fd);
  return MC_OK;
}

void mc_mutex_init(mc_mutex *mutex) {
  pthread_mutex_init(&mutex->m, NULL);
}

void mc_mutex_destroy(mc_mutex *mutex) {
  pthread_mutex_destroy(&mutex->m);
}

void mc_mutex_lock(mc_mutex *mutex) {
  pthread_mutex_lock(&mutex->m);
}

void mc_mutex_unlock(mc_mutex *mutex) {
  pthread_mutex_unlock(&mutex->m);
}

/* The clock timed waits go by: one that setting the time doesn't move, where conditions can use
 * it. With the wall clock, one set back an hour would make a wait of 40 ms an hour long. */
#ifdef __linux__
#define COND_CLOCK CLOCK_MONOTONIC
#else
#define COND_CLOCK CLOCK_REALTIME
#endif

void mc_cond_init(mc_cond *cond) {
#ifdef __linux__
  pthread_condattr_t attr;
  pthread_condattr_init(&attr);
  pthread_condattr_setclock(&attr, COND_CLOCK);
  pthread_cond_init(&cond->c, &attr);
  pthread_condattr_destroy(&attr);
#else
  pthread_cond_init(&cond->c, NULL);
#endif
}

void mc_cond_destroy(mc_cond *cond) {
  pthread_cond_destroy(&cond->c);
}

void mc_cond_wait(mc_cond *cond, mc_mutex *mutex) {
  pthread_cond_wait(&cond->c, &mutex->m);
}

void mc_cond_wait_ms(mc_cond *cond, mc_mutex *mutex, uint32_t ms) {
  struct timespec ts;
  clock_gettime(COND_CLOCK, &ts);
  ts.tv_sec += ms / 1000;
  ts.tv_nsec += (long)(ms % 1000) * 1000000L;
  if (ts.tv_nsec >= 1000000000L) {
    ts.tv_sec++;
    ts.tv_nsec -= 1000000000L;
  }
  pthread_cond_timedwait(&cond->c, &mutex->m, &ts);
}

void mc_cond_broadcast(mc_cond *cond) {
  pthread_cond_broadcast(&cond->c);
}

typedef struct thread_start {
  void (*fn)(void *);
  void *arg;
} thread_start;

static void *thread_trampoline(void *p) {
  thread_start s = *(thread_start *)p;
  free(p);
  s.fn(s.arg);
  return NULL;
}

mc_status mc_thread_start(mc_thread *thread, void (*fn)(void *), void *arg) {
  thread_start *s = malloc(sizeof *s);
  if (!s) return MC_ERR_NOMEM;
  s->fn = fn;
  s->arg = arg;
  if (pthread_create(&thread->t, NULL, thread_trampoline, s) != 0) {
    free(s);
    return MC_ERR_NOMEM;
  }
  return MC_OK;
}

void mc_thread_join(mc_thread *thread) {
  pthread_join(thread->t, NULL);
}

void mc_thread_detach(mc_thread *thread) {
  pthread_detach(thread->t);
}

void mc_thread_background(void) {
#ifdef __linux__
  /* On Linux a nice value is the calling thread's, not the process's as POSIX has it, and the
   * I/O scheduler follows it. */
  setpriority(PRIO_PROCESS, 0, 19);
#endif
}

void mc_thread_foreground(void) {
#ifdef __linux__
  setpriority(PRIO_PROCESS, 0, 0);
#endif
}

static int walk_dir(const char *dir, mc_walk_fn fn, void *user) {
  DIR *d = opendir(dir);
  if (!d) return 0;
  size_t len = strlen(dir);
  int stop = 0;
  struct dirent *e;
  while (!stop && (e = readdir(d))) {
    if (e->d_name[0] == '.') continue; /* ".", ".." and hidden files */
    size_t name_len = strlen(e->d_name);
    char *full = malloc(len + name_len + 2);
    if (!full) break;
    memcpy(full, dir, len);
    full[len] = '/';
    memcpy(full + len + 1, e->d_name, name_len + 1);

    struct stat st; /* lstat: don't follow symlinks, they can loop */
    if (lstat(full, &st) == 0) {
      if (S_ISDIR(st.st_mode)) stop = walk_dir(full, fn, user);
      else if (S_ISREG(st.st_mode)) stop = fn(user, full);
    }
    free(full);
  }
  closedir(d);
  return stop;
}

mc_status mc_walk(const char *path, mc_walk_fn fn, void *user) {
  struct stat st;
  if (stat(path, &st) != 0) return MC_ERR_NOT_FOUND;
  if (!S_ISDIR(st.st_mode)) {
    fn(user, path);
    return MC_OK;
  }
  char *dir = mc_strdup(path);
  if (!dir) return MC_ERR_NOMEM;
  size_t len = strlen(dir);
  while (len > 1 && dir[len - 1] == '/') dir[--len] = '\0';
  walk_dir(dir, fn, user);
  free(dir);
  return MC_OK;
}

static mc_status tree_dir(const char *dir, mc_tree_fn fn, void *user) {
  if (mc_tree_test_fail && strstr(dir, mc_tree_test_fail)) return MC_ERR_IO;
  DIR *d = opendir(dir);
  if (!d) return MC_ERR_IO;
  size_t len = strlen(dir);
  mc_status st = MC_OK;
  for (;;) {
    errno = 0;
    struct dirent *e = readdir(d);
    if (!e) {
      if (errno) st = MC_ERR_IO;
      break;
    }
    if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
    size_t name_len = strlen(e->d_name);
    char *full = malloc(len + name_len + 2);
    if (!full) {
      st = MC_ERR_NOMEM;
      break;
    }
    memcpy(full, dir, len);
    full[len] = '/';
    memcpy(full + len + 1, e->d_name, name_len + 1);
    struct stat sb;
    if (lstat(full, &sb) != 0) {
      st = MC_ERR_IO;
    } else if (S_ISDIR(sb.st_mode) || S_ISREG(sb.st_mode)) { /* links and the rest: never */
      /* To the millisecond, as mc_file_info() gives it: the sweep checks one against the other. */
      int64_t written = (int64_t)sb.st_mtim.tv_sec * 1000 + sb.st_mtim.tv_nsec / 1000000,
              changed = (int64_t)sb.st_ctim.tv_sec * 1000 + sb.st_ctim.tv_nsec / 1000000;
      int is_dir = S_ISDIR(sb.st_mode);
      mc_tree_entry entry = {full, is_dir, 0, written > changed ? written : changed, written};
      int r = fn(user, &entry);
      if (r < 0) st = MC_ERR_IN_USE;
      else if (is_dir && r == 0) st = tree_dir(full, fn, user);
    }
    free(full);
    if (st != MC_OK) break;
  }
  closedir(d);
  return st;
}

mc_status mc_tree_walk(const char *root, mc_tree_fn fn, void *user) {
  struct stat sb;
  if (stat(root, &sb) != 0) return MC_ERR_NOT_FOUND;
  return S_ISDIR(sb.st_mode) ? tree_dir(root, fn, user) : MC_ERR_IO;
}

int mc_long_path(const char *path) {
  (void)path;
  return 0;
}

char *mc_open_path(const char *path) {
  return mc_strdup(path);
}

FILE *mc_fopen(const char *path, const char *mode) {
  return fopen(path, mode);
}

int mc_file_flush(FILE *f) {
  return fflush(f) == 0 && fsync(fileno(f)) == 0 ? 0 : -1;
}

#if defined(__linux__) && !defined(__ANDROID__)
extern int syncfs(int fd); /* unistd.h has it only with _GNU_SOURCE */
#endif

mc_status mc_volume_flush(const char *dir) {
#ifdef __linux__
#ifdef __ANDROID__
  (void)dir;
  sync(); /* syncfs() only came with Android 9 */
#else
  int fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) return MC_ERR_IO;
  int failed = syncfs(fd) != 0 && errno != ENOSYS;
  close(fd);
  if (failed) return MC_ERR_IO;
#endif
#else
  (void)dir;
  sync();
#endif
  return MC_OK;
}

FILE *mc_fopen_shared(const char *path) {
  return fopen(path, "rb");
}

mc_status mc_mkdirs(const char *path) {
  char *p = mc_strdup(path);
  if (!p) return MC_ERR_NOMEM;
  for (char *s = p + 1; *s; s++) {
    if (*s != '/') continue;
    *s = '\0';
    mkdir(p, 0755);
    *s = '/';
  }
  int ok = mkdir(p, 0755) == 0 || errno == EEXIST;
  free(p);
  return ok ? MC_OK : MC_ERR_IO;
}

mc_status mc_file_info(const char *path, int64_t *size, int64_t *mtime_ms) {
  struct stat st;
  if (stat(path, &st) != 0) return MC_ERR_NOT_FOUND;
  *size = (int64_t)st.st_size;
  *mtime_ms = (int64_t)st.st_mtim.tv_sec * 1000 + st.st_mtim.tv_nsec / 1000000;
  return MC_OK;
}

mc_status mc_touch(const char *path) {
  if (utimensat(AT_FDCWD, path, NULL, 0) == 0) return MC_OK;
  return errno == ENOENT ? MC_ERR_NOT_FOUND : MC_ERR_IO;
}

mc_status mc_list_dir(const char *dir, mc_list_fn fn, void *user) {
  DIR *d = opendir(dir);
  if (!d) return MC_ERR_NOT_FOUND;
  size_t len = strlen(dir);
  struct dirent *e;
  while ((e = readdir(d))) {
    if (strcmp(e->d_name, ".") == 0 || strcmp(e->d_name, "..") == 0) continue;
    size_t name_len = strlen(e->d_name);
    char *full = malloc(len + name_len + 2);
    if (!full) break;
    snprintf(full, len + name_len + 2, "%s/%s", dir, e->d_name);
    struct stat st;
    int is_dir = lstat(full, &st) == 0 && S_ISDIR(st.st_mode);
    free(full);
    fn(user, e->d_name, is_dir);
  }
  closedir(d);
  return MC_OK;
}

int mc_file_exists(const char *path) {
  struct stat st;
  return lstat(path, &st) == 0;
}

int mc_is_link(const char *path) {
  struct stat st;
  return lstat(path, &st) == 0 && S_ISLNK(st.st_mode);
}

static mc_status copy_to(const char *src, const char *dst, int overwrite, mc_copy_fn fn, void *user) {
  int in = open(src, O_RDONLY | O_CLOEXEC);
  if (in < 0) return MC_ERR_IO;
  int out = open(dst, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | (overwrite ? 0 : O_EXCL), 0644);
  if (out < 0) {
    close(in);
    return MC_ERR_IO;
  }
  char buf[1 << 16];
  mc_status st = MC_OK;
  int64_t done = 0;
  for (;;) {
    ssize_t n = read(in, buf, sizeof buf);
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) st = MC_ERR_IO;
    if (n <= 0) break;
    for (ssize_t off = 0; off < n;) {
      ssize_t w = write(out, buf + off, (size_t)(n - off));
      if (w < 0 && errno == EINTR) continue;
      if (w < 0) {
        st = MC_ERR_IO;
        break;
      }
      off += w;
    }
    if (st != MC_OK) break;
    done += n;
    if (fn && fn(user, done)) {
      st = MC_ERR_CANCELLED;
      break;
    }
  }
  close(in);
  if (close(out) != 0 && st == MC_OK) st = MC_ERR_IO;
  if (st != MC_OK) unlink(dst);
  return st;
}

mc_status mc_rename(const char *src, const char *dst, int replace) {
  if (!replace && mc_file_exists(dst)) return MC_ERR_IO;
  if (rename(src, dst) == 0) return MC_OK;
  if (errno != EXDEV) return MC_ERR_IO;
  /* Different file systems: copy, then remove the original. */
  mc_status st = mc_copy_file(src, dst, replace);
  if (st == MC_OK && unlink(src) != 0) st = MC_ERR_IO;
  return st;
}

mc_status mc_remove(const char *path) {
  return unlink(path) == 0 ? MC_OK : MC_ERR_IO;
}

int mc_file_in_use(const char *path) {
  (void)path;
  return 0;
}

mc_status mc_clear_read_only(const char *path) {
  (void)path;
  return MC_OK;
}

/* Moves abs (an absolute path) into the trash directory trash, per the freedesktop.org
 * Trash specification: info/<name>.trashinfo is created first (exclusively, which claims
 * the name), then the file is renamed into files/<name>. The info file's Path is shown,
 * percent-encoded: the absolute path for the home trash, the path relative to the top
 * directory for one there. Only a rename: a file on another file system than trash isn't
 * trashed. */
static mc_status trash_into(const char *trash, const char *abs, const char *shown) {
  char files[4200], info[4200];
  snprintf(files, sizeof files, "%s/files", trash);
  snprintf(info, sizeof info, "%s/info", trash);
  if (mc_mkdirs(files) != MC_OK || mc_mkdirs(info) != MC_OK) return MC_ERR_IO;

  const char *slash = strrchr(abs, '/');
  const char *name = slash ? slash + 1 : abs;
  const char *dot = strrchr(name, '.');
  if (!dot || dot == name) dot = name + strlen(name);
  if (strlen(name) > 240) return MC_ERR_INVALID_ARG; /* leaves room for ".<n>" */
  char *encoded = mc_percent_encode(shown, "/"); /* as .trashinfo's Path wants */
  if (!encoded) return MC_ERR_NOMEM;
  char date[32];
  time_t now = time(NULL);
  struct tm tm;
  localtime_r(&now, &tm);
  strftime(date, sizeof date, "%Y-%m-%dT%H:%M:%S", &tm);

  mc_status st = MC_ERR_IO;
  for (int n = 1; n < 1000; n++) {
    char base[256], info_path[4500], dest[4500];
    if (n == 1) snprintf(base, sizeof base, "%.240s", name);
    else snprintf(base, sizeof base, "%.*s.%d%.*s", (int)(dot - name), name, n,
                  (int)(240 - (dot - name)), dot);
    snprintf(info_path, sizeof info_path, "%s/%s.trashinfo", info, base);
    snprintf(dest, sizeof dest, "%s/%s", files, base);
    int fd = open(info_path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
      if (errno == EEXIST) continue;
      break;
    }
    char text[5400];
    int len = snprintf(text, sizeof text, "[Trash Info]\nPath=%s\nDeletionDate=%s\n", encoded,
                       date);
    int ok = len > 0 && (size_t)len < sizeof text && write(fd, text, (size_t)len) == len;
    if (close(fd) != 0) ok = 0;
    if (ok && !mc_file_exists(dest) && rename(abs, dest) == 0) {
      st = MC_OK;
    } else {
      unlink(info_path);
      if (ok && mc_file_exists(dest)) continue;
    }
    break;
  }
  free(encoded);
  return st;
}

/* abs with its folder resolved (links followed), as the top directory is found from that:
 * malloc'd, or NULL. The file itself is left alone, so a link is trashed, not its target. */
static char *resolve_dir(const char *abs) {
  const char *slash = strrchr(abs, '/');
  if (!slash || !slash[1]) return NULL;
  char dir[4096];
  snprintf(dir, sizeof dir, "%.*s", slash == abs ? 1 : (int)(slash - abs), abs);
  char *real = realpath(dir, NULL);
  if (!real) return NULL;
  size_t n = strlen(real) + strlen(slash) + 1;
  char *out = malloc(n);
  if (out) snprintf(out, n, "%s%s", strcmp(real, "/") == 0 ? "" : real, slash);
  free(real);
  return out;
}

char *mc_trash_topdir(const char *path) {
  char *abs = resolve_dir(path);
  if (!abs) return NULL;
  struct stat file;
  if (lstat(abs, &file) != 0) {
    free(abs);
    return NULL;
  }
  /* Up from the file's folder while the parent is on the same file system. */
  *strrchr(abs, '/') = '\0';
  if (!*abs) strcpy(abs, "/");
  while (strcmp(abs, "/") != 0) {
    char *up = strrchr(abs, '/');
    char parent[4096];
    snprintf(parent, sizeof parent, "%.*s", up == abs ? 1 : (int)(up - abs), abs);
    struct stat st;
    if (stat(parent, &st) != 0 || st.st_dev != file.st_dev) break;
    strcpy(abs, parent); /* shorter */
  }
  return abs;
}

/* Whether path is a directory (not a link to one) of this user's that no one else can
 * get into, as the spec asks of a top directory trash. */
static int own_private_dir(const char *path) {
  struct stat st;
  return lstat(path, &st) == 0 && S_ISDIR(st.st_mode) && st.st_uid == getuid() &&
         (st.st_mode & 077) == 0;
}

mc_status mc_trash_in_topdir(const char *path, const char *topdir) {
  if (path[0] != '/' || topdir[0] != '/') return MC_ERR_INVALID_ARG;
  char *abs = resolve_dir(path);
  if (!abs) return MC_ERR_IO;
  /* The info file's Path is relative to topdir ("/" has no trailing part to drop). */
  size_t tlen = strlen(topdir);
  while (tlen > 1 && topdir[tlen - 1] == '/') tlen--;
  if (tlen == 1) tlen = 0;
  if (strncmp(abs, topdir, tlen) != 0 || abs[tlen] != '/') {
    free(abs);
    return MC_ERR_INVALID_ARG;
  }
  const char *rel = abs + tlen + 1;
  unsigned uid = (unsigned)getuid();
  char trash[4200];
  mc_status st = MC_ERR_IO;
  /* $topdir/.Trash/$uid, if the administrator made $topdir/.Trash: it has to be sticky and
   * not a link, or another user could have made it to see what's trashed there. */
  struct stat shared;
  snprintf(trash, sizeof trash, "%.*s/.Trash", (int)tlen, topdir);
  if (lstat(trash, &shared) == 0 && S_ISDIR(shared.st_mode) && (shared.st_mode & S_ISVTX)) {
    snprintf(trash, sizeof trash, "%.*s/.Trash/%u", (int)tlen, topdir, uid);
    if ((mkdir(trash, 0700) == 0 || errno == EEXIST) && own_private_dir(trash))
      st = trash_into(trash, abs, rel);
  }
  /* Else $topdir/.Trash-$uid, made if need be. */
  if (st != MC_OK) {
    snprintf(trash, sizeof trash, "%.*s/.Trash-%u", (int)tlen, topdir, uid);
    if ((mkdir(trash, 0700) == 0 || errno == EEXIST) && own_private_dir(trash))
      st = trash_into(trash, abs, rel);
  }
  free(abs);
  return st;
}

static mc_trash_fn g_trash_fn;
static void *g_trash_user;

void mc_set_trash_handler(mc_trash_fn fn, void *user) {
  g_trash_user = user;
  g_trash_fn = fn;
}

/* The frontend's trash if it has one and it takes the file; else the home trash when the
 * file is on its file system, else the trash at the top of the file's own file system. */
mc_status mc_trash(const char *path) {
  mc_trash_fn fn = g_trash_fn;
  if (fn && fn(g_trash_user, path) == MC_OK) return MC_OK;
  const char *data = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
  char trash[4096], abs[4096];
  if (data && *data) snprintf(trash, sizeof trash, "%s/Trash", data);
  else if (home && *home) snprintf(trash, sizeof trash, "%s/.local/share/Trash", home);
  else return MC_ERR_NOT_FOUND;
  if (path[0] == '/') {
    snprintf(abs, sizeof abs, "%s", path);
  } else {
    char cwd[2048];
    if (!getcwd(cwd, sizeof cwd)) return MC_ERR_IO;
    snprintf(abs, sizeof abs, "%s/%s", cwd, path);
  }
  struct stat file, home_trash;
  if (lstat(abs, &file) != 0) return MC_ERR_IO;
  if (mc_mkdirs(trash) != MC_OK || stat(trash, &home_trash) != 0) return MC_ERR_IO;
  if (file.st_dev == home_trash.st_dev) return trash_into(trash, abs, abs);
#ifdef __ANDROID__
  return MC_ERR_NOT_FOUND; /* shared storage has no trash */
#else
  char *top = mc_trash_topdir(abs);
  if (!top) return MC_ERR_IO;
  mc_status st = mc_trash_in_topdir(abs, top);
  free(top);
  return st;
#endif
}

mc_status mc_rmdir(const char *path) {
  return rmdir(path) == 0 ? MC_OK : MC_ERR_IO;
}

int mc_same_path(const char *a, const char *b) {
  return strcmp(a, b) == 0;
}

mc_status mc_rename_in_place(const char *src, const char *dst) {
  if (mc_file_exists(dst)) return MC_ERR_IO;
  return rename(src, dst) == 0 ? MC_OK : MC_ERR_IO;
}

int mc_same_volume(const char *a, const char *b) {
  struct stat sa, sb;
  return stat(a, &sa) == 0 && stat(b, &sb) == 0 && sa.st_dev == sb.st_dev;
}

char *mc_full_path(const char *path) {
  if (!path || !*path) return NULL;
  char *abs;
  if (path[0] == '/') {
    abs = mc_strdup(path);
  } else {
    char cwd[PATH_MAX];
    if (!getcwd(cwd, sizeof cwd)) return NULL;
    size_t n = strlen(cwd) + strlen(path) + 2;
    if ((abs = malloc(n))) snprintf(abs, n, "%s/%s", cwd, path);
  }
  if (!abs) return NULL;
  /* Resolve the longest part that exists, then add the rest back on. */
  size_t len = strlen(abs);
  while (len > 1 && abs[len - 1] == '/') abs[--len] = '\0';
  char *cut = abs + len, real[PATH_MAX];
  for (;;) {
    char saved = *cut;
    *cut = '\0';
    int ok = realpath(cut == abs ? "/" : abs, real) != NULL;
    *cut = saved;
    if (ok) break;
    while (cut > abs && *--cut != '/') {}
  }
  const char *rest = cut;
  size_t n = strlen(real) + strlen(rest) + 1;
  char *out = malloc(n);
  if (out) snprintf(out, n, "%s%s", strcmp(real, "/") || !*rest ? real : "", rest);
  free(abs);
  return out;
}

char *mc_real_path(const char *path) {
  return path && *path ? realpath(path, NULL) : NULL;
}

char *mc_exe_path(void) {
#ifdef __linux__
  char buf[PATH_MAX];
  ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1);
  if (n <= 0) return NULL;
  buf[n] = '\0';
  return mc_strdup(buf);
#else
  return NULL;
#endif
}

mc_status mc_free_space(const char *path, int64_t *out) {
  if (!path || !out) return MC_ERR_INVALID_ARG;
  struct statvfs sv;
  if (statvfs(path, &sv) != 0) return MC_ERR_IO;
  *out = (int64_t)sv.f_bavail * (int64_t)sv.f_frsize;
  return MC_OK;
}

char *mc_temp_dir(void) {
  const char *dir = getenv("TMPDIR");
  if (!dir || !*dir) dir = "/tmp";
  char *out = mc_strdup(dir);
  if (!out) return NULL;
  size_t len = strlen(out);
  while (len > 1 && out[len - 1] == '/') out[--len] = '\0';
  return out;
}

mc_status mc_hostname(char *out, size_t cap) {
  if (!out || !cap) return MC_ERR_INVALID_ARG;
  char name[256];
  out[0] = '\0';
  if (gethostname(name, sizeof name) != 0) return MC_ERR_IO;
  name[sizeof name - 1] = '\0';
  size_t len = strlen(name);
  if (len >= cap) len = cap - 1;
  memcpy(out, name, len);
  out[len] = '\0';
  return MC_OK;
}

#endif

typedef struct tree_entries {
  char **names;
  char *is_dir;
  int count, cap;
} tree_entries;

static void collect_entry(void *user, const char *name, int is_dir) {
  tree_entries *t = user;
  if (t->count == t->cap) {
    int cap = t->cap ? t->cap * 2 : 32;
    char **names = realloc(t->names, (size_t)cap * sizeof *names);
    if (names) t->names = names;
    char *dirs = names ? realloc(t->is_dir, (size_t)cap) : NULL;
    if (dirs) t->is_dir = dirs;
    if (!names || !dirs) return;
    t->cap = cap;
  }
  if (!(t->names[t->count] = mc_strdup(name))) return;
  t->is_dir[t->count++] = (char)(is_dir != 0);
}

mc_status mc_remove_tree(const char *path) {
  if (!path || !*path) return MC_ERR_INVALID_ARG;
  if (!mc_file_exists(path)) return MC_OK;
  /* A link (or junction) is removed itself; what it leads to is left alone. */
  if (mc_is_link(path)) return mc_remove(path) == MC_OK || mc_rmdir(path) == MC_OK ? MC_OK : MC_ERR_IO;
  tree_entries t = {0};
  if (mc_list_dir(path, collect_entry, &t) != MC_OK) return mc_remove(path);
  mc_status st = MC_OK;
  size_t len = strlen(path);
  for (int i = 0; i < t.count; i++) {
    size_t n = len + strlen(t.names[i]) + 2;
    char *full = malloc(n);
    if (full) {
      snprintf(full, n, "%s%c%s", path, MC_PATH_SEP, t.names[i]);
      mc_status r = t.is_dir[i] ? mc_remove_tree(full) : mc_remove(full);
      if (r != MC_OK) st = r;
      free(full);
    } else {
      st = MC_ERR_NOMEM;
    }
    free(t.names[i]);
  }
  free(t.names);
  free(t.is_dir);
  if (mc_rmdir(path) != MC_OK && st == MC_OK) st = MC_ERR_IO;
  return st;
}

/* Over a file that's there, the copy is made beside it first, so a full disk, a read error or a
 * cancel doesn't take the old one too. */
mc_status mc_copy_file_watched(const char *src, const char *dst, int overwrite, mc_copy_fn fn,
                               void *user) {
  if (!overwrite || !mc_file_exists(dst)) return copy_to(src, dst, overwrite, fn, user);
  size_t dir = strlen(dst);
  while (dir && dst[dir - 1] != '/' && dst[dir - 1] != MC_PATH_SEP) dir--;
  char *tmp = malloc(dir + 40);
  if (!tmp) return MC_ERR_NOMEM;
  memcpy(tmp, dst, dir);
  snprintf(tmp + dir, 40, ".kithsong-copy-%016llx", (unsigned long long)mc_wall_ms());
  mc_status st = copy_to(src, tmp, 0, fn, user);
  if (st == MC_OK && mc_rename(tmp, dst, 1) != MC_OK) {
    mc_remove(tmp);
    st = copy_to(src, dst, 1, NULL, NULL); /* open in a way that stops the rename (Windows) */
  }
  free(tmp);
  return st;
}

mc_status mc_copy_file(const char *src, const char *dst, int overwrite) {
  return mc_copy_file_watched(src, dst, overwrite, NULL, NULL);
}

const char *mc_tree_test_fail = NULL;

char *mc_strdup(const char *s) {
  if (!s) return NULL;
  size_t n = strlen(s) + 1;
  char *copy = malloc(n);
  if (copy) memcpy(copy, s, n);
  return copy;
}
