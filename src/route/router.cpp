#include "route/router.h"

#include <fmt/format.h>

namespace slapi {

bool resolve_route(const AppConfig& config,
                   const std::string& requested_model,
                   Route& out,
                   std::string& err) {
    if (config.providers.empty()) {
        err = "还没有配置任何 provider";
        return false;
    }

    if (requested_model.empty() || requested_model == "auto") {
        const ProviderConfig& first = config.providers.front();
        if (first.models.empty()) {
            err = "model=auto 需要该 provider 至少配置一个模型";
            return false;
        }
        out.provider       = &first;
        out.upstream_model = first.models.front();
        return true;
    }

    for (const ProviderConfig& provider : config.providers) {
        for (const std::string& model : provider.models) {
            if (model == requested_model) {
                out.provider       = &provider;
                out.upstream_model = model;
                return true;
            }
        }
    }

    err = fmt::format("未知模型：{}", requested_model);
    return false;
}

} // namespace slapi
