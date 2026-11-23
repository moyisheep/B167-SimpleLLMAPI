#pragma once

#include <string>

#include "config/config.h"

namespace slapi {

struct Route {
    const ProviderConfig* provider       = nullptr;
    std::string           upstream_model;
};

/// M1 路由：精确匹配模型名；"auto" 取第一个 provider 的第一个模型。
bool resolve_route(const AppConfig& config,
                   const std::string& requested_model,
                   Route& out,
                   std::string& err);

} // namespace slapi
