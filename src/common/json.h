#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace slapi {

/// 把字符串转义成可嵌入 JSON 双引号内的形式（不含外层引号）。
std::string json_escape(std::string_view value);

/// 在 JSON 顶层对象里查找某个键的字符串值。
/// 只在 depth == 1 处匹配，避免误伤 messages 里嵌套的同名字段。
/// value_begin / value_end 是包含引号的区间，可用于原地替换。
bool json_find_top_string(std::string_view body,
                          std::string_view key,
                          std::size_t& value_begin,
                          std::size_t& value_end,
                          std::string& value);

/// 便捷版：只取值。
bool json_get_top_string(std::string_view body, std::string_view key, std::string& value);

/// 读取顶层对象的整数字段。只认纯数字（不含小数、指数），够用了。
bool json_get_top_int(std::string_view body, std::string_view key, long& value);

/// 把顶层对象的某个字符串值替换掉。失败返回 false。
bool json_replace_top_string(std::string& body, std::string_view key, std::string_view new_value);

} // namespace slapi
