#pragma once

#include <asio.hpp>

#include <memory>

#include "app/metrics.h"
#include "config/config.h"
#include "http/request.h"
#include "route/router.h"
#include "store/store.h"

namespace slapi {

class Response;
class UpstreamEngine;

/// 把下游 HTTP 请求翻译成上游请求，并在多个候选上游之间做自动切换。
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
    void handle_stats(const HttpRequest& request, std::shared_ptr<Response> response);
    void handle_chat(const HttpRequest& request, std::shared_ptr<Response> response);

    void schedule_flush();
    void flush_state();

    asio::io_context&               io_;
    AppConfig                       config_;
    std::unique_ptr<Router>         router_;
    std::shared_ptr<UpstreamEngine> upstream_;
    StateStore                      store_;
    asio::steady_timer              flush_timer_;
    Metrics                         metrics_;
    bool                            persist_enabled_ = false;
    bool                            shut_down_       = false;
};

} // namespace slapi
