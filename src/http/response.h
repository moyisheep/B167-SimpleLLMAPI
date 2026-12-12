#pragma once

#include <asio.hpp>

#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <string_view>

namespace slapi {

/// 一条下游 HTTP 响应。所有方法只能在 io 线程调用。
/// 写失败（比如客户端提前断开）后自动进入 closed 状态，后续写入被静默丢弃。
class Response : public std::enable_shared_from_this<Response> {
public:
    /// 响应彻底结束时调用：把 socket 交回调用方，reusable 表示能不能接着收下一个请求。
    using DoneHandler = std::function<void(asio::ip::tcp::socket&& socket, bool reusable)>;

    explicit Response(asio::ip::tcp::socket socket);

    /// 是否复用连接。流式响应会强制关闭（调用方无法判断 SSE 何时结束）。
    void set_keep_alive(bool value) { keep_alive_ = value; }
    void set_on_done(DoneHandler handler) { on_done_ = std::move(handler); }

    /// 下游积压超过高水位时回调 true，降到一半以下回调 false。
    /// 上层拿它暂停上游，避免慢客户端把整条流都堆进内存。
    void set_on_backpressure(std::function<void(bool)> handler) {
        on_backpressure_ = std::move(handler);
    }

    /// 连接提前死掉（写失败）。用来取消已经没意义的上游请求，别白烧额度。
    void set_on_closed(std::function<void()> handler) { on_closed_ = std::move(handler); }

    /// 还没写出去的字节数，给诊断用。
    std::size_t pending_bytes() const { return pending_bytes_; }
    bool        backpressured() const { return backpressured_; }

    /// 一次性返回应答并关闭连接。
    void send_json(int status, std::string body);

    /// 同上，但自定 Content-Type（给 /api/stats?format=tsv 这类纯文本用）。
    void send_raw(int status, std::string_view content_type, std::string body);

    /// 开始 chunked 流式应答。之后用 write_chunk 逐块写。
    void begin_chunked(int status, std::string_view content_type);
    void write_chunk(std::string_view data);
    void end_chunked();

    void close_now();

    bool closed() const { return closed_; }
    bool headers_sent() const { return headers_sent_; }
    bool streaming() const { return headers_sent_ && chunked_ && !closed_; }

private:
    void enqueue(std::string payload, bool last);
    void do_write();
    void finish();
    void close_socket();
    void check_backpressure();
    void notify_closed();

    asio::ip::tcp::socket  socket_;
    std::deque<std::string> outbox_;
    DoneHandler            on_done_;
    std::function<void(bool)> on_backpressure_;
    std::function<void()>     on_closed_;
    std::size_t            pending_bytes_ = 0;
    bool writing_             = false;
    bool closed_              = false;
    bool headers_sent_        = false;
    bool chunked_             = false;
    bool keep_alive_          = false;
    bool finish_when_drained_ = false;
    bool finished_            = false;
    bool backpressured_       = false;
    bool closed_notified_     = false;
};

} // namespace slapi
