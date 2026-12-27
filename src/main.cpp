#include <cstring>
#include <iostream>

#include <rewind/version.hpp>

int main(int argc, char** argv) {
    if (argc == 2 && std::strcmp(argv[1], "--version") == 0) {
        std::cout << "rewind " << rewindfs::kVersion << '\n';
        return 0;
    }
    std::cerr << "usage: rewind <command> [options]\n";
    return 2;
}
