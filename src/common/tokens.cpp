#include "common/tokens.h"

#include <algorithm>
#include <cctype>

#include "common/json.h"

namespace slapi {
namespace {

/// 在文本里找 "key": <整数>。key 必须带引号，避免撞到同名的子串。
bool find_int_after(std::string_view text, std::string_view quoted_key, long& out) {
    std::size_t pos = 0;
    while ((pos = text.find(quoted_key, pos)) != std::string_view::npos) {
        std::size_t i = pos + quoted_key.size();
        pos += quoted_key.size();
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
        if (i >= text.size() || text[i] != ':') continue;
        ++i;
        while (i < text.size() && (text[i] == ' ' || text[i] == '\t')) ++i;
        long value = 0;
        bool any   = false;
        while (i < text.size() && text[i] >= '0' && text[i] <= '9') {
            value = value * 10 + (text[i] - '0');
            ++i;
            any = true;
        }
        if (any) {
            out = value;
            return true;
        }
    }
    return false;
}

} // namespace

std::size_t estimate_tokens(std::string_view text) {
    std::size_t ascii_chars = 0;
    std::size_t multi_chars = 0;

    for (std::size_t i = 0; i < text.size();) {
        const unsigned char c = static_cast<unsigned char>(text[i]);
        if (c < 0x80) {
            if (!std::isspace(c)) ++ascii_chars;
            ++i;
            continue;
        }
        std::size_t len = 1;
        if ((c & 0xE0) == 0xC0) {
            len = 2;
        } else if ((c & 0xF0) == 0xE0) {
            len = 3;
        } else if ((c & 0xF8) == 0xF0) {
            len = 4;
        }
        i += len;
        ++multi_chars;
    }

    // 中日韩文字基本一字一 token；ASCII 约 3.5 字符一 token。
    const std::size_t ascii_tokens = (ascii_chars * 2 + 7) / 7;
    return multi_chars + ascii_tokens;
}

std::size_t estimate_prompt_tokens(std::string_view body) {
    // 直接对请求体估算：JSON 结构（键名、引号、括号）会被算进来，
    // 短消息时略偏高，长 prompt 时误差很快摊薄。配合事后结算，不影响长期计数。
    return estimate_tokens(body);
}

std::size_t estimate_output_tokens(std::string_view body, std::size_t fallback) {
    long value = 0;
    if (json_get_top_int(body, "max_tokens", value) && value > 0) {
        return static_cast<std::size_t>(value);
    }
    if (json_get_top_int(body, "max_completion_tokens", value) && value > 0) {
        return static_cast<std::size_t>(value);
    }
    return fallback;
}

bool parse_usage_tokens(std::string_view text, long& prompt_tokens, long& completion_tokens) {
    long in = 0, out = 0;
    bool have_in  = find_int_after(text, "\"prompt_tokens\"", in) ||
                    find_int_after(text, "\"input_tokens\"", in);
    bool have_out = find_int_after(text, "\"completion_tokens\"", out) ||
                    find_int_after(text, "\"output_tokens\"", out);

    // 只认到一半的 usage 不可信（多半是被截断的帧），交给降级估算。
    if (!have_in || !have_out) return false;

    prompt_tokens     = in;
    completion_tokens = out;
    return true;
}

long tokens_from_stream_bytes(std::size_t bytes) {
    // SSE 每块带 event:/data: 前缀与 JSON 包装（约 30~40 字节/块），
    // 一帧通常只装 1~5 个 token。按 0.05 token/字节折算，比真实值略高一点。
    const double estimate = static_cast<double>(bytes) * 0.05;
    return static_cast<long>(estimate + 0.5);
}

} // namespace slapi
