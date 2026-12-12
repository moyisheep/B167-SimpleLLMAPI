#include "store/importer.h"

#include "store/store.h"

#include <sqlite3.h>

#include <cctype>
#include <cstdio>
#include <ctime>
#include <set>
#include <string>
#include <vector>

namespace slapi {
namespace {

#ifdef _WIN32
time_t utc_mktime(std::tm* tm) { return _mkgmtime(tm); }
#else
time_t utc_mktime(std::tm* tm) { return timegm(tm); }
#endif

std::string trim_copy(std::string_view raw) {
    std::size_t b = 0;
    std::size_t e = raw.size();
    while (b < e && std::isspace(static_cast<unsigned char>(raw[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(raw[e - 1]))) --e;
    return std::string(raw.substr(b, e - b));
}

std::string lower_copy(std::string_view raw) {
    std::string out;
    out.reserve(raw.size());
    for (char c : raw) out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return out;
}

/// FreeLLMAPI 的 created_at 是 TEXT，SQLite datetime('now') 的 UTC 形式
/// "YYYY-MM-DD HH:MM:SS"；也兼容 ISO8601 和纯数字时间戳。
bool parse_timestamp(std::string_view raw, long long& out) {
    const std::string s = trim_copy(raw);
    if (s.empty()) return false;

    bool digits = true;
    for (char c : s) {
        if (!std::isdigit(static_cast<unsigned char>(c))) {
            digits = false;
            break;
        }
    }
    if (digits) {
        long long v = std::atoll(s.c_str());
        if (v <= 0) return false;
        if (s.size() >= 13) v /= 1000;   // 毫秒
        out = v;
        return true;
    }

    std::string t = s;
    for (char& c : t) {
        if (c == 'T') c = ' ';
    }
    int y = 0, mo = 0, d = 0, h = 0, mi = 0, se = 0;
    if (std::sscanf(t.c_str(), "%d-%d-%d %d:%d:%d", &y, &mo, &d, &h, &mi, &se) < 3) return false;
    if (y < 1970 || mo < 1 || mo > 12 || d < 1 || d > 31) return false;

    std::tm tm{};
    tm.tm_year = y - 1900;
    tm.tm_mon  = mo - 1;
    tm.tm_mday = d;
    tm.tm_hour = h;
    tm.tm_min  = mi;
    tm.tm_sec  = se;

    const time_t v = utc_mktime(&tm);
    if (v <= 0) return false;
    out = static_cast<long long>(v);
    return true;
}

/// FreeLLMAPI 的 status 是字符串（success / error / rate_limited ...），
/// 也兼容直接存 HTTP 状态码。返回是否成功，顺带取出码值。
bool status_is_ok(const std::string& raw, int& code) {
    const std::string s = lower_copy(trim_copy(raw));
    code = 0;
    if (s.empty()) return false;

    bool digits = true;
    for (char c : s) {
        if (!std::isdigit(static_cast<unsigned char>(c))) {
            digits = false;
            break;
        }
    }
    if (digits) {
        code = std::atoi(s.c_str());
        return code >= 200 && code < 300;
    }

    if (s == "success" || s == "ok" || s == "completed" || s == "done" || s == "streamed" ||
        s == "stream") {
        code = 200;
        return true;
    }
    if (s == "rate_limited" || s == "ratelimited" || s == "throttled") code = 429;
    else if (s == "unauthorized" || s == "auth_error") code = 401;
    else if (s == "timeout" || s == "timed_out") code = 0;
    else code = 0;
    return false;
}

/// 取一列的 TEXT；列号 < 0 或 NULL 返回空串。
std::string col_text(sqlite3_stmt* stmt, int idx) {
    if (idx < 0) return std::string();
    const unsigned char* p = sqlite3_column_text(stmt, idx);
    return p ? std::string(reinterpret_cast<const char*>(p)) : std::string();
}

long long col_int(sqlite3_stmt* stmt, int idx) {
    if (idx < 0) return 0;
    return static_cast<long long>(sqlite3_column_int64(stmt, idx));
}

} // namespace

ImportStats import_freellmapi(const std::filesystem::path& src_db,
                              const std::filesystem::path& dst_db, bool dry_run) {
    ImportStats st;

    sqlite3* sdb = nullptr;
    const int rc = sqlite3_open_v2(src_db.string().c_str(), &sdb, SQLITE_OPEN_READONLY, nullptr);
    if (rc != SQLITE_OK) {
        st.error = sdb ? sqlite3_errmsg(sdb) : "打不开源库";
        if (sdb) sqlite3_close(sdb);
        return st;
    }

    // 探测列：不同版本的 FreeLLMAPI 给 requests 补过列，缺的就用默认值。
    std::set<std::string> cols;
    {
        sqlite3_stmt* stmt = nullptr;
        if (sqlite3_prepare_v2(sdb, "PRAGMA table_info(requests);", -1, &stmt, nullptr) !=
            SQLITE_OK) {
            st.error = sqlite3_errmsg(sdb);
            sqlite3_close(sdb);
            return st;
        }
        while (sqlite3_step(stmt) == SQLITE_ROW) {
            const unsigned char* name = sqlite3_column_text(stmt, 1);
            if (name) cols.insert(std::string(reinterpret_cast<const char*>(name)));
        }
        sqlite3_finalize(stmt);
    }
    if (cols.empty()) {
        st.error = "源库里没有 requests 表，不是 FreeLLMAPI 的库？";
        sqlite3_close(sdb);
        return st;
    }
    if (!cols.count("created_at") || !cols.count("platform") || !cols.count("model_id")) {
        st.error = "requests 表缺少 created_at / platform / model_id，无法导入";
        sqlite3_close(sdb);
        return st;
    }

    const bool has_status = cols.count("status") > 0;
    const bool has_in     = cols.count("input_tokens") > 0;
    const bool has_out    = cols.count("output_tokens") > 0;
    const bool has_lat    = cols.count("latency_ms") > 0;
    const bool has_ttfb   = cols.count("ttfb_ms") > 0;
    const bool has_id     = cols.count("id") > 0;

    std::string sql = "SELECT ";
    sql += has_id ? "id" : "rowid";
    sql += ", created_at, platform, model_id";
    sql += has_status ? ", status" : ", ''";
    sql += has_in ? ", input_tokens" : ", 0";
    sql += has_out ? ", output_tokens" : ", 0";
    sql += has_lat ? ", latency_ms" : ", 0";
    sql += has_ttfb ? ", ttfb_ms" : ", 0";
    sql += " FROM requests ORDER BY created_at;";

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(sdb, sql.c_str(), -1, &stmt, nullptr) != SQLITE_OK) {
        st.error = sqlite3_errmsg(sdb);
        sqlite3_close(sdb);
        return st;
    }

    StateStore store;
    if (!dry_run) {
        std::string err;
        if (!store.open(dst_db, err)) {
            st.error = "打不开目标库：" + err;
            sqlite3_finalize(stmt);
            sqlite3_close(sdb);
            return st;
        }
    }

    std::vector<HistoryRow> batch;
    batch.reserve(1000);

    auto flush = [&]() -> bool {
        if (batch.empty()) return true;
        if (dry_run) {
            st.inserted += batch.size();
        } else {
            std::size_t ins = 0, skp = 0;
            std::string err;
            if (!store.import_history(batch, ins, skp, err)) {
                st.error = err;
                return false;
            }
            st.inserted += ins;
            st.skipped += skp;
        }
        batch.clear();
        return true;
    };

    while (sqlite3_step(stmt) == SQLITE_ROW) {
        ++st.read;

        long long ts = 0;
        if (!parse_timestamp(col_text(stmt, 1), ts)) {
            ++st.ignored;
            continue;
        }
        const std::string provider = trim_copy(col_text(stmt, 2));
        const std::string model    = trim_copy(col_text(stmt, 3));
        if (provider.empty() || model.empty()) {
            ++st.ignored;
            continue;
        }

        HistoryRow row;
        row.ts     = ts;
        row.provider = provider;
        row.model    = model;
        row.src_id   = col_int(stmt, 0);
        row.ok       = status_is_ok(col_text(stmt, 4), row.status);
        row.prompt_tokens     = col_int(stmt, 5);
        row.completion_tokens = col_int(stmt, 6);
        row.ttfb_ms           = static_cast<int>(col_int(stmt, 8));
        if (row.ttfb_ms <= 0) {
            // 老库没有 ttfb_ms；latency_ms 是全量延迟，拿来做近似没有意义，留 0。
            row.ttfb_ms = 0;
        }
        row.source = "freellmapi";

        if (st.min_ts == 0 || ts < st.min_ts) st.min_ts = ts;
        if (st.max_ts == 0 || ts > st.max_ts) st.max_ts = ts;

        batch.push_back(std::move(row));
        if (batch.size() >= 1000 && !flush()) break;
    }
    sqlite3_finalize(stmt);
    sqlite3_close(sdb);

    if (st.error.empty()) flush();
    return st;
}

} // namespace slapi
