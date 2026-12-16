# Idempotently apply ordered *.patch files from PATCH_DIR into SRC_DIR.
# Invoked by CMake FetchContent PATCH_COMMAND and configure-time check.

if(NOT DEFINED SRC_DIR OR NOT DEFINED PATCH_DIR)
    message(FATAL_ERROR "apply_patches.cmake requires -DSRC_DIR=... and -DPATCH_DIR=...")
endif()

if(NOT EXISTS "${PATCH_DIR}")
    return()
endif()

file(GLOB _patches LIST_DIRECTORIES false "${PATCH_DIR}/*.patch")
list(SORT _patches)

if(NOT _patches)
    return()
endif()

find_program(_GIT_EXECUTABLE git REQUIRED)

foreach(_patch IN LISTS _patches)
    get_filename_component(_patch_name "${_patch}" NAME)

    # Check if already applied (reverse check succeeds)
    execute_process(
        COMMAND "${_GIT_EXECUTABLE}" -C "${SRC_DIR}" apply --reverse --check "${_patch}"
        RESULT_VARIABLE _rev_res
        OUTPUT_QUIET
        ERROR_QUIET
    )
    if(_rev_res EQUAL 0)
        message(STATUS "llama.cpp patch already applied: ${_patch_name}")
        continue()
    endif()

    # Check if patch applies cleanly
    execute_process(
        COMMAND "${_GIT_EXECUTABLE}" -C "${SRC_DIR}" apply --check "${_patch}"
        RESULT_VARIABLE _chk_res
        ERROR_VARIABLE _chk_err
    )
    if(NOT _chk_res EQUAL 0)
        message(FATAL_ERROR "Failed to apply llama.cpp patch ${_patch_name}:\n${_chk_err}")
    endif()

    execute_process(
        COMMAND "${_GIT_EXECUTABLE}" -C "${SRC_DIR}" apply "${_patch}"
        RESULT_VARIABLE _app_res
        ERROR_VARIABLE _app_err
    )
    if(NOT _app_res EQUAL 0)
        message(FATAL_ERROR "git apply failed for ${_patch_name}:\n${_app_err}")
    endif()
    message(STATUS "Applied llama.cpp patch: ${_patch_name}")
endforeach()
