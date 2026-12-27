#pragma once

// Test helpers in this header live in the global namespace so tests can use
// them unqualified (e.g. `TempDir t;` or `run_cli(...)`) with or without a
// `using namespace rewindfs;`. This rule applies to all helpers added here
// (TempDir now; CliResult/run_cli/BackgroundProc/etc. in later tasks).

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <functional>
#include <optional>
#include <poll.h>
#include <signal.h>
#include <stdexcept>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <utility>
#include <vector>

// Creates a unique temporary directory under $TMPDIR (falling back to /tmp)
// and removes it recursively on destruction.
struct TempDir {
    std::filesystem::path path;

    TempDir() {
        const char* tmp = std::getenv("TMPDIR");
        std::string tmpl = std::string(tmp != nullptr && *tmp != '\0' ? tmp : "/tmp");
        if (tmpl.back() != '/') {
            tmpl.push_back('/');
        }
        tmpl += "rewind-test-XXXXXX";

        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        if (::mkdtemp(buf.data()) == nullptr) {
            throw std::runtime_error("mkdtemp failed for " + tmpl);
        }
        path = buf.data();
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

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

struct CliResult {
    int exit_code = -1;
    std::string out, err;
};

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

struct BackgroundProc {
    pid_t pid = -1;
    int out_fd = -1, err_fd = -1;
    std::string out, err;
    int exit_code = -1;
    bool exited = false;
};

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
    proc.pid = pid;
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
        const pid_t waited = ::waitpid(proc.pid, &status, WNOHANG);
        if (waited == proc.pid) {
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

inline void sleep_ms(int ms) {
    std::this_thread::sleep_for(std::chrono::milliseconds(ms));
}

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
