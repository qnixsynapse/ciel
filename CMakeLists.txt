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

add_library(ciel_core STATIC
    src/config.cpp
    src/engine/fit_planner.cpp
    src/engine/hf_hub.cpp
    src/engine/hw_probe_linux.cpp
    src/http_client.cpp
    src/job_sandbox.cpp
    src/markdown.cpp
    src/memory.cpp
    src/path_security.cpp
    src/python_shell.cpp
    src/provider.cpp
    src/provider/llama-provider.cpp
    src/slot_state.cpp
    src/tts.cpp
    src/agent.cpp
    src/tui.cpp
    src/watch/rotating_log.cpp
    src/watch/watch_event.cpp
    src/watch/watch_config.cpp
    src/watch/sources.cpp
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
)

target_link_libraries(ciel_core
    PUBLIC
        CURL::libcurl
        Threads::Threads
        nlohmann_json::nlohmann_json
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

option(CIEL_ENABLE_EMBEDDED_LLAMA "Build embedded llama.cpp host pinned to v1.1.1" ON)
if(CIEL_ENABLE_EMBEDDED_LLAMA)
    set(LLAMA_BUILD_COMMON ON CACHE BOOL "" FORCE)
    set(LLAMA_BUILD_TOOLS ON CACHE BOOL "" FORCE)
    set(LLAMA_BUILD_SERVER ON CACHE BOOL "" FORCE)
    set(LLAMA_BUILD_TESTS OFF CACHE BOOL "" FORCE)
    set(LLAMA_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
    set(LLAMA_BUILD_APP OFF CACHE BOOL "" FORCE)
    set(LLAMA_BUILD_UI OFF CACHE BOOL "" FORCE)
    set(LLAMA_CONNECT OFF CACHE BOOL "" FORCE)
    set(LLAMA_TOOLS_INSTALL OFF CACHE BOOL "" FORCE)
    set(LLAMA_TESTS_INSTALL OFF CACHE BOOL "" FORCE)

    # Allow CUDA, HIP, and Vulkan explicitly; auto-detect if none are specified.
    if(NOT DEFINED GGML_CUDA AND NOT DEFINED GGML_HIP AND NOT DEFINED GGML_VULKAN)
        find_package(CUDAToolkit QUIET)
        if(CUDAToolkit_FOUND)
            set(GGML_CUDA ON CACHE BOOL "" FORCE)
        elseif(EXISTS "/opt/rocm/lib/cmake/hip/hip-config.cmake" OR DEFINED ENV{ROCM_PATH})
            set(GGML_HIP ON CACHE BOOL "" FORCE)
            if(EXISTS "/opt/rocm")
                list(APPEND CMAKE_PREFIX_PATH "/opt/rocm")
            endif()
        else()
            find_package(Vulkan QUIET)
            find_program(CIEL_GLSLC_EXECUTABLE glslc QUIET)
            if(Vulkan_FOUND AND CIEL_GLSLC_EXECUTABLE)
                set(GGML_VULKAN ON CACHE BOOL "" FORCE)
            endif()
        endif()
    elseif(GGML_HIP AND EXISTS "/opt/rocm")
        list(APPEND CMAKE_PREFIX_PATH "/opt/rocm")
    endif()

    if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/../llama.cpp_upstream/.git")
        set(CIEL_LLAMA_GIT_REPO "file://${CMAKE_CURRENT_SOURCE_DIR}/../llama.cpp_upstream")
    else()
        set(CIEL_LLAMA_GIT_REPO "https://github.com/ggml-org/llama.cpp.git")
    endif()

    FetchContent_Declare(
        llama_cpp
        GIT_REPOSITORY "${CIEL_LLAMA_GIT_REPO}"
        GIT_TAG v1.1.1
        GIT_SHALLOW TRUE
        PATCH_COMMAND "${CMAKE_COMMAND}"
            "-DSRC_DIR=<SOURCE_DIR>"
            "-DPATCH_DIR=${CMAKE_CURRENT_SOURCE_DIR}/patches"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/apply_patches.cmake"
    )
    FetchContent_MakeAvailable(llama_cpp)

    # Re-run idempotent patch check on reconfigure in case new patches were added.
    execute_process(
        COMMAND "${CMAKE_COMMAND}"
            "-DSRC_DIR=${llama_cpp_SOURCE_DIR}"
            "-DPATCH_DIR=${CMAKE_CURRENT_SOURCE_DIR}/patches"
            -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/apply_patches.cmake"
        RESULT_VARIABLE _ciel_patch_res
    )
    if(NOT _ciel_patch_res EQUAL 0)
        message(FATAL_ERROR "Failed to apply llama.cpp patches from ${CMAKE_CURRENT_SOURCE_DIR}/patches")
    endif()

    add_subdirectory(src/llama_host)
endif()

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
