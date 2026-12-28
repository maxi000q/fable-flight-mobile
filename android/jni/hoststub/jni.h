#pragma once
#include <cstdint>
typedef double jdouble;
typedef int jint; typedef long jlong; typedef unsigned char jboolean;
enum { JNI_TRUE = 1, JNI_FALSE = 0, JNI_OK = 0, JNI_ABORT = 2 };
typedef float jfloat; typedef short jshort; typedef unsigned short jchar;
typedef void* jobject; typedef void* jclass; typedef void* jstring;
typedef void* jdoubleArray; typedef void* jintArray; typedef void* jfloatArray; typedef void* jobjectArray;
typedef jint jsize;

// The host stub for the JNI bridge: the methods the renderer's bridge calls,
// as safe no-ops, so the whole native engine compiles and runs headless
// (test_flight, test_mesh) without an Android runtime.
struct JNIEnv {
  void* v;
  jdoubleArray NewDoubleArray(jint n) { return new double[n]; }
  void SetDoubleArrayRegion(jdoubleArray, jint, jint, const jdouble*) { }
  jstring NewStringUTF(const char* s) { return (jstring)s; }
  jsize GetArrayLength(jobjectArray) { return 0; }
  jdouble* GetDoubleArrayElements(jdoubleArray, jboolean*) { return nullptr; }
  void ReleaseDoubleArrayElements(jdoubleArray, jdouble*, jint) { }
  jint* GetIntArrayElements(jintArray, jboolean*) { return nullptr; }
  jfloat* GetFloatArrayElements(jfloatArray, jboolean*) { return nullptr; }
  void ReleaseFloatArrayElements(jfloatArray, jfloat*, jint) { }
  void ReleaseIntArrayElements(jintArray, jint*, jint) { }
  jobject GetObjectArrayElement(jobjectArray, jint) { return nullptr; }
  const char* GetStringUTFChars(jstring, jboolean*) { return ""; }
  void ReleaseStringUTFChars(jstring, const char*) { }
  void DeleteLocalRef(jobject) { }
};
