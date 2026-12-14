#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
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

// 首字延迟直方图的桶边界（ms）：[0,50) [50,100) ... [6400,12800) [12800,+inf)
constexpr int kTtfbBuckets = 10;
using TtfbHist = std::array<std::uint64_t, kTtfbBuckets>;

int    ttfb_bucket(int ms);  // ms<=0 返回 -1
void   ttfb_hist_add(TtfbHist& h, int ms);
void   ttfb_hist_merge(TtfbHist& dst, const TtfbHist& src);
double ttfb_hist_percentile(const TtfbHist& h, double p);
/// 第 idx 个桶的下界/上界（ms）；最后一个桶上界按 25600 估算。
int    ttfb_bucket_lower(int idx);
int    ttfb_bucket_upper(int idx);

/// 按天聚合的一行。
struct HistoryDay {
    std::string date;                 // YYYY-MM-DD（本地时区）
    long long   requests       = 0;
    long long   ok             = 0;
    long long   fail           = 0;
    long long   prompt_tokens  = 0;
    long long   completion_tokens = 0;
    long long   tokens         = 0;
    double      avg_ttfb_ms    = 0.0;
};

/// 按整点小时聚合的一行（仅 24 小时窗口用）。
struct HistoryHour {
    long long hour_ts          = 0;   // 该本地整点桶的起始 Unix 秒
    long long requests         = 0;
    long long ok               = 0;
    long long fail             = 0;
    long long prompt_tokens    = 0;
    long long completion_tokens = 0;
    long long tokens           = 0;
    double    avg_ttfb_ms      = 0.0;
};

/// 按 provider / model 聚合的一行。
struct HistoryGroup {
    std::string name;
    long long   requests       = 0;
    long long   ok             = 0;
    long long   fail           = 0;
    long long   prompt_tokens  = 0;
    long long   completion_tokens = 0;
    long long   tokens         = 0;
    double      avg_ttfb_ms    = 0.0;
    double      p50_ttfb_ms    = 0.0;
    double      p95_ttfb_ms    = 0.0;
};

/// 时间窗口聚合结果。days==1 表示最近 24 个整点桶（hours 有值），
/// days>=2 表示本地自然日 [今天-days+1, 今天]，days==0 表示全部。
struct HistorySummary {
    std::vector<HistoryDay>   days;
    std::vector<HistoryHour>  hours;
    std::vector<HistoryGroup> providers;
    std::vector<HistoryGroup> models;   // 最多 30 条
    long long requests            = 0;
    long long ok                  = 0;
    long long fail                = 0;
    long long prompt_tokens       = 0;
    long long completion_tokens   = 0;
    long long tokens              = 0;
    double    avg_ttfb_ms         = 0.0;
    double    p50_ttfb_ms         = 0.0;
    double    p95_ttfb_ms         = 0.0;
    int       active_providers    = 0;
    int       active_models       = 0;
    TtfbHist  ttfb_hist{};
    long long from_ts             = 0;
    long long to_ts               = 0;
    long long rev                 = 0;
};

/// 明细记录（分页查询用）。
struct HistoryRecord {
    long long   ts                = 0;
    std::string provider;
    std::string model;
    int         status            = 0;
    bool        ok                = false;
    int         ttfb_ms           = 0;
    long long   prompt_tokens     = 0;
    long long   completion_tokens = 0;
    std::string source;
};

struct HistoryRecordQuery {
    long long   from_ts   = 0;    // 0 = 不限，含
    long long   to_ts     = 0;    // 0 = 不限，不含
    std::string provider;         // 空 = 全部
    std::string model;            // 空 = 全部
    int         ok_filter = -1;   // -1 全部，0 失败，1 成功
    int         limit     = 100;
    int         offset    = 0;
};

struct HistoryRecordPage {
    long long                    total = 0;
    std::vector<HistoryRecord>   rows;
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

/// 单表单行的状态持久化，加调用历史（明细 + 按天/按小时聚合）。
/// 只在 io 线程使用，因此不加锁。打不开或写失败都不致命：降级成纯内存模式。
class StateStore {
public:
    StateStore() = default;
    ~StateStore();

    StateStore(const StateStore&)            = delete;
    StateStore& operator=(const StateStore&) = delete;

    /// 打开（不存在则创建，旧版 schema 会一次性迁移）。path 为空表示关闭持久化。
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

    /// 聚合查询。days: 0=全部，1=最近 24 个整点桶，>=2=最近 N 个本地自然日。
    bool history_query(int days, HistorySummary& out, std::string& err);

    /// 原始记录分页查询（最新在前）。
    bool history_records(const HistoryRecordQuery& query, HistoryRecordPage& out,
                         std::string& err);

    /// 历史写入版本号，每次追加/导入/迁移都会变化，供 UI 判断是否需要重新拉取。
    long long history_rev() const { return history_rev_; }

    /// 重建数据库文件（回收空间）。
    bool compact(std::string& err);

    /// 当前 schema 版本（测试/诊断用）。
    int schema_version(std::string& err);

private:
    bool exec(const char* sql, std::string& err);
    bool create_history(std::string& err);
    bool create_schema(std::string& err);
    bool migrate_history_v1(std::string& err);
    bool intern(const char* table, const std::string& name,
                std::unordered_map<std::string, int>& cache, int& out, std::string& err);
    bool write_history_rows(const std::vector<HistoryRow>& rows, bool ignore_dup,
                            std::size_t* inserted_out, std::size_t* skipped_out,
                            std::string& err);
    bool bump_rev(std::string& err);

    sqlite3*                                    db_ = nullptr;
    long long                                   history_rev_    = 0;
    long long                                   last_prune_hour_ = -1;
    std::unordered_map<std::string, int>        provider_ids_;
    std::unordered_map<std::string, int>        model_ids_;
    std::unordered_map<std::string, int>        source_ids_;
};

} // namespace slapi
