#include <rewind/run.hpp>

#include <chrono>
#include <cstdio>
#include <exception>
#include <optional>
#include <string>
#include <vector>

#ifndef _WIN32
#include <atomic>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#else
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

#include <rewind/store.hpp>
#include <rewind/types.hpp>

namespace rewindfs::run {
namespace {

struct ChildOutcome {
    std::optional<int> exit_code;
    std::optional<int> signal;
    int64_t duration_ms = 0;
};

std::string default_message(const std::vector<std::string>& argv) {
    std::string out = "before: ";
    for (size_t k = 0; k < argv.size(); ++k) {
        if (k > 0) {
            out += ' ';
        }
        out += argv[k];
    }
    return out;
}

#ifndef _WIN32

std::atomic<pid_t> g_active_child{0};

extern "C" void forward_signal(int sig) {
    const pid_t pid = g_active_child.load(std::memory_order_relaxed);
    if (pid > 0) {
        ::kill(pid, sig);
    }
}

ChildOutcome execute_child(const std::vector<std::string>& argv) {
    // Prepare the child argv before fork so the child only touches
    // async-signal-safe operations.
    std::vector<char*> cargv;
    cargv.reserve(argv.size() + 1);
    for (const std::string& arg : argv) {
        cargv.push_back(const_cast<char*>(arg.c_str()));
    }
    cargv.push_back(nullptr);

    struct sigaction ignore_action {};
    ignore_action.sa_handler = SIG_IGN;
    sigemptyset(&ignore_action.sa_mask);
    ignore_action.sa_flags = 0;

    struct sigaction forward_action {};
    forward_action.sa_handler = forward_signal;
    sigemptyset(&forward_action.sa_mask);
    forward_action.sa_flags = 0;  // no SA_RESTART: waitpid retries on EINTR

    sigset_t block_set;
    sigemptyset(&block_set);
    sigaddset(&block_set, SIGINT);
    sigaddset(&block_set, SIGQUIT);
    sigaddset(&block_set, SIGTERM);
    sigaddset(&block_set, SIGHUP);
    sigset_t old_mask;
    ::sigprocmask(SIG_BLOCK, &block_set, &old_mask);

    // Block first, then install dispositions, so no signal can be delivered
    // under a half-installed set of handlers.
    g_active_child.store(0, std::memory_order_relaxed);
    struct sigaction old_int {}, old_quit {}, old_term {}, old_hup {};
    ::sigaction(SIGINT, &ignore_action, &old_int);
    ::sigaction(SIGQUIT, &ignore_action, &old_quit);
    ::sigaction(SIGTERM, &forward_action, &old_term);
    ::sigaction(SIGHUP, &forward_action, &old_hup);

    const auto start = std::chrono::steady_clock::now();
    const pid_t pid = ::fork();
    if (pid < 0) {
        const int saved_errno = errno;
        ::sigaction(SIGINT, &old_int, nullptr);
        ::sigaction(SIGQUIT, &old_quit, nullptr);
        ::sigaction(SIGTERM, &old_term, nullptr);
        ::sigaction(SIGHUP, &old_hup, nullptr);
        ::sigprocmask(SIG_SETMASK, &old_mask, nullptr);
        throw Error(std::string("fork 실패: ") + std::strerror(saved_errno));
    }

    if (pid == 0) {
        struct sigaction dfl {};
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        dfl.sa_flags = 0;
        ::sigaction(SIGINT, &dfl, nullptr);
        ::sigaction(SIGQUIT, &dfl, nullptr);
        ::sigaction(SIGTERM, &dfl, nullptr);
        ::sigaction(SIGHUP, &dfl, nullptr);
        ::sigprocmask(SIG_SETMASK, &old_mask, nullptr);
        ::execvp(cargv[0], cargv.data());
        _exit(127);
    }

    g_active_child.store(pid, std::memory_order_relaxed);
    ::sigprocmask(SIG_SETMASK, &old_mask, nullptr);

    int status = 0;
    pid_t waited = 0;
    do {
        waited = ::waitpid(pid, &status, 0);
    } while (waited < 0 && errno == EINTR);
    const auto end = std::chrono::steady_clock::now();

    // Block again while tearing down dispositions so a forwarded signal is
    // never handled after the handler has been removed.
    ::sigprocmask(SIG_BLOCK, &block_set, nullptr);
    g_active_child.store(0, std::memory_order_relaxed);
    ::sigaction(SIGINT, &old_int, nullptr);
    ::sigaction(SIGQUIT, &old_quit, nullptr);
    ::sigaction(SIGTERM, &old_term, nullptr);
    ::sigaction(SIGHUP, &old_hup, nullptr);
    ::sigprocmask(SIG_SETMASK, &old_mask, nullptr);

    if (waited < 0) {
        const int saved_errno = errno;
        throw Error(std::string("waitpid 실패: ") + std::strerror(saved_errno));
    }

    ChildOutcome out;
    out.duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();
    if (WIFEXITED(status)) {
        out.exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
        out.signal = WTERMSIG(status);
    }
    return out;
}

#else  // _WIN32

std::wstring widen(const std::string& s) {
    if (s.empty()) {
        return std::wstring();
    }
    const int len = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
    if (len <= 0) {
        // Fall back to the active code page for command arguments that are not valid UTF-8.
        const int alen = MultiByteToWideChar(CP_ACP, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        if (alen <= 0) {
            return std::wstring();
        }
        std::wstring w(static_cast<size_t>(alen), L'\0');
        MultiByteToWideChar(CP_ACP, 0, s.data(), static_cast<int>(s.size()), w.data(), alen);
        return w;
    }
    std::wstring w(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), w.data(), len);
    return w;
}

// Quote one argument using the MSVC command-line parsing rules.
std::wstring quote_arg(const std::wstring& arg) {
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

std::wstring build_command_line(const std::vector<std::string>& argv) {
    std::wstring cmd;
    for (size_t k = 0; k < argv.size(); ++k) {
        if (k > 0) {
            cmd.push_back(L' ');
        }
        cmd += quote_arg(widen(argv[k]));
    }
    return cmd;
}

BOOL WINAPI ignore_ctrl_handler(DWORD type) {
    switch (type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
            return TRUE;  // the child (same console) receives the event and exits
        default:
            return FALSE;
    }
}

ChildOutcome execute_child(const std::vector<std::string>& argv) {
    if (argv.empty()) {
        throw Error("명령이 비어 있습니다");
    }
    std::wstring cmd = build_command_line(argv);
    std::vector<wchar_t> cmdbuf(cmd.begin(), cmd.end());
    cmdbuf.push_back(L'\0');

    const DWORD std_ids[] = {STD_INPUT_HANDLE, STD_OUTPUT_HANDLE, STD_ERROR_HANDLE};
    for (DWORD id : std_ids) {
        HANDLE h = GetStdHandle(id);
        if (h != nullptr && h != INVALID_HANDLE_VALUE) {
            SetHandleInformation(h, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT);
        }
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    SetConsoleCtrlHandler(ignore_ctrl_handler, TRUE);
    const auto start = std::chrono::steady_clock::now();
    const BOOL ok = CreateProcessW(nullptr, cmdbuf.data(), nullptr, nullptr, TRUE, 0, nullptr, nullptr, &si, &pi);
    if (!ok) {
        const DWORD err = GetLastError();
        SetConsoleCtrlHandler(ignore_ctrl_handler, FALSE);
        throw Error("명령 실행 실패 (windows error " + std::to_string(err) + ") — " + argv[0]);
    }
    WaitForSingleObject(pi.hProcess, INFINITE);
    const auto end = std::chrono::steady_clock::now();
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    SetConsoleCtrlHandler(ignore_ctrl_handler, FALSE);

    ChildOutcome out;
    out.duration_ms = std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count();
    constexpr DWORD kStatusControlC = 0xC000013Au;
    if (code == kStatusControlC) {
        out.signal = 2;  // Ctrl+C maps to the POSIX-style 128 + SIGINT convention.
        out.exit_code = 130;
    } else {
        out.exit_code = static_cast<int>(code);
    }
    return out;
}

#endif  // _WIN32

}  // namespace

RunResult run_command(const store::Root& root, const RunOptions& opts) {
    const std::string message = opts.message.empty() ? default_message(opts.argv) : opts.message;

    RunResult result;
    if (!opts.no_snapshot) {
        store::CreateOptions create;
        create.kind = SnapshotKind::PreRun;
        create.message = message;
        create.command = CommandInfo{opts.argv, std::nullopt, std::nullopt, std::nullopt};
        const store::CreatedSnapshot created = store::create_snapshot(root, create);
        result.snapshot_id = created.id;
    }

    const ChildOutcome outcome = execute_child(opts.argv);
    result.exit_code = outcome.exit_code.has_value() ? *outcome.exit_code : 128 + outcome.signal.value_or(0);

    if (result.snapshot_id.has_value()) {
        try {
            std::optional<Meta> meta = store::find_snapshot(root, *result.snapshot_id);
            if (!meta.has_value()) {
                std::fprintf(stderr, "rewind: snapshot %s 메타를 찾지 못했습니다\n", result.snapshot_id->c_str());
            } else {
                if (!meta->command.has_value()) {
                    meta->command = CommandInfo{opts.argv, std::nullopt, std::nullopt, std::nullopt};
                }
                meta->command->exit_code = outcome.exit_code;
                meta->command->signal = outcome.signal;
                meta->command->duration_ms = outcome.duration_ms;
                store::update_meta(root, *meta);
            }
        } catch (const std::exception& e) {
            std::fprintf(stderr, "rewind: snapshot %s 메타 갱신 실패: %s\n", result.snapshot_id->c_str(),
                         e.what());
        }
    }

    if (result.snapshot_id.has_value()) {
        if (result.exit_code == 0) {
            std::fprintf(stderr, "rewind: snapshot %s\n", result.snapshot_id->c_str());
        } else {
            std::fprintf(stderr, "rewind: exit %d — 되돌리려면: rewind restore %s\n", result.exit_code,
                         result.snapshot_id->c_str());
        }
    } else if (result.exit_code != 0) {
        std::fprintf(stderr, "rewind: exit %d\n", result.exit_code);
    }
    std::fflush(stderr);

    if (opts.rollback && result.exit_code != 0 && result.snapshot_id.has_value()) {
        store::RestoreOptions restore;
        restore.snapshot_id = *result.snapshot_id;
        try {
            store::restore_snapshot(root, restore);
            result.rolled_back = true;
            std::fprintf(stderr, "rewind: rolled back to %s\n", result.snapshot_id->c_str());
        } catch (const std::exception&) {
            std::fprintf(stderr, "rewind: rollback 실패 — 직접 실행: rewind restore %s\n",
                         result.snapshot_id->c_str());
        }
        std::fflush(stderr);
    }

    return result;
}

}  // namespace rewindfs::run
