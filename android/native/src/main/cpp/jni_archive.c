/* Exporting the library as a zip and restoring one (LibraryArchive.kt, kithcore/library_archive.h). */
#include <errno.h>
#include <string.h>
#include <unistd.h>

#include "kithcore/library_archive.h"

#include "jni_bridge.h"

typedef struct archive_call {
  JNIEnv *env;
  jobject listener;
  jmethodID progress;
  int fd;
} archive_call;

static int write_fd(void *user, const void *buf, size_t len) {
  archive_call *a = user;
  const char *p = buf;
  while (len > 0) {
    ssize_t n = write(a->fd, p, len);
    if (n < 0) {
      if (errno == EINTR) continue;
      return errno ? errno : EIO;
    }
    p += n;
    len -= (size_t)n;
  }
  return 0;
}

static int report(void *user, int64_t done, int64_t total) {
  archive_call *a = user;
  if (!a->listener) return 0;
  jboolean stop = (*a->env)->CallBooleanMethod(a->env, a->listener, a->progress, (jlong)done, (jlong)total);
  if ((*a->env)->ExceptionCheck(a->env)) {
    (*a->env)->ExceptionClear(a->env);
    return 0;
  }
  return stop == JNI_TRUE;
}

static int begin(JNIEnv *env, jobject listener, archive_call *a) {
  a->env = env;
  a->listener = listener;
  if (!listener) return 1;
  jclass type = (*env)->GetObjectClass(env, listener);
  a->progress = (*env)->GetMethodID(env, type, "onProgress", "(JJ)Z");
  (*env)->DeleteLocalRef(env, type);
  return a->progress != NULL; /* else with an exception pending */
}

/* { status, problem, too_big } */
static jintArray outcome(JNIEnv *env, mc_status st, mc_archive_problem problem, int too_big) {
  jint values[3] = {(jint)st, (jint)problem, (jint)too_big};
  return jni_ints(env, values, 3);
}

/* Writes to fd, which stays the caller's to close. */
JNI_FN(jintArray, LibraryArchive, nativeExport, jlong handle, jstring temp_dir, jint fd, jobject listener) {
  JNI_STR(temp, temp_dir, NULL);
  archive_call a = {0};
  if (!begin(env, listener, &a)) return NULL;
  a.fd = fd;
  mc_archive_problem problem = MC_ARCHIVE_OK;
  mc_status st = mc_library_export(jni_lib_of(handle), temp, write_fd, report, &a, &problem);
  return outcome(env, st, problem, 0);
}

/* The zip is read through fd, a descriptor the caller opened (a document from the Storage
 * Access Framework) and stays the caller's: a dup() of it is read with pread(), so the restore
 * keeps it however the caller's copy is closed, and it's never opened again by path (which an
 * app may not be allowed to do for another app's file). Streamed front to back. */
JNI_FN(jintArray, LibraryArchive, nativeRestoreFd, jlong handle, jint fd, jstring temp_dir, jobject listener) {
  JNI_STR(temp, temp_dir, NULL);
  archive_call a = {0};
  if (!begin(env, listener, &a)) return NULL;
  mc_archive_problem problem = MC_ARCHIVE_UNREADABLE;
  int too_big = 0;
  mc_status st = MC_ERR_IO;
  int own = dup(fd);
  if (own >= 0) {
    st = mc_library_restore_fd(jni_lib_of(handle), own, temp, report, &a, &problem, &too_big);
    close(own);
  }
  return outcome(env, st, problem, too_big);
}

/* { status, is_export, files, bytes, space needed } for the zip read through fd, as above
 * (mc_library_archive_info_fd): status 0 for an export this build can restore. */
JNI_FN(jlongArray, LibraryArchive, nativeInfoFd, jint fd) {
  mc_archive_info info;
  memset(&info, 0, sizeof info);
  mc_status st = MC_ERR_IO;
  int own = dup(fd);
  if (own >= 0) {
    st = mc_library_archive_info_fd(own, &info);
    close(own);
  }
  jlong values[5] = {st, info.is_export, info.files, info.bytes, st == MC_OK ? mc_library_archive_space_needed(&info) : 0};
  jlongArray out = (*env)->NewLongArray(env, 5);
  if (out) (*env)->SetLongArrayRegion(env, out, 0, 5, values);
  return out;
}
