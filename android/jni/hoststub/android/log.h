#pragma once
// Host stub for the Android log: a silent no-op, for the headless checks.
enum { ANDROID_LOG_INFO = 4, ANDROID_LOG_WARN = 5, ANDROID_LOG_ERROR = 6 };
static inline int __android_log_print(int, const char*, const char*, ...) { return 0; }
static inline int __android_log_write(int, const char*, const char*) { return 0; }
