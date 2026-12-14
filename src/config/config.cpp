#include "config/config.h"

#include <toml++/toml.hpp>

#include <cctype>
#include <cstdint>
#include <cstdlib>
#include <fstream>
#include <system_error>

#include "common/log.h"

namespace slapi {
namespace {

std::string upper_snake(std::string_view name) {
    std::string out;
    out.reserve(name.size());
    for (const char c : name) {
        if (std::isalnum(static_cast<unsigned char>(c))) {
            out.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(c))));
        } else {
            out.push_back('_');
        }
    }
    return out;
}

} // namespace

std::filesystem::path default_config_path() {
    const char* env = nullptr;
#ifdef _WIN32
    env = std::getenv("APPDATA");
    if (env && *env) {
        return std::filesystem::path(env) / "SimpleLLMAPI" / "simplellmapi.toml";
    }
#else
    env = std::getenv("XDG_CONFIG_HOME");
    if (env && *env) {
        return std::filesystem::path(env) / "simplellmapi" / "simplellmapi.toml";
    }
    env = std::getenv("HOME");
    if (env && *env) {
        return std::filesystem::path(env) / ".config" / "simplellmapi" / "simplellmapi.toml";
    }
#endif
    return std::filesystem::current_path() / "simplellmapi.toml";
}

void resolve_api_key_from_env(ProviderConfig& provider) {
    if (!provider.api_keys.empty()) return;

    if (!provider.api_key.empty()) {
        provider.api_keys.push_back(provider.api_key);
        return;
    }

    const std::string var = "SIMPLELLMAPI_" + upper_snake(provider.name) + "_KEY";
    if (const char* value = std::getenv(var.c_str()); value && *value) {
        provider.api_keys.push_back(value);
        LOG_DEBUG("provider '{}' 的密钥来自环境变量 {}", provider.name, var);
    }
}

bool load_config(const std::filesystem::path& path, AppConfig& out, std::string& err) {
    out = {};
    out.source_path = path;

    if (!std::filesystem::exists(path)) {
        err = fmt::format("配置文件不存在：{}", path.string());
        return false;
    }

    toml::table root;
    try {
        root = toml::parse_file(path.string());
    } catch (const toml::parse_error& e) {
        err = fmt::format("TOML 解析失败（{}）：{}", path.string(), e.description());
        return false;
    }

    out.server.bind = root["server"]["bind"].value_or(std::string{"127.0.0.1"});
    out.server.port = static_cast<int>(root["server"]["port"].value_or(std::int64_t{8787}));
    out.server.max_header =
        static_cast<std::size_t>(root["server"]["max_header_bytes"].value_or(std::int64_t{65536}));
    out.server.max_body =
        static_cast<std::size_t>(root["server"]["max_body_bytes"].value_or(std::int64_t{16777216}));

    if (out.server.port <= 0 || out.server.port > 65535) {
        err = fmt::format("端口不合法：{}", out.server.port);
        return false;
    }

    out.server.state_db = root["server"]["state_db"].value_or(std::string{});
    if (out.server.state_db == "off" || out.server.state_db == "-") {
        out.server.state_db.clear();   // 显式关闭持久化
    } else if (out.server.state_db.empty()) {
        // 默认和配置文件放一起，卸载/迁移时不会残留到系统目录。
        std::filesystem::path parent = path.parent_path();
        if (parent.empty()) parent = ".";
        out.server.state_db = (parent / "simplellmapi-state.db").string();
    }

    // 下游鉴权：配置里写了就用它，否则看环境变量（方便开机脚本里注入，不落到文件）。
    out.server.api_token = root["server"]["api_token"].value_or(std::string{});
    if (out.server.api_token.empty()) {
        if (const char* env = std::getenv("SIMPLELLMAPI_TOKEN"); env && *env) {
            out.server.api_token = env;
        }
    }

    // 模型目录自动发现：默认关，开了就定时问上游 /models 并把新模型并进来。
    out.server.discover_models = root["server"]["discover_models"].value_or(false);
    out.server.discover_interval =
        static_cast<int>(root["server"]["discover_interval"].value_or(std::int64_t{600}));
    if (out.server.discover_interval < 30) {
        LOG_WARN("discover_interval={} 太小，按 30 秒处理", out.server.discover_interval);
        out.server.discover_interval = 30;
    }

    // 上游代理：可写 http://host:port、socks5h://host:port，带账号就写进 URL。
    out.server.proxy = root["server"]["proxy"].value_or(std::string{});

    if (const toml::array* providers = root["provider"].as_array()) {
        for (const toml::node& node : *providers) {
            const toml::table* table = node.as_table();
            if (!table) continue;

            ProviderConfig p;
            // 用 operator[] 取 node_view：键不存在时是空视图，value_or 给默认值，
            // 比 get()->value_or() 少一个空指针解引用的坑。
            p.name     = (*table)["name"].value_or(std::string{});
            p.base_url = (*table)["base_url"].value_or(std::string{});
            p.api_key  = (*table)["api_key"].value_or(std::string{});
            p.weight   = (*table)["weight"].value_or(1.0);
            p.priority = static_cast<int>((*table)["priority"].value_or(std::int64_t{1}));
            p.rpm      = static_cast<int>((*table)["rpm"].value_or(std::int64_t{0}));
            p.rpd      = static_cast<int>((*table)["rpd"].value_or(std::int64_t{0}));
            p.tpm      = static_cast<int>((*table)["tpm"].value_or(std::int64_t{0}));
            p.proxy    = (*table)["proxy"].value_or(std::string{});

            if (const toml::node* keys = table->get("api_keys")) {
                if (const toml::array* arr = keys->as_array()) {
                    for (const toml::node& k : *arr) {
                        if (auto v = k.value<std::string>(); v && !v->empty()) {
                            p.api_keys.push_back(*v);
                        }
                    }
                }
            }

            if (const toml::node* models = table->get("models")) {
                if (const toml::array* arr = models->as_array()) {
                    for (const toml::node& m : *arr) {
                        if (auto v = m.value<std::string>()) p.models.push_back(*v);
                    }
                }
            }

            if (p.name.empty() || p.base_url.empty()) {
                err = "provider 缺少 name 或 base_url";
                return false;
            }
            while (!p.base_url.empty() && p.base_url.back() == '/') p.base_url.pop_back();

            resolve_api_key_from_env(p);
            out.providers.push_back(std::move(p));
        }
    }

    return true;
}

bool write_default_config(const std::filesystem::path& path, std::string& err) {
    std::error_code ec;

    if (path.empty()) {
        err = "配置路径为空";
        return false;
    }

    // 已经存在就当成功，绝不覆盖用户已经填好的上游信息。
    if (std::filesystem::exists(path, ec)) {
        if (std::filesystem::is_directory(path, ec)) {
            err = fmt::format("配置路径是一个目录：{}", path.string());
            return false;
        }
        return true;
    }

    const std::filesystem::path parent = path.parent_path();
    if (!parent.empty()) {
        std::filesystem::create_directories(parent, ec);
        if (ec) {
            err = fmt::format("创建配置目录失败：{}（{}）", parent.string(), ec.message());
            return false;
        }
    }

    // 建好目录再确认一次，免得正好跟别人抢同一个文件。
    if (std::filesystem::exists(path, ec)) return true;

    const std::string text =
        R"CONFIG(# SimpleLLMAPI 默认配置（首次启动时自动生成）
#
# 这是一份骨架：服务能起来，但还没配任何上游，
# 所以 /v1/models 是空的，转发请求会失败。
# 取消下面 [[provider]] 的注释并填上密钥即可使用。
#
# 完整示例见 config/simplellmapi.example.toml。

[server]
# 只绑回环地址，Windows 不会弹防火墙。
bind = "127.0.0.1"
# 监听端口。
port = 8787
# 路由状态库（冷却、配额计数等）。留空 = 与本文件同目录；
# 填 "off" 表示不持久化，只放内存。
state_db = ""
# 下游鉴权 token。留空 = 不校验（只绑回环时够用）；
# 填了就要求除 /healthz 外的请求带 Authorization: Bearer <token> 或 x-api-key。
api_token = ""

# 模型目录自动发现：开着就定时 GET 每家上游的 /models，
# 把没写进下面的模型并进来（只做并集，不会删掉手写的）。
discover_models = false
# 自动刷新间隔，秒，最小 30。
discover_interval = 600

# ---------------------------------------------------------------------------
# 每个 [[provider]] 是一路上游，可以加多段，不用改代码。
#
# 取消注释并填上密钥即可使用：
#   name     = 这家上游的名字，日志和 /v1/models 里用它区分
#   base_url = 上游的 OpenAI 兼容地址
#   models   = 这家提供的模型名列表
#   api_keys = 密钥池，多个 key 会在同一家内部轮换；只写一个也可以用 api_key
#
# [[provider]]
# name     = "my-provider"
# base_url = "https://example.com/v1"
# models   = ["some-model"]
# api_keys = ["sk-在这里填你的密钥"]
# priority = 1
# weight   = 1.0
)CONFIG";

    std::ofstream file(path, std::ios::binary | std::ios::trunc);
    if (!file) {
        err = fmt::format("打不开配置文件：{}", path.string());
        return false;
    }
    file.write(text.data(), static_cast<std::streamsize>(text.size()));
    file.close();
    if (!file) {
        err = fmt::format("写配置文件失败：{}", path.string());
        return false;
    }

    return true;
}

std::string effective_proxy(const ServerConfig& server, const ProviderConfig& provider) {
    if (provider.proxy.empty()) return server.proxy;
    if (provider.proxy == "off" || provider.proxy == "none" || provider.proxy == "direct") {
        return {};
    }
    return provider.proxy;
}

} // namespace slapi
