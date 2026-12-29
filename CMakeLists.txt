cmake_minimum_required(VERSION 3.24)
project(rewindfs VERSION 0.3.1 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(REWIND_SANITIZE "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
if(REWIND_SANITIZE)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

if(MSVC)
  set(REWIND_WARN_FLAGS /W4 /utf-8 /permissive- /WX)
  add_compile_definitions(_CRT_SECURE_NO_WARNINGS)
  # UTF-8 process code page (argv, std::filesystem narrow paths, console output).
  function(rewind_embed_manifest target)
    target_link_options(${target} PRIVATE "/MANIFESTINPUT:${CMAKE_CURRENT_SOURCE_DIR}/src/windows.manifest")
  endfunction()
else()
  function(rewind_embed_manifest target)
  endfunction()
  set(REWIND_WARN_FLAGS -Wall -Wextra -Wpedantic -Werror)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    include(CheckCXXCompilerFlag)
    # GCC and Clang 18+ treat omitted fields in C++20 designated initializers
    # as warnings; they are intentional (remaining members use their default
    # initializers). Probe each flag so older compilers stay happy.
    check_cxx_compiler_flag(-Wno-missing-field-initializers REWIND_CC_HAS_NO_MISSING_FIELD_INIT)
    if(REWIND_CC_HAS_NO_MISSING_FIELD_INIT)
      list(APPEND REWIND_WARN_FLAGS -Wno-missing-field-initializers)
    endif()
    check_cxx_compiler_flag(-Wno-missing-designated-field-initializers REWIND_CC_HAS_NO_MISSING_DESIGNATED_INIT)
    if(REWIND_CC_HAS_NO_MISSING_DESIGNATED_INIT)
      list(APPEND REWIND_WARN_FLAGS -Wno-missing-designated-field-initializers)
    endif()
  endif()
endif()

enable_testing()

# Core library sources. Later tasks append module translation units here.
set(REWIND_CORE_SOURCES
  src/types.cpp
  src/ignore.cpp
  src/fsops.cpp
  src/store.cpp
  src/run.cpp
  src/watch_common.cpp
  src/diff.cpp
  src/cli.cpp
)
if(APPLE)
  list(APPEND REWIND_CORE_SOURCES src/platform_macos.cpp src/watch_mac.cpp)
elseif(WIN32)
  list(APPEND REWIND_CORE_SOURCES src/platform_win.cpp src/watch_win.cpp)
elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  list(APPEND REWIND_CORE_SOURCES src/platform_linux.cpp src/watch_linux.cpp)
else()
  message(FATAL_ERROR "No platform backend for this OS yet")
endif()

add_library(rewindcore STATIC ${REWIND_CORE_SOURCES})
target_include_directories(rewindcore PUBLIC include)
target_include_directories(rewindcore SYSTEM PUBLIC third_party)
target_compile_options(rewindcore PRIVATE ${REWIND_WARN_FLAGS})
if(APPLE)
  target_link_libraries(rewindcore PUBLIC "-framework CoreServices")
endif()

add_executable(rewind src/main.cpp)
rewind_embed_manifest(rewind)
target_link_libraries(rewind PRIVATE rewindcore)
install(TARGETS rewind RUNTIME DESTINATION bin)

add_executable(rewind_bench bench/bench.cpp)
rewind_embed_manifest(rewind_bench)
target_link_libraries(rewind_bench PRIVATE rewindcore)
target_compile_options(rewind_bench PRIVATE ${REWIND_WARN_FLAGS})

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
  tests/test_windows.cpp
  tests/test_linux.cpp
)
rewind_embed_manifest(rewind_tests)
target_link_libraries(rewind_tests PRIVATE rewindcore)
if(NOT WIN32)
  target_compile_definitions(rewind_tests PRIVATE REWIND_BIN_PATH="$<TARGET_FILE:rewind>")
else()
  target_compile_options(rewind_tests PRIVATE /utf-8)
endif()
add_dependencies(rewind_tests rewind)
add_test(NAME rewind_tests COMMAND rewind_tests)
