#ifndef FM_LOG_H
#define FM_LOG_H

#define FM_TAG "FreeMirror"

#ifdef __ANDROID__
#include <android/log.h>
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, FM_TAG, __VA_ARGS__)
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO,  FM_TAG, __VA_ARGS__)
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN,  FM_TAG, __VA_ARGS__)
#define LOGE(...) __android_log_print(ANDROID_LOG_ERROR, FM_TAG, __VA_ARGS__)
#else
#include <stdio.h>
#define LOGD(...) do { fprintf(stderr, "D/" FM_TAG ": " __VA_ARGS__); fputc('\n', stderr); } while (0)
#define LOGI(...) do { fprintf(stderr, "I/" FM_TAG ": " __VA_ARGS__); fputc('\n', stderr); } while (0)
#define LOGW(...) do { fprintf(stderr, "W/" FM_TAG ": " __VA_ARGS__); fputc('\n', stderr); } while (0)
#define LOGE(...) do { fprintf(stderr, "E/" FM_TAG ": " __VA_ARGS__); fputc('\n', stderr); } while (0)
#endif

#endif
