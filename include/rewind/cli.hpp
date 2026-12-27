#pragma once

namespace rewindfs::cli {

// Parses argv, dispatches to the requested command and returns the process
// exit code. Usage errors are reported by throwing UsageError; other failures
// throw std::exception-derived errors.
int run(int argc, char** argv);

}  // namespace rewindfs::cli
