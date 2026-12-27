#include <doctest/doctest.h>
#include <rewind/version.hpp>
TEST_CASE("version is 0.1.0") { CHECK(std::string(rewindfs::kVersion) == "0.1.0"); }
