#include <asio.hpp>
#include <curl/curl.h>

#include <cstdio>
#include <cstdlib>
#include <fmt/format.h>
#include <ctime>
#include <exception>
#include <filesystem>
#include <fstream>
#include <memory>
#include <sstream>
#include <string>
#include <system_error>
#include <vector>

#ifdef _WIN32
#include <windows.h>
#endif

#include "app/agent.h"
#include "common/log.h"
#include "config/config.h"
#include "http/response.h"
#include "http/server.h"
#include "store/importer.h"
#include "store/store.h"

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
    fmt::print(
        "SimpleLLMAPI {:s} — 把多家免费 LLM 端点聚合到一个 OpenAI 兼容接口\n"
        "\n"
        "用法:\n"
        "  SimpleLLMAPI [serve] [选项]    启动本地网关\n"
        "  SimpleLLMAPI doctor [选项]     检查配置并退出\n"
        "  SimpleLLMAPI import --from <src.db> [--to <db>] [--dry-run]\n"
        "                        把 FreeLLMAPI 的调用记录搬进本程序的库\n"
        "  SimpleLLMAPI history [--days <n>] [--to <db>] [--compact]\n"
        "                        打印调用历史的聚合统计（--days 0 = 全部）\n"
        "  SimpleLLMAPI --install-service [选项]    生成开机自启的服务定义\n"
        "  SimpleLLMAPI --uninstall-service         删除服务定义\n"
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

/// 自己的可执行文件路径，用来写进 unit 的 ExecStart。
std::filesystem::path current_exe_path() {
#ifdef _WIN32
    wchar_t buf[MAX_PATH];
    if (::GetModuleFileNameW(nullptr, buf, MAX_PATH) == 0) return {};
    return std::filesystem::path(buf);
#else
    std::error_code ec;
    return std::filesystem::read_symlink("/proc/self/exe", ec);
#endif
}

#ifndef _WIN32
std::filesystem::path service_unit_path() {
    if (const char* xdg = std::getenv("XDG_CONFIG_HOME"); xdg && *xdg) {
        return std::filesystem::path(xdg) / "systemd" / "user" / "simplellmapi.service";
    }
    const char* home = std::getenv("HOME");
    if (!home || !*home) return {};
    return std::filesystem::path(home) / ".config" / "systemd" / "user" / "simplellmapi.service";
}
#endif

/// 生成服务定义。Linux 写 systemd user unit；Windows 侧还缺 SCM 入口，先给计划任务的做法。
int install_service(const std::filesystem::path& exe, const std::filesystem::path& config,
                    int port) {
    const std::string exe_s = exe.string();
    const std::string cfg_s = config.string();

#ifdef _WIN32
    (void)port;   // 计划任务方案不带 --port，参数在这里用不上
    fmt::print(
        "Windows 侧还没有 SCM 入口（服务必须响应 SCM 控制码，直接 sc create 会报 1053），\n"
        "所以这里不生成服务。当前可以用登录自启的计划任务：\n\n"
        "  schtasks /create /tn \"SimpleLLMAPI\" /tr \"\\\"{:s}\\\" serve --config \\\"{:s}\\\"\" "
        "/sc onlogon\n\n"
        "以后补上 --service 入口就能用 sc.exe create 了。\n",
        exe_s.c_str(), cfg_s.c_str());
    return 1;
#else
    const std::filesystem::path unit = service_unit_path();
    if (unit.empty() || exe_s.empty()) {
        fmt::print(stderr,  "拿不到可执行文件路径或家目录，无法生成 unit\n");
        return 1;
    }

    std::error_code ec;
    std::filesystem::create_directories(unit.parent_path(), ec);
    if (ec) {
        fmt::print(stderr,  "创建目录失败：{:s}\n", ec.message().c_str());
        return 1;
    }

    const bool existed = std::filesystem::exists(unit, ec);

    std::ostringstream unit_text;
    unit_text << "[Unit]\n"
              << "Description=SimpleLLMAPI OpenAI-compatible LLM gateway\n"
              << "After=network-online.target\n"
              << "Wants=network-online.target\n"
              << "\n"
              << "[Service]\n"
              << "Type=simple\n"
              << "ExecStart=\"" << exe_s << "\" serve --config \"" << cfg_s << "\"";
    if (port > 0) unit_text << " --port " << port;
    unit_text << "\n"
              // 可选：把 SIMPLELLMAPI_TOKEN 之类的变量放这里，别写进 unit 本身。
              << "EnvironmentFile=-%h/.config/simplellmapi/service.env\n"
              << "Restart=on-failure\n"
              << "RestartSec=5s\n"
              << "\n"
              << "[Install]\n"
              << "WantedBy=default.target\n";

    const std::string text = unit_text.str();
    std::ofstream     file(unit, std::ios::binary | std::ios::trunc);
    file.write(text.data(), static_cast<std::streamsize>(text.size()));
    if (!file) {
        fmt::print(stderr,  "写 unit 失败：{:s}\n", unit.string().c_str());
        return 1;
    }
    file.close();

    fmt::print("{:s} {:s}\n", existed ? "已覆盖" : "已写入", unit.string().c_str());
    fmt::print("  ExecStart = \"{:s}\" serve --config \"{:s}\"{:s}\n", exe_s.c_str(), cfg_s.c_str(),
                port > 0 ? (" --port " + std::to_string(port)).c_str() : "");
    fmt::print("\n启用（当前用户，登录后启动）:\n"
                "  systemctl --user daemon-reload\n"
                "  systemctl --user enable --now simplellmapi.service\n"
                "\n开机就跑、不用等登录:\n"
                "  sudo loginctl enable-linger $USER\n"
                "\n看日志:\n"
                "  journalctl --user -u simplellmapi -f\n"
                "\n需要注入 SIMPLELLMAPI_TOKEN 时，写进 {:s}（可选文件，不存在会被忽略）\n",
                "%h/.config/simplellmapi/service.env");
    return 0;
#endif
}

int uninstall_service() {
#ifdef _WIN32
    fmt::print("Windows 侧没有生成过服务。若用过计划任务，用：\n"
                "  schtasks /delete /tn \"SimpleLLMAPI\" /f\n");
    return 1;
#else
    const std::filesystem::path unit = service_unit_path();
    std::error_code             ec;
    if (unit.empty() || !std::filesystem::exists(unit, ec)) {
        fmt::print("没有找到 unit：{:s}\n", unit.empty() ? "(家目录未知)" : unit.string().c_str());
        return 1;
    }

    std::filesystem::remove(unit, ec);
    if (ec) {
        fmt::print(stderr,  "删除失败：{:s}\n", ec.message().c_str());
        return 1;
    }
    fmt::print("已删除 {:s}\n", unit.string().c_str());
    fmt::print("如果服务正在跑，先停掉并取消注册：\n"
                "  systemctl --user disable --now simplellmapi.service\n"
                "  systemctl --user daemon-reload\n");
    return 0;
#endif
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
    std::string import_from;
    std::string import_to;
    int         days        = 30;
    int         port        = 0;
    bool        dry_run     = false;
    bool        compact_db  = false;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];

        if (arg == "--version" || arg == "-v") {
            fmt::print("SimpleLLMAPI {:s}\n", SIMPLELLMAPI_VERSION);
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
        if (arg == "serve" || arg == "doctor" || arg == "import" || arg == "history") {
            command = arg;
            continue;
        }
        if (arg == "--from" && i + 1 < argc) {
            import_from = argv[++i];
            continue;
        }
        if (arg == "--to" && i + 1 < argc) {
            import_to = argv[++i];
            continue;
        }
        if (arg == "--days" && i + 1 < argc) {
            days = std::atoi(argv[++i]);
            continue;
        }
        if (arg == "--dry-run") {
            dry_run = true;
            continue;
        }
        if (arg == "--compact") {
            compact_db = true;
            continue;
        }
        if (arg == "--install-service") {
            command = "install-service";
            continue;
        }
        if (arg == "--uninstall-service") {
            command = "uninstall-service";
            continue;
        }

        fmt::print(stderr,  "未知参数：{:s}\n", arg.c_str());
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

    // 服务定义只关心可执行文件路径和配置文件路径，不需要配置本身是合法的。
    if (command == "install-service") {
        return install_service(current_exe_path(), std::filesystem::absolute(path), port);
    }
    if (command == "uninstall-service") {
        return uninstall_service();
    }

    const bool config_optional = (command == "import" || command == "history");

    // serve 走「打开就能用」：配置文件不存在时先生成一份带注释的默认配置，
    // 然后照常启动（此时还没有上游，/healthz、/v1/models 依然可用）。
    // 生成失败（没权限之类）就保持原来的报错退出行为。
    if (command == "serve") {
        std::error_code exists_ec;
        if (!std::filesystem::exists(path, exists_ec)) {
            std::string gen_err;
            if (slapi::write_default_config(path, gen_err)) {
                fmt::print("已生成默认配置：{:s}，填上 provider 后即可转发\n",
                            path.string().c_str());
            } else {
                LOG_ERROR("生成默认配置失败：{}", gen_err);
            }
        }
    }

    if (!slapi::load_config(path, config, err)) {
        if (!config_optional || import_to.empty()) {
            LOG_ERROR("{}", err);
            LOG_INFO("示例配置见 config/simplellmapi.example.toml");
            return 1;
        }
    }

    if (command == "import" || command == "history") {
        if (import_from.empty() && command == "import") {
            fmt::print(stderr,  "缺 --from <freellmapi db>：指定原版库路径\n");
            return 2;
        }
        std::string dst = import_to.empty() ? config.server.state_db : import_to;
        if (dst.empty()) {
            fmt::print(stderr,  "目标库未指定：用 --to <db>，或在配置里设 server.state_db\n");
            return 2;
        }

        if (command == "import") {
            const slapi::ImportStats st =
                slapi::import_freellmapi(import_from, dst, dry_run);
            fmt::print("源库：{:s}\n目标库：{:s}{:s}\n", import_from.c_str(), dst.c_str(),
                        dry_run ? "（dry-run，只统计不写）" : "");
            fmt::print("读取 {:d} 行，{:s} {:d} 行，已存在跳过 {:d} 行，无法解析丢弃 {:d} 行\n",
                        st.read, dry_run ? "将写入" : "写入", st.inserted, st.skipped,
                        st.ignored);
            if (st.error.empty() && st.min_ts > 0) {
                char from[32] = {0}, to[32] = {0};
                std::tm tm_from{}, tm_to{};
                const time_t t_from = static_cast<time_t>(st.min_ts);
                const time_t t_to   = static_cast<time_t>(st.max_ts);
#ifdef _WIN32
                gmtime_s(&tm_from, &t_from);
                gmtime_s(&tm_to, &t_to);
#else
                gmtime_r(&t_from, &tm_from);
                gmtime_r(&t_to, &tm_to);
#endif
                std::strftime(from, sizeof(from), "%Y-%m-%d %H:%M", &tm_from);
                std::strftime(to, sizeof(to), "%Y-%m-%d %H:%M", &tm_to);
                fmt::print("时间范围：{:s} ~ {:s}（UTC）\n", from, to);
            }
            if (!st.error.empty()) {
                fmt::print(stderr,  "导入失败：{:s}\n", st.error.c_str());
                return 1;
            }
            if (dry_run) fmt::print("确认无误后去掉 --dry-run 再跑一次。\n");
        } else {
            slapi::StateStore store;
            std::string open_err;
            if (!store.open(dst, open_err)) {
                fmt::print(stderr,  "打不开库 {:s}：{:s}\n", dst.c_str(), open_err.c_str());
                return 1;
            }
            if (compact_db) {
                std::string cerr;
                if (!store.compact(cerr)) {
                    fmt::print(stderr,  "整理失败：{:s}\n", cerr.c_str());
                    return 1;
                }
                fmt::print("已整理库文件（VACUUM）\n");
            }
            if (days < 0) days = 0;
            if (days > 36500) days = 36500;
            slapi::HistorySummary sum;
            std::string qerr;
            if (!store.history_query(days, sum, qerr)) {
                fmt::print(stderr,  "读取失败：{:s}\n", qerr.c_str());
                return 1;
            }
            const char* range_desc = days == 0 ? "全部" : (days == 1 ? "最近 24 小时" : "最近若干天");
            if (days >= 2) {
                fmt::print("库：{:s}（最近 {:d} 天）\n", dst.c_str(), days);
            } else {
                fmt::print("库：{:s}（{:s}）\n", dst.c_str(), range_desc);
            }
            fmt::print("请求 {:d}，成功 {:d}，失败 {:d}，tokens {:d}（输入 {:d} / 输出 {:d}）\n",
                        sum.requests, sum.ok, sum.fail, sum.tokens, sum.prompt_tokens,
                        sum.completion_tokens);
            fmt::print("首字延迟：平均 {:.0f} ms，P50 {:.0f} ms，P95 {:.0f} ms；活跃服务商 {:d}，活跃模型 {:d}\n\n",
                        sum.avg_ttfb_ms, sum.p50_ttfb_ms, sum.p95_ttfb_ms, sum.active_providers,
                        sum.active_models);
            if (!sum.providers.empty()) {
                fmt::print("{:<20s} {:10s} {:10s} {:10s} {:12s} {:10s} {:10s} {:10s}\n",
                            "provider", "请求", "成功", "失败", "tokens", "首字(ms)", "P50(ms)", "P95(ms)");
                for (const auto& g : sum.providers) {
                    fmt::print("{:<20s} {:10d} {:10d} {:10d} {:12d} {:10.0f} {:10.0f} {:10.0f}\n",
                                g.name.c_str(), g.requests, g.ok, g.fail, g.tokens,
                                g.avg_ttfb_ms, g.p50_ttfb_ms, g.p95_ttfb_ms);
                }
                fmt::print("\n");
            }
            if (!sum.models.empty()) {
                fmt::print("{:<32s} {:10s} {:10s} {:10s} {:12s} {:10s} {:10s} {:10s}\n",
                            "model", "请求", "成功", "失败", "tokens", "首字(ms)", "P50(ms)", "P95(ms)");
                for (const auto& g : sum.models) {
                    fmt::print("{:<32s} {:10d} {:10d} {:10d} {:12d} {:10.0f} {:10.0f} {:10.0f}\n",
                                g.name.c_str(), g.requests, g.ok, g.fail, g.tokens,
                                g.avg_ttfb_ms, g.p50_ttfb_ms, g.p95_ttfb_ms);
                }
                fmt::print("\n");
            }
            if (days == 1) {
                if (sum.hours.empty()) {
                    fmt::print("（这段时间没有记录）\n");
                } else {
                    fmt::print("{:<20s} {:10s} {:10s} {:10s} {:12s}\n", "小时", "请求", "成功", "失败",
                                "tokens");
                    char label[32] = {0};
                    for (const auto& h : sum.hours) {
                        std::tm tm{};
                        const std::time_t t = static_cast<std::time_t>(h.hour_ts);
#ifdef _WIN32
                        localtime_s(&tm, &t);
#else
                        localtime_r(&t, &tm);
#endif
                        std::strftime(label, sizeof(label), "%m-%d %H:00", &tm);
                        fmt::print("{:<20s} {:10d} {:10d} {:10d} {:12d}\n", label, h.requests, h.ok,
                                    h.fail, h.tokens);
                    }
                }
            } else if (sum.days.empty()) {
                fmt::print("（这段时间没有记录）\n");
            } else {
                fmt::print("{:<12s} {:10s} {:10s} {:10s} {:12s}\n", "日期", "请求", "成功", "失败",
                            "tokens");
                for (const auto& d : sum.days) {
                    fmt::print("{:<12s} {:10d} {:10d} {:10d} {:12d}\n", d.date.c_str(),
                                d.requests, d.ok, d.fail, d.tokens);
                }
            }
        }
        return 0;
    }

    if (port > 0) config.server.port = port;

    if (command == "doctor") {
        fmt::print("配置文件：{:s}\n", path.string().c_str());
        fmt::print("监听地址：{:s}:{:d}\n", config.server.bind.c_str(), config.server.port);
        fmt::print("状态库：{:s}\n",
                    config.server.state_db.empty() ? "（关闭，仅内存）"
                                                   : config.server.state_db.c_str());
        if (config.server.api_token.empty()) {
            fmt::print("下游鉴权：未启用（任何本机进程都能调用；需要时配 server.api_token）\n");
        } else {
            fmt::print("下游鉴权：已启用（Bearer / x-api-key，token {:d} 字符）\n",
                        config.server.api_token.size());
        }
        fmt::print("配置热重载：开启（2 秒轮询文件变化{:s}）\n",
#ifdef SIGHUP
                    "，也可 kill -HUP"
#else
                    ""
#endif
        );
        fmt::print("provider 数量：{:d}\n", config.providers.size());
        if (config.server.proxy.empty()) {
            fmt::print("上游代理：无（直连）\n");
        } else {
            fmt::print("上游代理：{:s}\n", config.server.proxy.c_str());
            // 只有配了全局代理时，"绕过代理直连"才是一条有意义的信息。
            std::size_t direct = 0;
            for (const auto& p : config.providers) {
                if (slapi::effective_proxy(config.server, p).empty()) ++direct;
            }
            if (direct > 0) {
                fmt::print("          其中 {:d} 家直连（provider 里写了 off）\n", direct);
            }
        }
        if (config.server.discover_models) {
            fmt::print("模型目录：自动发现开启（每 {:d} 秒向上游 /models 取一次，只做并集）\n",
                        config.server.discover_interval);
        } else {
            fmt::print("模型目录：只用配置里写的 models（需要自动补全时开 discover_models）\n");
        }
        for (const auto& provider : config.providers) {
            fmt::print("  - {:<12s} -> {:s}  ({:d} 个模型, 密钥 {:d} 个, 权重 {:.2f}, 优先级 {:d}",
                        provider.name.c_str(), provider.base_url.c_str(),
                        provider.models.size(), provider.api_keys.size(),
                        provider.weight, provider.priority);
            if (provider.rpm > 0) fmt::print(", rpm {:d}", provider.rpm);
            if (provider.rpd > 0) fmt::print(", rpd {:d}", provider.rpd);
            if (provider.tpm > 0) fmt::print(", tpm {:d}", provider.tpm);
            fmt::print(")\n");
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
        if (!config.server.proxy.empty()) {
            LOG_INFO("代理 : {}", config.server.proxy);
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
