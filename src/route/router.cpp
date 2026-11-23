#include "route/router.h"

#include <fmt/format.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <map>
#include <string_view>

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

/// 密钥指纹：只用来在库里对应同一把 key，不落明文。
std::string key_fingerprint(const std::string& key) {
    unsigned long long hash = 1469598103934665603ULL;   // FNV-1a 64
    for (const unsigned char c : key) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    return fmt::format("{:016x}", hash);
}

std::vector<std::string> split_tabs(std::string_view line) {    std::vector<std::string> out;
    std::size_t start = 0;
    while (true) {
        const std::size_t pos = line.find('\t', start);
        if (pos == std::string_view::npos) {
            out.emplace_back(line.substr(start));
            return out;
        }
        out.emplace_back(line.substr(start, pos - start));
        start = pos + 1;
    }
}

std::int64_t to_i64(const std::string& text) {
    return std::strtoll(text.c_str(), nullptr, 10);
}

std::chrono::milliseconds remaining_ms(Clock::time_point until, Clock::time_point now) {
    if (until <= now) return std::chrono::milliseconds{0};
    return std::chrono::duration_cast<std::chrono::milliseconds>(until - now);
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
        key.minute_tokens   = 0;
    }
    if (key.day_start.time_since_epoch().count() == 0 || now - key.day_start >= kWindowDay) {
        key.day_start    = now;
        key.day_requests = 0;
    }
}

double Router::quota_ratio(const ProviderState& provider, const KeyState& key,
                          std::size_t tokens_hint) const {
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
    if (cfg.tpm > 0) {
        // 只看 prompt 段：剩下的额度连 prompt 都装不下，才算这家没额度。
        const double used = static_cast<double>(key.minute_tokens) +
                            static_cast<double>(tokens_hint);
        const double left = (static_cast<double>(cfg.tpm) - used) /
                            static_cast<double>(cfg.tpm);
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

std::vector<Candidate> Router::candidates_for(const std::string& model, std::size_t tokens_hint) {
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

            const double ratio = quota_ratio(provider, key, tokens_hint);
            if (ratio <= 0.0) {
                LOG_DEBUG("跳过 {}：配额耗尽（rpm/rpd/tpm）", cfg.name);
                continue;
            }

            const double base = cfg.weight * ratio * quality(key);

            const auto emit = [&](const std::string& model_name) {
                Candidate candidate;
                candidate.provider_index = pi;
                candidate.key_index      = ki;
                candidate.model          = model_name;
                candidate.api_key        = key.key;
                candidate.base_url       = cfg.base_url;
                candidate.provider_name  = cfg.name;
                candidate.proxy          = effective_proxy(config_.server, cfg);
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
    dirty_.store(true, std::memory_order_relaxed);
}

long long Router::reserve_tokens(const Candidate& candidate, long long tokens) {
    if (tokens <= 0) return 0;

    std::lock_guard<std::mutex> lock(mutex_);
    if (candidate.provider_index >= providers_.size()) return 0;

    ProviderState& provider = providers_[candidate.provider_index];
    if (candidate.key_index >= provider.keys.size()) return 0;

    KeyState& key = provider.keys[candidate.key_index];
    refresh_window(key, Clock::now());

    const int tpm = provider.config->tpm;
    if (tpm > 0) {
        const long long cap = std::max<long long>(tpm / 4, 1);
        if (tokens > cap) tokens = cap;
    }

    key.minute_tokens += tokens;
    dirty_.store(true, std::memory_order_relaxed);
    return tokens;
}

void Router::settle_tokens(const Candidate& candidate, long long reserved, long long actual) {
    if (reserved == 0 && actual == 0) return;

    std::lock_guard<std::mutex> lock(mutex_);
    if (candidate.provider_index >= providers_.size()) return;

    ProviderState& provider = providers_[candidate.provider_index];
    if (candidate.key_index >= provider.keys.size()) return;

    KeyState& key = provider.keys[candidate.key_index];

    // 窗口可能已经滚过去了。滚动后旧的"预留"作废，但实际消耗确实发生过，
    // 就把它直接记到新窗口里，别漏计。
    const auto before = key.minute_start;
    refresh_window(key, Clock::now());
    const bool rolled = key.minute_start != before;

    key.minute_tokens += rolled ? actual : (actual - reserved);
    if (key.minute_tokens < 0) key.minute_tokens = 0;
    dirty_.store(true, std::memory_order_relaxed);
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
    dirty_.store(true, std::memory_order_relaxed);
}

void Router::note_failure(const Candidate& candidate, int status, bool transport_error) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (candidate.provider_index >= providers_.size()) return;

    ProviderState& provider = providers_[candidate.provider_index];
    if (candidate.key_index >= provider.keys.size()) return;

    KeyState& key = provider.keys[candidate.key_index];
    ++key.fails;
    ++key.failures;
    dirty_.store(true, std::memory_order_relaxed);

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

std::string Router::serialize_state() const {
    std::lock_guard<std::mutex> lock(mutex_);

    const Clock::time_point now = Clock::now();
    std::string out = "v2\n";

    for (const ProviderState& provider : providers_) {
        out += fmt::format("P\t{}\t{}\t{}\n", provider.config->name,
                           remaining_ms(provider.cooldown_until, now).count(),
                           provider.consecutive_failures);

        for (const KeyState& key : provider.keys) {
            const auto minute_remain = remaining_ms(key.minute_start + kWindowMinute, now);
            const auto day_remain    = remaining_ms(key.day_start + kWindowDay, now);

            out += fmt::format(
                "K\t{}\t{}\t{}\t{}\t{}\t{}\t{:.1f}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\t{}\n",
                provider.config->name, key_fingerprint(key.key),
                remaining_ms(key.cooldown_until, now).count(), key.failures, key.successes,
                key.fails, key.latency_ms, key.has_latency ? 1 : 0, key.disabled ? 1 : 0,
                key.minute_requests, minute_remain.count(), key.day_requests,
                day_remain.count(), key.last_used_seq, key.minute_tokens);
        }
    }

    return out;
}

std::size_t Router::restore_state(std::string_view data) {
    std::lock_guard<std::mutex> lock(mutex_);

    const std::size_t newline = data.find('\n');
    if (newline == std::string_view::npos) {
        LOG_WARN("状态快照格式不认识，已忽略");
        return 0;
    }
    const std::string_view version = data.substr(0, newline);
    // v1 没有 token 列，兼容旧库；v2 多一列 minute_tokens。
    if (version != "v1" && version != "v2") {
        LOG_WARN("状态快照版本不认识（{}），已忽略", version);
        return 0;
    }
    const bool has_tokens = version == "v2";

    const Clock::time_point now = Clock::now();

    std::map<std::string, std::size_t> provider_index;
    for (std::size_t i = 0; i < providers_.size(); ++i) {
        provider_index[providers_[i].config->name] = i;
    }

    std::size_t restored = 0;
    std::size_t pos       = newline + 1;

    while (pos < data.size()) {
        std::size_t end = data.find('\n', pos);
        if (end == std::string_view::npos) end = data.size();

        const std::vector<std::string> f = split_tabs(data.substr(pos, end - pos));
        pos = end + 1;

        if (f.size() < 4 || f[0].empty()) continue;

        auto it = provider_index.find(f[1]);
        if (it == provider_index.end()) continue;   // 配置里已删掉的 provider
        ProviderState& provider = providers_[it->second];

        if (f[0] == "P" && f.size() >= 4) {
            const std::int64_t cd = to_i64(f[2]);
            if (cd > 0) provider.cooldown_until = now + std::chrono::milliseconds(cd);
            provider.consecutive_failures = static_cast<int>(to_i64(f[3]));
            continue;
        }

        if (f[0] != "K" || f.size() < 15) continue;
        KeyState* target = nullptr;
        for (KeyState& key : provider.keys) {
            if (key_fingerprint(key.key) == f[2]) {
                target = &key;
                break;
            }
        }
        if (!target) continue;   // 配置里已换掉的密钥

        const std::int64_t cd = to_i64(f[3]);
        target->cooldown_until = cd > 0 ? now + std::chrono::milliseconds(cd) : Clock::time_point{};
        target->failures       = static_cast<int>(to_i64(f[4]));
        target->successes      = static_cast<long>(to_i64(f[5]));
        target->fails          = static_cast<long>(to_i64(f[6]));
        target->latency_ms     = std::strtod(f[7].c_str(), nullptr);
        target->has_latency    = to_i64(f[8]) != 0;
        target->disabled       = to_i64(f[9]) != 0;

        const std::int64_t minute_remain = to_i64(f[11]);
        target->minute_requests          = static_cast<int>(to_i64(f[10]));
        if (minute_remain > 0 && minute_remain <= kWindowMinute.count() * 1000) {
            target->minute_start =
                now - (kWindowMinute - std::chrono::milliseconds(minute_remain));
        } else {
            target->minute_start = Clock::time_point{};
        }

        const std::int64_t day_remain = to_i64(f[13]);
        target->day_requests          = static_cast<int>(to_i64(f[12]));
        if (day_remain > 0 && day_remain <= kWindowDay.count() * 1000) {
            target->day_start = now - (kWindowDay - std::chrono::milliseconds(day_remain));
        } else {
            target->day_start = Clock::time_point{};
        }

        const std::int64_t last_seq = to_i64(f[14]);
        target->last_used_seq       = static_cast<unsigned long long>(last_seq);
        if (target->last_used_seq > seq_) seq_ = target->last_used_seq;

        if (has_tokens && f.size() >= 16) {
            const std::int64_t tokens = to_i64(f[15]);
            target->minute_tokens     = tokens > 0 ? tokens : 0;
        }

        ++restored;
    }

    return restored;
}

std::vector<ProviderInfo> Router::snapshot() {
    std::lock_guard<std::mutex> lock(mutex_);

    const Clock::time_point now = Clock::now();
    std::vector<ProviderInfo> out;
    out.reserve(providers_.size());

    for (ProviderState& provider : providers_) {
        const ProviderConfig& cfg = *provider.config;

        ProviderInfo info;
        info.name        = cfg.name;
        info.base_url    = cfg.base_url;
        info.model_count = cfg.models.size();
        info.key_count   = provider.keys.size();
        info.rpm_limit   = cfg.rpm > 0 ? cfg.rpm * static_cast<int>(provider.keys.size()) : 0;
        info.rpd_limit   = cfg.rpd > 0 ? cfg.rpd * static_cast<int>(provider.keys.size()) : 0;
        info.tpm_limit   = cfg.tpm > 0 ? cfg.tpm * static_cast<int>(provider.keys.size()) : 0;

        const auto cd = remaining_ms(provider.cooldown_until, now);
        info.cooldown_s = static_cast<int>((cd.count() + 999) / 1000);

        double latency_sum = 0.0;
        int    latency_n   = 0;

        for (KeyState& key : provider.keys) {
            refresh_window(key, now);

            info.rpm_used += key.minute_requests;
            info.rpd_used += key.day_requests;
            info.tpm_used += static_cast<int>(key.minute_tokens);
            info.successes += static_cast<int>(key.successes);
            info.fails += static_cast<int>(key.fails);
            if (key.disabled) ++info.disabled_keys;

            if (key.has_latency) {
                latency_sum += key.latency_ms;
                ++latency_n;
            }
        }

        if (latency_n > 0) {
            info.has_latency = true;
            info.latency_ms  = static_cast<int>(latency_sum / latency_n);
        }

        out.push_back(std::move(info));
    }

    return out;
}

} // namespace slapi
