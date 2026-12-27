#include <rewind/fsops.hpp>

#include <atomic>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
#include <system_error>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <sys/clonefile.h>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>

namespace rewindfs::fsops {

namespace {

namespace fs = std::filesystem;

[[noreturn]] void throw_errno(const std::filesystem::path& path, int err) {
    throw Error(std::string(std::strerror(err)) + " — " + path.string());
}

[[noreturn]] void throw_errno(const std::filesystem::path& path) {
    throw_errno(path, errno);
}

void clone_one(const fs::path& src, const fs::path& dst, const struct stat& st) {
    if (S_ISLNK(st.st_mode)) {
        std::vector<char> buf(static_cast<size_t>(st.st_size > 0 ? st.st_size : 255) + 1);
        std::string target;
        while (true) {
            const ssize_t n = ::readlink(src.c_str(), buf.data(), buf.size());
            if (n < 0) {
                throw_errno(src);
            }
            if (static_cast<size_t>(n) < buf.size()) {
                target.assign(buf.data(), static_cast<size_t>(n));
                break;
            }
            buf.resize(buf.size() * 2);
        }
        if (::symlink(target.c_str(), dst.c_str()) != 0) {
            throw_errno(dst);
        }
        return;
    }
    if (::clonefile(src.c_str(), dst.c_str(), 0) != 0) {
        throw_errno(src);
    }
    if (S_ISDIR(st.st_mode)) {
        // clonefile()은 복제된 디렉터리의 mtime을 현재 시각으로 바꾸므로 원본 값을 복원한다.
        const struct timespec times[2] = {st.st_atimespec, st.st_mtimespec};
        if (::utimensat(AT_FDCWD, dst.c_str(), times, AT_SYMLINK_NOFOLLOW) != 0) {
            throw_errno(dst);
        }
    }
}

void copy_xattrs_best_effort(const fs::path& src, const fs::path& dst);

void clone_dir_contents(const fs::path& src_dir, const fs::path& dst_dir, const std::string& rel_prefix,
                        const IgnoreRules& rules, CloneStats* stats) {
    std::error_code ec;
    fs::directory_iterator it(src_dir, ec);
    if (ec) {
        throw Error(ec.message() + " — " + src_dir.string());
    }
    const fs::directory_iterator end;
    for (; it != end; it.increment(ec)) {
        if (ec) {
            throw Error(ec.message() + " — " + src_dir.string());
        }
        const fs::directory_entry& entry = *it;
        const std::string name = entry.path().filename().string();
        const std::string child_rel = rel_prefix.empty() ? name : rel_prefix + "/" + name;

        std::error_code status_ec;
        const fs::file_status status = entry.symlink_status(status_ec);
        if (status_ec) {
            throw Error(status_ec.message() + " — " + entry.path().string());
        }
        const bool is_dir = fs::is_directory(status);
        const bool is_regular = fs::is_regular_file(status);
        const bool is_symlink = fs::is_symlink(status);
        if (rules.is_excluded(child_rel, is_dir)) {
            continue;
        }
        if (!is_dir && !is_regular && !is_symlink) {
            if (stats != nullptr) {
                stats->skipped_special += 1;
            }
            continue;
        }

        const fs::path src_child = entry.path();
        const fs::path dst_child = dst_dir / entry.path().filename();
        if (is_dir) {
            if (!rules.may_contain_excluded(child_rel)) {
                clone_entry(src_child, dst_child);
            } else {
                struct stat child_st {};
                if (::lstat(src_child.c_str(), &child_st) != 0) {
                    throw_errno(src_child);
                }
                if (::mkdir(dst_child.c_str(), 0700) != 0) {
                    throw_errno(dst_child);
                }
                clone_dir_contents(src_child, dst_child, child_rel, rules, stats);
                copy_xattrs_best_effort(src_child, dst_child);
                if (::chmod(dst_child.c_str(), child_st.st_mode & 07777) != 0) {
                    throw_errno(dst_child);
                }
                const struct timespec times[2] = {child_st.st_atimespec, child_st.st_mtimespec};
                if (::utimensat(AT_FDCWD, dst_child.c_str(), times, AT_SYMLINK_NOFOLLOW) != 0) {
                    throw_errno(dst_child);
                }
            }
        } else {
            clone_entry(src_child, dst_child);
        }
    }
}

void copy_xattrs_best_effort(const fs::path& src, const fs::path& dst) {
    const ssize_t size = ::listxattr(src.c_str(), nullptr, 0, XATTR_NOFOLLOW);
    if (size <= 0) {
        return;
    }
    std::vector<char> names(static_cast<size_t>(size));
    const ssize_t got = ::listxattr(src.c_str(), names.data(), names.size(), XATTR_NOFOLLOW);
    if (got <= 0) {
        return;
    }
    size_t offset = 0;
    const size_t total = static_cast<size_t>(got);
    while (offset < total) {
        const char* name = names.data() + offset;
        const size_t name_len = ::strnlen(name, total - offset);
        if (name_len == 0 || name_len == total - offset) {
            break;
        }
        offset += name_len + 1;
        const ssize_t value_size = ::getxattr(src.c_str(), name, nullptr, 0, 0, XATTR_NOFOLLOW);
        if (value_size < 0) {
            continue;
        }
        std::vector<char> value(static_cast<size_t>(value_size));
        if (value_size > 0) {
            if (::getxattr(src.c_str(), name, value.data(), value.size(), 0, XATTR_NOFOLLOW) < 0) {
                continue;
            }
        }
        ::setxattr(dst.c_str(), name, value_size > 0 ? value.data() : "", static_cast<size_t>(value_size), 0,
                   XATTR_NOFOLLOW);
    }
}

void remove_tree_impl(const fs::path& p) {
    struct stat st {};
    if (::lstat(p.c_str(), &st) != 0) {
        if (errno == ENOENT) {
            return;
        }
        throw_errno(p);
    }
    if (!S_ISDIR(st.st_mode)) {
        if (::unlink(p.c_str()) != 0 && errno != ENOENT) {
            throw_errno(p);
        }
        return;
    }
    if (::chmod(p.c_str(), st.st_mode | S_IRWXU) != 0 && errno != ENOENT) {
        throw_errno(p);
    }
    DIR* dir = ::opendir(p.c_str());
    if (dir == nullptr) {
        throw_errno(p);
    }
    std::vector<std::string> names;
    errno = 0;
    while (struct dirent* ent = ::readdir(dir)) {
        const char* name = ent->d_name;
        if (std::strcmp(name, ".") == 0 || std::strcmp(name, "..") == 0) {
            continue;
        }
        names.emplace_back(name);
        errno = 0;
    }
    if (errno != 0) {
        const int err = errno;
        ::closedir(dir);
        throw_errno(p, err);
    }
    ::closedir(dir);
    for (const std::string& name : names) {
        remove_tree_impl(p / name);
    }
    if (::rmdir(p.c_str()) != 0 && errno != ENOENT) {
        throw_errno(p);
    }
}

}  // namespace

void clone_entry(const fs::path& src, const fs::path& dst) {
    struct stat st {};
    if (::lstat(src.c_str(), &st) != 0) {
        throw_errno(src);
    }
    clone_one(src, dst, st);
}

void clone_root_contents(const fs::path& src_root, const fs::path& dst_root, const IgnoreRules& rules,
                         CloneStats* stats) {
    if (::mkdir(dst_root.c_str(), 0700) != 0) {
        throw_errno(dst_root);
    }
    try {
        struct stat root_st {};
        if (::lstat(src_root.c_str(), &root_st) != 0) {
            throw_errno(src_root);
        }
        if (!S_ISDIR(root_st.st_mode)) {
            throw Error("소스가 디렉터리가 아닙니다 — " + src_root.string());
        }
        clone_dir_contents(src_root, dst_root, "", rules, stats);
    } catch (...) {
        remove_tree_quiet(dst_root);
        throw;
    }
}

void atomic_write_file(const fs::path& path, const std::string& content, mode_t mode) {
    const fs::path dir = path.parent_path().empty() ? fs::path(".") : path.parent_path();
    std::string tmpl = (dir / ".rewind-tmp-XXXXXX").string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    const int fd = ::mkstemp(buf.data());
    if (fd < 0) {
        throw_errno(path);
    }
    const fs::path tmp_path(buf.data());
    size_t written = 0;
    while (written < content.size()) {
        const ssize_t n = ::write(fd, content.data() + written, content.size() - written);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            const int err = errno;
            ::close(fd);
            ::unlink(tmp_path.c_str());
            throw_errno(path, err);
        }
        if (n == 0) {
            ::close(fd);
            ::unlink(tmp_path.c_str());
            throw_errno(path, EIO);
        }
        written += static_cast<size_t>(n);
    }
    if (::fsync(fd) != 0) {
        const int err = errno;
        ::close(fd);
        ::unlink(tmp_path.c_str());
        throw_errno(path, err);
    }
    if (::fchmod(fd, mode) != 0) {
        const int err = errno;
        ::close(fd);
        ::unlink(tmp_path.c_str());
        throw_errno(path, err);
    }
    if (::close(fd) != 0) {
        const int err = errno;
        ::unlink(tmp_path.c_str());
        throw_errno(path, err);
    }
    if (::rename(tmp_path.c_str(), path.c_str()) != 0) {
        const int err = errno;
        ::unlink(tmp_path.c_str());
        throw_errno(path, err);
    }
}

std::string read_file(const fs::path& path) {
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        throw_errno(path);
    }
    std::string content;
    char chunk[65536];
    while (true) {
        const ssize_t n = ::read(fd, chunk, sizeof chunk);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            const int err = errno;
            ::close(fd);
            throw_errno(path, err);
        }
        if (n == 0) {
            break;
        }
        content.append(chunk, static_cast<size_t>(n));
    }
    ::close(fd);
    return content;
}

bool clonefile_supported(const fs::path& probe_dir, const std::function<int(const char*, const char*, int)>& clone_fn) {
    struct stat st {};
    if (::stat(probe_dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        return false;
    }
    static std::atomic<unsigned long> seq{0};
    const std::string tag =
        std::to_string(static_cast<long>(::getpid())) + "." + std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
    const fs::path probe = probe_dir / ("." + tag + ".probe");
    const fs::path copy = probe_dir / ("." + tag + ".probe.clone");
    struct Cleanup {
        fs::path probe;
        fs::path copy;
        ~Cleanup() {
            ::unlink(probe.c_str());
            ::unlink(copy.c_str());
        }
    } cleanup{probe, copy};

    ::unlink(probe.c_str());
    ::unlink(copy.c_str());
    const int fd = ::open(probe.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    if (fd < 0) {
        return false;
    }
    const char payload[] = "rewindfs-probe";
    const ssize_t written = ::write(fd, payload, sizeof payload - 1);
    const int close_rc = ::close(fd);
    if (written != static_cast<ssize_t>(sizeof payload - 1) || close_rc != 0) {
        return false;
    }
    try {
        const int rc = clone_fn ? clone_fn(probe.c_str(), copy.c_str(), 0)
                                : ::clonefile(probe.c_str(), copy.c_str(), 0);
        return rc == 0;
    } catch (...) {
        return false;
    }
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
    if (rel.empty() || rel.front() == '/') {
        throw Error("--path는 root 기준 상대 경로여야 합니다: " + rel);
    }
    std::vector<std::string> segments;
    size_t start = 0;
    while (start <= rel.size()) {
        size_t slash = rel.find('/', start);
        if (slash == std::string::npos) {
            slash = rel.size();
        }
        const std::string seg = rel.substr(start, slash - start);
        if (seg == "..") {
            throw Error("--path는 root 기준 상대 경로여야 합니다: " + rel);
        }
        if (!seg.empty() && seg != ".") {
            segments.push_back(seg);
        }
        if (slash == rel.size()) {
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
        struct stat st {};
        if (::lstat(current.c_str(), &st) != 0) {
            return false;
        }
        if (S_ISLNK(st.st_mode)) {
            return true;
        }
    }
    return false;
}

void rename_path(const fs::path& from, const fs::path& to) {
    if (::rename(from.c_str(), to.c_str()) != 0) {
        throw Error(std::string(std::strerror(errno)) + " — " + from.string() + " -> " + to.string());
    }
}

void test_crash_point(const std::string& name) {
    const char* at = std::getenv("REWIND_TEST_CRASH_AT");
    if (at != nullptr && name == at) {
        ::_exit(137);
    }
}

}  // namespace rewindfs::fsops
