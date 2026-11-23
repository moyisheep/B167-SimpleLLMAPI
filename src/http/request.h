#pragma once

#include <cstddef>
#include <map>
#include <string>
#include <string_view>

namespace slapi {

struct HttpLimits {
    std::size_t max_header_bytes = 64 * 1024;
    std::size_t max_body_bytes   = 16 * 1024 * 1024;
};

struct HttpRequest {
    std::string                        method;
    std::string                        target;
    std::string                        version;
    std::map<std::string, std::string> headers;   // 键统一小写
    std::string                        body;

    /// target 中 ? 之前的部分。
    std::string_view path() const;
    /// target 中 ? 之后的部分（不含 ?），没有则为空。
    std::string_view query() const;
    /// 大小写不敏感取头。不存在返回空 view。
    std::string_view header(std::string_view name) const;
};

enum class HttpParse {
    Ok,
    NeedMore,
    BadRequest,
    HeaderTooLarge,
    BodyTooLarge,
    UnsupportedTransfer,
};

/// 从累积缓冲区解析一个完整请求。不消费缓冲区，调用方按 Ok 后自行处理。
HttpParse parse_request(std::string_view buffer, const HttpLimits& limits, HttpRequest& out);

} // namespace slapi
