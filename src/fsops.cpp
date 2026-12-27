#include <rewind/fsops.hpp>

#include <rewind/platform.hpp>

#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <system_error>
#include <vector>

namespace rewindfs::fsops {

namespace {

namespace fs = std::filesystem;

[[noreturn]] void throw_ec(const fs::path& path, const std::error_code& ec) {
    throw Error(ec.message() + " — " + path.string());
}

void clone_dir_contents(const fs::path& src_dir, const fs::path& dst_dir, const std::string& rel_prefix,
                        const IgnoreRules& rules, CloneStats* stats) {
    std::error_code ec;
    fs::directory_iterator it(src_dir, ec);
    if (ec) {
        throw_ec(src_dir, ec);
    }
    const fs::directory_iterator end;
    while (it != end) {
        if (ec) {
            throw_ec(src_dir, ec);
        }
        const fs::directory_entry& entry = *it;
        const std::string name = entry.path().filename().string();
        const std::string child_rel = rel_prefix.empty() ? name : rel_prefix + "/" + name;

        std::error_code status_ec;
        const fs::file_status status = entry.symlink_status(status_ec);
        if (status_ec) {
            throw_ec(entry.path(), status_ec);
        }
        const bool is_link = platform::is_link_like(entry.path());
        const bool is_dir = !is_link && fs::is_directory(status);
        const bool is_regular = !is_link && fs::is_regular_file(status);
        if (!rules.is_excluded(child_rel, is_dir)) {
            if (!is_dir && !is_regular && !is_link) {
                if (stats != nullptr) {
                    stats->skipped_special += 1;
                }
            } else {
                const fs::path src_child = entry.path();
                const fs::path dst_child = dst_dir / entry.path().filename();
                if (is_dir) {
                    if (!rules.may_contain_excluded(child_rel)) {
                        clone_entry(src_child, dst_child);
                    } else {
                        platform::create_directory(dst_child, 0700);
                        clone_dir_contents(src_child, dst_child, child_rel, rules, stats);
                        platform::copy_xattrs(src_child, dst_child);
                        platform::copy_directory_metadata(src_child, dst_child);
                    }
                } else {
                    clone_entry(src_child, dst_child);
                }
            }
        }
        it.increment(ec);
        if (ec) {
            throw_ec(src_dir, ec);
        }
    }
}

void remove_tree_impl(const fs::path& p) {
    std::error_code ec;
    const fs::file_status st = fs::symlink_status(p, ec);
    if (ec) {
        if (ec == std::errc::no_such_file_or_directory) {
            return;
        }
        throw_ec(p, ec);
    }
    if (!fs::is_directory(st) || platform::is_link_like(p)) {
        fs::remove(p, ec);
        if (ec && ec != std::errc::no_such_file_or_directory) {
            throw_ec(p, ec);
        }
        return;
    }
    platform::make_writable(p);
    std::vector<fs::path> children;
    fs::directory_iterator it(p, ec);
    if (ec) {
        throw_ec(p, ec);
    }
    const fs::directory_iterator end;
    while (it != end) {
        children.push_back(it->path());
        it.increment(ec);
        if (ec) {
            throw_ec(p, ec);
        }
    }
    for (const fs::path& child : children) {
        remove_tree_impl(child);
    }
    fs::remove(p, ec);
    if (ec && ec != std::errc::no_such_file_or_directory) {
        throw_ec(p, ec);
    }
}

}  // namespace

void clone_entry(const fs::path& src, const fs::path& dst) {
    if (platform::is_link_like(src)) {
        platform::clone_link(src, dst);
        return;
    }
    std::error_code ec;
    const fs::file_status st = fs::symlink_status(src, ec);
    if (ec) {
        throw_ec(src, ec);
    }
    if (fs::is_directory(st)) {
        platform::clone_directory(src, dst);
        return;
    }
    if (fs::is_regular_file(st)) {
        platform::clone_regular_file(src, dst);
        return;
    }
    throw Error("지원하지 않는 파일 형식입니다 — " + src.string());
}

void clone_root_contents(const fs::path& src_root, const fs::path& dst_root, const IgnoreRules& rules,
                         CloneStats* stats) {
    platform::create_directory(dst_root, 0700);
    try {
        std::error_code ec;
        const fs::file_status root_st = fs::symlink_status(src_root, ec);
        if (ec) {
            throw_ec(src_root, ec);
        }
        if (!fs::is_directory(root_st)) {
            throw Error("소스가 디렉터리가 아닙니다 — " + src_root.string());
        }
        clone_dir_contents(src_root, dst_root, "", rules, stats);
    } catch (...) {
        remove_tree_quiet(dst_root);
        throw;
    }
}

void atomic_write_file(const fs::path& path, const std::string& content, unsigned mode) {
    platform::atomic_write_file(path, content, mode);
}

std::string read_file(const fs::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw Error("파일을 읽을 수 없습니다 — " + path.string());
    }
    std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    if (in.bad()) {
        throw Error("파일을 읽을 수 없습니다 — " + path.string());
    }
    return content;
}

bool clone_supported(const fs::path& probe_dir,
                     const std::function<bool(const fs::path&, const fs::path&)>& clone_fn) {
    return platform::clone_supported(probe_dir, clone_fn);
}

void remove_tree_quiet(const fs::path& p) noexcept {
    try {
        remove_tree(p);
    } catch (...) {
    }
}

void remove_tree(const fs::path& p) {
    remove_tree_impl(p);
}

std::string normalize_rel_path(const std::string& rel) {
#ifdef _WIN32
    // Windows treats both '/' and '\\' as separators. Normalize to '/' and
    // reject drive-qualified, UNC and root-relative spellings so `root / rel`
    // can never escape the repository.
    std::string normalized = rel;
    for (char& c : normalized) {
        if (c == '\\') {
            c = '/';
        }
    }
    if (normalized.empty() || normalized.front() == '/' || normalized.find(':') != std::string::npos) {
        throw Error("--path는 root 기준 상대 경로여야 합니다: " + rel);
    }
    const std::string& src = normalized;
#else
    const std::string& src = rel;
    if (src.empty() || src.front() == '/') {
        throw Error("--path는 root 기준 상대 경로여야 합니다: " + rel);
    }
#endif
    std::vector<std::string> segments;
    size_t start = 0;
    while (start <= src.size()) {
        size_t slash = src.find('/', start);
        if (slash == std::string::npos) {
            slash = src.size();
        }
        const std::string seg = src.substr(start, slash - start);
        if (seg == "..") {
            throw Error("--path는 root 기준 상대 경로여야 합니다: " + rel);
        }
        if (!seg.empty() && seg != ".") {
            segments.push_back(seg);
        }
        if (slash == src.size()) {
            break;
        }
        start = slash + 1;
    }
    if (segments.empty()) {
        throw Error("--path는 root 기준 상대 경로여야 합니다: " + rel);
    }
    if (segments.front() == ".rewind") {
        throw Error(".rewind 경로는 대상이 될 수 없습니다: " + rel);
    }
    std::string out;
    for (const std::string& seg : segments) {
        if (!out.empty()) {
            out.push_back('/');
        }
        out += seg;
    }
    return out;
}

bool has_symlink_component(const fs::path& root, const std::string& rel) {
    std::vector<std::string> segments;
    size_t start = 0;
    while (start <= rel.size()) {
        size_t slash = rel.find('/', start);
        if (slash == std::string::npos) {
            slash = rel.size();
        }
        const std::string seg = rel.substr(start, slash - start);
        if (!seg.empty() && seg != ".") {
            segments.push_back(seg);
        }
        if (slash == rel.size()) {
            break;
        }
        start = slash + 1;
    }
    if (segments.size() < 2) {
        return false;
    }
    fs::path current = root;
    for (size_t i = 0; i + 1 < segments.size(); ++i) {
        current /= segments[i];
        if (platform::is_link_like(current)) {
            return true;
        }
    }
    return false;
}

void rename_path(const fs::path& from, const fs::path& to) {
    platform::rename_path(from, to);
}

void test_crash_point(const std::string& name) {
    const char* at = std::getenv("REWIND_TEST_CRASH_AT");
    if (at != nullptr && name == at) {
        std::_Exit(137);
    }
}

}  // namespace rewindfs::fsops
