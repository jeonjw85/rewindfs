#ifndef _WIN32
#include <doctest/doctest.h>
#include <rewind/fsops.hpp>
#include <rewind/ignore.hpp>
#include "helpers.hpp"
#include <fcntl.h>
#include <fstream>
#include <string>
#include <utility>
#include <vector>
#include <sys/stat.h>
#include <sys/xattr.h>
#include <unistd.h>
using namespace rewindfs;
namespace fs = std::filesystem;

static long long mtime_sec(const struct stat& st) {
#ifdef __APPLE__
    return st.st_mtimespec.tv_sec;
#else
    return st.st_mtim.tv_sec;
#endif
}

static long long mtime_nsec(const struct stat& st) {
#ifdef __APPLE__
    return st.st_mtimespec.tv_nsec;
#else
    return st.st_mtim.tv_nsec;
#endif
}

static int set_test_xattr(const char* path, const char* name, const char* value, size_t size) {
#ifdef __APPLE__
    return setxattr(path, name, value, size, 0, 0);
#else
    return setxattr(path, name, value, size, 0);
#endif
}

static ssize_t get_test_xattr(const char* path, const char* name, char* value, size_t size) {
#ifdef __APPLE__
    return getxattr(path, name, value, size, 0, 0);
#else
    return getxattr(path, name, value, size);
#endif
}

TEST_CASE("clone preserves content, mode, mtime, xattr, symlink; flattens hardlinks") {
    TempDir t; fs::path src = t.path / "src"; fs::create_directories(src / "sub");
    fs::path f = src / "sub" / "a.txt"; { std::ofstream(f) << "hello"; }
    fs::create_directories(src / "ro"); { std::ofstream(src / "ro" / "b.txt") << "b"; }
    chmod((src / "ro").c_str(), 0555);
    chmod(f.c_str(), 0750);
    set_test_xattr(f.c_str(), "user.rewindtest", "hello", 5);
    fs::create_symlink("sub/a.txt", src / "link");
    fs::create_hard_link(f, src / "hard.txt");
    struct timespec ts[2] = {{1700000000, 123}, {1700000000, 456}};
    utimensat(AT_FDCWD, f.c_str(), ts, 0);
    fs::path dst = t.path / "dst";
    fsops::CloneStats st;
    fsops::clone_root_contents(src, dst, IgnoreRules::empty(), &st);
    CHECK(st.skipped_special == 0);
    CHECK(fsops::read_file(dst / "sub" / "a.txt") == "hello");
    struct stat a{}, sa{}; REQUIRE(lstat(f.c_str(), &sa) == 0); REQUIRE(lstat((dst / "sub" / "a.txt").c_str(), &a) == 0);
    CHECK((a.st_mode & 0777) == 0750);
    CHECK(mtime_sec(sa) == mtime_sec(a));
    CHECK(mtime_nsec(sa) == mtime_nsec(a));
    char xbuf[16]{}; CHECK(get_test_xattr((dst / "sub" / "a.txt").c_str(), "user.rewindtest", xbuf, sizeof xbuf) == 5);
    char linkbuf[64]{}; REQUIRE(lstat((dst / "link").c_str(), &a) == 0); CHECK(S_ISLNK(a.st_mode));
    CHECK(readlink((dst / "link").c_str(), linkbuf, sizeof linkbuf) == 9); CHECK(std::string(linkbuf) == "sub/a.txt");
    struct stat h{}; REQUIRE(lstat((dst / "hard.txt").c_str(), &h) == 0);
    CHECK(h.st_nlink == 1); CHECK(h.st_ino != a.st_ino);
    chmod((src / "ro").c_str(), 0755);
    fsops::remove_tree(dst);   // 0555 디렉터리가 있어도 성공해야 함
}

TEST_CASE("filtered clone skips excluded subtrees, keeps siblings") {
    TempDir t; fs::path src = t.path / "src";
    for (auto [p, c] : std::vector<std::pair<const char*, const char*>>{
            {"keep.txt", "1"}, {"node_modules/a.js", "2"}, {"dist/out.js", "3"},
            {"packages/p1/package.json", "4"}, {"packages/p1/node_modules/x.js", "5"},
            {"packages/p1/src/main.js", "6"}, {"packages/p2/src/lib.js", "7"}}) {
        fs::create_directories((src / p).parent_path()); std::ofstream(src / p) << c;
    }
    auto rules = IgnoreRules::parse_lines({"node_modules/", "packages/*/node_modules/", "dist/"});
    fs::path dst = t.path / "dst";
    fsops::clone_root_contents(src, dst, rules);
    CHECK(fs::exists(dst / "keep.txt"));
    CHECK(fs::exists(dst / "packages/p1/package.json"));
    CHECK(fs::exists(dst / "packages/p1/src/main.js"));
    CHECK(fs::exists(dst / "packages/p2/src/lib.js"));
    CHECK_FALSE(fs::exists(dst / "node_modules"));
    CHECK_FALSE(fs::exists(dst / "dist"));
    CHECK_FALSE(fs::exists(dst / "packages/p1/node_modules"));
    fsops::remove_tree(dst);
}

TEST_CASE("special files are skipped and odd names roundtrip") {
    TempDir t; fs::path src = t.path / "src"; fs::create_directories(src);
    REQUIRE(mkfifo((src / "pipe").c_str(), 0600) == 0);
    for (auto n : {"with space.txt", "한글 파일.txt", "line\nbreak.txt", "-dash.txt", "star*name.txt"})
        { std::ofstream(src / n) << n; }
    fsops::CloneStats st; fs::path dst = t.path / "dst";
    fsops::clone_root_contents(src, dst, IgnoreRules::empty(), &st);
    CHECK(st.skipped_special == 1);
    CHECK_FALSE(fs::exists(dst / "pipe"));
    for (auto n : {"with space.txt", "한글 파일.txt", "line\nbreak.txt", "-dash.txt", "star*name.txt"})
        CHECK(fsops::read_file(dst / n) == n);       // 바이트 그대로
    fsops::remove_tree(dst);
}

TEST_CASE("nested special files and .rewind in fast/slow paths; slow-path dir metadata parity") {
    TempDir t; fs::path src = t.path / "src";
    fs::create_directories(src / "fast" / "deep");
    fs::create_directories(src / "slow" / "skip");
    fs::create_directories(src / "slow" / ".rewind");
    { std::ofstream(src / "slow" / ".rewind" / "inner.txt") << "inner"; }
    fs::create_directories(src / ".rewind" / "snapshots");
    { std::ofstream(src / ".rewind" / "snapshots" / "store.txt") << "store"; }
    fs::create_directories(src / "sub" / ".rewind");
    { std::ofstream(src / "sub" / ".rewind" / "inner.txt") << "sub-inner"; }
    REQUIRE(mkfifo((src / "fast" / "deep" / "sock.fifo").c_str(), 0600) == 0);   // 빠른 경로 서브트리 안
    REQUIRE(mkfifo((src / "slow" / "pipe.fifo").c_str(), 0600) == 0);            // 느린 경로 안
    fs::create_directories(src / "slow" / "ro"); { std::ofstream(src / "slow" / "ro" / "f.txt") << "f"; }
    set_test_xattr((src / "slow" / "ro").c_str(), "user.dirtest", "v", 1);
    chmod((src / "slow" / "ro").c_str(), 0550);
    struct timespec ts[2] = {{1700000123, 456}, {1700000123, 456}};
    utimensat(AT_FDCWD, (src / "slow" / "ro").c_str(), ts, 0);
    auto rules = IgnoreRules::parse_lines({"slow/skip/"});
    fsops::CloneStats st; fs::path dst = t.path / "dst";
    fsops::clone_root_contents(src, dst, rules, &st);
    CHECK_FALSE(fs::exists(dst / ".rewind"));                                   // root .rewind는 항상 제외
    struct stat sb{};
    REQUIRE(lstat((dst / "fast" / "deep" / "sock.fifo").c_str(), &sb) == 0);   // 빠른 경로: APFS가 그대로 복제
    CHECK(S_ISFIFO(sb.st_mode));
    CHECK_FALSE(fs::exists(dst / "slow" / "pipe.fifo"));                       // 느린 경로: skip+카운트
    CHECK(st.skipped_special == 1);
    CHECK(fsops::read_file(dst / "sub" / ".rewind" / "inner.txt") == "sub-inner");  // 중첩 .rewind: 빠른 경로에서 복제
    CHECK(fsops::read_file(dst / "slow" / ".rewind" / "inner.txt") == "inner");     // 중첩 .rewind: 느린 경로에서도 복제
    struct stat ro{}; REQUIRE(lstat((dst / "slow" / "ro").c_str(), &ro) == 0);
    CHECK((ro.st_mode & 0777) == 0550);                                         // 느린 경로 디렉터리 권한
    CHECK(mtime_sec(ro) == 1700000123);                                // mtime 보존
    CHECK(mtime_nsec(ro) == 456);
    char xbuf[8]{}; CHECK(get_test_xattr((dst / "slow" / "ro").c_str(), "user.dirtest", xbuf, sizeof xbuf) == 1);
    chmod((src / "slow" / "ro").c_str(), 0755);
    fsops::remove_tree(dst);
}

TEST_CASE("path normalization and symlink component checks") {
    CHECK(fsops::normalize_rel_path("a/b") == "a/b");
    CHECK(fsops::normalize_rel_path("./a//b/") == "a/b");
    CHECK(fsops::normalize_rel_path("-x") == "-x");
    CHECK(fsops::normalize_rel_path("a*b") == "a*b");
    for (auto bad : {"", "/abs", "a/../b", ".."})
        CHECK_THROWS_WITH_AS(fsops::normalize_rel_path(bad), doctest::Contains("--path"), Error);
    for (auto bad : {".rewind", ".rewind/config.json"})
        CHECK_THROWS_WITH_AS(fsops::normalize_rel_path(bad), doctest::Contains(".rewind"), Error);
    TempDir t; fs::create_directories(t.path / "real");
    fs::create_symlink("real", t.path / "alias");
    CHECK(fsops::has_symlink_component(t.path, "alias/file"));
    CHECK_FALSE(fsops::has_symlink_component(t.path, "alias"));        // 마지막 성분은 검사 안 함
    CHECK_FALSE(fsops::has_symlink_component(t.path, "real/file"));
    CHECK(fsops::clone_supported(t.path));
    CHECK_FALSE(fsops::clone_supported(t.path / "missing"));
    CHECK_FALSE(fsops::clone_supported(t.path, [](const std::filesystem::path&, const std::filesystem::path&) { return false; })); // 프로브 실패 경로
    fsops::atomic_write_file(t.path / "x.json", "abc"); fsops::atomic_write_file(t.path / "x.json", "def");
    CHECK(fsops::read_file(t.path / "x.json") == "def");
    CHECK_THROWS_AS(fsops::clone_entry(t.path / "x.json", t.path / "x.json"), Error);
    fsops::test_crash_point("anything");   // 환경변수 미설정 -> 그냥 반환
}
#endif  // !_WIN32
