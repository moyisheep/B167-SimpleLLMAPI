#include "proxy/catalog.h"

#include <curl/curl.h>

#include <algorithm>

#include "common/json.h"

namespace slapi {
namespace {

std::size_t write_cb(char* data, std::size_t size, std::size_t nmemb, void* user) {
    auto* body = static_cast<std::string*>(user);
    const std::size_t bytes = size * nmemb;
    // 目录列表很小，给个上限免得对端乱写把内存吃掉。
    if (body->size() + bytes > 4 * 1024 * 1024) return 0;
    body->append(data, bytes);
    return bytes;
}

std::string join_models_url(const std::string& base_url) {
    std::string url = base_url;
    if (!url.empty() && url.back() == '/') url.pop_back();
    url += "/models";
    return url;
}

} // namespace

ModelCatalog fetch_model_catalog(const std::string& base_url, const std::string& api_key,
                                 const std::string& proxy, long connect_timeout_ms,
                                 long total_timeout_ms) {
    ModelCatalog out;
    if (base_url.empty()) {
        out.error = "base_url 为空";
        return out;
    }

    CURL* easy = curl_easy_init();
    if (!easy) {
        out.error = "curl_easy_init 失败";
        return out;
    }

    const std::string url = join_models_url(base_url);

    curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Accept: application/json");
    // 不让中间层压缩：解压要额外一次全量拷贝，目录响应本来就小。
    headers = curl_slist_append(headers, "Accept-Encoding: identity");
    if (!api_key.empty()) {
        headers =
            curl_slist_append(headers, ("Authorization: Bearer " + api_key).c_str());
    }

    std::string body;
    curl_easy_setopt(easy, CURLOPT_URL, url.c_str());
    curl_easy_setopt(easy, CURLOPT_HTTPGET, 1L);
    curl_easy_setopt(easy, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(easy, CURLOPT_WRITEFUNCTION, &write_cb);
    curl_easy_setopt(easy, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(easy, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(easy, CURLOPT_CONNECTTIMEOUT_MS, connect_timeout_ms);
    curl_easy_setopt(easy, CURLOPT_TIMEOUT_MS, total_timeout_ms);
    curl_easy_setopt(easy, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_1_1);
    curl_easy_setopt(easy, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(easy, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(easy, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(easy, CURLOPT_USERAGENT, "SimpleLLMAPI");
    if (!proxy.empty()) {
        curl_easy_setopt(easy, CURLOPT_PROXY, proxy.c_str());
    }

    const CURLcode rc = curl_easy_perform(easy);
    long             status = 0;
    curl_easy_getinfo(easy, CURLINFO_RESPONSE_CODE, &status);

    curl_slist_free_all(headers);
    curl_easy_cleanup(easy);

    if (rc != CURLE_OK) {
        out.error = curl_easy_strerror(rc);
        return out;
    }
    if (status < 200 || status >= 300) {
        out.error = "HTTP " + std::to_string(status);
        return out;
    }

    // 去掉空串与重复，保留上游返回的顺序。
    std::vector<std::string> unique;
    for (std::string& id : json_collect_strings(body, "id")) {
        if (id.empty()) continue;
        if (std::find(unique.begin(), unique.end(), id) != unique.end()) continue;
        unique.push_back(std::move(id));
    }
    out.models = std::move(unique);

    out.ok = !out.models.empty();
    if (!out.ok) out.error = "响应里没有模型列表（不是 OpenAI 兼容的 /models？）";
    return out;
}

} // namespace slapi
