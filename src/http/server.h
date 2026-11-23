#pragma once

#include <asio.hpp>

#include <functional>
#include <memory>
#include <string>

#include "config/config.h"
#include "http/request.h"

namespace slapi {

class Response;

class HttpServer {
public:
    using Handler = std::function<void(const HttpRequest&, std::shared_ptr<Response>)>;

    HttpServer(asio::io_context& io, ServerConfig config);

    void set_handler(Handler handler);
    void start();
    void stop();

    std::string listen_endpoint() const;

private:
    void do_accept();

    asio::io_context&       io_;
    ServerConfig            config_;
    HttpLimits              limits_;
    asio::ip::tcp::acceptor acceptor_;
    Handler                 handler_;
    bool                    stopped_ = false;
};

} // namespace slapi
