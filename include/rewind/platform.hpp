#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <string>

// Platform boundary for OS primitives that differ between macOS (APFS
// clonefile + xattrs + flock), Windows (ReFS block cloning / copy fallback +
// LockFileEx) and Linux (FICLONE reflinks + flock). fsops, store, diff and
// bench talk to this interface instead of POSIX or Win32 APIs directly.
namespace rewindfs::platform {

// True when the volume hosting `dir` supports native copy-on-write clones.
// `clone_fn` is injectable for tests; it attempts the platform's native
// single-file clone from probe to target and returns true on success.
bool clone_supported(const std::filesystem::path& dir,
                     const std::function<bool(const std::filesystem::path&, const std::filesystem::path&)>& clone_fn = {});

// Message shown when the volume does not support native CoW clones.
const char* clone_requirement_message();

// Clone a single regular file. Uses the native CoW clone when the filesystem
// and file size allow it, otherwise falls back to a byte copy. dst must not
// exist. Throws rewindfs::Error on failure.
void clone_regular_file(const std::filesystem::path& src, const std::filesystem::path& dst);

// Clone a directory tree into dst (must not exist). Uses native directory
// cloning where available and recurses otherwise; preserves metadata as the
// platform allows. Throws rewindfs::Error on failure.
void clone_directory(const std::filesystem::path& src, const std::filesystem::path& dst);

// Metadata helpers used by fsops on the filtered (slow) path.
void copy_xattrs(const std::filesystem::path& src, const std::filesystem::path& dst);
void copy_directory_metadata(const std::filesystem::path& src, const std::filesystem::path& dst);

// True when p is a symbolic link, or (on Windows) a symlink/junction reparse
// point. Never follows the link.
bool is_link_like(const std::filesystem::path& path);

// Clone a link-like entry itself (symlink or junction), preserving its target.
// dst must not exist. Never follows the link.
void clone_link(const std::filesystem::path& src, const std::filesystem::path& dst);

// Flush file data to disk (fsync / FlushFileBuffers). Best-effort.
void sync_file(const std::filesystem::path& path);

void create_directory(const std::filesystem::path& path, unsigned mode);
void create_symlink(const std::filesystem::path& target, const std::filesystem::path& link,
                    bool target_is_dir = false);
void set_mode(const std::filesystem::path& path, unsigned mode);
void make_writable(const std::filesystem::path& path);
void atomic_write_file(const std::filesystem::path& path, const std::string& content, unsigned mode);
void rename_path(const std::filesystem::path& from, const std::filesystem::path& to);

// Advisory inter-process lock on `path` (created if missing). exclusive=true
// takes an exclusive lock, false a shared lock; retries every 50 ms up to
// timeout_ms. Throws Error("다른 rewind 작업이 진행 중입니다 (lock: …)") on timeout.
class FileLock {
public:
    FileLock(const std::filesystem::path& path, bool exclusive, int timeout_ms);
    ~FileLock();
    FileLock(const FileLock&) = delete;
    FileLock& operator=(const FileLock&) = delete;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Free bytes available to the current user on the volume hosting `path`.
unsigned long long free_bytes(const std::filesystem::path& path);

// Creates a fresh uniquely named temporary directory under the system temp
// directory; `prefix` names the directory (e.g. "rewind-bench-").
std::filesystem::path make_temp_dir(const std::string& prefix);

}  // namespace rewindfs::platform
