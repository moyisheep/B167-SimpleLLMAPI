#pragma once

#include <cstddef>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

struct sqlite3;

namespace slapi {

/// 一条调用记录。live 是网关自己记的，imported 是从别的网关搬过来的。
struct HistoryRow {
    long long   ts                = 0;   // Unix 秒（UTC）
    std::string provider;
    std::string model;
    int         status            = 0;   // 上游 HTTP 状态，0 表示传输层失败
    bool        ok                = false;
    int         ttfb_ms           = 0;   // 首字节延迟，0 表示未知
    long long   prompt_tokens     = 0;
    long long   completion_tokens = 0;
    std::string source            = "live";   // live / freellmapi / ...
    long long   src_id            = 0;        // 来源库里的行 id，用于去重；0 表示没来源
};

/// 按天聚合的一行。
struct HistoryDay {
    std::string date;                 // YYYY-MM-DD（本地时区）
    long long   requests = 0;
    long long   ok       = 0;
    long long   tokens   = 0;
};

/// 按 provider / model 聚合的一行。
struct HistoryGroup {
    std::string name;
    long long   requests = 0;
    long long   ok       = 0;
    long long   fail     = 0;
    long long   tokens   = 0;
    double      avg_ttfb_ms = 0.0;
};

/// live 记录的跨线程缓冲：上游回调线程 push，io 线程定期 drain 后批量落库。
/// 这样既不会在回调线程上碰 SQLite，也不会有悬空引用问题。
struct HistorySink {
    std::mutex              mu;
    std::vector<HistoryRow> rows;

    void push(HistoryRow row) {
        std::lock_guard<std::mutex> lock(mu);
        // 库写不动的时候别无限涨，丢最老的。
        if (rows.size() >= 4096) rows.erase(rows.begin(), rows.begin() + 2048);
        rows.push_back(std::move(row));
    }

    std::vector<HistoryRow> drain() {
        std::lock_guard<std::mutex> lock(mu);
        std::vector<HistoryRow> out;
        out.swap(rows);
        return out;
    }
};

/// 单表单行的状态持久化，加一张调用历史表。只在 io 线程使用，因此不加锁。
/// 打不开或写失败都不致命：降级成纯内存模式，只记一条警告。
class StateStore {
public:
    StateStore() = default;
    ~StateStore();

    StateStore(const StateStore&)            = delete;
    StateStore& operator=(const StateStore&) = delete;

    /// 打开（不存在则创建）。path 为空表示关闭持久化。
    bool open(const std::filesystem::path& path, std::string& err);
    void close();

    bool enabled() const { return db_ != nullptr; }

    /// 有记录返回 true 并写进 out；没有记录返回 false。
    bool load(std::string& out, std::string& err);
    bool save(std::string_view payload, std::string& err);

    // ---- 调用历史 ----

    /// 批量追加（live 记录）。一个事务，几十行一次提交。
    bool append_history(const std::vector<HistoryRow>& rows, std::string& err);

    /// 导入：靠 (source, src_id) 去重，重复的静默跳过。
    bool import_history(const std::vector<HistoryRow>& rows, std::size_t& inserted,
                        std::size_t& skipped, std::string& err);

    /// 最近 days 天的聚合。providers / models 按请求数从多到少排。
    bool history_summary(int days, std::vector<HistoryDay>& days_out,
                         std::vector<HistoryGroup>& providers_out,
                         std::vector<HistoryGroup>& models_out, long long& total_requests,
                         long long& total_ok, long long& total_fail, long long& total_tokens,
                         std::string& err);

private:
    bool exec(const char* sql, std::string& err);
    bool create_history(std::string& err);

    sqlite3* db_ = nullptr;
};

} // namespace slapi
