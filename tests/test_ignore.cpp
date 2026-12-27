#include <doctest/doctest.h>
#include <rewind/ignore.hpp>
using namespace rewindfs;

TEST_CASE("parse normalizes and matches anchored paths") {
    auto r = IgnoreRules::parse("# comment\n\n./node_modules/\n/dist\n");
    CHECK(r.patterns() == std::vector<std::string>{"node_modules/", "dist"});
    CHECK(r.is_excluded("node_modules", true));
    CHECK_FALSE(r.is_excluded("node_modules", false));          // dir_only
    CHECK(r.is_excluded("node_modules/a/b.js", false));          // 조상 매칭
    CHECK(r.is_excluded("dist", false));                         // trailing slash 없음 -> 모든 타입
    CHECK_FALSE(r.is_excluded("src/node_modules", true));        // anchored
    CHECK(r.is_excluded(".rewind", true));                       // 하드코딩
    CHECK(r.is_excluded(".rewind/snapshots/x", false));          // 하드코딩
    CHECK(r.is_excluded("dist/out.js", false));
    CHECK_FALSE(r.is_excluded("redist", false));
}

TEST_CASE("wildcards, literals, and invalid lines") {
    auto r = IgnoreRules::parse("packages/*/node_modules/\na?b\na[1].txt\n");
    CHECK(r.is_excluded("packages/p1/node_modules", true));
    CHECK_FALSE(r.is_excluded("packages/p1/node_modules", false));
    CHECK(r.is_excluded("packages/p1/node_modules/x/y.js", false));
    CHECK_FALSE(r.is_excluded("packages/p1/src", true));
    CHECK(r.is_excluded("a?b", false));  CHECK_FALSE(r.is_excluded("axb", false));   // ?는 리터럴
    CHECK(r.is_excluded("a[1].txt", false)); CHECK_FALSE(r.is_excluded("a1.txt", false));
    CHECK_THROWS_WITH_AS(IgnoreRules::parse("ok/\n../x\n"), doctest::Contains("2번째 줄"), Error);
    CHECK_THROWS_WITH_AS(IgnoreRules::parse("a/\nb/**\n"), doctest::Contains("2번째 줄"), Error);
    CHECK_THROWS_WITH_AS(IgnoreRules::parse("!x\n"), doctest::Contains("1번째 줄"), Error);
}

TEST_CASE("may_contain_excluded and is_under_excluded boundaries") {
    auto r = IgnoreRules::parse("node_modules/\npackages/*/node_modules/\n*.log\n");
    CHECK(r.may_contain_excluded(""));
    CHECK_FALSE(r.may_contain_excluded("src"));
    CHECK(r.may_contain_excluded("packages"));
    CHECK(r.may_contain_excluded("packages/a"));
    CHECK_FALSE(r.may_contain_excluded("packages/a/src"));
    CHECK_FALSE(r.may_contain_excluded("packages/a/node_modules"));
    CHECK(IgnoreRules::empty().may_contain_excluded("") == false);
    CHECK(r.is_under_excluded("packages/a/node_modules/x.js"));
    CHECK_FALSE(r.is_under_excluded("packages/a/src/x.js"));
    CHECK_FALSE(r.is_under_excluded("node_modules2/x"));
    auto logs = IgnoreRules::parse("*.log\n");
    CHECK_FALSE(logs.may_contain_excluded("src"));
    CHECK(logs.is_excluded("app.log", false)); CHECK_FALSE(logs.is_excluded("src/app.log", false));
}

TEST_CASE("default ignore text excludes the eight defaults") {
    auto r = IgnoreRules::parse(default_rewindignore_text());
    CHECK(r.patterns() == std::vector<std::string>{".git/", "node_modules/", "target/", "build/", "dist/", ".cache/", "__pycache__/", ".venv/"});
    for (auto p : r.patterns()) CHECK(r.is_excluded(p.substr(0, p.size() - 1), true));
    CHECK(r.may_contain_excluded(""));
}
