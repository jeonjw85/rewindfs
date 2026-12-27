#include <doctest/doctest.h>
#include <nlohmann/json.hpp>
#include <filesystem>
#include <fstream>
#include "helpers.hpp"
using namespace std::filesystem;
namespace fs = std::filesystem;

TEST_CASE("cli basics: version, help, usage errors") {
    auto v = run_cli({"--version"}); CHECK(v.exit_code == 0); CHECK(v.out.find("rewind 0.2.0") != std::string::npos);
    auto h = run_cli({"--help"}); CHECK(h.exit_code == 0); CHECK(h.out.find("init") != std::string::npos);
    CHECK(run_cli({}).exit_code == 2);
    CHECK(run_cli({"bogus"}).exit_code == 2);
    auto u = run_cli({"run"}); CHECK(u.exit_code == 2);          // '--' 없음
}

TEST_CASE("init, snap, log, diff, gc, forget through the CLI") {
    TempDir t; path root = t.path;
    { std::ofstream(root / "a.txt") << "a"; std::ofstream(root / "b.txt") << "b"; }
    auto i1 = run_cli({"init"}, root);
    CHECK(i1.exit_code == 0);
    CHECK(i1.out.find("initialized ") != std::string::npos);
    CHECK(i1.out.find("files: 3") != std::string::npos);         // a.txt + b.txt + init이 만든 .rewindignore
    CHECK(i1.out.find("excluded: .git/, node_modules/") != std::string::npos);
    CHECK(run_cli({"init"}, root).exit_code == 1);
    auto s1 = run_cli({"snap", "-m", "first"}, root);
    CHECK(s1.exit_code == 0); CHECK(s1.out.size() >= 21);
    { std::ofstream(root / "a.txt") << "changed"; std::ofstream(root / "c.txt") << "c"; fs::remove(root / "b.txt"); }
    auto s2 = run_cli({"snap", "--pin", "p1"}, root); CHECK(s2.exit_code == 0);
    CHECK(run_cli({"snap", "--pin", "p1"}, root).exit_code == 1);
    auto s3 = run_cli({"snap", "--pin", "p1", "--force"}, root); CHECK(s3.exit_code == 0);
    auto lg = run_cli({"log", "--json"}, root);
    CHECK(lg.exit_code == 0);
    auto arr = nlohmann::json::parse(lg.out); REQUIRE(arr.is_array()); CHECK(arr.size() == 4);
    CHECK(arr[0]["pin"] == "p1"); CHECK(arr[0]["kind"] == "pin"); CHECK(arr[1]["pin"].is_null());
    auto txt = run_cli({"log", "-n", "1", "--stat"}, root);
    CHECK(txt.out.find("0 changed") != std::string::npos);
    CHECK(txt.out.find("p1") != std::string::npos);
    auto d = run_cli({"diff", s1.out.substr(0, 21)}, root);
    CHECK(d.exit_code == 0); CHECK(d.out.find("A c.txt") != std::string::npos);
    CHECK(d.out.find("D b.txt") != std::string::npos); CHECK(d.out.find("M a.txt") != std::string::npos);
    CHECK(run_cli({"diff", "20990101T000000Z-ffff"}, root).exit_code == 1);
    auto g = run_cli({"gc", "--dry-run"}, root); CHECK(g.exit_code == 0); CHECK(g.out.find("deleted ") != std::string::npos);
    auto pin_id = arr[0]["id"].get<std::string>();
    auto fbad = run_cli({"forget", pin_id}, root); CHECK(fbad.exit_code == 1); CHECK(fbad.err.find("핀 스냅샷은 핀 이름으로만") != std::string::npos);
    auto fok = run_cli({"forget", "p1"}, root); CHECK(fok.exit_code == 0); CHECK(fok.out.find("deleted " + pin_id) != std::string::npos);
    TempDir other_dir, missing_dir;
    auto other = run_cli({"--root", t.path.string(), "log"}, other_dir.path);
    CHECK(other.exit_code == 0);
    auto missing = run_cli({"snap"}, missing_dir.path);
    CHECK(missing.exit_code == 1); CHECK(missing.err.find(".rewind를 찾을 수 없습니다") != std::string::npos);
}

TEST_CASE("cli test helpers: spawn, pump, wait_exit, wait_until") {
    TempDir t;
    auto proc = spawn_cli({"--help"}, t.path);
    CHECK(proc.pid > 0);
    CHECK(wait_exit(proc, 5000));
    CHECK(proc.exited);
    CHECK(proc.exit_code == 0);
    CHECK(proc.out.find("init") != std::string::npos);
#ifndef _WIN32
    CHECK(proc.out_fd == -1);
    CHECK(proc.err_fd == -1);
#else
    CHECK(proc.out_read == nullptr);
    CHECK(proc.err_read == nullptr);
#endif
    pump(proc);                                          // repeated pump after exit is safe
    CHECK(proc.exit_code == 0);

    int ticks = 0;
    CHECK(wait_until([&] { return ++ticks >= 3; }, 1000));
    CHECK(ticks == 3);
    CHECK_FALSE(wait_until([] { return false; }, 40));
    sleep_ms(5);
}
