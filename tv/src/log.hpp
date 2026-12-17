// Tiny thread-safe logger to stderr (redirected to a file when running as a webOS app), or to logcat
// on Android (tag xbstreamtv).
#pragma once

#include <cstdio>
#include <ctime>
#include <mutex>

#ifdef __ANDROID__
#include <android/log.h>
#endif

namespace xs {

inline std::mutex &log_mutex() {
    static std::mutex m;
    return m;
}

inline bool &log_debug_enabled() {
    static bool enabled = false;
    return enabled;
}

template <typename... Args>
void log_line(char level, const char *tag, const char *fmt, Args... args) {
#ifdef __ANDROID__
    char msg[1024];
    if constexpr (sizeof...(args) == 0) snprintf(msg, sizeof msg, "%-8s %s", tag, fmt);
    else {
        int n = snprintf(msg, sizeof msg, "%-8s ", tag);
        snprintf(msg + n, sizeof msg - n, fmt, args...);
    }
    // Debug lines go out at info level: Fire OS drops debug-level lines from release apps.
    int prio = level == 'E' ? ANDROID_LOG_ERROR : level == 'W' ? ANDROID_LOG_WARN : ANDROID_LOG_INFO;
    __android_log_write(prio, "xbstreamtv", msg);
#else
    timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    tm t;
    localtime_r(&ts.tv_sec, &t);
    std::lock_guard<std::mutex> lock(log_mutex());
    fprintf(stderr, "%02d:%02d:%02d.%03ld %c %-8s ", t.tm_hour, t.tm_min, t.tm_sec, ts.tv_nsec / 1000000,
            level, tag);
    if constexpr (sizeof...(args) == 0) fputs(fmt, stderr);
    else fprintf(stderr, fmt, args...);
    fputc('\n', stderr);
#endif
}

}  // namespace xs

#define LOGI(tag, ...) ::xs::log_line('I', tag, __VA_ARGS__)
#define LOGW(tag, ...) ::xs::log_line('W', tag, __VA_ARGS__)
#define LOGE(tag, ...) ::xs::log_line('E', tag, __VA_ARGS__)
#define LOGD(tag, ...) do { if (::xs::log_debug_enabled()) ::xs::log_line('D', tag, __VA_ARGS__); } while (0)
