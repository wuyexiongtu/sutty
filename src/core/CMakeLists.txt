add_library(sutty_core STATIC
    src/diagnostics.cpp
    src/secure_wipe.cpp
    src/version.cpp
)

add_library(sutty::core ALIAS sutty_core)

configure_file(
    "${CMAKE_CURRENT_SOURCE_DIR}/include/sutty/version.h.in"
    "${CMAKE_CURRENT_BINARY_DIR}/generated/sutty/version.h"
    @ONLY
)

target_include_directories(sutty_core
    PUBLIC
        "${CMAKE_CURRENT_SOURCE_DIR}/include"
        "${CMAKE_CURRENT_BINARY_DIR}/generated"
)

sutty_apply_win7_defaults(sutty_core)

# P1-09b: diagnostics exist only in Debug. Release call sites inline to no-ops.
target_compile_definitions(sutty_core
    PUBLIC
        $<$<CONFIG:Debug>:SUTTY_DIAGNOSTICS>
)
