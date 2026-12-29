/* Moving the library to another folder (LibraryMove.kt, kithcore/library_move.h). */
#include <string.h>

#include "kithcore/library_move.h"
#include "kithcore/settings.h"

#include "jni_bridge.h"

typedef struct move_call {
  JNIEnv *env;
  jobject listener;
  jmethodID progress;
} move_call;

static int report(void *user, const mc_library_move_progress *p) {
  move_call *m = user;
  jboolean stop = (*m->env)->CallBooleanMethod(m->env, m->listener, m->progress, (jint)p->phase, (jint)p->files_done,
                                               (jint)p->files_total, (jlong)p->bytes_done, (jlong)p->bytes_total,
                                               JNI_BOOL(p->can_cancel));
  if ((*m->env)->ExceptionCheck(m->env)) {
    (*m->env)->ExceptionClear(m->env);
    return 0;
  }
  return stop == JNI_TRUE;
}

/* { status, problem, library bytes, needed bytes, free bytes } (mc_library_move_check). */
JNI_OBJ_FN(jlongArray, LibraryMove, nativeCheck, jstring src, jstring dst) {
  JNI_STR(csrc, src, NULL);
  JNI_STR(cdst, dst, NULL);
  mc_library_move_info info;
  memset(&info, 0, sizeof info);
  mc_status st = mc_library_move_check(csrc, cdst, &info);
  jlong values[5] = {st, info.problem, info.library_bytes, info.needed_bytes, info.free_bytes};
  jlongArray out = (*env)->NewLongArray(env, 5);
  if (out) (*env)->SetLongArrayRegion(env, out, 0, 5, values);
  return out;
}

/* { status, problem } (mc_library_move). */
JNI_OBJ_FN(jintArray, LibraryMove, nativeMove, jstring src, jstring dst, jlong settings, jobject listener) {
  JNI_STR(csrc, src, NULL);
  JNI_STR(cdst, dst, NULL);
  move_call m = {env, listener, NULL};
  jclass type = (*env)->GetObjectClass(env, listener);
  m.progress = (*env)->GetMethodID(env, type, "onProgress", "(IIIJJZ)Z");
  (*env)->DeleteLocalRef(env, type);
  if (!m.progress) return NULL; /* with an exception pending */
  mc_library_move_result result;
  memset(&result, 0, sizeof result);
  mc_status st = mc_library_move(csrc, cdst, JNI_PTR(mc_settings, settings), report, &m, &result);
  jint values[2] = {(jint)st, (jint)result.problem};
  mc_library_move_result_free(&result);
  return jni_ints(env, values, 2);
}
