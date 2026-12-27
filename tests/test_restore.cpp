#include <doctest/doctest.h>
#include <nlohmann/json.hpp>
#include <rewind/store.hpp>
#include <rewind/fsops.hpp>
#include <fstream>
#include "helpers.hpp"
using namespace rewindfs; using namespace rewindfs::store; namespace fs = std::filesystem;

static Root seeded(const TempDir& t) {
    fs::create_directories(t.path / "src"); fs::create_directories(t.path / "node_modules");
    { std::ofstream(t.path / "a.txt") << "orig"; std::ofstream(t.path / "src" / "m.txt") << "m0";
      std::ofstream(t.path / "node_modules" / "x.js") << "nm0"; }
    init_root(t.path, {});
    return *find_root(t.path);
}

TEST_CASE("restore: deleted file, modified tree, excluded untouched, pre-restore recorded") {
    TempDir t; Root r = seeded(t);
    auto snap0 = latest_id(r);
    { std::ofstream(r.path / "a.txt") << "bad"; fs::remove(r.path / "src" / "m.txt");
      std::ofstream(r.path / "extra.txt") << "extra"; fs::create_directories(r.path / "extra_dir");
      std::ofstream(r.path / "extra_dir" / "y") << "y";
      std::ofstream(r.path / "node_modules" / "x.js") << "nm-changed"; }
    store::create_snapshot(r, {.kind = SnapshotKind::Manual, .message = "broken"});
    auto res = restore_snapshot(r, {.snapshot_id = snap0});
    CHECK(res.snapshot_id == snap0); REQUIRE(res.pre_restore_id.has_value());
    CHECK(fsops::read_file(r.path / "a.txt") == "orig");
    CHECK(fsops::read_file(r.path / "src" / "m.txt") == "m0");
    CHECK_FALSE(fs::exists(r.path / "extra.txt")); CHECK_FALSE(fs::exists(r.path / "extra_dir"));
    CHECK(fsops::read_file(r.path / "node_modules" / "x.js") == "nm-changed");   // 제외 경로 무변경
    auto pre = *find_snapshot(r, *res.pre_restore_id);
    CHECK(pre.kind == SnapshotKind::PreRestore);
    CHECK(pre.message == "before restore to " + snap0);
    CHECK(fsops::read_file(r.snapshot_tree_dir(*res.pre_restore_id) / "a.txt") == "bad");  // 백업 확인
    // 스냅샷 excluded 합집합 보호: init 때 node_modules 제외 -> 이후 ignore에서 빼도 복원이 지우지 않음
    { std::ofstream f(r.path / ".rewindignore"); f << ""; }
    std::ofstream(r.path / "node_modules" / "new.txt") << "new";
    restore_snapshot(r, {.snapshot_id = snap0});
    CHECK(fsops::read_file(r.path / "node_modules" / "new.txt") == "new");
}

TEST_CASE("restore --path file/dir and odd names; undo via CLI; dry-run no-op") {
    TempDir t; Root r = seeded(t);
    { std::ofstream(r.path / "src" / "m.txt") << "m1";
      std::ofstream(r.path / "with space.txt") << "s0"; fs::remove(r.path / "a.txt"); }
    auto snap = store::create_snapshot(r, {.kind = SnapshotKind::Manual, .message = "v1"});
    { std::ofstream(r.path / "src" / "m.txt") << "m2"; std::ofstream(r.path / "src" / "new.txt") << "n";
      std::ofstream(r.path / "with space.txt") << "s2"; }
    auto res = restore_snapshot(r, {.snapshot_id = snap.id, .path = "src"});
    CHECK(fsops::read_file(r.path / "src" / "m.txt") == "m1");
    CHECK_FALSE(fs::exists(r.path / "src" / "new.txt"));
    restore_snapshot(r, {.snapshot_id = snap.id, .path = "with space.txt"});
    CHECK(fsops::read_file(r.path / "with space.txt") == "s0");
    CHECK_THROWS_WITH_AS(restore_snapshot(r, {.snapshot_id = snap.id, .path = "../x"}), doctest::Contains("--path"), Error);
    CHECK_THROWS_AS(restore_snapshot(r, {.snapshot_id = snap.id, .path = ".rewind/config.json"}), Error);
    CHECK_THROWS_WITH_AS(restore_snapshot(r, {.snapshot_id = snap.id, .path = "src/missing"}), doctest::Contains("스냅샷에 해당 경로가 없습니다"), Error);
    fs::create_directory_symlink(t.path, r.path / "escape");
    CHECK_THROWS_WITH_AS(restore_snapshot(r, {.snapshot_id = snap.id, .path = "escape/a.txt"}), doctest::Contains("심링크를 통과하는 경로"), Error);
    // CLI undo 토글 + dry-run
    auto u1 = run_cli({"undo"}, t.path); CHECK(u1.exit_code == 0); CHECK(u1.out.find("restored ") != std::string::npos);
    auto before = fsops::read_file(r.path / "with space.txt");
    auto snaps_before = nlohmann::json::parse(run_cli({"log", "--json", "-n", "100"}, t.path).out).size();
    auto dry = run_cli({"restore", "--last", "--dry-run"}, t.path);
    CHECK(dry.exit_code == 0); CHECK(dry.out.find(" added, ") != std::string::npos);
    CHECK(fsops::read_file(r.path / "with space.txt") == before);
    CHECK(nlohmann::json::parse(run_cli({"log", "--json", "-n", "100"}, t.path).out).size() == snaps_before); // dry-run은 pre-restore도 안 만듦
    auto u2 = run_cli({"undo"}, t.path); CHECK(u2.exit_code == 0);                   // 토글
    CHECK(fsops::read_file(r.path / "with space.txt") != before);
}

TEST_CASE("crash during restore is recoverable via pre-restore snapshot") {
    TempDir t; Root r = seeded(t);
    auto snap = latest_id(r);
    { std::ofstream(r.path / "a.txt") << "broken"; std::ofstream(r.path / "extra.txt") << "e"; }
    // after_pre_restore: 트리 무변경, exit 137
    auto c1 = run_cli({"restore", snap}, t.path, {{"REWIND_TEST_CRASH_AT", "after_pre_restore"}});
    CHECK(c1.exit_code == 137); CHECK(fsops::read_file(r.path / "a.txt") == "broken");
    // mid_swap:1 -> 첫 엔트리만 스왑된 부분 상태, 이어서 pre-restore로 완전 복구
    { std::ofstream(r.path / "src" / "m.txt") << "m1"; }
    auto c2 = run_cli({"restore", snap}, t.path, {{"REWIND_TEST_CRASH_AT", "mid_swap:1"}});
    CHECK(c2.exit_code == 137);
    auto j = nlohmann::json::parse(run_cli({"log", "--json"}, t.path).out);
    std::string pre_id; for (auto& m : j) if (m["kind"] == "pre-restore") { pre_id = m["id"]; break; }
    REQUIRE_FALSE(pre_id.empty());
    auto rec = run_cli({"restore", pre_id}, t.path);
    CHECK(rec.exit_code == 0);
    // 크래시 직전의 "broken" 상태로 돌아왔는지는 pre-restore 내용 기준으로 확인
    CHECK(fs::exists(r.path / "extra.txt"));
    CHECK(run_cli({"gc"}, t.path).exit_code == 0);
    CHECK(fs::is_empty(r.tmp_dir()));
}

TEST_CASE("full restore preserves nested excluded paths; --path rejects snapshot symlink ancestors") {
    TempDir t;
    fs::create_directories(t.path / "packages" / "p1" / "node_modules");
    // Patterns are root-anchored, so the live-only directory's excluded entry needs its own line.
    { std::ofstream(t.path / ".rewindignore") << "packages/p1/node_modules/\nnewpkg/node_modules/\n"; }
    { std::ofstream(t.path / "packages" / "p1" / "src.js") << "v0";
      std::ofstream(t.path / "packages" / "p1" / "node_modules" / "x.js") << "nm0";
      std::ofstream(t.path / "a.txt") << "a0"; }
    store::init_root(t.path, {});
    Root r = *store::find_root(t.path);
    auto s0 = latest_id(r);
    { std::ofstream(r.path / "a.txt") << "a1";
      std::ofstream(r.path / "packages" / "p1" / "src.js") << "bad";
      std::ofstream(r.path / "packages" / "p1" / "node_modules" / "x.js") << "nm1";
      std::ofstream(r.path / "packages" / "p1" / "node_modules" / "new.js") << "new";
      fs::create_directories(r.path / "newpkg" / "node_modules");
      std::ofstream(r.path / "newpkg" / "other.txt") << "o";
      std::ofstream(r.path / "newpkg" / "node_modules" / "y.js") << "y"; }
    restore_snapshot(r, {.snapshot_id = s0});
    CHECK(fsops::read_file(r.path / "a.txt") == "a0");
    CHECK(fsops::read_file(r.path / "packages" / "p1" / "src.js") == "v0");
    CHECK(fsops::read_file(r.path / "packages" / "p1" / "node_modules" / "x.js") == "nm1");   // 중첩 제외 경로 보존
    CHECK(fsops::read_file(r.path / "packages" / "p1" / "node_modules" / "new.js") == "new");
    CHECK(fsops::read_file(r.path / "newpkg" / "node_modules" / "y.js") == "y");             // live-only 디렉터리 안 제외 항목 보존
    CHECK_FALSE(fs::exists(r.path / "newpkg" / "other.txt"));                                // 같은 디렉터리의 비제외 항목은 삭제
    TempDir outside; { std::ofstream(outside.path / "secret.txt") << "s"; }
    fs::create_directory_symlink(outside.path, r.path / "lnk");
    auto with_link = store::create_snapshot(r, {.kind = SnapshotKind::Manual, .message = "lnk"});
    fs::remove(r.path / "lnk"); fs::create_directories(r.path / "lnk");
    { std::ofstream(r.path / "lnk" / "local.txt") << "l"; }
    CHECK_THROWS_WITH_AS(restore_snapshot(r, {.snapshot_id = with_link.id, .path = "lnk/secret.txt"}),
                         doctest::Contains("심링크를 통과하는 경로"), Error);
    CHECK_FALSE(fs::exists(r.path / "lnk" / "secret.txt"));   // 스냅샷 밖 파일이 복원되지 않음
    restore_snapshot(r, {.snapshot_id = with_link.id, .path = "lnk"});   // 마지막 컴포넌트가 심링크인 것은 허용
    CHECK(fs::is_symlink(r.path / "lnk"));
}

TEST_CASE("restore overlay conflict aborts before swap and leaves live untouched") {
    TempDir t;
    fs::create_directories(t.path / "packages");
    { std::ofstream(t.path / "packages" / "x") << "file-in-snapshot"; std::ofstream(t.path / "a.txt") << "a0";
      std::ofstream(t.path / ".rewindignore") << ""; }
    store::init_root(t.path, {});
    Root r = *store::find_root(t.path);
    auto s0 = latest_id(r);
    { std::ofstream(r.path / "a.txt") << "a1";
      fs::remove(r.path / "packages" / "x");
      fs::create_directories(r.path / "packages" / "x" / "node_modules");
      std::ofstream(r.path / "packages" / "x" / "node_modules" / "y.js") << "keep";
      std::ofstream(r.path / ".rewindignore") << "packages/x/node_modules/\n"; }
    CHECK_THROWS_WITH_AS(restore_snapshot(r, {.snapshot_id = s0}),
                         doctest::Contains("제외 경로를 보존할 수 없습니다 — 경로 충돌"), Error);
    CHECK(fsops::read_file(r.path / "packages" / "x" / "node_modules" / "y.js") == "keep");
    CHECK(fsops::read_file(r.path / "a.txt") == "a1");  // 스왑 전 중단: live 무변경
}

TEST_CASE("restore defers trash deletion to gc") {
    TempDir t; Root r = seeded(t);
    auto snap = latest_id(r);
    { std::ofstream(r.path / "a.txt") << "changed"; }
    restore_snapshot(r, {.snapshot_id = snap});
    CHECK(fsops::read_file(r.path / "a.txt") == "orig");
    REQUIRE_FALSE(fs::is_empty(r.tmp_dir()));  // trash는 삭제하지 않고 남긴다
    bool has_trash = false;
    for (const auto& entry : fs::directory_iterator(r.tmp_dir())) {
        if (entry.is_directory() && entry.path().filename().string().starts_with("trash-")) {
            has_trash = true;
        }
    }
    CHECK(has_trash);
    run_gc(r, {});
    CHECK(fs::is_empty(r.tmp_dir()));  // gc가 tmp/*를 정리
}

TEST_CASE("restore matches case-variant live names on case-insensitive volumes") {
    TempDir t;
    { std::ofstream(t.path / "Report.txt") << "v0"; }
    const bool case_insensitive = fs::exists(t.path / "report.txt");
    if (!case_insensitive) {
        return;  // case-sensitive volume: both spellings are distinct files
    }
    store::init_root(t.path, {});
    Root r = *store::find_root(t.path);
    auto snap = store::create_snapshot(r, {.kind = SnapshotKind::Manual, .message = "v1"});
    fs::remove(r.path / "Report.txt");
    { std::ofstream(r.path / "report.txt") << "bad"; }
    restore_snapshot(r, {.snapshot_id = snap.id});
    int files = 0;
    bool saw_report = false;
    for (const auto& entry : fs::directory_iterator(r.path)) {
        const std::string name = entry.path().filename().string();
        if (name == ".rewind" || name == ".rewindignore") {
            continue;
        }
        ++files;
        if (name == "Report.txt") {
            saw_report = true;
        }
    }
    CHECK(files == 1);
    CHECK(saw_report);
    CHECK(fsops::read_file(r.path / "Report.txt") == "v0");
}
