cmake_minimum_required(VERSION 3.20)
project(ciel VERSION 0.1.0 LANGUAGES CXX)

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

add_library(ciel_core STATIC
    src/config.cpp
    src/http_client.cpp
    src/markdown.cpp
    src/memory.cpp
    src/path_security.cpp
    src/python_shell.cpp
    src/provider.cpp
    src/provider/llama-provider.cpp
    src/agent.cpp
    src/tui.cpp
)

target_include_directories(ciel_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src
)

target_link_libraries(ciel_core
    PUBLIC
        CURL::libcurl
        Threads::Threads
        nlohmann_json::nlohmann_json
)

target_compile_options(ciel_core PRIVATE
    -Wall -Wextra -Wpedantic
)

add_executable(ciel
    src/main.cpp
)

target_link_libraries(ciel PRIVATE ciel_core)
target_compile_options(ciel PRIVATE -Wall -Wextra -Wpedantic)

enable_testing()

option(BUILD_STUDIO "Build Ciel Studio Qt 6 desktop GUI" ON)
if(BUILD_STUDIO)
    add_subdirectory(src/studio)
endif()

add_executable(ciel_tests
    tests/test_main.cpp
)
target_link_libraries(ciel_tests PRIVATE ciel_core)
target_compile_options(ciel_tests PRIVATE -Wall -Wextra -Wpedantic)
# Keep asserts live in tests regardless of CMAKE_BUILD_TYPE (RelWithDebInfo defines NDEBUG).
target_compile_options(ciel_tests PRIVATE -UNDEBUG -g)
add_test(NAME ciel_tests COMMAND ciel_tests)
