cmake_minimum_required(VERSION 3.20)
project(tensoharness VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

find_package(CURL REQUIRED)
find_package(Threads REQUIRED)

include(FetchContent)
FetchContent_Declare(
    nlohmann_json
    URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(nlohmann_json)

add_library(tensoharness_core STATIC
    src/config.cpp
    src/http_client.cpp
    src/markdown.cpp
    src/memory_client.cpp
    src/python_shell.cpp
    src/agent.cpp
    src/tui.cpp
)

target_include_directories(tensoharness_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(tensoharness_core
    PUBLIC
        CURL::libcurl
        Threads::Threads
        nlohmann_json::nlohmann_json
)

target_compile_options(tensoharness_core PRIVATE
    -Wall -Wextra -Wpedantic
)

add_executable(tensoharness
    src/main.cpp
)

target_link_libraries(tensoharness PRIVATE tensoharness_core)
target_compile_options(tensoharness PRIVATE -Wall -Wextra -Wpedantic)

enable_testing()
add_executable(tensoharness_tests
    tests/test_main.cpp
)
target_link_libraries(tensoharness_tests PRIVATE tensoharness_core)
target_compile_options(tensoharness_tests PRIVATE -Wall -Wextra -Wpedantic)
add_test(NAME tensoharness_tests COMMAND tensoharness_tests)
