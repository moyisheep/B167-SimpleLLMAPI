#pragma once

#include <filesystem>
#include <string>
#include <string_view>

struct sqlite3;

namespace slapi {

/// 单表单行的状态持久化。只在 io 线程使用，因此不加锁。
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

private:
    bool exec(const char* sql, std::string& err);

    sqlite3* db_ = nullptr;
};

} // namespace slapi
