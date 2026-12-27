#ifdef __linux__
// Linux-specific coverage (runs on an XFS/btrfs temp volume in CI).
#include <doctest/doctest.h>
#include <rewind/fsops.hpp>
#include <rewind/ignore.hpp>
#include <rewind/store.hpp>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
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

TEST_CASE("linux: init rejects filesystems without reflink support") {
    char tmpl[] = "/tmp/rewindfs-reflink-probe-XXXXXX";
    if (::mkdtemp(tmpl) == nullptr) {
        return;
    }
    const fs::path probe(tmpl);
    {
        std::ofstream(probe / "a.txt") << "a";
    }
    if (!fsops::clone_supported(probe)) {
        CHECK_THROWS_WITH_AS(store::init_root(probe, {}), doctest::Contains("reflink"), Error);
    }
    std::error_code ec;
    fs::remove_all(probe, ec);
}
#endif  // __linux__
