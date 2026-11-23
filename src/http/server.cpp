#include "http/server.h"

#include <array>
#include <memory>
#include <string>

#include "common/json.h"
#include "common/log.h"
#include "http/response.h"

namespace slapi {
namespace {

std::string lower_ascii(std::string_view in) {
    std::string out;
    out.reserve(in.size());
    for (const char c : in) {
        out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    }
    return out;
}

class Session : public std::enable_shared_from_this<Session> {
public:
    Session(asio::ip::tcp::socket socket, HttpLimits limits, HttpServer::Handler handler)
        : socket_(std::move(socket)),
          limits_(limits),
          handler_(std::move(handler)) {}

    void start() { process(); }

private:
    /// 先看缓冲区里有没有已经完整的请求（keep-alive 的第二个请求可能早就到了），
    /// 不够才继续读 socket。
    void process() {
        if (!socket_.is_open()) return;

        HttpRequest request;
        std::size_t consumed = 0;

        switch (parse_request(buffer_, limits_, request, consumed)) {
            case HttpParse::NeedMore:
                if (buffer_.size() > limits_.max_header_bytes + limits_.max_body_bytes) {
                    finish_error(413, "请求过大");
                    return;
                }
                do_read();
                return;

            case HttpParse::Ok:
                buffer_.erase(0, consumed);
                dispatch(std::move(request));
                return;

            case HttpParse::HeaderTooLarge:
                finish_error(431, "请求头过大");
                return;
            case HttpParse::BodyTooLarge:
                finish_error(413, "请求体过大");
                return;
            case HttpParse::UnsupportedTransfer:
                finish_error(501, "不支持的 Transfer-Encoding");
                return;
            case HttpParse::BadRequest:
            default:
                finish_error(400, "请求格式错误");
                return;
        }
    }

    void do_read() {
        auto self = shared_from_this();
        socket_.async_read_some(
            asio::buffer(scratch_),
            [this, self](const asio::error_code& ec, std::size_t bytes) {
                if (ec) return;   // 客户端断开，直接释放
                buffer_.append(scratch_.data(), bytes);
                process();
            });
    }

    void dispatch(HttpRequest request) {
        const bool keep_alive = wants_keep_alive(request);

        auto response = std::make_shared<Response>(std::move(socket_));
        response->set_keep_alive(keep_alive);

        // 响应收尾时把 socket 收回来继续读下一个请求；不能复用就让 self 自然释放。
        auto self = shared_from_this();
        response->set_on_done([self](asio::ip::tcp::socket&& sock, bool reusable) {
            if (!reusable || !sock.is_open()) return;
            self->socket_ = std::move(sock);
            self->process();
        });

        handler_(request, response);
    }

    void finish_error(int status, std::string message) {
        auto response = std::make_shared<Response>(std::move(socket_));
        const std::string body =
            fmt::format(R"({{"error":{{"message":"{}","type":"invalid_request_error"}}}})",
                        json_escape(message));
        response->send_json(status, body);
    }

    static bool wants_keep_alive(const HttpRequest& request) {
        const std::string conn = lower_ascii(request.header("connection"));
        if (request.version == "HTTP/1.0") return conn.find("keep-alive") != std::string::npos;
        return conn.find("close") == std::string::npos;
    }

    asio::ip::tcp::socket  socket_;
    std::array<char, 8192> scratch_{};
    std::string            buffer_;
    HttpLimits             limits_;
    HttpServer::Handler    handler_;
};

} // namespace

HttpServer::HttpServer(asio::io_context& io, ServerConfig config)
    : io_(io), config_(std::move(config)), acceptor_(io) {
    limits_.max_header_bytes = config_.max_header;
    limits_.max_body_bytes   = config_.max_body;

    const asio::ip::tcp::endpoint endpoint(
        asio::ip::make_address(config_.bind),
        static_cast<unsigned short>(config_.port));

    acceptor_.open(endpoint.protocol());
    acceptor_.set_option(asio::socket_base::reuse_address(true));
    acceptor_.bind(endpoint);
    acceptor_.listen(asio::socket_base::max_listen_connections);
}

void HttpServer::set_handler(Handler handler) { handler_ = std::move(handler); }

void HttpServer::start() { do_accept(); }

void HttpServer::stop() {
    stopped_ = true;
    asio::error_code ec;
    acceptor_.close(ec);
}

std::string HttpServer::listen_endpoint() const {
    return config_.bind + ":" + std::to_string(config_.port);
}

void HttpServer::do_accept() {
    if (stopped_) return;
    acceptor_.async_accept([this](const asio::error_code& ec, asio::ip::tcp::socket socket) {
        if (!ec) {
            std::make_shared<Session>(std::move(socket), limits_, handler_)->start();
        } else if (ec != asio::error::operation_aborted) {
            LOG_ERROR("accept 失败：{}", ec.message());
        }
        do_accept();
    });
}

} // namespace slapi
