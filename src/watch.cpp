#include <rewind/watch.hpp>

#include <algorithm>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <exception>
#include <filesystem>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <CoreServices/CoreServices.h>
#include <dispatch/dispatch.h>

#include <rewind/ignore.hpp>
#include <rewind/store.hpp>
#include <rewind/types.hpp>

namespace rewindfs::watch {

bool is_ignorable_clone_event(uint32_t flags, uint64_t event_id, uint64_t watermark) {
    return (flags & static_cast<uint32_t>(kFSEventStreamEventFlagItemCloned)) != 0 && event_id <= watermark;
}

WatchAction debounce_decide(const DebounceState& state, std::chrono::steady_clock::time_point now,
                            int debounce_ms, int max_wait_ms) {
    if (!state.dirty) {
        return WatchAction::Wait;
    }
    if (now - state.last_event >= std::chrono::milliseconds(debounce_ms)) {
        return WatchAction::Snapshot;
    }
    if (now - state.first_dirty >= std::chrono::milliseconds(max_wait_ms)) {
        return WatchAction::Snapshot;
    }
    return WatchAction::Wait;
}

namespace {

namespace fs = std::filesystem;

constexpr uint64_t kTimerIntervalNs = 25ull * NSEC_PER_MSEC;
constexpr uint64_t kTimerLeewayNs = 5ull * NSEC_PER_MSEC;
constexpr CFTimeInterval kFSEventsLatency = 0.3;
// 스냅샷 완료 직후 FSEventsGetCurrentEventId()가 clonefile 이벤트 id를 다
// 반영하기까지의 실측 지연(최대 ~15 id, 10ms 내 확정)을 덮는 대기 시간.
constexpr int kWatermarkSettleMs = 20;

struct WatchState {
    const store::Root* root = nullptr;
    std::string root_prefix;  // canonical, no trailing slash
    IgnoreRules rules;
    int debounce_ms = 0;
    int max_wait_ms = 0;
    DebounceState debounce;
    size_t pending_events = 0;
    bool pending_removed = false;
    std::string removed_path;
    // 이 값 이하 id의 ItemCloned 이벤트는 직전 auto 스냅샷의 clonefile 부작용으로
    // 보고 버린다. 자동 스냅샷 직후 갱신된다.
    uint64_t watermark = 0;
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

bool is_under_dot_rewind(const std::string& rel) {
    return rel == ".rewind" || rel.starts_with(".rewind/");
}

std::optional<std::string> strip_root_prefix(const std::string& path, const std::string& root_prefix) {
    if (path == root_prefix) {
        return std::string{};
    }
    if (path.size() > root_prefix.size() && path.compare(0, root_prefix.size(), root_prefix) == 0 &&
        path[root_prefix.size()] == '/') {
        return path.substr(root_prefix.size() + 1);
    }
    return std::nullopt;
}

// FSEvents는 보통 스트림에 넘긴 경로 형태 그대로 보고하지만, 심볼릭 링크 별칭
// (예: /var vs /private/var)으로 보고될 수 있어 정규화 후 한 번 더 시도한다.
std::optional<std::string> relative_event_path(const std::string& event_path, const std::string& root_prefix) {
    if (auto rel = strip_root_prefix(event_path, root_prefix)) {
        return rel;
    }
    std::error_code ec;
    const fs::path canonical = fs::weakly_canonical(fs::path(event_path), ec);
    if (ec) {
        return std::nullopt;
    }
    return strip_root_prefix(canonical.string(), root_prefix);
}

void on_events(WatchState& state, size_t num_events, char* const* paths,
               const FSEventStreamEventFlags flags[], const FSEventStreamEventId ids[]) {
    const auto now = std::chrono::steady_clock::now();
    size_t accepted = 0;
    bool removed = false;
    std::string removed_rel;
    for (size_t k = 0; k < num_events; ++k) {
        if (paths[k] == nullptr) {
            continue;
        }
        const std::optional<std::string> rel = relative_event_path(paths[k], state.root_prefix);
        if (!rel.has_value() || rel->empty()) {
            continue;  // root 자체 이벤트(RootChanged 등)는 무시
        }
        if (is_under_dot_rewind(*rel) || state.rules.is_under_excluded(*rel)) {
            continue;
        }
        if (is_ignorable_clone_event(flags[k], ids[k], state.watermark)) {
            continue;  // 직전 auto 스냅샷의 clonefile이 만든 원본 경로 부작용
        }
        ++accepted;
        if ((flags[k] & (kFSEventStreamEventFlagItemRemoved | kFSEventStreamEventFlagItemRenamed)) != 0) {
            removed = true;
            removed_rel = *rel;
        }
    }
    if (accepted == 0) {
        return;
    }
    state.pending_events += accepted;
    if (removed) {
        state.pending_removed = true;
        state.removed_path = std::move(removed_rel);
    }
    if (!state.debounce.dirty) {
        state.debounce.dirty = true;
        state.debounce.first_dirty = now;
    }
    state.debounce.last_event = now;
}

void take_snapshot(WatchState& state) {
    const store::Root& root = *state.root;
    const size_t events = state.pending_events;
    const bool removed = state.pending_removed;
    const std::string path_for_hint = state.removed_path.empty() ? std::string("<path>") : state.removed_path;

    // 스냅샷 전에 상태를 리셋해, 스냅샷 중 도착한 이벤트가 다음 라운드를 dirty로
    // 표시하게 한다.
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
            // 직전 스냅샷이 없으면 힌트 생략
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

    // 성공/실패와 무관하게 이번 스냅샷 시도의 clonefile이 남긴 원본 경로
    // ItemCloned 이벤트(id가 잠시 뒤 확정될 수 있음)를 모두 덮도록 워터마크를
    // 갱신한다. 이 시점 이후의 변경은 더 큰 id를 받아 유지된다.
    std::this_thread::sleep_for(std::chrono::milliseconds(kWatermarkSettleMs));
    const FSEventStreamEventId current = FSEventsGetCurrentEventId();
    if (current != kFSEventStreamEventIdSinceNow) {
        state.watermark = std::max(state.watermark, static_cast<uint64_t>(current));
    }

    if (failure.empty()) {
        notice("[" + timestamp() + "] snapshot " + snapshot_id + " (auto, " + std::to_string(events) +
               " events)");
    } else {
        notice("[" + timestamp() + "] warning: auto 스냅샷 실패: " + failure);
    }
}

void on_timer(WatchState& state) {
    const auto now = std::chrono::steady_clock::now();
    if (debounce_decide(state.debounce, now, state.debounce_ms, state.max_wait_ms) ==
        WatchAction::Snapshot) {
        take_snapshot(state);
    }
}

extern "C" void fsevents_callback(ConstFSEventStreamRef, void* info, size_t num_events, void* event_paths,
                                  const FSEventStreamEventFlags event_flags[],
                                  const FSEventStreamEventId event_ids[]) {
    auto* state = static_cast<WatchState*>(info);
    auto* paths = static_cast<char**>(event_paths);
    on_events(*state, num_events, paths, event_flags, event_ids);
}

class SignalMaskGuard {
public:
    explicit SignalMaskGuard(const sigset_t& set) {
        if (::sigprocmask(SIG_BLOCK, &set, &old_) != 0) {
            throw Error("시그널 마스크를 설정하지 못했습니다");
        }
    }
    ~SignalMaskGuard() { ::sigprocmask(SIG_SETMASK, &old_, nullptr); }
    SignalMaskGuard(const SignalMaskGuard&) = delete;
    SignalMaskGuard& operator=(const SignalMaskGuard&) = delete;

private:
    sigset_t old_{};
};

// 부모가 SIGINT/SIGTERM을 무시(SIG_IGN)로 물려준 경우(예: 비대화형 셸의
// 백그라운드 작업)에도 sigwait가 신호를 받도록 기본 처리로 되돌린다.
// 마스크를 막은 뒤에 생성해야 하며, 소멸 시 원래 처리를 복원한다.
class SignalDispositionGuard {
public:
    SignalDispositionGuard() {
        struct sigaction dfl {};
        dfl.sa_handler = SIG_DFL;
        sigemptyset(&dfl.sa_mask);
        dfl.sa_flags = 0;
        if (::sigaction(SIGINT, &dfl, &old_int_) != 0) {
            throw Error("SIGINT 처리를 설정하지 못했습니다");
        }
        if (::sigaction(SIGTERM, &dfl, &old_term_) != 0) {
            ::sigaction(SIGINT, &old_int_, nullptr);
            throw Error("SIGTERM 처리를 설정하지 못했습니다");
        }
    }
    ~SignalDispositionGuard() {
        ::sigaction(SIGTERM, &old_term_, nullptr);
        ::sigaction(SIGINT, &old_int_, nullptr);
    }
    SignalDispositionGuard(const SignalDispositionGuard&) = delete;
    SignalDispositionGuard& operator=(const SignalDispositionGuard&) = delete;

private:
    struct sigaction old_int_ {};
    struct sigaction old_term_ {};
};

}  // namespace

int run_watch(const store::Root& root, const WatchOptions& opts) {
    // 시그널은 dispatch 스레드가 생기기 전에 막는다. sigwait가 신호를 가져오면
    // 메인 스레드가 정리를 수행하고 0을 반환한다.
    sigset_t wait_set;
    sigemptyset(&wait_set);
    sigaddset(&wait_set, SIGINT);
    sigaddset(&wait_set, SIGTERM);
    const SignalMaskGuard mask_guard(wait_set);
    const SignalDispositionGuard disposition_guard;

    const Config config = store::load_config(root);
    WatchState state;
    state.root = &root;
    state.debounce_ms = opts.debounce_ms >= 0 ? opts.debounce_ms : config.watch.debounce_ms;
    state.max_wait_ms = opts.max_wait_ms >= 0 ? opts.max_wait_ms : config.watch.max_wait_ms;
    state.rules = store::load_ignore(root);

    std::string root_prefix = root.path.lexically_normal().string();
    while (root_prefix.size() > 1 && root_prefix.back() == '/') {
        root_prefix.pop_back();
    }
    state.root_prefix = root_prefix;

    const CFStringRef root_cf =
        CFStringCreateWithCString(kCFAllocatorDefault, root_prefix.c_str(), kCFStringEncodingUTF8);
    if (root_cf == nullptr) {
        throw Error("감시 경로를 변환하지 못했습니다: " + root_prefix);
    }
    const void* path_values[] = {root_cf};
    const CFArrayRef paths = CFArrayCreate(kCFAllocatorDefault, path_values, 1, &kCFTypeArrayCallBacks);
    CFRelease(root_cf);
    if (paths == nullptr) {
        throw Error("감시 경로 목록을 만들지 못했습니다: " + root_prefix);
    }

    FSEventStreamContext context{0, &state, nullptr, nullptr, nullptr};
    const FSEventStreamRef stream = FSEventStreamCreate(
        kCFAllocatorDefault, &fsevents_callback, &context, paths, kFSEventStreamEventIdSinceNow,
        kFSEventsLatency, kFSEventStreamCreateFlagFileEvents | kFSEventStreamCreateFlagWatchRoot);
    CFRelease(paths);
    if (stream == nullptr) {
        throw Error("FSEvents 스트림을 생성하지 못했습니다: " + root_prefix);
    }

    const dispatch_queue_t queue = dispatch_queue_create("rewindfs.watch", DISPATCH_QUEUE_SERIAL);
    if (queue == nullptr) {
        FSEventStreamInvalidate(stream);
        FSEventStreamRelease(stream);
        throw Error("감시 큐를 생성하지 못했습니다");
    }

    FSEventStreamSetDispatchQueue(stream, queue);
    if (!FSEventStreamStart(stream)) {
        FSEventStreamInvalidate(stream);
        FSEventStreamRelease(stream);
        dispatch_release(queue);
        throw Error("FSEvents 스트림을 시작하지 못했습니다: " + root_prefix);
    }

    WatchState* state_ptr = &state;
    const dispatch_source_t timer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, queue);
    if (timer == nullptr) {
        dispatch_sync(queue, ^{
            FSEventStreamStop(stream);
            FSEventStreamInvalidate(stream);
        });
        FSEventStreamRelease(stream);
        dispatch_release(queue);
        throw Error("감시 타이머를 생성하지 못했습니다");
    }
    dispatch_source_set_timer(timer, dispatch_time(DISPATCH_TIME_NOW, 0), kTimerIntervalNs, kTimerLeewayNs);
    dispatch_source_set_event_handler(timer, ^{
        on_timer(*state_ptr);
    });
    dispatch_resume(timer);

    notice("watching " + root_prefix + " (debounce=" + std::to_string(state.debounce_ms) +
           "ms, max-wait=" + std::to_string(state.max_wait_ms) + "ms)");

    int signo = 0;
    while (::sigwait(&wait_set, &signo) != 0) {
    }

    // FSEvents 스트림의 정지/무효화는 스케줄된 큐에서 수행해야 한다. 진행 중인
    // 스냅샷이 있으면 끝날 때까지 기다린 뒤 정리한다.
    dispatch_sync(queue, ^{
        FSEventStreamStop(stream);
        FSEventStreamInvalidate(stream);
        dispatch_source_cancel(timer);
    });
    FSEventStreamRelease(stream);
    dispatch_release(timer);
    dispatch_release(queue);
    return 0;
}

}  // namespace rewindfs::watch
