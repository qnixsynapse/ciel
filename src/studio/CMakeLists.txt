include(GNUInstallDirs)

find_package(Qt6 6.5 REQUIRED COMPONENTS Widgets Network WebEngineWidgets Multimedia)

if(UNIX AND NOT APPLE)
    find_package(Qt6 6.5 REQUIRED COMPONENTS DBus)
    find_package(LayerShellQt QUIET)
    set(CIEL_STUDIO_PLATFORM_SERVICE_SOURCES
        service/global_shortcut_linux.cpp
        service/screen_capture_linux.cpp
    )
else()
    set(CIEL_STUDIO_PLATFORM_SERVICE_SOURCES
        service/global_shortcut_stub.cpp
        service/screen_capture_stub.cpp
    )
endif()

FetchContent_Declare(
    katex
    URL https://github.com/KaTeX/KaTeX/releases/download/v0.16.11/katex.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE
)
FetchContent_GetProperties(katex)
if(NOT katex_POPULATED)
    FetchContent_Populate(katex)
endif()
file(COPY "${katex_SOURCE_DIR}/" DESTINATION "${CMAKE_BINARY_DIR}/katex_res")

add_executable(ciel-studio
    main.cpp
    main_window.hpp
    main_window.cpp
    ui/markdown_renderer.hpp
    ui/markdown_renderer.cpp
    ui/theme_manager.hpp
    ui/theme_manager.cpp
    bridge/agent_bridge.hpp
    bridge/agent_bridge.cpp
    bridge/acp_client.hpp
    bridge/acp_client.cpp
    service/autostart_manager.hpp
    service/autostart_manager.cpp
    service/global_shortcut_controller.hpp
    service/screen_capture_service.hpp
    ${CIEL_STUDIO_PLATFORM_SERVICE_SOURCES}
    service/tray_fallback_controller.hpp
    service/tray_fallback_controller.cpp
    service/watch_daemon_manager.hpp
    service/watch_daemon_manager.cpp
    service/watch_service.hpp
    service/watch_service.cpp
    service/web_server.hpp
    service/web_server.cpp
    widgets/transformer_orb_widget.hpp
    widgets/transformer_orb_widget.cpp
    widgets/sidebar_widget.hpp
    widgets/sidebar_widget.cpp
    widgets/diff_sidebar_widget.hpp
    widgets/diff_sidebar_widget.cpp
    widgets/composer_bar.hpp
    widgets/composer_bar.cpp
    widgets/quick_ask_popup.hpp
    widgets/quick_ask_popup.cpp
    widgets/dream_view.hpp
    widgets/dream_view.cpp
    widgets/chat_view.hpp
    widgets/chat_view.cpp
    widgets/code_block_widget.hpp
    widgets/code_block_widget.cpp
    widgets/onboarding_dialog.hpp
    widgets/onboarding_dialog.cpp
    widgets/telemetry_dashboard.hpp
    widgets/telemetry_dashboard.cpp
    widgets/settings_page.hpp
    widgets/settings_page.cpp
    widgets/toolsets_page.hpp
    widgets/toolsets_page.cpp
    resources.qrc
)

set_target_properties(ciel-studio PROPERTIES
    AUTOMOC ON
    AUTORCC ON
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)

target_include_directories(ciel-studio
    PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(ciel-studio
    PRIVATE
        ciel_core
        Qt6::Widgets
        Qt6::Network
        Qt6::WebEngineWidgets
        Qt6::Multimedia
        md4c-html
        md4c
)
if(UNIX AND NOT APPLE)
    target_link_libraries(ciel-studio PRIVATE Qt6::DBus)
    if(LayerShellQt_FOUND)
        target_link_libraries(ciel-studio PRIVATE LayerShellQt::Interface)
        target_compile_definitions(ciel-studio PRIVATE CIEL_HAVE_LAYER_SHELL_QT=1)
        if(LayerShellQt_VERSION VERSION_GREATER_EQUAL "6.6.0")
            target_compile_definitions(ciel-studio PRIVATE CIEL_LAYER_SHELL_QT_HAS_ACTIVE_SCREEN=1)
        endif()
    endif()
endif()

target_compile_definitions(ciel-studio
    PRIVATE
        CIEL_KATEX_DIR="${CMAKE_BINARY_DIR}/katex_res"
        CIEL_STUDIO_INSTALL_BIN="${CMAKE_INSTALL_FULL_BINDIR}/ciel-studio"
)

target_compile_options(ciel-studio PRIVATE
    -Wall -Wextra -Wpedantic
)

add_executable(ciel_studio_tests
    ${CMAKE_SOURCE_DIR}/tests/studio_test_main.cpp
    bridge/agent_bridge.hpp
    bridge/agent_bridge.cpp
    bridge/acp_client.hpp
    bridge/acp_client.cpp
    service/autostart_manager.hpp
    service/autostart_manager.cpp
    service/watch_daemon_manager.hpp
    service/watch_daemon_manager.cpp
    ui/theme_manager.hpp
    ui/theme_manager.cpp
    widgets/composer_bar.hpp
    widgets/composer_bar.cpp
    widgets/settings_page.hpp
    widgets/settings_page.cpp
    widgets/sidebar_widget.hpp
    widgets/sidebar_widget.cpp
    widgets/toolsets_page.hpp
    widgets/toolsets_page.cpp
)
set_target_properties(ciel_studio_tests PROPERTIES
    AUTOMOC ON
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_include_directories(ciel_studio_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(ciel_studio_tests PRIVATE
    ciel_core
    Qt6::Widgets
    Qt6::Multimedia
)
target_compile_options(ciel_studio_tests PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG -g)
add_test(NAME ciel_studio_tests COMMAND ciel_studio_tests)

add_executable(ciel_studio_service_tests
    ${CMAKE_SOURCE_DIR}/tests/studio_service_test_main.cpp
    service/autostart_manager.hpp
    service/autostart_manager.cpp
    service/global_shortcut_controller.hpp
    service/screen_capture_service.hpp
    ${CIEL_STUDIO_PLATFORM_SERVICE_SOURCES}
    service/tray_fallback_controller.hpp
    service/tray_fallback_controller.cpp
    service/watch_daemon_manager.hpp
    service/watch_daemon_manager.cpp
    service/watch_service.hpp
    service/watch_service.cpp
    service/web_server.hpp
    service/web_server.cpp
)
set_target_properties(ciel_studio_service_tests PROPERTIES
    AUTOMOC ON
    CXX_STANDARD 20
    CXX_STANDARD_REQUIRED ON
    CXX_EXTENSIONS OFF
)
target_include_directories(ciel_studio_service_tests PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}
)
target_link_libraries(ciel_studio_service_tests PRIVATE
    ciel_core
    Qt6::Core
    Qt6::Gui
    Qt6::Network
)
if(UNIX AND NOT APPLE)
    target_link_libraries(ciel_studio_service_tests PRIVATE Qt6::DBus)
endif()
target_compile_options(ciel_studio_service_tests PRIVATE -Wall -Wextra -Wpedantic -UNDEBUG -g)
add_test(NAME ciel_studio_service_tests COMMAND ciel_studio_service_tests)

install(TARGETS ciel-studio RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR})

install(DIRECTORY ${CMAKE_BINARY_DIR}/katex_res
        DESTINATION ${CMAKE_INSTALL_DATADIR}/ciel-studio)

configure_file(${CMAKE_CURRENT_SOURCE_DIR}/ciel-studio.desktop.in
               ${CMAKE_CURRENT_BINARY_DIR}/ciel-studio.desktop @ONLY)
install(FILES ${CMAKE_CURRENT_BINARY_DIR}/ciel-studio.desktop
        DESTINATION ${CMAKE_INSTALL_DATADIR}/applications)
install(FILES ${CMAKE_CURRENT_SOURCE_DIR}/ciel-studio.metainfo.xml
        DESTINATION ${CMAKE_INSTALL_DATADIR}/metainfo)
install(DIRECTORY ${CMAKE_SOURCE_DIR}/assets/icons/hicolor
        DESTINATION ${CMAKE_INSTALL_DATADIR}/icons)
