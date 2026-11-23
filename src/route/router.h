#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "config/config.h"

namespace slapi {

/// 一个可尝试的上游：provider + 具体密钥 + 具体模型。
struct Candidate {
    std::size_t provider_index = 0;
    std::size_t key_index      = 0;
    std::string model;
    std::string api_key;
    std::string base_url;
    std::string provider_name;
    double      score          = 0.0;
    /// 越小越优先，是候选排序的第一关键字（硬约束）。
    int         priority       = 1;

    unsigned long long last_used_seq = 0;
};

/// provider 的对外快照，只读，给 /api/stats 用。
struct ProviderInfo {
    std::string name;
    std::string base_url;
    std::size_t model_count   = 0;
    std::size_t key_count     = 0;
    int         cooldown_s    = 0;
    int         disabled_keys = 0;
    int         latency_ms    = 0;
    bool        has_latency   = false;
    int         rpm_used      = 0;
    int         rpm_limit     = 0;
    int         rpd_used      = 0;
    int         rpd_limit     = 0;
    int         successes     = 0;
    int         fails         = 0;
};

/// 打分路由：
///   score = weight × 配额余量 × 成功率 × 首字延迟因子
/// 冷却中的 provider / 密钥直接排除。
class Router {
public:
    explicit Router(const AppConfig& config);

    /// 按分数从高到低给出所有可用候选。model 传 "auto" 或空表示全部模型。
    std::vector<Candidate> candidates_for(const std::string& model);

    /// 上游请求真正发出时调用，占用一次配额。
    void note_quota_consumed(const Candidate& candidate);

    /// 成功完成（含流式正常结束）。
    void note_success(const Candidate& candidate, std::chrono::milliseconds ttfb);

    /// 失败。status 为 0 表示传输层错误。
    void note_failure(const Candidate& candidate, int status, bool transport_error);

    /// 把当前状态序列化成可以直接写库的文本（TSV，无嵌套，几十行）。
    /// 冷却与窗口都存"剩余时间"，跨重启后按当前时刻重新落位。
    std::string serialize_state() const;

    /// 从 serialize_state 的输出恢复。返回恢复了多少条密钥记录。
    std::size_t restore_state(std::string_view data);

    /// 有状态变化、还没落盘。
    bool dirty() const { return dirty_.load(std::memory_order_relaxed); }
    void clear_dirty() { dirty_.store(false, std::memory_order_relaxed); }

    /// 当前 provider 状态快照（会顺带滚动过期窗口）。
    std::vector<ProviderInfo> snapshot();

private:
    struct KeyState {
        std::string key;
        std::chrono::steady_clock::time_point cooldown_until{};
        int    failures  = 0;
        long   successes = 0;
        long   fails     = 0;
        double latency_ms = 0.0;   // EWMA，单位毫秒
        bool   has_latency = false;
        bool   disabled = false;

        std::chrono::steady_clock::time_point minute_start{};
        int  minute_requests = 0;
        std::chrono::steady_clock::time_point day_start{};
        int  day_requests = 0;

        unsigned long long last_used_seq = 0;
    };

    struct ProviderState {
        const ProviderConfig* config = nullptr;
        std::vector<KeyState> keys;
        std::chrono::steady_clock::time_point cooldown_until{};
        int consecutive_failures = 0;
    };

    void refresh_window(KeyState& key, std::chrono::steady_clock::time_point now) const;
    double quota_ratio(const ProviderState& provider, const KeyState& key) const;
    double quality(const KeyState& key) const;

    const AppConfig&           config_;
    std::vector<ProviderState> providers_;
    unsigned long long         seq_ = 0;
    mutable std::mutex         mutex_;
    std::atomic<bool>          dirty_{false};
};

} // namespace slapi
