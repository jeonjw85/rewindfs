#pragma once

#include <optional>
#include <string>
#include <vector>

#include <rewind/store.hpp>

namespace rewindfs::run {

struct RunOptions {
    std::vector<std::string> argv;
    std::string message;
    bool rollback = false;
    bool no_snapshot = false;
};

struct RunResult {
    int exit_code = 0;
    std::optional<std::string> snapshot_id;
    bool rolled_back = false;
};

// Takes a pre-run snapshot (unless no_snapshot), runs argv with inherited
// stdio, records the outcome in the snapshot's meta, and optionally restores
// the snapshot when the command exits abnormally.
RunResult run_command(const store::Root& root, const RunOptions& opts);

}  // namespace rewindfs::run
