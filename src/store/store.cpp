#include "store/store.h"

#include <sqlite3.h>

#include <ctime>
#include <utility>

namespace slapi {
namespace {

std::string last_error(sqlite3* db) {
    return std::string(sqlite3_errmsg(db));
}

} // namespace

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

    // WAL + NORMAL：一秒一次的小写入不需要 fsync 级别的持久性保证。
    if (!exec("PRAGMA journal_mode=WAL;", err) || !exec("PRAGMA synchronous=NORMAL;", err) ||
        !exec("PRAGMA busy_timeout=3000;", err)) {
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

    return true;
}

void StateStore::close() {
    if (db_) {
        sqlite3_close(db_);
        db_ = nullptr;
    }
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

// ---------------------------------------------------------------------------
// 调用历史
// ---------------------------------------------------------------------------
bool StateStore::create_history(std::string& err) {
    return exec("CREATE TABLE IF NOT EXISTS history ("
                "  id INTEGER PRIMARY KEY AUTOINCREMENT,"
                "  ts INTEGER NOT NULL,"
                "  provider TEXT NOT NULL,"
                "  model TEXT NOT NULL,"
                "  status INTEGER NOT NULL DEFAULT 0,"
                "  ok INTEGER NOT NULL DEFAULT 0,"
                "  ttfb_ms INTEGER NOT NULL DEFAULT 0,"
                "  prompt_tokens INTEGER NOT NULL DEFAULT 0,"
                "  completion_tokens INTEGER NOT NULL DEFAULT 0,"
                "  source TEXT NOT NULL DEFAULT 'live',"
                "  src_id INTEGER"
                ");",
                err) &&
           exec("CREATE UNIQUE INDEX IF NOT EXISTS idx_history_src ON history(source, src_id) "
                "WHERE src_id IS NOT NULL;",
                err) &&
           exec("CREATE INDEX IF NOT EXISTS idx_history_ts ON history(ts);", err);
}

bool StateStore::append_history(const std::vector<HistoryRow>& rows, std::string& err) {
    if (!db_) {
        err = "状态库未打开";
        return false;
    }
    if (rows.empty()) return true;

    sqlite3_stmt* stmt = nullptr;
    if (sqlite3_prepare_v2(
            db_,
            "INSERT INTO history (ts, provider, model, status, ok, ttfb_ms, prompt_tokens, "
            "completion_tokens, source, src_id) VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
            -1, &stmt, nullptr) != SQLITE_OK) {
        err = last_error(db_);
        return false;
    }

    bool ok = true;
    exec("BEGIN;", err);
    for (const HistoryRow& row : rows) {
        sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(row.ts));
        sqlite3_bind_text(stmt, 2, row.provider.c_str(), -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 3, row.model.c_str(), -1, SQLITE_STATIC);
        sqlite3_bind_int(stmt, 4, row.status);
        sqlite3_bind_int(stmt, 5, row.ok ? 1 : 0);
        sqlite3_bind_int(stmt, 6, row.ttfb_ms);
        sqlite3_bind_int64(stmt, 7, static_cast<sqlite3_int64>(row.prompt_tokens));
        sqlite3_bind_int64(stmt, 8, static_cast<sqlite3_int64>(row.completion_tokens));
        sqlite3_bind_text(stmt, 9, row.source.c_str(), -1, SQLITE_STATIC);
        if (row.src_id > 0) {
            sqlite3_bind_int64(stmt, 10, static_cast<sqlite3_int64>(row.src_id));
        } else {
            sqlite3_bind_null(stmt, 10);
        }

        if (sqlite3_step(stmt) != SQLITE_DONE) {
            ok  = false;
            err = last_error(db_);
            break;
        }
        sqlite3_reset(stmt);
    }
    sqlite3_finalize(stmt);

    if (!ok) {
        exec("ROLLBACK;", err);
        return false;
    }
    return exec("COMMIT;", err);
}

bool StateStore::import_history(const std::vector<HistoryRow>& rows, std::size_t& inserted,
                                std::size_t& skipped, std::string& err) {
    inserted = 0;
    skipped  = 0;
    if (!db_) {
        err = "状态库未打开";
        return false;
    }
    if (rows.empty()) return true;

    sqlite3_stmt* stmt = nullptr;
    // OR IGNORE 靠 (source, src_id) 唯一索引去重：重复导入不会翻倍。
    if (sqlite3_prepare_v2(
            db_,
            "INSERT OR IGNORE INTO history (ts, provider, model, status, ok, ttfb_ms, "
            "prompt_tokens, completion_tokens, source, src_id) "
            "VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?);",
            -1, &stmt, nullptr) != SQLITE_OK) {
        err = last_error(db_);
        return false;
    }

    exec("BEGIN;", err);
    for (const HistoryRow& row : rows) {
        sqlite3_bind_int64(stmt, 1, static_cast<sqlite3_int64>(row.ts));
        sqlite3_bind_text(stmt, 2, row.provider.c_str(), -1, SQLITE_STATIC);
        sqlite3_bind_text(stmt, 3, row.model.c_str(), -1, SQLITE_STATIC);
        sqlite3_bind_int(stmt, 4, row.status);
        sqlite3_bind_int(stmt, 5, row.ok ? 1 : 0);
        sqlite3_bind_int(stmt, 6, row.ttfb_ms);
        sqlite3_bind_int64(stmt, 7, static_cast<sqlite3_int64>(row.prompt_tokens));
        sqlite3_bind_int64(stmt, 8, static_cast<sqlite3_int64>(row.completion_tokens));
        sqlite3_bind_text(stmt, 9, row.source.c_str(), -1, SQLITE_STATIC);
        sqlite3_bind_int64(stmt, 10, static_cast<sqlite3_int64>(row.src_id));

        if (sqlite3_step(stmt) != SQLITE_DONE) {
            err = last_error(db_);
            sqlite3_finalize(stmt);
            exec("ROLLBACK;", err);
            return false;
        }
        if (sqlite3_changes(db_) > 0) {
            ++inserted;
        } else {
            ++skipped;
        }
        sqlite3_reset(stmt);
    }
    sqlite3_finalize(stmt);
    return exec("COMMIT;", err);
}

namespace {

/// 读一行 provider/model 聚合结果。
void read_groups(sqlite3_stmt* stmt, std::vector<HistoryGroup>& out) {
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        HistoryGroup g;
        g.name     = sqlite3_column_text(stmt, 0) ? reinterpret_cast<const char*>(
                                                       sqlite3_column_text(stmt, 0))
                                                 : "";
        g.requests = sqlite3_column_int64(stmt, 1);
        g.ok       = sqlite3_column_int64(stmt, 2);
        g.fail     = g.requests - g.ok;
        g.tokens   = sqlite3_column_int64(stmt, 3);
        const double avg = sqlite3_column_double(stmt, 4);
        g.avg_ttfb_ms    = avg;
        out.push_back(std::move(g));
    }
}

} // namespace

bool StateStore::history_summary(int days, std::vector<HistoryDay>& days_out,
                                 std::vector<HistoryGroup>& providers_out,
                                 std::vector<HistoryGroup>& models_out,
                                 long long& total_requests, long long& total_ok,
                                 long long& total_fail, long long& total_tokens,
                                 std::string& err) {
    days_out.clear();
    providers_out.clear();
    models_out.clear();
    total_requests = total_ok = total_fail = total_tokens = 0;

    if (!db_) {
        err = "状态库未打开";
        return false;
    }
    if (days < 1) days = 1;
    if (days > 365) days = 365;

    const long long cutoff = static_cast<long long>(std::time(nullptr)) - days * 86400LL;

    sqlite3_stmt* stmt = nullptr;

    // 总计
    if (sqlite3_prepare_v2(
            db_,
            "SELECT COUNT(*), COALESCE(SUM(ok),0), "
            "COALESCE(SUM(prompt_tokens + completion_tokens),0) FROM history WHERE ts >= ?;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        err = last_error(db_);
        return false;
    }
    sqlite3_bind_int64(stmt, 1, cutoff);
    if (sqlite3_step(stmt) == SQLITE_ROW) {
        total_requests = sqlite3_column_int64(stmt, 0);
        total_ok       = sqlite3_column_int64(stmt, 1);
        total_tokens   = sqlite3_column_int64(stmt, 2);
        total_fail     = total_requests - total_ok;
    }
    sqlite3_finalize(stmt);

    // 按天（本地时区，和用户看到的日期一致）
    if (sqlite3_prepare_v2(
            db_,
            "SELECT date(ts, 'unixepoch', 'localtime') AS d, COUNT(*), "
            "COALESCE(SUM(ok),0), COALESCE(SUM(prompt_tokens + completion_tokens),0) "
            "FROM history WHERE ts >= ? GROUP BY d ORDER BY d;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        err = last_error(db_);
        return false;
    }
    sqlite3_bind_int64(stmt, 1, cutoff);
    while (sqlite3_step(stmt) == SQLITE_ROW) {
        HistoryDay day;
        day.date     = sqlite3_column_text(stmt, 0) ? reinterpret_cast<const char*>(
                                                          sqlite3_column_text(stmt, 0))
                                                    : "";
        day.requests = sqlite3_column_int64(stmt, 1);
        day.ok       = sqlite3_column_int64(stmt, 2);
        day.tokens   = sqlite3_column_int64(stmt, 3);
        days_out.push_back(std::move(day));
    }
    sqlite3_finalize(stmt);

    // 按 provider
    if (sqlite3_prepare_v2(
            db_,
            "SELECT provider, COUNT(*), COALESCE(SUM(ok),0), "
            "COALESCE(SUM(prompt_tokens + completion_tokens),0), "
            "COALESCE(AVG(CASE WHEN ttfb_ms > 0 THEN ttfb_ms END), 0) "
            "FROM history WHERE ts >= ? GROUP BY provider ORDER BY COUNT(*) DESC;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        err = last_error(db_);
        return false;
    }
    sqlite3_bind_int64(stmt, 1, cutoff);
    read_groups(stmt, providers_out);
    sqlite3_finalize(stmt);

    // 按 model
    if (sqlite3_prepare_v2(
            db_,
            "SELECT model, COUNT(*), COALESCE(SUM(ok),0), "
            "COALESCE(SUM(prompt_tokens + completion_tokens),0), "
            "COALESCE(AVG(CASE WHEN ttfb_ms > 0 THEN ttfb_ms END), 0) "
            "FROM history WHERE ts >= ? GROUP BY model ORDER BY COUNT(*) DESC LIMIT 30;",
            -1, &stmt, nullptr) != SQLITE_OK) {
        err = last_error(db_);
        return false;
    }
    sqlite3_bind_int64(stmt, 1, cutoff);
    read_groups(stmt, models_out);
    sqlite3_finalize(stmt);

    return true;
}


} // namespace slapi
