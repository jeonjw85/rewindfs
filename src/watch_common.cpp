// Platform-neutral debounce decision shared by the FSEvents (macOS) and
// ReadDirectoryChangesW (Windows) watcher backends.
#include <rewind/watch.hpp>

namespace rewindfs::watch {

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

}  // namespace rewindfs::watch
