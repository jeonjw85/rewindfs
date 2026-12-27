#pragma once

#include <chrono>

#include <rewind/store.hpp>

namespace rewindfs::watch {

struct WatchOptions {
    int debounce_ms = -1;  // -1 = config 값 사용
    int max_wait_ms = -1;  // -1 = config 값 사용
};

struct DebounceState {
    bool dirty = false;
    std::chrono::steady_clock::time_point first_dirty{};
    std::chrono::steady_clock::time_point last_event{};
};

enum class WatchAction { Wait, Snapshot };

// dirty가 아니면 Wait. 마지막 이벤트로부터 debounce_ms 이상(등호 포함) 지났거나
// 첫 dirty로부터 max_wait_ms 이상 지났으면 Snapshot, 그 외 Wait.
WatchAction debounce_decide(const DebounceState& state, std::chrono::steady_clock::time_point now,
                            int debounce_ms, int max_wait_ms);

// SIGINT/SIGTERM이 올 때까지 FSEvents로 root를 감시하며 디바운스 후 auto 스냅샷을
// 만든다. 시작 시 스냅샷은 찍지 않는다. 모든 안내는 stderr로 출력하고, 정리를
// 마친 뒤 종료 코드 0을 반환한다.
int run_watch(const store::Root& root, const WatchOptions& opts);

}  // namespace rewindfs::watch
