// Windows watcher backend: overlapped ReadDirectoryChangesW + debounce timer.
// Unlike APFS clonefile, Windows file copies / ReFS block clones do not touch
// the source files, so no clone-source watermark filter is needed here; only
// paths under .rewind or ignored by .rewindignore are dropped.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <ctime>
#include <exception>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <rewind/ignore.hpp>
#include <rewind/store.hpp>
#include <rewind/types.hpp>
#include <rewind/watch.hpp>

namespace rewindfs::watch {

bool is_ignorable_clone_event(uint32_t /*flags*/, uint64_t /*event_id*/, uint64_t /*watermark*/) {
    // Only the macOS FSEvents backend produces clone-source events that need
    // the watermark filter; Windows never calls this predicate.
    return false;
}

namespace {

constexpr DWORD kChangeFilter = FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
                                FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE |
                                FILE_NOTIFY_CHANGE_CREATION;
constexpr size_t kBufferBytes = 64 * 1024;

struct WatchState {
    const store::Root* root = nullptr;
    IgnoreRules rules;
    int debounce_ms = 0;
    int max_wait_ms = 0;
    std::mutex mu;
    DebounceState debounce;
    size_t pending_events = 0;
    bool pending_removed = false;
    std::string removed_path;
};

// Process-lifetime stop flag: the console handler may run concurrently with
// main-thread teardown, so it must never point at a stack object.
std::atomic<bool> g_stop_flag{false};

BOOL WINAPI console_ctrl_handler(DWORD type) {
    switch (type) {
        case CTRL_C_EVENT:
        case CTRL_BREAK_EVENT:
        case CTRL_CLOSE_EVENT:
        case CTRL_LOGOFF_EVENT:
        case CTRL_SHUTDOWN_EVENT:
            g_stop_flag.store(true);
            return TRUE;
        default:
            return FALSE;
    }
}

void notice(const std::string& line) {
    std::fprintf(stderr, "%s\n", line.c_str());
    std::fflush(stderr);
}

std::string timestamp() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_s(&tm, &now);
    char buf[16];
    if (std::strftime(buf, sizeof buf, "%H:%M:%S", &tm) == 0) {
        return "00:00:00";
    }
    return buf;
}

std::string wide_to_utf8(const wchar_t* w, int wlen) {
    if (wlen <= 0) {
        return std::string();
    }
    const int len = WideCharToMultiByte(CP_UTF8, 0, w, wlen, nullptr, 0, nullptr, nullptr);
    if (len <= 0) {
        return std::string();
    }
    std::string out(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w, wlen, out.data(), len, nullptr, nullptr);
    return out;
}

// FILE_NOTIFY_INFORMATION relative names use '\' separators; IgnoreRules and
// restore hints use '/' separators.
std::string to_generic_rel(std::string rel) {
    for (char& c : rel) {
        if (c == '\\') {
            c = '/';
        }
    }
    return rel;
}

bool is_under_dot_rewind(const std::string& rel) {
    return rel == ".rewind" || rel.rfind(".rewind/", 0) == 0;
}

void mark_dirty(WatchState& state, size_t events, bool removed, const std::string& removed_rel) {
    const auto now = std::chrono::steady_clock::now();
    std::lock_guard<std::mutex> lock(state.mu);
    state.pending_events += events;
    if (removed) {
        state.pending_removed = true;
        state.removed_path = removed_rel;
    }
    if (!state.debounce.dirty) {
        state.debounce.dirty = true;
        state.debounce.first_dirty = now;
    }
    state.debounce.last_event = now;
}

void handle_notification(WatchState& state, DWORD action, const wchar_t* name, int name_len) {
    const std::string rel = to_generic_rel(wide_to_utf8(name, name_len));
    if (rel.empty() || is_under_dot_rewind(rel)) {
        return;
    }
    if (state.rules.is_under_excluded(rel)) {
        return;
    }
    const bool removed = action == FILE_ACTION_REMOVED || action == FILE_ACTION_RENAMED_OLD_NAME;
    mark_dirty(state, 1, removed, removed ? rel : std::string());
}

// Overlapped ReadDirectoryChangesW loop. Waiting on the request's event in
// 100 ms slices (and CancelIoEx + GetOverlappedResult on stop) removes the
// cancel-before-issue race of a synchronous call.
void watch_loop(HANDLE dir, WatchState& state) {
    std::vector<DWORD> buffer(kBufferBytes / sizeof(DWORD));
    HANDLE ev = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (ev == nullptr) {
        notice("[watch] warning: 이벤트 개체를 만들지 못했습니다");
        return;
    }
    while (!g_stop_flag.load()) {
        OVERLAPPED ov{};
        ov.hEvent = ev;
        ResetEvent(ev);
        DWORD bytes = 0;
        const BOOL issued = ReadDirectoryChangesW(dir, buffer.data(),
                                                  static_cast<DWORD>(buffer.size() * sizeof(DWORD)), TRUE,
                                                  kChangeFilter, nullptr, &ov, nullptr);
        if (!issued && GetLastError() != ERROR_IO_PENDING) {
            if (g_stop_flag.load()) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        bool completed = false;
        while (!g_stop_flag.load()) {
            const DWORD waited = WaitForSingleObject(ev, 100);
            if (waited == WAIT_OBJECT_0) {
                completed = true;
                break;
            }
            if (waited == WAIT_FAILED) {
                break;
            }
        }
        if (!completed) {
            CancelIoEx(dir, &ov);
            DWORD ignored = 0;
            GetOverlappedResult(dir, &ov, &ignored, TRUE);
            break;
        }
        if (!GetOverlappedResult(dir, &ov, &bytes, FALSE)) {
            if (g_stop_flag.load() || GetLastError() == ERROR_OPERATION_ABORTED) {
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
            continue;
        }
        if (bytes == 0) {
            // Buffer overflow: notifications were lost. Treat the tree as dirty
            // so the pending snapshot still captures whatever changed.
            notice("[watch] warning: 변경 알림 버퍼가 넘쳐 일부 이벤트를 놓쳤습니다");
            mark_dirty(state, 1, false, std::string());
            continue;
        }
        const BYTE* base = reinterpret_cast<const BYTE*>(buffer.data());
        size_t offset = 0;
        while (offset + offsetof(FILE_NOTIFY_INFORMATION, FileName) <= bytes) {
            const auto* info = reinterpret_cast<const FILE_NOTIFY_INFORMATION*>(base + offset);
            if (offset + offsetof(FILE_NOTIFY_INFORMATION, FileName) + info->FileNameLength > bytes) {
                break;
            }
            handle_notification(state, info->Action, info->FileName,
                                static_cast<int>(info->FileNameLength / sizeof(WCHAR)));
            if (info->NextEntryOffset == 0) {
                break;
            }
            offset += info->NextEntryOffset;
            if (offset >= bytes) {
                break;
            }
        }
    }
    CloseHandle(ev);
}

void take_snapshot(WatchState& state) {
    size_t events = 0;
    bool removed = false;
    std::string path_for_hint;
    {
        std::lock_guard<std::mutex> lock(state.mu);
        events = state.pending_events;
        removed = state.pending_removed;
        path_for_hint = state.removed_path.empty() ? std::string("<path>") : state.removed_path;
        // Reset before the snapshot so events arriving during it mark the next round dirty.
        state.debounce = DebounceState{};
        state.pending_events = 0;
        state.pending_removed = false;
        state.removed_path.clear();
    }
    const store::Root& root = *state.root;

    if (removed) {
        try {
            const std::string prev = store::latest_id(root);
            notice("[" + timestamp() + "] hint: 되돌리려면: rewind restore " + prev + " --path " + path_for_hint);
        } catch (const std::exception&) {
            // No previous snapshot: skip the hint.
        }
    }

    std::string snapshot_id;
    std::string failure;
    try {
        store::CreateOptions opts;
        opts.kind = SnapshotKind::Auto;
        opts.message = "auto (" + std::to_string(events) + " events)";
        snapshot_id = store::create_snapshot(root, opts).id;
    } catch (const std::exception& e) {
        failure = e.what();
    }
    if (failure.empty()) {
        notice("[" + timestamp() + "] snapshot " + snapshot_id + " (auto, " + std::to_string(events) + " events)");
    } else {
        notice("[" + timestamp() + "] warning: auto 스냅샷 실패: " + failure);
    }
}

}  // namespace

int run_watch(const store::Root& root, const WatchOptions& opts) {
    const Config config = store::load_config(root);
    WatchState state;
    state.root = &root;
    state.debounce_ms = opts.debounce_ms >= 0 ? opts.debounce_ms : config.watch.debounce_ms;
    state.max_wait_ms = opts.max_wait_ms >= 0 ? opts.max_wait_ms : config.watch.max_wait_ms;
    state.rules = store::load_ignore(root);

    HANDLE dir = CreateFileW(root.path.c_str(), FILE_LIST_DIRECTORY,
                             FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                             FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, nullptr);
    if (dir == INVALID_HANDLE_VALUE) {
        throw Error("감시 경로를 열지 못했습니다 — " + root.path.string());
    }

    g_stop_flag.store(false);
    SetConsoleCtrlHandler(console_ctrl_handler, TRUE);

    std::thread worker;
    try {
        worker = std::thread(watch_loop, dir, std::ref(state));
    } catch (...) {
        SetConsoleCtrlHandler(console_ctrl_handler, FALSE);
        CloseHandle(dir);
        throw;
    }
    notice("watching " + root.path.string() + " (debounce=" + std::to_string(state.debounce_ms) +
           "ms, max-wait=" + std::to_string(state.max_wait_ms) + "ms)");

    while (!g_stop_flag.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(25));
        bool due = false;
        {
            std::lock_guard<std::mutex> lock(state.mu);
            due = debounce_decide(state.debounce, std::chrono::steady_clock::now(), state.debounce_ms,
                                  state.max_wait_ms) == WatchAction::Snapshot;
        }
        if (due) {
            take_snapshot(state);
        }
    }

    worker.join();
    CloseHandle(dir);
    SetConsoleCtrlHandler(console_ctrl_handler, FALSE);
    g_stop_flag.store(false);
    return 0;
}

}  // namespace rewindfs::watch
