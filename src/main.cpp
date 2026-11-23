#include <asio.hpp>
#include <curl/curl.h>

#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <memory>
#include <string>

#ifdef _WIN32
#include <windows.h>
#endif

#include "app/agent.h"
#include "common/log.h"
#include "config/config.h"
#include "http/response.h"
#include "http/server.h"

#ifndef SIMPLELLMAPI_VERSION
#define SIMPLELLMAPI_VERSION "0.1.0"
#endif

namespace {

#ifdef SIGHUP
/// 收到 SIGHUP 就重载配置，然后重新挂上下一次等待。
/// 配置本身也会被每 2 秒的 mtime 轮询发现，这里只是让手动重载快一步。
struct HupReloader {
    asio::signal_set signals;
    slapi::Agent*    agent = nullptr;

    HupReloader(asio::io_context& io, slapi::Agent* a) : signals(io, SIGHUP), agent(a) {}

    void arm() {
        signals.async_wait([this](const asio::error_code& ec, int) {
            if (ec) return;
            agent->reload_config();
            arm();
        });
    }
};
#endif

void print_usage() {
    std::printf(
        "SimpleLLMAPI %s — 把多家免费 LLM 端点聚合到一个 OpenAI 兼容接口\n"
        "\n"
        "用法:\n"
        "  SimpleLLMAPI [serve] [选项]    启动本地网关\n"
        "  SimpleLLMAPI doctor [选项]     检查配置并退出\n"
        "  SimpleLLMAPI --version         显示版本\n"
        "\n"
        "选项:\n"
        "  --config <path>       配置文件路径\n"
        "  --port <n>            覆盖监听端口\n"
        "  --log-level <level>   trace|debug|info|warn|error\n"
        "\n"
        "客户端把 base_url 指向 http://127.0.0.1:8787/v1 即可。\n",
        SIMPLELLMAPI_VERSION);
}

} // namespace

int main(int argc, char** argv) {
#ifdef _WIN32
    // 控制台切到 UTF-8，日志和中文提示才不会乱码。
    ::SetConsoleOutputCP(CP_UTF8);
    ::SetConsoleCP(CP_UTF8);
#endif

    std::string command     = "serve";
    std::string config_path;
    std::string log_level   = "info";
    int         port        = 0;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];

        if (arg == "--version" || arg == "-v") {
            std::printf("SimpleLLMAPI %s\n", SIMPLELLMAPI_VERSION);
            return 0;
        }
        if (arg == "--help" || arg == "-h") {
            print_usage();
            return 0;
        }
        if (arg == "--config" && i + 1 < argc) {
            config_path = argv[++i];
            continue;
        }
        if (arg == "--port" && i + 1 < argc) {
            port = std::atoi(argv[++i]);
            continue;
        }
        if (arg == "--log-level" && i + 1 < argc) {
            log_level = argv[++i];
            continue;
        }
        if (arg == "serve" || arg == "doctor") {
            command = arg;
            continue;
        }

        std::fprintf(stderr, "未知参数：%s\n", arg.c_str());
        print_usage();
        return 2;
    }

    slapi::set_log_level(slapi::parse_log_level(log_level));

    std::filesystem::path path;
    if (!config_path.empty()) {
        path = std::filesystem::path(config_path);
    } else {
        path = slapi::default_config_path();
        if (!std::filesystem::exists(path)) {
            const auto local = std::filesystem::current_path() / "simplellmapi.toml";
            if (std::filesystem::exists(local)) path = local;
        }
    }

    slapi::AppConfig config;
    std::string      err;
    if (!slapi::load_config(path, config, err)) {
        LOG_ERROR("{}", err);
        LOG_INFO("示例配置见 config/simplellmapi.example.toml");
        return 1;
    }

    if (port > 0) config.server.port = port;

    if (command == "doctor") {
        std::printf("配置文件：%s\n", path.string().c_str());
        std::printf("监听地址：%s:%d\n", config.server.bind.c_str(), config.server.port);
        std::printf("状态库：%s\n",
                    config.server.state_db.empty() ? "（关闭，仅内存）"
                                                   : config.server.state_db.c_str());
        if (config.server.api_token.empty()) {
            std::printf("下游鉴权：未启用（任何本机进程都能调用；需要时配 server.api_token）\n");
        } else {
            std::printf("下游鉴权：已启用（Bearer / x-api-key，token %zu 字符）\n",
                        config.server.api_token.size());
        }
        std::printf("配置热重载：开启（2 秒轮询文件变化%s）\n",
#ifdef SIGHUP
                    "，也可 kill -HUP"
#else
                    ""
#endif
        );
        std::printf("provider 数量：%zu\n", config.providers.size());
        if (config.server.discover_models) {
            std::printf("模型目录：自动发现开启（每 %d 秒向上游 /models 取一次，只做并集）\n",
                        config.server.discover_interval);
        } else {
            std::printf("模型目录：只用配置里写的 models（需要自动补全时开 discover_models）\n");
        }
        for (const auto& provider : config.providers) {
            std::printf("  - %-12s -> %s  (%zu 个模型, 密钥 %zu 个, 权重 %.2f, 优先级 %d",
                        provider.name.c_str(), provider.base_url.c_str(),
                        provider.models.size(), provider.api_keys.size(),
                        provider.weight, provider.priority);
            if (provider.rpm > 0) std::printf(", rpm %d", provider.rpm);
            if (provider.rpd > 0) std::printf(", rpd %d", provider.rpd);
            if (provider.tpm > 0) std::printf(", tpm %d", provider.tpm);
            std::printf(")\n");
        }
        return 0;
    }

    curl_global_init(CURL_GLOBAL_DEFAULT);

    int exit_code = 0;
    try {
        asio::io_context io;

        auto agent  = std::make_shared<slapi::Agent>(io, path, config);
        auto server = std::make_shared<slapi::HttpServer>(io, config.server);
        server->set_handler([agent](const slapi::HttpRequest& request,
                                    std::shared_ptr<slapi::Response> response) {
            agent->handle(request, std::move(response));
        });
        server->start();

        asio::signal_set signals(io, SIGINT, SIGTERM);
        signals.async_wait([&server, &io](const asio::error_code&, int) {
            LOG_INFO("收到退出信号，正在停止…");
            server->stop();
            io.stop();
        });

#ifdef SIGHUP
        // 进程级监听，活到退出为止，故意不回收到堆上。
        (new HupReloader(io, agent.get()))->arm();
#endif

        LOG_INFO("SimpleLLMAPI {} 已启动", SIMPLELLMAPI_VERSION);
        LOG_INFO("API   : http://{}/v1", server->listen_endpoint());
        LOG_INFO("配置 : {}", path.string());
        if (!config.server.api_token.empty()) {
            LOG_INFO("鉴权 : 已启用（Bearer / x-api-key）");
        }
        if (config.server.discover_models) {
            LOG_INFO("目录 : 自动发现开启，每 {} 秒刷新", config.server.discover_interval);
        }
        for (const auto& provider : config.providers) {
            LOG_INFO("上游 : {} -> {} ({} 个模型)", provider.name,
                     provider.base_url, provider.models.size());
        }

        io.run();
        agent->shutdown();
    } catch (const std::exception& e) {
        LOG_ERROR("启动失败：{}", e.what());
        exit_code = 1;
    }

    curl_global_cleanup();
    return exit_code;
}
