#pragma once

#include <asio.hpp>
#include <curl/curl.h>

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace slapi {

struct UpstreamRequest {
    std::string                                       url;
    std::string                                       body;
    std::vector<std::pair<std::string, std::string>>  headers;
};

/// 三个回调都在 io 线程执行（引擎内部 post 过去），可以直接操作 Response。
struct UpstreamCallbacks {
    std::function<void(int status, std::string content_type)> on_begin;
    std::function<void(std::string chunk)>                    on_chunk;
    std::function<void(bool curl_ok, int status, std::string error)> on_end;
};

/// 所有上游连接由一个 curl multi 线程统一驱动，不占用下游连接线程。
class UpstreamEngine {
public:
    explicit UpstreamEngine(asio::io_context& io);
    ~UpstreamEngine();

    UpstreamEngine(const UpstreamEngine&)            = delete;
    UpstreamEngine& operator=(const UpstreamEngine&) = delete;

    void start();
    void stop();

    using CallbacksPtr = std::shared_ptr<UpstreamCallbacks>;
    void submit(UpstreamRequest request, CallbacksPtr callbacks);

    struct Job;   // 定义在 .cpp

private:
    void thread_main();
    void finish_job(const std::shared_ptr<Job>& job, CURLcode result);

    asio::io_context&                io_;
    std::thread                      thread_;
    std::mutex                       mutex_;
    std::vector<std::shared_ptr<Job>> pending_;
    std::atomic<bool>                stopping_{false};
    CURLM*                           multi_ = nullptr;
};

} // namespace slapi
