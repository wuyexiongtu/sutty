add_library(sutty_ssh STATIC
    connection_chain.cpp
    host_key_trust.cpp
    jump_tunnel.cpp
    keyboard_interactive.cpp
    known_hosts.cpp
    libssh2_session.cpp
    loopback_bridge.cpp
    loopback_listener.cpp
    proxy_connector.cpp
    session.cpp
    session_factory.cpp
    transport.cpp
    win_file.cpp
)

add_library(sutty::ssh ALIAS sutty_ssh)

target_include_directories(sutty_ssh
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(sutty_ssh
    PUBLIC
        sutty::core
        sutty::libssh2
        bcrypt
        ws2_32
)

sutty_apply_win7_defaults(sutty_ssh)

if(BUILD_TESTING)
    # Must match the proxy contract test that drives the retry-budget seam.
    target_compile_definitions(sutty_ssh PRIVATE SUTTY_CONNECTION_CHAIN_TEST_HOOKS)
endif()
