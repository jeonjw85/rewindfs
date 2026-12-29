#ifdef __linux__
// Linux-specific coverage (runs on an XFS/btrfs temp volume in CI).
#include <doctest/doctest.h>
#include <rewind/fsops.hpp>
#include <rewind/ignore.hpp>
#include <rewind/platform.hpp>
#include <rewind/store.hpp>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "helpers.hpp"

using namespace rewindfs;
using namespace rewindfs::store;
namespace fs = std::filesystem;

TEST_CASE("linux: FICLONE works for small and unaligned files") {
    TempDir t;
    const fs::path src = t.path / "src";
    fs::create_directories(src);
    {
        std::ofstream(src / "small.txt") << "small";
        std::ofstream(src / "odd.bin") << std::string(5000, 'x');
        std::ofstream(src / "aligned.bin") << std::string(65536, 'y');
    }
    CHECK(fsops::clone_supported(t.path));
    const fs::path dst = t.path / "clone";
    fsops::clone_root_contents(src, dst, IgnoreRules::empty());
    CHECK(fsops::read_file(dst / "small.txt") == "small");
    CHECK(fsops::read_file(dst / "odd.bin") == std::string(5000, 'x'));
    CHECK(fsops::read_file(dst / "aligned.bin") == std::string(65536, 'y'));
    fsops::remove_tree_quiet(dst);
}

TEST_CASE("linux: clone_link preserves symlink target and mtime") {
    TempDir t;
    const fs::path src = t.path / "src-link";
    const fs::path dst = t.path / "dst-link";
    const std::string target = "target-file";
    REQUIRE(::symlink(target.c_str(), src.c_str()) == 0);
    const struct timespec times[2] = {{1700000000, 123456789}, {1700000000, 123456789}};
    REQUIRE(::utimensat(AT_FDCWD, src.c_str(), times, AT_SYMLINK_NOFOLLOW) == 0);
    platform::clone_link(src, dst);
    struct stat st {};
    REQUIRE(::lstat(dst.c_str(), &st) == 0);
    CHECK(S_ISLNK(st.st_mode));
    CHECK(st.st_mtim.tv_sec == 1700000000);
    CHECK(st.st_mtim.tv_nsec == 123456789);
    char buf[64]{};
    const ssize_t n = ::readlink(dst.c_str(), buf, sizeof buf);
    REQUIRE(n == static_cast<ssize_t>(target.size()));
    CHECK(std::string(buf, static_cast<size_t>(n)) == target);
}

TEST_CASE("linux: init rejects filesystems without reflink support") {
    bool checked = false;
    for (const char* base : {"/tmp", "/dev/shm"}) {
        std::string tmpl = std::string(base) + "/rewindfs-reflink-probe-XXXXXX";
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        if (::mkdtemp(buf.data()) == nullptr) {
            continue;
        }
        const fs::path probe(buf.data());
        {
            std::ofstream(probe / "a.txt") << "a";
        }
        if (!fsops::clone_supported(probe)) {
            CHECK_THROWS_WITH_AS(store::init_root(probe, {}), doctest::Contains("reflink"), Error);
            checked = true;
        }
        std::error_code ec;
        fs::remove_all(probe, ec);
        if (checked) {
            break;
        }
    }
    CHECK(checked);
}
#endif  // __linux__
