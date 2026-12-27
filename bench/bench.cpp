// Benchmark harness for rewindfs: snapshot, diff and full-tree restore timings
// plus APFS free-space deltas on three generated trees.
//
// Usage: rewind_bench [--check | --check-ci]
//   --check     apply 5x DoD regression gates to snap/restore on the 10k and 100k trees.
//   --check-ci  apply relaxed gates for shared/virtualized CI runners (same checks, wider limits).

#include <rewind/diff.hpp>
#include <rewind/fsops.hpp>
#include <rewind/store.hpp>
#include <rewind/types.hpp>

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <fcntl.h>
#include <filesystem>
#include <optional>
#include <string>
#include <sys/statvfs.h>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace {

using rewindfs::Error;
using rewindfs::SnapshotKind;
using Clock = std::chrono::steady_clock;

struct TempDir {
    fs::path path;

    TempDir() {
        const char* base = std::getenv("TMPDIR");
        if (base == nullptr || *base == '\0') {
            base = "/tmp";
        }
        std::string tmpl = (fs::path(base) / "rewind-bench-XXXXXX").string();
        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        if (::mkdtemp(buf.data()) == nullptr) {
            throw Error(std::string("mkdtemp failed: ") + std::strerror(errno));
        }
        path = buf.data();
    }

    ~TempDir() {
        if (!path.empty()) {
            rewindfs::fsops::remove_tree_quiet(path);
        }
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};

double ms_since(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

uint64_t free_kib(const fs::path& p) {
    struct statvfs st {};
    if (::statvfs(p.c_str(), &st) != 0) {
        throw Error(std::string("statvfs failed: ") + std::strerror(errno) + " — " + p.string());
    }
    return static_cast<uint64_t>(st.f_bavail) * static_cast<uint64_t>(st.f_frsize) / 1024;
}

// Space cost in KiB: positive when the operation consumed free space.
int64_t free_delta_kib(uint64_t before, uint64_t after) {
    return static_cast<int64_t>(before) - static_cast<int64_t>(after);
}

uint64_t xorshift64(uint64_t& s) {
    s ^= s << 13;
    s ^= s >> 7;
    s ^= s << 17;
    return s;
}

void fill_deterministic(std::vector<char>& buf, uint64_t seed) {
    if (seed == 0) {
        seed = 1;
    }
    uint64_t s = seed;
    const size_t n = buf.size();
    size_t i = 0;
    while (i + 8 <= n) {
        const uint64_t v = xorshift64(s);
        std::memcpy(buf.data() + i, &v, 8);
        i += 8;
    }
    if (i < n) {
        const uint64_t v = xorshift64(s);
        std::memcpy(buf.data() + i, &v, n - i);
    }
}

uint64_t file_seed(int d, int f) {
    return 0x9E3779B97F4A7C15ULL ^
           (static_cast<uint64_t>(d) * 1000003ULL + static_cast<uint64_t>(f) + 1ULL) * 0xBF58476D1CE4E5B9ULL;
}

void write_all(int fd, const char* data, size_t len, const fs::path& path) {
    while (len > 0) {
        const ssize_t n = ::write(fd, data, len);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            const std::string msg = std::string(std::strerror(errno)) + " — " + path.string();
            ::close(fd);
            throw Error(msg);
        }
        data += n;
        len -= static_cast<size_t>(n);
    }
}

fs::path tree_file(const fs::path& dir, int d, int f) {
    char dname[16];
    char fname[24];
    std::snprintf(dname, sizeof(dname), "d%04d", d);
    std::snprintf(fname, sizeof(fname), "f%04d.bin", f);
    return dir / dname / fname;
}

// Deterministic tree: ndirs subdirs x nfiles files x fsize bytes of xorshift64 data.
void gen_tree(const fs::path& dir, int ndirs, int nfiles, size_t fsize) {
    fs::create_directories(dir);
    std::vector<char> buf(fsize);
    for (int d = 0; d < ndirs; ++d) {
        char dname[16];
        std::snprintf(dname, sizeof(dname), "d%04d", d);
        fs::create_directory(dir / dname);
        for (int f = 0; f < nfiles; ++f) {
            fill_deterministic(buf, file_seed(d, f));
            const fs::path path = tree_file(dir, d, f);
            // File permissions are fixed so snapshots stay readable regardless of umask.
            const int fd = ::open(path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
            if (fd < 0) {
                throw Error(std::string(std::strerror(errno)) + " — " + path.string());
            }
            write_all(fd, buf.data(), fsize, path);
            if (::close(fd) != 0) {
                throw Error(std::string(std::strerror(errno)) + " — " + path.string());
            }
        }
    }
}

// Overwrite one file in place with different deterministic bytes. fsync makes the
// new block allocation observable to statvfs before the delta is measured.
void overwrite_file(const fs::path& path, size_t fsize, uint64_t seed) {
    std::vector<char> buf(fsize);
    fill_deterministic(buf, seed);
    const int fd = ::open(path.c_str(), O_WRONLY | O_TRUNC);
    if (fd < 0) {
        throw Error(std::string(std::strerror(errno)) + " — " + path.string());
    }
    write_all(fd, buf.data(), fsize, path);
    if (::fsync(fd) != 0) {
        const std::string msg = std::string(std::strerror(errno)) + " — " + path.string();
        ::close(fd);
        throw Error(msg);
    }
    if (::close(fd) != 0) {
        throw Error(std::string(std::strerror(errno)) + " — " + path.string());
    }
}

struct Scenario {
    const char* name;
    int ndirs;
    int nfiles;
    size_t fsize;
};

struct Result {
    std::string name;
    int ndirs = 0;
    int nfiles = 0;
    size_t fsize = 0;
    double gen_ms = 0.0;
    double snap_ms = 0.0;
    int64_t snap_extra_kib = 0;
    double diff_ms = 0.0;
    size_t diff_entries = 0;
    double restore_ms = 0.0;
    int64_t restore_extra_kib = 0;
    int64_t overwrite_kib = 0;
};

Result run_scenario(const fs::path& base, const Scenario& sc) {
    Result r;
    r.name = sc.name;
    r.ndirs = sc.ndirs;
    r.nfiles = sc.nfiles;
    r.fsize = sc.fsize;

    const fs::path root_dir = base / sc.name;
    const int total_files = sc.ndirs * sc.nfiles;

    // Track the scenario root separately so it can be removed as soon as the
    // scenario finishes; the TempDir guard still removes everything on failure.
    struct ScenarioRoot {
        fs::path path;
        ~ScenarioRoot() { rewindfs::fsops::remove_tree_quiet(path); }
    } cleanup{root_dir};

    const Clock::time_point gen_t0 = Clock::now();
    gen_tree(root_dir, sc.ndirs, sc.nfiles, sc.fsize);
    r.gen_ms = ms_since(gen_t0);

    const rewindfs::store::InitResult init = rewindfs::store::init_root(root_dir, {});
    // init_root also creates .rewindignore, which the init snapshot counts.
    if (init.file_count != total_files + 1) {
        throw Error("unexpected init file count: " + std::to_string(init.file_count) + " (expected " +
                    std::to_string(total_files + 1) + ")");
    }
    const std::optional<rewindfs::store::Root> root_opt = rewindfs::store::find_root(root_dir);
    if (!root_opt.has_value()) {
        throw Error("find_root failed for " + root_dir.string());
    }
    const rewindfs::store::Root& root = *root_opt;

    // Snapshot creation (init snapshot already exists).
    const uint64_t free_before_snap = free_kib(root_dir);
    const Clock::time_point snap_t0 = Clock::now();
    const rewindfs::store::CreatedSnapshot created =
        rewindfs::store::create_snapshot(root, {.kind = SnapshotKind::Manual, .message = "bench"});
    r.snap_ms = ms_since(snap_t0);
    const uint64_t free_after_snap = free_kib(root_dir);
    r.snap_extra_kib = free_delta_kib(free_before_snap, free_after_snap);

    const std::string snap_id = rewindfs::store::latest_id(root);
    if (snap_id != created.id) {
        throw Error("latest snapshot id mismatch: " + snap_id + " vs " + created.id);
    }

    // Modify one file in place and record the CoW space cost.
    const fs::path target = tree_file(root_dir, 0, 0);
    const uint64_t free_before_over = free_kib(root_dir);
    overwrite_file(target, sc.fsize, file_seed(0, 0) ^ 0xA5A5A5A5A5A5A5A5ULL);
    const uint64_t free_after_over = free_kib(root_dir);
    r.overwrite_kib = free_delta_kib(free_before_over, free_after_over);

    // Diff the snapshot against the modified live tree.
    const Clock::time_point diff_t0 = Clock::now();
    const std::vector<rewindfs::diff::Entry> entries = rewindfs::diff::diff_snapshots(root, snap_id, "current");
    r.diff_ms = ms_since(diff_t0);
    r.diff_entries = entries.size();

    // Full-tree restore of the snapshot taken before the modification
    // (includes the pre-restore snapshot, staging clone and swap).
    const uint64_t free_before_restore = free_kib(root_dir);
    const Clock::time_point restore_t0 = Clock::now();
    const rewindfs::store::RestoreResult restored = rewindfs::store::restore_snapshot(
        root, {.snapshot_id = snap_id, .path = std::nullopt, .pre_restore_message = ""});
    r.restore_ms = ms_since(restore_t0);
    const uint64_t free_after_restore = free_kib(root_dir);
    r.restore_extra_kib = free_delta_kib(free_before_restore, free_after_restore);
    if (restored.snapshot_id != snap_id || !restored.pre_restore_id.has_value()) {
        throw Error("unexpected restore result for " + r.name);
    }
    return r;
}

struct Gate {
    std::string label;
    double value_ms = 0.0;
    double limit_ms = 0.0;
};

}  // namespace

int main(int argc, char** argv) {
    bool check = false;
    bool check_ci = false;
    for (int i = 1; i < argc; ++i) {
        if (std::strcmp(argv[i], "--check") == 0) {
            check = true;
        } else if (std::strcmp(argv[i], "--check-ci") == 0) {
            check = true;
            check_ci = true;
        } else {
            std::fprintf(stderr, "rewind_bench: unknown argument: %s\n", argv[i]);
            std::fprintf(stderr, "usage: rewind_bench [--check | --check-ci]\n");
            return 1;
        }
    }

    try {
        TempDir tmp;
        std::printf("bench root: %s\n", tmp.path.c_str());

        const Scenario scenarios[] = {
            {"10k-files", 100, 100, 4096},
            {"100k-files", 1000, 100, 1024},
            {"1MB-files", 200, 1, 1048576},
        };

        std::vector<Result> results;
        for (const Scenario& sc : scenarios) {
            results.push_back(run_scenario(tmp.path, sc));
        }

        std::printf("\n");
        std::printf("%-11s %8s %5s %10s %10s %10s %15s %10s %6s %11s %17s %13s\n", "scenario", "files", "dirs",
                    "file_bytes", "gen_ms", "snap_ms", "snap_extra_KiB", "diff_ms", "diffs", "restore_ms",
                    "restore_extra_KiB", "overwrite_KiB");
        for (const Result& r : results) {
            const long long files = static_cast<long long>(r.ndirs) * r.nfiles;
            std::printf("%-11s %8lld %5d %10zu %10.1f %10.1f %15lld %10.1f %6zu %11.1f %17lld %13lld\n",
                        r.name.c_str(), files, r.ndirs, r.fsize, r.gen_ms, r.snap_ms,
                        static_cast<long long>(r.snap_extra_kib), r.diff_ms, r.diff_entries, r.restore_ms,
                        static_cast<long long>(r.restore_extra_kib), static_cast<long long>(r.overwrite_kib));
        }
        std::printf("\nKiB columns are space consumed (free-space decrease, statvfs f_bavail * f_frsize); "
                    "negative means free space grew.\n");
        std::printf("overwrite_KiB is the cost of overwriting one file in place after a snapshot: "
                    "d0000/f0000.bin.\n");

        if (check) {
            std::vector<Gate> gates;
            for (const Result& r : results) {
                if (r.name == "10k-files") {
                    gates.push_back({"snap_10k", r.snap_ms, check_ci ? 5000.0 : 750.0});
                    gates.push_back({"restore_10k", r.restore_ms, check_ci ? 10000.0 : 1750.0});
                } else if (r.name == "100k-files") {
                    gates.push_back({"snap_100k", r.snap_ms, check_ci ? 20000.0 : 5000.0});
                    gates.push_back({"restore_100k", r.restore_ms, check_ci ? 30000.0 : 12500.0});
                }
            }
            std::printf(check_ci ? "\nCI regression gates (relaxed for shared runners):\n"
                                 : "\nregression gates (5x DoD targets):\n");
            bool failed = false;
            for (const Gate& g : gates) {
                const bool ok = g.value_ms <= g.limit_ms;
                if (!ok) {
                    failed = true;
                }
                std::printf("%s %-13s %9.1fms <= %.0fms\n", ok ? "PASS" : "FAIL", g.label.c_str(), g.value_ms,
                            g.limit_ms);
            }
            if (failed) {
                std::fprintf(stderr, "rewind_bench: benchmark gate exceeded\n");
                return 1;
            }
            std::printf("all %zu gates passed\n", gates.size());
        }
    } catch (const std::exception& e) {
        std::fprintf(stderr, "rewind_bench: %s\n", e.what());
        return 1;
    }
    return 0;
}
