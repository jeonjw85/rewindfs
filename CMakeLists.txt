cmake_minimum_required(VERSION 3.24)
project(rewindfs VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(REWIND_SANITIZE "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
if(REWIND_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

enable_testing()

# Core library sources. Later tasks append module translation units here.
set(REWIND_CORE_SOURCES
  src/types.cpp
  src/ignore.cpp
  src/fsops.cpp
  src/store.cpp
  src/run.cpp
  src/watch.cpp
  src/diff.cpp
  src/cli.cpp
)
if(APPLE)
  list(APPEND REWIND_CORE_SOURCES src/platform_macos.cpp)
else()
  message(FATAL_ERROR "No platform backend for this OS yet (only the macOS backend exists)")
endif()

add_library(rewindcore STATIC ${REWIND_CORE_SOURCES})
if(NOT REWIND_CORE_SOURCES)
  # CMake requires at least one compilable source; use a generated placeholder
  # until the first core module is appended to REWIND_CORE_SOURCES.
  file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/rewindcore_stub.cpp"
       "namespace rewindfs {\nvoid rewindcore_stub_anchor() {}\n}  // namespace rewindfs\n")
  target_sources(rewindcore PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/rewindcore_stub.cpp")
endif()
target_include_directories(rewindcore PUBLIC include)
target_include_directories(rewindcore SYSTEM PUBLIC third_party)
target_compile_options(rewindcore PRIVATE -Wall -Wextra -Wpedantic -Werror)
if(APPLE)
  target_link_libraries(rewindcore PUBLIC "-framework CoreServices")
endif()

add_executable(rewind src/main.cpp)
target_link_libraries(rewind PRIVATE rewindcore)
install(TARGETS rewind RUNTIME DESTINATION bin)

add_executable(rewind_bench bench/bench.cpp)
target_link_libraries(rewind_bench PRIVATE rewindcore)
target_compile_options(rewind_bench PRIVATE -Wall -Wextra -Wpedantic -Werror)

add_executable(rewind_tests
  tests/test_main.cpp
  tests/smoke_test.cpp
  tests/test_types.cpp
  tests/test_ignore.cpp
  tests/test_fsops.cpp
  tests/test_store.cpp
  tests/test_diff.cpp
  tests/test_restore.cpp
  tests/test_integration.cpp
  tests/test_run.cpp
  tests/test_watch.cpp
)
target_link_libraries(rewind_tests PRIVATE rewindcore)
target_compile_definitions(rewind_tests PRIVATE REWIND_BIN_PATH="$<TARGET_FILE:rewind>")
add_dependencies(rewind_tests rewind)
add_test(NAME rewind_tests COMMAND rewind_tests)
