#include "app/agent.h"

#include <fmt/format.h>

#include <string>

#include "common/json.h"
#include "common/log.h"
#include "http/response.h"
#include "proxy/upstream.h"
#include "route/router.h"

#ifndef SIMPLELLMAPI_VERSION
#define SIMPLELLMAPI_VERSION "0.1.0"
#endif

namespace slapi {
namespace {

std::string error_json(std::string_view message, std::string_view type) {
    return fmt::format(R"({{"error":{{"message":"{}","type":"{}"}}}})",
                       json_escape(message), json_escape(type));
}

std::string bad_request(std::string_view message) {
    return error_json(message, "invalid_request_error");
}

std::string proxy_error(std::string_view message) {
    return error_json(message, "proxy_error");
}

} // namespace

Agent::Agent(asio::io_context& io, AppConfig config)
    : io_(io), config_(std::move(config)) {
    upstream_ = std::make_shared<UpstreamEngine>(io_);
    upstream_->start();
}

Agent::~Agent() { shutdown(); }

void Agent::shutdown() {
    if (upstream_) upstream_->stop();
}

void Agent::handle(const HttpRequest& request, std::shared_ptr<Response> response) {
    const std::string_view path = request.path();

    if (path == "/healthz") {
        handle_health(std::move(response));
        return;
    }
    if (path == "/v1/models") {
        if (request.method != "GET") {
            response->send_json(405, bad_request("只支持 GET"));
            return;
        }
        handle_models(std::move(response));
        return;
    }
    if (path == "/v1/chat/completions") {
        if (request.method != "POST") {
            response->send_json(405, bad_request("只支持 POST"));
            return;
        }
        handle_chat(request, std::move(response));
        return;
    }
    if (path == "/") {
        response->send_json(
            200,
            fmt::format(
                R"({{"name":"SimpleLLMAPI","version":"{}","endpoints":["/v1/models","/v1/chat/completions","/healthz"]}})",
                SIMPLELLMAPI_VERSION));
        return;
    }

    response->send_json(404, bad_request(fmt::format("没有这个路径：{}", path)));
}

void Agent::handle_health(std::shared_ptr<Response> response) {
    response->send_json(
        200,
        fmt::format(R"({{"status":"ok","version":"{}","providers":{}}})",
                    SIMPLELLMAPI_VERSION, config_.providers.size()));
}

void Agent::handle_models(std::shared_ptr<Response> response) {
    std::string json;
    json.reserve(64 + config_.providers.size() * 128);
    json += R"({"object":"list","data":[)";

    bool first = true;
    for (const ProviderConfig& provider : config_.providers) {
        for (const std::string& model : provider.models) {
            if (!first) json += ",";
            first = false;
            json += fmt::format(R"({{"id":"{}","object":"model","owned_by":"{}"}})",
                                json_escape(model), json_escape(provider.name));
        }
    }

    json += "]}";
    response->send_json(200, std::move(json));
}

void Agent::handle_chat(const HttpRequest& request, std::shared_ptr<Response> response) {
    std::string requested_model;
    if (!json_get_top_string(request.body, "model", requested_model)) {
        response->send_json(400, bad_request("请求体缺少字符串字段 model"));
        return;
    }

    Route route;
    std::string route_error;
    if (!resolve_route(config_, requested_model, route, route_error)) {
        response->send_json(400, bad_request(route_error));
        return;
    }
    if (!route.provider) {
        response->send_json(500, proxy_error("路由结果为空"));
        return;
    }

    // 客户端可以写 "auto"，真正发给上游时换成具体模型名。
    std::string body = request.body;
    if (requested_model != route.upstream_model) {
        if (!json_replace_top_string(body, "model", route.upstream_model)) {
            response->send_json(400, bad_request("无法改写请求体里的 model 字段"));
            return;
        }
    }

    UpstreamRequest upstream_request;
    upstream_request.url  = route.provider->base_url + "/chat/completions";
    upstream_request.body = std::move(body);

    upstream_request.headers.emplace_back("Content-Type", "application/json");
    upstream_request.headers.emplace_back("Accept", "text/event-stream");
    // 明确要求不压缩：SSE 一旦被 gzip 包住，中间层就会缓冲，首字延迟明显变差。
    upstream_request.headers.emplace_back("Accept-Encoding", "identity");
    if (!route.provider->api_key.empty()) {
        upstream_request.headers.emplace_back(
            "Authorization", "Bearer " + route.provider->api_key);
    }

    auto callbacks = std::make_shared<UpstreamCallbacks>();

    callbacks->on_begin = [response](int status, std::string content_type) {
        if (response->closed()) return;
        response->begin_chunked(status, content_type);
    };

    callbacks->on_chunk = [response](std::string chunk) {
        if (response->closed()) return;
        response->write_chunk(chunk);
    };

    callbacks->on_end = [response](bool curl_ok, int status, std::string error) {
        if (response->closed()) return;

        if (!response->headers_sent()) {
            if (!curl_ok) {
                response->send_json(502, proxy_error(error.empty() ? "上游请求失败" : error));
                return;
            }
            // 上游返回了空体（204 / 极少见的空响应）。
            response->send_json(status > 0 ? status : 200, "");
            return;
        }
        response->end_chunked();
    };

    LOG_DEBUG("转发 {} model={} -> {}", request.path(),
              requested_model, route.upstream_model);
    LOG_DEBUG("上游 {}", upstream_request.url);

    upstream_->submit(std::move(upstream_request), std::move(callbacks));
}

} // namespace slapi
