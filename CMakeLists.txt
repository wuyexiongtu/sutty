cmake_minimum_required(VERSION 3.25)

project(sutty VERSION 0.1.2 LANGUAGES C CXX)

if(WIN32)
    enable_language(RC)
endif()

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

option(SUTTY_WARNINGS_AS_ERRORS "Treat warnings as errors for sutty targets" ON)

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(SuttyWin7)
include(SuttyThirdParty)
include(CTest)

add_subdirectory(third_party)
add_subdirectory(src)

if(BUILD_TESTING)
    add_subdirectory(tests)
endif()

# Portable install layout and CPack ZIP (AUD-39). Packaging is opt-in: a plain
# configure/build/CTest never invokes CPack. Use the release configure preset
# (win7-x64-dist-release, BUILD_TESTING=OFF) before running `cpack -C Release`.
if(WIN32)
    install(TARGETS sutty RUNTIME DESTINATION .)
    install(FILES
        "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE"
        "${CMAKE_CURRENT_SOURCE_DIR}/README.md"
        DESTINATION .
    )
endif()

set(CPACK_GENERATOR "ZIP")
set(CPACK_PACKAGE_NAME "sutty")
set(CPACK_PACKAGE_VENDOR "sutty contributors")
set(CPACK_PACKAGE_VERSION "${PROJECT_VERSION}")
set(CPACK_PACKAGE_FILE_NAME "sutty-${PROJECT_VERSION}-win7-x64")
set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Windows 7 SP1 x64 native SSH terminal")
# Keep the archive inside the build tree regardless of where cpack is invoked.
set(CPACK_PACKAGE_DIRECTORY "${CMAKE_BINARY_DIR}")
include(CPack)
