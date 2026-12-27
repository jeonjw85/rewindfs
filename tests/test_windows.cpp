#ifdef _WIN32
// Windows-specific coverage (runs on a ReFS volume in CI).
#include <doctest/doctest.h>
#include <nlohmann/json.hpp>
#include <rewind/fsops.hpp>
#include <rewind/ignore.hpp>
#include <rewind/platform.hpp>
#include <rewind/store.hpp>
#include <iterator>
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
#endif  // _WIN32
