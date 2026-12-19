add_library(sutty_render STATIC
    d2d_renderer.cpp
    grid_layout.cpp
    text_chain.cpp
    text_run.cpp
)

add_library(sutty::render ALIAS sutty_render)

target_include_directories(sutty_render
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(sutty_render
    PUBLIC
        d2d1
        dwrite
)

sutty_apply_win7_defaults(sutty_render)

if(BUILD_TESTING)
    # grid_smoke links sutty_app -> sutty_render; the hook must be compiled into
    # the render library, not only into the standalone grid_layout test.
    # SUTTY_D2D_TEST_HOOKS likewise has to match between sutty_render and the
    # tests that drive EndFrame overrides (frame-failure and window recovery).
    target_compile_definitions(sutty_render
        PRIVATE
            SUTTY_GRID_DAMAGE_TEST_HOOKS
            SUTTY_D2D_TEST_HOOKS
            SUTTY_TEXT_CHAIN_TEST_HOOKS
    )
endif()
