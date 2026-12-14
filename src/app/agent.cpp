#include "app/agent.h"

#include <fmt/format.h>

#include <algorithm>
#include <cctype>
#include <chrono>
#include <ctime>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "common/json.h"
#include "common/log.h"
#include "common/tokens.h"
#include "http/response.h"
#include "proxy/catalog.h"
#include "proxy/upstream.h"

#ifndef SIMPLELLMAPI_VERSION
#define SIMPLELLMAPI_VERSION "0.1.0"
#endif

namespace slapi {
namespace {

using Clock = std::chrono::steady_clock;

constexpr std::size_t kMaxErrorBody = 256 * 1024;
/// 非流式响应先整段缓冲后回 Content-Length（下游可 keep-alive 复用）；
/// 超过这个大小就退回 chunked 透传，避免一个超大响应把内存吃光。
constexpr std::size_t kMaxBufferedResponse = 8 * 1024 * 1024;
/// auto 模式下最多试几家：4xx 也换家，但必须封顶，否则一轮请求可能串遍所有 provider。
constexpr int kMaxAutoAttempts = 4;
/// 客户端没写 max_tokens 时，为输出预留多少 token 额度。结算时会按实际用量退还。
constexpr std::size_t kDefaultOutputReserve = 256;
/// 用来解析 usage 的滚动尾窗口：SSE 的 usage 帧在最后，只需留最后一小段。
constexpr std::size_t kUsageTailMax = 4096;

std::string error_json(std::string_view message, std::string_view type) {
    return fmt::format(R"({{"error":{{"message":"{}","type":"{}"}}}})",
                       json_escape(message), json_escape(type));
}

std::string bad_request(std::string_view message) {
    return error_json(message, "invalid_request_error");
}

std::string proxy_error(std::string_view message) {
    return error_json(message, "proxy_error");
}

/// 大小写不敏感前缀匹配（HTTP 头的 scheme 是大小写不敏感的）。
bool starts_with_ci(std::string_view text, std::string_view prefix) {
    if (text.size() < prefix.size()) return false;
    for (std::size_t i = 0; i < prefix.size(); ++i) {
        const char a = static_cast<char>(std::tolower(static_cast<unsigned char>(text[i])));
        const char b = static_cast<char>(std::tolower(static_cast<unsigned char>(prefix[i])));
        if (a != b) return false;
    }
    return true;
}

/// 定长比较：避免按字节早退泄露 token 前缀信息。
bool token_equal(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    unsigned char diff = 0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        diff |= static_cast<unsigned char>(a[i] ^ b[i]);
    }
    return diff == 0;
}

/// 极简 query 参数提取：只按 & 和 = 切，不做表单解码。
std::string_view query_param(std::string_view query, std::string_view key) {
    std::size_t pos = 0;
    while (pos <= query.size()) {
        std::size_t amp = query.find('&', pos);
        if (amp == std::string_view::npos) amp = query.size();
        const std::string_view part = query.substr(pos, amp - pos);
        const std::size_t eq        = part.find('=');
        const std::string_view k    = eq == std::string_view::npos ? part : part.substr(0, eq);
        if (k == key) {
            return eq == std::string_view::npos ? std::string_view{} : part.substr(eq + 1);
        }
        if (amp == query.size()) break;
        pos = amp + 1;
    }
    return {};
}

std::string url_decode(std::string_view s) {
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    std::string out;
    out.reserve(s.size());
    for (std::size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '+') {
            out.push_back(' ');
        } else if (c == '%' && i + 2 < s.size()) {
            const int hi = hex(s[i + 1]);
            const int lo = hex(s[i + 2]);
            if (hi >= 0 && lo >= 0) {
                out.push_back(static_cast<char>((hi << 4) | lo));
                i += 2;
            } else {
                out.push_back(c);
            }
        } else {
            out.push_back(c);
        }
    }
    return out;
}

long long parse_int64(std::string_view s, long long def) {
    if (s.empty()) return def;
    long long v = 0;
    std::size_t i = 0;
    bool neg = false;
    if (s[0] == '-') {
        neg = true;
        i = 1;
    }
    bool has = false;
    for (; i < s.size() && std::isdigit(static_cast<unsigned char>(s[i])); ++i) {
        v = v * 10 + (s[i] - '0');
        has = true;
        if (v > 1000000000000LL) break;
    }
    if (!has) return def;
    return neg ? -v : v;
}

/// 把 ?range=24h|7d|30d|90d|365d|all 或 ?days=N 解析成内部窗口。
/// 返回：0 = 全部，1 = 24 小时，>=2 = 最近 N 个自然日。
int parse_history_days(const HttpRequest& request) {
    const std::string_view q     = request.query();
    const std::string_view range = query_param(q, "range");
    if (!range.empty()) {
        if (range == "all") return 0;
        if (range == "24h" || range == "1d") return 1;
        long long n    = 0;
        bool digits    = false;
        std::size_t i  = 0;
        for (; i < range.size() && std::isdigit(static_cast<unsigned char>(range[i])); ++i) {
            n = n * 10 + (range[i] - '0');
            digits = true;
            if (n > 36500) break;
        }
        if (digits) {
            if (i < range.size() && range[i] == 'd') {
                if (n <= 0) return 0;
                if (n > 36500) n = 36500;
                return static_cast<int>(n);
            }
            if (i < range.size() && range[i] == 'h') {
                if (n <= 24) return 1;
                const long long d = (n + 23) / 24;
                return static_cast<int>(d > 36500 ? 36500 : d);
            }
        }
    }
    const std::string_view days_v = query_param(q, "days");
    if (!days_v.empty()) {
        long long v = parse_int64(days_v, 30);
        if (v <= 0) return 0;
        if (v > 36500) v = 36500;
        return static_cast<int>(v);
    }
    return 30;
}

std::string range_label(int days) {
    if (days == 0) return "all";
    if (days == 1) return "24h";
    return std::to_string(days) + "d";
}

/// 值得换下一家重试的状态；其余 4xx 是客户端问题，换谁都没用。
bool retryable_status(int status) {
    if (status == 0) return true;
    if (status == 401 || status == 403 || status == 408 || status == 429) return true;
    return status >= 500;
}

/// 一次 chat 请求的完整生命周期：按顺序尝试候选上游，首个 token 之前失败就换下一家。
/// 请求体里有没有 "stream":true。缺省按非流式处理（OpenAI 默认即非流式）。
bool body_wants_stream(std::string_view body) {
    const std::string needle = "\"stream\"";
    std::size_t pos = body.find(needle);
    while (pos != std::string_view::npos) {
        std::size_t i = pos + needle.size();
        while (i < body.size() && (body[i] == ' ' || body[i] == '\t' ||
                                  body[i] == '\n' || body[i] == '\r')) ++i;
        if (i < body.size() && body[i] == ':') {
            ++i;
            while (i < body.size() && (body[i] == ' ' || body[i] == '\t' ||
                                       body[i] == '\n' || body[i] == '\r')) ++i;
            if (body.compare(i, 4, "true") == 0) return true;
            if (body.compare(i, 5, "false") == 0) return false;
        }
        pos = body.find(needle, pos + 1);
    }
    return false;
}

/// 上游用 SSE 回、而客户端要 JSON 时：把分片拼成一个 OpenAI 兼容响应。
/// 有些免费端点无视 stream=false 直接吐 SSE，客户端拿到的却是 SSE 原文，
/// 这里把它们聚合回 {"choices":[{"message":{"content":...}}]} 的标准形状。
std::string aggregate_sse_to_json(const std::string& body, const std::string& model) {
    std::string content;
    std::string role = "assistant";
    std::string finish_reason;
    long prompt_tokens = 0, completion_tokens = 0;

    std::size_t pos = 0;
    while (pos <= body.size()) {
        std::size_t eol = body.find('\n', pos);
        std::string_view line(body);
        line = line.substr(pos, (eol == std::string::npos ? body.size() : eol) - pos);
        pos = (eol == std::string::npos) ? body.size() + 1 : eol + 1;
        if (!line.empty() && line.back() == '\r') line.remove_suffix(1);
        if (line.rfind("data:", 0) != 0) continue;

        std::string_view payload = line.substr(5);
        while (!payload.empty() && payload.front() == ' ') payload.remove_prefix(1);
        if (payload.empty()) continue;
        if (payload == "[DONE]") break;

        const std::string frame(payload);
        std::string piece;
        if (json_find_string(frame, "content", piece)) content += piece;
        std::string r;
        if (json_find_string(frame, "role", r) && !r.empty()) role = r;
        std::string fr;
        if (json_find_string(frame, "finish_reason", fr) && !fr.empty()) finish_reason = fr;
        long v = 0;
        if (json_find_int(frame, "prompt_tokens", v)) prompt_tokens = v;
        if (json_find_int(frame, "completion_tokens", v)) completion_tokens = v;
    }

    const long long created = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();

    // 这里手工拼 JSON：fmt 的格式串里 "{{" / "}}" 转义太容易写错，
    // 而这段 JSON 的结构固定，用拼接反而更稳。
    std::string json;
    json.reserve(content.size() + 320);
    json += "{\"id\":\"chatcmpl-";
    json += std::to_string(created);
    json += "\",\"object\":\"chat.completion\",\"created\":";
    json += std::to_string(created);
    json += ",\"model\":\"";
    json += json_escape(model);
    json += "\",\"choices\":[{\"index\":0,\"message\":{\"role\":\"";
    json += json_escape(role);
    json += "\",\"content\":\"";
    json += json_escape(content);
    json += "\"},\"finish_reason\":\"";
    json += json_escape(finish_reason.empty() ? std::string("stop") : finish_reason);
    json += "\"}],\"usage\":{\"prompt_tokens\":";
    json += std::to_string(prompt_tokens);
    json += ",\"completion_tokens\":";
    json += std::to_string(completion_tokens);
    json += ",\"total_tokens\":";
    json += std::to_string(prompt_tokens + completion_tokens);
    json += "}}";
    return json;
}

class ChatDispatch : public std::enable_shared_from_this<ChatDispatch> {
public:
    ChatDispatch(std::shared_ptr<UpstreamEngine> upstream,
                 std::shared_ptr<Router> router,
                 Metrics& metrics,
                 std::vector<Candidate> candidates,
                 std::string body,
                 std::string requested_model,
                 bool auto_mode,
                 std::size_t prompt_est,
                 std::size_t output_reserve,
                 std::shared_ptr<Response> response,
                 std::shared_ptr<HistorySink> history)
        : upstream_(std::move(upstream)),
          router_(std::move(router)),
          metrics_(metrics),
          candidates_(std::move(candidates)),
          body_(std::move(body)),
          requested_model_(std::move(requested_model)),
          auto_mode_(auto_mode),
          response_(std::move(response)),
          prompt_est_(prompt_est),
          output_reserve_(output_reserve),
          history_(std::move(history)) {
        client_stream_ = body_wants_stream(body_);
    }

    void start() {
        // 背压与断连都要反馈到上游，回调用 weak_ptr 捕获以避免和 response_ 形成引用环。
        std::weak_ptr<ChatDispatch> weak = shared_from_this();

        response_->set_on_backpressure([weak](bool paused) {
            if (auto self = weak.lock()) self->set_upstream_paused(paused);
        });
        response_->set_on_closed([weak] {
            if (auto self = weak.lock()) self->on_client_gone();
        });

        try_next();
    }

private:
    void set_upstream_paused(bool paused) {
        if (current_upstream_id_ == 0) return;
        upstream_->pause(current_upstream_id_, paused);
        LOG_DEBUG("下游积压，{}上游 {}", paused ? "暂停" : "恢复",
                  current_.provider_name);
    }

    /// 客户端提前断开：把还在跑的上游请求掐掉，否则会白烧额度直到上游自己写完。
    void on_client_gone() {
        if (current_upstream_id_ != 0) {
            LOG_DEBUG("客户端已断开，取消上游 {}", current_.provider_name);
            upstream_->cancel(current_upstream_id_);
        }
        finish_usage(committed_);
        record_history(committed_, committed_ ? 200 : 0);
    }

    void try_next() {
        if (response_->closed()) return;

        const bool exhausted = index_ >= candidates_.size() ||
                               (auto_mode_ && attempts_ >= kMaxAutoAttempts);

        if (exhausted) {
            finish_usage(committed_);   // 防御：正常路径每次尝试结束都已结算
            record_history(committed_, committed_ ? 200 : last_error_status_);
            if (!committed_) {
                LOG_WARN("候选上游耗尽，共尝试 {} 次", attempts_);
                metrics_.note_end(false);
                if (last_error_status_ != 0) {
                    // 手上已有上游的真实错误，比笼统的 502 更有用。
                    response_->send_json(last_error_status_, last_error_body_);
                } else {
                    response_->send_json(502, proxy_error("所有候选上游都不可用"));
                }
            } else {
                // 已经向下游输出过内容，只能收尾（note_end 已在 commit 分支记过）。
                response_->end_chunked();
            }
            return;
        }

        current_         = candidates_[index_++];
        const int seq    = ++seq_;
        ++attempts_;

        committed_     = false;
        pending_error_ = false;
        pending_status_ = 0;
        pending_ct_.clear();
        error_buffer_.clear();
        buffer_truncated_ = false;
        buffering_        = false;
        buffered_body_.clear();
        buffered_ct_.clear();
        buffered_status_ = 0;
        started_       = Clock::now();

        router_->note_quota_consumed(current_);

        // token 额度同样要先占住：否则几十个并发请求会同时看到"还剩很多"，
        // 一起冲过 tpm 上限。真实用量在请求结束时就地结算。
        reserved_tokens_ = router_->reserve_tokens(
            current_, static_cast<long long>(prompt_est_ + output_reserve_));
        reserved_active_  = true;
        written_bytes_    = 0;
        usage_tail_.clear();

        std::string body = body_;
        if (current_.model != requested_model_) {
            json_replace_top_string(body, "model", current_.model);
        }

        UpstreamRequest request;
        request.url   = current_.base_url + "/chat/completions";
        request.body  = std::move(body);
        request.proxy = current_.proxy;

        request.headers.emplace_back("Content-Type", "application/json");
        request.headers.emplace_back("Accept", "text/event-stream");
        // 明确要求不压缩：SSE 一旦被 gzip 包住，中间层就会缓冲，首字延迟明显变差。
        request.headers.emplace_back("Accept-Encoding", "identity");
        if (!current_.api_key.empty()) {
            request.headers.emplace_back("Authorization", "Bearer " + current_.api_key);
        }

        LOG_DEBUG("尝试 {}/{} {} model={}", attempts_, candidates_.size(),
                  current_.provider_name, current_.model);

        // 回调必须强引用分发器本身：start() 返回后没有别人持有它，
        // 弱引用会在第一个回调到来前就失效。回调链走完自然释放。
        std::shared_ptr<ChatDispatch> self_ref = shared_from_this();
        auto callbacks = std::make_shared<UpstreamCallbacks>();

        callbacks->on_begin = [self_ref, seq](int status, std::string content_type) {
            if (seq != self_ref->seq_) return;

            if (status >= 200 && status < 300) {
                // 只有真 SSE 才需要边收边转；普通 JSON 先攒完整，回 Content-Length，
                // 这样下游连接才能 keep-alive 复用（README M3.5）。
                if (content_type.find("text/event-stream") != std::string::npos &&
                    self_ref->client_stream_) {
                    self_ref->commit_stream(status, std::move(content_type));
                } else {
                    self_ref->begin_buffered(status, std::move(content_type));
                }
            } else {
                // 错误响应：先不提交下游，攒下正文再决定重试还是原样返回。
                self_ref->pending_error_  = true;
                self_ref->pending_status_ = status;
                self_ref->pending_ct_     = std::move(content_type);
            }
        };

        callbacks->on_chunk = [self_ref, seq](std::string chunk) {
            if (seq != self_ref->seq_) return;

            if (self_ref->committed_) {
                if (self_ref->buffering_) {
                    self_ref->buffered_body_ += chunk;
                    self_ref->written_bytes_ += chunk.size();
                    self_ref->append_usage_tail(chunk);
                    self_ref->append_usage_tail(chunk);
                    // 超大响应不值得一直攒在内存里，改成边收边转（代价是这条连接不复用）。
                    if (self_ref->buffered_body_.size() > kMaxBufferedResponse) {
                        self_ref->flush_buffered_as_stream();
                    }
                } else {
                    self_ref->response_->write_chunk(chunk);
                    self_ref->written_bytes_ += chunk.size();
                    self_ref->append_usage_tail(chunk);
                    self_ref->note_done_marker(chunk);
                }
            } else if (self_ref->pending_error_) {
                if (self_ref->error_buffer_.size() + chunk.size() <= kMaxErrorBody) {
                    self_ref->error_buffer_ += chunk;
                } else {
                    self_ref->buffer_truncated_ = true;
                }
            }
        };

        callbacks->on_end = [self_ref, seq](bool curl_ok, int status, std::string error) {
            if (seq != self_ref->seq_) return;
            self_ref->on_attempt_end(curl_ok, status, std::move(error));
        };

        current_upstream_id_ = upstream_->submit(std::move(request), std::move(callbacks));
    }

    /// 记录上游有没有发过 "data: [DONE]"，标记被拆到两个 chunk 里也能识别。
    void note_done_marker(const std::string& chunk) {
        if (saw_done_) return;
        if (chunk.find("[DONE]") != std::string::npos) {
            saw_done_ = true;
            return;
        }
        constexpr std::size_t kKeep = 16;
        done_tail_ += chunk;
        if (done_tail_.size() > kKeep) {
            done_tail_.erase(0, done_tail_.size() - kKeep);
        }
        if (done_tail_.find("[DONE]") != std::string::npos) saw_done_ = true;
    }

    void commit_stream(int status, std::string content_type) {
        if (response_->closed()) return;
        committed_ = true;
        if (first_byte_ms_ == 0) first_byte_ms_ = elapsed_ms();
        if (content_type.empty()) content_type = "text/event-stream; charset=utf-8";
        sse_stream_ = content_type.find("text/event-stream") != std::string::npos;
        response_->begin_chunked(status, content_type);
    }

    /// 非 SSE 的 2xx：先整段收下来，等收完再用 Content-Length 一次写出，
    /// 这样下游可以复用连接；超过上限再退化回流式，避免大响应占满内存。
    void begin_buffered(int status, std::string content_type) {
        if (response_->closed()) return;
        committed_      = true;
        buffering_      = true;
        buffered_status_ = status;
        buffered_ct_     = content_type.empty() ? "application/json; charset=utf-8"
                                                : std::move(content_type);
        if (first_byte_ms_ == 0) first_byte_ms_ = elapsed_ms();
    }

    /// 缓冲途中超过上限：把已经收下的部分先按 chunked 发出去，后面继续透传。
    void flush_buffered_as_stream() {
        if (!buffering_) return;
        buffering_ = false;
        sse_stream_ = buffered_ct_.find("text/event-stream") != std::string::npos;
        response_->begin_chunked(buffered_status_, buffered_ct_);
        if (!buffered_body_.empty()) response_->write_chunk(buffered_body_);
        buffered_body_.clear();
    }

    void on_attempt_end(bool curl_ok, int status, std::string error) {
        if (status < 0) {
            // 我们自己掐掉的（客户端断开），不是上游的故障，别记它的失败。
            finish_usage(committed_);
            record_history(committed_, committed_ ? 200 : 0);
            metrics_.note_end(false);
            return;
        }

        if (response_->closed()) {
            // 客户端自己断了，这次请求不算成功；token 按已经写出去的部分结算。
            finish_usage(committed_);
            record_history(committed_, committed_ ? 200 : 0);
            metrics_.note_end(false);
            return;
        }

        if (buffering_) {
            const int effective = status > 0 ? status : buffered_status_;
            finish_usage(true);
            record_history(curl_ok, effective);
            if (curl_ok) {
                note_success();
                track_attempt(effective, true);
                metrics_.note_end(true);
                if (buffered_ct_.find("text/event-stream") != std::string::npos) {
                    // 客户端要 JSON，上游却回的 SSE：聚合后再回，形状才对得上。
                    response_->send_json(buffered_status_,
                                         aggregate_sse_to_json(buffered_body_, requested_model_));
                } else {
                    response_->send_raw(buffered_status_, buffered_ct_, std::move(buffered_body_));
                }
            } else {
                router_->note_failure(current_, 0, true);
                track_attempt(0, false);
                metrics_.note_end(false);
                LOG_WARN("{} 响应中断：{}", current_.provider_name, error);
                // 还没往下游发过任何字节，可以如实回 502，而不是把半截 JSON 当成 200。
                response_->send_json(502, proxy_error("上游响应中断"));
            }
            buffering_ = false;
            return;
        }

        if (committed_) {
            finish_usage(true);
            record_history(curl_ok, status > 0 ? status : 200);
            if (curl_ok) {
                note_success();
                track_attempt(status > 0 ? status : 200, true);
                metrics_.note_end(true);
            } else {
                router_->note_failure(current_, 0, true);
                track_attempt(0, false);
                metrics_.note_end(false);
                LOG_WARN("{} 流式传输中断：{}", current_.provider_name, error);
            }
            if (curl_ok && sse_stream_ && !saw_done_) {
                // 上游没收尾帧时补一个：OpenAI 兼容协议以 "data: [DONE]" 结束流，
                // 没有它客户端只能等连接断开才知道流结束了。
                response_->write_chunk("data: [DONE]\n\n");
            }
            response_->end_chunked();
            return;
        }

        if (!curl_ok) {
            finish_usage(false);
            router_->note_failure(current_, 0, true);
            track_attempt(0, false);
            LOG_WARN("{} 连接失败：{}，换下一家", current_.provider_name, error);
            try_next();
            return;
        }

        if (pending_error_) {
            finish_usage(false);
            const int effective = pending_status_ > 0 ? pending_status_ : status;

            if (retryable_status(effective)) {
                router_->note_failure(current_, effective, false);
                track_attempt(effective, false);
                // 留着最后一次真实状态：全都试完时直接把上游的错误码透传出去，
                // 比笼统的 502 有用（客户端能区分是限流还是服务端挂了）。
                last_error_status_ = effective;
                last_error_body_   = error_buffer_;
                LOG_WARN("{} 返回 HTTP {}，换下一家", current_.provider_name, effective);
                try_next();
                return;
            }

            if (auto_mode_) {
                // auto 模式下客户端没指定模型，"这家不认"很可能是 provider 差异而非请求本身有问题，
                // 记下错误继续找下一家；次数由 kMaxAutoAttempts 封顶。
                router_->note_failure(current_, effective, false);
                track_attempt(effective, false);
                last_error_status_ = effective;
                last_error_body_   = error_buffer_;
                LOG_WARN("auto: {} 返回 HTTP {}，换下一家", current_.provider_name, effective);
                try_next();
                return;
            }

            // 指定了模型的客户端错误，原样透传，换谁都没意义。
            track_attempt(effective, false);
            metrics_.note_end(false);
            record_history(false, effective);
            response_->send_json(effective, error_buffer_);
            return;
        }

        // 上游 2xx 但没有任何正文（例如 204）。
        finish_usage(false);
        note_success();
        track_attempt(status > 0 ? status : 200, true);
        metrics_.note_end(true);
        record_history(true, status > 0 ? status : 200);
        response_->send_json(status > 0 ? status : 200, "");
    }

    long elapsed_ms() const {
        return static_cast<long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                     Clock::now() - started_)
                                     .count());
    }

    void track_attempt(int status, bool ok) {
        metrics_.note_attempt(current_.provider_name, current_.model, status, elapsed_ms(), ok);
    }

    void note_success() {
        const auto ttfb = std::chrono::duration_cast<std::chrono::milliseconds>(
            Clock::now() - started_);
        router_->note_success(current_, ttfb);
    }

    /// SSE 尾部只保留最后几 KB：usage 帧一定在流的末尾，前面的大段 delta 不必留。
    void append_usage_tail(const std::string& chunk) {
        usage_tail_ += chunk;
        if (usage_tail_.size() > kUsageTailMax * 2) {
            usage_tail_.erase(0, usage_tail_.size() - kUsageTailMax);
        }
    }

    /// 结算这次尝试占用的 token 额度。
    /// committed_output 为 true 表示已经向下游输出过内容，按 usage 或字节折算算实际用量；
    /// 为 false 表示这条上游根本没成功（4xx/5xx、连不上），token 额度全额退还——
    /// 错响应几乎不消耗上游 token，扣着不放会让账号白白"少额度一分钟"。
    void finish_usage(bool committed_output) {
        if (!reserved_active_) return;
        reserved_active_ = false;

        if (!committed_output) {
            router_->settle_tokens(current_, reserved_tokens_, 0);
            return;
        }

        long prompt = 0, completion = 0;
        if (parse_usage_tokens(usage_tail_, prompt, completion)) {
            last_prompt_tokens_     = prompt;
            last_completion_tokens_ = completion;
            metrics_.note_tokens(prompt, completion);
            router_->settle_tokens(current_, reserved_tokens_, prompt + completion);
            return;
        }

        // 没有 usage（多数免费端点流式不带）：prompt 用估算，输出按写出的字节折算。
        completion = tokens_from_stream_bytes(written_bytes_);
        const long prompt_final = static_cast<long>(prompt_est_);
        last_prompt_tokens_     = prompt_final;
        last_completion_tokens_ = completion;
        metrics_.note_tokens(prompt_final, completion);
        router_->settle_tokens(current_, reserved_tokens_, prompt_final + completion);
    }

    /// 一次客户端请求只记一行：最终落在哪家、实际用了哪个模型、成功与否。
    /// 中途换家的尝试不单独记，否则统计里的"请求数"会比客户端实际请求多。
    void record_history(bool ok, int status) {
        if (history_done_ || !history_) return;
        history_done_ = true;
        if (current_.provider_name.empty() || current_.model.empty()) return;

        HistoryRow row;
        row.ts                = static_cast<long long>(std::time(nullptr));
        row.provider          = current_.provider_name;
        row.model             = current_.model;
        row.status            = status;
        row.ok                = ok;
        row.ttfb_ms           = static_cast<int>(first_byte_ms_);
        row.prompt_tokens     = last_prompt_tokens_;
        row.completion_tokens = last_completion_tokens_;
        row.source            = "live";
        history_->push(std::move(row));
    }

    std::shared_ptr<UpstreamEngine> upstream_;
    /// 持有 shared_ptr 而不是引用：热重载换掉 Router 时，
    /// 这条请求继续在旧 Router 上结算，不会悬空。
    std::shared_ptr<Router>         router_;
    Metrics&                        metrics_;
    std::vector<Candidate>          candidates_;
    std::size_t                     index_ = 0;
    int                             seq_   = 0;
    int                             attempts_ = 0;

    Candidate           current_;
    bool                committed_        = false;
    /// 客户端要的是流式吗？不要的话上游即使回 SSE 也要聚合回 JSON。
    bool                client_stream_    = false;
    /// 当前应答是不是 SSE 流：决定流结束时要不要补 [DONE] 收尾帧。
    bool                sse_stream_       = false;
    /// 上游是不是已经自己发过 "data: [DONE]"，发过就不再补。
    bool                saw_done_         = false;
    /// 流末尾的一小段尾巴，用来识别被拆到两个 chunk 里的 [DONE]。
    std::string         done_tail_;
    /// 2xx 但不是 SSE：正文先攒进 buffered_body_，收完再一次性写出。
    bool                buffering_        = false;
    int                 buffered_status_  = 0;
    std::string         buffered_ct_;
    std::string         buffered_body_;
    bool                pending_error_    = false;
    int                 pending_status_   = 0;
    bool                buffer_truncated_ = false;
    std::string         pending_ct_;
    std::string         error_buffer_;
    int                 last_error_status_ = 0;
    std::string         last_error_body_;
    std::string         body_;
    std::string         requested_model_;
    bool                auto_mode_        = false;
    std::shared_ptr<Response> response_;
    Clock::time_point   started_{};

    std::size_t         prompt_est_     = 0;
    std::size_t         output_reserve_ = kDefaultOutputReserve;
    long long           reserved_tokens_ = 0;
    bool                reserved_active_ = false;
    std::size_t         written_bytes_   = 0;
    std::string         usage_tail_;
    unsigned long long  current_upstream_id_ = 0;

    std::shared_ptr<HistorySink> history_;
    bool                history_done_      = false;
    long                first_byte_ms_     = 0;
    long long           last_prompt_tokens_     = 0;
    long long           last_completion_tokens_ = 0;
};

} // namespace

std::shared_ptr<Agent::Runtime> Agent::make_runtime(AppConfig config) {
    auto runtime    = std::make_shared<Runtime>();
    // Router 内部持有 const AppConfig&，所以配置必须由 Runtime 一起管住生命周期。
    runtime->config = std::make_shared<const AppConfig>(std::move(config));
    runtime->router = std::make_shared<Router>(*runtime->config);
    return runtime;
}

Agent::Agent(asio::io_context& io, std::filesystem::path config_path, AppConfig config)
    : io_(io), runtime_(make_runtime(std::move(config))),
      config_path_(std::move(config_path)), flush_timer_(io_), reload_timer_(io_),
      catalog_timer_(io_) {
    upstream_ = std::make_shared<UpstreamEngine>(io_);
    upstream_->start();

    if (runtime_->config->server.state_db.empty()) {
        LOG_INFO("未配置状态库，路由状态只保存在内存");
        watch_config();
        return;
    }

    std::string err;
    if (!store_.open(runtime_->config->server.state_db, err)) {
        LOG_WARN("状态库打开失败，降级为纯内存：{}", err);
        watch_config();
        return;
    }

    std::string payload;
    std::string load_err;
    if (store_.load(payload, load_err)) {
        const std::size_t restored = runtime_->router->restore_state(payload);
        LOG_INFO("状态库已恢复 {} 条密钥记录（{}）", restored,
                 runtime_->config->server.state_db);
    } else if (!load_err.empty()) {
        LOG_WARN("状态库读取失败：{}", load_err);
    }

    runtime_->router->clear_dirty();
    persist_enabled_ = true;
    history_         = std::make_shared<HistorySink>();
    schedule_flush();
    watch_config();
}

// ---------------------------------------------------------------------------
// 配置热重载
// ---------------------------------------------------------------------------
void Agent::watch_config() {
    sync_catalog_schedule();

    if (config_path_.empty()) return;

    std::error_code ec;
    const auto      mtime = std::filesystem::last_write_time(config_path_, ec);
    if (!ec) {
        config_mtime_ = mtime;
        config_size_  = std::filesystem::file_size(config_path_, ec);
        if (ec) config_size_ = 0;
    }

    // 2 秒轮询文件时间戳：Windows/Linux 一套代码，不依赖 inotify；
    // 编辑器"写临时文件再改名"的保存方式也能发现（大小一起比对）。
    reload_timer_.expires_after(std::chrono::seconds(2));
    reload_timer_.async_wait([this](const asio::error_code& ec) {
        if (ec || shut_down_) return;
        check_config_mtime();
        watch_config();
    });
}

// ---------------------------------------------------------------------------
// 模型目录自动发现
// ---------------------------------------------------------------------------
void Agent::sync_catalog_schedule() {
    const ServerConfig& server = runtime_->config->server;

    if (!server.discover_models || shut_down_) {
        if (catalog_armed_) {
            catalog_timer_.cancel();
            catalog_armed_ = false;
        }
        return;
    }
    if (catalog_armed_) return;

    catalog_armed_ = true;
    // 启动后先等 5 秒，别和第一波客户端请求抢网络。
    const int delay = catalog_first_ ? 5 : server.discover_interval;
    catalog_first_   = false;

    catalog_timer_.expires_after(std::chrono::seconds(delay));
    catalog_timer_.async_wait([this](const asio::error_code& ec) {
        catalog_armed_ = false;
        if (ec || shut_down_) return;
        run_catalog_once();
        sync_catalog_schedule();   // 下一轮
    });
}

void Agent::run_catalog_once() {
    if (catalog_running_) return;   // 上一轮还没回来，跳过这一拍
    catalog_running_ = true;

    // 配置是不可变对象，抓一份 shared_ptr 给线程，避免和热重载抢 runtime_。
    auto config = runtime_->config;

    if (catalog_thread_.joinable()) catalog_thread_.join();

    catalog_thread_ = std::thread([this, config] {
        std::map<std::string, std::vector<std::string>> found;

        for (const ProviderConfig& provider : config->providers) {
            if (catalog_stop_.load()) return;

            std::string key = provider.api_key;
            if (key.empty() && !provider.api_keys.empty()) key = provider.api_keys.front();
            const std::string proxy = effective_proxy(config->server, provider);

            ModelCatalog catalog =
                fetch_model_catalog(provider.base_url, key, proxy, 5000, 15000);
            if (catalog.ok) {
                found[provider.name] = std::move(catalog.models);
            } else {
                LOG_WARN("模型目录拉取失败 {}：{}", provider.name, catalog.error);
            }
        }

        if (catalog_stop_.load()) return;
        asio::post(io_, [this, f = std::move(found)]() mutable {
            catalog_running_ = false;
            apply_catalog(std::move(f));
        });
    });
}

void Agent::apply_catalog(std::map<std::string, std::vector<std::string>> found) {
    if (shut_down_) return;

    // 基于"当前"配置合并，而不是拉取时的旧配置：期间可能已经热重载过。
    AppConfig merged = *runtime_->config;
    bool      changed = false;

    for (ProviderConfig& provider : merged.providers) {
        auto it = found.find(provider.name);
        if (it == found.end()) continue;

        std::vector<std::string> added;
        for (const std::string& model : it->second) {
            if (model.empty()) continue;
            if (std::find(provider.models.begin(), provider.models.end(), model) !=
                provider.models.end()) {
                continue;
            }
            provider.models.push_back(model);
            added.push_back(model);
            changed = true;
        }

        if (added.empty()) continue;

        // 日志别太长：最多列 4 个，多的给数字。
        std::string names;
        for (std::size_t i = 0; i < added.size() && i < 4; ++i) {
            if (!names.empty()) names += ", ";
            names += added[i];
        }
        if (added.size() > 4) names += fmt::format(" …共 {} 个", added.size());
        LOG_INFO("{} 自动发现新模型 {} 个：{}", provider.name, added.size(), names);
    }

    if (!changed) return;

    auto next = make_runtime(std::move(merged));
    next->router->restore_state(runtime_->router->serialize_state());
    flush_state();   // 旧路由器上未落盘的变化先写掉
    runtime_ = next;
}

void Agent::check_config_mtime() {    std::error_code ec;
    const auto      mtime = std::filesystem::last_write_time(config_path_, ec);
    if (ec) return;   // 文件正在被改写/暂时挪走，等下一轮
    const std::uintmax_t size = std::filesystem::file_size(config_path_, ec);
    if (ec) return;

    if (mtime == config_mtime_ && size == config_size_) return;

    config_mtime_ = mtime;
    config_size_  = size;
    reload_config();
}

bool Agent::reload_config() {
    if (config_path_.empty()) {
        LOG_WARN("没有配置文件路径，无法热重载");
        return false;
    }

    AppConfig   fresh;
    std::string err;
    if (!load_config(config_path_, fresh, err)) {
        // 解析失败保留旧配置：正在服务的进程不能因为一次手滑就停摆。
        LOG_WARN("配置重载失败，保留原配置：{}", err);
        return false;
    }

    auto next = make_runtime(std::move(fresh));

    // 冷却、配额窗口、被停用的密钥按 provider 名 + 密钥指纹接到新路由器上；
    // 新配置里已经删掉的 provider 自然丢掉。
    const std::size_t migrated =
        next->router->restore_state(runtime_->router->serialize_state());

    const AppConfig& new_server = *next->config;
    const AppConfig& old_server = *runtime_->config;

    if (new_server.server.bind != old_server.server.bind ||
        new_server.server.port != old_server.server.port) {
        LOG_WARN("bind/port 已改动，但热重载不换监听地址（仍是 {}:{}），需要重启",
                 old_server.server.bind, old_server.server.port);
    }
    if (new_server.server.state_db != old_server.server.state_db) {
        LOG_WARN("state_db 已改动，但热重载不会重开状态库，需要重启");
    }

    LOG_INFO("配置已热重载：{} 个 provider（迁移 {} 条密钥状态）", new_server.providers.size(),
             migrated);
    if (old_server.server.api_token != new_server.server.api_token) {
        LOG_INFO("入口鉴权：{}", new_server.server.api_token.empty() ? "已关闭" : "已更新");
    }

    // 旧路由器上还没落盘的变化先写掉（迁移已经带过去了，这里只是别让库里落后）。
    flush_state();

    runtime_ = next;

    // 新配置可能改了 discover 开关或间隔：把手上的定时器重排一次。
    catalog_armed_ = false;
    catalog_first_ = false;
    catalog_timer_.cancel();
    sync_catalog_schedule();
    return true;
}

Agent::~Agent() { shutdown(); }

void Agent::shutdown() {
    if (shut_down_) return;
    shut_down_ = true;

    flush_timer_.cancel();
    reload_timer_.cancel();

    // 目录线程可能正卡在一次 HTTP 请求里，先置停止位再 join。
    catalog_stop_ = true;
    catalog_timer_.cancel();
    if (catalog_thread_.joinable()) catalog_thread_.join();

    // 退出前最后写一次，否则关得太快会丢掉最后一秒的变化。
    flush_state();
    store_.close();

    if (upstream_) upstream_->stop();
}

void Agent::schedule_flush() {
    if (!persist_enabled_ || shut_down_) return;

    flush_timer_.expires_after(std::chrono::seconds(1));
    flush_timer_.async_wait([this](const asio::error_code& ec) {
        if (ec) return;   // 被 cancel
        flush_state();
        schedule_flush();
    });
}

void Agent::flush_history() {
    if (!history_ || !persist_enabled_) return;

    std::vector<HistoryRow> rows = history_->drain();
    if (rows.empty()) return;

    std::string err;
    if (!store_.append_history(rows, err)) {
        LOG_WARN("调用历史写库失败（{} 条）：{}", rows.size(), err);
    }
}

void Agent::flush_state() {
    flush_history();
    if (!persist_enabled_) return;

    const auto& router = runtime_->router;
    if (!router->dirty()) return;

    std::string err;
    if (!store_.save(router->serialize_state(), err)) {
        LOG_WARN("状态落盘失败：{}", err);
        return;
    }
    router->clear_dirty();
}

void Agent::handle(const HttpRequest& request, std::shared_ptr<Response> response) {
    const std::string_view path = request.path();
    // 整条请求用同一份配置快照：这期间即使发生热重载，行为也是一致的。
    const auto rt = runtime_;

    if (path == "/healthz") {
        handle_health(std::move(response));
        return;
    }

    // 配了 api_token 就要求鉴权。只有 /healthz 豁免（给探活/守护脚本用）；
    // 其余全部路径（含 / 与 /api/stats）都要 token，免得本机任意进程顺手读到状态。
    if (!rt->config->server.api_token.empty()) {
        std::string_view provided;
        const std::string_view auth = request.header("authorization");
        if (starts_with_ci(auth, "Bearer ")) {
            provided = auth.substr(7);
        } else {
            provided = request.header("x-api-key");
        }

        if (provided.empty() || !token_equal(provided, rt->config->server.api_token)) {
            response->send_json(401,
                                error_json("缺少或错误的 API token（Authorization: Bearer <token>）",
                                           "invalid_api_key"));
            return;
        }
    }
    if (path == "/api/stats") {
        if (request.method != "GET") {
            response->send_json(405, bad_request("只支持 GET"));
            return;
        }
        handle_stats(request, std::move(response));
        return;
    }
    if (path == "/api/history") {
        if (request.method != "GET") {
            response->send_json(405, bad_request("只支持 GET"));
            return;
        }
        handle_history(request, std::move(response));
        return;
    }
    if (path == "/api/history/records") {
        if (request.method != "GET") {
            response->send_json(405, bad_request("只支持 GET"));
            return;
        }
        handle_history_records(request, std::move(response));
        return;
    }
    if (path == "/v1/models") {
        if (request.method != "GET") {
            response->send_json(405, bad_request("只支持 GET"));
            return;
        }
        handle_models(std::move(response));
        return;
    }
    if (path == "/v1/chat/completions") {
        if (request.method != "POST") {
            response->send_json(405, bad_request("只支持 POST"));
            return;
        }
        handle_chat(request, std::move(response));
        return;
    }
    if (path == "/") {
        response->send_json(
            200,
            fmt::format(
                R"({{"name":"SimpleLLMAPI","version":"{}","endpoints":["/v1/models","/v1/chat/completions","/api/stats","/api/history","/api/history/records","/healthz"]}})",
                SIMPLELLMAPI_VERSION));
        return;
    }

    response->send_json(404, bad_request(fmt::format("没有这个路径：{}", path)));
}

void Agent::handle_health(std::shared_ptr<Response> response) {
    response->send_json(
        200,
        fmt::format(R"({{"status":"ok","version":"{}","providers":{}}})",
                    SIMPLELLMAPI_VERSION, runtime_->config->providers.size()));
}

void Agent::handle_models(std::shared_ptr<Response> response) {
    const auto& config = *runtime_->config;
    std::string json;
    json.reserve(64 + config.providers.size() * 128);
    json += R"({"object":"list","data":[)";

    bool first = true;
    for (const ProviderConfig& provider : config.providers) {
        for (const std::string& model : provider.models) {
            if (!first) json += ",";
            first = false;
            json += fmt::format(R"({{"id":"{}","object":"model","owned_by":"{}"}})",
                                json_escape(model), json_escape(provider.name));
        }
    }

    json += "]}";
    response->send_json(200, std::move(json));
}

void Agent::handle_chat(const HttpRequest& request, std::shared_ptr<Response> response) {
    const auto  rt     = runtime_;
    const auto& config = *rt->config;

    std::string requested_model;
    if (!json_get_top_string(request.body, "model", requested_model)) {
        response->send_json(400, bad_request("请求体缺少字符串字段 model"));
        return;
    }

    // token 预检只看 prompt 段：输出预留是"先占后还"，
    // 拿它当过滤条件会把 tpm 小的账号一刀切成"永远没额度"。
    const std::size_t prompt_est     = estimate_prompt_tokens(request.body);
    const std::size_t output_reserve = estimate_output_tokens(request.body, kDefaultOutputReserve);

    std::vector<Candidate> candidates =
        rt->router->candidates_for(requested_model, prompt_est);
    if (candidates.empty()) {
        const bool is_auto = requested_model.empty() || requested_model == "auto";
        if (!is_auto) {
            // 区分"没这家模型"和"有但都在冷却/超配额"，前者是客户端拼错了。
            bool known = false;
            for (const ProviderConfig& provider : config.providers) {
                if (std::find(provider.models.begin(), provider.models.end(), requested_model) !=
                    provider.models.end()) {
                    known = true;
                    break;
                }
            }
            if (!known) {
                response->send_json(400, bad_request(fmt::format("未知模型：{}", requested_model)));
                return;
            }
        }
        response->send_json(
            503,
            proxy_error(fmt::format("当前没有可用上游：{}（全部在冷却或配额耗尽）",
                                    is_auto ? "auto" : requested_model)));
        return;
    }

    metrics_.note_request();

    auto dispatcher = std::make_shared<ChatDispatch>(
        upstream_, rt->router, metrics_, std::move(candidates), request.body, requested_model,
        requested_model.empty() || requested_model == "auto", prompt_est, output_reserve,
        std::move(response), history_);
    dispatcher->start();
}

void Agent::handle_history(const HttpRequest& request, std::shared_ptr<Response> response) {
    if (!store_.enabled()) {
        response->send_json(503, proxy_error("状态库未启用，没有调用历史可查"));
        return;
    }
    const int days         = parse_history_days(request);
    const std::string label = range_label(days);

    HistorySummary s;
    std::string err;
    if (!store_.history_query(days, s, err)) {
        response->send_json(500, proxy_error(fmt::format("读调用历史失败：{}", err)));
        return;
    }

    const bool tsv = request.query().find("format=tsv") != std::string_view::npos;

    if (tsv) {
        std::string out;
        out.reserve(512 + (s.hours.size() + s.days.size() + s.providers.size() + s.models.size()) * 96);

        out += "#meta\n";
        out += fmt::format("range\t{}\ndays\t{}\nrev\t{}\nfrom_ts\t{}\nto_ts\t{}\n", label, days,
                           s.rev, s.from_ts, s.to_ts);

        out += "#total\n";
        out += fmt::format(
            "requests\t{}\nok\t{}\nfail\t{}\nprompt_tokens\t{}\ncompletion_tokens\t{}\n"
            "tokens\t{}\navg_ttfb_ms\t{:.1f}\np50_ttfb_ms\t{:.1f}\np95_ttfb_ms\t{:.1f}\n"
            "active_providers\t{}\nactive_models\t{}\n",
            s.requests, s.ok, s.fail, s.prompt_tokens, s.completion_tokens, s.tokens,
            s.avg_ttfb_ms, s.p50_ttfb_ms, s.p95_ttfb_ms, s.active_providers, s.active_models);

        out += "#hourly\n";
        out += "hour_ts\trequests\tok\tfail\tprompt_tokens\tcompletion_tokens\ttokens\tavg_ttfb_ms\n";
        for (const HistoryHour& h : s.hours) {
            out += fmt::format("{}\t{}\t{}\t{}\t{}\t{}\t{}\t{:.1f}\n", h.hour_ts, h.requests, h.ok,
                               h.fail, h.prompt_tokens, h.completion_tokens, h.tokens,
                               h.avg_ttfb_ms);
        }

        out += "#daily\n";
        out += "date\trequests\tok\tfail\tprompt_tokens\tcompletion_tokens\ttokens\tavg_ttfb_ms\n";
        for (const HistoryDay& d : s.days) {
            out += fmt::format("{}\t{}\t{}\t{}\t{}\t{}\t{}\t{:.1f}\n", d.date, d.requests, d.ok,
                               d.fail, d.prompt_tokens, d.completion_tokens, d.tokens,
                               d.avg_ttfb_ms);
        }

        out += "#providers\n";
        out += "provider\trequests\tok\tfail\tprompt_tokens\tcompletion_tokens\ttokens\t"
               "avg_ttfb_ms\tp50_ttfb_ms\tp95_ttfb_ms\n";
        for (const HistoryGroup& g : s.providers) {
            out += fmt::format("{}\t{}\t{}\t{}\t{}\t{}\t{}\t{:.1f}\t{:.1f}\t{:.1f}\n", g.name,
                               g.requests, g.ok, g.fail, g.prompt_tokens, g.completion_tokens,
                               g.tokens, g.avg_ttfb_ms, g.p50_ttfb_ms, g.p95_ttfb_ms);
        }

        out += "#models\n";
        out += "model\trequests\tok\tfail\tprompt_tokens\tcompletion_tokens\ttokens\t"
               "avg_ttfb_ms\tp50_ttfb_ms\tp95_ttfb_ms\n";
        for (const HistoryGroup& g : s.models) {
            out += fmt::format("{}\t{}\t{}\t{}\t{}\t{}\t{}\t{:.1f}\t{:.1f}\t{:.1f}\n", g.name,
                               g.requests, g.ok, g.fail, g.prompt_tokens, g.completion_tokens,
                               g.tokens, g.avg_ttfb_ms, g.p50_ttfb_ms, g.p95_ttfb_ms);
        }

        out += "#latency\n";
        out += "lo_ms\thi_ms\tcount\n";
        for (int i = 0; i < kTtfbBuckets; ++i) {
            const int hi = i + 1 < kTtfbBuckets ? ttfb_bucket_upper(i) : 0;
            out += fmt::format("{}\t{}\t{}\n", ttfb_bucket_lower(i), hi, s.ttfb_hist[i]);
        }

        response->send_raw(200, "text/tab-separated-values; charset=utf-8", std::move(out));
        return;
    }

    std::string json;
    json.reserve(1024 + (s.hours.size() + s.days.size() + s.providers.size() + s.models.size()) * 160);
    json += fmt::format(
        R"({{"range":"{}","days":{},"rev":{},"from_ts":{},"to_ts":{},"total":{{"requests":{},"ok":{},"fail":{},"prompt_tokens":{},"completion_tokens":{},"tokens":{},"avg_ttfb_ms":{:.1f},"p50_ttfb_ms":{:.1f},"p95_ttfb_ms":{:.1f},"active_providers":{},"active_models":{}}},"hourly":[)",
        label, days, s.rev, s.from_ts, s.to_ts, s.requests, s.ok, s.fail, s.prompt_tokens,
        s.completion_tokens, s.tokens, s.avg_ttfb_ms, s.p50_ttfb_ms, s.p95_ttfb_ms,
        s.active_providers, s.active_models);
    for (std::size_t i = 0; i < s.hours.size(); ++i) {
        const HistoryHour& h = s.hours[i];
        if (i) json += ",";
        json += fmt::format(
            R"({{"hour":{},"requests":{},"ok":{},"fail":{},"prompt_tokens":{},"completion_tokens":{},"tokens":{},"avg_ttfb_ms":{:.1f}}})",
            h.hour_ts, h.requests, h.ok, h.fail, h.prompt_tokens, h.completion_tokens, h.tokens,
            h.avg_ttfb_ms);
    }
    json += R"(],"daily":[)";
    for (std::size_t i = 0; i < s.days.size(); ++i) {
        const HistoryDay& d = s.days[i];
        if (i) json += ",";
        json += fmt::format(
            R"({{"date":"{}","requests":{},"ok":{},"fail":{},"prompt_tokens":{},"completion_tokens":{},"tokens":{},"avg_ttfb_ms":{:.1f}}})",
            json_escape(d.date), d.requests, d.ok, d.fail, d.prompt_tokens, d.completion_tokens,
            d.tokens, d.avg_ttfb_ms);
    }
    auto append_group = [&](const HistoryGroup& g) {
        json += fmt::format(
            R"({{"name":"{}","requests":{},"ok":{},"fail":{},"prompt_tokens":{},"completion_tokens":{},"tokens":{},"avg_ttfb_ms":{:.1f},"p50_ttfb_ms":{:.1f},"p95_ttfb_ms":{:.1f}}})",
            json_escape(g.name), g.requests, g.ok, g.fail, g.prompt_tokens, g.completion_tokens,
            g.tokens, g.avg_ttfb_ms, g.p50_ttfb_ms, g.p95_ttfb_ms);
    };
    json += R"(],"providers":[)";
    for (std::size_t i = 0; i < s.providers.size(); ++i) {
        if (i) json += ",";
        append_group(s.providers[i]);
    }
    json += R"(],"models":[)";
    for (std::size_t i = 0; i < s.models.size(); ++i) {
        if (i) json += ",";
        append_group(s.models[i]);
    }
    json += R"(],"latency":[)";
    for (int i = 0; i < kTtfbBuckets; ++i) {
        if (i) json += ",";
        const int hi = i + 1 < kTtfbBuckets ? ttfb_bucket_upper(i) : 0;
        json += fmt::format(R"({{"lo_ms":{},"hi_ms":{},"count":{}}})", ttfb_bucket_lower(i), hi,
                            s.ttfb_hist[i]);
    }
    json += "]}";

    response->send_json(200, std::move(json));
}

void Agent::handle_history_records(const HttpRequest& request,
                                   std::shared_ptr<Response> response) {
    const std::string_view q = request.query();

    HistoryRecordQuery query;
    query.from_ts  = parse_int64(query_param(q, "from"), 0);
    query.to_ts    = parse_int64(query_param(q, "to"), 0);
    query.provider = url_decode(query_param(q, "provider"));
    query.model    = url_decode(query_param(q, "model"));
    const std::string_view okv = query_param(q, "ok");
    if (okv == "1" || okv == "true") {
        query.ok_filter = 1;
    } else if (okv == "0" || okv == "false") {
        query.ok_filter = 0;
    }
    query.limit  = static_cast<int>(parse_int64(query_param(q, "limit"), 100));
    query.offset = static_cast<int>(parse_int64(query_param(q, "offset"), 0));
    if (query.limit < 1) query.limit = 1;
    if (query.limit > 500) query.limit = 500;
    if (query.offset < 0) query.offset = 0;

    if (!store_.enabled()) {
        response->send_json(503, proxy_error("状态库未启用，没有调用历史可查"));
        return;
    }
    HistoryRecordPage page;
    std::string err;
    if (!store_.history_records(query, page, err)) {
        response->send_json(500, proxy_error(fmt::format("读调用记录失败：{}", err)));
        return;
    }

    const bool tsv = q.find("format=tsv") != std::string_view::npos;
    if (tsv) {
        std::string out;
        out.reserve(256 + page.rows.size() * 96);
        out += "#meta\n";
        out += fmt::format("total\t{}\nlimit\t{}\noffset\t{}\n", page.total, query.limit,
                           query.offset);
        out += "#records\n";
        out += "ts\tprovider\tmodel\tstatus\tok\tttfb_ms\tprompt_tokens\tcompletion_tokens\t"
               "source\n";
        for (const HistoryRecord& r : page.rows) {
            out += fmt::format("{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n", r.ts, r.provider,
                               r.model, r.status, r.ok ? 1 : 0, r.ttfb_ms, r.prompt_tokens,
                               r.completion_tokens, r.source);
        }
        response->send_raw(200, "text/tab-separated-values; charset=utf-8", std::move(out));
        return;
    }

    std::string json;
    json.reserve(256 + page.rows.size() * 192);
    json += fmt::format(R"({{"total":{},"limit":{},"offset":{},"records":[)", page.total,
                        query.limit, query.offset);
    for (std::size_t i = 0; i < page.rows.size(); ++i) {
        const HistoryRecord& r = page.rows[i];
        if (i) json += ",";
        json += fmt::format(
            R"({{"ts":{},"provider":"{}","model":"{}","status":{},"ok":{},"ttfb_ms":{},"prompt_tokens":{},"completion_tokens":{},"source":"{}"}})",
            r.ts, json_escape(r.provider), json_escape(r.model), r.status,
            r.ok ? "true" : "false", r.ttfb_ms, r.prompt_tokens, r.completion_tokens,
            json_escape(r.source));
    }
    json += "]}";
    response->send_json(200, std::move(json));
}

void Agent::handle_stats(const HttpRequest& request, std::shared_ptr<Response> response) {
    const auto rt = runtime_;

    const std::vector<ProviderInfo>          providers = rt->router->snapshot();
    const std::unordered_map<std::string, ProviderMetric>& pmetrics = metrics_.providers();
    const std::unordered_map<std::string, ModelMetric>&    mmetrics = metrics_.models();

    const bool tsv = request.query().find("format=tsv") != std::string_view::npos;

    if (tsv) {
        // 给界面用的扁平格式：每段前面一个 # 标记，按行 split('\t') 即可。
        std::string out;
        out.reserve(512 + providers.size() * 96);

        out += "#meta\n";
        out += fmt::format("version\t{}\n", SIMPLELLMAPI_VERSION);
        out += fmt::format("uptime_s\t{}\n", metrics_.uptime_seconds());
        out += fmt::format("port\t{}\n", rt->config->server.port);
        out += fmt::format("history_rev\t{}\n", store_.enabled() ? store_.history_rev() : 0);
        out += fmt::format("requests\t{}\n", metrics_.requests());
        out += fmt::format("ok\t{}\n", metrics_.ok());
        out += fmt::format("fail\t{}\n", metrics_.fail());
        out += fmt::format("tokens\t{}\n", metrics_.tokens_total());

        out += "#providers\n";
        out += "name\tbase_url\tmodels\tkeys\tcooldown_s\tok\tfail\tlatency_ms\trpm_used\t"
               "rpm_limit\trpd_used\trpd_limit\tdisabled_keys\ttpm_used\ttpm_limit\n";
        for (const ProviderInfo& p : providers) {
            int ok_n = 0, fail_n = 0;
            auto it = pmetrics.find(p.name);
            if (it != pmetrics.end()) {
                ok_n   = static_cast<int>(it->second.ok);
                fail_n = static_cast<int>(it->second.fail);
            }
            out += fmt::format("{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n",
                               p.name, p.base_url, p.model_count, p.key_count, p.cooldown_s,
                               ok_n, fail_n, p.latency_ms, p.rpm_used, p.rpm_limit, p.rpd_used,
                               p.rpd_limit, p.disabled_keys, p.tpm_used, p.tpm_limit);
        }

        out += "#models\n";
        out += "model\tcount\terr\tavg_ttfb_ms\n";
        for (const auto& [name, m] : mmetrics) {
            const long avg = m.ttfb_n > 0 ? m.ttfb_sum_ms / m.ttfb_n : 0;
            out += fmt::format("{}\t{}\t{}\t{}\n", name, m.count, m.err, avg);
        }

        out += "#recent\n";
        out += "epoch_s\tprovider\tmodel\tstatus\tttfb_ms\tok\n";
        for (auto it = metrics_.recent().rbegin(); it != metrics_.recent().rend(); ++it) {
            out += fmt::format("{}\t{}\t{}\t{}\t{}\t{}\n", it->epoch_s, it->provider, it->model,
                               it->status, it->ttfb_ms, it->ok ? 1 : 0);
        }

        response->send_raw(200, "text/tab-separated-values; charset=utf-8", std::move(out));
        return;
    }

    std::string json;
    json.reserve(768 + providers.size() * 160);
    json += fmt::format(R"({{"version":"{}","uptime_s":{},"port":{},"history_rev":{},)",
                        SIMPLELLMAPI_VERSION, metrics_.uptime_seconds(), rt->config->server.port,
                        store_.enabled() ? store_.history_rev() : 0);
    json += fmt::format(R"("totals":{{"requests":{},"ok":{},"fail":{},"tokens":{}}},)", metrics_.requests(),
                        metrics_.ok(), metrics_.fail(), metrics_.tokens_total());

    json += R"("providers":[)";
    bool first = true;
    for (const ProviderInfo& p : providers) {
        if (!first) json += ",";
        first = false;

        int ok_n = 0, fail_n = 0;
        auto it = pmetrics.find(p.name);
        if (it != pmetrics.end()) {
            ok_n   = static_cast<int>(it->second.ok);
            fail_n = static_cast<int>(it->second.fail);
        }

        json += fmt::format(
            R"({{"name":"{}","base_url":"{}","models":{},"keys":{},"cooldown_s":{},)"
            R"("ok":{},"fail":{},"latency_ms":{},"has_latency":{},)"
            R"("rpm_used":{},"rpm_limit":{},"rpd_used":{},"rpd_limit":{},)"
            R"("tpm_used":{},"tpm_limit":{},)"
            R"("disabled_keys":{}}})",
            json_escape(p.name), json_escape(p.base_url), p.model_count, p.key_count,
            p.cooldown_s, ok_n, fail_n, p.latency_ms, p.has_latency, p.rpm_used, p.rpm_limit,
            p.rpd_used, p.rpd_limit, p.tpm_used, p.tpm_limit, p.disabled_keys);
    }
    json += "],";

    json += R"("models":[)";
    first = true;
    for (const auto& [name, m] : mmetrics) {
        if (!first) json += ",";
        first = false;
        const long avg = m.ttfb_n > 0 ? m.ttfb_sum_ms / m.ttfb_n : 0;
        json += fmt::format(R"({{"model":"{}","count":{},"err":{},"avg_ttfb_ms":{}}})",
                            json_escape(name), m.count, m.err, avg);
    }
    json += "],";

    json += R"("recent":[)";
    first = true;
    for (auto it = metrics_.recent().rbegin(); it != metrics_.recent().rend(); ++it) {
        if (!first) json += ",";
        first = false;
        json += fmt::format(
            R"({{"ts":{},"provider":"{}","model":"{}","status":{},"ttfb_ms":{},"ok":{}}})",
            it->epoch_s, json_escape(it->provider), json_escape(it->model), it->status,
            it->ttfb_ms, it->ok ? "true" : "false");
    }
    json += "]}";

    response->send_json(200, std::move(json));
}

} // namespace slapi
