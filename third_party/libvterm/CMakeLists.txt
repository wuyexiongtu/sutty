# Single source of truth for the vendored libvterm version, archive path and
# SHA256: third_party/versions.json (also consumed by third_party/check-deps.ps1).
set(SUTTY_LIBVTERM_MANIFEST
    "${CMAKE_CURRENT_SOURCE_DIR}/../versions.json")
if(NOT EXISTS "${SUTTY_LIBVTERM_MANIFEST}")
    message(FATAL_ERROR "libvterm manifest not found: ${SUTTY_LIBVTERM_MANIFEST}")
endif()
file(READ "${SUTTY_LIBVTERM_MANIFEST}" _sutty_versions_json)

string(JSON SUTTY_LIBVTERM_VERSION GET "${_sutty_versions_json}" source version)
string(JSON SUTTY_LIBVTERM_FILE GET "${_sutty_versions_json}" source file)
string(JSON SUTTY_LIBVTERM_EXPECTED_SHA256 GET "${_sutty_versions_json}" source sha256)
string(TOUPPER "${SUTTY_LIBVTERM_EXPECTED_SHA256}" SUTTY_LIBVTERM_EXPECTED_SHA256)

set(SUTTY_LIBVTERM_ARCHIVE
    "${CMAKE_CURRENT_SOURCE_DIR}/../${SUTTY_LIBVTERM_FILE}")
set(SUTTY_LIBVTERM_ROOT
    "${CMAKE_CURRENT_BINARY_DIR}/libvterm-${SUTTY_LIBVTERM_VERSION}")

if(NOT EXISTS "${SUTTY_LIBVTERM_ARCHIVE}")
    message(FATAL_ERROR "libvterm archive not found: ${SUTTY_LIBVTERM_ARCHIVE}")
endif()

file(SHA256 "${SUTTY_LIBVTERM_ARCHIVE}" SUTTY_LIBVTERM_SHA256)
string(TOUPPER "${SUTTY_LIBVTERM_SHA256}" SUTTY_LIBVTERM_SHA256)
if(NOT SUTTY_LIBVTERM_SHA256 STREQUAL SUTTY_LIBVTERM_EXPECTED_SHA256)
    message(FATAL_ERROR
        "libvterm archive hash mismatch: ${SUTTY_LIBVTERM_SHA256} != "
        "${SUTTY_LIBVTERM_EXPECTED_SHA256} (manifest ${SUTTY_LIBVTERM_MANIFEST})")
endif()

if(NOT EXISTS "${SUTTY_LIBVTERM_ROOT}/src/vterm.c")
    file(ARCHIVE_EXTRACT
        INPUT "${SUTTY_LIBVTERM_ARCHIVE}"
        DESTINATION "${CMAKE_CURRENT_BINARY_DIR}"
    )
endif()

# SEC-01 (docs/phase-4/p4-02-security.md): libvterm 0.3.3 increments
# csi.argi for every ';' without checking CSI_ARGS_MAX and then writes
# args[argi].  args[16] overlaps parser.callbacks, so a CSI sequence with 17+
# parameters corrupted the callback table and crashed on the next dispatch.
# Bound the increment; surplus parameters are dropped, the terminator still
# ends the sequence normally.  The rewrite is idempotent and fails loudly if
# the pinned source layout no longer matches.
set(SUTTY_LIBVTERM_PARSER "${SUTTY_LIBVTERM_ROOT}/src/parser.c")
file(READ "${SUTTY_LIBVTERM_PARSER}" SUTTY_LIBVTERM_PARSER_SOURCE)
string(FIND "${SUTTY_LIBVTERM_PARSER_SOURCE}" "SUTTY-CSI-ARGS-BOUND"
    SUTTY_LIBVTERM_PATCH_MARKER)
if(SUTTY_LIBVTERM_PATCH_MARKER EQUAL -1)
    set(SUTTY_LIBVTERM_CSI_ORIGINAL
"      if(c == ';') {\n        vt->parser.v.csi.argi++;\n        vt->parser.v.csi.args[vt->parser.v.csi.argi] = CSI_ARG_MISSING;\n        break;\n      }")
    set(SUTTY_LIBVTERM_CSI_PATCHED
"      if(c == ';') {\n        /* SUTTY-CSI-ARGS-BOUND: keep argi inside args[CSI_ARGS_MAX]. */\n        if(vt->parser.v.csi.argi < CSI_ARGS_MAX - 1) {\n          vt->parser.v.csi.argi++;\n          vt->parser.v.csi.args[vt->parser.v.csi.argi] = CSI_ARG_MISSING;\n        }\n        break;\n      }")
    string(REPLACE "${SUTTY_LIBVTERM_CSI_ORIGINAL}" "${SUTTY_LIBVTERM_CSI_PATCHED}"
        SUTTY_LIBVTERM_PARSER_SOURCE "${SUTTY_LIBVTERM_PARSER_SOURCE}")
    string(FIND "${SUTTY_LIBVTERM_PARSER_SOURCE}" "SUTTY-CSI-ARGS-BOUND"
        SUTTY_LIBVTERM_PATCH_MARKER)
    if(SUTTY_LIBVTERM_PATCH_MARKER EQUAL -1)
        message(FATAL_ERROR
            "libvterm SEC-01 patch did not apply; the pinned parser.c layout "
            "changed. Update third_party/libvterm/CMakeLists.txt.")
    endif()
    file(WRITE "${SUTTY_LIBVTERM_PARSER}" "${SUTTY_LIBVTERM_PARSER_SOURCE}")
endif()

add_library(sutty_vterm STATIC
    "${SUTTY_LIBVTERM_ROOT}/src/encoding.c"
    "${SUTTY_LIBVTERM_ROOT}/src/keyboard.c"
    "${SUTTY_LIBVTERM_ROOT}/src/mouse.c"
    "${SUTTY_LIBVTERM_ROOT}/src/parser.c"
    "${SUTTY_LIBVTERM_ROOT}/src/pen.c"
    "${SUTTY_LIBVTERM_ROOT}/src/screen.c"
    "${SUTTY_LIBVTERM_ROOT}/src/state.c"
    "${SUTTY_LIBVTERM_ROOT}/src/unicode.c"
    "${SUTTY_LIBVTERM_ROOT}/src/vterm.c"
)

add_library(sutty::vterm ALIAS sutty_vterm)

target_include_directories(sutty_vterm
    PUBLIC
        "${SUTTY_LIBVTERM_ROOT}/include"
    PRIVATE
        "${SUTTY_LIBVTERM_ROOT}/src"
    INTERFACE
        "${SUTTY_LIBVTERM_ROOT}/src"
)

target_compile_definitions(sutty_vterm PRIVATE _CRT_SECURE_NO_WARNINGS)

sutty_apply_win7_defaults(sutty_vterm NO_WERROR)
