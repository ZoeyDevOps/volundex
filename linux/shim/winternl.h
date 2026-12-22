// Volundex - POSIX winternl shim. SPDX-License-Identifier: Apache-2.0
// Declares the NT types src/ntfs.h and the Windows-only MFT engine refer to.
// The Linux build does not compile src/mft.cpp; NtQueryDirectoryFile is a
// failing stub in shim_core.cpp.
#pragma once
#ifndef VOLUNDEX_LINUX_WINTERNL_H
#define VOLUNDEX_LINUX_WINTERNL_H
#include "windows.h"

#ifndef NT_SUCCESS
#define NT_SUCCESS(Status) (((NTSTATUS)(Status)) >= 0)
#endif
#ifndef STATUS_SUCCESS
#define STATUS_SUCCESS ((NTSTATUS)0x00000000L)
#define STATUS_PENDING ((NTSTATUS)0x00000103L)
#define STATUS_NO_MORE_FILES ((NTSTATUS)0x80000006L)
#define STATUS_NO_SUCH_FILE ((NTSTATUS)0xC000000FL)
#define STATUS_OBJECT_NAME_NOT_FOUND ((NTSTATUS)0xC0000034L)
#define STATUS_ACCESS_DENIED ((NTSTATUS)0xC0000022L)
#define STATUS_INFO_LENGTH_MISMATCH ((NTSTATUS)0xC0000004L)
#define STATUS_NOT_IMPLEMENTED ((NTSTATUS)0xC0000002L)
#define STATUS_INVALID_PARAMETER ((NTSTATUS)0xC000000DL)
#endif

#define OBJECT_INHERIT_ACE 0x1
#define CONTAINER_INHERIT_ACE 0x2
#define NO_INHERITANCE 0x0
#define OBJ_CASE_INSENSITIVE 0x00000040L
#define OBJ_INHERIT 0x00000002L
#define OBJ_OPENIF 0x00000080L
#define OBJ_PERMANENT 0x00000010L
#define OBJ_EXCLUSIVE 0x00000020L
#define OBJ_OPENLINK 0x00000100L
#define OBJ_KERNEL_HANDLE 0x00000200L
#define OBJ_FORCE_ACCESS_CHECK 0x00000400L
#define OBJ_DONT_REPARSE 0x00001000L
#define OBJ_VALID_ATTRIBUTES 0x00001FF2L

typedef struct _RTL_OSVERSIONINFOW {
    ULONG dwOSVersionInfoSize;
    ULONG dwMajorVersion;
    ULONG dwMinorVersion;
    ULONG dwBuildNumber;
    ULONG dwPlatformId;
    WCHAR szCSDVersion[128];
} RTL_OSVERSIONINFOW, *PRTL_OSVERSIONINFOW;
typedef RTL_OSVERSIONINFOW RTL_OSVERSIONINFOEXW;
typedef RTL_OSVERSIONINFOEXW* PRTL_OSVERSIONINFOEXW;

#define FILE_DIRECTORY_FILE 0x00000001
#define FILE_WRITE_THROUGH 0x00000002
#define FILE_SYNCHRONOUS_IO_NONALERT 0x00000020
#define FILE_NON_DIRECTORY_FILE 0x00000040
#define FILE_OPEN_FOR_BACKUP_INTENT 0x00004000
#define FILE_OPEN_REPARSE_POINT 0x00200000
#define FILE_OPEN_BY_FILE_ID 0x00002000

#ifndef InitializeObjectAttributes
#define InitializeObjectAttributes(p, n, a, r, s) \
    do { (p)->Length = sizeof(OBJECT_ATTRIBUTES); (p)->RootDirectory = (r); \
         (p)->Attributes = (a); (p)->ObjectName = (n); (p)->SecurityDescriptor = (s); \
         (p)->SecurityQualityOfService = nullptr; } while (0)
#endif

NTSYSAPI NTSTATUS NTAPI NtQueryDirectoryFile2(HANDLE, HANDLE, PVOID, PVOID, PIO_STATUS_BLOCK,
                                              PVOID, ULONG, ULONG, BOOLEAN, PUNICODE_STRING, BOOLEAN);
#endif
