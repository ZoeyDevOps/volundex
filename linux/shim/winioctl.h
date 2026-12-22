// Volundex - POSIX winioctl shim. SPDX-License-Identifier: Apache-2.0
#pragma once
#ifndef VOLUNDEX_LINUX_WINIOCTL_H
#define VOLUNDEX_LINUX_WINIOCTL_H
#include "windows.h"

#ifndef CTL_CODE
#define FILE_DEVICE_FILE_SYSTEM 0x00000009
#define FILE_DEVICE_DISK       0x00000007
#define FILE_DEVICE_UNKNOWN    0x00000022
#define METHOD_BUFFERED        0
#define METHOD_IN_DIRECT       1
#define METHOD_OUT_DIRECT      2
#define METHOD_NEITHER         3
#define FILE_ANY_ACCESS        0
#define FILE_SPECIAL_ACCESS    (FILE_ANY_ACCESS)
#define FILE_READ_ACCESS       0x0001
#define FILE_WRITE_ACCESS      0x0002
#define CTL_CODE(DeviceType, Function, Method, Access) \
    (((DeviceType) << 16) | ((Access) << 14) | ((Function) << 2) | (Method))
#endif

#ifndef FSCTL_SET_SPARSE
#define FSCTL_SET_SPARSE 0x000900C4u
#endif
#ifndef FSCTL_GET_REPARSE_POINT
#define FSCTL_GET_REPARSE_POINT 0x000900A8u
#endif
#ifndef FSCTL_SET_REPARSE_POINT
#define FSCTL_SET_REPARSE_POINT 0x000900A4u
#endif
#ifndef FSCTL_DELETE_REPARSE_POINT
#define FSCTL_DELETE_REPARSE_POINT 0x000900ACu
#endif

typedef struct _REPARSE_DATA_BUFFER {
    DWORD ReparseTag;
    WORD  ReparseDataLength;
    WORD  Reserved;
    union {
        struct {
            WORD SubstituteNameOffset;
            WORD SubstituteNameLength;
            WORD PrintNameOffset;
            WORD PrintNameLength;
            WCHAR PathBuffer[1];
        } MountPointReparseBuffer;
        struct {
            WORD SubstituteNameOffset;
            WORD SubstituteNameLength;
            WORD PrintNameOffset;
            WORD PrintNameLength;
            DWORD Flags;
            WCHAR PathBuffer[1];
        } SymbolicLinkReparseBuffer;
        struct {
            BYTE  DataBuffer[1];
        } GenericReparseBuffer;
    };
} REPARSE_DATA_BUFFER, *PREPARSE_DATA_BUFFER;

typedef struct _STORAGE_PREDICT_FAILURE {
    DWORD PredictFailure;
    BYTE  VendorSpecific[512];
} STORAGE_PREDICT_FAILURE, *PSTORAGE_PREDICT_FAILURE;

typedef struct _NTFS_VOLUME_DATA_BUFFER {
    LONGLONG VolumeSerialNumber;
    LONGLONG NumberSectors;
    LONGLONG TotalClusters;
    LONGLONG FreeClusters;
    LONGLONG TotalReserved;
    DWORD    BytesPerSector;
    DWORD    BytesPerCluster;
    DWORD    BytesPerFileRecordSegment;
    DWORD    ClustersPerFileRecordSegment;
    LONGLONG MftValidDataLength;
    LONGLONG MftStartLcn;
    LONGLONG Mft2StartLcn;
    LONGLONG MftZoneStart;
    LONGLONG MftZoneEnd;
} NTFS_VOLUME_DATA_BUFFER, *PNTFS_VOLUME_DATA_BUFFER;

#endif // VOLUNDEX_LINUX_WINIOCTL_H
