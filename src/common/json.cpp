#include "common/json.h"

#include <fmt/format.h>
#include <cctype>

namespace slapi {
namespace {

inline bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

/// 从 s[i] 处的引号开始读取一个 JSON 字符串。
/// 返回时 i 指向结束引号之后；content 为反转义后的内容。
bool read_string(std::string_view s, std::size_t& i, std::string& content) {
    if (i >= s.size() || s[i] != '"') return false;
    ++i;
    content.clear();
    while (i < s.size()) {
        const char c = s[i];
        if (c == '"') {
            ++i;
            return true;
        }
        if (c == '\\' && i + 1 < s.size()) {
            const char e = s[i + 1];
            switch (e) {
                case '"':  content.push_back('"');  break;
                case '\\': content.push_back('\\'); break;
                case '/':  content.push_back('/');  break;
                case 'n':  content.push_back('\n'); break;
                case 'r':  content.push_back('\r'); break;
                case 't':  content.push_back('\t'); break;
                case 'b':  content.push_back('\b'); break;
                case 'f':  content.push_back('\f'); break;
                case 'u': {
                    // 只保留 4 位十六进制，必要时用最朴素的 UTF-8 转换。
                    if (i + 5 < s.size()) {
                        unsigned cp = 0;
                        bool ok = true;
                        for (int k = 0; k < 4; ++k) {
                            const char h = s[i + 2 + k];
                            unsigned v;
                            if (h >= '0' && h <= '9') v = static_cast<unsigned>(h - '0');
                            else if (h >= 'a' && h <= 'f') v = static_cast<unsigned>(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') v = static_cast<unsigned>(h - 'A' + 10);
                            else { ok = false; break; }
                            cp = cp * 16 + v;
                        }
                        if (ok) {
                            if (cp < 0x80) {
                                content.push_back(static_cast<char>(cp));
                            } else if (cp < 0x800) {
                                content.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                                content.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                            } else {
                                content.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                                content.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                                content.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                            }
                            i += 6;
                            continue;
                        }
                    }
                    content.push_back('u');
                    i += 2;
                    continue;
                }
                default:
                    content.push_back(e);
                    break;
            }
            i += 2;
            continue;
        }
        content.push_back(c);
        ++i;
    }
    return false;
}

} // namespace

std::string json_escape(std::string_view value) {
    std::string out;
    out.reserve(value.size() + 8);
    for (const char c : value) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    out += fmt::format("\\u{:04x}", static_cast<int>(c));
                } else {
                    out.push_back(c);
                }
        }
    }
    return out;
}

bool json_find_top_string(std::string_view body,
                          std::string_view key,
                          std::size_t& value_begin,
                          std::size_t& value_end,
                          std::string& value) {
    std::size_t i = 0;
    std::size_t depth = 0;
    std::string pending_key;
    bool have_pending_key = false;
    bool expect_value = false;

    while (i < body.size()) {
        if (expect_value) {
            while (i < body.size() && is_space(body[i])) ++i;
            if (i >= body.size()) break;
            if (body[i] == '"') {
                const std::size_t begin = i;
                std::string content;
                if (!read_string(body, i, content)) return false;
                value_begin = begin;
                value_end   = i;
                value       = std::move(content);
                return true;
            }
            expect_value = false;
            continue;
        }

        const char c = body[i];

        if (c == '"') {
            std::string content;
            if (!read_string(body, i, content)) return false;
            if (depth == 1) {
                pending_key      = std::move(content);
                have_pending_key = true;
            }
            continue;
        }

        if (c == '{' || c == '[') {
            ++depth;
            ++i;
            continue;
        }
        if (c == '}' || c == ']') {
            if (depth > 0) --depth;
            ++i;
            continue;
        }
        if (c == ':' && depth == 1 && have_pending_key && pending_key == key) {
            expect_value     = true;
            have_pending_key = false;
            ++i;
            continue;
        }
        ++i;
    }
    return false;
}

bool json_get_top_string(std::string_view body, std::string_view key, std::string& value) {
    std::size_t b = 0, e = 0;
    return json_find_top_string(body, key, b, e, value);
}

bool json_get_top_int(std::string_view body, std::string_view key, long& value) {
    std::size_t i = 0;
    std::size_t depth = 0;
    std::string pending_key;
    bool have_pending_key = false;
    bool expect_value = false;

    while (i < body.size()) {
        if (expect_value) {
            while (i < body.size() && is_space(body[i])) ++i;
            if (i >= body.size()) break;

            const char c = body[i];
            if (c == '-' || (c >= '0' && c <= '9')) {
                const bool neg = (c == '-');
                if (neg) ++i;
                long v   = 0;
                bool any = false;
                while (i < body.size() && body[i] >= '0' && body[i] <= '9') {
                    v = v * 10 + (body[i] - '0');
                    ++i;
                    any = true;
                }
                if (!any) return false;
                value = neg ? -v : v;
                return true;
            }
            // 不是整数（小数、布尔、对象……），这个键对我们没用。
            expect_value = false;
            continue;
        }

        const char c = body[i];

        if (c == '"') {
            std::string content;
            if (!read_string(body, i, content)) return false;
            if (depth == 1) {
                pending_key      = std::move(content);
                have_pending_key = true;
            }
            continue;
        }

        if (c == '{' || c == '[') {
            ++depth;
            ++i;
            continue;
        }
        if (c == '}' || c == ']') {
            if (depth > 0) --depth;
            ++i;
            continue;
        }
        if (c == ':' && depth == 1 && have_pending_key && pending_key == key) {
            expect_value     = true;
            have_pending_key = false;
            ++i;
            continue;
        }
        ++i;
    }
    return false;
}

bool json_replace_top_string(std::string& body,
                             std::string_view key,
                             std::string_view new_value) {
    std::size_t begin = 0, end = 0;
    std::string old;
    if (!json_find_top_string(body, key, begin, end, old)) return false;

    std::string replacement;
    replacement.reserve(new_value.size() + 2);
    replacement.push_back('"');
    replacement += json_escape(new_value);
    replacement.push_back('"');

    body.replace(begin, end - begin, replacement);
    return true;
}

std::vector<std::string> json_collect_strings(std::string_view body, std::string_view key) {
    std::vector<std::string> values;

    std::size_t i = 0;
    while (i < body.size()) {
        if (body[i] != '"') {
            ++i;
            continue;
        }

        std::string name;
        if (!read_string(body, i, name)) return values;   // 引号没闭合，后面的都不算

        // 跳过空白，看是不是 "key": "value"
        std::size_t j = i;
        while (j < body.size() && is_space(body[j])) ++j;
        if (j >= body.size() || body[j] != ':') continue;
        ++j;
        while (j < body.size() && is_space(body[j])) ++j;

        if (name != key || j >= body.size() || body[j] != '"') continue;

        std::string value;
        if (read_string(body, j, value)) {
            values.push_back(std::move(value));
            i = j;
        }
    }

    return values;
}

bool json_find_string(std::string_view body, std::string_view key, std::string& value) {
    const std::string needle = "\"" + std::string(key) + "\"";
    std::size_t pos = body.find(needle);
    while (pos != std::string_view::npos) {
        std::size_t i = pos + needle.size();
        while (i < body.size() && is_space(body[i])) ++i;
        if (i < body.size() && body[i] == ':') {
            ++i;
            while (i < body.size() && is_space(body[i])) ++i;
            if (i < body.size() && body[i] == '"') {
                std::string tmp;
                if (read_string(body, i, tmp)) {
                    value = std::move(tmp);
                    return true;
                }
            }
        }
        pos = body.find(needle, pos + 1);
    }
    return false;
}

bool json_find_int(std::string_view body, std::string_view key, long& value) {
    const std::string needle = "\"" + std::string(key) + "\"";
    std::size_t pos = body.find(needle);
    while (pos != std::string_view::npos) {
        std::size_t i = pos + needle.size();
        while (i < body.size() && is_space(body[i])) ++i;
        if (i < body.size() && body[i] == ':') {
            ++i;
            while (i < body.size() && is_space(body[i])) ++i;
            bool neg = false;
            if (i < body.size() && (body[i] == '-' || body[i] == '+')) {
                neg = body[i] == '-';
                ++i;
            }
            if (i < body.size() && body[i] >= '0' && body[i] <= '9') {
                long v = 0;
                while (i < body.size() && body[i] >= '0' && body[i] <= '9') {
                    v = v * 10 + (body[i] - '0');
                    ++i;
                }
                value = neg ? -v : v;
                return true;
            }
        }
        pos = body.find(needle, pos + 1);
    }
    return false;
}

} // namespace slapi
