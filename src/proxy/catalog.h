#pragma once

#include <string>
#include <vector>

namespace slapi {

/// 一次模型目录拉取的结果。
struct ModelCatalog {
    bool                     ok = false;
    std::vector<std::string> models;
    std::string              error;
};

/// 同步 GET `{base_url}/models`，取 `data[].id`。
/// 会自己设好鉴权头、代理、超时和 `Accept-Encoding: identity`；
/// 调用方负责放到 io 线程之外执行。
ModelCatalog fetch_model_catalog(const std::string& base_url, const std::string& api_key,
                                 const std::string& proxy, long connect_timeout_ms,
                                 long total_timeout_ms);
} // namespace slapi
