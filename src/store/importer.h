#pragma once

#include <cstddef>
#include <filesystem>
#include <string>

namespace slapi {

struct ImportStats {
    std::size_t read     = 0;   // 读到多少行
    std::size_t inserted = 0;   // 新写入
    std::size_t skipped  = 0;   // 已在库里（按 source + 源行 id 去重）
    std::size_t ignored  = 0;   // 缺字段/时间解析不了，丢弃
    long long   min_ts   = 0;
    long long   max_ts   = 0;
    std::string error;
};

/// 把 FreeLLMAPI 的 SQLite 库（requests 表）搬进目标库的 history 表。
/// 源库只读打开；列名按已知 schema 取，缺列就补默认值，不要求版本完全一致。
/// dry_run 只统计不写。
ImportStats import_freellmapi(const std::filesystem::path& src_db,
                              const std::filesystem::path& dst_db, bool dry_run);

} // namespace slapi
