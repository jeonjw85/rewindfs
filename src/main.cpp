#include <cstdio>
#include <exception>

#include <rewind/cli.hpp>
#include <rewind/types.hpp>

int main(int argc, char** argv) {
    try {
        return rewindfs::cli::run(argc, argv);
    } catch (const rewindfs::UsageError& e) {
        fprintf(stderr, "rewind: %s\n", e.what());
        return 2;
    } catch (const std::exception& e) {
        fprintf(stderr, "rewind: %s\n", e.what());
        return 1;
    }
}
