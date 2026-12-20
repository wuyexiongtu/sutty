add_library(sutty_session STATIC
    session_api.cpp
    session_types.cpp
    session_worker.cpp
    remote_history_query.cpp
    tmux_probe.cpp
)

add_library(sutty::session ALIAS sutty_session)

target_include_directories(sutty_session
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(sutty_session
    PUBLIC
        sutty::core
        sutty::ssh
        sutty::terminal
)

sutty_apply_win7_defaults(sutty_session)
