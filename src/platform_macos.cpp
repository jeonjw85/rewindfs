// macOS (APFS) backend for the platform boundary: clonefile(2), xattrs,
// POSIX permissions/timestamps and atomic file writes.
#include <rewind/platform.hpp>

#include <rewind/types.hpp>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#include <fcntl.h>
#include <sys/clonefile.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/xattr.h>
#include <unistd.h>

namespace rewindfs::platform {

namespace {

namespace fs = std::filesystem;

[[noreturn]] void throw_errno(const fs::path& path, int err) {
    throw Error(std::string(std::strerror(err)) + " — " + path.string());
}

[[noreturn]] void throw_errno(const fs::path& path) {
    throw_errno(path, errno);
}

[[noreturn]] void throw_ec(const fs::path& path, const std::error_code& ec) {
    throw Error(ec.message() + " — " + path.string());
}

bool clone_unsupported_errno(int err) {
    return err == ENOTSUP || err == EOPNOTSUPP || err == ENOSYS || err == EXDEV;
}

// Recursive fallback for volumes without native clonefile support.
// (init refuses such volumes; this keeps the primitive total.)
void recursive_clone_directory(const fs::path& src, const fs::path& dst) {
    rewindfs::platform::create_directory(dst, 0700);
    std::error_code ec;
    fs::directory_iterator it(src, ec);
    if (ec) throw_ec(src, ec);
    const fs::directory_iterator end;
    while (it != end) {
        const fs::path sp = it->path();
        const fs::path dp = dst / it->path().filename();
        std::error_code sec;
        const fs::file_status st = it->symlink_status(sec);
        if (sec) throw_ec(sp, sec);
        if (fs::is_symlink(st)) {
            rewindfs::platform::clone_link(sp, dp);
        } else if (fs::is_directory(st)) {
            recursive_clone_directory(sp, dp);
            rewindfs::platform::copy_xattrs(sp, dp);
            rewindfs::platform::copy_directory_metadata(sp, dp);
        } else if (fs::is_regular_file(st)) {
            rewindfs::platform::clone_regular_file(sp, dp);
        }
        it.increment(ec);
        if (ec) throw_ec(src, ec);
    }
    rewindfs::platform::copy_xattrs(src, dst);
    rewindfs::platform::copy_directory_metadata(src, dst);
}

}  // namespace

bool clone_supported(const fs::path& dir,
                     const std::function<bool(const fs::path&, const fs::path&)>& clone_fn) {
    struct stat st {};
    if (::stat(dir.c_str(), &st) != 0 || !S_ISDIR(st.st_mode)) {
        return false;
    }
    static std::atomic<unsigned long> seq{0};
    const std::string tag =
        std::to_string(static_cast<long>(::getpid())) + "." + std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
    const fs::path probe = dir / ("." + tag + ".probe");
    const fs::path copy = dir / ("." + tag + ".probe.clone");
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
    // 64 KiB keeps the probe meaningful for platforms whose block cloning
    // requires cluster-aligned files (Windows ReFS).
    std::vector<char> payload(64 * 1024, 'r');
    const ssize_t written = ::write(fd, payload.data(), payload.size());
    const int close_rc = ::close(fd);
    if (written != static_cast<ssize_t>(payload.size()) || close_rc != 0) {
        return false;
    }
    try {
        const bool ok = clone_fn ? clone_fn(probe, copy) : (::clonefile(probe.c_str(), copy.c_str(), 0) == 0);
        return ok;
    } catch (...) {
        return false;
    }
}

const char* clone_requirement_message() {
    return "이 파일시스템은 APFS(CoW clone)가 필요합니다";
}

void clone_regular_file(const fs::path& src, const fs::path& dst) {
    if (::clonefile(src.c_str(), dst.c_str(), 0) == 0) {
        return;
    }
    const int err = errno;
    if (clone_unsupported_errno(err)) {
        std::error_code ec;
        fs::copy_file(src, dst, fs::copy_options::none, ec);
        if (ec) throw_ec(dst, ec);
        return;
    }
    throw_errno(src, err);
}

void clone_directory(const fs::path& src, const fs::path& dst) {
    struct stat st {};
    if (::lstat(src.c_str(), &st) != 0) {
        throw_errno(src);
    }
    if (::clonefile(src.c_str(), dst.c_str(), 0) != 0) {
        const int err = errno;
        if (clone_unsupported_errno(err)) {
            recursive_clone_directory(src, dst);
            return;
        }
        throw_errno(src, err);
    }
    // clonefile()은 복제된 디렉터리의 mtime을 현재 시각으로 바꾸므로 원본 값을 복원한다.
    const struct timespec times[2] = {st.st_atimespec, st.st_mtimespec};
    if (::utimensat(AT_FDCWD, dst.c_str(), times, AT_SYMLINK_NOFOLLOW) != 0) {
        throw_errno(dst);
    }
}

void copy_xattrs(const fs::path& src, const fs::path& dst) {
    const ssize_t size = ::listxattr(src.c_str(), nullptr, 0, XATTR_NOFOLLOW);
    if (size <= 0) {
        return;
    }
    std::vector<char> names(static_cast<size_t>(size));
    const ssize_t got = ::listxattr(src.c_str(), names.data(), names.size(), XATTR_NOFOLLOW);
    if (got <= 0) {
        return;
    }
    const size_t total = static_cast<size_t>(got) < names.size() ? static_cast<size_t>(got) : names.size();
    size_t offset = 0;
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
            const ssize_t fetched = ::getxattr(src.c_str(), name, value.data(), value.size(), 0, XATTR_NOFOLLOW);
            if (fetched < 0) {
                continue;
            }
            value.resize(static_cast<size_t>(fetched));
        }
        ::setxattr(dst.c_str(), name, value_size > 0 ? value.data() : "", value.size(), 0, XATTR_NOFOLLOW);
    }
}

void copy_directory_metadata(const fs::path& src, const fs::path& dst) {
    struct stat st {};
    if (::lstat(src.c_str(), &st) != 0) {
        throw_errno(src);
    }
    if (::chmod(dst.c_str(), st.st_mode & 07777) != 0) {
        throw_errno(dst);
    }
    const struct timespec times[2] = {st.st_atimespec, st.st_mtimespec};
    if (::utimensat(AT_FDCWD, dst.c_str(), times, AT_SYMLINK_NOFOLLOW) != 0) {
        throw_errno(dst);
    }
}

bool is_link_like(const fs::path& path) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) {
        return false;
    }
    return S_ISLNK(st.st_mode);
}

void clone_link(const fs::path& src, const fs::path& dst) {
    struct stat st {};
    if (::lstat(src.c_str(), &st) != 0) {
        throw_errno(src);
    }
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
}

void sync_file(const fs::path& path) {
    const int fd = ::open(path.c_str(), O_RDONLY);
    if (fd < 0) {
        return;
    }
    ::fsync(fd);
    ::close(fd);
}

void create_directory(const fs::path& path, unsigned mode) {
    if (::mkdir(path.c_str(), static_cast<mode_t>(mode)) != 0) {
        throw_errno(path);
    }
}

void create_symlink(const fs::path& target, const fs::path& link, bool /*target_is_dir*/) {
    if (::symlink(target.c_str(), link.c_str()) != 0) {
        throw_errno(link);
    }
}

void set_mode(const fs::path& path, unsigned mode) {
    if (::chmod(path.c_str(), static_cast<mode_t>(mode)) != 0) {
        throw_errno(path);
    }
}

unsigned long long free_bytes(const fs::path& path) {
    struct statvfs st {};
    if (::statvfs(path.c_str(), &st) != 0) {
        throw_errno(path);
    }
    return static_cast<unsigned long long>(st.f_bavail) * static_cast<unsigned long long>(st.f_frsize);
}

fs::path make_temp_dir(const std::string& prefix) {
    const char* base = std::getenv("TMPDIR");
    if (base == nullptr || *base == '\0') {
        base = "/tmp";
    }
    std::string tmpl = (fs::path(base) / (prefix + "XXXXXX")).string();
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    if (::mkdtemp(buf.data()) == nullptr) {
        throw_errno(fs::path(base), errno);
    }
    return fs::path(buf.data());
}

struct FileLock::Impl {
    int fd = -1;
    ~Impl() {
        if (fd >= 0) {
            ::close(fd);
        }
    }
};

FileLock::FileLock(const fs::path& path, bool exclusive, int timeout_ms) {
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT, 0600);
    if (fd < 0) {
        throw_errno(path, errno);
    }
    const int op = (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB;
    const auto timeout = std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 0);
    const auto deadline = std::chrono::steady_clock::now() + timeout;
    while (true) {
        if (::flock(fd, op) == 0) {
            impl_ = std::make_unique<Impl>();
            impl_->fd = fd;
            return;
        }
        const int err = errno;
        if (err == EINTR) {
            continue;
        }
        if (err != EWOULDBLOCK && err != EAGAIN) {
            ::close(fd);
            throw_errno(path, err);
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            ::close(fd);
            throw Error("다른 rewind 작업이 진행 중입니다 (lock: " + path.string() + ")");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

FileLock::~FileLock() = default;

void make_writable(const fs::path& path) {
    struct stat st {};
    if (::lstat(path.c_str(), &st) != 0) {
        if (errno == ENOENT) return;
        throw_errno(path);
    }
    if (!S_ISDIR(st.st_mode)) {
        return;
    }
    if (::chmod(path.c_str(), st.st_mode | S_IRWXU) != 0 && errno != ENOENT) {
        throw_errno(path);
    }
}

void atomic_write_file(const fs::path& path, const std::string& content, unsigned mode) {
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
    if (::fchmod(fd, static_cast<mode_t>(mode)) != 0) {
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

void rename_path(const fs::path& from, const fs::path& to) {
    if (::rename(from.c_str(), to.c_str()) != 0) {
        throw Error(std::string(std::strerror(errno)) + " — " + from.string() + " -> " + to.string());
    }
}

}  // namespace rewindfs::platform
