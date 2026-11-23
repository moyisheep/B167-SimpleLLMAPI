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

} // namespace slapi
