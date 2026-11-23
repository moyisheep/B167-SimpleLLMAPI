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
};

struct ProviderConfig {
    std::string              name;
    std::string              base_url;
    std::string              api_key;
    std::vector<std::string> models;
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

/// api_key 为空时，尝试用环境变量 SIMPLELLMAPI_<PROVIDER>_KEY 补上。
void resolve_api_key_from_env(ProviderConfig& provider);

} // namespace slapi
