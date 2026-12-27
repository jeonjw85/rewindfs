#ifdef _WIN32
// Windows-specific coverage (runs on a ReFS volume in CI).
#include <doctest/doctest.h>
#include <nlohmann/json.hpp>
#include <rewind/fsops.hpp>
#include <rewind/ignore.hpp>
#include <rewind/platform.hpp>
#include <rewind/store.hpp>
#include <iterator>
#include <chrono>
#include <cstdlib>
#include <fstream>
#include <string>
#include "helpers.hpp"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

using namespace rewindfs;
using namespace rewindfs::store;
namespace fs = std::filesystem;

static void write_text(const fs::path& p, const std::string& s) {
    fs::create_directories(p.parent_path());
    std::ofstream(p, std::ios::binary) << s;
}

static std::string read_text(const fs::path& p) {
    std::ifstream in(p, std::ios::binary);
    return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
}

TEST_CASE("windows fsops: filtered clone and roundtrip") {
    TempDir t;
    fs::path src = t.path / "project";
    write_text(src / "small.txt", "small");
    write_text(src / "big.bin", std::string(8192, 'A'));
    write_text(src / "node_modules" / "x.js", "x");
    write_text(src / "packages" / "p1" / "node_modules" / "y.js", "y");
    write_text(src / "packages" / "p1" / "src.js", "code");
    // The rules must not exclude the root itself, so pass a rules object that
    // only matches nested paths.
    auto rules = IgnoreRules::parse_lines({"node_modules/", "packages/*/node_modules/"});
    fs::path dst = t.path / "clone";
    fsops::CloneStats stats;
    fsops::clone_root_contents(src, dst, rules, &stats);
    CHECK(fsops::read_file(dst / "small.txt") == "small");
    CHECK(fsops::read_file(dst / "big.bin") == std::string(8192, 'A'));
    CHECK(fsops::read_file(dst / "packages" / "p1" / "src.js") == "code");
    CHECK_FALSE(fs::exists(dst / "node_modules"));
    CHECK_FALSE(fs::exists(dst / "packages" / "p1" / "node_modules"));
    fsops::remove_tree_quiet(dst);
}

TEST_CASE("windows fsops: clone_supported true on ReFS, remove_tree clears readonly") {
    TempDir t;
    CHECK(fsops::clone_supported(t.path));
    fs::path ro = t.path / "ro.txt";
    write_text(ro, "ro");
    CHECK(SetFileAttributesW(ro.c_str(), FILE_ATTRIBUTE_READONLY) != 0);
    fs::create_directories(t.path / "dir");
    write_text(t.path / "dir" / "f.txt", "f");
    fsops::remove_tree(t.path / "dir");
    CHECK_FALSE(fs::exists(t.path / "dir"));
    fsops::remove_tree(ro);  // read-only file removal clears the attribute
    CHECK_FALSE(fs::exists(ro));
    CHECK(fsops::normalize_rel_path("./a//b/") == "a/b");
    CHECK_THROWS_AS(fsops::normalize_rel_path("../x"), Error);
}

TEST_CASE("windows cli: init, snap, restore, run --rollback, gc") {
    TempDir t;
    const fs::path root = t.path;
    write_text(root / "a.txt", "orig");
    write_text(root / "b.txt", "keep");
    write_text(root / "node_modules" / "x.js", "nm0");

    auto init_res = run_cli({"init"}, root);
    CHECK(init_res.exit_code == 0);
    CHECK(init_res.out.find("snapshot: ") != std::string::npos);

    auto snap_res = run_cli({"snap", "-m", "v1", "--pin", "p1"}, root);
    CHECK(snap_res.exit_code == 0);
    REQUIRE(snap_res.out.size() >= 22);
    const std::string snap_id = snap_res.out.substr(0, 21);

    CHECK(run_cli({"restore", snap_id, "--path", "..\\x"}, root).exit_code == 1);
    CHECK(run_cli({"restore", snap_id, "--path", "C:\\Windows\\win.ini"}, root).exit_code == 1);
    CHECK(run_cli({"restore", snap_id, "--path", ".rewind\\config.json"}, root).exit_code == 1);

    // Modify, add, delete, then restore the pinned snapshot.
    write_text(root / "a.txt", "changed");
    write_text(root / "extra.txt", "extra");
    fs::remove(root / "b.txt");
    write_text(root / "node_modules" / "x.js", "nm1");

    auto restore_res = run_cli({"restore", "p1"}, root);
    CHECK(restore_res.exit_code == 0);
    CHECK(read_text(root / "a.txt") == "orig");
    CHECK(read_text(root / "b.txt") == "keep");
    CHECK_FALSE(fs::exists(root / "extra.txt"));
    CHECK(read_text(root / "node_modules" / "x.js") == "nm1");  // excluded path untouched by full restore

    // run --rollback with a failing batch file.
    write_text(root / "fail.bat", "@echo off\r\necho broken> a.txt\r\ndel b.txt\r\nexit /b 3\r\n");
    write_text(root / "a.txt", "orig");
    write_text(root / "b.txt", "keep");
    auto rb = run_cli({"run", "--rollback", "--", "cmd", "/c", "fail.bat"}, root);
    CHECK(rb.exit_code == 3);
    CHECK(rb.err.find("rolled back to") != std::string::npos);
    CHECK(read_text(root / "a.txt") == "orig");
    CHECK(read_text(root / "b.txt") == "keep");

    auto log_res = run_cli({"log", "--json", "-n", "50"}, root);
    CHECK(log_res.exit_code == 0);
    auto j = nlohmann::json::parse(log_res.out);
    CHECK(j.is_array());
    bool saw_pre_run = false;
    for (const auto& m : j) {
        if (m["kind"] == "pre-run") saw_pre_run = true;
    }
    CHECK(saw_pre_run);

    // forget a snapshot by id and gc.
    auto forget_bad = run_cli({"forget", snap_id}, root);  // pinned: only by pin name
    CHECK(forget_bad.exit_code == 1);
    auto forget_ok = run_cli({"forget", "p1"}, root);
    CHECK(forget_ok.exit_code == 0);
    auto gc_res = run_cli({"gc"}, root);
    CHECK(gc_res.exit_code == 0);
}

static bool make_junction(const fs::path& link, const fs::path& target) {
    const std::string cmd = "mklink /J \"" + link.string() + "\" \"" + target.string() + "\" >nul 2>nul";
    return std::system(cmd.c_str()) == 0;
}

TEST_CASE("windows path validation rejects native separators, drives and UNC paths") {
    for (const char* bad : {"..\\x", "C:\\x", "\\x", "\\\\server\\share\\x", ".rewind\\config.json",
                            ".rewind/x", "a/../b", ""}) {
        CHECK_THROWS_AS(fsops::normalize_rel_path(bad), Error);
    }
    CHECK(fsops::normalize_rel_path("a\\b") == "a/b");
    CHECK(fsops::normalize_rel_path(".\\a\\b") == "a/b");
    CHECK(fsops::normalize_rel_path("한글 파일.txt") == "한글 파일.txt");
}

TEST_CASE("windows clone preserves directory timestamps") {
    TempDir t;
    const fs::path src = t.path / "src";
    fs::create_directories(src / "sub");
    write_text(src / "sub" / "f.txt", "f");
    const auto when = fs::file_time_type(std::chrono::seconds(1700000000));
    std::error_code ec;
    fs::last_write_time(src / "sub", when, ec);
    REQUIRE_FALSE(ec);
    const fs::path dst = t.path / "dst";
    fsops::clone_root_contents(src, dst, IgnoreRules::empty());
    CHECK(fs::last_write_time(dst / "sub") == when);
}

TEST_CASE("windows unicode names and messages roundtrip through the CLI") {
    TempDir t;
    const std::string name = "한글 파일.txt";
    write_text(t.path / "base.txt", "b");
    CHECK(run_cli({"init"}, t.path).exit_code == 0);
    write_text(t.path / name, "content-한글");
    auto snap_res = run_cli({"snap", "-m", "한글 메시지"}, t.path);
    CHECK(snap_res.exit_code == 0);
    REQUIRE(snap_res.out.size() >= 22);
    const std::string id = snap_res.out.substr(0, 21);
    auto log_res = run_cli({"log", "--json", "-n", "5"}, t.path);
    CHECK(log_res.exit_code == 0);
    auto j = nlohmann::json::parse(log_res.out);
    CHECK(j[0]["message"] == "한글 메시지");
    fs::remove(t.path / name);
    auto restore_res = run_cli({"restore", id, "--path", name}, t.path);
    CHECK(restore_res.exit_code == 0);
    CHECK(read_text(t.path / name) == "content-한글");
}

TEST_CASE("windows restore replaces a read-only destination file") {
    TempDir t;
    write_text(t.path / "ro.txt", "v0");
    CHECK(run_cli({"init"}, t.path).exit_code == 0);
    fs::remove(t.path / "ro.txt");
    write_text(t.path / "ro.txt", "bad");
    CHECK(SetFileAttributesW((t.path / "ro.txt").c_str(), FILE_ATTRIBUTE_READONLY) != 0);
    auto res = run_cli({"restore", "--last", "--path", "ro.txt"}, t.path);
    CHECK(res.exit_code == 0);
    CHECK(read_text(t.path / "ro.txt") == "v0");
    SetFileAttributesW((t.path / "ro.txt").c_str(), FILE_ATTRIBUTE_NORMAL);
}

TEST_CASE("windows junctions are preserved and rejected as restore path ancestors") {
    TempDir t;
    const fs::path outside = t.path / "outside";
    fs::create_directories(outside);
    write_text(outside / "secret.txt", "secret");
    const fs::path root = t.path / "repo";
    write_text(root / "a.txt", "a0");
    REQUIRE(make_junction(root / "junc", outside));
    REQUIRE(rewindfs::platform::is_link_like(root / "junc"));
    CHECK(fsops::has_symlink_component(root, "junc/secret.txt"));

    const fs::path clone = t.path / "clone";
    fsops::clone_root_contents(root, clone, IgnoreRules::empty());
    CHECK(rewindfs::platform::is_link_like(clone / "junc"));
    CHECK_FALSE(fs::exists(clone / "secret.txt"));

    CHECK(run_cli({"init"}, root).exit_code == 0);
    auto snap_res = run_cli({"snap", "--pin", "p1"}, root);
    CHECK(snap_res.exit_code == 0);
    write_text(root / "a.txt", "a1");
    auto restore_res = run_cli({"restore", "p1"}, root);
    CHECK(restore_res.exit_code == 0);
    CHECK(read_text(root / "a.txt") == "a0");
    CHECK(rewindfs::platform::is_link_like(root / "junc"));
    auto bad = run_cli({"restore", "p1", "--path", "junc/secret.txt"}, root);
    CHECK(bad.exit_code == 1);
    CHECK(bad.err.find("심링크") != std::string::npos);
}

TEST_CASE("windows directory symlinks keep their directory type when cloned") {
    TempDir t;
    const fs::path target = t.path / "target";
    fs::create_directories(target);
    write_text(target / "inside.txt", "in");
    const fs::path root = t.path / "repo";
    write_text(root / "keep.txt", "k");
    const std::string cmd = "mklink /D \"" + (root / "dlink").string() + "\" \"" + target.string() + "\" >nul 2>nul";
    if (std::system(cmd.c_str()) != 0) {
        return;  // symlink privilege missing: skip
    }
    CHECK(rewindfs::platform::is_link_like(root / "dlink"));
    const fs::path clone = t.path / "clone";
    fs::create_directories(clone);
    fsops::clone_entry(root / "dlink", clone / "dlink");
    CHECK(rewindfs::platform::is_link_like(clone / "dlink"));
    CHECK(fs::is_directory(fs::status(clone / "dlink")));
}

TEST_CASE("windows init rejects plain NTFS volumes") {
    const fs::path probe = "C:\\rewindfs-ntfs-probe";
    std::error_code ec;
    fs::create_directories(probe, ec);
    if (ec) {
        return;  // cannot create probe dir under C:\ here
    }
    write_text(probe / "a.txt", "a");
    if (!fsops::clone_supported(probe)) {
        CHECK_THROWS_WITH_AS(store::init_root(probe, {}), doctest::Contains("ReFS"), Error);
    }
    fs::remove_all(probe, ec);
}

#endif  // _WIN32
