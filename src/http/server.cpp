#include "http/server.h"

#include <array>
#include <memory>

#include "common/json.h"
#include "common/log.h"
#include "http/response.h"

namespace slapi {
namespace {

class Session : public std::enable_shared_from_this<Session> {
public:
    Session(asio::ip::tcp::socket socket, HttpLimits limits, HttpServer::Handler handler)
        : socket_(std::move(socket)),
          limits_(limits),
          handler_(std::move(handler)) {}

    void start() { do_read(); }

private:
    void do_read() {
        auto self = shared_from_this();
        socket_.async_read_some(
            asio::buffer(scratch_),
            [this, self](const asio::error_code& ec, std::size_t bytes) {
                if (ec) return;   // 客户端断开，直接释放

                buffer_.append(scratch_.data(), bytes);

                HttpRequest request;
                switch (parse_request(buffer_, limits_, request)) {
                    case HttpParse::NeedMore:
                        if (buffer_.size() >
                            limits_.max_header_bytes + limits_.max_body_bytes) {
                            finish_error(413, "请求过大");
                            return;
                        }
                        do_read();
                        return;

                    case HttpParse::Ok: {
                        auto response = std::make_shared<Response>(std::move(socket_));
                        handler_(request, std::move(response));
                        return;
                    }

                    case HttpParse::HeaderTooLarge:
                        finish_error(431, "请求头过大");
                        return;
                    case HttpParse::BodyTooLarge:
                        finish_error(413, "请求体过大");
                        return;
                    case HttpParse::UnsupportedTransfer:
                        finish_error(501, "暂不支持 chunked 请求体，请用 Content-Length");
                        return;
                    case HttpParse::BadRequest:
                    default:
                        finish_error(400, "请求格式错误");
                        return;
                }
            });
    }

    void finish_error(int status, std::string message) {
        auto response = std::make_shared<Response>(std::move(socket_));
        const std::string body =
            fmt::format(R"({{"error":{{"message":"{}","type":"invalid_request_error"}}}})",
                        json_escape(message));
        response->send_json(status, body);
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
