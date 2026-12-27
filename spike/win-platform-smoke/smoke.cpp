// Throwaway smoke test for the Windows backend of rewindfs::platform.
// Run once on NTFS (expects clone_supported == false) and once on a ReFS VHD
// (expects everything to pass).
#include <rewind/platform.hpp>
#include <rewind/types.hpp>

#include <cstdio>
#include <exception>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace fs = std::filesystem;

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: platform_smoke <root-dir>\n");
        return 2;
    }
    const fs::path root = argv[1];
    std::error_code ec;
    fs::create_directories(root, ec);
    int fails = 0;
    auto check = [&](const char* name, bool ok) {
        std::printf("SMOKE %-24s %s\n", name, ok ? "PASS" : "FAIL");
        if (!ok) ++fails;
    };

    bool supported = false;
    try {
        supported = rewindfs::platform::clone_supported(root);
    } catch (...) {
    }
    std::printf("SMOKE clone_supported=%d\n", (int)supported);
    check("clone_supported", supported);

    const fs::path src = root / "tree-src";
    fs::create_directories(src / "sub", ec);
    {
        std::ofstream(src / "a.bin", std::ios::binary) << std::string(4096, 'A');  // aligned -> native clone on ReFS
        std::ofstream(src / "small.txt", std::ios::binary) << "hello small";       // < 4KB -> copy fallback
        std::ofstream(src / "sub" / "b.bin", std::ios::binary) << std::string(1 << 20, 'B');
    }
    bool symlink_ok = true;
    std::error_code link_ec;
    fs::create_symlink("small.txt", src / "link.txt", link_ec);
    if (link_ec) symlink_ok = false;

    const fs::path dst = root / "tree-dst";
    bool cloned = true;
    try {
        rewindfs::platform::clone_directory(src, dst);
    } catch (const std::exception& e) {
        cloned = false;
        std::printf("SMOKE clone_directory error: %s\n", e.what());
    }
    check("clone_directory", cloned);
    auto same = [](const fs::path& a, const fs::path& b) {
        std::ifstream fa(a, std::ios::binary), fb(b, std::ios::binary);
        std::string sa((std::istreambuf_iterator<char>(fa)), std::istreambuf_iterator<char>());
        std::string sb((std::istreambuf_iterator<char>(fb)), std::istreambuf_iterator<char>());
        return sa.size() == sb.size() && sa == sb;
    };
    if (cloned) {
        check("clone a.bin (4k)", same(src / "a.bin", dst / "a.bin"));
        check("clone small.txt", same(src / "small.txt", dst / "small.txt"));
        check("clone sub/b.bin (1M)", same(src / "sub" / "b.bin", dst / "sub" / "b.bin"));
        if (symlink_ok) {
            std::error_code rec;
            const fs::path target = fs::read_symlink(dst / "link.txt", rec);
            check("clone symlink", !rec && target == "small.txt");
        } else {
            std::printf("SMOKE symlink creation skipped (no privilege)\n");
        }
    }
    std::printf("SMOKE symlink_supported=%d\n", (int)symlink_ok);

    const fs::path meta = root / "meta.json";
    bool atom = true;
    try {
        rewindfs::platform::atomic_write_file(meta, "{\"v\":1}", 0644);
        rewindfs::platform::atomic_write_file(meta, "{\"v\":2}", 0644);
    } catch (const std::exception& e) {
        atom = false;
        std::printf("SMOKE atomic error: %s\n", e.what());
    }
    {
        std::ifstream in(meta, std::ios::binary);
        std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        check("atomic_write_file", atom && content == "{\"v\":2}");
    }

    const fs::path moved = root / "moved.json";
    bool ren = true;
    try {
        rewindfs::platform::rename_path(meta, moved);
    } catch (const std::exception& e) {
        ren = false;
        std::printf("SMOKE rename error: %s\n", e.what());
    }
    check("rename_path", ren && fs::exists(moved) && !fs::exists(meta));

    const fs::path lockp = root / "lock";
    bool lock_contention = false;
    try {
        rewindfs::platform::FileLock l1(lockp, true, 200);
        try {
            rewindfs::platform::FileLock l2(lockp, true, 150);
        } catch (const std::exception&) {
            lock_contention = true;
        }
    } catch (const std::exception& e) {
        std::printf("SMOKE lock error: %s\n", e.what());
    }
    bool lock_after = false;
    try {
        rewindfs::platform::FileLock l3(lockp, true, 200);
        lock_after = true;
    } catch (...) {
    }
    check("FileLock contention", lock_contention && lock_after);

    bool temp_ok = false;
    try {
        const fs::path t = rewindfs::platform::make_temp_dir("rewind-smoke-");
        temp_ok = fs::is_directory(t);
        fs::remove(t, ec);
    } catch (const std::exception& e) {
        std::printf("SMOKE temp error: %s\n", e.what());
    }
    check("make_temp_dir", temp_ok);

    bool free_ok = false;
    try {
        free_ok = rewindfs::platform::free_bytes(root) > 0;
    } catch (...) {
    }
    check("free_bytes", free_ok);

    std::printf("SMOKE %s (%d failures)\n", fails == 0 ? "ALL PASS" : "FAILURES", fails);
    return fails == 0 ? 0 : 1;
}
