#pragma once

#include <string>
#include <string_view>
#include <fmt/format.h>

namespace slapi {

enum class LogLevel : int {
    Trace = 0,
    Debug = 1,
    Info  = 2,
    Warn  = 3,
    Error = 4,
    Off   = 5,
};

void      set_log_level(LogLevel level);
bool      log_enabled(LogLevel level);
void      write_log(LogLevel level, std::string msg);
LogLevel  parse_log_level(std::string_view text);
const char* log_level_name(LogLevel level);

} // namespace slapi

#define SLAPI_LOG_AT(lv, ...)                                        \
    do {                                                             \
        if (::slapi::log_enabled(lv)) {                              \
            ::slapi::write_log(lv, ::fmt::format(__VA_ARGS__));      \
        }                                                            \
    } while (0)

#define LOG_TRACE(...) SLAPI_LOG_AT(::slapi::LogLevel::Trace, __VA_ARGS__)
#define LOG_DEBUG(...) SLAPI_LOG_AT(::slapi::LogLevel::Debug, __VA_ARGS__)
#define LOG_INFO(...)  SLAPI_LOG_AT(::slapi::LogLevel::Info,  __VA_ARGS__)
#define LOG_WARN(...)  SLAPI_LOG_AT(::slapi::LogLevel::Warn,  __VA_ARGS__)
#define LOG_ERROR(...) SLAPI_LOG_AT(::slapi::LogLevel::Error, __VA_ARGS__)
