#pragma once

// Test helpers in this header live in the global namespace so tests can use
// them unqualified (e.g. `TempDir t;` or `run_cli(...)`) with or without a
// `using namespace rewindfs;`. This rule applies to all helpers added here
// (TempDir now; CliResult/run_cli/BackgroundProc/etc. in later tasks).

#include <cstdlib>
#include <filesystem>
#include <stdexcept>
#include <string>
#include <vector>

#include <unistd.h>

// Creates a unique temporary directory under $TMPDIR (falling back to /tmp)
// and removes it recursively on destruction.
struct TempDir {
    std::filesystem::path path;

    TempDir() {
        const char* tmp = std::getenv("TMPDIR");
        std::string tmpl = std::string(tmp != nullptr && *tmp != '\0' ? tmp : "/tmp");
        if (tmpl.back() != '/') {
            tmpl.push_back('/');
        }
        tmpl += "rewind-test-XXXXXX";

        std::vector<char> buf(tmpl.begin(), tmpl.end());
        buf.push_back('\0');
        if (::mkdtemp(buf.data()) == nullptr) {
            throw std::runtime_error("mkdtemp failed for " + tmpl);
        }
        path = buf.data();
    }

    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }

    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
};
