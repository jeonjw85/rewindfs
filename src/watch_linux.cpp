// Linux watcher backend: recursive inotify watches + debounce timer.
// FICLONE does not modify source files, so no clone-source watermark filter is
// needed; only paths under the root .rewind or ignored by .rewindignore are
// dropped. Directory create/delete/rename maintains the watch table.
#include <rewind/watch.hpp>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <exception>
#include <filesystem>
#include <signal.h>
#include <string>
#include <unordered_map>
#include <vector>

#include <fcntl.h>
#include <sys/inotify.h>
#include <sys/poll.h>
#include <sys/stat.h>
#include <unistd.h>

#include <rewind/ignore.hpp>
#include <rewind/store.hpp>
#include <rewind/types.hpp>

namespace rewindfs::watch {

bool is_ignorable_clone_event(uint32_t /*flags*/, uint64_t /*event_id*/, uint64_t /*watermark*/) {
    // FICLONE (unlike macOS clonefile) never touches the source file, so the
    // Linux watcher has no self-triggered clone events to filter.
    return false;
}

namespace {

namespace fs = std::filesystem;

constexpr uint32_t kWatchMask = IN_CREATE | IN_DELETE | IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_FROM |
                                IN_MOVED_TO | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF;
constexpr size_t kBufferBytes = 64 * 1024;

// Process-lifetime stop flag set by the SIGINT/SIGTERM handler and polled by
// the event loop between notifications.
volatile sig_atomic_t g_stop_flag = 0;

extern "C" void handle_stop_signal(int) {
    g_stop_flag = 1;
}

class SignalGuard {
public:
    SignalGuard() {
        struct sigaction action {};
        action.sa_handler = handle_stop_signal;
        sigemptyset(&action.sa_mask);
        action.sa_flags = 0;  // no SA_RESTART: poll() returns EINTR so stop is prompt
        if (::sigaction(SIGINT, &action, &old_int_) != 0) {
            throw Error("SIGINT 처리를 설정하지 못했습니다");
        }
        if (::sigaction(SIGTERM, &action, &old_term_) != 0) {
            ::sigaction(SIGINT, &old_int_, nullptr);
            throw Error("SIGTERM 처리를 설정하지 못했습니다");
        }
    }
    ~SignalGuard() {
        ::sigaction(SIGTERM, &old_term_, nullptr);
        ::sigaction(SIGINT, &old_int_, nullptr);
    }
    SignalGuard(const SignalGuard&) = delete;
    SignalGuard& operator=(const SignalGuard&) = delete;

private:
    struct sigaction old_int_ {};
    struct sigaction old_term_ {};
};

struct WatchState {
    const store::Root* root = nullptr;
    IgnoreRules rules;
    int debounce_ms = 0;
    int max_wait_ms = 0;
    DebounceState debounce;
    size_t pending_events = 0;
    bool pending_removed = false;
    std::string removed_path;
    int fd = -1;
    int root_wd = -1;
    bool root_lost = false;
    bool warned_limit = false;
    std::unordered_map<int, std::string> wd_to_rel;   // watch descriptor -> relative dir ("" = root)
    std::unordered_map<std::string, int> rel_to_wd;   // relative dir -> watch descriptor
};

void notice(const std::string& line) {
    std::fprintf(stderr, "%s\n", line.c_str());
    std::fflush(stderr);
}

std::string timestamp() {
    const std::time_t now = std::time(nullptr);
    std::tm tm{};
    localtime_r(&now, &tm);
    char buf[16];
    if (std::strftime(buf, sizeof buf, "%H:%M:%S", &tm) == 0) {
        return "00:00:00";
    }
    return buf;
}

bool is_root_dot_rewind(const std::string& rel) {
    return rel == ".rewind" || rel.rfind(".rewind/", 0) == 0;
}

std::string join_rel(const std::string& parent, const std::string& name) {
    if (parent.empty()) {
        return name;
    }
    if (name.empty()) {
        return parent;
    }
    return parent + "/" + name;
}

fs::path full_path(const WatchState& state, const std::string& rel) {
    if (rel.empty()) {
        return state.root->path;
    }
    return state.root->path / fs::path(rel);
}

int add_watch_dir(WatchState& state, const std::string& rel, bool warn) {
    auto existing = state.rel_to_wd.find(rel);
    if (existing != state.rel_to_wd.end()) {
        return existing->second;
    }
    const fs::path path = full_path(state, rel);
    const int wd = ::inotify_add_watch(state.fd, path.c_str(),
                                       kWatchMask | IN_ONLYDIR | IN_DONT_FOLLOW);
    if (wd < 0) {
        const int err = errno;
        if (err == ENOSPC) {
            if (!state.warned_limit) {
                state.warned_limit = true;
                notice("[watch] warning: inotify watch 한도(max_user_watches)를 넘어 일부 디렉터리를 "
                       "감시하지 못했습니다");
            }
        } else if (warn && err != ENOENT && err != ENOTDIR) {
            notice("[watch] warning: 감시 watch를 추가하지 못했습니다 — " + path.string());
        }
        return -1;
    }
    auto old_wd = state.wd_to_rel.find(wd);
    if (old_wd != state.wd_to_rel.end() && old_wd->second != rel) {
        state.rel_to_wd.erase(old_wd->second);
    }
    state.wd_to_rel[wd] = rel;
    state.rel_to_wd[rel] = wd;
    return wd;
}

std::string rel_from_name(const std::string& parent_rel, const struct inotify_event* ev) {
    if (ev->len == 0) {
        return parent_rel;
    }
    const size_t max_len = ev->len;
    const size_t name_len = ::strnlen(ev->name, max_len);
    return join_rel(parent_rel, std::string(ev->name, name_len));
}

void scan_children(WatchState& state, const std::string& rel);

void add_subtree(WatchState& state, const std::string& rel, bool root_node) {
    const int wd = add_watch_dir(state, rel, !root_node);
    if (wd < 0) {
        if (root_node) {
            throw Error("감시 경로를 열지 못했습니다 — " + state.root->path.string());
        }
        return;
    }
    if (rel.empty()) {
        state.root_wd = wd;
    }
    scan_children(state, rel);
}

void scan_children(WatchState& state, const std::string& rel) {
    const fs::path dir = full_path(state, rel);
    std::error_code ec;
    fs::directory_iterator it(dir, ec);
    if (ec) {
        return;  // directory vanished or unreadable: parent event handling will clean up
    }
    const fs::directory_iterator end;
    while (it != end) {
        const std::string name = it->path().filename().string();
        if (rel.empty() && name == ".rewind") {
            it.increment(ec);
            if (ec) {
                return;
            }
            continue;
        }
        const std::string child_rel = join_rel(rel, name);
        if (!state.rules.is_under_excluded(child_rel)) {
            std::error_code sec;
            const fs::file_status st = it->symlink_status(sec);
            if (!sec && fs::is_directory(st)) {
                struct stat lst {};
                if (::lstat(it->path().c_str(), &lst) == 0 && !S_ISLNK(lst.st_mode)) {
                    add_subtree(state, child_rel, false);
                }
            }
        }
        it.increment(ec);
        if (ec) {
            return;
        }
    }
}

void remove_subtree_watches(WatchState& state, const std::string& rel_prefix) {
    std::vector<int> to_remove;
    const std::string prefix = rel_prefix + "/";
    for (const auto& [wd, rel] : state.wd_to_rel) {
        if (rel == rel_prefix || rel.rfind(prefix, 0) == 0) {
            to_remove.push_back(wd);
        }
    }
    for (int wd : to_remove) {
        auto it = state.wd_to_rel.find(wd);
        if (it == state.wd_to_rel.end()) {
            continue;
        }
        const std::string rel = it->second;
        state.rel_to_wd.erase(rel);
        state.wd_to_rel.erase(it);
        ::inotify_rm_watch(state.fd, wd);
    }
}

// Rebuild the whole watch table on queue overflow: directory create/delete/
// rename events may have been lost, so existing watches can no longer be
// trusted to cover the tree. A fresh inotify fd also drops stale descriptor
// mappings and queued IN_IGNORED events before rescanning.
void rebuild_watches(WatchState& state) {
    if (state.fd >= 0) {
        ::close(state.fd);
        state.fd = -1;
    }
    state.wd_to_rel.clear();
    state.rel_to_wd.clear();
    state.root_wd = -1;
    state.fd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (state.fd < 0) {
        throw Error("inotify를 다시 초기화하지 못했습니다 — " + state.root->path.string());
    }
    add_subtree(state, "", true);
}

void mark_dirty(WatchState& state, size_t events, bool removed, const std::string& removed_rel) {
    const auto now = std::chrono::steady_clock::now();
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

void process_event(WatchState& state, const struct inotify_event* ev,
                   std::vector<std::string>& pending_adds, bool& overflow) {
    if ((ev->mask & IN_Q_OVERFLOW) != 0) {
        notice("[watch] warning: inotify 이벤트 큐가 넘쳐 일부 이벤트를 놓쳤습니다 — 감시를 다시 구성합니다");
        overflow = true;
        return;
    }
    if (ev->wd == state.root_wd &&
        (ev->mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF)) != 0) {
        state.root_lost = true;
        return;
    }
    if ((ev->mask & IN_IGNORED) != 0) {
        auto it = state.wd_to_rel.find(ev->wd);
        if (it != state.wd_to_rel.end()) {
            state.rel_to_wd.erase(it->second);
            state.wd_to_rel.erase(it);
        }
        return;
    }
    auto wd_it = state.wd_to_rel.find(ev->wd);
    if (wd_it == state.wd_to_rel.end()) {
        return;  // stale watch descriptor removed earlier
    }
    const std::string parent_rel = wd_it->second;
    const std::string rel = rel_from_name(parent_rel, ev);
    if (rel.empty()) {
        return;  // root itself changed (e.g. root chmod/move): ignored
    }
    if (is_root_dot_rewind(rel) || state.rules.is_under_excluded(rel)) {
        return;
    }

    const bool is_dir = (ev->mask & IN_ISDIR) != 0;
    if (is_dir) {
        if ((ev->mask & (IN_CREATE | IN_MOVED_TO)) != 0) {
            // Defer adding watches until the current batch is drained so the
            // IN_IGNORED events from directory removals are processed first
            // (inotify may otherwise reuse a watch descriptor in this batch).
            pending_adds.push_back(rel);
        } else if ((ev->mask & (IN_DELETE | IN_MOVED_FROM)) != 0) {
            remove_subtree_watches(state, rel);
        }
    }

    const bool removed = (ev->mask & (IN_DELETE | IN_MOVED_FROM)) != 0;
    mark_dirty(state, 1, removed, removed ? rel : std::string());
}

void drain_events(WatchState& state) {
    alignas(struct inotify_event) char buf[kBufferBytes];
    std::vector<std::string> pending_adds;
    bool overflow = false;
    for (;;) {
        if (overflow || state.root_lost) {
            break;
        }
        const ssize_t n = ::read(state.fd, buf, sizeof buf);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            notice("[watch] warning: inotify 이벤트를 읽지 못했습니다");
            break;
        }
        if (n == 0) {
            break;
        }
        size_t offset = 0;
        while (offset + sizeof(struct inotify_event) <= static_cast<size_t>(n)) {
            const auto* ev = reinterpret_cast<const struct inotify_event*>(buf + offset);
            const size_t entry_size = sizeof(struct inotify_event) + ev->len;
            if (offset + entry_size > static_cast<size_t>(n)) {
                break;
            }
            process_event(state, ev, pending_adds, overflow);
            offset += entry_size;
            if (overflow || state.root_lost) {
                break;
            }
        }
    }
    if (overflow) {
        rebuild_watches(state);
        mark_dirty(state, 1, false, std::string());
        return;
    }
    if (state.root_lost) {
        return;
    }
    for (const std::string& rel : pending_adds) {
        if (state.rel_to_wd.find(rel) == state.rel_to_wd.end()) {
            add_subtree(state, rel, false);
        }
    }
}

void take_snapshot(WatchState& state) {
    const store::Root& root = *state.root;
    const size_t events = state.pending_events;
    const bool removed = state.pending_removed;
    const std::string path_for_hint = state.removed_path.empty() ? std::string("<path>") : state.removed_path;

    // Reset before the snapshot so events arriving during it mark the next round dirty.
    state.debounce = DebounceState{};
    state.pending_events = 0;
    state.pending_removed = false;
    state.removed_path.clear();

    if (removed) {
        try {
            const std::string prev = store::latest_id(root);
            notice("[" + timestamp() + "] hint: 되돌리려면: rewind restore " + prev + " --path " +
                   path_for_hint);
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

    g_stop_flag = 0;
    SignalGuard signal_guard;

    state.fd = ::inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (state.fd < 0) {
        throw Error("inotify를 초기화하지 못했습니다 — " + root.path.string());
    }
    struct FdGuard {
        WatchState* state;
        ~FdGuard() {
            if (state->fd >= 0) {
                ::close(state->fd);
                state->fd = -1;
            }
        }
    } fd_guard{&state};

    add_subtree(state, "", true);
    notice("watching " + root.path.string() + " (debounce=" + std::to_string(state.debounce_ms) +
           "ms, max-wait=" + std::to_string(state.max_wait_ms) + "ms)");

    while (g_stop_flag == 0) {
        struct pollfd pfd {};
        pfd.fd = state.fd;
        pfd.events = POLLIN;
        const int rc = ::poll(&pfd, 1, 50);
        if (rc > 0 && (pfd.revents & POLLIN) != 0) {
            drain_events(state);
        }
        if (state.root_lost) {
            notice("[watch] warning: 감시 경로가 삭제되거나 이동되었습니다 — " + root.path.string());
            return 1;
        }
        if (g_stop_flag != 0) {
            break;
        }
        const auto now = std::chrono::steady_clock::now();
        if (debounce_decide(state.debounce, now, state.debounce_ms, state.max_wait_ms) == WatchAction::Snapshot) {
            take_snapshot(state);
        }
    }
    return 0;
}

}  // namespace rewindfs::watch
