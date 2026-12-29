// Linux backend for the platform boundary: FICLONE reflinks, xattrs, POSIX
// permissions/timestamps and atomic file writes. FICLONE is a per-file ioctl
// (no directory clone), so directory trees are cloned recursively and metadata
// is copied explicitly after the data clone.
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
#include <linux/fs.h>
#include <sys/file.h>
#include <sys/ioctl.h>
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
    return err == EOPNOTSUPP || err == ENOSYS || err == EXDEV || err == EINVAL;
}

// Native per-file reflink. Returns 0 on success, or an errno value; sets
// *unsupported when the filesystem/file cannot be cloned and the caller
// should fall back to a byte copy.
int clone_regular_native(const fs::path& src, const fs::path& dst, bool* unsupported) {
    *unsupported = false;
    const int s = ::open(src.c_str(), O_RDONLY | O_CLOEXEC);
    if (s < 0) {
        return errno;
    }
    const int d = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (d < 0) {
        const int err = errno;
        ::close(s);
        return err;
    }
    int rc = 0;
    do {
        rc = ::ioctl(d, FICLONE, s);
    } while (rc != 0 && errno == EINTR);
    const int err = rc == 0 ? 0 : errno;
    ::close(d);
    ::close(s);
    if (rc != 0) {
        ::unlink(dst.c_str());
        if (clone_unsupported_errno(err)) {
            *unsupported = true;
        }
    }
    return err;
}

void copy_file_bytes(const fs::path& src, const fs::path& dst) {
    const int s = ::open(src.c_str(), O_RDONLY | O_CLOEXEC);
    if (s < 0) {
        throw_errno(src);
    }
    const int d = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (d < 0) {
        const int err = errno;
        ::close(s);
        throw_errno(dst, err);
    }
    int err = 0;
    std::vector<char> buf(64 * 1024);
    for (;;) {
        const ssize_t n = ::read(s, buf.data(), buf.size());
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            err = errno;
            break;
        }
        if (n == 0) {
            break;
        }
        ssize_t off = 0;
        while (off < n) {
            const ssize_t w = ::write(d, buf.data() + off, static_cast<size_t>(n - off));
            if (w < 0) {
                if (errno == EINTR) {
                    continue;
                }
                err = errno;
                break;
            }
            if (w == 0) {
                err = EIO;
                break;
            }
            off += w;
        }
        if (err != 0) {
            break;
        }
    }
    // close() releases the descriptor on Linux even when it reports an error,
    // so never close d a second time on the cleanup path.
    bool d_open = true;
    if (err == 0) {
        if (::close(d) != 0) {
            err = errno;
        }
        d_open = false;
    }
    if (err != 0) {
        if (d_open) {
            ::close(d);
        }
        ::unlink(dst.c_str());
    }
    ::close(s);
    if (err != 0) {
        throw_errno(dst, err);
    }
}

void apply_metadata(const fs::path& src, const fs::path& dst, const struct stat& st) {
    // Copy xattrs while dst is still writable (it was created 0600/0700).
    copy_xattrs(src, dst);
    if (::chmod(dst.c_str(), st.st_mode & 07777) != 0) {
        throw_errno(dst);
    }
    const struct timespec times[2] = {st.st_atim, st.st_mtim};
    if (::utimensat(AT_FDCWD, dst.c_str(), times, AT_SYMLINK_NOFOLLOW) != 0) {
        throw_errno(dst);
    }
}

void recursive_clone_directory(const fs::path& src, const fs::path& dst) {
    struct stat st {};
    if (::lstat(src.c_str(), &st) != 0) {
        throw_errno(src);
    }
    create_directory(dst, 0700);
    std::error_code ec;
    fs::directory_iterator it(src, ec);
    if (ec) {
        throw_ec(src, ec);
    }
    const fs::directory_iterator end;
    while (it != end) {
        const fs::path sp = it->path();
        const fs::path dp = dst / it->path().filename();
        struct stat child_st {};
        if (::lstat(sp.c_str(), &child_st) != 0) {
            throw_errno(sp);
        }
        if (S_ISLNK(child_st.st_mode)) {
            clone_link(sp, dp);
        } else if (S_ISDIR(child_st.st_mode)) {
            recursive_clone_directory(sp, dp);
        } else if (S_ISREG(child_st.st_mode)) {
            clone_regular_file(sp, dp);
        } else if (S_ISFIFO(child_st.st_mode)) {
            if (::mkfifo(dp.c_str(), 0600) != 0) {
                throw_errno(dp);
            }
            apply_metadata(sp, dp, child_st);
        }
        // Sockets and device nodes have no meaningful snapshot copy and are
        // skipped (the slow path counts them as skipped special files).
        it.increment(ec);
        if (ec) {
            throw_ec(src, ec);
        }
    }
    apply_metadata(src, dst, st);
}

int try_ficlone(const fs::path& src, const fs::path& dst) {
    bool unsupported = false;
    return clone_regular_native(src, dst, &unsupported);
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
    const int fd = ::open(probe.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0) {
        return false;
    }
    std::vector<char> payload(64 * 1024, 'r');
    size_t written_total = 0;
    while (written_total < payload.size()) {
        const ssize_t n = ::write(fd, payload.data() + written_total, payload.size() - written_total);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        if (n == 0) {
            break;
        }
        written_total += static_cast<size_t>(n);
    }
    const int close_rc = ::close(fd);
    if (written_total != payload.size() || close_rc != 0) {
        return false;
    }
    try {
        if (clone_fn) {
            return clone_fn(probe, copy);
        }
        return try_ficlone(probe, copy) == 0;
    } catch (...) {
        return false;
    }
}

const char* clone_requirement_message() {
    return "이 파일시스템은 reflink(btrfs/XFS)가 필요합니다";
}

void clone_regular_file(const fs::path& src, const fs::path& dst) {
    struct stat st {};
    if (::lstat(src.c_str(), &st) != 0) {
        throw_errno(src);
    }
    bool cloned = false;
    bool unsupported = false;
    const int err = clone_regular_native(src, dst, &unsupported);
    if (err == 0) {
        cloned = true;
    } else if (!unsupported) {
        throw_errno(dst, err);
    }
    if (!cloned) {
        copy_file_bytes(src, dst);
    }
    apply_metadata(src, dst, st);
}

void clone_directory(const fs::path& src, const fs::path& dst) {
    recursive_clone_directory(src, dst);
}

void copy_xattrs(const fs::path& src, const fs::path& dst) {
    std::vector<char> names;
    bool listed = false;
    for (int attempt = 0; attempt < 4; ++attempt) {
        const ssize_t size = ::llistxattr(src.c_str(), nullptr, 0);
        if (size <= 0) {
            return;
        }
        names.resize(static_cast<size_t>(size));
        const ssize_t got = ::llistxattr(src.c_str(), names.data(), names.size());
        if (got < 0) {
            if (errno == ERANGE) {
                continue;  // xattrs changed between the size query and the read
            }
            return;
        }
        names.resize(static_cast<size_t>(got));
        listed = true;
        break;
    }
    if (!listed || names.empty()) {
        return;
    }
    size_t offset = 0;
    while (offset < names.size()) {
        const char* name = names.data() + offset;
        const size_t name_len = ::strnlen(name, names.size() - offset);
        if (name_len == 0 || name_len == names.size() - offset) {
            break;
        }
        offset += name_len + 1;
        ssize_t value_size = -1;
        for (int attempt = 0; attempt < 4; ++attempt) {
            value_size = ::lgetxattr(src.c_str(), name, nullptr, 0);
            if (value_size < 0 && errno == ERANGE) {
                continue;
            }
            break;
        }
        if (value_size < 0) {
            continue;
        }
        std::vector<char> value(static_cast<size_t>(value_size > 0 ? value_size : 1));
        if (value_size > 0) {
            ssize_t fetched = -1;
            for (int attempt = 0; attempt < 4; ++attempt) {
                fetched = ::lgetxattr(src.c_str(), name, value.data(), value.size());
                if (fetched < 0 && errno == ERANGE) {
                    continue;
                }
                break;
            }
            if (fetched < 0) {
                continue;
            }
            value.resize(static_cast<size_t>(fetched));
        }
        const size_t len = value_size > 0 ? value.size() : 0;
        if (::lsetxattr(dst.c_str(), name, len > 0 ? value.data() : "", len, 0) != 0) {
            const int err = errno;
            // Privileged namespaces (security.*, trusted.*, system ACLs) may
            // be read-only or require privileges in the destination; user.* is
            // ordinary payload metadata and must not be dropped silently.
            if (::strncmp(name, "user.", 5) == 0) {
                throw_errno(dst, err);
            }
        }
    }
}

void copy_directory_metadata(const fs::path& src, const fs::path& dst) {
    struct stat st {};
    if (::lstat(src.c_str(), &st) != 0) {
        throw_errno(src);
    }
    apply_metadata(src, dst, st);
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
    const struct timespec times[2] = {st.st_atim, st.st_mtim};
    if (::utimensat(AT_FDCWD, dst.c_str(), times, AT_SYMLINK_NOFOLLOW) != 0) {
        throw_errno(dst);
    }
}

void sync_file(const fs::path& path) {
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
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
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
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
