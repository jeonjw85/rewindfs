#include <doctest/doctest.h>
#include <chrono>
#include <rewind/diff.hpp>
#include <rewind/store.hpp>
#include <rewind/fsops.hpp>
#include <nlohmann/json.hpp>
#include "helpers.hpp"

#include <fstream>

using namespace rewindfs; using namespace rewindfs::diff; namespace fs = std::filesystem;

static void wr(const fs::path& p, const std::string& s) { fs::create_directories(p.parent_path()); std::ofstream(p) << s; }
static void set_mtime(const fs::path& p, std::filesystem::file_time_type t) {
    std::error_code ec; fs::last_write_time(p, t, ec); REQUIRE_FALSE(ec);
}

TEST_CASE("diff_trees classifies A/M/D, symlinks, kind changes, fast path") {
    TempDir t; fs::path a = t.path / "a", b = t.path / "b";
    wr(a / "same.txt", "abc"); wr(b / "same.txt", "abc");
    const auto old_time = std::filesystem::file_time_type(std::chrono::seconds(1700000000));
    set_mtime(a / "same.txt", old_time); set_mtime(b / "same.txt", old_time);
    wr(a / "touched.txt", "abc"); wr(b / "touched.txt", "abc");     // mtime 다름, 내용 같음 -> 무시
    set_mtime(a / "touched.txt", old_time);
    wr(a / "mod.txt", "abc"); wr(b / "mod.txt", "abcde");
    wr(a / "del.txt", "x"); wr(b / "add.txt", "y");
    fs::create_symlink("one", a / "link"); fs::create_symlink("two", b / "link");
    wr(a / "kind", "file"); fs::create_directories(b / "kind"); wr(b / "kind" / "inner.txt", "z");
    fs::create_directories(a / "empty");                            // 빈 디렉터리 추가는 보고하지 않음
    auto e = diff_trees(a, b, IgnoreRules::empty());
    REQUIRE(e.size() == 6);
    CHECK(e[0].status == 'A'); CHECK(e[0].path == "add.txt");
    CHECK_FALSE(e[0].size_before.has_value()); CHECK_FALSE(e[0].size_after.has_value());
    CHECK(e[1].status == 'D'); CHECK(e[1].path == "del.txt");
    CHECK_FALSE(e[1].size_before.has_value()); CHECK_FALSE(e[1].size_after.has_value());
    CHECK(e[2].status == 'M'); CHECK(e[2].path == "kind"); CHECK(e[2].kind_change);
    CHECK_FALSE(e[2].size_before.has_value()); CHECK_FALSE(e[2].size_after.has_value());
    CHECK(e[3].status == 'A'); CHECK(e[3].path == "kind/inner.txt");
    CHECK(e[4].status == 'M'); CHECK(e[4].path == "link"); CHECK(e[4].kind_change == false); CHECK_FALSE(e[4].size_before.has_value());
    CHECK(e[5].status == 'M'); CHECK(e[5].path == "mod.txt"); CHECK(e[5].size_before == 3); CHECK(e[5].size_after == 5);
    CHECK(format_human(e) ==
          "A add.txt\n"
          "D del.txt\n"
          "M kind (kind change)\n"
          "A kind/inner.txt\n"
          "M link\n"
          "M mod.txt (3 → 5 bytes)\n");
    auto s = summarize(e);
    CHECK(s.added == 2); CHECK(s.modified == 3); CHECK(s.removed == 1);

    wr(a / "size.txt", "abc"); wr(b / "size.txt", "abcdef");
    auto e2 = diff_trees(a, b, IgnoreRules::parse_lines({"add.txt", "del.txt", "link", "kind/", "empty/"}));
    // kind/ 제외 시 kind(파일→디렉터리) 비교는 유지되지만 하위는 스킵됨; 여기선 mod/size만 확인
    bool saw_mod = false, saw_size = false;
    for (auto& x : e2) { if (x.path == "mod.txt") { saw_mod = true; CHECK(x.size_before == 3); CHECK(x.size_after == 5); }
                         if (x.path == "size.txt") { saw_size = true; CHECK(x.size_before == 3); CHECK(x.size_after == 6); } }
    CHECK(saw_mod); CHECK(saw_size);
    CHECK(summarize(e2).modified >= 2);
}

TEST_CASE("diff_trees skips ignored paths and .rewind; formats output") {
    TempDir t; fs::path a = t.path / "a", b = t.path / "b";
    wr(a / "ign/x.txt", "1"); wr(b / "ign/x.txt", "22"); wr(b / "ign/y.txt", "new");
    wr(b / ".rewind/snapshots/x/meta.json", "{}");
    wr(a / "with space.txt", "1"); wr(b / "with space.txt", "22");
    wr(a / "한글.txt", "1");
    auto rules = IgnoreRules::parse_lines({"ign/"});
    auto e = diff_trees(a, b, rules);
    REQUIRE(e.size() == 2);
    CHECK(e[0].path == "with space.txt");
    CHECK(e[1].path == "한글.txt"); CHECK(e[1].status == 'D');
    CHECK(format_human(e) == "M with space.txt (1 → 2 bytes)\nD 한글.txt\n");
    auto j = nlohmann::json::parse(format_json(e));
    REQUIRE(j.is_array()); CHECK(j.size() == 2); CHECK(j[0]["path"] == "with space.txt"); CHECK(j[0]["status"] == "M");
    CHECK(j[0]["kind_change"] == false);
}

TEST_CASE("diff_snapshots resolves pins/current and applies union of excludes") {
    TempDir t; wr(t.path / "a.txt", "a"); wr(t.path / "big" / "x.bin", "xx");
    std::ofstream(t.path / ".rewindignore") << "big/\n";
    store::init_root(t.path, {});
    auto r = *store::find_root(t.path);
    auto s1 = store::create_snapshot(r, {.kind = SnapshotKind::Pin, .message = "s1", .pin = "p1"});
    { std::ofstream(r.path / ".rewindignore") << "# empty\n"; }          // big/ 이제 포함
    wr(r.path / "big" / "y.bin", "yy");
    auto s2 = store::create_snapshot(r, {.kind = SnapshotKind::Manual, .message = "s2"});
    wr(r.path / "a.txt", "changed");
    auto e = diff_snapshots(r, "p1", "current");                         // .rewindignore 변경도 엔트리로 나옴
    bool saw_a = false;
    for (auto& x : e) { CHECK(x.path.rfind("big/", 0) != 0); if (x.path == "a.txt") { saw_a = true; CHECK(x.status == 'M'); } }
    CHECK(saw_a);
    auto none_big = diff_snapshots(r, "p1", s2.id);                      // s1의 excluded에 big/ -> big/* 안 보임
    for (auto& x : none_big) CHECK(x.path.rfind("big/", 0) != 0);
    CHECK(none_big.size() == 1);                                         // .rewindignore만 다름
    CHECK_THROWS_WITH_AS(diff_snapshots(r, "nope", "current"),
                         doctest::Contains("스냅샷을 찾을 수 없습니다: nope"), Error);
}
