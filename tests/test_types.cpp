#include <doctest/doctest.h>
#include <rewind/types.hpp>
#include <nlohmann/json.hpp>
using namespace rewindfs;

TEST_CASE("snapshot ids format, parse, monotonic") {
    std::mt19937_64 rng(42);
    auto id = generate_snapshot_id(86400, std::nullopt, rng);
    CHECK(id.size() == 21);
    auto p = parse_snapshot_id(id);
    REQUIRE(p.has_value());
    CHECK(p->unix_seconds == 86400);
    CHECK(p->suffix.size() == 4);
    for (char c : p->suffix) CHECK(((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')));
    auto later = generate_snapshot_id(86400, id, rng);        // 같은 초 -> +1초
    CHECK(parse_snapshot_id(later)->unix_seconds == 86401);
    auto bumped = generate_snapshot_id(80000, later, rng);    // 시계 역행 -> 최신+1초
    CHECK(parse_snapshot_id(bumped)->unix_seconds == 86402);
    CHECK_FALSE(parse_snapshot_id("20261227T020102Z-zzzz").has_value());
    CHECK_FALSE(parse_snapshot_id("nope").has_value());
    CHECK(format_utc_compact(0) == "19700101T000000Z");
    CHECK(format_utc_compact(86400 + 3661) == "19700102T010101Z");
    CHECK(format_iso8601_ms(0, 45) == "1970-01-01T00:00:00.045Z");
}

TEST_CASE("meta json roundtrip and schema checks") {
    Meta m; m.id = "20261227T020102Z-a3f9"; m.created_at = "2026-12-27T02:01:02.123Z";
    m.kind = SnapshotKind::PreRun; m.message = "before: npm run db:migrate";
    m.pin = "p1"; m.excluded = {".git/", "node_modules/"}; m.file_count = 12;
    m.command = CommandInfo{{"npm", "run", "db:migrate"}, 1, std::nullopt, 4210};
    auto round = meta_from_json(meta_to_json(m));
    CHECK(round.id == m.id); CHECK(round.pin == "p1"); CHECK(round.kind == SnapshotKind::PreRun);
    REQUIRE(round.command.has_value()); CHECK(round.command->argv == m.command->argv);
    CHECK(round.command->exit_code == 1); CHECK_FALSE(round.command->signal.has_value());
    // 빠진 선택 필드 -> nullopt
    auto minimal = nlohmann::json{{"schema", 1}, {"id", "20261227T020102Z-a3f9"}, {"created_at", "2026-12-27T02:01:02.123Z"},
        {"kind", "manual"}, {"message", ""}, {"pin", nullptr}, {"excluded", nlohmann::json::array()}, {"file_count", nullptr}};
    auto mm = meta_from_json(minimal.dump());
    CHECK_FALSE(mm.pin.has_value()); CHECK_FALSE(mm.command.has_value()); CHECK_FALSE(mm.file_count.has_value());
    CHECK_THROWS_AS(meta_from_json(nlohmann::json{{"schema", 2}}.dump()), Error);
    for (auto k : {SnapshotKind::Init, SnapshotKind::Manual, SnapshotKind::Pin, SnapshotKind::PreRun, SnapshotKind::Auto, SnapshotKind::PreRestore})
        CHECK(snapshot_kind_from_string(to_string(k)) == k);
    CHECK_THROWS_AS(snapshot_kind_from_string("bogus"), Error);
}

TEST_CASE("config defaults, partial override, schema error") {
    Config d = config_from_json("{}");
    CHECK(d.max_files == 200000); CHECK(d.watch.debounce_ms == 2000); CHECK(d.watch.max_wait_ms == 30000);
    CHECK(d.retention.keep_recent == 20); CHECK(d.retention.keep_hourly_hours == 24); CHECK(d.retention.keep_daily_days == 7);
    CHECK(d.auto_gc);
    Config p = config_from_json(R"({"retention":{"keep_recent":5},"unknown":1})");
    CHECK(p.retention.keep_recent == 5); CHECK(p.retention.keep_hourly_hours == 24); CHECK(p.watch.debounce_ms == 2000);
    CHECK_THROWS_AS(config_from_json(R"({"schema":2})"), Error);
    Config c; c.retention.keep_recent = 3;
    CHECK(config_from_json(config_to_json(c)).retention.keep_recent == 3);
}

TEST_CASE("pin name validation") {
    CHECK(is_valid_pin_name("before-refactor")); CHECK(is_valid_pin_name("a")); CHECK(is_valid_pin_name(std::string(64, 'x')));
    CHECK_FALSE(is_valid_pin_name("")); CHECK_FALSE(is_valid_pin_name("-x")); CHECK_FALSE(is_valid_pin_name(".x"));
    CHECK_FALSE(is_valid_pin_name(std::string(65, 'x'))); CHECK_FALSE(is_valid_pin_name("a/b")); CHECK_FALSE(is_valid_pin_name("a b"));
}
