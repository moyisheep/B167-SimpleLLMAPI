#include "common/log.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <mutex>

namespace slapi {
namespace {

std::atomic<int> g_level{static_cast<int>(LogLevel::Info)};
std::mutex       g_mutex;

const char* tag_of(LogLevel lv) {
    switch (lv) {
        case LogLevel::Trace: return "TRACE";
        case LogLevel::Debug: return "DEBUG";
        case LogLevel::Info:  return "INFO";
        case LogLevel::Warn:  return "WARN";
        case LogLevel::Error: return "ERROR";
        default:              return "OFF";
    }
}

} // namespace

void set_log_level(LogLevel level) {
    g_level.store(static_cast<int>(level));
}

bool log_enabled(LogLevel level) {
    return static_cast<int>(level) >= g_level.load();
}

LogLevel parse_log_level(std::string_view text) {
    if (text == "trace") return LogLevel::Trace;
    if (text == "debug") return LogLevel::Debug;
    if (text == "warn")  return LogLevel::Warn;
    if (text == "error") return LogLevel::Error;
    if (text == "off")   return LogLevel::Off;
    return LogLevel::Info;
}

const char* log_level_name(LogLevel level) {
    return tag_of(level);
}

void write_log(LogLevel level, std::string msg) {
    // 中文/非 ASCII 原样输出，Windows 端由 main() 把控制台切到 UTF-8。
    using clock = std::chrono::system_clock;
    const auto now = clock::now();
    const auto tp  = clock::to_time_t(now);
    const auto ms  = std::chrono::duration_cast<std::chrono::milliseconds>(
                         now.time_since_epoch()) % 1000;

    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &tp);
#else
    localtime_r(&tp, &tm);
#endif

    std::lock_guard<std::mutex> lock(g_mutex);
    std::fprintf(stderr, "%04d-%02d-%02d %02d:%02d:%02d.%03d [%-5s] %s\n",
                 tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
                 tm.tm_hour, tm.tm_min, tm.tm_sec,
                 static_cast<int>(ms.count()), tag_of(level), msg.c_str());
    std::fflush(stderr);
}

} // namespace slapi
