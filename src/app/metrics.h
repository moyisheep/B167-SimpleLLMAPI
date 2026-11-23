#pragma once

#include <chrono>
#include <cstddef>
#include <ctime>
#include <deque>
#include <string>
#include <unordered_map>

namespace slapi {

/// 一条请求的摘要，给界面用的"最近请求"流。
struct RecentRequest {
    long long   epoch_s = 0;
    std::string provider;
    std::string model;
    int         status  = 0;
    long        ttfb_ms = 0;
    bool        ok      = false;
};

struct ProviderMetric {
    long ok   = 0;
    long fail = 0;
};

struct ModelMetric {
    long count       = 0;
    long err         = 0;
    long ttfb_sum_ms = 0;
    long ttfb_n      = 0;
};

/// 运行期计数。只在 io 线程使用，所以不加锁。
class Metrics {
public:
    explicit Metrics(std::chrono::steady_clock::time_point started =
                         std::chrono::steady_clock::now())
        : started_(started) {}

    void note_request() { ++requests_; }

    void note_attempt(const std::string& provider, const std::string& model, int status,
                      long ttfb_ms, bool ok) {
        if (ok) {
            ++providers_[provider].ok;
        } else {
            ++providers_[provider].fail;
        }

        ModelMetric& m = models_[model];
        ++m.count;
        if (!ok) ++m.err;
        if (ok && ttfb_ms > 0) {
            m.ttfb_sum_ms += ttfb_ms;
            ++m.ttfb_n;
        }

        RecentRequest r;
        r.epoch_s  = static_cast<long long>(std::time(nullptr));
        r.provider = provider;
        r.model    = model;
        r.status   = status;
        r.ttfb_ms  = ttfb_ms;
        r.ok       = ok;
        recent_.push_back(std::move(r));
        if (recent_.size() > kRecentMax) recent_.pop_front();
    }

    void note_end(bool ok) {
        if (ok) {
            ++ok_;
        } else {
            ++fail_;
        }
    }

    long requests() const { return requests_; }
    long ok() const { return ok_; }
    long fail() const { return fail_; }

    const std::unordered_map<std::string, ProviderMetric>& providers() const { return providers_; }
    const std::unordered_map<std::string, ModelMetric>&    models() const { return models_; }
    const std::deque<RecentRequest>&                        recent() const { return recent_; }

    long uptime_seconds() const {
        return static_cast<long>(std::chrono::duration_cast<std::chrono::seconds>(
                                     std::chrono::steady_clock::now() - started_)
                                     .count());
    }

    static constexpr std::size_t kRecentMax = 40;

private:
    std::chrono::steady_clock::time_point started_;
    long                                  requests_ = 0;
    long                                  ok_       = 0;
    long                                  fail_     = 0;
    std::unordered_map<std::string, ProviderMetric> providers_;
    std::unordered_map<std::string, ModelMetric>    models_;
    std::deque<RecentRequest>                       recent_;
};

} // namespace slapi
