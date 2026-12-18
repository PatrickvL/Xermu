/*
* SPDX-License-Identifier: GPL-2.0+
*
* ergo720                Copyright (c) 2024
*
* This program is free software; you can redistribute it
* and/or modify it under the terms of the GNU General Public
* License as published by the Free Software Foundation; either
* version 2 of the License, or (at your option) any later version.
*
* This program is distributed in the hope that it will be useful,
* but WITHOUT ANY WARRANTY; without even the implied warranty
* of MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
* GNU General Public License for more details.
*
* You should have received a copy of the GNU General Public License
* along with this program; if not, write to the Free Software Foundation, Inc.,
* 51 Franklin Street, Fifth Floor, Boston, MA 02110-1301, USA.
*/

// Ported from nboxkrnl src/io/cdrom/xdvdfs.hpp @ 9c81dbfa358db6872d26652d9c6dc5988de87f58; see oxkrnl/NOTICE.
// Adapted: nboxkrnl's file info names a host file handle; here it describes the
// file on the disc (first sector, size, attributes) and carries the directory
// enumeration state, and the volume extension holds what the volume
// descriptor says (root directory, timestamp) and a one-sector cache.

#pragma once

#include "io.hpp"
#include "iop.hpp"

// On-disc format (public, xboxdevwiki "XDVDFS"): 2048-byte sectors; the
// volume descriptor at sector 32 begins and ends (at 0x7EC) with
// "MICROSOFT*XBOX*MEDIA" and names the root directory's sector and size and
// the volume's FILETIME.  A directory is a binary search tree of 4-byte
// aligned entries that never cross a sector; unused bytes are 0xFF.
#define XDVDFS_VOLUME_DESCRIPTOR_SECTOR 32
#define XDVDFS_SIGNATURE                "MICROSOFT*XBOX*MEDIA"
#define XDVDFS_SIGNATURE_LENGTH         20
#define XDVDFS_TAIL_SIGNATURE_OFFSET    0x7EC
#define XDVDFS_DIRENT_FIXED_SIZE        14
#define XDVDFS_MAX_NAME_LENGTH          255
#define XDVDFS_DIR_MASK_MAX             64      // longest wildcard pattern a directory query keeps

struct XISO_FILE_INFO {
	ULONG FirstSector;        // first sector of the file or directory data
	ULONG FileSize;           // bytes (the directory's size for directories)
	ULONG FileId;             // where its entry lives (disc byte offset >> 2); the root and volume have their own
	UCHAR Attributes;         // FILE_ATTRIBUTE_* as on the disc
	BOOLEAN IsDirectory;
	BOOLEAN IsVolume;         // the volume device itself (raw sector access)
	// Directory enumeration (IRP_MJ_DIRECTORY_CONTROL).
	BOOLEAN DirMaskSet;
	UCHAR DirMaskLength;
	ULONG DirScanOffset;      // enumeration: 0, the last entry returned + 1, or 0xFFFFFFFF at the end
	CHAR DirMask[XDVDFS_DIR_MASK_MAX];
};
using PXISO_FILE_INFO = XISO_FILE_INFO *;

struct XISO_VOLUME_EXTENSION {
	PDEVICE_OBJECT TargetDeviceObject;
	ULONG SectorSize;
	ULONG PartitionSectorCount;
	ULARGE_INTEGER PartitionLength;
	ULONG RootDirectorySector;
	ULONG RootDirectorySize;
	LARGE_INTEGER Timestamp;  // the volume's FILETIME, reported for every file
	ULONG FileObjectCount;
	BOOLEAN Dismounted;
	ERWLOCK VolumeMutex;
	ULONG CachedSector;       // sector held in SectorCache, or ~0
	PUCHAR SectorCache;       // one sector, for directory walks
	ULONG MediaGeneration;    // AtapiMediaGeneration() at the mount
	PDEVICE_OBJECT VolumeDeviceObject;   // the volume's own device object
};
using PXISO_VOLUME_EXTENSION = XISO_VOLUME_EXTENSION *;

NTSTATUS XdvdfsCreateVolume(PDEVICE_OBJECT DeviceObject);
