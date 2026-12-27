#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <string>

#include <sys/types.h>

#include <rewind/ignore.hpp>
#include <rewind/types.hpp>

namespace rewindfs::fsops {

struct CloneStats {
    size_t skipped_special = 0;
};

// dst는 존재하지 않아야 한다. 심링크는 readlink+symlink로 보존한다.
void clone_entry(const std::filesystem::path& src, const std::filesystem::path& dst);

// dst_root는 존재하지 않아야 하며 0700으로 생성된다.
// 제외 규칙에 걸리는 항목은 건너뛴다. 최상위 순회와 규칙 때문에 재귀하는 느린 경로에서는
// 특수 파일(FIFO/소켓/장치)을 열지 않고 건너뛰고 skipped_special에 센다.
// 제외 규칙이 닿지 않는 디렉터리는 clonefile로 통째로 복제되며(빠른 경로), 그 안의 특수 파일은
// APFS가 연지 않은 채 그대로 복제된다. 루트 바로 아래의 .rewind만 항상 제외되며,
// 하위 디렉터리의 .rewind는 일반 콘텐츠로 취급된다.
void clone_root_contents(const std::filesystem::path& src_root, const std::filesystem::path& dst_root,
                         const IgnoreRules& rules, CloneStats* stats = nullptr);

void atomic_write_file(const std::filesystem::path& path, const std::string& content, mode_t mode = 0644);

std::string read_file(const std::filesystem::path& path);

bool clonefile_supported(const std::filesystem::path& probe_dir,
                         const std::function<int(const char*, const char*, int)>& clone_fn = {});

void remove_tree_quiet(const std::filesystem::path& p) noexcept;

// 읽기 전용 디렉터리도 소유자 권한을 chmod한 뒤 제거한다.
void remove_tree(const std::filesystem::path& p);

std::string normalize_rel_path(const std::string& rel);

// 마지막 성분을 제외한 조상 성분 중 심링크가 있는지 검사한다.
bool has_symlink_component(const std::filesystem::path& root, const std::string& rel);

void rename_path(const std::filesystem::path& from, const std::filesystem::path& to);

void test_crash_point(const std::string& name);

}  // namespace rewindfs::fsops
