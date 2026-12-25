include_guard(GLOBAL)

# Location of the frozen dependency tree. The repository does not vendor the
# vcpkg installation; CI and fresh machines must provide the same tree.
if(NOT DEFINED SUTTY_DEPS_ROOT OR SUTTY_DEPS_ROOT STREQUAL "")
    if(DEFINED ENV{SUTTY_DEPS_ROOT} AND NOT "$ENV{SUTTY_DEPS_ROOT}" STREQUAL "")
        set(_sutty_default_deps "$ENV{SUTTY_DEPS_ROOT}")
    else()
        # Default layout: the frozen dependency tree is a sibling of the
        # repository checkout (<parent>/deps), so no machine-specific path is
        # baked into the build files. Override with SUTTY_DEPS_ROOT (CMake
        # cache variable or environment variable) when it lives elsewhere.
        get_filename_component(_sutty_default_deps
            "${CMAKE_CURRENT_SOURCE_DIR}/../deps" ABSOLUTE)
        if(NOT IS_DIRECTORY "${_sutty_default_deps}")
            message(FATAL_ERROR
                "Cannot locate the frozen dependency tree. SUTTY_DEPS_ROOT "
                "is not set and the default sibling path "
                "${_sutty_default_deps} does not exist. Set the "
                "SUTTY_DEPS_ROOT environment variable or pass "
                "-DSUTTY_DEPS_ROOT=<path> (see third_party/README.md).")
        endif()
    endif()
    set(SUTTY_DEPS_ROOT "${_sutty_default_deps}" CACHE PATH
        "Root containing the vcpkg installation and frozen build tools")
endif()

set(SUTTY_VCPKG_TRIPLET "x64-windows-static" CACHE STRING
    "vcpkg triplet used by the frozen Phase 0 dependencies")
set(SUTTY_VCPKG_INSTALLED_DIR
    "${SUTTY_DEPS_ROOT}/vcpkg/installed/${SUTTY_VCPKG_TRIPLET}"
    CACHE PATH "vcpkg installed tree")

if(NOT EXISTS "${SUTTY_VCPKG_INSTALLED_DIR}/include/libssh2.h")
    message(FATAL_ERROR
        "Frozen dependencies not found under ${SUTTY_VCPKG_INSTALLED_DIR}. "
        "Run third_party/check-deps.ps1 and set SUTTY_DEPS_ROOT if needed.")
endif()

list(PREPEND CMAKE_PREFIX_PATH "${SUTTY_VCPKG_INSTALLED_DIR}")

# The vcpkg zlib package only ships libzs.lib with a config package. Prefer
# config mode so libssh2's find_dependency(ZLIB) does not fall back to the
# module that looks for zlib.lib.
set(CMAKE_FIND_PACKAGE_PREFER_CONFIG TRUE)

find_package(OpenSSL REQUIRED)
find_package(ZLIB CONFIG REQUIRED COMPONENTS static)

# vcpkg's static zlib package creates ZLIB::ZLIBSTATIC; libssh2 exports link
# against ZLIB::ZLIB. Provide the compatibility target without changing libssh2.
if(TARGET ZLIB::ZLIBSTATIC AND NOT TARGET ZLIB::ZLIB)
    add_library(ZLIB::ZLIB INTERFACE IMPORTED)
    set_target_properties(ZLIB::ZLIB PROPERTIES
        INTERFACE_LINK_LIBRARIES ZLIB::ZLIBSTATIC
    )
endif()

find_package(libssh2 CONFIG REQUIRED)

if(TARGET ZLIB::ZLIB)
    set(SUTTY_ZLIB_TARGET ZLIB::ZLIB)
elseif(TARGET ZLIB::ZLIBSTATIC)
    set(SUTTY_ZLIB_TARGET ZLIB::ZLIBSTATIC)
else()
    message(FATAL_ERROR "zlib package did not create a usable CMake target")
endif()

file(STRINGS "${SUTTY_VCPKG_INSTALLED_DIR}/include/zlib.h" _sutty_zlib_version_line
    REGEX "^#define ZLIB_VERSION ")
string(REGEX REPLACE ".*\"([^\"]+)\".*" "\\1" SUTTY_ZLIB_VERSION "${_sutty_zlib_version_line}")

# Static OpenSSL on Windows pulls CAPI/WinSock entry points when the linker
# selects the Windows store/CAPI objects. Keep those platform libraries on the
# dependency interface so every consumer links them consistently.
add_library(sutty_openssl INTERFACE)
target_link_libraries(sutty_openssl INTERFACE
    OpenSSL::SSL
    OpenSSL::Crypto
    crypt32
    ws2_32
)
add_library(sutty::openssl ALIAS sutty_openssl)

add_library(sutty_libssh2 INTERFACE)
target_link_libraries(sutty_libssh2 INTERFACE
    libssh2::libssh2
    sutty::openssl
)
add_library(sutty::libssh2 ALIAS sutty_libssh2)

message(STATUS "sutty deps root: ${SUTTY_DEPS_ROOT}")
message(STATUS "sutty libssh2: ${libssh2_VERSION}")
message(STATUS "sutty OpenSSL: ${OPENSSL_VERSION}")
message(STATUS "sutty zlib: ${SUTTY_ZLIB_VERSION}")
