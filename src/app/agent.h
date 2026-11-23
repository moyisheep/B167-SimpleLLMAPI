#pragma once

#include <asio.hpp>

#include <memory>

#include "config/config.h"
#include "http/request.h"

namespace slapi {

class Response;
class UpstreamEngine;

/// 把下游 HTTP 请求翻译成上游请求，并把上游流式数据原样推回下游。
class Agent {
public:
    Agent(asio::io_context& io, AppConfig config);
    ~Agent();

    Agent(const Agent&)            = delete;
    Agent& operator=(const Agent&) = delete;

    void handle(const HttpRequest& request, std::shared_ptr<Response> response);
    void shutdown();

private:
    void handle_health(std::shared_ptr<Response> response);
    void handle_models(std::shared_ptr<Response> response);
    void handle_chat(const HttpRequest& request, std::shared_ptr<Response> response);

    asio::io_context&                 io_;
    AppConfig                         config_;
    std::shared_ptr<UpstreamEngine>   upstream_;
};

} // namespace slapi
