#include "store/store.h"

#include <sqlite3.h>

#include <algorithm>
#include <ctime>
#include <map>
#include <string>
#include <utility>

namespace slapi {
namespace {

std::string last_error(sqlite3* db) { return std::string(sqlite3_errmsg(db)); }

void rollback_quiet(sqlite3* db) {
    if (db) sqlite3_exec(db, "ROLLBACK;", nullptr, nullptr, nullptr);
}

std::tm local_tm(long long ts) {
    const std::time_t t = static_cast<std::time_t>(ts);
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    return tm;
}

std::string local_day(long long ts) {
    std::tm tm = local_tm(ts);
    char buf[16] = {0};
    std::strftime(buf, sizeof(buf), "%Y-%m-%d", &tm);
    return std::string(buf);
}

long long local_hour_start(long long ts) {
    const std::tm tm = local_tm(ts);
    // 减去分/秒就是本地整点起点；不用 mktime，省掉每行一次昂贵调用。
    return ts - static_cast<long long>(tm.tm_min) * 60 - tm.tm_sec;
}

/// 批量写入时按时间戳复用本地日期/整点桶：时间戳递增时几乎全走快路径。
struct DayHourCache {
    long long   day_from = 1;
    long long   day_to   = 1;
    std::string day;
    long long   hour_ts  = -1;

    void lookup(long long ts, std::string& day_out, long long& hour_out) {
        if (hour_ts >= 0 && ts >= hour_ts && ts < hour_ts + 3600 && ts >= day_from &&
            ts < day_to) {
            day_out  = day;
            hour_out = hour_ts;
            return;
        }
        const std::tm tm  = local_tm(ts);
        const long long h = ts - static_cast<long long>(tm.tm_min) * 60 - tm.tm_sec;
        if (ts < day_from || ts >= day_to) {
            char buf[16] = {0};
            std::strftime(buf, sizeof(buf), "%Y-%m-%d", &tm);
            day.assign(buf);
            std::tm t0 = tm;
            t0.tm_hour  = 0;
            t0.tm_min   = 0;
            t0.tm_sec   = 0;
            t0.tm_isdst = -1;
            std::tm t1 = tm;
            t1.tm_hour  = 0;
            t1.tm_min   = 0;
            t1.tm_sec   = 0;
            t1.tm_mday += 1;
            t1.tm_isdst = -1;
            const std::time_t a = std::mktime(&t0);
            const std::time_t b = std::mktime(&t1);
            if (a != static_cast<std::time_t>(-1) && b != static_cast<std::time_t>(-1) &&
                static_cast<long long>(a) <= ts && ts < static_cast<long long>(b)) {
                day_from = static_cast<long long>(a);
                day_to   = static_cast<long long>(b);
            } else {
                day_from = ts;
                day_to   = ts + 1;
            }
        }
        hour_ts  = h;
        day_out  = day;
        hour_out = hour_ts;
    }
};

long long local_day_start(long long ts) {
    std::tm tm = local_tm(ts);
    tm.tm_hour  = 0;
    tm.tm_min   = 0;
    tm.tm_sec   = 0;
    tm.tm_isdst = -1;
    const std::time_t t = std::mktime(&tm);
    return t == static_cast<std::time_t>(-1) ? ts : static_cast<long long>(t);
}

// ---- schema ----

const char* kDimAndMetaSql =
    "CREATE TABLE IF NOT EXISTS providers_dim (id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE);"
    "CREATE TABLE IF NOT EXISTS models_dim (id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE);"
    "CREATE TABLE IF NOT EXISTS sources_dim (id INTEGER PRIMARY KEY, name TEXT NOT NULL UNIQUE);"
    "CREATE TABLE IF NOT EXISTS history_meta (k TEXT PRIMARY KEY, v INTEGER NOT NULL);"
    "INSERT OR IGNORE INTO history_meta (k, v) VALUES ('rev', 1);";

const char* kHistoryDdl =
    "CREATE TABLE IF NOT EXISTS history ("
    " ts INTEGER NOT NULL, pid INTEGER NOT NULL, mid INTEGER NOT NULL,"
    " status INTEGER NOT NULL DEFAULT 0, ok INTEGER NOT NULL DEFAULT 0,"
    " ttfb_ms INTEGER NOT NULL DEFAULT 0, ptok INTEGER NOT NULL DEFAULT 0,"
    " ctok INTEGER NOT NULL DEFAULT 0, src INTEGER NOT NULL DEFAULT 0, src_id INTEGER);"
    "CREATE INDEX IF NOT EXISTS idx_history_ts ON history(ts);"
    "CREATE UNIQUE INDEX IF NOT EXISTS idx_history_src ON history(src, src_id)"
    " WHERE src_id IS NOT NULL;";

const char* kDailyDdl =
    "CREATE TABLE IF NOT EXISTS history_daily ("
    " day TEXT NOT NULL, pid INTEGER NOT NULL, mid INTEGER NOT NULL,"
    " requests INTEGER NOT NULL DEFAULT 0, ok INTEGER NOT NULL DEFAULT 0,"
    " ptok INTEGER NOT NULL DEFAULT 0, ctok INTEGER NOT NULL DEFAULT 0,"
    " ttfb_sum INTEGER NOT NULL DEFAULT 0, ttfb_n INTEGER NOT NULL DEFAULT 0,"
    " h0 INTEGER NOT NULL DEFAULT 0, h1 INTEGER NOT NULL DEFAULT 0,"
    " h2 INTEGER NOT NULL DEFAULT 0, h3 INTEGER NOT NULL DEFAULT 0,"
    " h4 INTEGER NOT NULL DEFAULT 0, h5 INTEGER NOT NULL DEFAULT 0,"
    " h6 INTEGER NOT NULL DEFAULT 0, h7 INTEGER NOT NULL DEFAULT 0,"
    " h8 INTEGER NOT NULL DEFAULT 0, h9 INTEGER NOT NULL DEFAULT 0,"
    " PRIMARY KEY (day, pid, mid)) WITHOUT ROWID;";

const char* kHourlyDdl =
    "CREATE TABLE IF NOT EXISTS history_hourly ("
    " hour_ts INTEGER NOT NULL, pid INTEGER NOT NULL, mid INTEGER NOT NULL,"
    " requests INTEGER NOT NULL DEFAULT 0, ok INTEGER NOT NULL DEFAULT 0,"
    " ptok INTEGER NOT NULL DEFAULT 0, ctok INTEGER NOT NULL DEFAULT 0,"
    " ttfb_sum INTEGER NOT NULL DEFAULT 0, ttfb_n INTEGER NOT NULL DEFAULT 0,"
    " h0 INTEGER NOT NULL DEFAULT 0, h1 INTEGER NOT NULL DEFAULT 0,"
    " h2 INTEGER NOT NULL DEFAULT 0, h3 INTEGER NOT NULL DEFAULT 0,"
    " h4 INTEGER NOT NULL DEFAULT 0, h5 INTEGER NOT NULL DEFAULT 0,"
    " h6 INTEGER NOT NULL DEFAULT 0, h7 INTEGER NOT NULL DEFAULT 0,"
    " h8 INTEGER NOT NULL DEFAULT 0, h9 INTEGER NOT NULL DEFAULT 0,"
    " PRIMARY KEY (hour_ts, pid, mid)) WITHOUT ROWID;";

const char* kDailyUpsert =
    "INSERT INTO history_daily (day,pid,mid,requests,ok,ptok,ctok,ttfb_sum,ttfb_n,"
    "h0,h1,h2,h3,h4,h5,h6,h7,h8,h9) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?) "
    "ON CONFLICT(day,pid,mid) DO UPDATE SET "
    "requests=requests+excluded.requests, ok=ok+excluded.ok, "
    "ptok=ptok+excluded.ptok, ctok=ctok+excluded.ctok, "
    "ttfb_sum=ttfb_sum+excluded.ttfb_sum, ttfb_n=ttfb_n+excluded.ttfb_n, "
    "h0=h0+excluded.h0, h1=h1+excluded.h1, h2=h2+excluded.h2, h3=h3+excluded.h3, "
    "h4=h4+excluded.h4, h5=h5+excluded.h5, h6=h6+excluded.h6, h7=h7+excluded.h7, "
    "h8=h8+excluded.h8, h9=h9+excluded.h9;";

const char* kHourlyUpsert =
    "INSERT INTO history_hourly (hour_ts,pid,mid,requests,ok,ptok,ctok,ttfb_sum,ttfb_n,"
    "h0,h1,h2,h3,h4,h5,h6,h7,h8,h9) VALUES (?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?) "
    "ON CONFLICT(hour_ts,pid,mid) DO UPDATE SET "
    "requests=requests+excluded.requests, ok=ok+excluded.ok, "
    "ptok=ptok+excluded.ptok, ctok=ctok+excluded.ctok, "
    "ttfb_sum=ttfb_sum+excluded.ttfb_sum, ttfb_n=ttfb_n+excluded.ttfb_n, "
    "h0=h0+excluded.h0, h1=h1+excluded.h1, h2=h2+excluded.h2, h3=h3+excluded.h3, "
    "h4=h4+excluded.h4, h5=h5+excluded.h5, h6=h6+excluded.h6, h7=h7+excluded.h7, "
    "h8=h8+excluded.h8, h9=h9+excluded.h9;";

// ---- 聚合中间结构 ----

struct RollAgg {
    long long requests = 0;
    long long ok       = 0;
    long long ptok     = 0;
    long long ctok     = 0;
    long long ttfb_sum = 0;
    long long ttfb_n   = 0;
    TtfbHist  hist{};
};

struct DayKey {
    std::string day;
    int         pid = 0;
    int         mid = 0;
    bool operator<(const DayKey& o) const {
        if (day != o.day) return day < o.day;
        if (pid != o.pid) return pid < o.pid;
        return mid < o.mid;
    }
};

struct HourKey {
    long long hour = 0;
    int       pid  = 0;
    int       mid  = 0;
    bool operator<(const HourKey& o) const {
        if (hour != o.hour) return hour < o.hour;
        if (pid != o.pid) return pid < o.pid;
        return mid < o.mid;
    }
};

void merge_values(RollAgg& a, int ok, int ttfb_ms, long long ptok, long long ctok) {
    a.requests++;
    if (ok) a.ok++;
    a.ptok += ptok;
    a.ctok += ctok;
    if (ttfb_ms > 0) {
        a.ttfb_sum += ttfb_ms;
        a.ttfb_n++;
        ttfb_hist_add(a.hist, ttfb_ms);
    }
}

void merge_row(RollAgg& a, const HistoryRow& row) {
    merge_values(a, row.ok ? 1 : 0, row.ttfb_ms, row.prompt_tokens, row.completion_tokens);
}

void bind_roll_tail(sqlite3_stmt* st, const RollAgg& a) {
    sqlite3_bind_int64(st, 4, a.requests);
    sqlite3_bind_int64(st, 5, a.ok);
    sqlite3_bind_int64(st, 6, a.ptok);
    sqlite3_bind_int64(st, 7, a.ctok);
    sqlite3_bind_int64(st, 8, a.ttfb_sum);
    sqlite3_bind_int64(st, 9, a.ttfb_n);
    for (int i = 0; i < kTtfbBuckets; ++i) {
        sqlite3_bind_int64(st, 10 + i, static_cast<sqlite3_int64>(a.hist[i]));
    }
}

bool flush_roll_maps(sqlite3_stmt* daily_st, sqlite3_stmt* hourly_st,
                     std::map<DayKey, RollAgg>& daily, std::map<HourKey, RollAgg>& hourly,
                     sqlite3* db, std::string& err) {
    for (const auto& kv : daily) {
        sqlite3_reset(daily_st);
        sqlite3_clear_bindings(daily_st);
        sqlite3_bind_text(daily_st, 1, kv.first.day.c_str(), -1, SQLITE_STATIC);
        sqlite3_bind_int(daily_st, 2, kv.first.pid);
        sqlite3_bind_int(daily_st, 3, kv.first.mid);
        bind_roll_tail(daily_st, kv.second);
        if (sqlite3_step(daily_st) != SQLITE_DONE) {
            err = last_error(db);
            return false;
        }
    }
    daily.clear();

    for (const auto& kv : hourly) {
        sqlite3_reset(hourly_st);
        sqlite3_clear_bindings(hourly_st);
        sqlite3_bind_int64(hourly_st, 1, kv.first.hour);
        sqlite3_bind_int(hourly_st, 2, kv.first.pid);
        sqlite3_bind_int(hourly_st, 3, kv.first.mid);
        bind_roll_tail(hourly_st, kv.second);
        if (sqlite3_step(hourly_st) != SQLITE_DONE) {
            err = last_error(db);
            return false;
        }
    }
    hourly.clear();
    return true;
}

// ---- 查询聚合 ----

struct RollRowData {
    long long requests = 0;
    long long ok       = 0;
    long long ptok     = 0;
    long long ctok     = 0;
    long long ttfb_sum = 0;
    long long ttfb_n   = 0;
    TtfbHist  hist{};
    std::string provider;
    std::string model;
};

RollRowData read_roll_row(sqlite3_stmt* st) {
    RollRowData r;
    if (const unsigned char* p = sqlite3_column_text(st, 1))
        r.provider.assign(reinterpret_cast<const char*>(p));
    if (const unsigned char* p = sqlite3_column_text(st, 2))
        r.model.assign(reinterpret_cast<const char*>(p));
    r.requests = sqlite3_column_int64(st, 3);
    r.ok       = sqlite3_column_int64(st, 4);
    r.ptok     = sqlite3_column_int64(st, 5);
    r.ctok     = sqlite3_column_int64(st, 6);
    r.ttfb_sum = sqlite3_column_int64(st, 7);
    r.ttfb_n   = sqlite3_column_int64(st, 8);
    for (int i = 0; i < kTtfbBuckets; ++i) {
        r.hist[i] = static_cast<std::uint64_t>(sqlite3_column_int64(st, 9 + i));
    }
    return r;
}

struct SeriesAgg {
    long long requests = 0;
    long long ok       = 0;
    long long ptok     = 0;
    long long ctok     = 0;
    long long ttfb_sum = 0;
    long long ttfb_n   = 0;

    void add(const RollRowData& r) {
        requests += r.requests;
        ok += r.ok;
        ptok += r.ptok;
        ctok += r.ctok;
        ttfb_sum += r.ttfb_sum;
        ttfb_n += r.ttfb_n;
    }
    double avg_ttfb() const { return ttfb_n > 0 ? static_cast<double>(ttfb_sum) / ttfb_n : 0.0; }
};

struct GroupAgg {
    SeriesAgg s;
    TtfbHist  hist{};

    void add(const RollRowData& r) {
        s.add(r);
        ttfb_hist_merge(hist, r.hist);
    }
};

std::vector<HistoryGroup> make_groups(const std::map<std::string, GroupAgg>& m, bool cap30) {
    std::vector<HistoryGroup> out;
    out.reserve(m.size());
    for (const auto& kv : m) {
        HistoryGroup g;
        g.name              = kv.first;
        g.requests          = kv.second.s.requests;
        g.ok                = kv.second.s.ok;
        g.fail              = g.requests - g.ok;
        g.prompt_tokens     = kv.second.s.ptok;
        g.completion_tokens = kv.second.s.ctok;
        g.tokens            = g.prompt_tokens + g.completion_tokens;
        g.avg_ttfb_ms       = kv.second.s.avg_ttfb();
        g.p50_ttfb_ms       = ttfb_hist_percentile(kv.second.hist, 0.50);
        g.p95_ttfb_ms       = ttfb_hist_percentile(kv.second.hist, 0.95);
        out.push_back(std::move(g));
    }
    std::sort(out.begin(), out.end(), [](const HistoryGroup& a, const HistoryGroup& b) {
        if (a.requests != b.requests) return a.requests > b.requests;
        if (a.tokens != b.tokens) return a.tokens > b.tokens;
        return a.name < b.name;
    });
    if (cap30 && out.size() > 30) out.resize(30);
    return out;
}

} // namespace

// ---------------------------------------------------------------------------
// 直方图
// ---------------------------------------------------------------------------
int ttfb_bucket(int ms) {
    if (ms <= 0) return -1;
    static const int edges[9] = {50, 100, 200, 400, 800, 1600, 3200, 6400, 12800};
    for (int i = 0; i < 9; ++i) {
        if (ms < edges[i]) return i;
    }
    return kTtfbBuckets - 1;
}

int ttfb_bucket_lower(int idx) {
    if (idx <= 0) return 0;
    if (idx >= kTtfbBuckets) return 12800;
    static const int edges[9] = {50, 100, 200, 400, 800, 1600, 3200, 6400, 12800};
    return edges[idx - 1];
}

int ttfb_bucket_upper(int idx) {
    static const int edges[9] = {50, 100, 200, 400, 800, 1600, 3200, 6400, 12800};
    if (idx < 0) return 0;
    if (idx < 9) return edges[idx];
    return 25600;
}

void ttfb_hist_add(TtfbHist& h, int ms) {
    const int b = ttfb_bucket(ms);
    if (b >= 0) h[b]++;
}

void ttfb_hist_merge(TtfbHist& dst, const TtfbHist& src) {
    for (int i = 0; i < kTtfbBuckets; ++i) dst[i] += src[i];
}

double ttfb_hist_percentile(const TtfbHist& h, double p) {
    double total = 0.0;
    for (auto c : h) total += static_cast<double>(c);
    if (total <= 0.0) return 0.0;
    if (p < 0.0) p = 0.0;
    if (p > 1.0) p = 1.0;
    const double target = total * p;
    double cum = 0.0;
    for (int i = 0; i < kTtfbBuckets; ++i) {
        if (h[i] == 0) continue;
        const double next = cum + static_cast<double>(h[i]);
        if (target <= next) {
            double frac = (target - cum) / static_cast<double>(h[i]);
            if (frac < 0.0) frac = 0.0;
            if (frac > 1.0) frac = 1.0;
            const double lo = static_cast<double>(ttfb_bucket_lower(i));
            const double hi = static_cast<double>(ttfb_bucket_upper(i));
            return lo + (hi - lo) * frac;
        }
        cum = next;
    }
    return static_cast<double>(ttfb_bucket_upper(kTtfbBuckets - 1));
}

// ---------------------------------------------------------------------------
// 生命周期
// ---------------------------------------------------------------------------
StateStore::~StateStore() { close(); }

bool StateStore::open(const std::filesystem::path& path, std::string& err) {
    if (path.empty()) return false;
    close();

    sqlite3* db = nullptr;
    const int rc = sqlite3_open_v2(path.string().c_str(), &db,
                                   SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, nullptr);
    if (rc != SQLITE_OK) {
        err = last_error(db);
        if (db) sqlite3_close(db);
        return false;
    }
    db_ = db;

    // WAL + NORMAL：写入按秒批量，不需要 fsync 级别的持久性保证。
    // journal_size_limit 限制 WAL 文件收缩后的上限，cache_size 控内存占用。
    if (!exec("PRAGMA journal_mode=WAL;", err) || !exec("PRAGMA synchronous=NORMAL;", err) ||
        !exec("PRAGMA busy_timeout=3000;", err) ||
        !exec("PRAGMA journal_size_limit=8388608;", err) ||
        !exec("PRAGMA cache_size=-4000;", err) ||
        !exec("PRAGMA auto_vacuum=INCREMENTAL;", err)) {
        close();
        return false;
    }

    if (!exec("CREATE TABLE IF NOT EXISTS router_state ("
              "  id INTEGER PRIMARY KEY CHECK (id = 1),"
              "  payload TEXT NOT NULL,"
              "  updated_at INTEGER NOT NULL"
              ");",
              err)) {
        close();
        return false;
    }

    if (!create_history(err)) {
        close();
        return false;
    }

    // 读版本号
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT v FROM history_meta WHERE k = 'rev';", -1, &st,
                           nullptr) == SQLITE_OK) {
        if (sqlite3_step(st) == SQLITE_ROW) history_rev_ = sqlite3_column_int64(st, 0);
        sqlite3_finalize(st);
    }
    if (history_rev_ < 1) history_rev_ = 1;

    // 清理过期的小时聚合（只保留最近 96 小时）
    const long long now_hour = local_hour_start(static_cast<long long>(std::time(nullptr)));
    last_prune_hour_ = now_hour;
    if (sqlite3_prepare_v2(db_, "DELETE FROM history_hourly WHERE hour_ts < ?;", -1, &st,
                           nullptr) == SQLITE_OK) {
        sqlite3_bind_int64(st, 1, static_cast<sqlite3_int64>(now_hour - 96LL * 3600));
        sqlite3_step(st);
        sqlite3_finalize(st);
    }

    return true;
}

void StateStore::close() {
    if (db_) {
        sqlite3_exec(db_, "PRAGMA optimize;", nullptr, nullptr, nullptr);
        sqlite3_close(db_);
        db_ = nullptr;
    }
    provider_ids_.clear();
    model_ids_.clear();
    source_ids_.clear();
    history_rev_     = 0;
    last_prune_hour_ = -1;
}

bool StateStore::exec(const char* sql, std::string& err) {
    char* msg = nullptr;
    if (sqlite3_exec(db_, sql, nullptr, nullptr, &msg) != SQLITE_OK) {
        err = msg ? msg : "sqlite exec 失败";
        sqlite3_free(msg);
        return false;
    }
    return true;
}

bool StateStore::load(std::string& out, std::string& err) {
    if (!db_) {
        err = "状态库未打开";
        return false;
    }

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_, "SELECT payload FROM router_state WHERE id = 1;", -1, &stmt,
                           nullptr) != SQLITE_OK) {
        err = last_error(db_);
        return false;
    }

    bool found = false;
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        const unsigned char* text = sqlite3_column_text(stmt, 0);
        out.assign(text ? reinterpret_cast<const char*>(text) : "");
        found = true;
    }
    sqlite3_finalize(stmt);
    return found;
}

bool StateStore::save(std::string_view payload, std::string& err) {
    if (!db_) {
        err = "状态库未打开";
        return false;
    }

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(db_,
                           "INSERT INTO router_state (id, payload, updated_at) VALUES (1, ?, ?) "
                           "ON CONFLICT(id) DO UPDATE SET payload = excluded.payload, "
                           "updated_at = excluded.updated_at;",
                           -1, &stmt, nullptr) != SQLITE_OK) {
        err = last_error(db_);
        return false;
    }

    sqlite3_bind_text(stmt, 1, payload.data(), static_cast<int>(payload.size()), SQLITE_STATIC);
    sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(std::time(nullptr)));

    const bool ok = sqlite3_step(stmt) == SQLITE_DONE;
    if (!ok) err = last_error(db_);
    sqlite3_finalize(stmt);
    return ok;
}

int StateStore::schema_version(std::string& err) {
    if (!db_) {
        err = "状态库未打开";
        return -1;
    }
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, "PRAGMA user_version;", -1, &st, nullptr) != SQLITE_OK) {
        err = last_error(db_);
        return -1;
    }
    int v = 0;
    if (sqlite3_step(st) == SQLITE_ROW) v = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    return v;
}

bool StateStore::compact(std::string& err) {
    if (!db_) {
        err = "状态库未打开";
        return false;
    }
    if (!exec("PRAGMA wal_checkpoint(TRUNCATE);", err)) return false;
    return exec("VACUUM;", err);
}

// ---------------------------------------------------------------------------
// schema：创建与旧库迁移
// ---------------------------------------------------------------------------
bool StateStore::create_schema(std::string& err) {
    return exec(kDimAndMetaSql, err) && exec(kHistoryDdl, err) && exec(kDailyDdl, err) &&
           exec(kHourlyDdl, err);
}

bool StateStore::create_history(std::string& err) {
    int uv = 0;
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, "PRAGMA user_version;", -1, &st, nullptr) != SQLITE_OK) {
        err = last_error(db_);
        return false;
    }
    if (sqlite3_step(st) == SQLITE_ROW) uv = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);

    bool has_legacy = false;
    if (uv < 1) {
        // 旧版 history 表带 provider 文本列；新版是 pid/mid。
        if (sqlite3_prepare_v2(
                db_,
                "SELECT COUNT(*) FROM pragma_table_info('history') WHERE name = 'provider';", -1,
                &st, nullptr) == SQLITE_OK) {
            if (sqlite3_step(st) == SQLITE_ROW) has_legacy = sqlite3_column_int(st, 0) > 0;
            sqlite3_finalize(st);
        }
    }

    if (uv < 1 && has_legacy) {
        return migrate_history_v1(err);
    }

    if (!create_schema(err)) return false;
    if (uv < 1) {
        if (!exec("PRAGMA user_version=1;", err)) return false;
    }
    return true;
}

bool StateStore::migrate_history_v1(std::string& err) {
    if (!exec("BEGIN IMMEDIATE;", err)) return false;

    const std::string ddl =
        std::string(kDimAndMetaSql) + kDailyDdl + kHourlyDdl +
        "CREATE TABLE history_v1_new ("
        " ts INTEGER NOT NULL, pid INTEGER NOT NULL, mid INTEGER NOT NULL,"
        " status INTEGER NOT NULL DEFAULT 0, ok INTEGER NOT NULL DEFAULT 0,"
        " ttfb_ms INTEGER NOT NULL DEFAULT 0, ptok INTEGER NOT NULL DEFAULT 0,"
        " ctok INTEGER NOT NULL DEFAULT 0, src INTEGER NOT NULL DEFAULT 0, src_id INTEGER);"
        "INSERT OR IGNORE INTO providers_dim(name) SELECT DISTINCT provider FROM history;"
        "INSERT OR IGNORE INTO models_dim(name) SELECT DISTINCT model FROM history;"
        "INSERT OR IGNORE INTO sources_dim(name) SELECT DISTINCT source FROM history;"
        "INSERT INTO history_v1_new (ts,pid,mid,status,ok,ttfb_ms,ptok,ctok,src,src_id) "
        "SELECT h.ts, p.id, m.id, h.status, h.ok, h.ttfb_ms, h.prompt_tokens,"
        " h.completion_tokens, s.id, h.src_id "
        "FROM history h JOIN providers_dim p ON p.name = h.provider "
        "JOIN models_dim m ON m.name = h.model JOIN sources_dim s ON s.name = h.source;"
        "DROP TABLE history;"
        "ALTER TABLE history_v1_new RENAME TO history;"
        "CREATE INDEX idx_history_ts ON history(ts);"
        "CREATE UNIQUE INDEX idx_history_src ON history(src, src_id) WHERE src_id IS NOT NULL;";

    if (!exec(ddl.c_str(), err)) {
        rollback_quiet(db_);
        return false;
    }

    sqlite3_stmt* daily_st  = nullptr;
    sqlite3_stmt* hourly_st = nullptr;
    sqlite3_stmt* sel       = nullptr;
    bool ok = false;

    if (sqlite3_prepare_v2(db_, kDailyUpsert, -1, &daily_st, nullptr) != SQLITE_OK ||
        sqlite3_prepare_v2(db_, kHourlyUpsert, -1, &hourly_st, nullptr) != SQLITE_OK ||
        sqlite3_prepare_v2(db_, "SELECT ts, pid, mid, ok, ttfb_ms, ptok, ctok FROM history "
                                "ORDER BY ts;",
                           -1, &sel, nullptr) != SQLITE_OK) {
        err = last_error(db_);
    } else {
        ok = true;
        const long long now_ts      = static_cast<long long>(std::time(nullptr));
        const long long hour_cutoff = local_hour_start(now_ts) - 96LL * 3600;
        std::map<DayKey, RollAgg> daily;
        std::map<HourKey, RollAgg> hourly;
        std::string cur_day;
        DayHourCache lt;

        while (ok) {
            const int rc = sqlite3_step(sel);
            if (rc == SQLITE_DONE) break;
            if (rc != SQLITE_ROW) {
                err = last_error(db_);
                ok  = false;
                break;
            }
            const long long ts      = sqlite3_column_int64(sel, 0);
            const int       pid     = sqlite3_column_int(sel, 1);
            const int       mid     = sqlite3_column_int(sel, 2);
            const int       row_ok  = sqlite3_column_int(sel, 3);
            const int       ttfb    = sqlite3_column_int(sel, 4);
            const long long ptok    = sqlite3_column_int64(sel, 5);
            const long long ctok    = sqlite3_column_int64(sel, 6);

            std::string day;
            long long hts = 0;
            lt.lookup(ts, day, hts);
            if (!cur_day.empty() && day != cur_day) {
                ok = flush_roll_maps(daily_st, hourly_st, daily, hourly, db_, err);
                if (!ok) break;
            }
            cur_day = day;

            merge_values(daily[DayKey{day, pid, mid}], row_ok, ttfb, ptok, ctok);
            if (hts >= hour_cutoff) {
                merge_values(hourly[HourKey{hts, pid, mid}], row_ok, ttfb, ptok, ctok);
            }
        }
        if (ok) ok = flush_roll_maps(daily_st, hourly_st, daily, hourly, db_, err);
        if (ok && !exec("PRAGMA user_version=1;", err)) ok = false;
    }

    if (daily_st) sqlite3_finalize(daily_st);
    if (hourly_st) sqlite3_finalize(hourly_st);
    if (sel) sqlite3_finalize(sel);

    if (!ok) {
        rollback_quiet(db_);
        return false;
    }
    if (!exec("COMMIT;", err)) {
        rollback_quiet(db_);
        return false;
    }
    // 删掉旧表留下大量空闲页，整理一次把文件缩回去（失败不影响迁移结果）。
    std::string vacuum_err;
    exec("VACUUM;", vacuum_err);
    return true;
}

// ---------------------------------------------------------------------------
// 写入
// ---------------------------------------------------------------------------
bool StateStore::intern(const char* table, const std::string& name,
                        std::unordered_map<std::string, int>& cache, int& out,
                        std::string& err) {
    auto it = cache.find(name);
    if (it != cache.end()) {
        out = it->second;
        return true;
    }
    const std::string ins_sql = std::string("INSERT OR IGNORE INTO ") + table + "(name) VALUES (?);";
    sqlite3_stmt* st = nullptr;
    if (sqlite3_prepare_v2(db_, ins_sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
        err = last_error(db_);
        return false;
    }
    sqlite3_bind_text(st, 1, name.c_str(), -1, SQLITE_STATIC);
    const bool ins_ok = sqlite3_step(st) == SQLITE_DONE;
    if (!ins_ok) err = last_error(db_);
    sqlite3_finalize(st);
    if (!ins_ok) return false;

    const std::string sel_sql = std::string("SELECT id FROM ") + table + " WHERE name = ?;";
    if (sqlite3_prepare_v2(db_, sel_sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
        err = last_error(db_);
        return false;
    }
    sqlite3_bind_text(st, 1, name.c_str(), -1, SQLITE_STATIC);
    int id = 0;
    if (sqlite3_step(st) == SQLITE_ROW) id = sqlite3_column_int(st, 0);
    if (id <= 0 && err.empty()) err = "维度表查询失败";
    sqlite3_finalize(st);
    if (id <= 0) return false;
    cache.emplace(name, id);
    out = id;
    return true;
}

bool StateStore::bump_rev(std::string& err) {
    return exec("UPDATE history_meta SET v = v + 1 WHERE k = 'rev';", err);
}

bool StateStore::write_history_rows(const std::vector<HistoryRow>& rows, bool ignore_dup,
                                    std::size_t* inserted_out, std::size_t* skipped_out,
                                    std::string& err) {
    if (inserted_out) *inserted_out = 0;
    if (skipped_out) *skipped_out = 0;
    if (!db_) {
        err = "状态库未打开";
        return false;
    }
    if (rows.empty()) return true;

    sqlite3_stmt* ins = nullptr;
    // OR IGNORE 靠 (src, src_id) 唯一索引去重：重复导入不会翻倍。
    const char* ins_sql =
        ignore_dup
            ? "INSERT OR IGNORE INTO history (ts,pid,mid,status,ok,ttfb_ms,ptok,ctok,src,src_id) "
              "VALUES (?,?,?,?,?,?,?,?,?,?);"
            : "INSERT INTO history (ts,pid,mid,status,ok,ttfb_ms,ptok,ctok,src,src_id) "
              "VALUES (?,?,?,?,?,?,?,?,?,?);";
    if (sqlite3_prepare_v2(db_, ins_sql, -1, &ins, nullptr) != SQLITE_OK) {
        err = last_error(db_);
        return false;
    }
    if (!exec("BEGIN IMMEDIATE;", err)) {
        sqlite3_finalize(ins);
        return false;
    }

    sqlite3_stmt* daily_st  = nullptr;
    sqlite3_stmt* hourly_st = nullptr;
    if (sqlite3_prepare_v2(db_, kDailyUpsert, -1, &daily_st, nullptr) != SQLITE_OK ||
        sqlite3_prepare_v2(db_, kHourlyUpsert, -1, &hourly_st, nullptr) != SQLITE_OK) {
        err = last_error(db_);
        sqlite3_finalize(ins);
        if (daily_st) sqlite3_finalize(daily_st);
        if (hourly_st) sqlite3_finalize(hourly_st);
        rollback_quiet(db_);
        return false;
    }

    const long long now_ts      = static_cast<long long>(std::time(nullptr));
    const long long cur_hour    = local_hour_start(now_ts);
    const long long hour_cutoff = cur_hour - 96LL * 3600;
    if (last_prune_hour_ != cur_hour) {
        sqlite3_stmt* del = nullptr;
        if (sqlite3_prepare_v2(db_, "DELETE FROM history_hourly WHERE hour_ts < ?;", -1, &del,
                               nullptr) == SQLITE_OK) {
            sqlite3_bind_int64(del, 1, static_cast<sqlite3_int64>(hour_cutoff));
            sqlite3_step(del);
            sqlite3_finalize(del);
        }
        last_prune_hour_ = cur_hour;
    }

    std::map<DayKey, RollAgg> daily;
    std::map<HourKey, RollAgg> hourly;
    long long inserted = 0;
    long long skipped  = 0;
    bool ok            = true;
    DayHourCache lt;

    for (const HistoryRow& row : rows) {
        int pid = 0, mid = 0, sid = 0;
        if (!intern("providers_dim", row.provider, provider_ids_, pid, err) ||
            !intern("models_dim", row.model, model_ids_, mid, err) ||
            !intern("sources_dim", row.source, source_ids_, sid, err)) {
            ok = false;
            break;
        }

        sqlite3_reset(ins);
        sqlite3_clear_bindings(ins);
        sqlite3_bind_int64(ins, 1, static_cast<sqlite3_int64>(row.ts));
        sqlite3_bind_int(ins, 2, pid);
        sqlite3_bind_int(ins, 3, mid);
        sqlite3_bind_int(ins, 4, row.status);
        sqlite3_bind_int(ins, 5, row.ok ? 1 : 0);
        sqlite3_bind_int(ins, 6, row.ttfb_ms);
        sqlite3_bind_int64(ins, 7, static_cast<sqlite3_int64>(row.prompt_tokens));
        sqlite3_bind_int64(ins, 8, static_cast<sqlite3_int64>(row.completion_tokens));
        sqlite3_bind_int(ins, 9, sid);
        if (row.src_id > 0) {
            sqlite3_bind_int64(ins, 10, static_cast<sqlite3_int64>(row.src_id));
        } else {
            sqlite3_bind_null(ins, 10);
        }
        if (sqlite3_step(ins) != SQLITE_DONE) {
            err = last_error(db_);
            ok  = false;
            break;
        }
        const bool accepted = !ignore_dup || sqlite3_changes(db_) > 0;
        if (ignore_dup) {
            if (accepted) {
                ++inserted;
            } else {
                ++skipped;
            }
        }
        if (!accepted) continue;

        std::string day;
        long long hts = 0;
        lt.lookup(row.ts, day, hts);
        merge_row(daily[DayKey{day, pid, mid}], row);
        if (hts >= hour_cutoff) merge_row(hourly[HourKey{hts, pid, mid}], row);
    }

    if (ok) ok = flush_roll_maps(daily_st, hourly_st, daily, hourly, db_, err);
    if (ok) ok = bump_rev(err);

    sqlite3_finalize(ins);
    sqlite3_finalize(daily_st);
    sqlite3_finalize(hourly_st);

    if (!ok) {
        rollback_quiet(db_);
        return false;
    }
    if (!exec("COMMIT;", err)) {
        rollback_quiet(db_);
        return false;
    }
    if (inserted_out) *inserted_out = static_cast<std::size_t>(inserted);
    if (skipped_out) *skipped_out = static_cast<std::size_t>(skipped);
    ++history_rev_;
    return true;
}

bool StateStore::append_history(const std::vector<HistoryRow>& rows, std::string& err) {
    return write_history_rows(rows, false, nullptr, nullptr, err);
}

bool StateStore::import_history(const std::vector<HistoryRow>& rows, std::size_t& inserted,
                                std::size_t& skipped, std::string& err) {
    return write_history_rows(rows, true, &inserted, &skipped, err);
}

// ---------------------------------------------------------------------------
// 聚合查询
// ---------------------------------------------------------------------------
bool StateStore::history_query(int days, HistorySummary& out, std::string& err) {
    out = HistorySummary{};
    if (!db_) {
        err = "状态库未打开";
        return false;
    }
    if (days < 0) days = 0;
    const long long now_ts = static_cast<long long>(std::time(nullptr));
    out.to_ts              = now_ts;
    out.rev                = history_rev_;

    std::map<long long, SeriesAgg>   hour_series;
    std::map<std::string, SeriesAgg> day_series;
    std::map<std::string, GroupAgg>  prov_map;
    std::map<std::string, GroupAgg>  model_map;
    SeriesAgg total;
    TtfbHist  total_hist{};

    sqlite3_stmt* st = nullptr;
    bool ok          = true;

    if (days == 1) {
        const long long cur_hour    = local_hour_start(now_ts);
        const long long cutoff_hour = cur_hour - 23LL * 3600;
        out.from_ts                 = cutoff_hour;
        const char* sql =
            "SELECT d.hour_ts, p.name, m.name, d.requests, d.ok, d.ptok, d.ctok, d.ttfb_sum,"
            " d.ttfb_n, d.h0,d.h1,d.h2,d.h3,d.h4,d.h5,d.h6,d.h7,d.h8,d.h9 "
            "FROM history_hourly d JOIN providers_dim p ON p.id = d.pid "
            "JOIN models_dim m ON m.id = d.mid WHERE d.hour_ts >= ? ORDER BY d.hour_ts;";
        if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) {
            err = last_error(db_);
            return false;
        }
        sqlite3_bind_int64(st, 1, cutoff_hour);
        int rc = SQLITE_ROW;
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            const long long hour = sqlite3_column_int64(st, 0);
            const RollRowData r  = read_roll_row(st);
            hour_series[hour].add(r);
            total.add(r);
            prov_map[r.provider].add(r);
            model_map[r.model].add(r);
            ttfb_hist_merge(total_hist, r.hist);
        }
        if (rc != SQLITE_DONE) {
            err = last_error(db_);
            ok  = false;
        }
        sqlite3_finalize(st);
        st = nullptr;
    } else {
        std::string cutoff_day;
        if (days >= 2) {
            const long long start_ts = now_ts - static_cast<long long>(days - 1) * 86400LL;
            cutoff_day               = local_day(start_ts);
            out.from_ts              = local_day_start(start_ts);
        }
        const char* sql =
            "SELECT d.day, p.name, m.name, d.requests, d.ok, d.ptok, d.ctok, d.ttfb_sum,"
            " d.ttfb_n, d.h0,d.h1,d.h2,d.h3,d.h4,d.h5,d.h6,d.h7,d.h8,d.h9 "
            "FROM history_daily d JOIN providers_dim p ON p.id = d.pid "
            "JOIN models_dim m ON m.id = d.mid "
            "WHERE (? = '' OR d.day >= ?) ORDER BY d.day;";
        if (sqlite3_prepare_v2(db_, sql, -1, &st, nullptr) != SQLITE_OK) {
            err = last_error(db_);
            return false;
        }
        sqlite3_bind_text(st, 1, cutoff_day.c_str(), -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 2, cutoff_day.c_str(), -1, SQLITE_STATIC);
        int rc = SQLITE_ROW;
        while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
            const unsigned char* dp = sqlite3_column_text(st, 0);
            const std::string day   = dp ? reinterpret_cast<const char*>(dp) : "";
            const RollRowData r     = read_roll_row(st);
            day_series[day].add(r);
            total.add(r);
            prov_map[r.provider].add(r);
            model_map[r.model].add(r);
            ttfb_hist_merge(total_hist, r.hist);
        }
        if (rc != SQLITE_DONE) {
            err = last_error(db_);
            ok  = false;
        }
        sqlite3_finalize(st);
        st = nullptr;
    }
    if (!ok) return false;

    for (const auto& kv : day_series) {
        HistoryDay d;
        d.date              = kv.first;
        d.requests          = kv.second.requests;
        d.ok                = kv.second.ok;
        d.fail              = d.requests - d.ok;
        d.prompt_tokens     = kv.second.ptok;
        d.completion_tokens = kv.second.ctok;
        d.tokens            = d.prompt_tokens + d.completion_tokens;
        d.avg_ttfb_ms       = kv.second.avg_ttfb();
        out.days.push_back(std::move(d));
    }
    for (const auto& kv : hour_series) {
        HistoryHour h;
        h.hour_ts           = kv.first;
        h.requests          = kv.second.requests;
        h.ok                = kv.second.ok;
        h.fail              = h.requests - h.ok;
        h.prompt_tokens     = kv.second.ptok;
        h.completion_tokens = kv.second.ctok;
        h.tokens            = h.prompt_tokens + h.completion_tokens;
        h.avg_ttfb_ms       = kv.second.avg_ttfb();
        out.hours.push_back(std::move(h));
    }

    out.requests          = total.requests;
    out.ok                = total.ok;
    out.fail              = total.requests - total.ok;
    out.prompt_tokens     = total.ptok;
    out.completion_tokens = total.ctok;
    out.tokens            = out.prompt_tokens + out.completion_tokens;
    out.avg_ttfb_ms       = total.avg_ttfb();
    out.p50_ttfb_ms       = ttfb_hist_percentile(total_hist, 0.50);
    out.p95_ttfb_ms       = ttfb_hist_percentile(total_hist, 0.95);
    out.ttfb_hist         = total_hist;
    out.active_providers  = static_cast<int>(prov_map.size());
    out.active_models     = static_cast<int>(model_map.size());
    out.providers         = make_groups(prov_map, false);
    out.models            = make_groups(model_map, true);
    return true;
}

// ---------------------------------------------------------------------------
// 原始记录分页
// ---------------------------------------------------------------------------
bool StateStore::history_records(const HistoryRecordQuery& query, HistoryRecordPage& out,
                                 std::string& err) {
    out = HistoryRecordPage{};
    if (!db_) {
        err = "状态库未打开";
        return false;
    }

    int limit = query.limit;
    if (limit < 1) limit = 1;
    if (limit > 500) limit = 500;
    const int offset = query.offset < 0 ? 0 : query.offset;

    std::string where = " WHERE 1=1";
    if (query.from_ts > 0) where += " AND h.ts >= ?";
    if (query.to_ts > 0) where += " AND h.ts < ?";
    if (!query.provider.empty()) where += " AND p.name = ?";
    if (!query.model.empty()) where += " AND m.name = ?";
    if (query.ok_filter == 0) where += " AND h.ok = 0";
    else if (query.ok_filter == 1) where += " AND h.ok = 1";

    const std::string base_from =
        " FROM history h JOIN providers_dim p ON p.id = h.pid JOIN models_dim m ON m.id = h.mid"
        " JOIN sources_dim s ON s.id = h.src";

    auto bind_filters = [&](sqlite3_stmt* st) {
        int idx = 1;
        if (query.from_ts > 0) {
            sqlite3_bind_int64(st, idx++, static_cast<sqlite3_int64>(query.from_ts));
        }
        if (query.to_ts > 0) {
            sqlite3_bind_int64(st, idx++, static_cast<sqlite3_int64>(query.to_ts));
        }
        if (!query.provider.empty()) {
            sqlite3_bind_text(st, idx++, query.provider.c_str(), -1, SQLITE_STATIC);
        }
        if (!query.model.empty()) {
            sqlite3_bind_text(st, idx++, query.model.c_str(), -1, SQLITE_STATIC);
        }
        return idx;
    };

    const std::string count_sql = "SELECT COUNT(*)" + base_from + where + ";";
    sqlite3_stmt* st            = nullptr;
    if (sqlite3_prepare_v2(db_, count_sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
        err = last_error(db_);
        return false;
    }
    bind_filters(st);
    if (sqlite3_step(st) == SQLITE_ROW) out.total = sqlite3_column_int64(st, 0);
    sqlite3_finalize(st);

    const std::string rows_sql =
        "SELECT h.ts, p.name, m.name, h.status, h.ok, h.ttfb_ms, h.ptok, h.ctok, s.name" +
        base_from + where + " ORDER BY h.ts DESC, h.rowid DESC LIMIT ? OFFSET ?;";
    if (sqlite3_prepare_v2(db_, rows_sql.c_str(), -1, &st, nullptr) != SQLITE_OK) {
        err = last_error(db_);
        return false;
    }
    const int next = bind_filters(st);
    sqlite3_bind_int(st, next, limit);
    sqlite3_bind_int(st, next + 1, offset);
    int rc = SQLITE_ROW;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        HistoryRecord r;
        r.ts     = sqlite3_column_int64(st, 0);
        if (const unsigned char* p = sqlite3_column_text(st, 1))
            r.provider.assign(reinterpret_cast<const char*>(p));
        if (const unsigned char* p = sqlite3_column_text(st, 2))
            r.model.assign(reinterpret_cast<const char*>(p));
        r.status            = sqlite3_column_int(st, 3);
        r.ok                = sqlite3_column_int(st, 4) != 0;
        r.ttfb_ms           = sqlite3_column_int(st, 5);
        r.prompt_tokens     = sqlite3_column_int64(st, 6);
        r.completion_tokens = sqlite3_column_int64(st, 7);
        if (const unsigned char* p = sqlite3_column_text(st, 8))
            r.source.assign(reinterpret_cast<const char*>(p));
        out.rows.push_back(std::move(r));
    }
    if (rc != SQLITE_DONE) {
        err = last_error(db_);
        sqlite3_finalize(st);
        return false;
    }
    sqlite3_finalize(st);
    return true;
}

} // namespace slapi
