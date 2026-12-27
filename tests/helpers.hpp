#pragma once

// Test helpers in this header live in the global namespace so tests can use
// them unqualified (e.g. `TempDir t;` or `run_cli(...)`) with or without a
// `using namespace rewindfs;`.

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <optional>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <rewind/platform.hpp>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <cerrno>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

// Creates a unique temporary directory under the system temp directory
// ($TMPDIR on Unix) and removes it recursively on destruction. On Windows this
// honors TEMP/TMP, so CI can point it at a ReFS volume.
struct TempDir {
    std::filesystem::path path;

    TempDir() : path(rewindfs::platform::make_temp_dir("rewind-test-")) {}

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

struct CliResult {
    int exit_code = -1;
    std::string out, err;
};

struct BackgroundProc {
    long pid = 0;  // process id (POSIX pid_t value on Unix, DWORD on Windows)
    std::string out, err;
    int exit_code = -1;
    bool exited = false;
#ifdef _WIN32
    HANDLE process = nullptr;
    HANDLE out_read = nullptr;
    HANDLE err_read = nullptr;
#else
    int out_fd = -1, err_fd = -1;
#endif
};

inline void sleep_ms(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

inline bool wait_exit(BackgroundProc& proc, int timeout_ms);

#ifdef _WIN32

namespace rewind_test_detail {

constexpr DWORD kStatusControlC = 0xC000013Au;

inline std::wstring widen(const std::string& s) {
    if (s.empty()) return std::wstring();
    const int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) return std::wstring();
    std::wstring w(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), len);
    return w;
}

inline std::wstring quote_arg(const std::wstring& arg) {
    if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
        return arg;
    }
    std::wstring out = L"\"";
    for (auto it = arg.begin();; ++it) {
        size_t backslashes = 0;
        while (it != arg.end() && *it == L'\\') {
            ++it;
            ++backslashes;
        }
        if (it == arg.end()) {
            out.append(backslashes * 2, L'\\');
            break;
        }
        if (*it == L'"') {
            out.append(backslashes * 2 + 1, L'\\');
            out.push_back(L'"');
        } else {
            out.append(backslashes, L'\\');
            out.push_back(*it);
        }
    }
    out.push_back(L'"');
    return out;
}

inline std::wstring rewind_binary_path() {
    wchar_t buf[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    std::filesystem::path exe_dir = std::filesystem::path(std::wstring(buf, n)).parent_path();
    return (exe_dir / L"rewind.exe").wstring();
}

class EnvRestore {
public:
    explicit EnvRestore(const std::vector<std::pair<std::string, std::string>>& env) {
        for (const auto& [key, value] : env) {
            const std::wstring wkey = widen(key);
            const DWORD need = GetEnvironmentVariableW(wkey.c_str(), nullptr, 0);
            std::optional<std::wstring> old;
            if (need > 0) {
                std::wstring buf(need, L'\0');
                const DWORD got = GetEnvironmentVariableW(wkey.c_str(), buf.data(), need);
                buf.resize(got);
                old = buf;
            }
            saved_.push_back({wkey, old});
            SetEnvironmentVariableW(wkey.c_str(), widen(value).c_str());
        }
    }
    ~EnvRestore() {
        for (const auto& [key, old] : saved_) {
            SetEnvironmentVariableW(key.c_str(), old.has_value() ? old->c_str() : nullptr);
        }
    }
    EnvRestore(const EnvRestore&) = delete;
    EnvRestore& operator=(const EnvRestore&) = delete;

private:
    std::vector<std::pair<std::wstring, std::optional<std::wstring>>> saved_;
};

inline void close_handle(HANDLE& h) {
    if (h != nullptr && h != INVALID_HANDLE_VALUE) {
        CloseHandle(h);
    }
    h = nullptr;
}

}  // namespace rewind_test_detail

// Starts rewind.exe with pipes wired to stdout/stderr. When new_group is true
// the child gets its own process group so the test can deliver CTRL_BREAK_EVENT.
inline BackgroundProc spawn_cli_impl(const std::vector<std::string>& args, const std::filesystem::path& cwd,
                                     const std::vector<std::pair<std::string, std::string>>& env, bool new_group) {
    using namespace rewind_test_detail;
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE};
    HANDLE out_r = nullptr, out_w = nullptr, err_r = nullptr, err_w = nullptr;
    if (!CreatePipe(&out_r, &out_w, &sa, 0)) {
        throw std::runtime_error("spawn_cli: CreatePipe failed");
    }
    if (!CreatePipe(&err_r, &err_w, &sa, 0)) {
        CloseHandle(out_r);
        CloseHandle(out_w);
        throw std::runtime_error("spawn_cli: CreatePipe failed");
    }
    SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(err_r, HANDLE_FLAG_INHERIT, 0);
    SetHandleInformation(out_w, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    SetHandleInformation(err_w, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);

    std::wstring cmd = quote_arg(rewind_binary_path());
    for (const std::string& a : args) {
        cmd.push_back(L' ');
        cmd += quote_arg(widen(a));
    }
    std::vector<wchar_t> cmdbuf(cmd.begin(), cmd.end());
    cmdbuf.push_back(L'\0');

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    si.hStdOutput = out_w;
    si.hStdError = err_w;
    const HANDLE std_in = GetStdHandle(STD_INPUT_HANDLE);
    if (std_in != nullptr && std_in != INVALID_HANDLE_VALUE) {
        SetHandleInformation(std_in, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
    }
    PROCESS_INFORMATION pi{};
    DWORD flags = new_group ? CREATE_NEW_PROCESS_GROUP : 0;
    BOOL ok = FALSE;
    DWORD proc_err = 0;
    {
        EnvRestore restore(env);
        const std::wstring wcwd = cwd.wstring();
        ok = CreateProcessW(nullptr, cmdbuf.data(), nullptr, nullptr, TRUE, flags, nullptr,
                            wcwd.empty() ? nullptr : wcwd.c_str(), &si, &pi);
        if (!ok) {
            proc_err = GetLastError();
        }
    }
    CloseHandle(out_w);
    CloseHandle(err_w);
    if (!ok) {
        CloseHandle(out_r);
        CloseHandle(err_r);
        throw std::runtime_error("spawn_cli: CreateProcessW failed: " + std::to_string(proc_err));
    }
    CloseHandle(pi.hThread);
    BackgroundProc proc;
    proc.pid = static_cast<long>(pi.dwProcessId);
    proc.process = pi.hProcess;
    proc.out_read = out_r;
    proc.err_read = err_r;
    return proc;
}

inline BackgroundProc spawn_cli(const std::vector<std::string>& args, const std::filesystem::path& cwd) {
    return spawn_cli_impl(args, cwd, {}, true);
}

namespace rewind_test_detail {

inline void drain_handle(HANDLE& h, std::string& sink, bool process_gone) {
    if (h == nullptr) {
        return;
    }
    for (;;) {
        DWORD avail = 0;
        if (!PeekNamedPipe(h, nullptr, 0, nullptr, &avail, nullptr)) {
            close_handle(h);
            return;
        }
        if (avail == 0) {
            if (process_gone) {
                close_handle(h);
            }
            return;
        }
        char buf[4096];
        DWORD got = 0;
        if (!ReadFile(h, buf, avail < sizeof(buf) ? avail : static_cast<DWORD>(sizeof(buf)), &got, nullptr) || got == 0) {
            close_handle(h);
            return;
        }
        sink.append(buf, got);
    }
}

}  // namespace rewind_test_detail

inline void pump(BackgroundProc& proc) {
    rewind_test_detail::drain_handle(proc.out_read, proc.out, proc.exited);
    rewind_test_detail::drain_handle(proc.err_read, proc.err, proc.exited);
    if (proc.process != nullptr && !proc.exited) {
        if (WaitForSingleObject(proc.process, 0) == WAIT_OBJECT_0) {
            DWORD code = 0;
            GetExitCodeProcess(proc.process, &code);
            proc.exited = true;
            if (code == rewind_test_detail::kStatusControlC) {
                proc.exit_code = 130;
            } else {
                proc.exit_code = static_cast<int>(code);
            }
            CloseHandle(proc.process);
            proc.process = nullptr;
            rewind_test_detail::drain_handle(proc.out_read, proc.out, true);
            rewind_test_detail::drain_handle(proc.err_read, proc.err, true);
        }
    }
}

inline CliResult run_cli(const std::vector<std::string>& args,
                         const std::optional<std::filesystem::path>& cwd = std::nullopt,
                         const std::vector<std::pair<std::string, std::string>>& env = {}) {
    BackgroundProc proc = spawn_cli_impl(args, cwd.has_value() ? *cwd : std::filesystem::current_path(), env, false);
    const bool done = wait_exit(proc, 10 * 60 * 1000);
    CliResult result;
    result.exit_code = done ? proc.exit_code : -1;
    result.out = proc.out;
    result.err = proc.err;
    return result;
}

inline void stop_cli(BackgroundProc& proc) {
    if (proc.process != nullptr && !proc.exited) {
        GenerateConsoleCtrlEvent(CTRL_BREAK_EVENT, static_cast<DWORD>(proc.pid));
    }
}

#else  // POSIX

namespace rewind_test_detail {

inline int exit_code_from_status(int status) {
    if (WIFEXITED(status)) {
        return WEXITSTATUS(status);
    }
    if (WIFSIGNALED(status)) {
        return 128 + WTERMSIG(status);
    }
    return -1;
}

inline std::vector<char*> make_argv(const std::vector<std::string>& args) {
    std::vector<char*> argv;
    argv.reserve(args.size() + 2);
    argv.push_back(const_cast<char*>(REWIND_BIN_PATH));
    for (const std::string& arg : args) {
        argv.push_back(const_cast<char*>(arg.c_str()));
    }
    argv.push_back(nullptr);
    return argv;
}

inline void close_pipe(int fds[2]) {
    if (fds[0] >= 0) {
        ::close(fds[0]);
        fds[0] = -1;
    }
    if (fds[1] >= 0) {
        ::close(fds[1]);
        fds[1] = -1;
    }
}

// Child side after fork: wire stdout/stderr to the pipes, close the originals,
// move into cwd, then exec. Never returns.
[[noreturn]] inline void exec_child(int out_pipe[2], int err_pipe[2], const std::filesystem::path& cwd,
                                    const std::vector<std::pair<std::string, std::string>>& env,
                                    char* const* argv) {
    if (::dup2(out_pipe[1], STDOUT_FILENO) < 0 || ::dup2(err_pipe[1], STDERR_FILENO) < 0) {
        _exit(127);
    }
    ::close(out_pipe[0]);
    ::close(out_pipe[1]);
    ::close(err_pipe[0]);
    ::close(err_pipe[1]);
    if (::chdir(cwd.c_str()) != 0) {
        _exit(127);
    }
    for (const auto& [key, value] : env) {
        ::setenv(key.c_str(), value.c_str(), 1);
    }
    ::execv(REWIND_BIN_PATH, argv);
    _exit(127);
}

}  // namespace rewind_test_detail

// Runs the rewind binary to completion, capturing stdout/stderr without
// deadlocking even when either stream is large.
inline CliResult run_cli(const std::vector<std::string>& args,
                         const std::optional<std::filesystem::path>& cwd = std::nullopt,
                         const std::vector<std::pair<std::string, std::string>>& env = {}) {
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (::pipe(out_pipe) != 0) {
        throw std::runtime_error("run_cli: pipe failed");
    }
    if (::pipe(err_pipe) != 0) {
        rewind_test_detail::close_pipe(out_pipe);
        throw std::runtime_error("run_cli: pipe failed");
    }

    std::vector<char*> argv = rewind_test_detail::make_argv(args);
    const std::filesystem::path child_cwd = cwd.has_value() ? *cwd : std::filesystem::current_path();

    ::fflush(nullptr);
    const pid_t pid = ::fork();
    if (pid < 0) {
        rewind_test_detail::close_pipe(out_pipe);
        rewind_test_detail::close_pipe(err_pipe);
        throw std::runtime_error("run_cli: fork failed");
    }
    if (pid == 0) {
        rewind_test_detail::exec_child(out_pipe, err_pipe, child_cwd, env, argv.data());
    }

    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    int out_fd = out_pipe[0];
    int err_fd = err_pipe[0];

    CliResult result;
    char buf[4096];
    while (out_fd >= 0 || err_fd >= 0) {
        struct pollfd pfds[2];
        int nfds = 0;
        const int out_idx = out_fd >= 0 ? nfds : -1;
        if (out_fd >= 0) {
            pfds[nfds++] = {out_fd, POLLIN, 0};
        }
        if (err_fd >= 0) {
            pfds[nfds++] = {err_fd, POLLIN, 0};
        }
        const int ready = ::poll(pfds, static_cast<nfds_t>(nfds), -1);
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            break;
        }
        for (int k = 0; k < nfds; ++k) {
            if (pfds[k].revents == 0) {
                continue;
            }
            const bool is_out = (k == out_idx);
            int& fd = is_out ? out_fd : err_fd;
            std::string& sink = is_out ? result.out : result.err;
            const ssize_t n = ::read(fd, buf, sizeof buf);
            if (n > 0) {
                sink.append(buf, static_cast<size_t>(n));
            } else if (n == 0) {
                ::close(fd);
                fd = -1;
            } else if (errno != EINTR) {
                if ((errno == EAGAIN || errno == EWOULDBLOCK) &&
                    (pfds[k].revents & (POLLHUP | POLLERR | POLLNVAL)) == 0) {
                    continue;
                }
                ::close(fd);
                fd = -1;
            }
        }
    }
    if (out_fd >= 0) {
        ::close(out_fd);
    }
    if (err_fd >= 0) {
        ::close(err_fd);
    }

    int status = 0;
    pid_t waited = 0;
    do {
        waited = ::waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    result.exit_code = waited == pid ? rewind_test_detail::exit_code_from_status(status) : -1;
    return result;
}

// Starts the rewind binary with non-blocking stdout/stderr pipes and returns
// immediately. Callers use pump()/wait_exit()/wait_until() to make progress.
inline BackgroundProc spawn_cli(const std::vector<std::string>& args, const std::filesystem::path& cwd) {
    int out_pipe[2] = {-1, -1};
    int err_pipe[2] = {-1, -1};
    if (::pipe(out_pipe) != 0) {
        throw std::runtime_error("spawn_cli: pipe failed");
    }
    if (::pipe(err_pipe) != 0) {
        rewind_test_detail::close_pipe(out_pipe);
        throw std::runtime_error("spawn_cli: pipe failed");
    }

    std::vector<char*> argv = rewind_test_detail::make_argv(args);
    ::fflush(nullptr);
    const pid_t pid = ::fork();
    if (pid < 0) {
        rewind_test_detail::close_pipe(out_pipe);
        rewind_test_detail::close_pipe(err_pipe);
        throw std::runtime_error("spawn_cli: fork failed");
    }
    if (pid == 0) {
        rewind_test_detail::exec_child(out_pipe, err_pipe, cwd, {}, argv.data());
    }

    ::close(out_pipe[1]);
    ::close(err_pipe[1]);
    for (int fd : {out_pipe[0], err_pipe[0]}) {
        const int flags = ::fcntl(fd, F_GETFL, 0);
        if (flags >= 0) {
            ::fcntl(fd, F_SETFL, flags | O_NONBLOCK);
        }
    }

    BackgroundProc proc;
    proc.pid = static_cast<long>(pid);
    proc.out_fd = out_pipe[0];
    proc.err_fd = err_pipe[0];
    return proc;
}

namespace rewind_test_detail {

inline void drain_fd(int& fd, std::string& sink) {
    if (fd < 0) {
        return;
    }
    char buf[4096];
    for (;;) {
        const ssize_t n = ::read(fd, buf, sizeof buf);
        if (n > 0) {
            sink.append(buf, static_cast<size_t>(n));
        } else if (n == 0) {
            ::close(fd);
            fd = -1;
            return;
        } else {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return;
            }
            ::close(fd);
            fd = -1;
            return;
        }
    }
}

}  // namespace rewind_test_detail

// Drains available output and reaps the child if it has exited. Safe to call
// repeatedly; closes pipe fds once EOF (or an error) is seen.
inline void pump(BackgroundProc& proc) {
    rewind_test_detail::drain_fd(proc.out_fd, proc.out);
    rewind_test_detail::drain_fd(proc.err_fd, proc.err);
    if (proc.pid > 0 && !proc.exited) {
        int status = 0;
        const pid_t waited = ::waitpid(static_cast<pid_t>(proc.pid), &status, WNOHANG);
        if (waited == static_cast<pid_t>(proc.pid)) {
            proc.exited = true;
            proc.exit_code = rewind_test_detail::exit_code_from_status(status);
            // The child is gone, so no more bytes can arrive; drain whatever
            // was written between the first drain and the reap.
            rewind_test_detail::drain_fd(proc.out_fd, proc.out);
            rewind_test_detail::drain_fd(proc.err_fd, proc.err);
        } else if (waited < 0 && errno == ECHILD) {
            proc.exited = true;
        }
    }
}

inline void stop_cli(BackgroundProc& proc) {
    if (proc.pid > 0 && !proc.exited) {
        ::kill(static_cast<pid_t>(proc.pid), SIGTERM);
    }
}

#endif  // platform

// Pumps until the process has exited or timeout_ms elapses. Returns true when
// the process has exited (with exit_code populated).
inline bool wait_exit(BackgroundProc& proc, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        pump(proc);
        if (proc.exited) {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        sleep_ms(10);
    }
}

// Polls pred every 20ms until it returns true or timeout_ms elapses.
inline bool wait_until(const std::function<bool()>& pred, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    for (;;) {
        if (pred()) {
            return true;
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            return false;
        }
        sleep_ms(20);
    }
}
