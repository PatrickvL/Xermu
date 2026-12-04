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
#define FATX_FAT_CACHE_SECTORS    8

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
	struct FATX_FCB* OpenFcbs;           // shared FCBs of open files and directories
	// FAT sectors read last, direct-mapped by sector number (touched at
	// DISPATCH_LEVEL only, shared lockers read the FAT at once).  Written
	// back: an entry change marks its sector dirty, and the sector goes to
	// the disk when a writer evicts it, at a file's cleanup, a flush, a raw
	// volume access, a dismount and at shutdown (FatxFlushFat).
	ULONG FatCacheSector[FATX_FAT_CACHE_SECTORS];   // FAT sector number + 1, 0 = empty
	UCHAR FatCache[FATX_FAT_CACHE_SECTORS][512];
	BOOLEAN FatCacheDirty[FATX_FAT_CACHE_SECTORS];
	ULONG AllocHint;                     // where the next free-cluster search starts
};
using PFATX_VOLUME_EXTENSION = FATX_VOLUME_EXTENSION *;

// File control block (FILE_OBJECT::FsContext): one per open file or directory,
// shared by all its handles, so they see one size and cluster chain, sharing
// is checked across them and a delete waits for the last one.  The volume and
// root directory opens get a private FCB each.
struct FATX_FCB {
	struct FATX_FCB* Next;   // the volume's list of shared FCBs
	LONG ReferenceCount;     // file objects using it (dropped on IRP_MJ_CLOSE)
	LONG CleanupCount;       // handles still open (dropped on IRP_MJ_CLEANUP)
	ULONG FirstCluster;      // first cluster of the file/dir data (0 = empty)
	ULONG FileSize;          // bytes (0 for directories)
	UCHAR Attributes;        // FILE_ATTRIBUTE_* (DIRECTORY set for directories)
	BOOLEAN IsRoot;          // the volume root directory
	BOOLEAN IsVolume;        // the volume device itself
	BOOLEAN DeletePending;   // delete at the last cleanup
	// Location of this file's directory entry, for size/time updates on write;
	// it also identifies the file among the open ones.
	ULONGLONG DirentOffset;  // partition-relative byte offset of the 64-byte dirent (0 if none)
	ULONG ParentCluster;     // first cluster of the directory holding that entry
	ULONG CreationTime;
	ULONG LastWriteTime;
	ULONG LastAccessTime;
	SHARE_ACCESS ShareAccess;
};
using PFATX_FCB = FATX_FCB *;

// Per-open context (FILE_OBJECT::FsContext2).
struct FATX_CCB {
	BOOLEAN DeleteOnClose;   // FILE_DELETE_ON_CLOSE: set DeletePending at cleanup
	// Directory enumeration state (IRP_MJ_DIRECTORY_CONTROL).
	BOOLEAN DirMaskSet;      // the first query on this handle set the mask
	UCHAR DirMaskLength;
	ULONG DirScanIndex;      // index of the next directory entry to examine
	CHAR DirMask[FATX_DIR_MASK_MAX];
};
using PFATX_CCB = FATX_CCB *;

NTSTATUS FatxCreateVolume(PDEVICE_OBJECT DeviceObject);
