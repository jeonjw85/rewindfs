#include <doctest/doctest.h>
#include <nlohmann/json.hpp>
#ifdef __APPLE__
#include <CoreServices/CoreServices.h>
#endif
#include <rewind/watch.hpp>
#include <rewind/store.hpp>
#include <fstream>
#ifndef _WIN32
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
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

#ifdef __APPLE__
TEST_CASE("is_ignorable_clone_event watermark predicate") {
    CHECK(is_ignorable_clone_event(kFSEventStreamEventFlagItemCloned, 5, 10) == true);
    CHECK(is_ignorable_clone_event(kFSEventStreamEventFlagItemCloned, 11, 10) == false);
    CHECK(is_ignorable_clone_event(kFSEventStreamEventFlagItemCloned | kFSEventStreamEventFlagItemModified, 5,
                                   10) == true);
    CHECK(is_ignorable_clone_event(kFSEventStreamEventFlagItemModified, 5, 10) == false);
    CHECK(is_ignorable_clone_event(0, 0, 0) == false);
    // watermark 이후의 ItemCloned(사용자 cp -c 목적지/편집)과 경계값은 유지된다.
    CHECK(is_ignorable_clone_event(kFSEventStreamEventFlagItemCloned, 10, 10) == true);
    CHECK(is_ignorable_clone_event(kFSEventStreamEventFlagItemCloned | kFSEventStreamEventFlagItemCreated, 11,
                                   10) == false);
}

// 셸을 거치지 않고 /bin/cp -c (clonefile)를 실행한다.
static void run_copy_clone(const fs::path& src, const fs::path& dst) {
    const pid_t pid = ::fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        ::execl("/bin/cp", "cp", "-c", src.c_str(), dst.c_str(), static_cast<char*>(nullptr));
        ::_exit(127);
    }
    int status = 0;
    REQUIRE(::waitpid(pid, &status, 0) == pid);
    REQUIRE(WIFEXITED(status));
    REQUIRE(WEXITSTATUS(status) == 0);
}
#endif  // __APPLE__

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

    // A newly created subdirectory is watched too: a later write inside it must trigger a snapshot.
    fs::create_directories(t.path / "newdir");
    wait_until([&] { return auto_ids(t.path).size() > n1; }, 5000);
    REQUIRE(auto_ids(t.path).size() > n1);
    n1 = auto_ids(t.path).size();
    { std::ofstream(t.path / "newdir" / "x.txt") << "x"; }
    wait_until([&] { return auto_ids(t.path).size() > n1; }, 5000);
    auto ids_newdir = auto_ids(t.path);
    REQUIRE(ids_newdir.size() > n1);
    CHECK(fs::exists(t.path / ".rewind" / "snapshots" / ids_newdir[0] / "tree" / "newdir" / "x.txt"));
    // Let any trailing platform events (e.g. metadata updates after close) settle,
    // then use the settled snapshot count as the baseline for the next phase.
    sleep_ms(800); pump(proc);
    n1 = auto_ids(t.path).size();

#ifdef __APPLE__
    // 사용자 cp -c (clonefile)는 watermark 이후 id의 ItemCloned 이벤트로 감지되어야 한다.
    run_copy_clone(t.path / "a.txt", t.path / "a-clone.txt");
    wait_until([&] { return auto_ids(t.path).size() > n1; }, 5000);
    auto ids_after_clone = auto_ids(t.path);
    CHECK(ids_after_clone.size() == n1 + 1);
    if (!ids_after_clone.empty()) {
        CHECK(fs::exists(t.path / ".rewind" / "snapshots" / ids_after_clone[0] / "tree" / "a-clone.txt"));
    }
    size_t n2 = auto_ids(t.path).size();
    sleep_ms(800); pump(proc); CHECK(auto_ids(t.path).size() == n2);             // 클론 감지 스냅샷 후 자기 트리거 없음

    // 이미 클론된 파일에 대한 일반 쓰기(ItemCloned + id > watermark)도 감지되어야 한다.
    { std::ofstream(t.path / "a-clone.txt") << "edited"; }
    wait_until([&] { return auto_ids(t.path).size() > n2; }, 5000);
    CHECK(auto_ids(t.path).size() > n2);
    size_t n3 = auto_ids(t.path).size();
    sleep_ms(800); pump(proc); CHECK(auto_ids(t.path).size() == n3);             // 편집 감지 스냅샷 후 자기 트리거 없음
#else
    size_t n3 = n1;
#endif

    auto prev = auto_ids(t.path)[0];
    { std::ofstream(t.path / "b.txt") << "b1"; } fs::remove(t.path / "a.txt");
    wait_until([&] { return auto_ids(t.path).size() > n3; }, 5000);
    wait_until([&] { pump(proc); return proc.err.find("hint:") != std::string::npos; }, 5000);
    CHECK(proc.err.find(prev) != std::string::npos);                               // 삭제 힌트가 직전 스냅샷 id 안내
    stop_cli(proc);
    CHECK(wait_exit(proc, 3000)); CHECK(proc.exit_code == 0);
    if (!proc.exited) {
#ifdef _WIN32
        if (proc.process != nullptr) TerminateProcess(proc.process, 1);
#else
        kill(static_cast<pid_t>(proc.pid), SIGKILL);
#endif
        wait_exit(proc, 1000);
    }
    pump(proc);
}

#ifdef __linux__
TEST_CASE("linux watch exits with an error when the watched root is moved") {
    TempDir t; { std::ofstream(t.path / "a.txt") << "a"; }
    init_root(t.path, {});
    const fs::path moved = fs::path(t.path.string() + "-moved");
    auto proc = spawn_cli({"--root", t.path.string(), "watch", "--debounce", "100", "--max-wait", "400"}, t.path);
    wait_until([&] { pump(proc); return proc.err.find("watching ") != std::string::npos; }, 5000);
    std::error_code ec;
    fs::rename(t.path, moved, ec);
    REQUIRE_FALSE(ec);
    CHECK(wait_exit(proc, 3000));
    if (!proc.exited) {
        stop_cli(proc);
        wait_exit(proc, 1000);
    }
    pump(proc);
    CHECK(proc.exit_code == 1);
    CHECK(proc.err.find("감시 경로가 삭제되거나 이동되었습니다") != std::string::npos);
    fs::remove_all(moved, ec);
}
#endif
