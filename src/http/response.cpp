#include "http/response.h"

#include <fmt/format.h>

#include "common/log.h"

namespace slapi {
namespace {

/// 下游积压高/低水位。超过高水位就暂停上游，降到低水位再恢复。
constexpr std::size_t kHighWater = 1u << 20;      // 1 MB
constexpr std::size_t kLowWater  = kHighWater / 2;

const char* reason_of(int status) {
    switch (status) {
        case 200: return "OK";
        case 204: return "No Content";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 405: return "Method Not Allowed";
        case 413: return "Payload Too Large";
        case 415: return "Unsupported Media Type";
        case 429: return "Too Many Requests";
        case 431: return "Request Header Fields Too Large";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        default:  return "OK";
    }
}

} // namespace

Response::Response(asio::ip::tcp::socket socket) : socket_(std::move(socket)) {
    asio::error_code ec;
    socket_.set_option(asio::ip::tcp::no_delay(true), ec);
}

void Response::send_json(int status, std::string body) {
    send_raw(status, "application/json; charset=utf-8", std::move(body));
}

void Response::send_raw(int status, std::string_view content_type, std::string body) {
    if (closed_ || headers_sent_) return;
    headers_sent_ = true;
    chunked_      = false;

    std::string payload = fmt::format(
        "HTTP/1.1 {} {}\r\n"
        "Content-Type: {}\r\n"
        "Content-Length: {}\r\n"
        "Connection: {}\r\n"
        "Server: SimpleLLMAPI\r\n"
        "\r\n",
        status, reason_of(status), content_type, body.size(),
        keep_alive_ ? "keep-alive" : "close");
    payload += body;
    enqueue(std::move(payload), true);
}

void Response::begin_chunked(int status, std::string_view content_type) {
    if (closed_ || headers_sent_) return;
    headers_sent_ = true;
    chunked_      = true;
    keep_alive_   = false;   // SSE 结束时刻客户端无从判断，只能关连接

    const std::string_view type =
        content_type.empty() ? std::string_view("text/event-stream; charset=utf-8") : content_type;

    enqueue(fmt::format(
        "HTTP/1.1 {} {}\r\n"
        "Content-Type: {}\r\n"
        "Transfer-Encoding: chunked\r\n"
        "Cache-Control: no-cache\r\n"
        "Connection: close\r\n"
        "Server: SimpleLLMAPI\r\n"
        "\r\n",
        status, reason_of(status), type), false);
}

void Response::write_chunk(std::string_view data) {
    if (closed_ || !chunked_) return;
    if (data.empty()) return;

    std::string payload;
    payload.reserve(data.size() + 16);
    payload += fmt::format("{:x}\r\n", data.size());
    payload.append(data.data(), data.size());
    payload += "\r\n";
    enqueue(std::move(payload), false);
}

void Response::end_chunked() {
    if (closed_ || !chunked_) return;
    enqueue(std::string("0\r\n\r\n"), true);
}

void Response::close_now() {
    closed_ = true;
    pending_bytes_ = 0;
    outbox_.clear();
    close_socket();
}

void Response::enqueue(std::string payload, bool last) {
    if (closed_) return;
    if (last) finish_when_drained_ = true;
    pending_bytes_ += payload.size();
    outbox_.push_back(std::move(payload));
    do_write();
    check_backpressure();
}

void Response::do_write() {
    if (writing_ || closed_) return;

    if (outbox_.empty()) {
        if (finish_when_drained_) finish();
        return;
    }

    // 客户端读得慢时 outbox 会攒下很多小块。合成一次写可以减少 syscall，
    // 也避免每块都要走一遍 async_write 的调度。
    if (outbox_.size() > 1) {
        std::string merged;
        merged.reserve(pending_bytes_);
        for (const std::string& piece : outbox_) merged.append(piece);
        outbox_.clear();
        outbox_.push_back(std::move(merged));
    }

    writing_ = true;
    const std::string& front = outbox_.front();

    auto self = shared_from_this();
    asio::async_write(socket_, asio::buffer(front),
                      [self](const asio::error_code& ec, std::size_t) {
                          self->writing_ = false;
                          if (ec) {
                              LOG_DEBUG("下游写入失败：{}", ec.message());
                              self->closed_        = true;
                              self->pending_bytes_ = 0;
                              self->outbox_.clear();
                              self->close_socket();
                              self->notify_closed();
                              return;
                          }
                          if (!self->outbox_.empty()) {
                              self->pending_bytes_ -= self->outbox_.front().size();
                              self->outbox_.pop_front();
                          }
                          self->check_backpressure();
                          self->do_write();
                      });
}

void Response::check_backpressure() {
    if (!on_backpressure_) return;

    if (!backpressured_ && pending_bytes_ > kHighWater) {
        backpressured_ = true;
        on_backpressure_(true);
    } else if (backpressured_ && pending_bytes_ < kLowWater) {
        backpressured_ = false;
        on_backpressure_(false);
    }
}

void Response::notify_closed() {
    if (closed_notified_) return;
    closed_notified_ = true;

    auto handler = std::move(on_closed_);
    on_closed_    = nullptr;
    if (handler) handler();
}

/// 输出介质清空后的收尾：能复用就把 socket 原样交回去，否则关掉。
void Response::finish() {
    if (finished_) return;
    finished_ = true;

    const bool reusable = keep_alive_ && !chunked_ && !closed_;
    if (!reusable) close_now();

    auto handler = std::move(on_done_);
    on_done_     = nullptr;
    if (handler) handler(std::move(socket_), reusable);
}

void Response::close_socket() {
    asio::error_code ec;
    socket_.shutdown(asio::ip::tcp::socket::shutdown_both, ec);
    socket_.close(ec);
}

} // namespace slapi
