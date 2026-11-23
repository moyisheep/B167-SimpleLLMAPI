#include "http/request.h"

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <string>

namespace slapi {
namespace {

constexpr std::size_t kNpos = std::string_view::npos;

std::string lower_ascii(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    for (const char c : in) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

std::string_view trim(std::string_view in) {
    while (!in.empty() && std::isspace(static_cast<unsigned char>(in.front()))) in.remove_prefix(1);
    while (!in.empty() && std::isspace(static_cast<unsigned char>(in.back()))) in.remove_suffix(1);
    return in;
}

bool parse_unsigned(std::string_view text, std::size_t& out) {
    if (text.empty()) return false;
    std::size_t value = 0;
    for (const char c : text) {
        if (c < '0' || c > '9') return false;
        const std::size_t digit = static_cast<std::size_t>(c - '0');
        if (value > (SIZE_MAX - digit) / 10) return false;
        value = value * 10 + digit;
    }
    out = value;
    return true;
}

} // namespace

std::string_view HttpRequest::path() const {
    const std::size_t q = target.find('?');
    return q == kNpos ? std::string_view(target) : std::string_view(target).substr(0, q);
}

std::string_view HttpRequest::query() const {
    const std::size_t q = target.find('?');
    if (q == kNpos || q + 1 >= target.size()) return {};
    return std::string_view(target).substr(q + 1);
}

std::string_view HttpRequest::header(std::string_view name) const {
    auto it = headers.find(lower_ascii(name));
    if (it == headers.end()) return {};
    return std::string_view(it->second);
}

HttpParse parse_request(std::string_view buffer, const HttpLimits& limits, HttpRequest& out) {
    out = {};

    const std::size_t header_end = buffer.find("\r\n\r\n");
    if (header_end == kNpos) {
        if (buffer.size() > limits.max_header_bytes) return HttpParse::HeaderTooLarge;
        return HttpParse::NeedMore;
    }
    if (header_end > limits.max_header_bytes) return HttpParse::HeaderTooLarge;

    const std::string_view head = buffer.substr(0, header_end);

    // 请求行
    const std::size_t line_end = head.find("\r\n");
    const std::string_view start_line = head.substr(0, line_end);
    const std::size_t sp1 = start_line.find(' ');
    if (sp1 == kNpos) return HttpParse::BadRequest;
    const std::size_t sp2 = start_line.find(' ', sp1 + 1);
    if (sp2 == kNpos) return HttpParse::BadRequest;

    std::string_view method  = start_line.substr(0, sp1);
    std::string_view target  = start_line.substr(sp1 + 1, sp2 - sp1 - 1);
    std::string_view version = start_line.substr(sp2 + 1);

    if (method.empty() || target.empty() || version.empty()) return HttpParse::BadRequest;

    out.method.assign(method);
    out.target.assign(target);
    out.version.assign(version);

    // 头部
    std::size_t pos = (line_end == kNpos) ? head.size() : line_end + 2;
    while (pos < head.size()) {
        std::size_t e = head.find("\r\n", pos);
        if (e == kNpos) e = head.size();
        const std::string_view line = head.substr(pos, e - pos);
        if (!line.empty()) {
            const std::size_t colon = line.find(':');
            if (colon != kNpos) {
                const std::string key = lower_ascii(trim(line.substr(0, colon)));
                out.headers[key] = std::string(trim(line.substr(colon + 1)));
            }
        }
        pos = e + 2;
    }

    // 传输方式
    if (const std::string_view te = out.header("transfer-encoding"); !te.empty()) {
        if (lower_ascii(te).find("chunked") != std::string::npos) {
            return HttpParse::UnsupportedTransfer;
        }
    }

    std::size_t content_length = 0;
    if (const std::string_view cl = out.header("content-length"); !cl.empty()) {
        if (!parse_unsigned(cl, content_length)) return HttpParse::BadRequest;
    }
    if (content_length > limits.max_body_bytes) return HttpParse::BodyTooLarge;

    const std::size_t body_start = header_end + 4;
    if (buffer.size() < body_start + content_length) return HttpParse::NeedMore;

    out.body.assign(buffer.substr(body_start, content_length));
    return HttpParse::Ok;
}

} // namespace slapi
