#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <vector>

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

/// 收集全文里所有 `"key":"..."` 形式的字符串值（不限深度，按出现顺序）。
/// 用来读上游 /models 响应里的 `data[].id`；不解析数组结构，够简单也够快。
std::vector<std::string> json_collect_strings(std::string_view body, std::string_view key);

/// 在任意层级里找第一个 `"key":"value"`（字符串值）。
/// SSE 分片里的 content / role 都在嵌套位置，top-level 那套取不到。
bool json_find_string(std::string_view body, std::string_view key, std::string& value);

/// 在任意层级里找第一个 `"key":123`（整数字段）。
bool json_find_int(std::string_view body, std::string_view key, long& value);

} // namespace slapi
