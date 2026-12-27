cmake_minimum_required(VERSION 3.24)
project(winplatformsmoke LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

set(REPO_ROOT "${CMAKE_CURRENT_LIST_DIR}/../..")
add_executable(platform_smoke smoke.cpp "${REPO_ROOT}/src/platform_win.cpp")
target_include_directories(platform_smoke PRIVATE "${REPO_ROOT}/include")
target_compile_definitions(platform_smoke PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN _WIN32_WINNT=0x0A00)
target_compile_options(platform_smoke PRIVATE /W4 /utf-8 /permissive- /WX)
