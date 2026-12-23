cmake_minimum_required(VERSION 3.25)

# ---------------------------------------------------------------- version
# src/volundex_version.h is the single source of truth.
# Read it here so the CMake project version, the VERSIONINFO resource and the
# installer build all agree with what `volundex --version` prints.
set(VOLUNDEX_VERSION_HEADER "${CMAKE_CURRENT_SOURCE_DIR}/src/volundex_version.h")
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

project(volundex VERSION "${VOLUNDEX_MAJOR}.${VOLUNDEX_MINOR}.${VOLUNDEX_PATCH}" LANGUAGES CXX RC)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "" FORCE)
endif()

# ---------------------------------------------------------------- web assets
# Every file in web/ is compiled into the binary, so the shipped exe needs no
# installer, no data directory and cannot be tricked into serving arbitrary
# files from disk.
set(ASSET_H   "${CMAKE_BINARY_DIR}/gen/assets.h")
set(ASSET_CPP "${CMAKE_BINARY_DIR}/gen/assets.cpp")
file(GLOB WEB_FILES CONFIGURE_DEPENDS "${CMAKE_SOURCE_DIR}/web/*")

add_custom_command(
    OUTPUT "${ASSET_H}" "${ASSET_CPP}"
    COMMAND "${CMAKE_COMMAND}"
            -DROOT=${CMAKE_SOURCE_DIR}/web
            -DOUT_H=${ASSET_H}
            -DOUT_CPP=${ASSET_CPP}
            -P "${CMAKE_SOURCE_DIR}/cmake/embed_assets.cmake"
    DEPENDS ${WEB_FILES} "${CMAKE_SOURCE_DIR}/cmake/embed_assets.cmake"
    COMMENT "Embedding web assets"
    VERBATIM)
add_custom_target(volundex_assets DEPENDS "${ASSET_H}" "${ASSET_CPP}")

# ------------------------------------------------------------ version resource
# A generated .rc rather than a checked-in one: Windows, Intune and
# Install-Volundex.ps1 read FileVersion/ProductVersion from this block, and it
# must never drift from src/volundex_version.h (B4).
set(VOLUNDEX_RES_RC "${CMAKE_BINARY_DIR}/gen/volundex.rc")
set(VOLUNDEX_VERSION_COMMA "${PROJECT_VERSION_MAJOR},${PROJECT_VERSION_MINOR},${PROJECT_VERSION_PATCH},0")
set(VOLUNDEX_ICON_PATH "${CMAKE_CURRENT_SOURCE_DIR}/installer/volundex.ico")
set(VOLUNDEX_MESSAGES_PATH "${CMAKE_CURRENT_SOURCE_DIR}/installer/event-messages.bin")
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/installer/volundex.rc.in" "${VOLUNDEX_RES_RC}" @ONLY)
# The resource compiler reports no dependencies: without this a new icon does
# not reach an exe that was built before.
set_source_files_properties("${VOLUNDEX_RES_RC}" PROPERTIES OBJECT_DEPENDS "${VOLUNDEX_ICON_PATH};${VOLUNDEX_MESSAGES_PATH}")

# ---------------------------------------------------------------- executable
option(VOLUNDEX_STUB_MFT "Compile the stub NTFS engine instead of the real reader" OFF)
if(VOLUNDEX_STUB_MFT)
    set(VOLUNDEX_MFT_SRC src/mft_none.cpp)
else()
    set(VOLUNDEX_MFT_SRC src/mft.cpp)
endif()

add_executable(volundex
    src/main.cpp
    src/cli_shell.cpp
    src/cli_restrict.cpp
    src/cli_scan.cpp
    src/cli_find.cpp
    src/cli_export.cpp
    src/cli_selftest.cpp
    src/cli_shares.cpp
    src/cli_settings.cpp
    src/cli_serve.cpp
    src/cli_schedule.cpp
    src/cli_service.cpp
    src/dispatch.cpp
    src/targets.cpp
    src/multiscan.cpp
    src/tree.cpp
    src/hash.cpp
    src/compare.cpp
    src/pattern.cpp
    src/query.cpp
    src/dupfolders.cpp
    src/json.cpp
    src/profile.cpp
    src/audit.cpp
    src/eventlog.cpp
    src/runsettings.cpp
    src/walk.cpp
    ${VOLUNDEX_MFT_SRC}
    src/snapshot.cpp
    src/usn.cpp
    src/usn_decode.cpp
    src/history.cpp
    src/report.cpp
    src/textreport.cpp
    src/print.cpp
    src/xls.cpp
    src/rtf.cpp
    src/xmlio.cpp
    src/sqlite_out.cpp
    src/http.cpp
    src/api.cpp
    src/zip.cpp
    src/ziptree.cpp
    src/zipwrite.cpp
    src/content.cpp
    src/metadata.cpp
    src/volumes.cpp
    src/vhd.cpp
    src/shares.cpp
    src/watch.cpp
    src/delete_rules.cpp
    src/delete.cpp
    src/delete_selftest.cpp
    src/vss.cpp
    "${ASSET_CPP}"
    "${VOLUNDEX_RES_RC}")

add_dependencies(volundex volundex_assets)

target_include_directories(volundex PRIVATE src "${CMAKE_BINARY_DIR}/gen")

target_compile_definitions(volundex PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _WIN32_WINNT=0x0A00
    _CRT_SECURE_NO_WARNINGS)

if(MSVC)
    target_compile_options(volundex PRIVATE /W4 /permissive- /utf-8 $<$<CXX_COMPILER_ID:MSVC>:/MP>)
    target_link_libraries(volundex PRIVATE ws2_32 shell32 advapi32 netapi32 vssapi ole32 winspool gdi32 version propsys)
    set_property(TARGET volundex PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
    # /Brepro: deterministic PE timestamp and PDB identity (docs/REPRODUCIBLE-BUILDS.md).
    target_link_options(volundex PRIVATE /Brepro)
else()
    # One file, no runtime: statically link the C++ runtime and strip symbols.
    # -mguard=cf emits a Control Flow Guard function table and the check/dispatch
    # pointers; -fstack-protector-strong guards stack frames
    # that hold a buffer. Builds with older toolchains fall back cleanly only
    # if they know the flags, so they are probed once here rather than assumed.
    include(CheckCXXCompilerFlag)
    check_cxx_compiler_flag("-mguard=cf" VOLUNDEX_HAVE_MGUARD_CF)
    check_cxx_compiler_flag("-fstack-protector-strong" VOLUNDEX_HAVE_STACK_PROTECTOR)
    target_compile_options(volundex PRIVATE -Wall -Wextra -Wno-unused-parameter -O2
        $<$<BOOL:${VOLUNDEX_HAVE_MGUARD_CF}>:-mguard=cf>
        $<$<BOOL:${VOLUNDEX_HAVE_STACK_PROTECTOR}>:-fstack-protector-strong>)
    target_link_libraries(volundex PRIVATE ws2_32 shell32 advapi32 netapi32 vssapi ole32 winspool gdi32 version propsys)
    # Reproducible PE: lld stamps the COFF header with the build time unless
    # told otherwise; --no-insert-timestamp writes 0 instead, so two clean
    # builds of the same source are byte-identical (docs/REPRODUCIBLE-BUILDS.md).
    target_link_options(volundex PRIVATE -static -static-libgcc -static-libstdc++ -s
                        -Wl,--no-insert-timestamp
                        $<$<BOOL:${VOLUNDEX_HAVE_MGUARD_CF}>:-mguard=cf>)
    # Windows looks for DLLs next to the exe first. An elevated Volundex started
    # from Downloads would load a planted vssapi.dll; 0x800 limits the DLLs this
    # exe is linked to to System32.
    target_link_options(volundex PRIVATE -Wl,-Xlink=-dependentloadflag:0x800)
endif()

set_target_properties(volundex PROPERTIES OUTPUT_NAME "volundex")

# ------------------------------------------------------------------ app
# VolundexApp.exe: what the Start menu, the desktop shortcut and Explorer run. A
# console program always gets a console window, so this small window program
# starts volundex.exe hidden and ends once that is ready.
set(VOLUNDEX_APP_MANIFEST "${CMAKE_CURRENT_SOURCE_DIR}/installer/volundex-app.manifest")
set(VOLUNDEX_APP_RC "${CMAKE_BINARY_DIR}/gen/volundex-app.rc")
configure_file("${CMAKE_CURRENT_SOURCE_DIR}/installer/volundex-app.rc.in" "${VOLUNDEX_APP_RC}" @ONLY)
set_source_files_properties("${VOLUNDEX_APP_RC}" PROPERTIES OBJECT_DEPENDS "${VOLUNDEX_ICON_PATH};${VOLUNDEX_APP_MANIFEST}")
add_executable(volundex_app WIN32 src/app_main.cpp "${VOLUNDEX_APP_RC}")
set_target_properties(volundex_app PROPERTIES OUTPUT_NAME "VolundexApp")
target_include_directories(volundex_app PRIVATE src)
target_compile_definitions(volundex_app PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE _WIN32_WINNT=0x0A00)
target_link_libraries(volundex_app PRIVATE shell32 user32 comctl32)
if(MSVC)
    target_compile_options(volundex_app PRIVATE /W4 /permissive- /utf-8)
    set_property(TARGET volundex_app PROPERTY MSVC_RUNTIME_LIBRARY "MultiThreaded")
    target_link_options(volundex_app PRIVATE /Brepro /MANIFEST:NO)
else()
    target_compile_options(volundex_app PRIVATE -Wall -Wextra -O2 -municode
        $<$<BOOL:${VOLUNDEX_HAVE_MGUARD_CF}>:-mguard=cf>
        $<$<BOOL:${VOLUNDEX_HAVE_STACK_PROTECTOR}>:-fstack-protector-strong>)
    target_link_options(volundex_app PRIVATE -municode -static -static-libgcc -static-libstdc++ -s
                        -Wl,--no-insert-timestamp
                        -Wl,-Xlink=-dependentloadflag:0x800
                        $<$<BOOL:${VOLUNDEX_HAVE_MGUARD_CF}>:-mguard=cf>)
endif()

# ------------------------------------------------------------- xmlio harness
# Dev-only helper (EXCLUDE_FROM_ALL, so the default build is untouched):
#   cmake --build build-cli --target xmlio_harness
#   build-cli/xmlio_harness selftest        xmlio_selftest() report
#   build-cli/xmlio_harness read FILE.xml   load a saved scan, print totals
# The `read` mode is the interop harness for foreign XML producers.
add_executable(xmlio_harness EXCLUDE_FROM_ALL
    src/xmlio_harness.cpp
    src/xmlio.cpp
    src/report.cpp
    src/textreport.cpp
    src/xls.cpp
    src/rtf.cpp
    src/sqlite_out.cpp
    src/tree.cpp
    src/hash.cpp
    src/json.cpp
    src/pattern.cpp
    src/query.cpp
    src/dupfolders.cpp
    src/metadata.cpp
    src/zip.cpp
    src/ziptree.cpp
    src/snapshot.cpp)
target_include_directories(xmlio_harness PRIVATE src "${CMAKE_BINARY_DIR}/gen")
target_compile_definitions(xmlio_harness PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _WIN32_WINNT=0x0A00
    _CRT_SECURE_NO_WARNINGS)
target_link_libraries(xmlio_harness PRIVATE ws2_32 shell32 advapi32 netapi32 version propsys)
if(MSVC)
    target_compile_options(xmlio_harness PRIVATE /W4 /permissive- /utf-8 $<$<CXX_COMPILER_ID:MSVC>:/MP>)
else()
    target_compile_options(xmlio_harness PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)
endif()

# --------------------------------------------------------------- vss harness
# Dev-only helper (EXCLUDE_FROM_ALL) for the shadow-copy target, built the same
# way as xmlio_harness:
#   cmake --build build-cli --target vss_harness
#   build-cli/vss_harness selftest      vss_selftest() report (runnable unelevated)
#   build-cli/vss_harness list [VOLUME] vss_list(), print the live shadow copies
#   build-cli/vss_harness map PATH ID   map a live path onto a shadow device path
# `list`/`map` are the exact calls a future `--shadow` flag in main.cpp makes.
add_executable(vss_harness EXCLUDE_FROM_ALL
    src/vss_harness.cpp
    src/vss.cpp
    src/walk.cpp
    src/tree.cpp
    src/hash.cpp
    src/pattern.cpp
    src/query.cpp
    src/json.cpp
    src/metadata.cpp
    src/zip.cpp
    src/ziptree.cpp
    src/snapshot.cpp
    src/dupfolders.cpp)  # tree.cpp's owner/dupfolders selftest hooks
target_include_directories(vss_harness PRIVATE src "${CMAKE_BINARY_DIR}/gen")
target_compile_definitions(vss_harness PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _WIN32_WINNT=0x0A00
    _CRT_SECURE_NO_WARNINGS)
target_link_libraries(vss_harness PRIVATE vssapi ole32)
if(MSVC)
    target_compile_options(vss_harness PRIVATE /W4 /permissive- /utf-8 $<$<CXX_COMPILER_ID:MSVC>:/MP>)
else()
    target_compile_options(vss_harness PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)
    if(MINGW)
        # A UAC-launched shell may not inherit the build toolchain's PATH.
        target_link_options(vss_harness PRIVATE -static -static-libgcc -static-libstdc++ -s)
    endif()
endif()

# ------------------------------------------------------------- fleet harness
# Dev-only helper (EXCLUDE_FROM_ALL) for the Event Log, settings file and
# diagnostics modules, built the same way as xmlio_harness:
#   cmake --build build-cli --target fleet_harness
#   fleet_harness selftest            eventlog_selftest() + runsettings_selftest()
#   fleet_harness doctor              diagnostics_collect() on this machine
#   fleet_harness eventlog-live MSG   write one real Application-log entry
#   fleet_harness register-source     attempt the HKLM registration (admin only)
#   fleet_harness settings-parse FILE parse a settings file, print its fields
add_executable(fleet_harness EXCLUDE_FROM_ALL
    src/fleet_harness.cpp
    "${VOLUNDEX_RES_RC}"   # the message table eventlog_selftest() renders from
    src/audit.cpp
    src/eventlog.cpp
    src/runsettings.cpp
    src/profile.cpp
    src/targets.cpp
    src/multiscan.cpp
    src/history.cpp
    src/report.cpp
    src/textreport.cpp
    src/xls.cpp
    src/rtf.cpp
    src/sqlite_out.cpp
    src/tree.cpp
    src/hash.cpp
    src/json.cpp
    src/pattern.cpp
    src/query.cpp
    src/dupfolders.cpp
    src/metadata.cpp
    src/zip.cpp
    src/ziptree.cpp
    src/snapshot.cpp
    src/content.cpp
    src/dispatch.cpp
    src/mft_none.cpp
    src/walk.cpp
    src/api.cpp
    src/http.cpp
    "${ASSET_CPP}")
target_include_directories(fleet_harness PRIVATE src "${CMAKE_BINARY_DIR}/gen")
target_compile_definitions(fleet_harness PRIVATE
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _WIN32_WINNT=0x0A00
    _CRT_SECURE_NO_WARNINGS)
target_link_libraries(fleet_harness PRIVATE ws2_32 shell32 advapi32 netapi32 version propsys ole32)
if(MSVC)
    target_compile_options(fleet_harness PRIVATE /W4 /permissive- /utf-8 $<$<CXX_COMPILER_ID:MSVC>:/MP>)
else()
    target_compile_options(fleet_harness PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)
endif()

# ------------------------------------------------------------- print harness
# Dev-only helper (EXCLUDE_FROM_ALL) for the winspool print module. print.cpp
# carries its own main behind VOLUNDEX_PRINT_HARNESS because cmd_selftest() in
# main.cpp owns the shipped suite and print.cpp may not edit it:
#   cmake --build build-cli --target print_harness
#   build-cli/print_harness selftest   print_selftest() report (no printer needed)
#   build-cli/print_harness printers   print_available_printers() on this machine
#   build-cli/print_harness print FILE [--printer NAME] [--out FILE] [--landscape]
#                                      [--points N] [--face NAME] [--margin-mm N]
#                                      [--header TEXT] [--doc-name NAME]
# --out drives StartDocW's lpszOutput, so 'Microsoft Print to PDF' writes a
# PDF at that path with no save dialog (how printing is verified headlessly).
add_executable(print_harness EXCLUDE_FROM_ALL
    src/print.cpp)
target_include_directories(print_harness PRIVATE src)
target_compile_definitions(print_harness PRIVATE
    VOLUNDEX_PRINT_HARNESS
    WIN32_LEAN_AND_MEAN
    NOMINMAX
    UNICODE
    _UNICODE
    _WIN32_WINNT=0x0A00
    _CRT_SECURE_NO_WARNINGS)
target_link_libraries(print_harness PRIVATE winspool gdi32 advapi32)
if(MSVC)
    target_compile_options(print_harness PRIVATE /W4 /permissive- /utf-8 $<$<CXX_COMPILER_ID:MSVC>:/MP>)
else()
    target_compile_options(print_harness PRIVATE -Wall -Wextra -Wno-unused-parameter -O2)
endif()


message(STATUS "Volundex ${PROJECT_VERSION} - ${CMAKE_BUILD_TYPE} - ${CMAKE_CXX_COMPILER_ID}")

# ------------------------------------------------------------------ fuzz test
# tools/fuzz.py builds and runs this. Clang only; never part of a release.
option(VOLUNDEX_FUZZ "Build fuzz_readers" OFF)
if(VOLUNDEX_FUZZ)
    get_target_property(VOLUNDEX_FUZZ_SRC volundex SOURCES)
    list(FILTER VOLUNDEX_FUZZ_SRC EXCLUDE REGEX "src/main\\.cpp$|\\.rc$")
    # The program's own main() gets another name; libFuzzer brings one.
    file(CONFIGURE OUTPUT "${CMAKE_BINARY_DIR}/gen/fuzz_main.cpp"
        CONTENT "#define main volundex_main\n#include \"main.cpp\"\n")
    add_executable(fuzz_readers EXCLUDE_FROM_ALL tests/fuzz/fuzz_readers.cpp
        "${CMAKE_BINARY_DIR}/gen/fuzz_main.cpp" ${VOLUNDEX_FUZZ_SRC})
    add_dependencies(fuzz_readers volundex_assets)
    target_include_directories(fuzz_readers PRIVATE src "${CMAKE_BINARY_DIR}/gen")
    target_compile_definitions(fuzz_readers PRIVATE
        WIN32_LEAN_AND_MEAN NOMINMAX UNICODE _UNICODE _WIN32_WINNT=0x0A00 _CRT_SECURE_NO_WARNINGS)
    target_compile_options(fuzz_readers PRIVATE -O1 -g -fsanitize=address,undefined
        -fno-sanitize-recover=undefined
        -fsanitize-coverage=inline-8bit-counters,indirect-calls,trace-cmp,pc-table)
    target_link_options(fuzz_readers PRIVATE -fsanitize=address,undefined)
    # The MinGW driver knows no -fsanitize=fuzzer, but it does ship the library.
    execute_process(COMMAND "${CMAKE_CXX_COMPILER}" -print-resource-dir
        OUTPUT_VARIABLE VOLUNDEX_CLANG_DIR OUTPUT_STRIP_TRAILING_WHITESPACE)
    target_link_libraries(fuzz_readers PRIVATE
        "${VOLUNDEX_CLANG_DIR}/lib/windows/libclang_rt.fuzzer-x86_64.a")
    target_link_libraries(fuzz_readers PRIVATE
        ws2_32 shell32 advapi32 netapi32 vssapi ole32 winspool gdi32 version propsys)
endif()
