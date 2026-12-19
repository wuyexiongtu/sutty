add_library(sutty_platform_win32 STATIC
    dpi.cpp
)

add_library(sutty::platform_win32 ALIAS sutty_platform_win32)

target_include_directories(sutty_platform_win32
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}"
)

target_link_libraries(sutty_platform_win32
    PUBLIC
        user32
        gdi32
)

sutty_apply_win7_defaults(sutty_platform_win32)
