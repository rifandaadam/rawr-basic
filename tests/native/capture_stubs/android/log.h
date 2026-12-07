#pragma once
// Host stub: Android logcat calls become no-ops in tests. An inline function
// with unnamed parameters (rather than a variadic macro) keeps LOGI/LOGE call
// sites warning-free under -Werror when they pass arguments: a macro that
// expands to ((void)0) leaves every argument unused.
#define ANDROID_LOG_INFO 4
#define ANDROID_LOG_WARN 5
#define ANDROID_LOG_ERROR 6
inline int __android_log_print(int, const char*, const char*, ...) { return 0; }
