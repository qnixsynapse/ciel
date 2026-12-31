cmake_minimum_required(VERSION 3.20)
project(ciel VERSION 0.1.0 LANGUAGES CXX)

if(CMAKE_INSTALL_PREFIX_INITIALIZED_TO_DEFAULT AND DEFINED ENV{HOME} AND NOT "$ENV{HOME}" STREQUAL "")
    set(CMAKE_INSTALL_PREFIX "$ENV{HOME}/.local" CACHE PATH "Default install prefix (~/.local)" FORCE)
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(GNUInstallDirs)

find_package(CURL REQUIRED)
find_package(OpenSSL REQUIRED)
find_package(Threads REQUIRED)
find_package(PkgConfig QUIET)
if(PkgConfig_FOUND)
    pkg_check_modules(LIBSYSTEMD QUIET libsystemd)
endif()

include(FetchContent)
FetchContent_Declare(
    nlohmann_json
    URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_MakeAvailable(nlohmann_json)

set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_CURRENT_SOURCE_DIR}/src/python_worker.py"
)
file(READ "${CMAKE_CURRENT_SOURCE_DIR}/src/python_worker.py" CIEL_PYTHON_WORKER_SCRIPT)
file(MAKE_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}/generated")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/generated/python_worker_script.hpp"
    "#pragma once\n\n"
    "namespace ciel {\n\n"
    "inline constexpr const char* kWorkerScript = R\"PY(${CIEL_PYTHON_WORKER_SCRIPT})PY\";\n\n"
    "} // namespace ciel\n"
)

add_library(ciel_core STATIC
    src/acp_protocol.cpp
    src/acp_server.cpp
    src/config.cpp
    src/engine/hw_probe_linux.cpp
    src/helper_manager.cpp
    src/http_client.cpp
    src/job_sandbox.cpp
    src/markdown.cpp
    src/memory.cpp
    src/path_security.cpp
    src/python_shell.cpp
    src/provider.cpp
    src/provider/anthropic-provider.cpp
    src/provider/llama-provider.cpp
    src/provider/openai-responses-provider.cpp
    src/slot_state.cpp
    src/toolset_config.cpp
    src/toolset_manager.cpp
    src/toolset_mcp_client.cpp
    src/toolset_oauth.cpp
    src/tts.cpp
    src/agent.cpp
    src/tui.cpp
    src/watch/rotating_log.cpp
    src/watch/watch_event.cpp
    src/watch/watch_config.cpp
    src/watch/sources.cpp
    src/watch/webhook_server.cpp
    src/watch/feedback.cpp
    src/watch/triage.cpp
    src/watch/notifier.cpp
    src/watch/tray_sni.cpp
    src/watch/agent_delivery.cpp
    src/watch/watch_daemon.cpp
)

target_include_directories(ciel_core
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    PRIVATE
        ${CMAKE_CURRENT_BINARY_DIR}/generated
)

target_link_libraries(ciel_core
    PUBLIC
        CURL::libcurl
        Threads::Threads
        nlohmann_json::nlohmann_json
    PRIVATE
        OpenSSL::Crypto
)

if(LIBSYSTEMD_FOUND)
    target_compile_definitions(ciel_core PUBLIC CIEL_HAVE_SDBUS=1)
    target_include_directories(ciel_core PUBLIC ${LIBSYSTEMD_INCLUDE_DIRS})
    target_link_libraries(ciel_core PUBLIC ${LIBSYSTEMD_LIBRARIES})
endif()

target_compile_options(ciel_core PRIVATE
    -Wall -Wextra -Wpedantic
)

add_executable(ciel
    src/main.cpp
)

target_link_libraries(ciel PRIVATE ciel_core)
target_compile_options(ciel PRIVATE -Wall -Wextra -Wpedantic)

add_executable(ciel-watch
    src/watch/watch_main.cpp
)

target_link_libraries(ciel-watch PRIVATE ciel_core)
target_compile_options(ciel-watch PRIVATE -Wall -Wextra -Wpedantic)

install(TARGETS ciel ciel-watch RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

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

add_executable(ciel_watch_tests
    tests/watch_test_main.cpp
)
target_link_libraries(ciel_watch_tests PRIVATE ciel_core)
target_compile_options(ciel_watch_tests PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG -g)
add_test(NAME ciel_watch_tests COMMAND ciel_watch_tests)

add_executable(ciel_toolset_oauth_tests
    tests/toolset_oauth_test_main.cpp
)
target_link_libraries(ciel_toolset_oauth_tests PRIVATE ciel_core)
target_compile_options(ciel_toolset_oauth_tests PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG -g)
add_test(NAME ciel_toolset_oauth_tests COMMAND ciel_toolset_oauth_tests)

add_executable(ciel_toolset_mcp_tests
    tests/toolset_mcp_test_main.cpp
)
target_link_libraries(ciel_toolset_mcp_tests PRIVATE ciel_core)
target_compile_options(ciel_toolset_mcp_tests PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG -g)
add_test(NAME ciel_toolset_mcp_tests COMMAND ciel_toolset_mcp_tests)

add_executable(ciel_acp_tests
    tests/acp_test_main.cpp
)
target_link_libraries(ciel_acp_tests PRIVATE ciel_core)
target_compile_options(ciel_acp_tests PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG -g)
add_test(NAME ciel_acp_tests COMMAND ciel_acp_tests)

add_executable(ciel_helper_tests
    tests/helper_test_main.cpp
)
target_link_libraries(ciel_helper_tests PRIVATE ciel_core)
target_compile_options(ciel_helper_tests PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG -g)
add_test(NAME ciel_helper_tests COMMAND ciel_helper_tests)
