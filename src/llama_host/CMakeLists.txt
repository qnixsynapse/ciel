include(GNUInstallDirs)

add_executable(ciel-llama-host
    main.cpp
    llama_server_shim.hpp
    llama_server_shim.cpp
    gguf_profile.hpp
    gguf_profile.cpp
)

set_target_properties(ciel-llama-host PROPERTIES
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)

target_include_directories(ciel-llama-host
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
        ${CMAKE_SOURCE_DIR}/src
        ${llama_cpp_SOURCE_DIR}/common
        ${llama_cpp_SOURCE_DIR}/include
        ${llama_cpp_SOURCE_DIR}/tools/server
)

target_link_libraries(ciel-llama-host
    PRIVATE
        ciel_core
        llama-server-impl
        Threads::Threads
)

target_compile_options(ciel-llama-host PRIVATE
    -Wall -Wextra -Wpedantic
)

install(TARGETS ciel-llama-host RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})
