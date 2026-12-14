#pragma once

#include <cstddef>
#include <filesystem>
#include <string>
#include <vector>

namespace slapi {

struct ServerConfig {
    std::string bind       = "127.0.0.1";
    int         port       = 8787;
    std::size_t max_header = 64 * 1024;
    std::size_t max_body   = 16 * 1024 * 1024;
    /// 路由状态库（SQLite）。空值表示不持久化，由 load_config 填默认路径。
    std::string state_db;
    /// 下游鉴权 token。为空表示不校验（默认，只绑回环时够用）。
    /// 在校验开启时，除 /healthz 之外的路径都必须带 `Authorization: Bearer <token>`
    /// 或 `x-api-key`；配了 SIMPLELLMAPI_TOKEN 环境变量时，配置留空即自动取它。
    std::string api_token;
    /// 从上游 `GET {base_url}/models` 自动补全模型列表（默认关）。
    /// 只做并集：配置里手写的模型不会因为上游没返回而被删掉。
    bool discover_models = false;
    /// 自动刷新间隔，秒。最小值 30。
    int discover_interval = 600;
    /// 所有上游默认走的 HTTP 代理，例如 http://127.0.0.1:7890 或 socks5h://127.0.0.1:1080。
    /// 空表示直连。provider 里可以单独覆盖或写 "off" 绕过。
    std::string proxy;
};

struct ProviderConfig {
    std::string              name;
    std::string              base_url;
    /// 单密钥写法，会并入 api_keys。
    std::string              api_key;
    /// 密钥池，多个密钥在同一个 provider 内轮换。
    std::vector<std::string> api_keys;
    std::vector<std::string> models;

    /// 路由打分时的权重，越大越优先。
    double weight = 1.0;
    /// 数值越小越优先（同分时的次序参考）。
    int    priority = 1;
    /// 每分钟请求上限，0 表示不限。
    int    rpm = 0;
    /// 每天请求上限，0 表示不限。
    int    rpd = 0;
    /// 每分钟 token 上限（按密钥计），0 表示不限。
    int    tpm = 0;
    /// 这一家单独用的代理。空 = 继承 server.proxy；
    /// "off"/"none"/"direct" = 这家直连，绕过全局代理。
    std::string proxy;
};

struct AppConfig {
    ServerConfig                server;
    std::vector<ProviderConfig> providers;
    std::filesystem::path       source_path;
};

/// 依次尝试：命令行指定 -> 标准用户配置目录 -> 当前工作目录。
std::filesystem::path default_config_path();

/// 读取并校验配置。失败时 err 里带原因。
bool load_config(const std::filesystem::path& path, AppConfig& out, std::string& err);

/// 配置不存在时写一份带注释的默认配置（可用的最小骨架）。
/// 已存在则不覆盖。成功返回 true。
bool write_default_config(const std::filesystem::path& path, std::string& err);

/// api_key 为空时，尝试用环境变量 SIMPLELLMAPI_<PROVIDER>_KEY 补上。
void resolve_api_key_from_env(ProviderConfig& provider);

/// 算出某个 provider 实际用的代理：provider 留空继承 server，写 off/none/direct 表示直连。
std::string effective_proxy(const ServerConfig& server, const ProviderConfig& provider);

} // namespace slapi
