#ifndef _WIN32
#include <doctest/doctest.h>
#include <rewind/store.hpp>
#include <rewind/ignore.hpp>
#include <rewind/fsops.hpp>
#include "helpers.hpp"
#include <fcntl.h>
#include <fstream>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
using namespace rewindfs; using namespace rewindfs::store; namespace fs = std::filesystem;

static Root make_root(const TempDir& t, const std::vector<std::pair<std::string,std::string>>& files = {{"a.txt","a"}}) {
    for (auto& [p, c] : files) { fs::create_directories((t.path / p).parent_path()); std::ofstream(t.path / p) << c; }
    init_root(t.path, {});                 // 실패하면 테스트 실패
    return *find_root(t.path);
}

TEST_CASE("init creates layout, config, ignore, init snapshot, gitignore") {
    TempDir t; fs::create_directories(t.path / ".git");
    { std::ofstream(t.path / "a.txt") << "a"; std::ofstream(t.path / "node_modules.txt") << "x"; }
    fs::create_directories(t.path / "node_modules"); { std::ofstream(t.path / "node_modules" / "x.js") << "x"; }
    { std::ofstream(t.path / ".gitignore") << "foo\n"; }
    auto res = init_root(t.path, {});
    Root r = *find_root(t.path);
    CHECK(res.file_count == 4);                        // a.txt + node_modules.txt + .gitignore + .rewindignore (node_modules/ 제외)
    CHECK(res.excluded == IgnoreRules::parse(default_rewindignore_text()).patterns());
    CHECK((fs::status(r.dot_rewind()).permissions() & fs::perms(0777)) == fs::perms(0700));
    auto cfg = load_config(r);
    CHECK(cfg.max_files == 200000);
    CHECK(fs::exists(r.path / ".rewindignore"));
    auto snaps = list_snapshots(r);
    REQUIRE(snaps.size() == 1); CHECK(snaps[0].kind == SnapshotKind::Init);
    CHECK(snaps[0].file_count == 4); CHECK(snaps[0].id == res.snapshot_id);
    CHECK_FALSE(fs::exists(r.snapshot_tree_dir(res.snapshot_id) / "node_modules"));
    CHECK(fsops::read_file(r.path / ".gitignore") == "foo\n.rewind/\n");
    CHECK_THROWS_WITH_AS(init_root(t.path, {}), doctest::Contains("이미 초기화된 폴더입니다"), Error);
    TempDir t2; { std::ofstream(t2.path / "a.txt") << "a"; }
    init_root(t2.path, InitOptions{.force=false, .no_gitignore=true});
    CHECK_FALSE(fs::exists(t2.path / ".gitignore"));
}

TEST_CASE("root discovery canonicalizes symlinked paths") {
    TempDir t; fs::create_directories(t.path / "real" / "sub");
    fs::create_symlink("real", t.path / "alias");
    std::ofstream(t.path / "real" / "a.txt") << "a";
    auto res = init_root(t.path / "alias" / ".", {});
    Root r = *find_root(t.path / "alias" / "sub");
    CHECK(r.path == fs::canonical(t.path / "real"));
    CHECK_FALSE(res.snapshot_id.empty());
    CHECK(res.snapshot_id == list_snapshots(r)[0].id);
    CHECK_THROWS_WITH_AS(resolve_root(fs::path("/nonexistent-xyz")), doctest::Contains(".rewind를 찾을 수 없습니다"), Error);
}

TEST_CASE("file limit helper and failing snapshot leaves nothing behind") {
    enforce_file_limit(5, 5, false);                       // 경계 허용
    enforce_file_limit(6, 5, true);
    CHECK_THROWS_WITH_AS(enforce_file_limit(6, 5, false), doctest::Contains("max_files"), Error);
    TempDir t;
    Root r = make_root(t, {{"a.txt","a"}, {"secret/skip/x.txt","x"}});
    { std::ofstream f(r.path / ".rewindignore"); f << "secret/skip/\n"; }
    chmod((r.path / "secret").c_str(), 0000);
    auto before = list_snapshots(r).size();
    CHECK_THROWS_AS(create_snapshot(r, CreateOptions{.kind = SnapshotKind::Manual, .message = "m"}), Error);
    CHECK(list_snapshots(r).size() == before);
    CHECK(fs::is_empty(r.tmp_dir()));                      // 잔여물 없음
    chmod((r.path / "secret").c_str(), 0755);
}

TEST_CASE("snapshots, pins, list ordering, meta update") {
    TempDir t;
    Root r = make_root(t);
    { std::ofstream(r.path / "a.txt") << "changed"; }
    auto s2 = create_snapshot(r, CreateOptions{.kind = SnapshotKind::Pin, .message = "pin it", .pin = "p1"});
    CHECK(list_snapshots(r)[0].id == s2.id);
    CHECK(list_snapshots(r)[0].pin == "p1");
    CHECK(find_snapshot(r, "p1")->id == s2.id);
    CHECK(resolve_snapshot_arg(r, "p1") == s2.id);
    CHECK(latest_id(r) == s2.id);
    CHECK_THROWS_WITH_AS(create_snapshot(r, {.kind = SnapshotKind::Pin, .message = "dup", .pin = "p1"}),
                         doctest::Contains("핀 이름이 이미 있습니다"), Error);
    auto s3 = create_snapshot(r, {.kind = SnapshotKind::Pin, .message = "moved", .pin = "p1", .pin_force = true});
    CHECK(find_snapshot(r, "p1")->id == s3.id);
    CHECK_FALSE(read_meta(r.snapshot_dir(s2.id))->pin.has_value());
    CHECK_THROWS_AS(create_snapshot(r, {.kind = SnapshotKind::Pin, .message = "bad", .pin = "a b"}), Error);
    CHECK(fsops::read_file(r.snapshot_tree_dir(s3.id) / "a.txt") == "changed");
    // 깨진 스냅샷 디렉터리는 목록에서 무시
    fs::create_directories(r.snapshots_dir() / "garbage"); { std::ofstream(r.snapshots_dir() / "garbage" / "junk") << "x"; }
    CHECK(list_snapshots(r).size() == 3);
    auto m = *find_snapshot(r, s3.id); m.message = "edited"; update_meta(r, m);
    CHECK(find_snapshot(r, s3.id)->message == "edited");
    CHECK_THROWS_WITH_AS(resolve_snapshot_arg(r, "missing"), doctest::Contains("스냅샷을 찾을 수 없습니다"), Error);
}

TEST_CASE("lock contention fails after timeout") {
    TempDir t; Root r = make_root(t);
    int pfd[2]; REQUIRE(pipe(pfd) == 0);
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open(r.lock_path().c_str(), O_RDWR | O_CREAT, 0600);
        if (flock(fd, LOCK_EX | LOCK_NB) != 0) _exit(3);
        if (write(pfd[1], "x", 1) != 1) _exit(4);
        pause(); _exit(0);
    }
    close(pfd[1]); char c; REQUIRE(read(pfd[0], &c, 1) == 1);
    CHECK_THROWS_WITH_AS(Lock(r, true, 200), doctest::Contains("다른 rewind 작업이 진행 중입니다 (lock: "), Error);
    kill(pid, SIGKILL); waitpid(pid, nullptr, 0); close(pfd[0]);
    { Lock ok(r, true, 200); }
}

static Meta mk(int64_t ts, std::optional<std::string> pin = std::nullopt) {
    Meta m; m.id = format_utc_compact(ts) + "-aaaa"; m.created_at = format_iso8601_ms(ts, 0); m.pin = pin; return m;
}
static std::vector<std::string> del_ids(const std::vector<Meta>& snaps, RetentionConfig cfg, int64_t now) {
    return select_for_deletion(snaps, cfg, now);
}

TEST_CASE("retention: recent N, hourly, daily buckets, pins, boundaries") {
    const int64_t H = 3600, D = 86400, now = 1999998000;   // 3600의 배수로 고정
    RetentionConfig c; c.keep_recent = 3; c.keep_hourly_hours = 24; c.keep_daily_days = 7;
    // 같은 시간 버킷 10개 -> 최신 3개만 보존
    std::vector<Meta> same; for (int i = 0; i < 10; ++i) same.push_back(mk(now - i));
    CHECK(del_ids(same, c, now).size() == 7);
    // 시간 버킷: now-1h, now-2h 버킷(now-2h, now-2h+600) -> 2h 버킷의 최신인 now-2h+600만 보존
    // (now가 정각이므로 now-2h-600은 직전 시간 버킷이 된다 -> 같은 버킷이 되도록 +600 사용)
    std::vector<Meta> hrs = {mk(now), mk(now - H), mk(now - 2*H + 600), mk(now - 2*H)};
    RetentionConfig c1; c1.keep_recent = 1;
    auto d = del_ids(hrs, c1, now); CHECK(d == std::vector<std::string>{mk(now - 2*H).id});
    // 일 버킷(24h 초과): now-25h, now-49h, now-49h-60 -> 마지막만 삭제
    std::vector<Meta> days = {mk(now), mk(now - 25*H), mk(now - 49*H), mk(now - 49*H - 60)};
    CHECK(del_ids(days, c1, now) == std::vector<std::string>{mk(now - 49*H - 60).id});
    // 창 경계: 정확히 24h 전은 hourly 창(새 hour 버킷이라 보존). 1초 더 오래된 것은 daily 창이지만
    // 같은 day 버킷의 대표(now-24h)가 이미 seen이므로 삭제. 정확히 7일 전 보존, 1초 더 오래되면 삭제
    std::vector<Meta> b1 = {mk(now), mk(now - 24*H), mk(now - 24*H - 1)};
    CHECK(del_ids(b1, c1, now) == std::vector<std::string>{mk(now - 24*H - 1).id});
    std::vector<Meta> b2 = {mk(now), mk(now - 7*D), mk(now - 7*D - 1)};
    CHECK(del_ids(b2, c1, now) == std::vector<std::string>{mk(now - 7*D - 1).id});
    // 핀은 오래돼도 보존
    std::vector<Meta> pins = {mk(now), mk(now - 30*D, "keep")};
    CHECK(del_ids(pins, c1, now).empty());
}

TEST_CASE("gc deletes by retention, cleans incomplete and tmp, honors dry-run") {
    TempDir t; Root r = make_root(t);
    { std::ofstream(r.config_path()) << R"({"schema":1,"max_files":200000,"watch":{"debounce_ms":2000,"max_wait_ms":30000},"retention":{"keep_recent":2,"keep_hourly_hours":0,"keep_daily_days":0},"auto_gc":false})"; }
    for (int i = 0; i < 3; ++i) create_snapshot(r, {.kind = SnapshotKind::Manual, .message = "m"});   // init 1 + 3 = 4개
    fs::create_directories(r.snapshots_dir() / "zzz-broken"); { std::ofstream(r.snapshots_dir() / "zzz-broken" / "junk") << "x"; }
    fs::create_directories(r.tmp_dir() / "leftover"); { std::ofstream(r.tmp_dir() / "leftover" / "junk") << "x"; }
    auto dry = run_gc(r, {.dry_run = true});
    CHECK(dry.deleted.size() == 2); CHECK(dry.removed_incomplete == 1); CHECK(dry.removed_tmp >= 1);
    CHECK(list_snapshots(r).size() == 4); CHECK(fs::exists(r.tmp_dir() / "leftover"));
    auto res = run_gc(r, {});
    CHECK(res.deleted.size() == 2); CHECK(res.kept == 2);
    CHECK(list_snapshots(r).size() == 2);
    CHECK_FALSE(fs::exists(r.snapshots_dir() / "zzz-broken")); CHECK(fs::is_empty(r.tmp_dir()));
}

TEST_CASE("auto_gc prunes after snapshot; forget rules") {
    TempDir t; Root r = make_root(t);
    { std::ofstream(r.config_path()) << R"({"schema":1,"max_files":200000,"watch":{"debounce_ms":2000,"max_wait_ms":30000},"retention":{"keep_recent":2,"keep_hourly_hours":0,"keep_daily_days":0},"auto_gc":true})"; }
    for (int i = 0; i < 4; ++i) create_snapshot(r, {.kind = SnapshotKind::Manual, .message = "m"});
    CHECK(list_snapshots(r).size() == 2);
    auto pin = create_snapshot(r, {.kind = SnapshotKind::Pin, .message = "p", .pin = "keepme"});
    CHECK_THROWS_WITH_AS(forget_snapshot(r, pin.id), doctest::Contains("핀 스냅샷은 핀 이름으로만 삭제할 수 있습니다"), Error);
    auto f = forget_snapshot(r, "keepme");
    CHECK(f.was_pin); CHECK(f.deleted_id == pin.id);
    CHECK_FALSE(fs::exists(r.snapshot_dir(pin.id)));
    CHECK_THROWS_WITH_AS(forget_snapshot(r, "nope"), doctest::Contains("스냅샷을 찾을 수 없습니다"), Error);
}
#endif  // !_WIN32
