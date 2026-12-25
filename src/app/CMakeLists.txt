add_library(sutty_app STATIC
    app_window.cpp
    app_text.cpp
    app_text.h
    clipboard.h
    clipboard_win32.cpp
    clipboard_win32.h
    command_history.cpp
    command_history.h
    cd_path_prediction.cpp
    cd_path_prediction.h
    tmux_compat.cpp
    tmux_compat.h
    remote_history.cpp
    remote_history.h
    shared_history.cpp
    shared_history.h
    commands.cpp
    connection_draft.cpp
    connection_draft.h
    connection_dialog.cpp
    connection_dialog.h
    connection_dialog_layout.h
    crash_handler.cpp
    crash_handler.h
    host_key_dialog.cpp
    host_key_dialog.h
    host_key_prompt.cpp
    host_key_prompt.h
    ime_backend.h
    ime_backend_win32.cpp
    ime_backend_win32.h
    ime_composition.cpp
    ime_composition.h
    ime_window_placement.cpp
    ime_window_placement.h
    info_dialog.cpp
    info_dialog.h
    launch_options.cpp
    launch_options.h
    putty_session_registry.cpp
    putty_session_registry.h
    putty_launch.cpp
    putty_launch.h
    pane_layout.cpp
    pane_layout.h
    pane_tree.cpp
    pane_tree.h
    session_tab.h
    search_highlight.cpp
    search_highlight.h
    paste_safety.cpp
    paste_safety.h
    selection_text.cpp
    selection_text.h
    shell_layout.cpp
    startup.cpp
    startup.h
    terminal_view_model.cpp
    word_classifier.cpp
    word_classifier.h
)

target_include_directories(sutty_app
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(sutty_app
    PUBLIC
        sutty::core
        sutty::platform_win32
        sutty::render
        sutty::session
        sutty::terminal
        user32
        gdi32
        imm32
        advapi32
        shell32
)

sutty_apply_win7_defaults(sutty_app)

if(BUILD_TESTING)
    # The window-level recovery test drives AppWindow's own renderer through
    # renderer_for_testing(); the accessor and D2DRenderer hooks must agree.
    target_compile_definitions(sutty_app PRIVATE SUTTY_D2D_TEST_HOOKS)
endif()

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/sutty.rc.in"
    "${CMAKE_CURRENT_BINARY_DIR}/sutty.rc"
    @ONLY
)

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/sutty.manifest"
    "${CMAKE_CURRENT_BINARY_DIR}/sutty.manifest"
    COPYONLY
)

add_executable(sutty WIN32
    main.cpp
    "${CMAKE_CURRENT_BINARY_DIR}/sutty.rc"
)

target_link_libraries(sutty PRIVATE sutty_app)

sutty_apply_win7_defaults(sutty)
sutty_set_subsystem(sutty WINDOWS)
target_link_options(sutty PRIVATE /MANIFEST:NO)

add_executable(sutty_smoke
    smoke_main.cpp
)

target_link_libraries(sutty_smoke PRIVATE sutty::core)

sutty_apply_win7_defaults(sutty_smoke)
sutty_set_subsystem(sutty_smoke CONSOLE)

add_executable(sutty_deps_probe
    deps_probe_main.cpp
)

target_link_libraries(sutty_deps_probe
    PRIVATE
        sutty::vterm
        sutty::libssh2
        sutty::openssl
        ${SUTTY_ZLIB_TARGET}
)

sutty_apply_win7_defaults(sutty_deps_probe)
sutty_set_subsystem(sutty_deps_probe CONSOLE)
