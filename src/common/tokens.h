#pragma once

#include <cstddef>
#include <string_view>

namespace slapi {

/// 粗略 token 估算：CJK 按 1 token/字，ASCII 按 3.5 字符/token。
/// 宁可略高估——限流偏保守比超发被上游拉黑好。
std::size_t estimate_tokens(std::string_view text);

/// chat 请求体的 prompt token 估算（直接对整段 JSON 估，含结构开销，略偏高）。
std::size_t estimate_prompt_tokens(std::string_view body);

/// 客户端声明的输出上限：max_tokens / max_completion_tokens；都没有就用 fallback。
/// 这个值只用于"先占住额度"，请求结束后会按实际用量多退少补。
std::size_t estimate_output_tokens(std::string_view body, std::size_t fallback);

/// 从响应体或 SSE 帧里抽 usage 的 prompt/completion token。
/// 兼容 OpenAI 的 prompt_tokens/completion_tokens 与 input_tokens/output_tokens。
bool parse_usage_tokens(std::string_view text, long& prompt_tokens, long& completion_tokens);

/// 流式输出没有 usage 时的降级折算：按写出的字节数估 token。
/// 只数 [DONE] 之前的 data 段以外的开销，所以系数取得比较小。
long tokens_from_stream_bytes(std::size_t bytes);

} // namespace slapi
