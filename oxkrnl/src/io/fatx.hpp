// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// FATX, the Xbox fixed-disk file system.  The on-disk format (superblock,
// FAT16/FAT32 table, 64-byte directory entries, cluster chains) follows the
// public description on xboxdevwiki and nboxkrnl's io/hdd/fatx.cpp; the mount
// path mirrors nboxkrnl's FatxCreateVolume / FatxSetupVolumeExtension.  Unlike
// nboxkrnl -- whose file I/O is a host hypercall -- the directory lookup,
// cluster-chain read/write and the IRP handlers here parse the volume on the
// real disk through the ATA/HDD block layer.
#pragma once

#include "io.hpp"
#include "iop.hpp"

#define FATX_SIGNATURE            0x58544146u   // 'F','A','T','X' on disk, read little-endian
#define FATX_SUPERBLOCK_SIZE      0x1000u       // 4 KiB
#define FATX_MAX_NAME_LENGTH      42
#define FATX_DIRENT_SIZE          64
#define FATX_DIR_MASK_MAX         64            // longest wildcard pattern a directory query keeps

#define FATX_CLUSTER_FREE         0u
#define FATX_FAT16_RESERVED       0xFFF0u       // >= this is end/bad for FAT16
#define FATX_FAT16_EOC            0xFFFFu
#define FATX_FAT32_RESERVED       0xFFFFFFF0u
#define FATX_FAT32_EOC            0xFFFFFFFFu

#define FATX_DIRENT_END1          0x00          // name-length byte: end of directory
#define FATX_DIRENT_END2          0xFF          // name-length byte: end of directory
#define FATX_DIRENT_DELETED       0xE5          // name-length byte: deleted entry

#define FATX_VOLUME_DISMOUNTED    0x02

// In-memory state for a mounted FATX volume (the file-system device extension).
struct FATX_VOLUME_EXTENSION {
	PDEVICE_OBJECT TargetDeviceObject;   // the HDD partition device
	ULONG SectorSize;                    // 512
	ULONGLONG PartitionLength;           // bytes
	ULONG BytesPerCluster;
	ULONG NumberOfClusters;
	ULONG NumberOfClustersAvailable;
	ULONG RootDirCluster;
	ULONG FatByteLength;                 // size of the FAT region (padded)
	ULONGLONG DataOffset;                // partition-relative byte offset of cluster 1
	BOOLEAN IsFat16;
	UCHAR Flags;
	ULONG VolumeID;
	ERWLOCK VolumeMutex;
	LONG OpenFileCount;
};
using PFATX_VOLUME_EXTENSION = FATX_VOLUME_EXTENSION *;

// Per-open context (FILE_OBJECT::FsContext2).
struct FATX_FILE {
	ULONG FirstCluster;      // first cluster of the file/dir data (0 = empty)
	ULONG FileSize;          // bytes (0 for directories)
	UCHAR Attributes;        // FILE_ATTRIBUTE_* (DIRECTORY set for directories)
	BOOLEAN IsRoot;          // the volume root directory
	BOOLEAN IsVolume;        // the volume device itself
	// Location of this file's directory entry, for size/time updates on write.
	ULONGLONG DirentOffset;  // partition-relative byte offset of the 64-byte dirent (0 if none)
	ULONG CreationTime;
	ULONG LastWriteTime;
	ULONG LastAccessTime;
	SHARE_ACCESS ShareAccess;
	// Directory enumeration state (IRP_MJ_DIRECTORY_CONTROL), per open.
	ULONG DirScanIndex;      // index of the next directory entry to examine
	BOOLEAN DirMaskSet;      // the first query on this handle set the mask
	UCHAR DirMaskLength;
	CHAR DirMask[FATX_DIR_MASK_MAX];
};
using PFATX_FILE = FATX_FILE *;

NTSTATUS FatxCreateVolume(PDEVICE_OBJECT DeviceObject);
