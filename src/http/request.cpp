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

enum class ChunkResult { Ok, NeedMore, Bad, TooLarge };

/// 解 chunked 体。raw 从第一个 chunk 的 size 行开始。
/// 因为每次收数据都从头重扫，复杂度是 O(n²)，但请求体是几十 KB 级别，可以接受。
ChunkResult decode_chunked(std::string_view raw, std::size_t max_body, std::string& body,
                           std::size_t& consumed) {
    std::size_t pos = 0;

    while (true) {
        const std::size_t eol = raw.find("\r\n", pos);
        if (eol == kNpos) return ChunkResult::NeedMore;

        std::string_view line = raw.substr(pos, eol - pos);
        if (const std::size_t semi = line.find(';'); semi != kNpos) {
            line = line.substr(0, semi);   // 丢 chunk extension
        }
        if (line.empty()) return ChunkResult::Bad;

        std::size_t size = 0;
        for (const char c : line) {
            int digit = -1;
            if (c >= '0' && c <= '9') digit = c - '0';
            else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
            if (digit < 0) return ChunkResult::Bad;
            if (size > (SIZE_MAX - static_cast<std::size_t>(digit)) / 16) {
                return ChunkResult::TooLarge;
            }
            size = size * 16 + static_cast<std::size_t>(digit);
        }

        pos = eol + 2;

        if (size == 0) {
            // 结束块。可能有 trailer，也可能直接是空行。
            if (raw.size() >= pos + 2 && raw.substr(pos, 2) == "\r\n") {
                consumed = pos + 2;
                return ChunkResult::Ok;
            }
            const std::size_t end = raw.find("\r\n\r\n", pos);
            if (end == kNpos) return ChunkResult::NeedMore;
            consumed = end + 4;
            return ChunkResult::Ok;
        }

        if (body.size() + size > max_body) return ChunkResult::TooLarge;
        if (raw.size() < pos + size + 2) return ChunkResult::NeedMore;

        body.append(raw.data() + pos, size);
        if (raw.substr(pos + size, 2) != "\r\n") return ChunkResult::Bad;
        pos += size + 2;
    }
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

HttpParse parse_request(std::string_view buffer, const HttpLimits& limits, HttpRequest& out,
                        std::size_t& consumed) {
    out = {};
    consumed = 0;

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

    // 传输方式：chunked 优先于 Content-Length
    const std::size_t body_start = header_end + 4;

    if (const std::string_view te = out.header("transfer-encoding"); !te.empty()) {
        if (lower_ascii(te).find("chunked") != std::string::npos) {
            std::string  decoded;
            std::size_t  used = 0;
            switch (decode_chunked(buffer.substr(body_start), limits.max_body_bytes, decoded,
                                   used)) {
                case ChunkResult::Ok:
                    out.body  = std::move(decoded);
                    consumed  = body_start + used;
                    return HttpParse::Ok;
                case ChunkResult::NeedMore:
                    return HttpParse::NeedMore;
                case ChunkResult::TooLarge:
                    return HttpParse::BodyTooLarge;
                case ChunkResult::Bad:
                default:
                    return HttpParse::BadRequest;
            }
        }
        return HttpParse::UnsupportedTransfer;
    }

    std::size_t content_length = 0;
    if (const std::string_view cl = out.header("content-length"); !cl.empty()) {
        if (!parse_unsigned(cl, content_length)) return HttpParse::BadRequest;
    }
    if (content_length > limits.max_body_bytes) return HttpParse::BodyTooLarge;

    if (buffer.size() < body_start + content_length) return HttpParse::NeedMore;

    out.body.assign(buffer.substr(body_start, content_length));
    consumed = body_start + content_length;
    return HttpParse::Ok;
}

} // namespace slapi
