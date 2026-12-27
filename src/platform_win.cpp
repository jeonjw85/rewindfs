// Windows backend for the platform boundary.
// Snapshots use ReFS block cloning (FSCTL_DUPLICATE_EXTENTS_TO_FILE) for
// cluster-aligned files (4 KiB multiples) and fall back to a byte copy for
// everything else. Plain NTFS does not support block cloning, so init's
// clone_supported() probe fails there and points users at ReFS / Dev Drive.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef _WIN32_WINNT
#define _WIN32_WINNT 0x0A00
#endif
#ifndef WINVER
#define WINVER 0x0A00
#endif

#include <rewind/platform.hpp>

#include <rewind/types.hpp>

#include <windows.h>
#include <winioctl.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <vector>

#ifndef SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE
#define SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE 0x2
#endif

namespace rewindfs::platform {

namespace {

namespace fs = std::filesystem;

constexpr DWORD kShareAll = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
constexpr uint64_t kCloneGranularity = 4096;

std::string win_error_message(DWORD err) {
    std::string out = "Windows error " + std::to_string(err);
    wchar_t* buf = nullptr;
    const DWORD n = FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM |
                                       FORMAT_MESSAGE_IGNORE_INSERTS,
                                   nullptr, err, 0, reinterpret_cast<wchar_t*>(&buf), 0, nullptr);
    if (n != 0 && buf != nullptr) {
        const int len = WideCharToMultiByte(CP_UTF8, 0, buf, static_cast<int>(n), nullptr, 0, nullptr, nullptr);
        if (len > 0) {
            std::string msg(static_cast<size_t>(len), '\0');
            WideCharToMultiByte(CP_UTF8, 0, buf, static_cast<int>(n), msg.data(), len, nullptr, nullptr);
            while (!msg.empty() && (msg.back() == '\n' || msg.back() == '\r' || msg.back() == ' ')) {
                msg.pop_back();
            }
            if (!msg.empty()) {
                out = msg + " (" + std::to_string(err) + ")";
            }
        }
    }
    if (buf != nullptr) {
        LocalFree(buf);
    }
    return out;
}

[[noreturn]] void throw_win(const fs::path& path, DWORD err = GetLastError()) {
    throw Error(win_error_message(err) + " — " + path.string());
}

[[noreturn]] void throw_ec(const fs::path& path, const std::error_code& ec) {
    throw Error(ec.message() + " — " + path.string());
}

// Native ReFS block clone of one regular file. Returns 0 on success or the
// Win32 error code; sets *unsupported when the volume/file cannot be cloned
// natively and the caller should fall back to a byte copy.
DWORD clone_regular_native(const fs::path& src, const fs::path& dst, uint64_t size, bool* unsupported) {
    *unsupported = false;
    HANDLE hs = CreateFileW(src.c_str(), GENERIC_READ, kShareAll, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                            nullptr);
    if (hs == INVALID_HANDLE_VALUE) {
        return GetLastError();
    }
    HANDLE hd = CreateFileW(dst.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hd == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        CloseHandle(hs);
        return err;
    }
    LARGE_INTEGER li{};
    li.QuadPart = static_cast<LONGLONG>(size);
    DWORD err = 0;
    bool ok = SetFilePointerEx(hd, li, nullptr, FILE_BEGIN) != FALSE && SetEndOfFile(hd) != FALSE;
    if (ok) {
        DUPLICATE_EXTENTS_DATA data{};
        data.FileHandle = hs;
        data.SourceFileOffset.QuadPart = 0;
        data.TargetFileOffset.QuadPart = 0;
        data.ByteCount.QuadPart = static_cast<LONGLONG>(size);
        DWORD bytes = 0;
        ok = DeviceIoControl(hd, FSCTL_DUPLICATE_EXTENTS_TO_FILE, &data, sizeof(data), nullptr, 0, &bytes,
                             nullptr) != FALSE;
        if (!ok) {
            err = GetLastError();
        }
    } else {
        err = GetLastError();
    }
    CloseHandle(hd);
    CloseHandle(hs);
    if (ok) {
        return 0;
    }
    DeleteFileW(dst.c_str());
    if (err == ERROR_NOT_SUPPORTED || err == ERROR_INVALID_FUNCTION) {
        *unsupported = true;
    }
    return err;
}

void apply_file_metadata(const fs::path& dst, const WIN32_FILE_ATTRIBUTE_DATA& fad) {
    // FILE_FLAG_BACKUP_SEMANTICS lets CreateFileW open directories as well as files.
    HANDLE h = CreateFileW(dst.c_str(), FILE_WRITE_ATTRIBUTES, kShareAll, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_BACKUP_SEMANTICS, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        throw_win(dst);
    }
    const BOOL time_ok = SetFileTime(h, &fad.ftCreationTime, &fad.ftLastAccessTime, &fad.ftLastWriteTime);
    const DWORD time_err = time_ok ? 0 : GetLastError();
    CloseHandle(h);
    if (!time_ok) {
        throw_win(dst, time_err);
    }
    const DWORD mask = ~(static_cast<DWORD>(FILE_ATTRIBUTE_DIRECTORY) | static_cast<DWORD>(FILE_ATTRIBUTE_REPARSE_POINT));
    if (!SetFileAttributesW(dst.c_str(), fad.dwFileAttributes & mask)) {
        throw_win(dst);
    }
}

// MoveFileExW(REPLACE_EXISTING) fails when the destination is a read-only file;
// clear the read-only bit for regular files and restore it if the move fails.
bool move_replace(const fs::path& from, const fs::path& to, DWORD* err_out) {
    const DWORD to_attrs = GetFileAttributesW(to.c_str());
    const bool had_readonly = to_attrs != INVALID_FILE_ATTRIBUTES &&
                              (to_attrs & FILE_ATTRIBUTE_READONLY) != 0 &&
                              (to_attrs & FILE_ATTRIBUTE_DIRECTORY) == 0;
    if (had_readonly) {
        SetFileAttributesW(to.c_str(), to_attrs & ~FILE_ATTRIBUTE_READONLY);
    }
    if (MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        return true;
    }
    const DWORD err = GetLastError();
    if (had_readonly) {
        SetFileAttributesW(to.c_str(), to_attrs);
    }
    if (err_out != nullptr) {
        *err_out = err;
    }
    return false;
}

bool read_reparse_buffer(const fs::path& src, std::vector<BYTE>& buf, DWORD& tag) {
    HANDLE h = CreateFileW(src.c_str(), GENERIC_READ, kShareAll, nullptr, OPEN_EXISTING,
                           FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    buf.resize(16 * 1024);
    DWORD bytes = 0;
    const BOOL ok = DeviceIoControl(h, FSCTL_GET_REPARSE_POINT, nullptr, 0, buf.data(),
                                    static_cast<DWORD>(buf.size()), &bytes, nullptr);
    CloseHandle(h);
    if (!ok || bytes < sizeof(DWORD)) {
        return false;
    }
    buf.resize(bytes);
    tag = *reinterpret_cast<const DWORD*>(buf.data());
    return true;
}

void clone_directory_impl(const fs::path& src, const fs::path& dst) {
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
        std::error_code sec;
        const fs::file_status st = it->symlink_status(sec);
        if (sec) {
            throw_ec(sp, sec);
        }
        if (is_link_like(sp)) {
            clone_link(sp, dp);
        } else if (fs::is_directory(st)) {
            clone_directory_impl(sp, dp);
            copy_xattrs(sp, dp);
            copy_directory_metadata(sp, dp);
        } else if (fs::is_regular_file(st)) {
            clone_regular_file(sp, dp);
        }
        it.increment(ec);
        if (ec) {
            throw_ec(src, ec);
        }
    }
    copy_xattrs(src, dst);
    copy_directory_metadata(src, dst);
}

}  // namespace

bool clone_supported(const fs::path& dir,
                     const std::function<bool(const fs::path&, const fs::path&)>& clone_fn) {
    std::error_code ec;
    if (!fs::is_directory(dir, ec) || ec) {
        return false;
    }
    static std::atomic<unsigned long> seq{0};
    const std::string tag = std::to_string(static_cast<unsigned long>(GetCurrentProcessId())) + "." +
                            std::to_string(seq.fetch_add(1, std::memory_order_relaxed));
    const fs::path probe = dir / ("." + tag + ".probe");
    const fs::path copy = dir / ("." + tag + ".probe.clone");
    struct Cleanup {
        fs::path probe;
        fs::path copy;
        ~Cleanup() {
            DeleteFileW(probe.c_str());
            DeleteFileW(copy.c_str());
        }
    } cleanup{probe, copy};

    DeleteFileW(probe.c_str());
    DeleteFileW(copy.c_str());
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    // 64 KiB, cluster aligned: ReFS block cloning rejects smaller/unaligned files.
    std::vector<char> payload(64 * 1024, 'r');
    DWORD written = 0;
    const BOOL wrote = WriteFile(h, payload.data(), static_cast<DWORD>(payload.size()), &written, nullptr);
    const BOOL flushed = wrote ? FlushFileBuffers(h) : FALSE;
    CloseHandle(h);
    if (!wrote || written != payload.size() || !flushed) {
        return false;
    }
    try {
        if (clone_fn) {
            return clone_fn(probe, copy);
        }
        bool unsupported = false;
        return clone_regular_native(probe, copy, payload.size(), &unsupported) == 0;
    } catch (...) {
        return false;
    }
}

const char* clone_requirement_message() {
    return "이 파일시스템은 ReFS(블록 클론)가 필요합니다";
}

void clone_regular_file(const fs::path& src, const fs::path& dst) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(src.c_str(), GetFileExInfoStandard, &fad)) {
        throw_win(src);
    }
    const uint64_t size = (static_cast<uint64_t>(fad.nFileSizeHigh) << 32) | fad.nFileSizeLow;
    bool cloned = false;
    if (size > 0 && (size % kCloneGranularity) == 0) {
        bool unsupported = false;
        const DWORD err = clone_regular_native(src, dst, size, &unsupported);
        if (err == 0) {
            cloned = true;
        } else if (!unsupported) {
            throw_win(dst, err);
        }
    }
    if (!cloned) {
        if (!CopyFileW(src.c_str(), dst.c_str(), TRUE)) {
            throw_win(dst);
        }
    }
    apply_file_metadata(dst, fad);
}

void clone_directory(const fs::path& src, const fs::path& dst) {
    try {
        clone_directory_impl(src, dst);
    } catch (...) {
        std::error_code ec;
        fs::remove_all(dst, ec);
        throw;
    }
}

void copy_xattrs(const fs::path& /*src*/, const fs::path& /*dst*/) {}

void copy_directory_metadata(const fs::path& src, const fs::path& dst) {
    WIN32_FILE_ATTRIBUTE_DATA fad{};
    if (!GetFileAttributesExW(src.c_str(), GetFileExInfoStandard, &fad)) {
        throw_win(src);
    }
    apply_file_metadata(dst, fad);
}

bool is_link_like(const fs::path& path) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_REPARSE_POINT) == 0) {
        return false;
    }
    std::vector<BYTE> buf;
    DWORD tag = 0;
    if (!read_reparse_buffer(path, buf, tag)) {
        return false;
    }
    return tag == IO_REPARSE_TAG_SYMLINK || tag == IO_REPARSE_TAG_MOUNT_POINT;
}

void clone_link(const fs::path& src, const fs::path& dst) {
    std::vector<BYTE> buf;
    DWORD tag = 0;
    if (!read_reparse_buffer(src, buf, tag)) {
        throw_win(src);
    }
    if (tag == IO_REPARSE_TAG_SYMLINK) {
        // Minimal user-mode layout of a symlink reparse buffer (REPARSE_DATA_BUFFER
        // is not exposed by every Windows SDK): tag(4) + length(2) + reserved(2),
        // then SYMLINK_REPARSE_DATA followed by the UTF-16 path buffer.
        struct ReparseHeader {
            DWORD tag;
            WORD data_length;
            WORD reserved;
        };
        struct SymlinkReparse {
            WORD substitute_offset;
            WORD substitute_length;
            WORD print_offset;
            WORD print_length;
            DWORD flags;
            wchar_t path_buffer[1];
        };
        const auto* sym = reinterpret_cast<const SymlinkReparse*>(buf.data() + sizeof(ReparseHeader));
        const wchar_t* base = sym->path_buffer;
        std::wstring target;
        if (sym->print_length > 0) {
            target.assign(base + sym->print_offset / sizeof(WCHAR), sym->print_length / sizeof(WCHAR));
        } else {
            target.assign(base + sym->substitute_offset / sizeof(WCHAR),
                          sym->substitute_length / sizeof(WCHAR));
            if (target.rfind(L"\\??\\", 0) == 0) {
                target.erase(0, 4);
            }
        }
        const DWORD attrs = GetFileAttributesW(src.c_str());
        const bool is_dir = attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_DIRECTORY) != 0;
        DWORD flags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE | (is_dir ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0);
        if (!CreateSymbolicLinkW(dst.c_str(), target.c_str(), flags)) {
            const DWORD err = GetLastError();
            if (err == ERROR_INVALID_PARAMETER) {
                const DWORD legacy = is_dir ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0;
                if (!CreateSymbolicLinkW(dst.c_str(), target.c_str(), legacy)) {
                    throw_win(dst);
                }
            } else {
                throw_win(dst, err);
            }
        }
        return;
    }
    if (tag == IO_REPARSE_TAG_MOUNT_POINT) {
        if (!CreateDirectoryW(dst.c_str(), nullptr)) {
            throw_win(dst);
        }
        HANDLE hd = CreateFileW(dst.c_str(), GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (hd == INVALID_HANDLE_VALUE) {
            const DWORD err = GetLastError();
            RemoveDirectoryW(dst.c_str());
            throw_win(dst, err);
        }
        DWORD bytes = 0;
        const BOOL ok = DeviceIoControl(hd, FSCTL_SET_REPARSE_POINT, buf.data(), static_cast<DWORD>(buf.size()),
                                        nullptr, 0, &bytes, nullptr);
        const DWORD err = ok ? 0 : GetLastError();
        CloseHandle(hd);
        if (!ok) {
            RemoveDirectoryW(dst.c_str());
            throw_win(dst, err);
        }
        return;
    }
    throw Error("지원하지 않는 reparse point입니다 — " + src.string());
}

void sync_file(const fs::path& path) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, kShareAll, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return;
    }
    FlushFileBuffers(h);
    CloseHandle(h);
}

void create_directory(const fs::path& path, unsigned /*mode*/) {
    if (!CreateDirectoryW(path.c_str(), nullptr)) {
        throw_win(path);
    }
}

void create_symlink(const fs::path& target, const fs::path& link, bool target_is_dir) {
    DWORD flags = SYMBOLIC_LINK_FLAG_ALLOW_UNPRIVILEGED_CREATE;
    if (target_is_dir) {
        flags |= SYMBOLIC_LINK_FLAG_DIRECTORY;
    }
    if (CreateSymbolicLinkW(link.c_str(), target.c_str(), flags)) {
        return;
    }
    const DWORD first = GetLastError();
    if (first == ERROR_INVALID_PARAMETER) {
        const DWORD legacy = target_is_dir ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0;
        if (CreateSymbolicLinkW(link.c_str(), target.c_str(), legacy)) {
            return;
        }
        throw_win(link);
    }
    throw_win(link, first);
}

void set_mode(const fs::path& /*path*/, unsigned /*mode*/) {
    // POSIX permission bits do not map to NTFS ACLs; nothing to do.
}

void make_writable(const fs::path& path) {
    const DWORD attrs = GetFileAttributesW(path.c_str());
    if (attrs == INVALID_FILE_ATTRIBUTES) {
        return;
    }
    if ((attrs & FILE_ATTRIBUTE_READONLY) != 0) {
        SetFileAttributesW(path.c_str(), attrs & ~FILE_ATTRIBUTE_READONLY);
    }
}

void atomic_write_file(const fs::path& path, const std::string& content, unsigned /*mode*/) {
    const fs::path dir = path.parent_path().empty() ? fs::path(".") : path.parent_path();
    static std::atomic<unsigned long> seq{0};
    const fs::path tmp = dir / (".rewind-tmp-" + std::to_string(static_cast<unsigned long>(GetCurrentProcessId())) +
                                "-" + std::to_string(seq.fetch_add(1, std::memory_order_relaxed)) + "-" +
                                std::to_string(static_cast<unsigned long long>(GetTickCount64())));
    HANDLE h = CreateFileW(tmp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        throw_win(path);
    }
    size_t written_total = 0;
    bool ok = true;
    DWORD err = 0;
    while (written_total < content.size()) {
        const size_t remaining = content.size() - written_total;
        const DWORD chunk = remaining > 0x10000000u ? 0x10000000u : static_cast<DWORD>(remaining);
        DWORD written = 0;
        if (!WriteFile(h, content.data() + written_total, chunk, &written, nullptr) || written == 0) {
            err = GetLastError();
            ok = false;
            break;
        }
        written_total += written;
    }
    if (ok && !FlushFileBuffers(h)) {
        err = GetLastError();
        ok = false;
    } else if (!ok && err == 0) {
        err = ERROR_WRITE_FAULT;
    }
    if (!CloseHandle(h) && ok) {
        err = GetLastError();
        ok = false;
    }
    if (!ok) {
        DeleteFileW(tmp.c_str());
        throw_win(path, err);
    }
    DWORD move_err = 0;
    if (!move_replace(tmp, path, &move_err)) {
        DeleteFileW(tmp.c_str());
        throw_win(path, move_err);
    }
}

void rename_path(const fs::path& from, const fs::path& to) {
    DWORD err = 0;
    if (move_replace(from, to, &err)) {
        return;
    }
    throw Error(win_error_message(err) + " — " + from.string() + " -> " + to.string());
}

struct FileLock::Impl {
    HANDLE h = INVALID_HANDLE_VALUE;
    ~Impl() {
        if (h != INVALID_HANDLE_VALUE) {
            OVERLAPPED ov{};
            UnlockFileEx(h, 0, MAXDWORD, MAXDWORD, &ov);
            CloseHandle(h);
        }
    }
};

FileLock::FileLock(const fs::path& path, bool exclusive, int timeout_ms) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, kShareAll, nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        throw_win(path);
    }
    const DWORD flags = LOCKFILE_FAIL_IMMEDIATELY | (exclusive ? LOCKFILE_EXCLUSIVE_LOCK : 0);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms > 0 ? timeout_ms : 0);
    while (true) {
        OVERLAPPED ov{};
        if (LockFileEx(h, flags, 0, MAXDWORD, MAXDWORD, &ov)) {
            impl_ = std::make_unique<Impl>();
            impl_->h = h;
            return;
        }
        const DWORD err = GetLastError();
        if (err != ERROR_LOCK_VIOLATION && err != ERROR_IO_PENDING) {
            CloseHandle(h);
            throw_win(path, err);
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            CloseHandle(h);
            throw Error("다른 rewind 작업이 진행 중입니다 (lock: " + path.string() + ")");
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
}

FileLock::~FileLock() = default;

unsigned long long free_bytes(const fs::path& path) {
    ULARGE_INTEGER avail{}, total{}, total_free{};
    if (!GetDiskFreeSpaceExW(path.c_str(), &avail, &total, &total_free)) {
        throw_win(path);
    }
    return static_cast<unsigned long long>(avail.QuadPart);
}

fs::path make_temp_dir(const std::string& prefix) {
    wchar_t base[MAX_PATH + 1] = {};
    const DWORD n = GetTempPathW(MAX_PATH, base);
    if (n == 0 || n > MAX_PATH) {
        throw Error("GetTempPath failed: " + win_error_message(GetLastError()));
    }
    static std::atomic<unsigned long> seq{0};
    for (int attempt = 0; attempt < 100; ++attempt) {
        const std::string name = prefix + std::to_string(static_cast<unsigned long>(GetCurrentProcessId())) + "-" +
                                 std::to_string(seq.fetch_add(1, std::memory_order_relaxed)) + "-" +
                                 std::to_string(static_cast<unsigned long long>(GetTickCount64()));
        const fs::path dir = fs::path(base) / name;
        std::error_code ec;
        if (fs::create_directory(dir, ec)) {
            return dir;
        }
        if (ec && ec != std::errc::file_exists) {
            throw_ec(dir, ec);
        }
    }
    throw Error("임시 디렉터리를 만들 수 없습니다 — " + std::string(prefix));
}

}  // namespace rewindfs::platform
