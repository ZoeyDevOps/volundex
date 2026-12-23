// Volundex - single source of truth for the product version
// SPDX-License-Identifier: Apache-2.0
//
// This is the ONLY place the version is written down. CMakeLists.txt parses the
// three numbers below to set the CMake project version and to generate the
// Windows VERSIONINFO resource (installer/volundex.rc.in -> <build>/gen/volundex.rc).
// main.cpp prints VOLUNDEX_VERSION for the banner, `doctor`, `--version` and the
// API's product string.
//
// Bump the numbers here and every artefact follows: the exe resource, the
// banner, doctor, /api/v1/meta, both installers and their file names.
// `volundex selftest` fails if the resource and this header ever disagree.
#pragma once

#define VOLUNDEX_VERSION_MAJOR 1
#define VOLUNDEX_VERSION_MINOR 1
#define VOLUNDEX_VERSION_PATCH 0

// "1.1.0", built from the numbers above so the string cannot drift from them.
// A string literal, not a std::string, so this header stays dependency-free and
// may be included from any translation unit.
#define VOLUNDEX_STRINGIFY_(x) #x
#define VOLUNDEX_STRINGIFY(x) VOLUNDEX_STRINGIFY_(x)
#define VOLUNDEX_VERSION                                        \
    VOLUNDEX_STRINGIFY(VOLUNDEX_VERSION_MAJOR) "."               \
    VOLUNDEX_STRINGIFY(VOLUNDEX_VERSION_MINOR) "."               \
    VOLUNDEX_STRINGIFY(VOLUNDEX_VERSION_PATCH)
