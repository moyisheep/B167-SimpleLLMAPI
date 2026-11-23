#include "route/router.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "common/log.h"

namespace slapi {
namespace {

using Clock = std::chrono::steady_clock;

constexpr std::chrono::seconds kWindowMinute{60};
constexpr std::chrono::seconds kWindowDay{24 * 60 * 60};

std::chrono::seconds backoff_for(int failures) {
    const int exponent = std::min(failures > 0 ? failures - 1 : 0, 6);
    const int seconds  = std::min(5 * (1 << exponent), 300);
    return std::chrono::seconds(seconds);
}

} // namespace

Router::Router(const AppConfig& config) : config_(config) {
    providers_.reserve(config_.providers.size());

    for (const ProviderConfig& provider : config_.providers) {
        ProviderState state;
        state.config = &provider;

        if (provider.api_keys.empty()) {
            // 没有密钥也保留一个空槽位，方便本地无鉴权的上游。
            KeyState key;
            state.keys.push_back(std::move(key));
        } else {
            for (const std::string& raw : provider.api_keys) {
                KeyState key;
                key.key = raw;
                state.keys.push_back(std::move(key));
            }
        }

        providers_.push_back(std::move(state));
    }
}

void Router::refresh_window(KeyState& key, Clock::time_point now) const {
    if (key.minute_start.time_since_epoch().count() == 0 ||
        now - key.minute_start >= kWindowMinute) {
        key.minute_start    = now;
        key.minute_requests = 0;
    }
    if (key.day_start.time_since_epoch().count() == 0 || now - key.day_start >= kWindowDay) {
        key.day_start    = now;
        key.day_requests = 0;
    }
}

double Router::quota_ratio(const ProviderState& provider, const KeyState& key) const {
    const ProviderConfig& cfg = *provider.config;

    double ratio = 1.0;
    if (cfg.rpm > 0) {
        const double left = static_cast<double>(cfg.rpm - key.minute_requests) /
                            static_cast<double>(cfg.rpm);
        ratio = std::min(ratio, std::max(0.0, left));
    }
    if (cfg.rpd > 0) {
        const double left = static_cast<double>(cfg.rpd - key.day_requests) /
                            static_cast<double>(cfg.rpd);
        ratio = std::min(ratio, std::max(0.0, left));
    }
    return ratio;
}

double Router::quality(const KeyState& key) const {
    // 拉普拉斯平滑：样本少时接近 1，一次失败不会直接弃用整家。
    const double success_rate =
        static_cast<double>(key.successes + 1) /
        static_cast<double>(key.successes + key.fails + 2);

    const double latency_factor =
        key.has_latency ? 1.0 / (1.0 + key.latency_ms / 1000.0) : 1.0;

    return success_rate * latency_factor;
}

std::vector<Candidate> Router::candidates_for(const std::string& model) {
    std::lock_guard<std::mutex> lock(mutex_);

    const Clock::time_point now = Clock::now();
    std::vector<Candidate> out;

    const bool want_all = model.empty() || model == "auto";

    for (std::size_t pi = 0; pi < providers_.size(); ++pi) {
        ProviderState& provider = providers_[pi];
        const ProviderConfig& cfg = *provider.config;

        if (provider.cooldown_until > now) {
            LOG_DEBUG("跳过 {}：冷却中", cfg.name);
            continue;
        }
        if (cfg.models.empty()) continue;

        std::size_t matched = 0;
        if (!want_all) {
            auto it = std::find(cfg.models.begin(), cfg.models.end(), model);
            if (it == cfg.models.end()) continue;
            matched = static_cast<std::size_t>(it - cfg.models.begin());
        }

        for (std::size_t ki = 0; ki < provider.keys.size(); ++ki) {
            KeyState& key = provider.keys[ki];

            if (key.disabled) continue;
            if (key.cooldown_until > now) continue;

            refresh_window(key, now);

            const double ratio = quota_ratio(provider, key);
            if (ratio <= 0.0) continue;

            const double base = cfg.weight * ratio * quality(key);

            const auto emit = [&](const std::string& model_name) {
                Candidate candidate;
                candidate.provider_index = pi;
                candidate.key_index      = ki;
                candidate.model          = model_name;
                candidate.api_key        = key.key;
                candidate.base_url       = cfg.base_url;
                candidate.provider_name  = cfg.name;
                candidate.score          = base;
                candidate.priority       = cfg.priority;
                candidate.last_used_seq  = key.last_used_seq;

                out.push_back(std::move(candidate));
            };

            if (want_all) {
                for (const std::string& m : cfg.models) emit(m);
            } else {
                emit(cfg.models[matched]);
            }
        }
    }

    std::stable_sort(out.begin(), out.end(), [](const Candidate& a, const Candidate& b) {
        // priority 是硬性的主次关系：配好的主力必须排在同级之前，
        // 否则历史成功率会把 fallback 推到主力前面，priority 形同虚设。
        if (a.priority != b.priority) return a.priority < b.priority;
        if (std::fabs(a.score - b.score) > 1e-9) return a.score > b.score;
        // 同级同分时优先用最久没被碰过的密钥，形成自然轮换。
        return a.last_used_seq < b.last_used_seq;
    });

    return out;
}

void Router::note_quota_consumed(const Candidate& candidate) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (candidate.provider_index >= providers_.size()) return;

    ProviderState& provider = providers_[candidate.provider_index];
    if (candidate.key_index >= provider.keys.size()) return;

    KeyState& key = provider.keys[candidate.key_index];
    refresh_window(key, Clock::now());

    ++key.minute_requests;
    ++key.day_requests;
    key.last_used_seq = ++seq_;
}

void Router::note_success(const Candidate& candidate, std::chrono::milliseconds ttfb) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (candidate.provider_index >= providers_.size()) return;

    ProviderState& provider = providers_[candidate.provider_index];
    if (candidate.key_index >= provider.keys.size()) return;

    KeyState& key = provider.keys[candidate.key_index];
    ++key.successes;
    key.failures = 0;

    const double ms = static_cast<double>(std::max<std::int64_t>(ttfb.count(), 0));
    if (!key.has_latency) {
        key.latency_ms  = ms;
        key.has_latency = true;
    } else {
        key.latency_ms = key.latency_ms * 0.7 + ms * 0.3;
    }

    provider.consecutive_failures = 0;
    provider.cooldown_until      = Clock::time_point{};
}

void Router::note_failure(const Candidate& candidate, int status, bool transport_error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (candidate.provider_index >= providers_.size()) return;

    ProviderState& provider = providers_[candidate.provider_index];
    if (candidate.key_index >= provider.keys.size()) return;

    KeyState& key = provider.keys[candidate.key_index];
    ++key.fails;
    ++key.failures;

    const Clock::time_point now = Clock::now();
    const bool auth_error = (status == 401 || status == 403);

    if (auth_error) {
        key.disabled       = true;
        key.cooldown_until = now + std::chrono::hours(1);
        LOG_WARN("{} 的密钥已停用（HTTP {}）", candidate.provider_name, status);
        return;
    }

    if (status == 429) {
        // 配额类错误：整家退避，同时这个密钥也退避。
        const std::chrono::seconds delay = backoff_for(key.failures);
        key.cooldown_until      = now + delay;
        provider.cooldown_until = now + delay;
        LOG_WARN("{} 触发限流，退避 {}s", candidate.provider_name, delay.count());
        return;
    }

    if (transport_error || status >= 500) {
        const std::chrono::seconds delay = backoff_for(std::min(key.failures, 4));
        key.cooldown_until = now + delay;
        ++provider.consecutive_failures;
        if (provider.consecutive_failures >= 3) {
            provider.cooldown_until = now + std::chrono::seconds(30);
            LOG_WARN("{} 连续失败 {} 次，整家退避 30s",
                     candidate.provider_name, provider.consecutive_failures);
        }
        return;
    }

    // 4xx 客户端错误不算 provider 的锅，只记一笔，不进冷却。
}

} // namespace slapi
