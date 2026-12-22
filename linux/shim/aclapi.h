// Volundex - POSIX aclapi shim. SPDX-License-Identifier: Apache-2.0
#pragma once
#ifndef VOLUNDEX_LINUX_ACLAPI_H
#define VOLUNDEX_LINUX_ACLAPI_H
#include "windows.h"
// The ACL/owner APIs are declared in windows.h and return failure in
// shim_core.cpp: POSIX filesystems have no Win32 security descriptor.
#ifndef OWNER_SECURITY_INFORMATION
#define OWNER_SECURITY_INFORMATION 0x00000001u
#define GROUP_SECURITY_INFORMATION 0x00000002u
#define DACL_SECURITY_INFORMATION  0x00000004u
#define SACL_SECURITY_INFORMATION  0x00000008u
#define LABEL_SECURITY_INFORMATION 0x00000010u
#define PROTECTED_DACL_SECURITY_INFORMATION 0x80000000u
#define UNPROTECTED_DACL_SECURITY_INFORMATION 0x40000000u
#define SDDL_REVISION_1 1
#define SDDL_REVISION SDDL_REVISION_1
#endif
#endif
