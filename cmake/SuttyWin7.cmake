include_guard(GLOBAL)

# Common Win7 x64 compile/link contract for every first-party target.
function(sutty_apply_win7_defaults target)
    cmake_parse_arguments(SUTTY "NO_WERROR" "" "" ${ARGN})

    if(NOT TARGET "${target}")
        message(FATAL_ERROR "sutty_apply_win7_defaults: target '${target}' does not exist")
    endif()

    if(NOT MSVC)
        message(FATAL_ERROR "sutty requires MSVC / Visual Studio 2019 or 2022 for the Win7 x64 target")
    endif()

    target_compile_definitions("${target}" PRIVATE
        _WIN32_WINNT=0x0601
        WINVER=0x0601
        NTDDI_VERSION=0x06010000
        WIN32_LEAN_AND_MEAN
        NOMINMAX
        UNICODE
        _UNICODE
    )

    target_compile_options("${target}" PRIVATE
        /W4
        /permissive-
        /EHsc
        /utf-8
        /Zc:__cplusplus
        /GS
    )

    if(SUTTY_WARNINGS_AS_ERRORS AND NOT SUTTY_NO_WERROR)
        target_compile_options("${target}" PRIVATE /WX)
    endif()

    set_target_properties("${target}" PROPERTIES
        MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>"
    )

    target_link_options("${target}" PRIVATE /DYNAMICBASE /NXCOMPAT)
endfunction()

# Set the PE subsystem version to 6.01 so the image remains Win7-loadable.
function(sutty_set_subsystem target kind)
    if(NOT MSVC)
        return()
    endif()

    string(TOUPPER "${kind}" _sutty_subsystem)
    if(NOT _sutty_subsystem STREQUAL "CONSOLE" AND NOT _sutty_subsystem STREQUAL "WINDOWS")
        message(FATAL_ERROR "sutty_set_subsystem: kind must be CONSOLE or WINDOWS")
    endif()

    target_link_options("${target}" PRIVATE "/SUBSYSTEM:${_sutty_subsystem},6.01")
endfunction()
