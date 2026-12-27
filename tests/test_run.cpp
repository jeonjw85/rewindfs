#ifndef _WIN32
#include <doctest/doctest.h>
#include <nlohmann/json.hpp>
#include <rewind/store.hpp>
#include <fstream>
#include <sys/stat.h>
#include <rewind/fsops.hpp>
#include "helpers.hpp"
using namespace rewindfs; using namespace rewindfs::store; namespace fs = std::filesystem;

static nlohmann::json logj(const fs::path& root) { return nlohmann::json::parse(run_cli({"log", "--json"}, root).out); }

TEST_CASE("run snapshots before, records exit code, propagates status") {
    TempDir t; { std::ofstream(t.path / "a.txt") << "a"; } init_root(t.path, {});
    auto ok = run_cli({"run", "--", "sh", "-c", "echo hi"}, t.path);
    CHECK(ok.exit_code == 0); CHECK(ok.out.find("hi") != std::string::npos);
    CHECK(ok.err.find("rewind: snapshot ") != std::string::npos);
    auto arr = logj(t.path);
    CHECK(arr[0]["kind"] == "pre-run"); CHECK(arr[0]["message"] == "before: sh -c echo hi");
    CHECK(arr[0]["command"]["argv"] == nlohmann::json::array({"sh", "-c", "echo hi"}));
    CHECK(arr[0]["command"]["exit_code"] == 0); CHECK(arr[0]["command"]["duration_ms"].is_number());
    auto bad = run_cli({"run", "-m", "custom", "--", "sh", "-c", "exit 7"}, t.path);
    CHECK(bad.exit_code == 7); CHECK(bad.err.find("rewind: exit 7 — 되돌리려면: rewind restore ") != std::string::npos);
    auto a2 = logj(t.path); CHECK(a2[0]["message"] == "custom"); CHECK(a2[0]["command"]["exit_code"] == 7);
    auto sig = run_cli({"run", "--", "sh", "-c", "kill -TERM $$"}, t.path);
    CHECK(sig.exit_code == 143);
    auto a3 = logj(t.path); CHECK(a3[0]["command"]["signal"] == 15); CHECK(a3[0]["command"]["exit_code"].is_null());
}

TEST_CASE("run --rollback restores on failure only") {
    TempDir t; { std::ofstream(t.path / "a.txt") << "orig"; std::ofstream(t.path / "b.txt") << "keep"; } init_root(t.path, {});
    auto rb = run_cli({"run", "--rollback", "--", "sh", "-c", "echo changed > a.txt; rm b.txt; exit 3"}, t.path);
    CHECK(rb.exit_code == 3); CHECK(rb.err.find("rewind: rolled back to ") != std::string::npos);
    CHECK(fsops::read_file(t.path / "a.txt") == "orig"); CHECK(fsops::read_file(t.path / "b.txt") == "keep");
    auto a = logj(t.path); CHECK(a[0]["kind"] == "pre-restore"); CHECK(a[1]["kind"] == "pre-run");
    auto ok = run_cli({"run", "--rollback", "--", "sh", "-c", "echo new > a.txt"}, t.path);
    // `echo new > a.txt` writes a trailing newline; the change must survive a successful run.
    CHECK(ok.exit_code == 0); CHECK(fsops::read_file(t.path / "a.txt") == "new\n");
    CHECK(logj(t.path)[0]["kind"] == "pre-run");
}

TEST_CASE("run aborts when snapshot fails unless --no-snapshot") {
    TempDir t; { std::ofstream(t.path / "a.txt") << "a"; } init_root(t.path, {});
    chmod((t.path / ".rewind" / "tmp").c_str(), 0500);
    auto fail = run_cli({"run", "--", "sh", "-c", "touch ran.txt"}, t.path);
    CHECK(fail.exit_code == 1); CHECK_FALSE(fs::exists(t.path / "ran.txt"));
    auto skip = run_cli({"run", "--no-snapshot", "--", "sh", "-c", "touch ran.txt"}, t.path);
    CHECK(skip.exit_code == 0); CHECK(fs::exists(t.path / "ran.txt"));
    chmod((t.path / ".rewind" / "tmp").c_str(), 0700);
    auto before = logj(t.path).size();
    CHECK(run_cli({"run", "--no-snapshot", "--", "true"}, t.path).exit_code == 0);
    CHECK(logj(t.path).size() == before);
}

TEST_CASE("run CLI parsing: -- required, verbatim child args, no-snapshot notice") {
    TempDir t; { std::ofstream(t.path / "a.txt") << "a"; } init_root(t.path, {});
    CHECK(run_cli({"run"}, t.path).exit_code == 2);
    CHECK(run_cli({"run", "echo"}, t.path).exit_code == 2);
    CHECK(run_cli({"run", "--bogus", "--", "true"}, t.path).exit_code == 2);
    CHECK(run_cli({"run", "--"}, t.path).exit_code == 2);
    CHECK(run_cli({"run", "--help"}, t.path).exit_code == 0);
    CHECK(run_cli({"help", "run"}, t.path).exit_code == 0);
    // sh keeps the positional arguments verbatim; `printf` alone differs
    // between BSD and GNU in how it consumes a leading "--".
    auto verbatim = run_cli({"run", "--no-snapshot", "--", "sh", "-c",
                             "for a in \"$@\"; do printf '%s|' \"$a\"; done", "sh", "--", "-x", "--rollback"},
                            t.path);
    CHECK(verbatim.exit_code == 0); CHECK(verbatim.out == "--|-x|--rollback|"); CHECK(verbatim.err.empty());
    auto bad = run_cli({"run", "--no-snapshot", "--", "sh", "-c", "exit 5"}, t.path);
    CHECK(bad.exit_code == 5); CHECK(bad.err == "rewind: exit 5\n");
    CHECK(logj(t.path).size() == 1);
    auto empty_msg = run_cli({"run", "-m", "", "--", "true"}, t.path);
    CHECK(empty_msg.exit_code == 0); CHECK(logj(t.path)[0]["message"] == "before: true");
    auto dash_msg = run_cli({"run", "-m", "-dash", "--", "true"}, t.path);
    CHECK(dash_msg.exit_code == 0); CHECK(logj(t.path)[0]["message"] == "-dash");
    auto root_after = run_cli({"run", "--root", t.path.string(), "--no-snapshot", "--", "true"},
                              fs::temp_directory_path());
    CHECK(root_after.exit_code == 0);
    auto missing_root = run_cli({"run", "--", "/nonexistent/rewind-cmd"}, t.path);
    CHECK(missing_root.exit_code == 127);
}
#endif  // !_WIN32
