cmake_minimum_required(VERSION 3.25)

# Volundex - Linux (Ubuntu 24.04, g++ 13) build of the portable core plus the
# POSIX shim. The Windows build lives in the top-level CMakeLists.txt and is
# not touched by this file; configure this directory instead:
#
#   cmake -S linux -B build-linux -G Ninja -DCMAKE_BUILD_TYPE=Release
#   cmake --build build-linux --parallel
#   ./build-linux/volundex selftest
#
# Or run linux/build-in-docker.sh, which does all of it in ubuntu:24.04 and
# writes the .deb and the .tar.gz into linux/dist/.

get_filename_component(VOLUNDEX_ROOT "${CMAKE_CURRENT_LIST_DIR}/.." ABSOLUTE)

# ---------------------------------------------------------------- version
# src/volundex_version.h is the single source of truth, exactly as on Windows:
# the Linux binary must print the same version the .deb and the CI check use.
set(VOLUNDEX_VERSION_HEADER "${VOLUNDEX_ROOT}/src/volundex_version.h")
if(NOT EXISTS "${VOLUNDEX_VERSION_HEADER}")
    message(FATAL_ERROR "src/volundex_version.h is missing; it holds the product version.")
endif()
file(STRINGS "${VOLUNDEX_VERSION_HEADER}" _volundex_ver_lines
     REGEX "^[ \t]*#define[ \t]+VOLUNDEX_VERSION_(MAJOR|MINOR|PATCH)[ \t]+[0-9]+")
foreach(_part MAJOR MINOR PATCH)
    set(_value "")
    foreach(_line IN LISTS _volundex_ver_lines)
        if(_line MATCHES "VOLUNDEX_VERSION_${_part}[ \t]+([0-9]+)")
            set(_value "${CMAKE_MATCH_1}")
        endif()
    endforeach()
    if(_value STREQUAL "")
        message(FATAL_ERROR "src/volundex_version.h has no numeric VOLUNDEX_VERSION_${_part}.")
    endif()
    set(VOLUNDEX_${_part} "${_value}")
endforeach()
unset(_volundex_ver_lines)
unset(_value)
unset(_part)

project(volundex VERSION "${VOLUNDEX_MAJOR}.${VOLUNDEX_MINOR}.${VOLUNDEX_PATCH}" LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

find_package(Threads REQUIRED)

# ---------------------------------------------------------------- web assets
# Reuse cmake/embed_assets.cmake unchanged: it only uses portable CMake file
# commands (GLOB/READ HEX/REGEX/WRITE), so the same script that builds the
# Windows executable also embeds web/ into the Linux binary. No runtime data
# directory is needed and the static handler never touches the filesystem.
set(ASSET_H   "${CMAKE_BINARY_DIR}/gen/assets.h")
set(ASSET_CPP "${CMAKE_BINARY_DIR}/gen/assets.cpp")
file(GLOB WEB_FILES CONFIGURE_DEPENDS "${VOLUNDEX_ROOT}/web/*.*" "${VOLUNDEX_ROOT}/web/js/*")

add_custom_command(
    OUTPUT "${ASSET_H}" "${ASSET_CPP}"
    COMMAND "${CMAKE_COMMAND}"
            "-DSRC=${VOLUNDEX_ROOT}/web" "-DDST=${CMAKE_BINARY_DIR}/web"
            -P "${CMAKE_CURRENT_LIST_DIR}/adapt_web.cmake"
    COMMAND "${CMAKE_COMMAND}"
            "-DROOT=${CMAKE_BINARY_DIR}/web"
            "-DOUT_H=${ASSET_H}"
            "-DOUT_CPP=${ASSET_CPP}"
            -P "${VOLUNDEX_ROOT}/cmake/embed_assets.cmake"
    DEPENDS ${WEB_FILES} "${VOLUNDEX_ROOT}/cmake/embed_assets.cmake"
            "${VOLUNDEX_ROOT}/cmake/page_script.cmake"
            "${CMAKE_CURRENT_LIST_DIR}/adapt_web.cmake"
    COMMENT "Embedding web assets"
    VERBATIM)
add_custom_target(volundex_assets DEPENDS "${ASSET_H}" "${ASSET_CPP}")

# ---------------------------------------------------------------- executable
# Portable core: every file below compiles against the POSIX shim in
# linux/shim (windows.h, winsock2.h, ...). The Windows-only translation units
# (src/main.cpp, src/walk.cpp, src/mft.cpp, src/vss.cpp, src/usn.cpp,
# src/eventlog.cpp, src/print.cpp, src/shares.cpp, src/watch.cpp,
# src/runsettings.cpp, src/targets.cpp, src/volumes.cpp, src/vhd.cpp) are
# replaced by linux/src/*_linux.cpp and are NOT built here.
set(VOLUNDEX_PORTABLE_SOURCES
    "${VOLUNDEX_ROOT}/src/api.cpp"
    "${VOLUNDEX_ROOT}/src/api_delete.cpp"
    "${VOLUNDEX_ROOT}/src/audit.cpp"
    "${VOLUNDEX_ROOT}/src/compare.cpp"
    "${VOLUNDEX_ROOT}/src/content.cpp"
    "${VOLUNDEX_ROOT}/src/delete_rules.cpp"
    "${VOLUNDEX_ROOT}/src/dispatch.cpp"
    "${VOLUNDEX_ROOT}/src/dupfolders.cpp"
    "${VOLUNDEX_ROOT}/src/hash.cpp"
    "${VOLUNDEX_ROOT}/src/history.cpp"
    "${VOLUNDEX_ROOT}/src/json.cpp"
    "${VOLUNDEX_ROOT}/src/metadata.cpp"
    "${VOLUNDEX_ROOT}/src/multiscan.cpp"
    "${VOLUNDEX_ROOT}/src/profile.cpp"
    "${VOLUNDEX_ROOT}/src/pattern.cpp"
    "${VOLUNDEX_ROOT}/src/query.cpp"
    "${VOLUNDEX_ROOT}/src/report.cpp"
    "${VOLUNDEX_ROOT}/src/rtf.cpp"
    "${VOLUNDEX_ROOT}/src/snapshot.cpp"
    "${VOLUNDEX_ROOT}/src/sqlite_out.cpp"
    "${VOLUNDEX_ROOT}/src/textreport.cpp"
    "${VOLUNDEX_ROOT}/src/tree.cpp"
    "${VOLUNDEX_ROOT}/src/usn_decode.cpp"
    "${VOLUNDEX_ROOT}/src/xls.cpp"
    "${VOLUNDEX_ROOT}/src/xmlio.cpp"
    "${VOLUNDEX_ROOT}/src/zip.cpp"
    "${VOLUNDEX_ROOT}/src/ziptree.cpp"
    "${VOLUNDEX_ROOT}/src/zipwrite.cpp"
    "${VOLUNDEX_ROOT}/src/mft_none.cpp")

# http.cpp is the hand-rolled loopback HTTP server (api.cpp links against
# HttpServer). The sibling shim supplies winsock2.h/ws2tcpip.h over POSIX
# sockets, so the file itself is unchanged. If the shim does not provide
# those headers the build stops here with a clear compiler error rather than
# silently producing a `serve` that cannot listen.
list(APPEND VOLUNDEX_PORTABLE_SOURCES "${VOLUNDEX_ROOT}/src/http.cpp")

set(VOLUNDEX_LINUX_SOURCES
    "${CMAKE_CURRENT_LIST_DIR}/shim/shim_more.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/platform_linux.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/walk_linux.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/stubs_linux.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/selftest_linux.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/selftest_regress.cpp"
    "${CMAKE_CURRENT_LIST_DIR}/src/main_linux.cpp")

add_executable(volundex
    ${VOLUNDEX_PORTABLE_SOURCES}
    ${VOLUNDEX_LINUX_SOURCES}
    "${ASSET_CPP}")

add_dependencies(volundex volundex_assets)

target_include_directories(volundex PRIVATE
    "${CMAKE_CURRENT_LIST_DIR}/shim"
    "${VOLUNDEX_ROOT}/src"
    "${CMAKE_BINARY_DIR}/gen")

target_compile_options(volundex PRIVATE
    -Wall -Wextra -Wno-unused-parameter -O2
    "SHELL:-include cstring -include strings.h -D_strnicmp=strncasecmp -D_stricmp=strcasecmp -D_wcsnicmp=wcsncasecmp -D_wcsicmp=wcscasecmp")

# One file, no runtime: statically link libstdc++/libgcc and strip symbols.
# A sha1 build-id keeps the ELF note deterministic across clean builds.
target_link_options(volundex PRIVATE
    -static -static-libgcc -static-libstdc++ -s
    -Wl,--build-id=sha1)

target_link_libraries(volundex PRIVATE Threads::Threads)

set_target_properties(volundex PROPERTIES OUTPUT_NAME "volundex")

message(STATUS "Volundex ${PROJECT_VERSION} (Linux) - ${CMAKE_BUILD_TYPE} - ${CMAKE_CXX_COMPILER_ID} ${CMAKE_CXX_COMPILER_VERSION}")

# ------------------------------------------------------------------ fuzz test
# tools/fuzz.py builds and runs this. Clang only; never part of a release.
option(VOLUNDEX_FUZZ "Build fuzz_readers" OFF)
if(VOLUNDEX_FUZZ)
    get_target_property(VOLUNDEX_FUZZ_SRC volundex SOURCES)
    list(FILTER VOLUNDEX_FUZZ_SRC EXCLUDE REGEX "main_linux\\.cpp$")
    get_target_property(VOLUNDEX_FUZZ_DEFS volundex COMPILE_DEFINITIONS)
    # The program's own main() gets another name; libFuzzer brings one.
    file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/gen/fuzz_main.cpp"
        CONTENT "#define main volundex_main\n#include \"${CMAKE_CURRENT_LIST_DIR}/src/main_linux.cpp\"\n")
    add_executable(fuzz_readers EXCLUDE_FROM_ALL "${VOLUNDEX_ROOT}/tests/fuzz/fuzz_readers.cpp"
        "${CMAKE_BINARY_DIR}/gen/fuzz_main.cpp" ${VOLUNDEX_FUZZ_SRC})
    add_dependencies(fuzz_readers volundex_assets)
    target_include_directories(fuzz_readers PRIVATE
        "${CMAKE_CURRENT_LIST_DIR}/shim" "${VOLUNDEX_ROOT}/src" "${CMAKE_BINARY_DIR}/gen")
    if(VOLUNDEX_FUZZ_DEFS)
        target_compile_definitions(fuzz_readers PRIVATE ${VOLUNDEX_FUZZ_DEFS})
    endif()
    target_compile_options(fuzz_readers PRIVATE -O1 -g
        -fsanitize=fuzzer,address,undefined -fno-sanitize-recover=undefined
        "SHELL:-include cstring -include strings.h -D_strnicmp=strncasecmp -D_stricmp=strcasecmp -D_wcsnicmp=wcsncasecmp -D_wcsicmp=wcscasecmp")
    target_link_options(fuzz_readers PRIVATE -fsanitize=fuzzer,address,undefined)
    target_link_libraries(fuzz_readers PRIVATE Threads::Threads)
endif()
