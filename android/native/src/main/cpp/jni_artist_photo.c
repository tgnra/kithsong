/* JNI bindings for ng.kithso.core.CoreArtistPhotos (mc_artist_photos and the photo lookups;
 * see artist_photo.h). Thin, like jni_bridge.c: failures throw ng.kithso.core.KithCoreException.
 * The worker may be used from any thread, so these may be called from any thread too; the
 * lookups take a CoreLibrary's handle, so they're called on its thread. */
#include <jni.h>
#include <stdint.h>
#include <stdlib.h>

#include "kithcore/kithcore.h"

#include "jni_bridge.h"

typedef struct jni_photos {
  mc_artist_photos *ap;
  JavaVM *vm;
  jobject listener; /* global ref to the CoreArtistPhotos, whose onChanged(String) is told */
  jmethodID on_changed;
} jni_photos;

/* On the worker's thread, which the JVM doesn't know: attach it for the call. */
static void on_changed(void *user, const char *artist_uid) {
  jni_photos *p = user;
  JNIEnv *env = NULL;
  int attached = 0;
  if ((*p->vm)->GetEnv(p->vm, (void **)&env, JNI_VERSION_1_6) == JNI_EDETACHED) {
    if ((*p->vm)->AttachCurrentThread(p->vm, &env, NULL) != JNI_OK) return;
    attached = 1;
  }
  jstring uid = (*env)->NewStringUTF(env, artist_uid);
  if (uid) (*env)->CallVoidMethod(env, p->listener, p->on_changed, uid);
  if ((*env)->ExceptionCheck(env)) (*env)->ExceptionClear(env);
  if (uid) (*env)->DeleteLocalRef(env, uid);
  if (attached) (*p->vm)->DetachCurrentThread(p->vm);
}

/* lib is a CoreLibrary's handle, which must stay open while the worker exists. */
JNI_FN(jlong, CoreArtistPhotos, nativeNew, jlong lib, jstring config_dir, jobject listener) {
  JNI_STR(cdir, config_dir, 0);
  jni_photos *p = calloc(1, sizeof *p);
  if (!p) {
    throw_status(env, MC_ERR_NOMEM);
    return 0;
  }
  p->on_changed = (*env)->GetMethodID(env, (*env)->GetObjectClass(env, listener), "onChanged", "(" J_STRING ")V");
  p->listener = p->on_changed ? (*env)->NewGlobalRef(env, listener) : NULL;
  if (!p->listener || (*env)->GetJavaVM(env, &p->vm) != JNI_OK) {
    if (p->listener) (*env)->DeleteGlobalRef(env, p->listener);
    free(p);
    return 0;
  }
  mc_status st = mc_artist_photos_new(jni_lib_of(lib), cdir, on_changed, p, &p->ap);
  if (st != MC_OK) {
    (*env)->DeleteGlobalRef(env, p->listener);
    free(p);
    throw_status(env, st);
    return 0;
  }
  return JNI_HANDLE(p);
}

JNI_FN(void, CoreArtistPhotos, nativeFree, jlong handle) {
  jni_photos *p = JNI_PTR(jni_photos, handle);
  if (!p) return;
  mc_artist_photos_free(p->ap); /* no callback comes after this */
  (*env)->DeleteGlobalRef(env, p->listener);
  free(p);
}

JNI_FN(void, CoreArtistPhotos, nativeKick, jlong handle) {
  mc_artist_photos_kick(JNI_PTR(jni_photos, handle)->ap);
}

/* artist_uid null: every artist found to have no photo. */
JNI_FN(void, CoreArtistPhotos, nativeRetry, jlong handle, jstring artist_uid) {
  JNI_STR(uid, artist_uid);
  JNI_CHECK(mc_artist_photos_retry(JNI_PTR(jni_photos, handle)->ap, uid));
}

/* The photo's file, or null for none. */
JNI_FN(jstring, CoreArtistPhotos, nativePath, jlong lib, jstring config_dir, jstring artist_uid) {
  JNI_STR(cdir, config_dir, NULL);
  JNI_STR(uid, artist_uid, NULL);
  char *path = mc_artist_photo_path(jni_lib_of(lib), cdir, uid);
  jstring s = new_string(env, path);
  mc_free(path);
  return s;
}

/* { path, credit, source page }, or null for no photo. */
JNI_FN(jobjectArray, CoreArtistPhotos, nativeInfo, jlong lib, jstring config_dir, jstring artist_uid) {
  JNI_STR(cdir, config_dir, NULL);
  JNI_STR(uid, artist_uid, NULL);
  mc_artist_photo_info *info = NULL;
  mc_status st = mc_artist_photo_get(jni_lib_of(lib), cdir, uid, &info);
  if (st == MC_ERR_NOT_FOUND) return NULL;
  JNI_CHECK(st, NULL);
  char *credit = mc_artist_photo_credit(info);
  jclass string_class = (*env)->FindClass(env, "java/lang/String");
  jobjectArray out = string_class ? (*env)->NewObjectArray(env, 3, string_class, NULL) : NULL;
  const char *parts[] = {info->path, credit, info->source_url};
  for (int i = 0; out && i < 3; i++) {
    jstring s = new_string(env, parts[i]);
    if (!s && parts[i]) {
      out = NULL; /* OutOfMemoryError is pending */
      break;
    }
    (*env)->SetObjectArrayElement(env, out, i, s);
    if (s) (*env)->DeleteLocalRef(env, s);
  }
  mc_free(credit);
  mc_artist_photo_info_free(info);
  return out;
}
