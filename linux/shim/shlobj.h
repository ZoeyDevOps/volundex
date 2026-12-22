// Volundex - POSIX shlobj shim. SPDX-License-Identifier: Apache-2.0
#pragma once
#ifndef VOLUNDEX_LINUX_SHLOBJ_H
#define VOLUNDEX_LINUX_SHLOBJ_H
#include "windows.h"
#include "shobjidl.h"
// CSIDL / KNOWN_FOLDER_FLAG values used by the portable code.
#define CSIDL_APPDATA            0x001a
#define CSIDL_LOCAL_APPDATA      0x001c
#define CSIDL_PROFILE            0x0028
#define CSIDL_PERSONAL           0x0005
#define CSIDL_PROGRAM_FILES      0x0026
#define CSIDL_WINDOWS            0x0024
#define CSIDL_SYSTEM             0x0025
#define KF_FLAG_CREATE           0x00008000
#define KF_FLAG_DONT_VERIFY      0x00004000
#endif
