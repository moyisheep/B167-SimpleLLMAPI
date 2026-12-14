#pragma once

#include <asio.hpp>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <thread>
#include <vector>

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
    Agent(asio::io_context& io, std::filesystem::path config_path, AppConfig config);
    ~Agent();

    Agent(const Agent&)            = delete;
    Agent& operator=(const Agent&) = delete;

    void handle(const HttpRequest& request, std::shared_ptr<Response> response);
    void shutdown();

    /// 重新读配置文件并原子换掉 provider 列表 / 配额 / token。
    /// 解析失败就保留旧配置，返回 false。只在 io 线程里调用。
    bool reload_config();

private:
    /// 一份不可变配置 + 由它构造的路由器。热重载是整体换指针，
    /// 正在飞的请求仍引用旧的 shared_ptr，所以不会悬空。
    struct Runtime {
        std::shared_ptr<const AppConfig> config;
        std::shared_ptr<Router>          router;
    };

    static std::shared_ptr<Runtime> make_runtime(AppConfig config);

    void handle_health(std::shared_ptr<Response> response);
    void handle_models(std::shared_ptr<Response> response);
    void handle_stats(const HttpRequest& request, std::shared_ptr<Response> response);
    void handle_history(const HttpRequest& request, std::shared_ptr<Response> response);
    void handle_history_records(const HttpRequest& request, std::shared_ptr<Response> response);
    void handle_chat(const HttpRequest& request, std::shared_ptr<Response> response);

    void schedule_flush();
    void flush_state();
    void flush_history();

    void watch_config();
    void check_config_mtime();

    // 模型目录自动发现。拉取是同步 curl，所以丢到单独线程，结果再 post 回 io 线程。
    void sync_catalog_schedule();
    void run_catalog_once();
    void apply_catalog(std::map<std::string, std::vector<std::string>> found);

    asio::io_context&               io_;
    std::shared_ptr<Runtime>        runtime_;
    std::filesystem::path           config_path_;
    std::shared_ptr<UpstreamEngine> upstream_;
    StateStore                      store_;
    asio::steady_timer              flush_timer_;
    asio::steady_timer              reload_timer_;
    asio::steady_timer              catalog_timer_;
    std::thread                     catalog_thread_;
    std::atomic<bool>               catalog_stop_{false};
    bool                            catalog_running_ = false;
    bool                            catalog_armed_   = false;
    bool                            catalog_first_   = true;
    std::filesystem::file_time_type config_mtime_{};
    std::uintmax_t                  config_size_   = 0;
    Metrics                         metrics_;
    /// live 调用记录先落这里，再按 1 秒批量写库。
    std::shared_ptr<HistorySink>    history_;
    bool                            persist_enabled_ = false;
    bool                            shut_down_       = false;
};

} // namespace slapi
