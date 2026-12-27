#include <doctest/doctest.h>
#include <nlohmann/json.hpp>
#include <rewind/watch.hpp>
#include <rewind/store.hpp>
#include <fstream>
#include <signal.h>
#include "helpers.hpp"
using namespace rewindfs; using namespace rewindfs::watch; using namespace rewindfs::store; namespace fs = std::filesystem;

TEST_CASE("debounce_decide pure state machine") {
    using namespace std::chrono; auto t0 = steady_clock::time_point{seconds(100)};
    DebounceState s;
    CHECK(debounce_decide(s, t0, 2000, 30000) == WatchAction::Wait);               // not dirty
    s.dirty = true; s.first_dirty = t0; s.last_event = t0;
    CHECK(debounce_decide(s, t0 + milliseconds(1999), 2000, 30000) == WatchAction::Wait);
    CHECK(debounce_decide(s, t0 + milliseconds(2000), 2000, 30000) == WatchAction::Snapshot);
    // 원 브리프 수치(1900/25000)는 명세(now-last_event >= debounce → Snapshot)와
    // 모순되어(4500 >= 2000) max_wait/직전 Wait 분기를 검증하지 못한다. 마지막
    // 이벤트가 디바운스 창 안에 있도록 값을 바로잡았다.
    s.last_event = t0 + milliseconds(29000);                                     // 이벤트가 계속 와도 max_wait 도달 시
    CHECK(debounce_decide(s, t0 + milliseconds(30000), 2000, 30000) == WatchAction::Snapshot);
    s.last_event = t0 + milliseconds(28000);
    CHECK(debounce_decide(s, t0 + milliseconds(29500), 2000, 30000) == WatchAction::Wait);
}

static std::vector<std::string> auto_ids(const fs::path& root) {
    std::vector<std::string> r;
    auto j = nlohmann::json::parse(run_cli({"log", "--json", "-n", "100"}, root).out);
    for (auto& m : j) if (m["kind"] == "auto") r.push_back(m["id"]);
    return r;
}

TEST_CASE("watch snapshots on change, ignores excluded and .rewind, emits deletion hint") {
    TempDir t; { std::ofstream(t.path / "a.txt") << "a"; }
    init_root(t.path, {}); fs::create_directories(t.path / "node_modules");
    auto proc = spawn_cli({"--root", t.path.string(), "watch", "--debounce", "100", "--max-wait", "400"}, t.path);
    wait_until([&] { pump(proc); return proc.err.find("watching ") != std::string::npos; }, 5000);
    CHECK(proc.err.find("(debounce=100ms, max-wait=400ms)") != std::string::npos);
    { std::ofstream(t.path / "a.txt") << "a2"; }
    wait_until([&] { return auto_ids(t.path).size() >= 1; }, 5000);
    CHECK(auto_ids(t.path).size() >= 1);
    size_t n1 = auto_ids(t.path).size();
    sleep_ms(800); pump(proc); CHECK(auto_ids(t.path).size() == n1);             // .rewind 쓰기로 인한 자기 트리거 없음
    { std::ofstream(t.path / "node_modules" / "x.js") << "x"; }
    sleep_ms(800); pump(proc); CHECK(auto_ids(t.path).size() == n1);             // 제외 경로 무시
    auto prev = auto_ids(t.path)[0];
    { std::ofstream(t.path / "b.txt") << "b1"; } fs::remove(t.path / "a.txt");
    wait_until([&] { return auto_ids(t.path).size() > n1; }, 5000);
    wait_until([&] { pump(proc); return proc.err.find("hint:") != std::string::npos; }, 5000);
    CHECK(proc.err.find(prev) != std::string::npos);                               // 삭제 힌트가 직전 스냅샷 id 안내
    kill(proc.pid, SIGTERM);
    CHECK(wait_exit(proc, 3000)); CHECK(proc.exit_code == 0);
    if (!proc.exited) { kill(proc.pid, SIGKILL); wait_exit(proc, 1000); }
    pump(proc);
}
