# R-11: all GUI tests run through this launcher. It holds a global named
# mutex across independent CTest processes (Release/Debug or CI shards).
add_executable(sutty_gui_test_launcher
    gui_test_launcher.cpp
)
sutty_apply_win7_defaults(sutty_gui_test_launcher)
sutty_set_subsystem(sutty_gui_test_launcher CONSOLE)

add_executable(sutty_version_test
    version_test.cpp
)

target_link_libraries(sutty_version_test PRIVATE sutty::core)

sutty_apply_win7_defaults(sutty_version_test)
sutty_set_subsystem(sutty_version_test CONSOLE)

add_test(
    NAME sutty_version_contract
    COMMAND $<TARGET_FILE:sutty_version_test>
)
set_tests_properties(sutty_version_contract PROPERTIES
    TIMEOUT 30
)

add_executable(sutty_app_text_test
    app_text_test.cpp
)
target_link_libraries(sutty_app_text_test PRIVATE sutty_app)
sutty_apply_win7_defaults(sutty_app_text_test)
sutty_set_subsystem(sutty_app_text_test CONSOLE)
add_test(
    NAME sutty_app_text
    COMMAND $<TARGET_FILE:sutty_app_text_test>
)
set_tests_properties(sutty_app_text PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "about_text=ok"
    FAIL_REGULAR_EXPRESSION "FAIL "
)

add_executable(sutty_command_history_test
    command_history_test.cpp
)
target_link_libraries(sutty_command_history_test PRIVATE sutty_app)
target_compile_definitions(sutty_command_history_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_command_history_test)
sutty_set_subsystem(sutty_command_history_test CONSOLE)
add_test(
    NAME sutty_command_history
    COMMAND $<TARGET_FILE:sutty_command_history_test>
)
set_tests_properties(sutty_command_history PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "command_history .* exit=0"
    FAIL_REGULAR_EXPRESSION "FAIL |exit=1"
)

add_executable(sutty_launch_options_test
    launch_options_test.cpp
)
target_link_libraries(sutty_launch_options_test PRIVATE sutty_app)
sutty_apply_win7_defaults(sutty_launch_options_test)
sutty_set_subsystem(sutty_launch_options_test CONSOLE)
add_test(
    NAME sutty_launch_options
    COMMAND $<TARGET_FILE:sutty_launch_options_test>
)
set_tests_properties(sutty_launch_options PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "launch_options exit=0"
    FAIL_REGULAR_EXPRESSION "FAIL |exit=1"
)

add_executable(sutty_putty_session_registry_test
    putty_session_registry_test.cpp
)
target_link_libraries(sutty_putty_session_registry_test PRIVATE sutty_app)
sutty_apply_win7_defaults(sutty_putty_session_registry_test)
sutty_set_subsystem(sutty_putty_session_registry_test CONSOLE)
add_test(
    NAME sutty_putty_session_registry
    COMMAND $<TARGET_FILE:sutty_putty_session_registry_test>
)
set_tests_properties(sutty_putty_session_registry PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "putty_session_registry .*exit=0"
    FAIL_REGULAR_EXPRESSION "FAIL |exit=1"
)


add_executable(sutty_putty_launch_test
    putty_launch_test.cpp
)
target_link_libraries(sutty_putty_launch_test PRIVATE sutty_app)
sutty_apply_win7_defaults(sutty_putty_launch_test)
sutty_set_subsystem(sutty_putty_launch_test CONSOLE)
add_test(
    NAME sutty_putty_launch
    COMMAND $<TARGET_FILE:sutty_putty_launch_test>
)
set_tests_properties(sutty_putty_launch PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "putty_launch .*exit=0"
    FAIL_REGULAR_EXPRESSION "FAIL |exit=1"
)

add_executable(sutty_startup_launch_test
    startup_launch_test.cpp
)
target_link_libraries(sutty_startup_launch_test PRIVATE sutty_app)
sutty_apply_win7_defaults(sutty_startup_launch_test)
sutty_set_subsystem(sutty_startup_launch_test CONSOLE)
add_test(
    NAME sutty_startup_launch
    COMMAND $<TARGET_FILE:sutty_startup_launch_test>
)
set_tests_properties(sutty_startup_launch PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "startup_launch .*exit=0"
    FAIL_REGULAR_EXPRESSION "FAIL |exit=1"
)

add_executable(sutty_startup_putty_ui_test
    startup_putty_ui_test.cpp
)
target_link_libraries(sutty_startup_putty_ui_test PRIVATE sutty_app)
sutty_apply_win7_defaults(sutty_startup_putty_ui_test)
sutty_set_subsystem(sutty_startup_putty_ui_test CONSOLE)
add_test(
    NAME sutty_startup_putty_ui
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_startup_putty_ui_test>
)
set_tests_properties(sutty_startup_putty_ui PROPERTIES
    TIMEOUT 60
    PASS_REGULAR_EXPRESSION "startup_putty_ui .*exit=0"
    FAIL_REGULAR_EXPRESSION "FAIL |exit=1"
)

add_executable(sutty_cd_path_prediction_test
    cd_path_prediction_test.cpp
)
target_link_libraries(sutty_cd_path_prediction_test PRIVATE sutty_app)
sutty_apply_win7_defaults(sutty_cd_path_prediction_test)
sutty_set_subsystem(sutty_cd_path_prediction_test CONSOLE)
add_test(
    NAME sutty_cd_path_prediction
    COMMAND $<TARGET_FILE:sutty_cd_path_prediction_test>
)
set_tests_properties(sutty_cd_path_prediction PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "cd_path_prediction .* exit=0"
    FAIL_REGULAR_EXPRESSION "FAIL |exit=1"
)

add_executable(sutty_tmux_compat_test
    tmux_compat_test.cpp
)
target_link_libraries(sutty_tmux_compat_test PRIVATE sutty_app)
sutty_apply_win7_defaults(sutty_tmux_compat_test)
sutty_set_subsystem(sutty_tmux_compat_test CONSOLE)
add_test(
    NAME sutty_tmux_compat
    COMMAND $<TARGET_FILE:sutty_tmux_compat_test>
)
set_tests_properties(sutty_tmux_compat PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "tmux_compat .* exit=0"
    FAIL_REGULAR_EXPRESSION "FAIL |exit=1"
)

add_executable(sutty_app_window_history_test
    app_window_history_test.cpp
)
target_link_libraries(sutty_app_window_history_test PRIVATE sutty_app)
target_compile_definitions(sutty_app_window_history_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_app_window_history_test)
sutty_set_subsystem(sutty_app_window_history_test CONSOLE)

add_test(
    NAME sutty_app_window_history
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_app_window_history_test>
)
set_tests_properties(sutty_app_window_history PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "app_window_history .* exit=0"
    FAIL_REGULAR_EXPRESSION "FAIL |exit=1"
)

add_executable(sutty_app_window_tmux_compat_test
    app_window_tmux_compat_test.cpp
)
target_link_libraries(sutty_app_window_tmux_compat_test PRIVATE sutty_app)
target_compile_definitions(sutty_app_window_tmux_compat_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_app_window_tmux_compat_test)
sutty_set_subsystem(sutty_app_window_tmux_compat_test CONSOLE)

add_test(
    NAME sutty_app_window_tmux_compat
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_app_window_tmux_compat_test>
)
set_tests_properties(sutty_app_window_tmux_compat PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "app_window_tmux_compat .* exit=0"
    FAIL_REGULAR_EXPRESSION "FAIL |exit=1"
)

add_executable(sutty_app_window_history_real_acceptance_test
    app_window_history_real_acceptance_test.cpp
)
target_link_libraries(sutty_app_window_history_real_acceptance_test PRIVATE sutty_app)
target_compile_definitions(sutty_app_window_history_real_acceptance_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_app_window_history_real_acceptance_test)
sutty_set_subsystem(sutty_app_window_history_real_acceptance_test CONSOLE)

add_test(
    NAME sutty_app_window_history_real_acceptance
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_app_window_history_real_acceptance_test>
)
set_tests_properties(sutty_app_window_history_real_acceptance PROPERTIES
    TIMEOUT 90
    PASS_REGULAR_EXPRESSION "history_real_acceptance .* exit=0"
    FAIL_REGULAR_EXPRESSION "FAIL "
    SKIP_RETURN_CODE 77
)

add_executable(sutty_app_window_cd_prediction_real_acceptance_test
    app_window_cd_prediction_real_acceptance_test.cpp
)
target_link_libraries(sutty_app_window_cd_prediction_real_acceptance_test PRIVATE sutty_app)
target_compile_definitions(sutty_app_window_cd_prediction_real_acceptance_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_app_window_cd_prediction_real_acceptance_test)
sutty_set_subsystem(sutty_app_window_cd_prediction_real_acceptance_test CONSOLE)

add_test(
    NAME sutty_app_window_cd_prediction_real_acceptance
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_app_window_cd_prediction_real_acceptance_test>
)
set_tests_properties(sutty_app_window_cd_prediction_real_acceptance PROPERTIES
    TIMEOUT 120
    PASS_REGULAR_EXPRESSION "cd_real_acceptance .* exit=0"
    FAIL_REGULAR_EXPRESSION "FAIL "
    SKIP_RETURN_CODE 77
)

add_executable(sutty_app_window_tmux_real_acceptance_test
    app_window_tmux_real_acceptance_test.cpp
)
target_link_libraries(sutty_app_window_tmux_real_acceptance_test PRIVATE sutty_app)
target_compile_definitions(sutty_app_window_tmux_real_acceptance_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_app_window_tmux_real_acceptance_test)
sutty_set_subsystem(sutty_app_window_tmux_real_acceptance_test CONSOLE)

add_test(
    NAME sutty_app_window_tmux_real_acceptance
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_app_window_tmux_real_acceptance_test>
)
set_tests_properties(sutty_app_window_tmux_real_acceptance PROPERTIES
    TIMEOUT 120
    PASS_REGULAR_EXPRESSION "tmux_real_acceptance .* exit=0"
    FAIL_REGULAR_EXPRESSION "FAIL "
    SKIP_RETURN_CODE 77
)

add_executable(sutty_pane_tree_test
    pane_tree_test.cpp
)
target_link_libraries(sutty_pane_tree_test PRIVATE sutty_app)
sutty_apply_win7_defaults(sutty_pane_tree_test)
sutty_set_subsystem(sutty_pane_tree_test CONSOLE)
add_test(
    NAME sutty_pane_tree
    COMMAND $<TARGET_FILE:sutty_pane_tree_test>
)
set_tests_properties(sutty_pane_tree PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "pane_tree=ok"
    FAIL_REGULAR_EXPRESSION "FAIL "
)

add_executable(sutty_pane_layout_test
    pane_layout_test.cpp
)
target_link_libraries(sutty_pane_layout_test PRIVATE sutty_app)
sutty_apply_win7_defaults(sutty_pane_layout_test)
sutty_set_subsystem(sutty_pane_layout_test CONSOLE)
add_test(
    NAME sutty_pane_layout
    COMMAND $<TARGET_FILE:sutty_pane_layout_test>
)
set_tests_properties(sutty_pane_layout PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "pane_layout=ok"
    FAIL_REGULAR_EXPRESSION "FAIL "
)

add_executable(sutty_diagnostics_test
    diagnostics_test.cpp
)
target_link_libraries(sutty_diagnostics_test PRIVATE sutty::core)
sutty_apply_win7_defaults(sutty_diagnostics_test)
sutty_set_subsystem(sutty_diagnostics_test CONSOLE)

add_test(
    NAME sutty_diagnostics
    COMMAND $<TARGET_FILE:sutty_diagnostics_test>
)
set_tests_properties(sutty_diagnostics PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "diagnostics_contract .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_secure_wipe_test
    secure_wipe_test.cpp
)
target_link_libraries(sutty_secure_wipe_test PRIVATE sutty::core)
sutty_apply_win7_defaults(sutty_secure_wipe_test)
sutty_set_subsystem(sutty_secure_wipe_test CONSOLE)

add_test(
    NAME sutty_secure_wipe
    COMMAND $<TARGET_FILE:sutty_secure_wipe_test>
)
set_tests_properties(sutty_secure_wipe PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "secure_wipe .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_test(
    NAME sutty_smoke_version
    COMMAND $<TARGET_FILE:sutty_smoke> --version
)
set_tests_properties(sutty_smoke_version PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "sutty [0-9]+\\.[0-9]+\\.[0-9]+"
)

add_test(
    NAME sutty_deps_probe
    COMMAND $<TARGET_FILE:sutty_deps_probe>
)
set_tests_properties(sutty_deps_probe PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "libvterm=link-ok"
    FAIL_REGULAR_EXPRESSION "create-failed"
)

add_executable(sutty_crash_handler_test
    crash_handler_test.cpp
)
target_link_libraries(sutty_crash_handler_test PRIVATE sutty_app)
sutty_apply_win7_defaults(sutty_crash_handler_test)
sutty_set_subsystem(sutty_crash_handler_test CONSOLE)

add_test(
    NAME sutty_crash_handler
    COMMAND $<TARGET_FILE:sutty_crash_handler_test>
)
set_tests_properties(sutty_crash_handler PROPERTIES
    TIMEOUT 60
    SKIP_RETURN_CODE 77
    PASS_REGULAR_EXPRESSION "crash_handler .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_terminal_contract_test
    terminal_contract_test.cpp
)
target_link_libraries(sutty_terminal_contract_test PRIVATE sutty::terminal sutty::ssh)
target_compile_definitions(sutty_terminal_contract_test
    PRIVATE
        SUTTY_SCREEN_MODEL_TEST_HOOKS
)
sutty_apply_win7_defaults(sutty_terminal_contract_test)
sutty_set_subsystem(sutty_terminal_contract_test CONSOLE)

add_test(
    NAME sutty_terminal_contract
    COMMAND $<TARGET_FILE:sutty_terminal_contract_test>
)
set_tests_properties(sutty_terminal_contract PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "terminal_contract .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_selection_text_test
    selection_text_test.cpp
)
target_link_libraries(sutty_selection_text_test PRIVATE sutty_app)
sutty_apply_win7_defaults(sutty_selection_text_test)
sutty_set_subsystem(sutty_selection_text_test CONSOLE)

add_test(
    NAME sutty_selection_text
    COMMAND $<TARGET_FILE:sutty_selection_text_test>
)
set_tests_properties(sutty_selection_text PROPERTIES
    TIMEOUT 10
    PASS_REGULAR_EXPRESSION "selection_text .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_paste_safety_test
    paste_safety_test.cpp
)
target_link_libraries(sutty_paste_safety_test PRIVATE sutty_app)
sutty_apply_win7_defaults(sutty_paste_safety_test)
sutty_set_subsystem(sutty_paste_safety_test CONSOLE)

add_test(
    NAME sutty_paste_safety
    COMMAND $<TARGET_FILE:sutty_paste_safety_test>
)
set_tests_properties(sutty_paste_safety PROPERTIES
    TIMEOUT 10
    PASS_REGULAR_EXPRESSION "paste_safety .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_terminal_memory_test
    terminal_memory_test.cpp
)
target_link_libraries(sutty_terminal_memory_test PRIVATE sutty::terminal)
sutty_apply_win7_defaults(sutty_terminal_memory_test)
sutty_set_subsystem(sutty_terminal_memory_test CONSOLE)

add_test(
    NAME sutty_terminal_memory
    COMMAND $<TARGET_FILE:sutty_terminal_memory_test>
)
set_tests_properties(sutty_terminal_memory PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "terminal_memory .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_session_worker_contract_test
    session_worker_contract_test.cpp
)
target_link_libraries(sutty_session_worker_contract_test PRIVATE sutty::session)
sutty_apply_win7_defaults(sutty_session_worker_contract_test)
sutty_set_subsystem(sutty_session_worker_contract_test CONSOLE)

add_test(
    NAME sutty_session_worker_contract
    COMMAND $<TARGET_FILE:sutty_session_worker_contract_test>
)
set_tests_properties(sutty_session_worker_contract PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "session_worker_contract .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_session_frame_gate_test
    session_frame_gate_test.cpp
)
target_link_libraries(sutty_session_frame_gate_test PRIVATE sutty::session)
sutty_apply_win7_defaults(sutty_session_frame_gate_test)
sutty_set_subsystem(sutty_session_frame_gate_test CONSOLE)

add_test(
    NAME sutty_session_frame_gate
    COMMAND $<TARGET_FILE:sutty_session_frame_gate_test>
)
set_tests_properties(sutty_session_frame_gate PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "session_frame_gate .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_ssh_session_contract_test
    ssh_session_contract_test.cpp
)
target_link_libraries(sutty_ssh_session_contract_test PRIVATE sutty::ssh)
sutty_apply_win7_defaults(sutty_ssh_session_contract_test)
sutty_set_subsystem(sutty_ssh_session_contract_test CONSOLE)

add_test(
    NAME sutty_ssh_session_contract
    COMMAND $<TARGET_FILE:sutty_ssh_session_contract_test>
)
set_tests_properties(sutty_ssh_session_contract PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "ssh_session_contract .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_libssh2_session_contract_test
    libssh2_session_contract_test.cpp
)
target_link_libraries(sutty_libssh2_session_contract_test PRIVATE sutty::ssh psapi)
sutty_apply_win7_defaults(sutty_libssh2_session_contract_test)
sutty_set_subsystem(sutty_libssh2_session_contract_test CONSOLE)

add_test(
    NAME sutty_libssh2_session_contract
    COMMAND $<TARGET_FILE:sutty_libssh2_session_contract_test>
)
set_tests_properties(sutty_libssh2_session_contract PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "libssh2_session_contract .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_ssh_release_retry_test
    ssh_release_retry_test.cpp
)
target_link_libraries(sutty_ssh_release_retry_test PRIVATE sutty::ssh)
sutty_apply_win7_defaults(sutty_ssh_release_retry_test)
sutty_set_subsystem(sutty_ssh_release_retry_test CONSOLE)

add_test(
    NAME sutty_ssh_release_retry
    COMMAND $<TARGET_FILE:sutty_ssh_release_retry_test>
)
set_tests_properties(sutty_ssh_release_retry PROPERTIES
    TIMEOUT 10
    PASS_REGULAR_EXPRESSION "ssh_release_retry .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_session_worker_jump_test
    session_worker_jump_test.cpp
)
target_link_libraries(sutty_session_worker_jump_test PRIVATE sutty::session)
sutty_apply_win7_defaults(sutty_session_worker_jump_test)
sutty_set_subsystem(sutty_session_worker_jump_test CONSOLE)

add_test(
    NAME sutty_session_worker_jump
    COMMAND $<TARGET_FILE:sutty_session_worker_jump_test>
)
set_tests_properties(sutty_session_worker_jump PROPERTIES
    TIMEOUT 60
    PASS_REGULAR_EXPRESSION "session_worker_jump .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
    SKIP_RETURN_CODE 77
)

add_executable(sutty_jump_tunnel_contract_test
    jump_tunnel_contract_test.cpp
)
target_link_libraries(sutty_jump_tunnel_contract_test PRIVATE sutty::ssh)
sutty_apply_win7_defaults(sutty_jump_tunnel_contract_test)
sutty_set_subsystem(sutty_jump_tunnel_contract_test CONSOLE)

add_test(
    NAME sutty_jump_tunnel_contract
    COMMAND $<TARGET_FILE:sutty_jump_tunnel_contract_test>
)
set_tests_properties(sutty_jump_tunnel_contract PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "jump_tunnel_contract .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_loopback_bridge_contract_test
    loopback_bridge_contract_test.cpp
)
target_link_libraries(sutty_loopback_bridge_contract_test PRIVATE sutty::ssh)
sutty_apply_win7_defaults(sutty_loopback_bridge_contract_test)
sutty_set_subsystem(sutty_loopback_bridge_contract_test CONSOLE)

add_test(
    NAME sutty_loopback_bridge_contract
    COMMAND $<TARGET_FILE:sutty_loopback_bridge_contract_test>
)
set_tests_properties(sutty_loopback_bridge_contract PROPERTIES
    TIMEOUT 60
    PASS_REGULAR_EXPRESSION "loopback_bridge .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_known_hosts_test
    known_hosts_test.cpp
)
target_link_libraries(sutty_known_hosts_test PRIVATE sutty::ssh)
sutty_apply_win7_defaults(sutty_known_hosts_test)
sutty_set_subsystem(sutty_known_hosts_test CONSOLE)

add_test(
    NAME sutty_known_hosts
    COMMAND $<TARGET_FILE:sutty_known_hosts_test>
)
set_tests_properties(sutty_known_hosts PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "known_hosts .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_host_key_trust_test
    host_key_trust_test.cpp
)
target_link_libraries(sutty_host_key_trust_test PRIVATE sutty::ssh)
sutty_apply_win7_defaults(sutty_host_key_trust_test)
sutty_set_subsystem(sutty_host_key_trust_test CONSOLE)

add_test(
    NAME sutty_host_key_trust
    COMMAND $<TARGET_FILE:sutty_host_key_trust_test>
)
set_tests_properties(sutty_host_key_trust PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "host_key_trust .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_host_key_prompt_test
    host_key_prompt_test.cpp
)
target_link_libraries(sutty_host_key_prompt_test PRIVATE sutty_app)
sutty_apply_win7_defaults(sutty_host_key_prompt_test)
sutty_set_subsystem(sutty_host_key_prompt_test CONSOLE)

add_test(
    NAME sutty_host_key_prompt
    COMMAND $<TARGET_FILE:sutty_host_key_prompt_test>
)
set_tests_properties(sutty_host_key_prompt PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "host_key_prompt .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_host_key_dialog_test
    host_key_dialog_test.cpp
)
target_link_libraries(sutty_host_key_dialog_test PRIVATE sutty_app)
sutty_apply_win7_defaults(sutty_host_key_dialog_test)
sutty_set_subsystem(sutty_host_key_dialog_test CONSOLE)

add_test(
    NAME sutty_host_key_dialog
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_host_key_dialog_test>
)
set_tests_properties(sutty_host_key_dialog PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "host_key_dialog .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_app_window_host_key_test
    app_window_host_key_test.cpp
)
target_link_libraries(sutty_app_window_host_key_test PRIVATE sutty_app)
target_compile_definitions(sutty_app_window_host_key_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_app_window_host_key_test)
sutty_set_subsystem(sutty_app_window_host_key_test CONSOLE)

add_test(
    NAME sutty_app_window_host_key
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_app_window_host_key_test>
)
set_tests_properties(sutty_app_window_host_key PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "app_window_host_key .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_ssh_transport_contract_test
    ssh_transport_contract_test.cpp
)
target_link_libraries(sutty_ssh_transport_contract_test PRIVATE sutty::ssh)
target_compile_definitions(sutty_ssh_transport_contract_test
    PRIVATE
        SUTTY_NET_DEADLINE_TEST_HOOKS
)
sutty_apply_win7_defaults(sutty_ssh_transport_contract_test)
sutty_set_subsystem(sutty_ssh_transport_contract_test CONSOLE)

add_test(
    NAME sutty_ssh_transport_contract
    COMMAND $<TARGET_FILE:sutty_ssh_transport_contract_test>
)
set_tests_properties(sutty_ssh_transport_contract PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "ssh_transport_contract .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_proxy_connector_contract_test
    proxy_connector_contract_test.cpp
)
target_link_libraries(sutty_proxy_connector_contract_test PRIVATE sutty::ssh)
target_compile_definitions(sutty_proxy_connector_contract_test
    PRIVATE SUTTY_CONNECTION_CHAIN_TEST_HOOKS
)
sutty_apply_win7_defaults(sutty_proxy_connector_contract_test)
sutty_set_subsystem(sutty_proxy_connector_contract_test CONSOLE)

add_test(
    NAME sutty_proxy_connector_contract
    COMMAND $<TARGET_FILE:sutty_proxy_connector_contract_test>
)
set_tests_properties(sutty_proxy_connector_contract PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "proxy_connector_contract .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_app_contract_test
    app_contract_test.cpp
)
target_link_libraries(sutty_app_contract_test PRIVATE sutty_app)
sutty_apply_win7_defaults(sutty_app_contract_test)
sutty_set_subsystem(sutty_app_contract_test CONSOLE)

add_test(
    NAME sutty_app_contract
    COMMAND $<TARGET_FILE:sutty_app_contract_test>
)
set_tests_properties(sutty_app_contract PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "app_contract menus_ok=1 dpi_ok=1 search_highlight=1 bootstrap=1"
    FAIL_REGULAR_EXPRESSION "FAIL|app_contract .*0|exit=1"
)

add_executable(sutty_connection_draft_test
    connection_draft_test.cpp
)
target_link_libraries(sutty_connection_draft_test PRIVATE sutty_app)
sutty_apply_win7_defaults(sutty_connection_draft_test)
sutty_set_subsystem(sutty_connection_draft_test CONSOLE)

add_test(
    NAME sutty_connection_draft
    COMMAND $<TARGET_FILE:sutty_connection_draft_test>
)
set_tests_properties(sutty_connection_draft PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "connection_draft .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_connection_dialog_test
    connection_dialog_test.cpp
)
target_link_libraries(sutty_connection_dialog_test PRIVATE sutty_app)
target_compile_definitions(sutty_connection_dialog_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_connection_dialog_test)
sutty_set_subsystem(sutty_connection_dialog_test CONSOLE)

add_test(
    NAME sutty_connection_dialog
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_connection_dialog_test>
)
set_tests_properties(sutty_connection_dialog PROPERTIES
    TIMEOUT 45
    PASS_REGULAR_EXPRESSION "connection_dialog .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

# Evidence-only probe: not registered with CTest because it waits for a user
# to close the modal dialog. Used for host/Win7 visual and keyboard checks.
add_executable(sutty_connection_dialog_probe
    connection_dialog_probe.cpp
)
target_link_libraries(sutty_connection_dialog_probe PRIVATE sutty_app)
sutty_apply_win7_defaults(sutty_connection_dialog_probe)
sutty_set_subsystem(sutty_connection_dialog_probe CONSOLE)

add_executable(sutty_grid_layout_test
    grid_layout_test.cpp
    ${CMAKE_SOURCE_DIR}/src/render/grid_layout.cpp
)
target_include_directories(sutty_grid_layout_test
    PRIVATE
        ${CMAKE_SOURCE_DIR}/src/render
)
target_compile_definitions(sutty_grid_layout_test
    PRIVATE
        SUTTY_GRID_DAMAGE_TEST_HOOKS
)
sutty_apply_win7_defaults(sutty_grid_layout_test)
sutty_set_subsystem(sutty_grid_layout_test CONSOLE)

add_test(
    NAME sutty_grid_layout
    COMMAND $<TARGET_FILE:sutty_grid_layout_test>
)
set_tests_properties(sutty_grid_layout PROPERTIES
    TIMEOUT 30
)
# Exit code is the sole verdict for this test. A PASS regex would override a
# nonzero exit code (for example "grid_layout=ok damage=fail exit=1").

add_executable(sutty_ime_composition_test
    ime_composition_test.cpp
    ${CMAKE_SOURCE_DIR}/src/app/ime_composition.cpp
)
target_include_directories(sutty_ime_composition_test
    PRIVATE
        ${CMAKE_SOURCE_DIR}/src/app
)
sutty_apply_win7_defaults(sutty_ime_composition_test)
sutty_set_subsystem(sutty_ime_composition_test CONSOLE)

add_test(
    NAME sutty_ime_composition
    COMMAND $<TARGET_FILE:sutty_ime_composition_test>
)
set_tests_properties(sutty_ime_composition PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "ime_composition .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_ime_window_placement_test
    ime_window_placement_test.cpp
    ${CMAKE_SOURCE_DIR}/src/app/ime_window_placement.cpp
    ${CMAKE_SOURCE_DIR}/src/app/ime_composition.cpp
)
target_include_directories(sutty_ime_window_placement_test
    PRIVATE
        ${CMAKE_SOURCE_DIR}/src/app
)
sutty_apply_win7_defaults(sutty_ime_window_placement_test)
sutty_set_subsystem(sutty_ime_window_placement_test CONSOLE)

add_test(
    NAME sutty_ime_window_placement
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_ime_window_placement_test>
)
set_tests_properties(sutty_ime_window_placement PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "ime_window_placement .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_selection_model_test
    selection_model_test.cpp
    ${CMAKE_SOURCE_DIR}/src/app/terminal_view_model.cpp
)
target_include_directories(sutty_selection_model_test
    PRIVATE
        ${CMAKE_SOURCE_DIR}/src/app
        ${CMAKE_SOURCE_DIR}/src/vterm
)
sutty_apply_win7_defaults(sutty_selection_model_test)
sutty_set_subsystem(sutty_selection_model_test CONSOLE)

add_test(
    NAME sutty_selection_model
    COMMAND $<TARGET_FILE:sutty_selection_model_test>
)
set_tests_properties(sutty_selection_model PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "selection_model .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_text_chain_test
    text_chain_test.cpp
)
target_link_libraries(sutty_text_chain_test PRIVATE sutty::render)
target_compile_definitions(sutty_text_chain_test PRIVATE SUTTY_TEXT_CHAIN_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_text_chain_test)
sutty_set_subsystem(sutty_text_chain_test CONSOLE)

add_test(
    NAME sutty_text_chain
    COMMAND $<TARGET_FILE:sutty_text_chain_test>
)
set_tests_properties(sutty_text_chain PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "text_chain .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_text_chain_fault_test
    text_chain_fault_test.cpp
)
target_link_libraries(sutty_text_chain_fault_test PRIVATE sutty::render)
target_compile_definitions(sutty_text_chain_fault_test
    PRIVATE
        SUTTY_TEXT_CHAIN_TEST_HOOKS
)
sutty_apply_win7_defaults(sutty_text_chain_fault_test)
sutty_set_subsystem(sutty_text_chain_fault_test CONSOLE)

foreach(fault_case init init_length resolve shape)
    add_test(
        NAME sutty_text_chain_fault_${fault_case}
        COMMAND $<TARGET_FILE:sutty_text_chain_fault_test> --case ${fault_case}
    )
    set_tests_properties(sutty_text_chain_fault_${fault_case} PROPERTIES
        TIMEOUT 30
        PASS_REGULAR_EXPRESSION "text_chain_fault .* exit=0"
        FAIL_REGULAR_EXPRESSION "exit=1"
    )
endforeach()

add_test(
    NAME sutty_text_chain_capacity
    COMMAND $<TARGET_FILE:sutty_text_chain_fault_test> --case capacity
)
set_tests_properties(sutty_text_chain_capacity PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "text_chain_fault capacity exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_text_run_test
    text_run_test.cpp
)
target_link_libraries(sutty_text_run_test PRIVATE sutty::render)
sutty_apply_win7_defaults(sutty_text_run_test)
sutty_set_subsystem(sutty_text_run_test CONSOLE)

add_test(
    NAME sutty_text_run
    COMMAND $<TARGET_FILE:sutty_text_run_test>
)
set_tests_properties(sutty_text_run PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "text_run .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_text_run_complex_test
    text_run_complex_test.cpp
)
target_link_libraries(sutty_text_run_complex_test PRIVATE sutty::render)
sutty_apply_win7_defaults(sutty_text_run_complex_test)
sutty_set_subsystem(sutty_text_run_complex_test CONSOLE)

add_test(
    NAME sutty_text_run_complex
    COMMAND $<TARGET_FILE:sutty_text_run_complex_test>
)
set_tests_properties(sutty_text_run_complex PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "text_run_complex .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_text_run_decoration_test
    text_run_decoration_test.cpp
)
target_link_libraries(sutty_text_run_decoration_test PRIVATE sutty::render)
sutty_apply_win7_defaults(sutty_text_run_decoration_test)
sutty_set_subsystem(sutty_text_run_decoration_test CONSOLE)

add_test(
    NAME sutty_text_run_decoration
    COMMAND $<TARGET_FILE:sutty_text_run_decoration_test>
)
set_tests_properties(sutty_text_run_decoration PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "text_run_decoration .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_d2d_text_smoke_test
    d2d_text_smoke.cpp
)
target_link_libraries(sutty_d2d_text_smoke_test PRIVATE sutty::render gdi32 user32)
sutty_apply_win7_defaults(sutty_d2d_text_smoke_test)
sutty_set_subsystem(sutty_d2d_text_smoke_test CONSOLE)

add_test(
    NAME sutty_d2d_text_smoke
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_d2d_text_smoke_test>
)
set_tests_properties(sutty_d2d_text_smoke PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "d2d_text_smoke .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_grid_smoke_test
    grid_smoke.cpp
)
target_link_libraries(sutty_grid_smoke_test PRIVATE sutty_app)
target_compile_definitions(sutty_grid_smoke_test
    PRIVATE
        SUTTY_GRID_DAMAGE_TEST_HOOKS
        SUTTY_D2D_TEST_HOOKS
)
sutty_apply_win7_defaults(sutty_grid_smoke_test)
sutty_set_subsystem(sutty_grid_smoke_test CONSOLE)

add_test(
    NAME sutty_grid_smoke
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_grid_smoke_test>
)
set_tests_properties(sutty_grid_smoke PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "grid_smoke grid=[0-9]+x[0-9]+ cursor=0,0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_grid_text_visibility_test
    grid_text_visibility.cpp
)
target_link_libraries(sutty_grid_text_visibility_test PRIVATE sutty_app)
sutty_apply_win7_defaults(sutty_grid_text_visibility_test)
sutty_set_subsystem(sutty_grid_text_visibility_test CONSOLE)

add_test(
    NAME sutty_grid_text_visibility
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_grid_text_visibility_test>
)
set_tests_properties(sutty_grid_text_visibility PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "grid_text_visibility .* readback=1 .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_d2d_renderer_smoke_test
    d2d_renderer_smoke.cpp
)
target_link_libraries(sutty_d2d_renderer_smoke_test PRIVATE sutty::render user32)
sutty_apply_win7_defaults(sutty_d2d_renderer_smoke_test)
sutty_set_subsystem(sutty_d2d_renderer_smoke_test CONSOLE)

add_test(
    NAME sutty_d2d_renderer_smoke
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_d2d_renderer_smoke_test>
)
set_tests_properties(sutty_d2d_renderer_smoke PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "d2d_smoke ready=1 software=1 frame=ok resize=ok recreate=ok failure=ok fallback=ok state_diag=ok shutdown=ok exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_d2d_frame_failure_test
    d2d_frame_failure_test.cpp
    ${CMAKE_SOURCE_DIR}/src/render/d2d_renderer.cpp
)
target_include_directories(sutty_d2d_frame_failure_test
    PRIVATE
        ${CMAKE_SOURCE_DIR}/src/render
)
target_compile_definitions(sutty_d2d_frame_failure_test
    PRIVATE
        SUTTY_D2D_TEST_HOOKS
)
target_link_libraries(sutty_d2d_frame_failure_test PRIVATE d2d1 user32)
sutty_apply_win7_defaults(sutty_d2d_frame_failure_test)
sutty_set_subsystem(sutty_d2d_frame_failure_test CONSOLE)

add_test(
    NAME sutty_d2d_frame_failure
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_d2d_frame_failure_test>
)
set_tests_properties(sutty_d2d_frame_failure PROPERTIES
    TIMEOUT 30
)

add_executable(sutty_window_d2d_recovery_test
    window_d2d_recovery_test.cpp
)
target_link_libraries(sutty_window_d2d_recovery_test PRIVATE sutty_app)
target_compile_definitions(sutty_window_d2d_recovery_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_d2d_recovery_test)
sutty_set_subsystem(sutty_window_d2d_recovery_test CONSOLE)

add_test(
    NAME sutty_window_d2d_recovery
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_d2d_recovery_test>
)
set_tests_properties(sutty_window_d2d_recovery PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "d2d_recovery ready=1 .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_app_window_lifecycle_test
    app_window_lifecycle_test.cpp
)
target_link_libraries(sutty_app_window_lifecycle_test PRIVATE sutty_app)
target_compile_definitions(sutty_app_window_lifecycle_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_app_window_lifecycle_test)
sutty_set_subsystem(sutty_app_window_lifecycle_test CONSOLE)

add_test(
    NAME sutty_app_window_lifecycle
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_app_window_lifecycle_test>
)
set_tests_properties(sutty_app_window_lifecycle PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "lifecycle .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_app_window_session_test
    app_window_session_test.cpp
)
target_link_libraries(sutty_app_window_session_test PRIVATE sutty_app)
target_compile_definitions(sutty_app_window_session_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_app_window_session_test)
sutty_set_subsystem(sutty_app_window_session_test CONSOLE)

add_test(
    NAME sutty_app_window_session
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_app_window_session_test>
)
set_tests_properties(sutty_app_window_session PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "app_window_session .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_app_window_pane_lifecycle_test
    app_window_pane_lifecycle_test.cpp
)
target_link_libraries(sutty_app_window_pane_lifecycle_test PRIVATE sutty_app)
target_compile_definitions(sutty_app_window_pane_lifecycle_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_app_window_pane_lifecycle_test)
sutty_set_subsystem(sutty_app_window_pane_lifecycle_test CONSOLE)

add_test(
    NAME sutty_app_window_pane_lifecycle
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_app_window_pane_lifecycle_test>
)
set_tests_properties(sutty_app_window_pane_lifecycle PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "pane_lifecycle=ok"
    FAIL_REGULAR_EXPRESSION "FAIL "
)

add_executable(sutty_app_window_pane_connect_test
    app_window_pane_connect_test.cpp
)
target_link_libraries(sutty_app_window_pane_connect_test PRIVATE sutty_app)
target_compile_definitions(sutty_app_window_pane_connect_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_app_window_pane_connect_test)
sutty_set_subsystem(sutty_app_window_pane_connect_test CONSOLE)

add_test(
    NAME sutty_app_window_pane_connect
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_app_window_pane_connect_test>
)
set_tests_properties(sutty_app_window_pane_connect PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "pane_connect=ok"
    FAIL_REGULAR_EXPRESSION "FAIL "
)

add_executable(sutty_app_window_pane_real_acceptance_test
    app_window_pane_real_acceptance_test.cpp
)
target_link_libraries(sutty_app_window_pane_real_acceptance_test PRIVATE sutty_app)
target_compile_definitions(sutty_app_window_pane_real_acceptance_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_app_window_pane_real_acceptance_test)
sutty_set_subsystem(sutty_app_window_pane_real_acceptance_test CONSOLE)

add_test(
    NAME sutty_app_window_pane_real_acceptance
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_app_window_pane_real_acceptance_test>
)
set_tests_properties(sutty_app_window_pane_real_acceptance PROPERTIES
    TIMEOUT 90
    PASS_REGULAR_EXPRESSION "pane_real_acceptance .* exit=0"
    FAIL_REGULAR_EXPRESSION "FAIL "
    SKIP_RETURN_CODE 77
)

add_executable(sutty_window_pane_render_visibility_test
    window_pane_render_visibility.cpp
)
target_link_libraries(sutty_window_pane_render_visibility_test PRIVATE sutty_app)
target_compile_definitions(sutty_window_pane_render_visibility_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_pane_render_visibility_test)
sutty_set_subsystem(sutty_window_pane_render_visibility_test CONSOLE)

add_test(
    NAME sutty_window_pane_render_visibility
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_pane_render_visibility_test>
)
set_tests_properties(sutty_window_pane_render_visibility PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "pane_render_visibility=ok"
    FAIL_REGULAR_EXPRESSION "FAIL "
)

add_executable(sutty_window_pane_scroll_test
    window_pane_scroll_test.cpp
)
target_link_libraries(sutty_window_pane_scroll_test PRIVATE sutty_app)
target_compile_definitions(sutty_window_pane_scroll_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_pane_scroll_test)
sutty_set_subsystem(sutty_window_pane_scroll_test CONSOLE)

add_test(
    NAME sutty_window_pane_scroll
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_pane_scroll_test>
)
set_tests_properties(sutty_window_pane_scroll PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "pane_scroll=ok"
    FAIL_REGULAR_EXPRESSION "FAIL "
)

add_executable(sutty_window_pane_input_test
    window_pane_input_test.cpp
)
target_link_libraries(sutty_window_pane_input_test PRIVATE sutty_app)
target_compile_definitions(sutty_window_pane_input_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_pane_input_test)
sutty_set_subsystem(sutty_window_pane_input_test CONSOLE)

add_test(
    NAME sutty_window_pane_input
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_pane_input_test>
)
set_tests_properties(sutty_window_pane_input PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "pane_input=ok"
    FAIL_REGULAR_EXPRESSION "FAIL "
)

add_executable(sutty_app_window_search_test
    app_window_search_test.cpp
)
target_link_libraries(sutty_app_window_search_test PRIVATE sutty_app)
target_compile_definitions(sutty_app_window_search_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_app_window_search_test)
sutty_set_subsystem(sutty_app_window_search_test CONSOLE)

add_test(
    NAME sutty_app_window_search
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_app_window_search_test>
)
set_tests_properties(sutty_app_window_search PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "app_window_search .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_app_window_ime_test
    app_window_ime_test.cpp
)
target_link_libraries(sutty_app_window_ime_test PRIVATE sutty_app)
target_compile_definitions(sutty_app_window_ime_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_app_window_ime_test)
sutty_set_subsystem(sutty_app_window_ime_test CONSOLE)

add_test(
    NAME sutty_app_window_ime
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_app_window_ime_test>
)
set_tests_properties(sutty_app_window_ime PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "app_window_ime .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_window_ime_composition_visibility_test
    window_ime_composition_visibility.cpp
)
target_link_libraries(sutty_window_ime_composition_visibility_test PRIVATE sutty_app)
target_compile_definitions(sutty_window_ime_composition_visibility_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_ime_composition_visibility_test)
sutty_set_subsystem(sutty_window_ime_composition_visibility_test CONSOLE)

add_test(
    NAME sutty_window_ime_composition_visibility
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_ime_composition_visibility_test>
)
set_tests_properties(sutty_window_ime_composition_visibility PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "window_ime_composition_visibility .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_app_window_view_selection_test
    app_window_view_selection_test.cpp
)
target_link_libraries(sutty_app_window_view_selection_test PRIVATE sutty_app)
target_compile_definitions(sutty_app_window_view_selection_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_app_window_view_selection_test)
sutty_set_subsystem(sutty_app_window_view_selection_test CONSOLE)

add_test(
    NAME sutty_app_window_view_selection
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_app_window_view_selection_test>
)
set_tests_properties(sutty_app_window_view_selection PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "app_window_view_selection .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_app_window_real_session_test
    app_window_real_session_test.cpp
)
target_link_libraries(sutty_app_window_real_session_test PRIVATE sutty_app)
target_compile_definitions(sutty_app_window_real_session_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_app_window_real_session_test)
sutty_set_subsystem(sutty_app_window_real_session_test CONSOLE)

add_test(
    NAME sutty_app_window_real_session
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_app_window_real_session_test>
)
set_tests_properties(sutty_app_window_real_session PROPERTIES
    TIMEOUT 45
    PASS_REGULAR_EXPRESSION "app_window_real_session .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
    SKIP_RETURN_CODE 77
)

add_executable(sutty_app_window_multi_session_test
    app_window_multi_session_test.cpp
)
target_link_libraries(sutty_app_window_multi_session_test PRIVATE sutty_app)
target_compile_definitions(sutty_app_window_multi_session_test PRIVATE SUTTY_D2D_TEST_HOOKS SUTTY_NET_DEADLINE_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_app_window_multi_session_test)
sutty_set_subsystem(sutty_app_window_multi_session_test CONSOLE)

add_test(
    NAME sutty_app_window_multi_session
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_app_window_multi_session_test>
)
set_tests_properties(sutty_app_window_multi_session PROPERTIES
    TIMEOUT 180
    PASS_REGULAR_EXPRESSION "app_window_multi_session .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
    SKIP_RETURN_CODE 77
)

add_executable(sutty_app_window_32_sessions_test
    app_window_32_sessions_test.cpp
)
target_link_libraries(sutty_app_window_32_sessions_test PRIVATE sutty_app)
target_compile_definitions(sutty_app_window_32_sessions_test PRIVATE SUTTY_D2D_TEST_HOOKS SUTTY_NET_DEADLINE_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_app_window_32_sessions_test)
sutty_set_subsystem(sutty_app_window_32_sessions_test CONSOLE)

add_test(
    NAME sutty_app_window_32_sessions
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_app_window_32_sessions_test>
)
set_tests_properties(sutty_app_window_32_sessions PROPERTIES
    TIMEOUT 180
    PASS_REGULAR_EXPRESSION "p32_probe .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
    SKIP_RETURN_CODE 77
)

add_executable(sutty_window_static_sample_layout_test
    window_static_sample_layout_test.cpp
)
target_link_libraries(sutty_window_static_sample_layout_test PRIVATE sutty_app)
target_compile_definitions(sutty_window_static_sample_layout_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_static_sample_layout_test)
sutty_set_subsystem(sutty_window_static_sample_layout_test CONSOLE)

add_test(
    NAME sutty_window_static_sample_layout
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_static_sample_layout_test>
)
set_tests_properties(sutty_window_static_sample_layout PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "window_static_sample_layout .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_window_layout_oom_test
    window_layout_oom_test.cpp
)
target_link_libraries(sutty_window_layout_oom_test PRIVATE sutty_app)
target_compile_definitions(sutty_window_layout_oom_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_layout_oom_test)
sutty_set_subsystem(sutty_window_layout_oom_test CONSOLE)

add_test(
    NAME sutty_window_layout_oom
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_layout_oom_test>
)
set_tests_properties(sutty_window_layout_oom PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "window_layout_oom .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_window_font_chain_status_test
    window_font_chain_status_test.cpp
)
target_link_libraries(sutty_window_font_chain_status_test PRIVATE sutty_app)
target_compile_definitions(sutty_window_font_chain_status_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_font_chain_status_test)
sutty_set_subsystem(sutty_window_font_chain_status_test CONSOLE)

add_test(
    NAME sutty_window_font_chain_status
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_font_chain_status_test>
)
set_tests_properties(sutty_window_font_chain_status PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "window_font_chain_status .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_window_startup_font_failure_test
    window_startup_font_failure_test.cpp
)
target_link_libraries(sutty_window_startup_font_failure_test PRIVATE sutty_app)
target_compile_definitions(sutty_window_startup_font_failure_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_startup_font_failure_test)
sutty_set_subsystem(sutty_window_startup_font_failure_test CONSOLE)

add_test(
    NAME sutty_window_startup_font_failure
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_startup_font_failure_test>
)
set_tests_properties(sutty_window_startup_font_failure PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "window_startup_font_failure .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_window_smoke_test
    window_smoke_test.cpp
)
target_link_libraries(sutty_window_smoke_test PRIVATE sutty_app)
sutty_apply_win7_defaults(sutty_window_smoke_test)
sutty_set_subsystem(sutty_window_smoke_test CONSOLE)

add_test(
    NAME sutty_window_smoke
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_smoke_test>
)
set_tests_properties(sutty_window_smoke PROPERTIES
    TIMEOUT 30
)

add_executable(sutty_dpi_window_probe
    dpi_window_probe.cpp
)
target_link_libraries(sutty_dpi_window_probe PRIVATE sutty_app)
target_compile_definitions(sutty_dpi_window_probe PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_dpi_window_probe)
sutty_set_subsystem(sutty_dpi_window_probe CONSOLE)

add_executable(sutty_window_text_visibility_test
    window_text_visibility.cpp
)
target_link_libraries(sutty_window_text_visibility_test PRIVATE sutty_app)
target_compile_definitions(sutty_window_text_visibility_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_text_visibility_test)
sutty_set_subsystem(sutty_window_text_visibility_test CONSOLE)

add_test(
    NAME sutty_window_text_visibility
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_text_visibility_test>
)
set_tests_properties(sutty_window_text_visibility PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "window_text_visibility .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_window_text_oom_test
    window_text_oom_test.cpp
)
target_link_libraries(sutty_window_text_oom_test PRIVATE sutty_app)
target_compile_definitions(sutty_window_text_oom_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_text_oom_test)
sutty_set_subsystem(sutty_window_text_oom_test CONSOLE)

add_test(
    NAME sutty_window_text_oom
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_text_oom_test>
)
set_tests_properties(sutty_window_text_oom PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "window_text_oom .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_window_paint_retry_test
    window_paint_retry_test.cpp
)
target_link_libraries(sutty_window_paint_retry_test PRIVATE sutty_app)
target_compile_definitions(sutty_window_paint_retry_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_paint_retry_test)
sutty_set_subsystem(sutty_window_paint_retry_test CONSOLE)

add_test(
    NAME sutty_window_paint_retry
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_paint_retry_test>
)
set_tests_properties(sutty_window_paint_retry PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "window_paint_retry .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_window_complex_text_visibility_test
    window_complex_text_visibility.cpp
)
target_link_libraries(sutty_window_complex_text_visibility_test PRIVATE sutty_app)
target_compile_definitions(sutty_window_complex_text_visibility_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_complex_text_visibility_test)
sutty_set_subsystem(sutty_window_complex_text_visibility_test CONSOLE)

add_test(
    NAME sutty_window_complex_text_visibility
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_complex_text_visibility_test>
)
set_tests_properties(sutty_window_complex_text_visibility PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "window_complex_text_visibility .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_window_decoration_visibility_test
    window_decoration_visibility.cpp
)
target_link_libraries(sutty_window_decoration_visibility_test PRIVATE sutty_app)
target_compile_definitions(sutty_window_decoration_visibility_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_decoration_visibility_test)
sutty_set_subsystem(sutty_window_decoration_visibility_test CONSOLE)

add_test(
    NAME sutty_window_decoration_visibility
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_decoration_visibility_test>
)
set_tests_properties(sutty_window_decoration_visibility PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "window_decoration_visibility .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_app_window_background_test
    app_window_background_test.cpp
)
target_link_libraries(sutty_app_window_background_test PRIVATE sutty_app sutty::terminal)
target_compile_definitions(sutty_app_window_background_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_app_window_background_test)
sutty_set_subsystem(sutty_app_window_background_test CONSOLE)

add_test(
    NAME sutty_app_window_background
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_app_window_background_test>
)
set_tests_properties(sutty_app_window_background PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "app_window_background .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_window_background_perf_test
    window_background_perf_test.cpp
)
target_link_libraries(sutty_window_background_perf_test PRIVATE sutty_app sutty::terminal)
target_compile_definitions(sutty_window_background_perf_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_background_perf_test)
sutty_set_subsystem(sutty_window_background_perf_test CONSOLE)

add_test(
    NAME sutty_window_background_perf
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_background_perf_test>
)
set_tests_properties(sutty_window_background_perf PROPERTIES
    TIMEOUT 60
    PASS_REGULAR_EXPRESSION "window_background_perf .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_window_screen_visibility_test
    window_screen_visibility.cpp
)
target_link_libraries(sutty_window_screen_visibility_test PRIVATE sutty_app sutty::terminal)
target_compile_definitions(sutty_window_screen_visibility_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_screen_visibility_test)
sutty_set_subsystem(sutty_window_screen_visibility_test CONSOLE)

add_test(
    NAME sutty_window_screen_visibility
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_screen_visibility_test>
)
set_tests_properties(sutty_window_screen_visibility PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "window_screen_visibility .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_window_cursor_text_visibility_test
    window_cursor_text_visibility.cpp
)
target_link_libraries(sutty_window_cursor_text_visibility_test PRIVATE sutty_app)
target_compile_definitions(sutty_window_cursor_text_visibility_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_cursor_text_visibility_test)
sutty_set_subsystem(sutty_window_cursor_text_visibility_test CONSOLE)

add_test(
    NAME sutty_window_cursor_text_visibility
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_cursor_text_visibility_test>
)
set_tests_properties(sutty_window_cursor_text_visibility PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "window_cursor_text_visibility .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_window_selection_visibility_test
    window_selection_visibility.cpp
)
target_link_libraries(sutty_window_selection_visibility_test PRIVATE sutty_app)
target_compile_definitions(sutty_window_selection_visibility_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_selection_visibility_test)
sutty_set_subsystem(sutty_window_selection_visibility_test CONSOLE)

add_test(
    NAME sutty_window_selection_visibility
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_selection_visibility_test>
)
set_tests_properties(sutty_window_selection_visibility PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "window_selection_visibility .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_window_style_visibility_test
    window_style_visibility.cpp
)
target_link_libraries(sutty_window_style_visibility_test PRIVATE sutty_app)
target_compile_definitions(sutty_window_style_visibility_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_style_visibility_test)
sutty_set_subsystem(sutty_window_style_visibility_test CONSOLE)

add_test(
    NAME sutty_window_style_visibility
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_style_visibility_test>
)
set_tests_properties(sutty_window_style_visibility PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "window_style_visibility .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_app_window_shortcut_test
    app_window_shortcut_test.cpp
)
target_link_libraries(sutty_app_window_shortcut_test PRIVATE sutty_app)
target_compile_definitions(sutty_app_window_shortcut_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_app_window_shortcut_test)
sutty_set_subsystem(sutty_app_window_shortcut_test CONSOLE)

add_test(
    NAME sutty_app_window_shortcut
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_app_window_shortcut_test>
)
set_tests_properties(sutty_app_window_shortcut PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "app_window_shortcut .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_window_font_size_visibility_test
    window_font_size_visibility.cpp
)
target_link_libraries(sutty_window_font_size_visibility_test PRIVATE sutty_app)
target_compile_definitions(sutty_window_font_size_visibility_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_font_size_visibility_test)
sutty_set_subsystem(sutty_window_font_size_visibility_test CONSOLE)

add_test(
    NAME sutty_window_font_size_visibility
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_font_size_visibility_test>
)
set_tests_properties(sutty_window_font_size_visibility PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "window_font_size_visibility .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_window_dpi_contract_test
    window_dpi_contract.cpp
)
target_link_libraries(sutty_window_dpi_contract_test PRIVATE sutty_app)
target_compile_definitions(sutty_window_dpi_contract_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_dpi_contract_test)
sutty_set_subsystem(sutty_window_dpi_contract_test CONSOLE)

add_test(
    NAME sutty_window_dpi_contract
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_dpi_contract_test>
)
set_tests_properties(sutty_window_dpi_contract PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "window_dpi_contract dpi96=1 dpi120=1 dpi168=1 exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

# Evidence-only probe: not registered with CTest because it writes the eight
# PNG artifacts named in the P1-04d-3 plan.
add_executable(sutty_window_dpi_capture
    window_dpi_capture.cpp
)
target_link_libraries(sutty_window_dpi_capture
    PRIVATE sutty_app d2d1 windowscodecs ole32
)
target_compile_definitions(sutty_window_dpi_capture PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_dpi_capture)
sutty_set_subsystem(sutty_window_dpi_capture CONSOLE)

add_executable(sutty_window_powerline_visibility_test
    window_powerline_visibility.cpp
)
target_link_libraries(sutty_window_powerline_visibility_test PRIVATE sutty_app)
target_compile_definitions(sutty_window_powerline_visibility_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_powerline_visibility_test)
sutty_set_subsystem(sutty_window_powerline_visibility_test CONSOLE)

add_test(
    NAME sutty_window_powerline_visibility
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_powerline_visibility_test>
)
set_tests_properties(sutty_window_powerline_visibility PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "window_powerline_visibility .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

add_executable(sutty_window_missing_prompt_invalidate_test
    window_missing_prompt_invalidate_test.cpp
)
target_link_libraries(sutty_window_missing_prompt_invalidate_test PRIVATE sutty_app)
target_compile_definitions(sutty_window_missing_prompt_invalidate_test PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_window_missing_prompt_invalidate_test)
sutty_set_subsystem(sutty_window_missing_prompt_invalidate_test CONSOLE)

add_test(
    NAME sutty_window_missing_prompt_invalidate
    COMMAND $<TARGET_FILE:sutty_gui_test_launcher> $<TARGET_FILE:sutty_window_missing_prompt_invalidate_test>
)
set_tests_properties(sutty_window_missing_prompt_invalidate PROPERTIES
    TIMEOUT 30
    PASS_REGULAR_EXPRESSION "window_missing_prompt_invalidate .* exit=0"
    FAIL_REGULAR_EXPRESSION "exit=1"
)

if(WIN32)
    find_program(SUTTY_POWERSHELL_EXECUTABLE NAMES pwsh powershell)
    if(SUTTY_POWERSHELL_EXECUTABLE)
        set(SUTTY_PE_CHECK_SCRIPT "${CMAKE_SOURCE_DIR}/scripts/check-pe.ps1")
        set(SUTTY_MANIFEST_CHECK_SCRIPT "${CMAKE_SOURCE_DIR}/scripts/check-manifest.ps1")

        add_test(
            NAME sutty_pe_smoke
            COMMAND "${SUTTY_POWERSHELL_EXECUTABLE}"
                -NoProfile -ExecutionPolicy Bypass -File "${SUTTY_PE_CHECK_SCRIPT}"
                -Exe "$<TARGET_FILE:sutty_smoke>"
                -AllowedImports "KERNEL32.dll"
        )

        add_test(
            NAME sutty_pe_deps_probe
            COMMAND "${SUTTY_POWERSHELL_EXECUTABLE}"
                -NoProfile -ExecutionPolicy Bypass -File "${SUTTY_PE_CHECK_SCRIPT}"
                -Exe "$<TARGET_FILE:sutty_deps_probe>"
                -AllowedImports "KERNEL32.dll,CRYPT32.dll,WS2_32.dll,USER32.dll,ADVAPI32.dll"
        )

        add_test(
            NAME sutty_pe_app
            COMMAND "${SUTTY_POWERSHELL_EXECUTABLE}"
                -NoProfile -ExecutionPolicy Bypass -File "${SUTTY_PE_CHECK_SCRIPT}"
                -Exe "$<TARGET_FILE:sutty>"
                -ExpectedSubsystem GUI
                -AllowedImports "KERNEL32.dll,USER32.dll,GDI32.dll,D2D1.dll,DWRITE.dll,CRYPT32.dll,bcrypt.dll,WS2_32.dll,ADVAPI32.dll,IMM32.dll,SHELL32.dll"
        )

        add_test(
            NAME sutty_pe_app_window_session
            COMMAND "${SUTTY_POWERSHELL_EXECUTABLE}"
                -NoProfile -ExecutionPolicy Bypass -File "${SUTTY_PE_CHECK_SCRIPT}"
                -Exe "$<TARGET_FILE:sutty_app_window_session_test>"
                -AllowedImports "KERNEL32.dll,USER32.dll,GDI32.dll,D2D1.dll,DWRITE.dll,CRYPT32.dll,bcrypt.dll,WS2_32.dll,ADVAPI32.dll,IMM32.dll"
        )

        add_test(
            NAME sutty_pe_app_window_search
            COMMAND "${SUTTY_POWERSHELL_EXECUTABLE}"
                -NoProfile -ExecutionPolicy Bypass -File "${SUTTY_PE_CHECK_SCRIPT}"
                -Exe "$<TARGET_FILE:sutty_app_window_search_test>"
                -AllowedImports "KERNEL32.dll,USER32.dll,GDI32.dll,D2D1.dll,DWRITE.dll,CRYPT32.dll,bcrypt.dll,WS2_32.dll,ADVAPI32.dll,IMM32.dll"
        )

        add_test(
            NAME sutty_pe_app_window_ime
            COMMAND "${SUTTY_POWERSHELL_EXECUTABLE}"
                -NoProfile -ExecutionPolicy Bypass -File "${SUTTY_PE_CHECK_SCRIPT}"
                -Exe "$<TARGET_FILE:sutty_app_window_ime_test>"
                -AllowedImports "KERNEL32.dll,USER32.dll,GDI32.dll,D2D1.dll,DWRITE.dll,CRYPT32.dll,bcrypt.dll,WS2_32.dll,ADVAPI32.dll,IMM32.dll,SHELL32.dll"
        )

        add_test(
            NAME sutty_pe_window_ime_composition_visibility
            COMMAND "${SUTTY_POWERSHELL_EXECUTABLE}"
                -NoProfile -ExecutionPolicy Bypass -File "${SUTTY_PE_CHECK_SCRIPT}"
                -Exe "$<TARGET_FILE:sutty_window_ime_composition_visibility_test>"
                -AllowedImports "KERNEL32.dll,USER32.dll,GDI32.dll,D2D1.dll,DWRITE.dll,CRYPT32.dll,bcrypt.dll,WS2_32.dll,ADVAPI32.dll,IMM32.dll"
        )

        add_test(
            NAME sutty_pe_app_window_real_session
            COMMAND "${SUTTY_POWERSHELL_EXECUTABLE}"
                -NoProfile -ExecutionPolicy Bypass -File "${SUTTY_PE_CHECK_SCRIPT}"
                -Exe "$<TARGET_FILE:sutty_app_window_real_session_test>"
                -AllowedImports "KERNEL32.dll,USER32.dll,GDI32.dll,D2D1.dll,DWRITE.dll,CRYPT32.dll,bcrypt.dll,WS2_32.dll,ADVAPI32.dll,IMM32.dll"
        )

        add_test(
            NAME sutty_pe_app_window_multi_session
            COMMAND "${SUTTY_POWERSHELL_EXECUTABLE}"
                -NoProfile -ExecutionPolicy Bypass -File "${SUTTY_PE_CHECK_SCRIPT}"
                -Exe "$<TARGET_FILE:sutty_app_window_multi_session_test>"
                -AllowedImports "KERNEL32.dll,USER32.dll,GDI32.dll,D2D1.dll,DWRITE.dll,CRYPT32.dll,bcrypt.dll,WS2_32.dll,ADVAPI32.dll,IMM32.dll"
        )

        add_test(
            NAME sutty_pe_app_window_shortcut
            COMMAND "${SUTTY_POWERSHELL_EXECUTABLE}"
                -NoProfile -ExecutionPolicy Bypass -File "${SUTTY_PE_CHECK_SCRIPT}"
                -Exe "$<TARGET_FILE:sutty_app_window_shortcut_test>"
                -AllowedImports "KERNEL32.dll,USER32.dll,GDI32.dll,D2D1.dll,DWRITE.dll,CRYPT32.dll,bcrypt.dll,WS2_32.dll,ADVAPI32.dll,IMM32.dll"
        )

        add_test(
            NAME sutty_pe_app_window_tmux_real_acceptance
            COMMAND "${SUTTY_POWERSHELL_EXECUTABLE}"
                -NoProfile -ExecutionPolicy Bypass -File "${SUTTY_PE_CHECK_SCRIPT}"
                -Exe "$<TARGET_FILE:sutty_app_window_tmux_real_acceptance_test>"
                -AllowedImports "KERNEL32.dll,USER32.dll,GDI32.dll,D2D1.dll,DWRITE.dll,CRYPT32.dll,bcrypt.dll,WS2_32.dll,ADVAPI32.dll,IMM32.dll"
        )

        add_test(
            NAME sutty_manifest_contract
            COMMAND "${SUTTY_POWERSHELL_EXECUTABLE}"
                -NoProfile -ExecutionPolicy Bypass -File "${SUTTY_MANIFEST_CHECK_SCRIPT}"
                -Exe "$<TARGET_FILE:sutty>"
        )

        add_test(
            NAME sutty_manifest_validation
            COMMAND "${SUTTY_POWERSHELL_EXECUTABLE}"
                -NoProfile -ExecutionPolicy Bypass
                -File "${CMAKE_SOURCE_DIR}/tests/manifest_check_test.ps1"
                -Validator "${CMAKE_SOURCE_DIR}/scripts/manifest-validation.ps1"
                -ValidManifest "${CMAKE_SOURCE_DIR}/src/app/sutty.manifest"
                -FixtureDir "${CMAKE_SOURCE_DIR}/tests/fixtures/manifest"
        )
        set_tests_properties(
            sutty_pe_smoke
            sutty_pe_deps_probe
            sutty_pe_app
            sutty_pe_app_window_session
            sutty_pe_app_window_search
            sutty_pe_app_window_ime
            sutty_pe_window_ime_composition_visibility
            sutty_pe_app_window_real_session
            sutty_pe_app_window_multi_session
            sutty_pe_app_window_shortcut
            sutty_pe_app_window_tmux_real_acceptance
            sutty_manifest_contract
            sutty_manifest_validation
            PROPERTIES TIMEOUT 60
        )
    else()
        message(STATUS "PowerShell not found; PE checks are not registered with CTest")
    endif()
endif()

# P3-06a-1: opt-in AppWindow performance probe. It is evidence tooling, not a
# CTest: timing on shared/VM hosts is too noisy for the normal gate.
add_executable(sutty_app_window_perf
    app_window_perf.cpp
)
target_link_libraries(sutty_app_window_perf PRIVATE sutty_app psapi)
target_compile_definitions(sutty_app_window_perf PRIVATE SUTTY_D2D_TEST_HOOKS)
sutty_apply_win7_defaults(sutty_app_window_perf)
sutty_set_subsystem(sutty_app_window_perf CONSOLE)

# R-11: focus-sensitive GUI tests. RUN_SERIAL/RESOURCE_LOCK order tests inside
# one ctest invocation; the TEST_LAUNCHER holds a global named mutex so
# independent Release/Debug ctest processes also cannot overlap.
set(SUTTY_GUI_TEST_TARGETS
    sutty_startup_putty_ui_test
    sutty_app_window_history_test
    sutty_app_window_history_real_acceptance_test
    sutty_app_window_cd_prediction_real_acceptance_test
    sutty_app_window_tmux_compat_test
    sutty_app_window_tmux_real_acceptance_test
    sutty_app_window_pane_connect_test
    sutty_app_window_pane_real_acceptance_test
    sutty_host_key_dialog_test
    sutty_app_window_host_key_test
    sutty_connection_dialog_test
    sutty_ime_window_placement_test
    sutty_window_d2d_recovery_test
    sutty_app_window_lifecycle_test
    sutty_app_window_session_test
    sutty_app_window_pane_lifecycle_test
    sutty_window_pane_render_visibility_test
    sutty_window_pane_scroll_test
    sutty_window_pane_input_test
    sutty_app_window_search_test
    sutty_app_window_ime_test
    sutty_window_ime_composition_visibility_test
    sutty_app_window_view_selection_test
    sutty_app_window_real_session_test
    sutty_app_window_multi_session_test
    sutty_app_window_32_sessions_test
    sutty_window_static_sample_layout_test
    sutty_window_layout_oom_test
    sutty_window_font_chain_status_test
    sutty_window_startup_font_failure_test
    sutty_window_smoke_test
    sutty_window_text_visibility_test
    sutty_window_text_oom_test
    sutty_window_paint_retry_test
    sutty_window_complex_text_visibility_test
    sutty_window_decoration_visibility_test
    sutty_window_screen_visibility_test
    sutty_window_cursor_text_visibility_test
    sutty_window_selection_visibility_test
    sutty_window_style_visibility_test
    sutty_app_window_background_test
    sutty_window_background_perf_test
    sutty_app_window_shortcut_test
    sutty_window_font_size_visibility_test
    sutty_window_dpi_contract_test
    sutty_window_powerline_visibility_test
    sutty_window_missing_prompt_invalidate_test
    sutty_grid_smoke_test
    sutty_grid_text_visibility_test
    sutty_d2d_text_smoke_test
    sutty_d2d_renderer_smoke_test
    sutty_d2d_frame_failure_test
)
set(SUTTY_GUI_TEST_NAMES)
foreach(target IN LISTS SUTTY_GUI_TEST_TARGETS)
    if(TARGET ${target})
        string(REGEX REPLACE "_test$" "" test_name "${target}")
        list(APPEND SUTTY_GUI_TEST_NAMES ${test_name})
    endif()
endforeach()
if(SUTTY_GUI_TEST_NAMES)
    set_tests_properties(${SUTTY_GUI_TEST_NAMES} PROPERTIES
        RUN_SERIAL TRUE
        RESOURCE_LOCK sutty_gui_focus
    )
endif()


