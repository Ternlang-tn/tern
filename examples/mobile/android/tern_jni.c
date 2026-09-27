// JNI glue: lets Kotlin / Java call the Tern library (examples/embed/lib.tn) on Android.
//   package com.example.tern
//   object Stats {
//       init { System.loadLibrary("stats") }
//       external fun sumCsv(csv: String): Long
//       external fun describe(csv: String): String      // throws RuntimeException on a Tern error
//   }
// Build (see run.sh): the Tern code and this file go into one libstats.so for jniLibs/arm64-v8a.
#include <jni.h>
#include "stats.h"

static void rethrow(JNIEnv *env) {
    const char *err = tern_last_error();
    if (err) (*env)->ThrowNew(env, (*env)->FindClass(env, "java/lang/RuntimeException"), err);
}

JNIEXPORT jlong JNICALL Java_com_example_tern_Stats_sumCsv(JNIEnv *env, jclass cls, jstring csv) {
    const char *s = (*env)->GetStringUTFChars(env, csv, NULL);
    jlong r = sum_csv(s);
    (*env)->ReleaseStringUTFChars(env, csv, s);
    rethrow(env);
    return r;
}

JNIEXPORT jstring JNICALL Java_com_example_tern_Stats_describe(JNIEnv *env, jclass cls, jstring csv) {
    const char *s = (*env)->GetStringUTFChars(env, csv, NULL);
    char *out = describe(s);
    (*env)->ReleaseStringUTFChars(env, csv, s);
    rethrow(env);
    jstring r = (*env)->NewStringUTF(env, out ? out : "");
    tern_free(out);
    return r;
}
