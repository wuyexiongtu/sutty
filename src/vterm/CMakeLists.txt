add_library(sutty_terminal STATIC
    scrollback.cpp
    screen_model.cpp
    terminal_types.cpp
    vterm_engine.cpp
)

add_library(sutty::terminal ALIAS sutty_terminal)

target_include_directories(sutty_terminal PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}
)

target_link_libraries(sutty_terminal PUBLIC
    sutty::vterm
)

sutty_apply_win7_defaults(sutty_terminal)

if(BUILD_TESTING)
    target_compile_definitions(sutty_terminal
        PRIVATE
            SUTTY_SCREEN_MODEL_TEST_HOOKS
    )
endif()
