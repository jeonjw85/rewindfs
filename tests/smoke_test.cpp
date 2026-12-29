#include <doctest/doctest.h>
#include <string>
#include <rewind/version.hpp>
TEST_CASE("version is 0.3.1") { CHECK(std::string(rewindfs::kVersion) == "0.3.1"); }
