#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

#include <rewind/ignore.hpp>
#include <rewind/store.hpp>

namespace rewindfs::diff {

struct Entry {
    char status = 'M';
    std::string path;
    bool kind_change = false;
    std::optional<uint64_t> size_before;
    std::optional<uint64_t> size_after;
};

struct Summary {
    size_t added = 0;
    size_t modified = 0;
    size_t removed = 0;
};

// 두 트리를 제외 규칙에 따라 순회·비교한다. 심링크는 따라가지 않는다.
std::vector<Entry> diff_trees(const std::filesystem::path& a_root, const std::filesystem::path& b_root,
                              const IgnoreRules& rules);

// 각 인자는 스냅샷 id, 핀 이름, "current" 중 하나. 락은 공유 모드로 한 번만 잡는다.
std::vector<Entry> diff_snapshots(const store::Root& root, const std::string& a_arg, const std::string& b_arg);

Summary summarize(const std::vector<Entry>& entries);
std::string format_human(const std::vector<Entry>& entries);
std::string format_json(const std::vector<Entry>& entries);

}  // namespace rewindfs::diff
