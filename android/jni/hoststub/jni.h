#pragma once
#include <cstdint>
typedef int jint; typedef long jlong; typedef unsigned char jboolean;
typedef float jfloat; typedef short jshort; typedef unsigned short jchar;
typedef void* jobject; typedef void* jclass; typedef void* jstring; typedef void* jdoubleArray;
struct JNIEnv { void* v; };
