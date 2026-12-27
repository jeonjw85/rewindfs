#pragma once

#include <filesystem>
#include <functional>
#include <string>

// Platform boundary for filesystem primitives that differ between macOS (APFS
// clonefile + xattrs), Windows (ReFS block cloning / copy fallback) and Linux
// (FICLONE reflinks). fsops and store talk to this interface instead of POSIX
// or Win32 APIs directly.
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

void create_directory(const std::filesystem::path& path, unsigned mode);
void create_symlink(const std::filesystem::path& target, const std::filesystem::path& link);
void make_writable(const std::filesystem::path& path);
void atomic_write_file(const std::filesystem::path& path, const std::string& content, unsigned mode);
void rename_path(const std::filesystem::path& from, const std::filesystem::path& to);

}  // namespace rewindfs::platform
