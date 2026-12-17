// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// FATX file system: real on-disk parsing over the ATA/HDD block layer.  The
// mount path (superblock, cluster size, FAT width, free-cluster count) follows
// nboxkrnl's FatxCreateVolume/FatxSetupVolumeExtension; the directory lookup,
// cluster-chain traversal and the create/read/query/close IRP handlers are
// written here (nboxkrnl's are host hypercalls).  See fatx.hpp and oxkrnl/NOTICE.
//
// Implemented: mount, open (volume / root / existing path), create a new file or
// directory, read and write (extending the cluster chain and the directory),
// overwrite/supersede, query information / query volume information, directory
// enumeration (IRP_MJ_DIRECTORY_CONTROL), set information (times, attributes,
// end of file, allocation, position, delete, rename), FILE_DELETE_ON_CLOSE, the
// rename target open (SL_OPEN_TARGET_DIRECTORY), close.
#include "fatx.hpp"
#include "hdd.hpp"
#include <string.h>

// FATX timestamps: a packed local date and time, two-second resolution, years
// counted from 2000 (from nboxkrnl io/hdd/fatx.cpp, see FatxPackTimestamp).
#define FATX_TIMESTAMP_SECONDS2_SHIFT 0
#define FATX_TIMESTAMP_MINUTES_SHIFT  5
#define FATX_TIMESTAMP_HOURS_SHIFT    11
#define FATX_TIMESTAMP_DAY_SHIFT      16
#define FATX_TIMESTAMP_MONTH_SHIFT    21
#define FATX_TIMESTAMP_YEAR_SHIFT     25
#define FATX_TIMESTAMP_SECONDS2_MASK  0x1F
#define FATX_TIMESTAMP_MINUTES_MASK   0x3F
#define FATX_TIMESTAMP_HOURS_MASK     0x1F
#define FATX_TIMESTAMP_DAY_MASK       0x1F
#define FATX_TIMESTAMP_MONTH_MASK     0x0F
#define FATX_TIMESTAMP_YEAR_MASK      0x7F

#pragma pack(1)
struct FATX_SUPERBLOCK {
	ULONG Signature;
	ULONG VolumeID;
	ULONG ClusterSize;     // sectors per cluster
	ULONG RootDirCluster;
	// name / online data / reserved follow, up to FATX_SUPERBLOCK_SIZE
};
struct FATX_DIRENT {
	UCHAR NameLength;
	UCHAR Attributes;
	CHAR  Name[FATX_MAX_NAME_LENGTH];
	ULONG FirstCluster;
	ULONG FileSize;
	ULONG CreationTime;
	ULONG LastWriteTime;
	ULONG LastAccessTime;
};
#pragma pack()
static_assert(sizeof(FATX_DIRENT) == FATX_DIRENT_SIZE, "FATX dirent must be 64 bytes");

static NTSTATUS XBOXAPI FatxIrpCreate(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI FatxIrpClose(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI FatxIrpRead(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI FatxIrpWrite(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI FatxIrpQueryInformation(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI FatxIrpQueryVolumeInformation(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI FatxIrpCleanup(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI FatxIrpDirectoryControl(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI FatxIrpSetInformation(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI FatxIrpFlushBuffers(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI FatxIrpDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI FatxIrpFileSystemControl(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS FatxVolumeIo(PFATX_VOLUME_EXTENSION Vol, PIRP Irp, BOOLEAN Write);
static NTSTATUS XBOXAPI FatxDriverDismountVolume(PDEVICE_OBJECT DeviceObject);
static VOID FatxMarkDismounted(PDEVICE_OBJECT DeviceObject, PFATX_VOLUME_EXTENSION Vol);

// The mounted volumes, for the shutdown notification: their dirty FAT
// sectors go to the disk before the drive's write cache does (the disk's
// notification runs after, at a lower priority).
constexpr ULONG FATX_MAX_VOLUMES = 16;
static PFATX_VOLUME_EXTENSION FatxVolumes[FATX_MAX_VOLUMES];

static VOID FatxRememberVolume(PFATX_VOLUME_EXTENSION Vol)
{
	KIRQL old = KfRaiseIrql(DISPATCH_LEVEL);
	for (ULONG i = 0; i < FATX_MAX_VOLUMES; ++i) {
		if (!FatxVolumes[i]) { FatxVolumes[i] = Vol; break; }
	}
	KfLowerIrql(old);
}

static VOID FatxForgetVolume(PFATX_VOLUME_EXTENSION Vol)
{
	KIRQL old = KfRaiseIrql(DISPATCH_LEVEL);
	for (ULONG i = 0; i < FATX_MAX_VOLUMES; ++i) {
		if (FatxVolumes[i] == Vol) FatxVolumes[i] = nullptr;
	}
	KfLowerIrql(old);
}

static NTSTATUS FatxFlushFat(PFATX_VOLUME_EXTENSION Vol);
static VOID FatxVolumeLockExclusive(PFATX_VOLUME_EXTENSION VolumeExtension);
static VOID FatxVolumeUnlock(PFATX_VOLUME_EXTENSION VolumeExtension);

static VOID XBOXAPI FatxShutdownNotification(HAL_SHUTDOWN_REGISTRATION*)
{
	for (ULONG i = 0; i < FATX_MAX_VOLUMES; ++i) {
		KIRQL old = KfRaiseIrql(DISPATCH_LEVEL);
		PFATX_VOLUME_EXTENSION Vol = FatxVolumes[i];
		KfLowerIrql(old);
		if (!Vol) continue;
		FatxVolumeLockExclusive(Vol);
		FatxFlushFat(Vol);
		FatxVolumeUnlock(Vol);
	}
}

static DRIVER_OBJECT FatxDriverObject = {
	nullptr,                               // DriverStartIo
	nullptr,                               // DriverDeleteDevice
	FatxDriverDismountVolume,              // DriverDismountVolume
	{
		FatxIrpCreate,                  // IRP_MJ_CREATE
		FatxIrpClose,                   // IRP_MJ_CLOSE
		FatxIrpRead,                    // IRP_MJ_READ
		FatxIrpWrite,                   // IRP_MJ_WRITE
		FatxIrpQueryInformation,        // IRP_MJ_QUERY_INFORMATION
		FatxIrpSetInformation,          // IRP_MJ_SET_INFORMATION
		FatxIrpFlushBuffers,            // IRP_MJ_FLUSH_BUFFERS
		FatxIrpQueryVolumeInformation,  // IRP_MJ_QUERY_VOLUME_INFORMATION
		FatxIrpDirectoryControl,        // IRP_MJ_DIRECTORY_CONTROL
		FatxIrpFileSystemControl,       // IRP_MJ_FILE_SYSTEM_CONTROL
		FatxIrpDeviceControl,           // IRP_MJ_DEVICE_CONTROL
		IoInvalidDeviceRequest,         // IRP_MJ_INTERNAL_DEVICE_CONTROL
		IoInvalidDeviceRequest,         // IRP_MJ_SHUTDOWN
		FatxIrpCleanup,                 // IRP_MJ_CLEANUP
	}
};

// ---- Locking and completion -------------------------------------------------------

static VOID FatxVolumeLockExclusive(PFATX_VOLUME_EXTENSION VolumeExtension)
{
	KeEnterCriticalRegion();
	ExAcquireReadWriteLockExclusive(&VolumeExtension->VolumeMutex);
}

static VOID FatxVolumeLockShared(PFATX_VOLUME_EXTENSION VolumeExtension)
{
	KeEnterCriticalRegion();
	ExAcquireReadWriteLockShared(&VolumeExtension->VolumeMutex);
}

static VOID FatxVolumeUnlock(PFATX_VOLUME_EXTENSION VolumeExtension)
{
	ExReleaseReadWriteLock(&VolumeExtension->VolumeMutex);
	KeLeaveCriticalRegion();
}

static NTSTATUS FatxCompleteRequest(PIRP Irp, NTSTATUS Status, PFATX_VOLUME_EXTENSION VolumeExtension)
{
	FatxVolumeUnlock(VolumeExtension);
	Irp->IoStatus.Status = Status;
	IofCompleteRequest(Irp, IO_NO_INCREMENT);
	return Status;
}

// ---- Timestamps -------------------------------------------------------------------
// FatxPackTimestamp and FatxUnpackTimestamp are nboxkrnl's (io/hdd/fatx.cpp @
// 9c81dbfa358db6872d26652d9c6dc5988de87f58, GPL-2.0-or-later, ergo720); see NOTICE.

static BOOLEAN FatxPackTimestamp(PLARGE_INTEGER Time, PULONG FatxTimestamp)
{
	LARGE_INTEGER LocalTime{ .QuadPart = Time->QuadPart + (2 * 1000 * 1000 * 10 - 1) };
	TIME_FIELDS TimeField;
	RtlTimeToTimeFields(&LocalTime, &TimeField);

	*FatxTimestamp = ((ULONG)TimeField.Year - 2000) << FATX_TIMESTAMP_YEAR_SHIFT; // fatx tracks the year from 2000
	*FatxTimestamp |= ((ULONG)TimeField.Month << FATX_TIMESTAMP_MONTH_SHIFT);
	*FatxTimestamp |= ((ULONG)TimeField.Day << FATX_TIMESTAMP_DAY_SHIFT);
	*FatxTimestamp |= ((ULONG)TimeField.Hour << FATX_TIMESTAMP_HOURS_SHIFT);
	*FatxTimestamp |= ((ULONG)TimeField.Minute << FATX_TIMESTAMP_MINUTES_SHIFT);
	*FatxTimestamp |= ((ULONG)(TimeField.Second >> 1) << FATX_TIMESTAMP_SECONDS2_SHIFT);

	return (TimeField.Year >= 2000) && (TimeField.Year <= 2000 + 127); // the years will overflow after 2127 because it's 7 bits wide
}

static LARGE_INTEGER FatxUnpackTimestamp(ULONG FatxTimestamp)
{
	TIME_FIELDS TimeField;

	TimeField.Year = ((FatxTimestamp >> FATX_TIMESTAMP_YEAR_SHIFT) & FATX_TIMESTAMP_YEAR_MASK) + 2000; // fatx tracks the year from 2000
	TimeField.Month = (FatxTimestamp >> FATX_TIMESTAMP_MONTH_SHIFT) & FATX_TIMESTAMP_MONTH_MASK;
	TimeField.Day = (FatxTimestamp >> FATX_TIMESTAMP_DAY_SHIFT) & FATX_TIMESTAMP_DAY_MASK;
	TimeField.Hour = (FatxTimestamp >> FATX_TIMESTAMP_HOURS_SHIFT) & FATX_TIMESTAMP_HOURS_MASK;
	TimeField.Minute = (FatxTimestamp >> FATX_TIMESTAMP_MINUTES_SHIFT) & FATX_TIMESTAMP_MINUTES_MASK;
	TimeField.Second = ((FatxTimestamp >> FATX_TIMESTAMP_SECONDS2_SHIFT) & FATX_TIMESTAMP_SECONDS2_MASK) * 2;
	TimeField.Millisecond = 0;

	LARGE_INTEGER LocalTime;
	if (!RtlTimeFieldsToTime(&TimeField, &LocalTime)) {
		LocalTime.QuadPart = 0;
	}

	return LocalTime;
}

// The current system time as a FATX timestamp (0, which reads back as time 0,
// when the clock is outside FATX's 2000-2127 range).
static ULONG FatxCurrentTimestamp()
{
	LARGE_INTEGER now;
	KeQuerySystemTime(&now);
	ULONG ts;
	return FatxPackTimestamp(&now, &ts) ? ts : 0;
}

// ---- On-disk helpers --------------------------------------------------------------

// Read [ByteOffset, ByteOffset+Length) of the partition, handling non-sector
// alignment on top of the sector-aligned HDD block helper.
static NTSTATUS FatxReadRaw(PDEVICE_OBJECT Hdd, ULONGLONG ByteOffset, ULONG Length, void* Dst)
{
	UCHAR* d = (UCHAR*)Dst;
	UCHAR sector[512];
	while (Length) {
		ULONGLONG aligned = ByteOffset & ~(ULONGLONG)511;
		ULONG within = (ULONG)(ByteOffset - aligned);
		if (within == 0 && Length >= 512) {
			ULONG n = (Length / 512) * 512;
			NTSTATUS s = HddReadPartition(Hdd, aligned, n, d);
			if (!NT_SUCCESS(s)) return s;
			d += n; ByteOffset += n; Length -= n;
		}
		else {
			NTSTATUS s = HddReadPartition(Hdd, aligned, 512, sector);
			if (!NT_SUCCESS(s)) return s;
			ULONG chunk = 512 - within;
			if (chunk > Length) chunk = Length;
			memcpy(d, sector + within, chunk);
			d += chunk; ByteOffset += chunk; Length -= chunk;
		}
	}
	return STATUS_SUCCESS;
}

// Partition-relative byte offset of a cluster's data (clusters are 1-based).
static ULONGLONG FatxClusterOffset(PFATX_VOLUME_EXTENSION Vol, ULONG Cluster)
{
	return Vol->DataOffset + (ULONGLONG)(Cluster - 1) * Vol->BytesPerCluster;
}

static bool FatxClusterIsEoc(PFATX_VOLUME_EXTENSION Vol, ULONG Entry)
{
	return Vol->IsFat16 ? (Entry >= FATX_FAT16_RESERVED) : (Entry >= FATX_FAT32_RESERVED);
}

// Read the FAT entry for Cluster, returning the next cluster (or an EOC/bad
// value >= the reserved range).  Walking a chain reads the same FAT sector
// for 128 or 256 clusters in a row, so the sectors read last are kept.
static NTSTATUS FatxNextCluster(PFATX_VOLUME_EXTENSION Vol, ULONG Cluster, ULONG* Next)
{
	const ULONG width = Vol->IsFat16 ? 2 : 4;
	const ULONGLONG offset = FATX_SUPERBLOCK_SIZE + (ULONGLONG)Cluster * width;
	const ULONG sector = (ULONG)(offset / 512), within = (ULONG)(offset % 512);
	const ULONG slot = sector % FATX_FAT_CACHE_SECTORS;
	KIRQL old = KfRaiseIrql(DISPATCH_LEVEL);
	bool hit = Vol->FatCacheSector[slot] == sector + 1;
	if (hit) {
		*Next = Vol->IsFat16 ? *(USHORT*)&Vol->FatCache[slot][within] : *(ULONG*)&Vol->FatCache[slot][within];
	}
	KfLowerIrql(old);
	if (hit) {
		return STATUS_SUCCESS;
	}
	UCHAR data[512];
	NTSTATUS s = FatxReadRaw(Vol->TargetDeviceObject, (ULONGLONG)sector * 512, 512, data);
	if (!NT_SUCCESS(s)) return s;
	*Next = Vol->IsFat16 ? *(USHORT*)&data[within] : *(ULONG*)&data[within];
	// A dirty slot holds another sector (this one missed), written back
	// only by a writer (FatxSetEntry) or a flush: a reader leaves it.
	old = KfRaiseIrql(DISPATCH_LEVEL);
	if (!Vol->FatCacheDirty[slot]) {
		memcpy(Vol->FatCache[slot], data, 512);
		Vol->FatCacheSector[slot] = sector + 1;
	}
	KfLowerIrql(old);
	return STATUS_SUCCESS;
}

// Write a dirty FAT sector of the cache back to the disk.  The slot keeps
// the sector, so a reader that looks for it meanwhile finds it there.
static NTSTATUS FatxWriteBackFatSlot(PFATX_VOLUME_EXTENSION Vol, ULONG slot)
{
	UCHAR data[512];
	KIRQL old = KfRaiseIrql(DISPATCH_LEVEL);
	const ULONG tag = Vol->FatCacheSector[slot];
	const bool dirty = Vol->FatCacheDirty[slot] && tag;
	if (dirty) {
		memcpy(data, Vol->FatCache[slot], 512);
		Vol->FatCacheDirty[slot] = FALSE;
	}
	KfLowerIrql(old);
	if (!dirty) return STATUS_SUCCESS;
	NTSTATUS s = HddWritePartition(Vol->TargetDeviceObject, (ULONGLONG)(tag - 1) * 512, 512, data);
	if (!NT_SUCCESS(s)) {
		old = KfRaiseIrql(DISPATCH_LEVEL);
		if (Vol->FatCacheSector[slot] == tag) Vol->FatCacheDirty[slot] = TRUE;   // still to write
		KfLowerIrql(old);
	}
	return s;
}

// Every dirty FAT sector to the disk.
static NTSTATUS FatxFlushFat(PFATX_VOLUME_EXTENSION Vol)
{
	NTSTATUS first = STATUS_SUCCESS;
	for (ULONG slot = 0; slot < FATX_FAT_CACHE_SECTORS; ++slot) {
		NTSTATUS s = FatxWriteBackFatSlot(Vol, slot);
		if (!NT_SUCCESS(s) && NT_SUCCESS(first)) first = s;
	}
	return first;
}

// Write [ByteOffset, ByteOffset+Length) of the partition, read-modifying the
// edge sectors for sub-sector writes.
static NTSTATUS FatxWriteRaw(PDEVICE_OBJECT Hdd, ULONGLONG ByteOffset, ULONG Length, const void* Src)
{
	const UCHAR* s = (const UCHAR*)Src;
	UCHAR sector[512];
	while (Length) {
		ULONGLONG aligned = ByteOffset & ~(ULONGLONG)511;
		ULONG within = (ULONG)(ByteOffset - aligned);
		if (within == 0 && Length >= 512) {
			ULONG n = (Length / 512) * 512;
			NTSTATUS st = HddWritePartition(Hdd, aligned, n, s);
			if (!NT_SUCCESS(st)) return st;
			s += n; ByteOffset += n; Length -= n;
		}
		else {
			NTSTATUS st = HddReadPartition(Hdd, aligned, 512, sector);
			if (!NT_SUCCESS(st)) return st;
			ULONG chunk = 512 - within;
			if (chunk > Length) chunk = Length;
			memcpy(sector + within, s, chunk);
			st = HddWritePartition(Hdd, aligned, 512, sector);
			if (!NT_SUCCESS(st)) return st;
			s += chunk; ByteOffset += chunk; Length -= chunk;
		}
	}
	return STATUS_SUCCESS;
}

// Write the FAT entry for Cluster, through the FAT cache.
static NTSTATUS FatxSetEntry(PFATX_VOLUME_EXTENSION Vol, ULONG Cluster, ULONG Value)
{
	const ULONG width = Vol->IsFat16 ? 2 : 4;
	const ULONGLONG offset = FATX_SUPERBLOCK_SIZE + (ULONGLONG)Cluster * width;
	const ULONG sector = (ULONG)(offset / 512), within = (ULONG)(offset % 512);
	const ULONG slot = sector % FATX_FAT_CACHE_SECTORS;
	NTSTATUS s = STATUS_SUCCESS;
	// Writers hold the volume exclusively.  The entry's sector comes into
	// its slot (the sector there written back first if dirty), is changed
	// there and marked dirty: a file growing cluster by cluster changes
	// each FAT sector 256 (FAT16) or 128 times, written once.
	KIRQL old = KfRaiseIrql(DISPATCH_LEVEL);
	bool hit = Vol->FatCacheSector[slot] == sector + 1;
	KfLowerIrql(old);
	if (!hit) {
		s = FatxWriteBackFatSlot(Vol, slot);
		UCHAR data[512];
		if (NT_SUCCESS(s)) s = FatxReadRaw(Vol->TargetDeviceObject, (ULONGLONG)sector * 512, 512, data);
		if (!NT_SUCCESS(s)) return s;
		old = KfRaiseIrql(DISPATCH_LEVEL);
		memcpy(Vol->FatCache[slot], data, 512);
		Vol->FatCacheSector[slot] = sector + 1;
		KfLowerIrql(old);
	}
	old = KfRaiseIrql(DISPATCH_LEVEL);
	if (Vol->IsFat16) *(USHORT*)&Vol->FatCache[slot][within] = (USHORT)Value;
	else *(ULONG*)&Vol->FatCache[slot][within] = Value;
	Vol->FatCacheDirty[slot] = TRUE;
	KfLowerIrql(old);
	if (Value == FATX_CLUSTER_FREE && Cluster < Vol->AllocHint) {
		Vol->AllocHint = Cluster;
	}
	return s;
}

// Allocate a free cluster, mark it end-of-chain, and return it (0 = disk full).
static ULONG FatxAllocCluster(PFATX_VOLUME_EXTENSION Vol)
{
	ULONG eoc = Vol->IsFat16 ? FATX_FAT16_EOC : FATX_FAT32_EOC;
	// From the hint (the lowest cluster that may be free) on: clusters are
	// handed out lowest first, as a scan from cluster 1 would.
	for (ULONG c = Vol->AllocHint > 1 ? Vol->AllocHint : 1; c < Vol->NumberOfClusters; ++c) {
		Vol->AllocHint = c;
		ULONG e;
		if (!NT_SUCCESS(FatxNextCluster(Vol, c, &e))) {
			return 0;
		}
		if (e == FATX_CLUSTER_FREE) {
			if (!NT_SUCCESS(FatxSetEntry(Vol, c, eoc))) {
				return 0;
			}
			if (Vol->NumberOfClustersAvailable) {
				--Vol->NumberOfClustersAvailable;
			}
			return c;
		}
	}
	return 0;
}

// Write the first-cluster, size and timestamp fields of a file's directory entry
// (its last 20 bytes) back to disk.
static NTSTATUS FatxUpdateDirent(PFATX_VOLUME_EXTENSION Vol, PFATX_FCB File)
{
	if (!File->DirentOffset) {
		return STATUS_SUCCESS;
	}
	ULONG tail[5] = { File->FirstCluster, File->FileSize, File->CreationTime, File->LastWriteTime, File->LastAccessTime };
	static_assert(offsetof(FATX_DIRENT, FirstCluster) == 0x2C && sizeof(tail) == FATX_DIRENT_SIZE - 0x2C, "dirent tail");
	return FatxWriteRaw(Vol->TargetDeviceObject, File->DirentOffset + offsetof(FATX_DIRENT, FirstCluster), sizeof(tail), tail);
}

// A pool buffer of zeros for growing files, allocated on first use (the
// kernel image has no room for it; see mm.cpp).  nullptr if the pool is out.
constexpr ULONG FATX_ZERO_CHUNK = 16u << 10;
static const UCHAR* FatxZeroBuffer()
{
	static UCHAR* volatile buffer;
	if (UCHAR* b = buffer) {
		return b;
	}
	UCHAR* b = (UCHAR*)ExAllocatePoolWithTag(FATX_ZERO_CHUNK, 'ZtaF');
	if (!b) {
		return nullptr;
	}
	memset(b, 0, FATX_ZERO_CHUNK);
	UCHAR* expected = nullptr;
	if (!__atomic_compare_exchange_n(&buffer, &expected, b, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)) {
		ExFreePool(b);   // another thread installed one first
	}
	return buffer;
}

// Write Length bytes at Offset of a file, from Src or zeros (Src = nullptr),
// allocating its first cluster and extending its chain as needed.  Does not
// touch FileSize or the directory entry.  *Written gets the bytes written; a
// full disk stops the write early (STATUS_DISK_FULL if nothing was written).
static NTSTATUS FatxWriteData(PFATX_VOLUME_EXTENSION Vol, PFATX_FCB File, ULONG Offset, ULONG Length,
	const UCHAR* Src, ULONG* Written)
{
	static const UCHAR zeros[512] = {};
	*Written = 0;
	if (Length == 0) {
		return STATUS_SUCCESS;
	}
	if (File->FirstCluster == 0) {
		ULONG c = FatxAllocCluster(Vol);
		if (!c) {
			return STATUS_DISK_FULL;
		}
		File->FirstCluster = c;
	}

	// Walk to the starting cluster, extending the chain if the write begins past
	// the currently allocated range.
	ULONG clusterIndex = Offset / Vol->BytesPerCluster;
	ULONG within = Offset % Vol->BytesPerCluster;
	ULONG cluster = File->FirstCluster;
	for (ULONG k = 0; k < clusterIndex; ++k) {
		ULONG next;
		NTSTATUS s = FatxNextCluster(Vol, cluster, &next);
		if (!NT_SUCCESS(s)) return s;
		if (next == 0 || FatxClusterIsEoc(Vol, next)) {
			ULONG nc = FatxAllocCluster(Vol);
			if (!nc) return STATUS_DISK_FULL;
			if (!NT_SUCCESS(FatxSetEntry(Vol, cluster, nc))) return STATUS_IO_DEVICE_ERROR;
			next = nc;
		}
		cluster = next;
	}

	ULONG remaining = Length;
	while (remaining) {
		ULONG avail = Vol->BytesPerCluster - within;
		ULONG chunk = avail < remaining ? avail : remaining;
		ULONGLONG at = FatxClusterOffset(Vol, cluster) + within;
		if (Src) {
			NTSTATUS s = FatxWriteRaw(Vol->TargetDeviceObject, at, chunk, Src);
			if (!NT_SUCCESS(s)) return s;
			Src += chunk;
		}
		else {
			// One write command per FATX_ZERO_CHUNK rather than per sector:
			// growing a file by hundreds of MB issued a command per 512 bytes.
			const UCHAR* z = FatxZeroBuffer();
			const ULONG zlen = z ? FATX_ZERO_CHUNK : sizeof(zeros);
			if (!z) z = zeros;
			for (ULONG done = 0; done < chunk;) {
				ULONG n = chunk - done < zlen ? chunk - done : zlen;
				NTSTATUS s = FatxWriteRaw(Vol->TargetDeviceObject, at + done, n, z);
				if (!NT_SUCCESS(s)) return s;
				done += n;
			}
		}
		remaining -= chunk;
		*Written += chunk;
		within = 0;
		if (remaining) {
			ULONG next;
			NTSTATUS s = FatxNextCluster(Vol, cluster, &next);
			if (!NT_SUCCESS(s)) return s;
			if (next == 0 || FatxClusterIsEoc(Vol, next)) {
				ULONG nc = FatxAllocCluster(Vol);
				if (!nc) return STATUS_SUCCESS;   // out of space: keep the bytes written so far
				if (!NT_SUCCESS(FatxSetEntry(Vol, cluster, nc))) return STATUS_IO_DEVICE_ERROR;
				next = nc;
			}
			cluster = next;
		}
	}
	return STATUS_SUCCESS;
}

// Free the cluster chain starting at Cluster (to its end-of-chain mark).
static NTSTATUS FatxFreeChain(PFATX_VOLUME_EXTENSION Vol, ULONG Cluster)
{
	ULONG guard = 0;
	while (Cluster != 0 && !FatxClusterIsEoc(Vol, Cluster) && Cluster < Vol->NumberOfClusters) {
		ULONG next;
		NTSTATUS s = FatxNextCluster(Vol, Cluster, &next);
		if (!NT_SUCCESS(s)) return s;
		s = FatxSetEntry(Vol, Cluster, FATX_CLUSTER_FREE);
		if (!NT_SUCCESS(s)) return s;
		++Vol->NumberOfClustersAvailable;
		Cluster = next;
		if (++guard > Vol->NumberOfClusters) {
			return STATUS_IO_DEVICE_ERROR;   // cycle guard
		}
	}
	return STATUS_SUCCESS;
}

// Set a file's size: a smaller size frees the clusters past the new end (all
// of them for 0), a larger one allocates clusters and zero-fills up to it.
// Updates the directory entry and the write time.
static NTSTATUS FatxSetFileSize(PFATX_VOLUME_EXTENSION Vol, PFATX_FCB File, ULONGLONG NewSize64)
{
	if (NewSize64 > 0xFFFFFFFFull) {
		return STATUS_DISK_FULL;   // FATX sizes are 32 bits
	}
	ULONG NewSize = (ULONG)NewSize64;
	if (NewSize > File->FileSize) {
		// Fail at once when the clusters are not there, rather than after
		// zero-filling what there is.
		const ULONG bpc = Vol->BytesPerCluster;
		const ULONG have = File->FirstCluster ? (File->FileSize + bpc - 1) / bpc : 0;
		const ULONG need = (ULONG)(((ULONGLONG)NewSize + bpc - 1) / bpc);
		if (need > have && need - have > Vol->NumberOfClustersAvailable) {
			return STATUS_DISK_FULL;
		}
		ULONG grow = NewSize - File->FileSize, written;
		NTSTATUS s = FatxWriteData(Vol, File, File->FileSize, grow, nullptr, &written);
		if (NT_SUCCESS(s) && written != grow) {
			s = STATUS_DISK_FULL;
		}
		if (!NT_SUCCESS(s)) {
			return s;
		}
	}
	else {
		// Keep ceil(NewSize / cluster) clusters, free the rest.
		ULONG keep = NewSize / Vol->BytesPerCluster + ((NewSize % Vol->BytesPerCluster) != 0);
		if (keep == 0) {
			NTSTATUS s = FatxFreeChain(Vol, File->FirstCluster);
			if (!NT_SUCCESS(s)) return s;
			File->FirstCluster = 0;
		}
		else if (File->FirstCluster) {
			ULONG cluster = File->FirstCluster;
			for (ULONG k = 1; k < keep; ++k) {
				ULONG next;
				NTSTATUS s = FatxNextCluster(Vol, cluster, &next);
				if (!NT_SUCCESS(s)) return s;
				if (next == 0 || FatxClusterIsEoc(Vol, next)) {
					break;   // the chain is already this short
				}
				cluster = next;
			}
			ULONG tail;
			NTSTATUS s = FatxNextCluster(Vol, cluster, &tail);
			if (!NT_SUCCESS(s)) return s;
			if (tail != 0 && !FatxClusterIsEoc(Vol, tail)) {
				s = FatxSetEntry(Vol, cluster, Vol->IsFat16 ? FATX_FAT16_EOC : FATX_FAT32_EOC);
				if (!NT_SUCCESS(s)) return s;
				s = FatxFreeChain(Vol, tail);
				if (!NT_SUCCESS(s)) return s;
			}
		}
	}
	File->FileSize = NewSize;
	File->LastWriteTime = File->LastAccessTime = FatxCurrentTimestamp();
	return FatxUpdateDirent(Vol, File);
}

// Write a file's attribute byte to its directory entry.
static NTSTATUS FatxWriteAttributes(PFATX_VOLUME_EXTENSION Vol, PFATX_FCB File)
{
	if (!File->DirentOffset) {
		return STATUS_SUCCESS;
	}
	return FatxWriteRaw(Vol->TargetDeviceObject, File->DirentOffset + offsetof(FATX_DIRENT, Attributes), 1, &File->Attributes);
}

// Case-insensitive compare of a FATX dirent name against `Name`.
static bool FatxNameEquals(const FATX_DIRENT* Dirent, POBJECT_STRING Name)
{
	if (Dirent->NameLength != Name->Length) {
		return false;
	}
	for (USHORT i = 0; i < Name->Length; ++i) {
		CHAR a = Dirent->Name[i], b = Name->Buffer[i];
		if (a >= 'a' && a <= 'z') a = (CHAR)(a - 'a' + 'A');
		if (b >= 'a' && b <= 'z') b = (CHAR)(b - 'a' + 'A');
		if (a != b) return false;
	}
	return true;
}

// Search directory `DirCluster` (a cluster chain) for `Name`.  On success fills
// `OutDirent` and the partition-relative offset of its 64-byte entry.
static NTSTATUS FatxLookupInDirectory(PFATX_VOLUME_EXTENSION Vol, ULONG DirCluster, POBJECT_STRING Name,
	FATX_DIRENT* OutDirent, ULONGLONG* OutDirentOffset)
{
	ULONG entriesPerCluster = Vol->BytesPerCluster / FATX_DIRENT_SIZE;
	ULONG cluster = DirCluster;
	ULONG guard = 0;
	while (cluster != 0 && !FatxClusterIsEoc(Vol, cluster)) {
		ULONGLONG base = FatxClusterOffset(Vol, cluster);
		for (ULONG i = 0; i < entriesPerCluster; ++i) {
			FATX_DIRENT dirent;
			ULONGLONG off = base + (ULONGLONG)i * FATX_DIRENT_SIZE;
			NTSTATUS s = FatxReadRaw(Vol->TargetDeviceObject, off, FATX_DIRENT_SIZE, &dirent);
			if (!NT_SUCCESS(s)) return s;
			if (dirent.NameLength == FATX_DIRENT_END1 || dirent.NameLength == FATX_DIRENT_END2) {
				return STATUS_OBJECT_NAME_NOT_FOUND;   // end of directory
			}
			if (dirent.NameLength == FATX_DIRENT_DELETED || dirent.NameLength > FATX_MAX_NAME_LENGTH) {
				continue;
			}
			if (FatxNameEquals(&dirent, Name)) {
				*OutDirent = dirent;
				*OutDirentOffset = off;
				return STATUS_SUCCESS;
			}
		}
		ULONG next;
		NTSTATUS s = FatxNextCluster(Vol, cluster, &next);
		if (!NT_SUCCESS(s)) return s;
		cluster = next;
		if (++guard > Vol->NumberOfClusters + 2) {
			return STATUS_IO_DEVICE_ERROR;   // cycle guard
		}
	}
	return STATUS_OBJECT_NAME_NOT_FOUND;
}

// Fill and write a fresh 64-byte directory entry at `Offset`, all three times
// set to now.
static NTSTATUS FatxWriteNewDirent(PFATX_VOLUME_EXTENSION Vol, ULONGLONG Offset, POBJECT_STRING Name, UCHAR Attributes)
{
	FATX_DIRENT dirent;
	memset(&dirent, 0, sizeof(dirent));
	dirent.NameLength = (UCHAR)Name->Length;
	dirent.Attributes = Attributes;
	memset(dirent.Name, 0xFF, sizeof(dirent.Name));
	memcpy(dirent.Name, Name->Buffer, Name->Length);
	dirent.FirstCluster = 0;
	dirent.FileSize = 0;
	dirent.CreationTime = dirent.LastWriteTime = dirent.LastAccessTime = FatxCurrentTimestamp();
	return FatxWriteRaw(Vol->TargetDeviceObject, Offset, FATX_DIRENT_SIZE, &dirent);
}

// Create a new directory entry named `Name` in directory `DirCluster`, reusing a
// deleted slot or appending at the end marker (extending the directory with a
// fresh cluster when necessary).  Returns the entry's partition offset.
static NTSTATUS FatxCreateDirent(PFATX_VOLUME_EXTENSION Vol, ULONG DirCluster, POBJECT_STRING Name,
	UCHAR Attributes, ULONGLONG* OutOffset)
{
	ULONG entriesPerCluster = Vol->BytesPerCluster / FATX_DIRENT_SIZE;
	ULONG cluster = DirCluster, prev = 0, guard = 0;
	while (cluster != 0 && !FatxClusterIsEoc(Vol, cluster)) {
		ULONGLONG base = FatxClusterOffset(Vol, cluster);
		for (ULONG i = 0; i < entriesPerCluster; ++i) {
			ULONGLONG off = base + (ULONGLONG)i * FATX_DIRENT_SIZE;
			UCHAR nameLen;
			NTSTATUS s = FatxReadRaw(Vol->TargetDeviceObject, off, 1, &nameLen);
			if (!NT_SUCCESS(s)) return s;
			if (nameLen == FATX_DIRENT_DELETED) {
				*OutOffset = off;
				return FatxWriteNewDirent(Vol, off, Name, Attributes);
			}
			if (nameLen == FATX_DIRENT_END1 || nameLen == FATX_DIRENT_END2) {
				s = FatxWriteNewDirent(Vol, off, Name, Attributes);
				if (!NT_SUCCESS(s)) return s;
				*OutOffset = off;
				if (i + 1 == entriesPerCluster) {
					// The end marker must continue in a fresh cluster.
					ULONG nc = FatxAllocCluster(Vol);
					if (!nc) return STATUS_DISK_FULL;
					if (!NT_SUCCESS(FatxSetEntry(Vol, cluster, nc))) return STATUS_IO_DEVICE_ERROR;
					UCHAR zero = 0;
					FatxWriteRaw(Vol->TargetDeviceObject, FatxClusterOffset(Vol, nc), 1, &zero);
				}
				return STATUS_SUCCESS;
			}
		}
		prev = cluster;
		ULONG next;
		NTSTATUS s = FatxNextCluster(Vol, cluster, &next);
		if (!NT_SUCCESS(s)) return s;
		cluster = next;
		if (++guard > Vol->NumberOfClusters + 2) return STATUS_IO_DEVICE_ERROR;
	}
	// Directory full: append a new cluster.
	ULONG nc = FatxAllocCluster(Vol);
	if (!nc) return STATUS_DISK_FULL;
	if (prev && !NT_SUCCESS(FatxSetEntry(Vol, prev, nc))) return STATUS_IO_DEVICE_ERROR;
	ULONGLONG off = FatxClusterOffset(Vol, nc);
	NTSTATUS s = FatxWriteNewDirent(Vol, off, Name, Attributes);
	if (!NT_SUCCESS(s)) return s;
	*OutOffset = off;
	if (entriesPerCluster > 1) {
		UCHAR zero = 0;
		FatxWriteRaw(Vol->TargetDeviceObject, off + FATX_DIRENT_SIZE, 1, &zero);
	}
	return STATUS_SUCCESS;
}

// ---- Mount ------------------------------------------------------------------------

static NTSTATUS FatxSetupVolumeExtension(PFATX_VOLUME_EXTENSION Vol, PPARTITION_INFORMATION PartitionInformation)
{
	UCHAR page[FATX_SUPERBLOCK_SIZE > 512 ? 512 : FATX_SUPERBLOCK_SIZE];
	// The superblock's fixed fields live in the first 16 bytes; read one sector.
	NTSTATUS s = FatxReadRaw(Vol->TargetDeviceObject, 0, sizeof(page), page);
	if (!NT_SUCCESS(s)) {
		return STATUS_UNRECOGNIZED_VOLUME;
	}
	FATX_SUPERBLOCK* sb = (FATX_SUPERBLOCK*)page;

	if (sb->Signature != FATX_SIGNATURE) {
		return STATUS_UNRECOGNIZED_VOLUME;
	}
	switch (sb->ClusterSize) {
	case 1: case 2: case 4: case 8: case 16: case 32: case 64: case 128:
		break;
	default:
		return STATUS_UNRECOGNIZED_VOLUME;
	}

	Vol->SectorSize = (ULONG)HDD_SECTOR_SIZE;
	Vol->PartitionLength = (ULONGLONG)PartitionInformation->PartitionLength.QuadPart;
	ULONG sectorShift = (ULONG)__builtin_ctz(Vol->SectorSize);   // a power of two
	Vol->BytesPerCluster = sb->ClusterSize << sectorShift;
	Vol->RootDirCluster = sb->RootDirCluster ? sb->RootDirCluster : 1;
	Vol->VolumeID = sb->VolumeID;

	// Number of clusters (as nboxkrnl computes it: over the partition minus the
	// superblock).  FAT width follows the cluster count.  BytesPerCluster is a
	// power of two, so divide by a shift (the kernel has no 64-bit divide helper).
	ULONG clusterShift = (ULONG)__builtin_ctz(Vol->BytesPerCluster);
	Vol->NumberOfClusters = (ULONG)((Vol->PartitionLength - FATX_SUPERBLOCK_SIZE) >> clusterShift);
	Vol->IsFat16 = Vol->NumberOfClusters < 0xFFF4;
	ULONG entrySize = Vol->IsFat16 ? 2 : 4;

	// The FAT follows the superblock, padded up to a 4 KiB boundary; the cluster
	// data area begins after it.
	ULONG fatBytes = Vol->NumberOfClusters * entrySize;
	Vol->FatByteLength = (fatBytes + (FATX_SUPERBLOCK_SIZE - 1)) & ~(FATX_SUPERBLOCK_SIZE - 1);
	Vol->DataOffset = (ULONGLONG)FATX_SUPERBLOCK_SIZE + Vol->FatByteLength;

	// Count free clusters by scanning the FAT.
	Vol->NumberOfClustersAvailable = 0;
	for (ULONG c = 0; c < Vol->NumberOfClusters; ++c) {
		ULONG entry;
		if (!NT_SUCCESS(FatxNextCluster(Vol, c, &entry))) {
			break;
		}
		if (entry == FATX_CLUSTER_FREE) {
			++Vol->NumberOfClustersAvailable;
		}
	}

	return STATUS_SUCCESS;
}

NTSTATUS FatxCreateVolume(PDEVICE_OBJECT DeviceObject)
{
	// Called while holding DeviceObject->DeviceLock.
	if (DeviceObject->DeviceType != FILE_DEVICE_DISK) {
		return STATUS_UNRECOGNIZED_VOLUME;
	}

	PDEVICE_OBJECT FatxDeviceObject;
	NTSTATUS Status = IoCreateDevice(&FatxDriverObject, sizeof(FATX_VOLUME_EXTENSION), nullptr, FILE_DEVICE_DISK_FILE_SYSTEM, FALSE, &FatxDeviceObject);
	if (!NT_SUCCESS(Status)) {
		return Status;
	}

	FatxDeviceObject->StackSize = FatxDeviceObject->StackSize + DeviceObject->StackSize;
	FatxDeviceObject->SectorSize = DeviceObject->SectorSize;
	if (FatxDeviceObject->AlignmentRequirement < DeviceObject->AlignmentRequirement) {
		FatxDeviceObject->AlignmentRequirement = DeviceObject->AlignmentRequirement;
	}

	PFATX_VOLUME_EXTENSION Vol = (PFATX_VOLUME_EXTENSION)FatxDeviceObject->DeviceExtension;
	memset(Vol, 0, sizeof(FATX_VOLUME_EXTENSION));
	Vol->TargetDeviceObject = DeviceObject;
	ExInitializeReadWriteLock(&Vol->VolumeMutex);

	PIDE_DISK_EXTENSION HddExtension = (PIDE_DISK_EXTENSION)DeviceObject->DeviceExtension;
	Status = FatxSetupVolumeExtension(Vol, &HddExtension->PartitionInformation);
	if (!NT_SUCCESS(Status)) {
		// Unwind: delete the FATX device object we just created.
		IoDeleteDevice(FatxDeviceObject);
		return Status;
	}

	FatxDeviceObject->Flags &= ~DO_DEVICE_INITIALIZING;
	DeviceObject->MountedOrSelfDevice = FatxDeviceObject;
	static HAL_SHUTDOWN_REGISTRATION FatxShutdown = { (void*)FatxShutdownNotification, 1, {} };
	static bool registered;
	if (!registered) {
		registered = true;
		HalRegisterShutdownNotification(&FatxShutdown, TRUE);
	}
	FatxRememberVolume(Vol);
	return STATUS_SUCCESS;
}

// ---- File control blocks ----------------------------------------------------------

static PFATX_FCB FatxAllocFcb()
{
	PFATX_FCB f = (PFATX_FCB)ExAllocatePoolWithTag(sizeof(FATX_FCB), 'FtaF');
	if (f) {
		memset(f, 0, sizeof(FATX_FCB));
	}
	return f;
}

// The open FCB of the directory entry at DirentOffset, if any.
static PFATX_FCB FatxFindFcb(PFATX_VOLUME_EXTENSION Vol, ULONGLONG DirentOffset)
{
	for (PFATX_FCB f = Vol->OpenFcbs; f; f = f->Next) {
		if (f->DirentOffset == DirentOffset) {
			return f;
		}
	}
	return nullptr;
}

static VOID FatxLinkFcb(PFATX_VOLUME_EXTENSION Vol, PFATX_FCB Fcb)
{
	Fcb->Next = Vol->OpenFcbs;
	Vol->OpenFcbs = Fcb;
}

static VOID FatxUnlinkFcb(PFATX_VOLUME_EXTENSION Vol, PFATX_FCB Fcb)
{
	for (PFATX_FCB* p = &Vol->OpenFcbs; *p; p = &(*p)->Next) {
		if (*p == Fcb) {
			*p = Fcb->Next;
			return;
		}
	}
}

// Attach a file object to an FCB with a fresh CCB: the FCB gains a reference
// and an open handle.
static NTSTATUS FatxAttachFile(PFATX_VOLUME_EXTENSION Vol, PFILE_OBJECT FileObject, PFATX_FCB Fcb)
{
	PFATX_CCB ccb = (PFATX_CCB)ExAllocatePoolWithTag(sizeof(FATX_CCB), 'CtaF');
	if (!ccb) {
		return STATUS_INSUFFICIENT_RESOURCES;
	}
	memset(ccb, 0, sizeof(FATX_CCB));
	++Fcb->ReferenceCount;
	++Fcb->CleanupCount;
	FileObject->FsContext = Fcb;
	FileObject->FsContext2 = ccb;
	InterlockedIncrement(&Vol->OpenFileCount);
	return STATUS_SUCCESS;
}

// Undo FatxAttachFile for an open that fails afterwards (the FCB stays, it is
// shared and has other references).
static VOID FatxDetachFile(PFATX_VOLUME_EXTENSION Vol, PFILE_OBJECT FileObject)
{
	PFATX_FCB fcb = (PFATX_FCB)FileObject->FsContext;
	--fcb->ReferenceCount;
	--fcb->CleanupCount;
	ExFreePool(FileObject->FsContext2);
	FileObject->FsContext = nullptr;
	FileObject->FsContext2 = nullptr;
	InterlockedDecrement(&Vol->OpenFileCount);
}

// Undo a successful attach and share-access update for an open that fails
// afterwards; frees the FCB if this open was its only user.
static VOID FatxAbortOpen(PFATX_VOLUME_EXTENSION Vol, PFILE_OBJECT FileObject)
{
	PFATX_FCB fcb = (PFATX_FCB)FileObject->FsContext;
	IoRemoveShareAccess(FileObject, &fcb->ShareAccess);
	FatxDetachFile(Vol, FileObject);
	if (fcb->ReferenceCount == 0) {
		FatxUnlinkFcb(Vol, fcb);
		ExFreePool(fcb);
	}
}

// Whether a directory holds no live entries.
static NTSTATUS FatxIsDirectoryEmpty(PFATX_VOLUME_EXTENSION Vol, ULONG DirCluster, bool* Empty)
{
	ULONG entriesPerCluster = Vol->BytesPerCluster / FATX_DIRENT_SIZE;
	ULONG cluster = DirCluster, guard = 0;
	*Empty = true;
	while (cluster != 0 && !FatxClusterIsEoc(Vol, cluster)) {
		ULONGLONG base = FatxClusterOffset(Vol, cluster);
		for (ULONG i = 0; i < entriesPerCluster; ++i) {
			UCHAR nameLength;
			NTSTATUS s = FatxReadRaw(Vol->TargetDeviceObject, base + (ULONGLONG)i * FATX_DIRENT_SIZE, 1, &nameLength);
			if (!NT_SUCCESS(s)) return s;
			if (nameLength == FATX_DIRENT_END1 || nameLength == FATX_DIRENT_END2) {
				return STATUS_SUCCESS;
			}
			if (nameLength != FATX_DIRENT_DELETED && nameLength <= FATX_MAX_NAME_LENGTH) {
				*Empty = false;
				return STATUS_SUCCESS;
			}
		}
		NTSTATUS s = FatxNextCluster(Vol, cluster, &cluster);
		if (!NT_SUCCESS(s)) return s;
		if (++guard > Vol->NumberOfClusters + 2) return STATUS_IO_DEVICE_ERROR;
	}
	return STATUS_SUCCESS;
}

// Whether an open file may be deleted: not the root or volume, not read-only,
// and a directory only when empty.
static NTSTATUS FatxCanDelete(PFATX_VOLUME_EXTENSION Vol, PFATX_FCB Fcb)
{
	if (Fcb->IsRoot || Fcb->IsVolume || !Fcb->DirentOffset || (Fcb->Attributes & FILE_ATTRIBUTE_READONLY)) {
		return STATUS_CANNOT_DELETE;
	}
	if (Fcb->Attributes & FILE_ATTRIBUTE_DIRECTORY) {
		bool empty;
		NTSTATUS s = FatxIsDirectoryEmpty(Vol, Fcb->FirstCluster, &empty);
		if (!NT_SUCCESS(s)) return s;
		if (!empty) return STATUS_DIRECTORY_NOT_EMPTY;
	}
	return STATUS_SUCCESS;
}

// Delete a file whose last handle is gone: mark its directory entry deleted,
// free its clusters and take its FCB off the volume's list (the entry's slot
// can now be reused by another file).
static NTSTATUS FatxDeleteFile(PFATX_VOLUME_EXTENSION Vol, PFATX_FCB Fcb)
{
	UCHAR deleted = FATX_DIRENT_DELETED;
	NTSTATUS s = FatxWriteRaw(Vol->TargetDeviceObject, Fcb->DirentOffset, 1, &deleted);
	if (!NT_SUCCESS(s)) return s;
	s = FatxFreeChain(Vol, Fcb->FirstCluster);
	FatxUnlinkFcb(Vol, Fcb);
	Fcb->FirstCluster = 0;
	Fcb->FileSize = 0;
	Fcb->DirentOffset = 0;
	return s;
}

// FILE_OVERWRITE(_IF) / FILE_SUPERSEDE on an existing file: drop its data and
// give it the attributes of the create (plus ARCHIVE).
static NTSTATUS FatxOverwriteFile(PFATX_VOLUME_EXTENSION Vol, PFATX_FCB Fcb, UCHAR Attributes)
{
	NTSTATUS s = FatxSetFileSize(Vol, Fcb, 0);
	if (!NT_SUCCESS(s)) {
		return s;
	}
	Fcb->Attributes = (UCHAR)(Attributes | FILE_ATTRIBUTE_ARCHIVE);
	return FatxWriteAttributes(Vol, Fcb);
}

// ---- IRP handlers -----------------------------------------------------------------

static NTSTATUS XBOXAPI FatxIrpCreate(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PFATX_VOLUME_EXTENSION Vol = (PFATX_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	FatxVolumeLockExclusive(Vol);

	PIO_STACK_LOCATION isp = IoGetCurrentIrpStackLocation(Irp);
	POBJECT_STRING RemainingName = isp->Parameters.Create.RemainingName;
	PFILE_OBJECT FileObject = isp->FileObject;
	PFILE_OBJECT RelatedFileObject = FileObject->RelatedFileObject;
	ACCESS_MASK DesiredAccess = isp->Parameters.Create.DesiredAccess;
	USHORT ShareAccess = isp->Parameters.Create.ShareAccess;
	ULONG Disposition = (isp->Parameters.Create.Options >> 24) & 0xFF;
	ULONG CreateOptions = isp->Parameters.Create.Options & 0xFFFFFF;
	// SL_OPEN_TARGET_DIRECTORY (a rename's target): open the directory that
	// holds the last component, and say whether that component exists.
	bool openTarget = (isp->Flags & SL_OPEN_TARGET_DIRECTORY) != 0;
	bool openTargetParent = false, targetExists = false;
	UCHAR CreateAttributes = (UCHAR)(isp->Parameters.Create.FileAttributes &
		(FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE));

	if (Vol->Flags & FATX_VOLUME_DISMOUNTED) {
		return FatxCompleteRequest(Irp, STATUS_VOLUME_DISMOUNTED, Vol);
	}

	// Starting directory: the related directory's first cluster, else the root.
	ULONG dirCluster = Vol->RootDirCluster;
	bool openVolume = false, openDirectory = false;
	if (RelatedFileObject) {
		PFATX_FCB rel = (PFATX_FCB)RelatedFileObject->FsContext;
		if (!rel || !(rel->Attributes & FILE_ATTRIBUTE_DIRECTORY)) {
			return FatxCompleteRequest(Irp, STATUS_INVALID_PARAMETER, Vol);
		}
		dirCluster = rel->IsRoot ? Vol->RootDirCluster : rel->FirstCluster;
	}

	FATX_DIRENT target;
	ULONGLONG direntOffset = 0;
	bool haveTarget = false;        // target describes an existing on-disk entry
	bool targetIsRoot = false;
	bool doCreate = false;          // the last component is missing and must be created
	OBJECT_STRING createName = {};
	ULONG createParent = 0;

	if (RemainingName->Length == 0 && !RelatedFileObject) {
		// Open the volume device itself.
		openVolume = true;
	}
	else {
		// Walk the path components.
		OBJECT_STRING ori = *RemainingName, first, rem;
		bool done = false;
		while (!done) {
			ObpParseName(&ori, &first, &rem);
			if (first.Length == 0) {
				// "\" or the related directory itself: open this directory.
				targetIsRoot = true;
				openDirectory = true;
				done = true;
				break;
			}
			if (first.Length > FATX_MAX_NAME_LENGTH) {
				return FatxCompleteRequest(Irp, STATUS_OBJECT_NAME_INVALID, Vol);
			}
			NTSTATUS s = FatxLookupInDirectory(Vol, dirCluster, &first, &target, &direntOffset);
			if (openTarget && rem.Length == 0) {
				if (!NT_SUCCESS(s) && s != STATUS_OBJECT_NAME_NOT_FOUND) {
					return FatxCompleteRequest(Irp, s, Vol);
				}
				targetExists = NT_SUCCESS(s);
				openTargetParent = true;
				done = true;
				break;
			}
			if (s == STATUS_OBJECT_NAME_NOT_FOUND) {
				if (rem.Length == 0) {
					// Last component missing: create it if the disposition allows.
					if ((Disposition == FILE_CREATE) || (Disposition == FILE_OPEN_IF) ||
						(Disposition == FILE_OVERWRITE_IF) || (Disposition == FILE_SUPERSEDE)) {
						doCreate = true;
						createName = first;
						createParent = dirCluster;
						done = true;
						break;
					}
					return FatxCompleteRequest(Irp, STATUS_OBJECT_NAME_NOT_FOUND, Vol);
				}
				return FatxCompleteRequest(Irp, STATUS_OBJECT_PATH_NOT_FOUND, Vol);
			}
			if (!NT_SUCCESS(s)) {
				return FatxCompleteRequest(Irp, s, Vol);
			}
			if (rem.Length == 0) {
				haveTarget = true;
				done = true;
				break;
			}
			// Must be a directory to continue descending.
			if (!(target.Attributes & FILE_ATTRIBUTE_DIRECTORY)) {
				return FatxCompleteRequest(Irp, STATUS_OBJECT_PATH_NOT_FOUND, Vol);
			}
			dirCluster = target.FirstCluster ? target.FirstCluster : Vol->RootDirCluster;
			ori = rem;
		}
	}

	if (openTargetParent) {
		PFATX_FCB dir = FatxAllocFcb();
		if (!dir) {
			return FatxCompleteRequest(Irp, STATUS_INSUFFICIENT_RESOURCES, Vol);
		}
		dir->IsRoot = dirCluster == Vol->RootDirCluster;
		dir->FirstCluster = dirCluster;
		dir->Attributes = FILE_ATTRIBUTE_DIRECTORY;
		NTSTATUS as = FatxAttachFile(Vol, FileObject, dir);
		if (!NT_SUCCESS(as)) {
			ExFreePool(dir);
			return FatxCompleteRequest(Irp, as, Vol);
		}
		IoSetShareAccess(DesiredAccess, ShareAccess, FileObject, &dir->ShareAccess);
		Irp->IoStatus.Information = targetExists ? FILE_EXISTS : FILE_DOES_NOT_EXIST;
		return FatxCompleteRequest(Irp, STATUS_SUCCESS, Vol);
	}
	if (haveTarget && (Disposition == FILE_CREATE)) {
		return FatxCompleteRequest(Irp, STATUS_OBJECT_NAME_COLLISION, Vol);
	}
	if ((CreateOptions & FILE_DELETE_ON_CLOSE) && (openVolume || openDirectory ||
		(haveTarget && (target.Attributes & FILE_ATTRIBUTE_READONLY)))) {
		return FatxCompleteRequest(Irp, STATUS_CANNOT_DELETE, Vol);
	}
	// Overwriting an existing entry: only files that are not read-only.
	bool overwrite = haveTarget &&
		((Disposition == FILE_OVERWRITE) || (Disposition == FILE_OVERWRITE_IF) || (Disposition == FILE_SUPERSEDE));
	ULONG openedInformation = FILE_OPENED;
	if (overwrite) {
		if (target.Attributes & FILE_ATTRIBUTE_DIRECTORY) {
			return FatxCompleteRequest(Irp, STATUS_OBJECT_NAME_COLLISION, Vol);
		}
		if (target.Attributes & FILE_ATTRIBUTE_READONLY) {
			return FatxCompleteRequest(Irp, STATUS_ACCESS_DENIED, Vol);
		}
		openedInformation = (Disposition == FILE_SUPERSEDE) ? FILE_SUPERSEDED : FILE_OVERWRITTEN;
	}

	// Create a new file or directory for a missing last component.
	if (doCreate) {
		UCHAR attr = (CreateOptions & FILE_DIRECTORY_FILE) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_ARCHIVE;
		attr |= CreateAttributes;
		PFATX_FCB nf = FatxAllocFcb();
		if (!nf) {
			return FatxCompleteRequest(Irp, STATUS_INSUFFICIENT_RESOURCES, Vol);
		}
		ULONGLONG newOff = 0;
		NTSTATUS cs = FatxCreateDirent(Vol, createParent, &createName, attr, &newOff);
		if (!NT_SUCCESS(cs)) {
			ExFreePool(nf);
			return FatxCompleteRequest(Irp, cs, Vol);
		}
		nf->Attributes = attr;
		nf->DirentOffset = newOff;
		nf->ParentCluster = createParent;
		nf->FirstCluster = 0;
		nf->FileSize = 0;
		FatxReadRaw(Vol->TargetDeviceObject, newOff + offsetof(FATX_DIRENT, CreationTime), 4, &nf->CreationTime);
		nf->LastWriteTime = nf->LastAccessTime = nf->CreationTime;
		if (attr & FILE_ATTRIBUTE_DIRECTORY) {
			ULONG c = FatxAllocCluster(Vol);
			if (!c) {
				ExFreePool(nf);
				return FatxCompleteRequest(Irp, STATUS_DISK_FULL, Vol);
			}
			nf->FirstCluster = c;
			UCHAR zero = 0;   // empty directory: first entry is the end marker
			FatxWriteRaw(Vol->TargetDeviceObject, FatxClusterOffset(Vol, c), 1, &zero);
			FatxUpdateDirent(Vol, nf);
		}
		NTSTATUS as = FatxAttachFile(Vol, FileObject, nf);
		if (!NT_SUCCESS(as)) {
			ExFreePool(nf);
			return FatxCompleteRequest(Irp, as, Vol);
		}
		IoSetShareAccess(DesiredAccess, ShareAccess, FileObject, &nf->ShareAccess);
		FatxLinkFcb(Vol, nf);
		((PFATX_CCB)FileObject->FsContext2)->DeleteOnClose = (CreateOptions & FILE_DELETE_ON_CLOSE) != 0;
		Irp->IoStatus.Information = FILE_CREATED;
		return FatxCompleteRequest(Irp, STATUS_SUCCESS, Vol);
	}

	if (!openVolume && !haveTarget && !openDirectory) {
		return FatxCompleteRequest(Irp, STATUS_OBJECT_NAME_NOT_FOUND, Vol);
	}

	if (haveTarget) {
		if ((target.Attributes & FILE_ATTRIBUTE_DIRECTORY) && (CreateOptions & FILE_NON_DIRECTORY_FILE)) {
			return FatxCompleteRequest(Irp, STATUS_FILE_IS_A_DIRECTORY, Vol);
		}
		if (!(target.Attributes & FILE_ATTRIBUTE_DIRECTORY) && (CreateOptions & FILE_DIRECTORY_FILE)) {
			return FatxCompleteRequest(Irp, STATUS_NOT_A_DIRECTORY, Vol);
		}
		// An entry already open shares its FCB, after the sharing check.
		PFATX_FCB open = FatxFindFcb(Vol, direntOffset);
		if (open) {
			if (open->DeletePending) {
				return FatxCompleteRequest(Irp, STATUS_DELETE_PENDING, Vol);
			}
			NTSTATUS as = FatxAttachFile(Vol, FileObject, open);
			if (!NT_SUCCESS(as)) {
				return FatxCompleteRequest(Irp, as, Vol);
			}
			NTSTATUS ss = IoCheckShareAccess(DesiredAccess, ShareAccess, FileObject, &open->ShareAccess, TRUE);
			if (!NT_SUCCESS(ss)) {
				FatxDetachFile(Vol, FileObject);
				return FatxCompleteRequest(Irp, ss, Vol);
			}
			if (overwrite) {
				NTSTATUS os = FatxOverwriteFile(Vol, open, CreateAttributes);
				if (!NT_SUCCESS(os)) {
					FatxAbortOpen(Vol, FileObject);
					return FatxCompleteRequest(Irp, os, Vol);
				}
			}
			((PFATX_CCB)FileObject->FsContext2)->DeleteOnClose = (CreateOptions & FILE_DELETE_ON_CLOSE) != 0;
			Irp->IoStatus.Information = openedInformation;
			return FatxCompleteRequest(Irp, STATUS_SUCCESS, Vol);
		}
	}

	PFATX_FCB file = FatxAllocFcb();
	if (!file) {
		return FatxCompleteRequest(Irp, STATUS_INSUFFICIENT_RESOURCES, Vol);
	}

	if (openVolume) {
		file->IsVolume = TRUE;
		file->Attributes = 0;
	}
	else if (openDirectory) {
		file->IsRoot = targetIsRoot && !RelatedFileObject;
		file->FirstCluster = dirCluster;
		file->Attributes = FILE_ATTRIBUTE_DIRECTORY;
	}
	else {
		file->FirstCluster = target.FirstCluster;
		file->FileSize = target.FileSize;
		file->Attributes = target.Attributes;
		file->DirentOffset = direntOffset;
		file->ParentCluster = dirCluster;
		file->CreationTime = target.CreationTime;
		file->LastWriteTime = target.LastWriteTime;
		file->LastAccessTime = target.LastAccessTime;
	}

	NTSTATUS as = FatxAttachFile(Vol, FileObject, file);
	if (!NT_SUCCESS(as)) {
		ExFreePool(file);
		return FatxCompleteRequest(Irp, as, Vol);
	}
	IoSetShareAccess(DesiredAccess, ShareAccess, FileObject, &file->ShareAccess);
	if (file->DirentOffset) {
		FatxLinkFcb(Vol, file);   // volume and directory-by-handle opens stay private
	}
	if (overwrite) {
		NTSTATUS os = FatxOverwriteFile(Vol, file, CreateAttributes);
		if (!NT_SUCCESS(os)) {
			FatxAbortOpen(Vol, FileObject);
			return FatxCompleteRequest(Irp, os, Vol);
		}
	}
	((PFATX_CCB)FileObject->FsContext2)->DeleteOnClose = (CreateOptions & FILE_DELETE_ON_CLOSE) != 0;
	Irp->IoStatus.Information = openedInformation;
	return FatxCompleteRequest(Irp, STATUS_SUCCESS, Vol);
}

static NTSTATUS XBOXAPI FatxIrpRead(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PFATX_VOLUME_EXTENSION Vol = (PFATX_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	FatxVolumeLockShared(Vol);

	PIO_STACK_LOCATION isp = IoGetCurrentIrpStackLocation(Irp);
	PFILE_OBJECT FileObject = isp->FileObject;
	ULONG Length = isp->Parameters.Read.Length;
	LARGE_INTEGER FileOffset = isp->Parameters.Read.ByteOffset;
	PVOID Buffer = Irp->UserBuffer;
	PFATX_FCB file = (PFATX_FCB)FileObject->FsContext;

	if (Vol->Flags & FATX_VOLUME_DISMOUNTED) {
		return FatxCompleteRequest(Irp, STATUS_VOLUME_DISMOUNTED, Vol);
	}
	if (FileObject->Flags & FO_CLEANUP_COMPLETE) {
		return FatxCompleteRequest(Irp, STATUS_FILE_CLOSED, Vol);
	}
	if (file && file->IsVolume) {
		return FatxVolumeIo(Vol, Irp, FALSE);
	}
	if (!file || (file->Attributes & FILE_ATTRIBUTE_DIRECTORY)) {
		return FatxCompleteRequest(Irp, STATUS_INVALID_DEVICE_REQUEST, Vol);
	}
	if (Length == 0) {
		Irp->IoStatus.Information = 0;
		return FatxCompleteRequest(Irp, STATUS_SUCCESS, Vol);
	}
	if (FileOffset.u.HighPart || (FileOffset.u.LowPart >= file->FileSize)) {
		return FatxCompleteRequest(Irp, STATUS_END_OF_FILE, Vol);
	}
	if ((FileOffset.u.LowPart + Length) > file->FileSize) {
		Length = file->FileSize - FileOffset.u.LowPart;
	}

	// Walk the cluster chain to the starting cluster.
	ULONG startOffset = FileOffset.u.LowPart;
	ULONG clusterIndex = startOffset / Vol->BytesPerCluster;
	ULONG offsetInCluster = startOffset % Vol->BytesPerCluster;
	ULONG cluster = file->FirstCluster;
	for (ULONG k = 0; k < clusterIndex; ++k) {
		if (cluster == 0 || FatxClusterIsEoc(Vol, cluster)) {
			return FatxCompleteRequest(Irp, STATUS_END_OF_FILE, Vol);
		}
		ULONG next;
		NTSTATUS s = FatxNextCluster(Vol, cluster, &next);
		if (!NT_SUCCESS(s)) {
			return FatxCompleteRequest(Irp, s, Vol);
		}
		cluster = next;
	}

	UCHAR* dst = (UCHAR*)Buffer;
	ULONG remaining = Length;
	while (remaining && cluster != 0 && !FatxClusterIsEoc(Vol, cluster)) {
		// One disk read for a run of clusters that follow each other on the
		// disk (a cluster at a time, a 64 KB read of 4 KB clusters took 16
		// drive commands, each a wait that charges the reader's quantum).
		const ULONGLONG start = FatxClusterOffset(Vol, cluster) + offsetInCluster;
		ULONG avail = Vol->BytesPerCluster - offsetInCluster;
		ULONG chunk = avail < remaining ? avail : remaining;
		ULONG next = cluster;
		bool more = chunk < remaining;
		while (more) {
			NTSTATUS s = FatxNextCluster(Vol, cluster, &next);
			if (!NT_SUCCESS(s)) {
				return FatxCompleteRequest(Irp, s, Vol);
			}
			if (next != cluster + 1 || FatxClusterIsEoc(Vol, next)) {
				break;
			}
			cluster = next;
			ULONG add = Vol->BytesPerCluster < remaining - chunk ? Vol->BytesPerCluster : remaining - chunk;
			chunk += add;
			more = chunk < remaining;
		}
		NTSTATUS s = FatxReadRaw(Vol->TargetDeviceObject, start, chunk, dst);
		if (!NT_SUCCESS(s)) {
			return FatxCompleteRequest(Irp, s, Vol);
		}
		dst += chunk;
		remaining -= chunk;
		offsetInCluster = 0;
		if (remaining) {
			cluster = next;   // the cluster after the run, looked up already
		}
	}

	ULONG bytesRead = Length - remaining;
	if (FileObject->Flags & FO_SYNCHRONOUS_IO) {
		FileObject->CurrentByteOffset.QuadPart = (ULONGLONG)startOffset + bytesRead;
	}
	Irp->IoStatus.Information = bytesRead;
	return FatxCompleteRequest(Irp, STATUS_SUCCESS, Vol);
}

static NTSTATUS XBOXAPI FatxIrpWrite(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PFATX_VOLUME_EXTENSION Vol = (PFATX_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	FatxVolumeLockExclusive(Vol);

	PIO_STACK_LOCATION isp = IoGetCurrentIrpStackLocation(Irp);
	PFILE_OBJECT FileObject = isp->FileObject;
	ULONG Length = isp->Parameters.Write.Length;
	LARGE_INTEGER FileOffset = isp->Parameters.Write.ByteOffset;
	const UCHAR* src = (const UCHAR*)Irp->UserBuffer;
	PFATX_FCB file = (PFATX_FCB)FileObject->FsContext;

	if (Vol->Flags & FATX_VOLUME_DISMOUNTED) {
		return FatxCompleteRequest(Irp, STATUS_VOLUME_DISMOUNTED, Vol);
	}
	if (FileObject->Flags & FO_CLEANUP_COMPLETE) {
		return FatxCompleteRequest(Irp, STATUS_FILE_CLOSED, Vol);
	}
	if (file && file->IsVolume) {
		return FatxVolumeIo(Vol, Irp, TRUE);
	}
	if (!file || (file->Attributes & FILE_ATTRIBUTE_DIRECTORY)) {
		return FatxCompleteRequest(Irp, STATUS_INVALID_DEVICE_REQUEST, Vol);
	}
	if (Length == 0) {
		Irp->IoStatus.Information = 0;
		return FatxCompleteRequest(Irp, STATUS_SUCCESS, Vol);
	}

	ULONG offset;
	if (FileOffset.QuadPart == -1) {
		offset = file->FileSize;   // append
	}
	else if (FileOffset.u.HighPart) {
		return FatxCompleteRequest(Irp, STATUS_DISK_FULL, Vol);   // 4 GiB limit
	}
	else {
		offset = FileOffset.u.LowPart;
	}
	if (offset + Length < offset) {   // overflow past 4 GiB
		return FatxCompleteRequest(Irp, STATUS_DISK_FULL, Vol);
	}

	// Bytes between the end of file and a write beyond it read back as zeros.
	ULONG written = 0;
	NTSTATUS s;
	if (offset > file->FileSize) {
		s = FatxSetFileSize(Vol, file, offset);
		if (!NT_SUCCESS(s)) {
			return FatxCompleteRequest(Irp, s, Vol);   // the write's offset is out of reach
		}
	}
	s = FatxWriteData(Vol, file, offset, Length, src, &written);
	if (!NT_SUCCESS(s) && written == 0) {
		return FatxCompleteRequest(Irp, s, Vol);
	}
	ULONG newEnd = offset + written;
	if (newEnd > file->FileSize) {
		file->FileSize = newEnd;
	}
	file->LastWriteTime = file->LastAccessTime = FatxCurrentTimestamp();
	s = FatxUpdateDirent(Vol, file);
	if (!NT_SUCCESS(s)) {
		return FatxCompleteRequest(Irp, s, Vol);
	}
	if (FileObject->Flags & FO_SYNCHRONOUS_IO) {
		FileObject->CurrentByteOffset.QuadPart = (ULONGLONG)offset + written;
	}
	Irp->IoStatus.Information = written;
	return FatxCompleteRequest(Irp, (written == 0) ? STATUS_DISK_FULL : STATUS_SUCCESS, Vol);
}

// What a file of `size` bytes occupies: whole clusters.
static ULONGLONG FatxAllocationSize(PFATX_VOLUME_EXTENSION Vol, ULONGLONG size)
{
	const ULONGLONG c = Vol->BytesPerCluster;
	return (size + c - 1) / c * c;
}

static NTSTATUS XBOXAPI FatxIrpQueryInformation(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PFATX_VOLUME_EXTENSION Vol = (PFATX_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	FatxVolumeLockShared(Vol);

	PIO_STACK_LOCATION isp = IoGetCurrentIrpStackLocation(Irp);
	PFILE_OBJECT FileObject = isp->FileObject;
	PFATX_FCB file = (PFATX_FCB)FileObject->FsContext;

	if (Vol->Flags & FATX_VOLUME_DISMOUNTED) {
		return FatxCompleteRequest(Irp, STATUS_VOLUME_DISMOUNTED, Vol);
	}
	if (FileObject->Flags & FO_CLEANUP_COMPLETE) {
		return FatxCompleteRequest(Irp, STATUS_FILE_CLOSED, Vol);
	}

	memset(Irp->UserBuffer, 0, isp->Parameters.QueryFile.Length);
	ULONG bytes = 0;
	NTSTATUS Status = STATUS_SUCCESS;
	bool isDir = file && ((file->Attributes & FILE_ATTRIBUTE_DIRECTORY) || file->IsVolume);

	switch (isp->Parameters.QueryFile.FileInformationClass) {
	case FileStandardInformation: {
		PFILE_STANDARD_INFORMATION si = (PFILE_STANDARD_INFORMATION)Irp->UserBuffer;
		si->AllocationSize.QuadPart = file ? FatxAllocationSize(Vol, file->FileSize) : 0;
		si->EndOfFile.QuadPart = file ? file->FileSize : 0;
		si->NumberOfLinks = 1;
		si->DeletePending = file ? file->DeletePending : FALSE;
		si->Directory = isDir ? TRUE : FALSE;
		bytes = sizeof(FILE_STANDARD_INFORMATION);
		break;
	}
	case FilePositionInformation:
		((PFILE_POSITION_INFORMATION)Irp->UserBuffer)->CurrentByteOffset = FileObject->CurrentByteOffset;
		bytes = sizeof(FILE_POSITION_INFORMATION);
		break;
	case FileBasicInformation: {
		PFILE_BASIC_INFORMATION bi = (PFILE_BASIC_INFORMATION)Irp->UserBuffer;
		if (file && !file->IsVolume && !file->IsRoot) {
			bi->CreationTime = FatxUnpackTimestamp(file->CreationTime);
			bi->LastAccessTime = FatxUnpackTimestamp(file->LastAccessTime);
			bi->LastWriteTime = FatxUnpackTimestamp(file->LastWriteTime);
			bi->ChangeTime = bi->LastWriteTime;
		}
		bi->FileAttributes = isDir ? FILE_ATTRIBUTE_DIRECTORY : (file && file->Attributes ? file->Attributes : FILE_ATTRIBUTE_NORMAL);
		bytes = sizeof(FILE_BASIC_INFORMATION);
		break;
	}
	case FileNetworkOpenInformation: {
		PFILE_NETWORK_OPEN_INFORMATION ni = (PFILE_NETWORK_OPEN_INFORMATION)Irp->UserBuffer;
		if (file && !file->IsVolume && !file->IsRoot) {
			ni->CreationTime = FatxUnpackTimestamp(file->CreationTime);
			ni->LastAccessTime = FatxUnpackTimestamp(file->LastAccessTime);
			ni->LastWriteTime = FatxUnpackTimestamp(file->LastWriteTime);
			ni->ChangeTime = ni->LastWriteTime;
		}
		if (isDir) {
			ni->FileAttributes = FILE_ATTRIBUTE_DIRECTORY;
		}
		else {
			ni->FileAttributes = file && file->Attributes ? file->Attributes : FILE_ATTRIBUTE_NORMAL;
			ni->AllocationSize.QuadPart = file ? FatxAllocationSize(Vol, file->FileSize) : 0;
			ni->EndOfFile.QuadPart = file ? file->FileSize : 0;
		}
		bytes = sizeof(FILE_NETWORK_OPEN_INFORMATION);
		break;
	}
	case FileAlignmentInformation:
		((PFILE_ALIGNMENT_INFORMATION)Irp->UserBuffer)->AlignmentRequirement = DeviceObject->AlignmentRequirement;
		bytes = sizeof(FILE_ALIGNMENT_INFORMATION);
		break;
	case FileInternalInformation:   // a number unique on the volume: where the directory entry is
		((PFILE_INTERNAL_INFORMATION)Irp->UserBuffer)->IndexNumber.QuadPart = file ? (LONGLONG)file->DirentOffset : 0;
		bytes = sizeof(FILE_INTERNAL_INFORMATION);
		break;
	case FileEaInformation:         // FATX has no extended attributes
		((PFILE_EA_INFORMATION)Irp->UserBuffer)->EaSize = 0;
		bytes = sizeof(FILE_EA_INFORMATION);
		break;
	default:
		Status = STATUS_INVALID_PARAMETER;
		break;
	}

	Irp->IoStatus.Information = bytes;
	return FatxCompleteRequest(Irp, Status, Vol);
}

static NTSTATUS XBOXAPI FatxIrpQueryVolumeInformation(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PFATX_VOLUME_EXTENSION Vol = (PFATX_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	FatxVolumeLockShared(Vol);

	PIO_STACK_LOCATION isp = IoGetCurrentIrpStackLocation(Irp);

	if (Vol->Flags & FATX_VOLUME_DISMOUNTED) {
		return FatxCompleteRequest(Irp, STATUS_VOLUME_DISMOUNTED, Vol);
	}

	memset(Irp->UserBuffer, 0, isp->Parameters.QueryVolume.Length);
	ULONG bytes = 0;
	NTSTATUS Status = STATUS_SUCCESS;

	switch (isp->Parameters.QueryVolume.FsInformationClass) {
	case FileFsVolumeInformation:
		((PFILE_FS_VOLUME_INFORMATION)Irp->UserBuffer)->VolumeSerialNumber = Vol->VolumeID;
		bytes = offsetof(FILE_FS_VOLUME_INFORMATION, VolumeLabel);
		break;
	case FileFsSizeInformation: {
		PFILE_FS_SIZE_INFORMATION si = (PFILE_FS_SIZE_INFORMATION)Irp->UserBuffer;
		si->TotalAllocationUnits.QuadPart = Vol->NumberOfClusters;
		si->AvailableAllocationUnits.QuadPart = Vol->NumberOfClustersAvailable;
		si->SectorsPerAllocationUnit = Vol->BytesPerCluster / Vol->SectorSize;
		si->BytesPerSector = Vol->SectorSize;
		bytes = sizeof(FILE_FS_SIZE_INFORMATION);
		break;
	}
	case FileFsFullSizeInformation: {   // GetDiskFreeSpaceEx; no quotas, so caller = actual
		PFILE_FS_FULL_SIZE_INFORMATION fi = (PFILE_FS_FULL_SIZE_INFORMATION)Irp->UserBuffer;
		fi->TotalAllocationUnits.QuadPart = Vol->NumberOfClusters;
		fi->CallerAvailableAllocationUnits.QuadPart = Vol->NumberOfClustersAvailable;
		fi->ActualAvailableAllocationUnits.QuadPart = Vol->NumberOfClustersAvailable;
		fi->SectorsPerAllocationUnit = Vol->BytesPerCluster / Vol->SectorSize;
		fi->BytesPerSector = Vol->SectorSize;
		bytes = sizeof(FILE_FS_FULL_SIZE_INFORMATION);
		break;
	}
	case FileFsDeviceInformation: {
		PFILE_FS_DEVICE_INFORMATION di = (PFILE_FS_DEVICE_INFORMATION)Irp->UserBuffer;
		di->DeviceType = Vol->TargetDeviceObject->DeviceType;
		di->Characteristics = 0;
		bytes = sizeof(FILE_FS_DEVICE_INFORMATION);
		break;
	}
	case FileFsAttributeInformation: {
		PFILE_FS_ATTRIBUTE_INFORMATION ai = (PFILE_FS_ATTRIBUTE_INFORMATION)Irp->UserBuffer;
		ai->FileSystemAttributes = 0;
		ai->MaximumComponentNameLength = FATX_MAX_NAME_LENGTH;
		ai->FileSystemNameLength = 4;
		const ULONG nameOff = offsetof(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName);
		if (isp->Parameters.QueryVolume.Length < nameOff + 4) {
			bytes = nameOff;
			Status = STATUS_BUFFER_OVERFLOW;
		}
		else {
			memcpy((PCHAR)&ai->FileSystemName, "FATX", 4);
			bytes = nameOff + 4;
		}
		break;
	}
	default:
		Status = STATUS_INVALID_PARAMETER;
		break;
	}

	Irp->IoStatus.Information = bytes;
	return FatxCompleteRequest(Irp, Status, Vol);
}

// ---- Directory enumeration -------------------------------------------------------

static CHAR FatxUpcase(CHAR c)
{
	return (c >= 'a' && c <= 'z') ? (CHAR)(c - 'a' + 'A') : c;
}

// Case-insensitive wildcard match: '*' matches any run of characters, '?' any
// one character.
static bool FatxMatchMask(const CHAR* Name, ULONG NameLength, const CHAR* Mask, ULONG MaskLength)
{
	ULONG n = 0, m = 0, starM = ~0u, starN = 0;
	while (n < NameLength) {
		if (m < MaskLength && Mask[m] == '*') {
			starM = m++;
			starN = n;
		}
		else if (m < MaskLength && (Mask[m] == '?' || FatxUpcase(Mask[m]) == FatxUpcase(Name[n]))) {
			++m;
			++n;
		}
		else if (starM != ~0u) {   // let the last '*' take one more character
			m = starM + 1;
			n = ++starN;
		}
		else {
			return false;
		}
	}
	// The end of the name: what is left of the mask must be '*'s, or a '.'
	// followed only by '*'s ("~*.*" matches a name without a dot).
	while (m < MaskLength && Mask[m] == '*') {
		++m;
	}
	if (m < MaskLength && Mask[m] == '.') {
		ULONG k = m + 1;
		while (k < MaskLength && Mask[k] == '*') {
			++k;
		}
		if (k == MaskLength) {
			m = k;
		}
	}
	return m == MaskLength;
}

// IRP_MN_QUERY_DIRECTORY: return the next entry of the directory that matches
// the handle's mask, one per request.  The mask comes with the first request on
// the handle (or a restart); without one every entry matches.  The scan
// position lives in the handle's CCB (FsContext2), so FindNextFile
// resumes where the last request stopped.
static NTSTATUS XBOXAPI FatxIrpDirectoryControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PFATX_VOLUME_EXTENSION Vol = (PFATX_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	FatxVolumeLockExclusive(Vol);   // the per-handle scan state changes

	PIO_STACK_LOCATION isp = IoGetCurrentIrpStackLocation(Irp);
	PFILE_OBJECT FileObject = isp->FileObject;
	PFATX_FCB file = (PFATX_FCB)FileObject->FsContext;
	PFATX_CCB ccb = (PFATX_CCB)FileObject->FsContext2;

	if (Vol->Flags & FATX_VOLUME_DISMOUNTED) {
		return FatxCompleteRequest(Irp, STATUS_VOLUME_DISMOUNTED, Vol);
	}
	if (FileObject->Flags & FO_CLEANUP_COMPLETE) {
		return FatxCompleteRequest(Irp, STATUS_FILE_CLOSED, Vol);
	}
	if (isp->MinorFunction != IRP_MN_QUERY_DIRECTORY) {
		return FatxCompleteRequest(Irp, STATUS_INVALID_DEVICE_REQUEST, Vol);
	}
	if (!file || file->IsVolume || !(file->Attributes & FILE_ATTRIBUTE_DIRECTORY)) {
		return FatxCompleteRequest(Irp, STATUS_INVALID_PARAMETER, Vol);
	}

	FILE_INFORMATION_CLASS InfoClass = isp->Parameters.QueryDirectory.FileInformationClass;
	ULONG fixed;
	switch (InfoClass) {
	case FileDirectoryInformation:     fixed = offsetof(FILE_DIRECTORY_INFORMATION, FileName); break;
	case FileFullDirectoryInformation: fixed = offsetof(FILE_FULL_DIR_INFORMATION, FileName); break;
	case FileBothDirectoryInformation: fixed = offsetof(FILE_BOTH_DIR_INFORMATION, FileName); break;
	case FileNamesInformation:         fixed = offsetof(FILE_NAMES_INFORMATION, FileName); break;
	default:
		return FatxCompleteRequest(Irp, STATUS_INVALID_INFO_CLASS, Vol);
	}
	ULONG Length = isp->Parameters.QueryDirectory.Length;
	if (Length < fixed) {
		return FatxCompleteRequest(Irp, STATUS_BUFFER_TOO_SMALL, Vol);
	}

	// Take the mask on the first query of this handle or on a restart with one.
	POBJECT_STRING Mask = isp->Parameters.QueryDirectory.FileName;
	BOOLEAN Restart = (isp->Flags & SL_RESTART_SCAN) != 0;
	BOOLEAN Initial = !ccb->DirMaskSet || Restart;
	if (!ccb->DirMaskSet || (Restart && Mask)) {
		if (Mask && Mask->Length) {
			if (Mask->Length > FATX_DIR_MASK_MAX) {
				return FatxCompleteRequest(Irp, STATUS_OBJECT_NAME_INVALID, Vol);
			}
			memcpy(ccb->DirMask, Mask->Buffer, Mask->Length);
			ccb->DirMaskLength = (UCHAR)Mask->Length;
			// "*.*" means every name, with or without a dot (DOS semantics).
			if (ccb->DirMaskLength == 3 && !memcmp(ccb->DirMask, "*.*", 3)) {
				ccb->DirMaskLength = 1;
			}
		}
		else {
			ccb->DirMask[0] = '*';
			ccb->DirMaskLength = 1;
		}
		ccb->DirMaskSet = TRUE;
	}
	if (Initial) {
		ccb->DirScanIndex = 0;
	}

	// Walk the chain to the cluster holding the resume index, then scan on.
	ULONG entriesPerCluster = Vol->BytesPerCluster / FATX_DIRENT_SIZE;
	ULONG index = ccb->DirScanIndex;
	ULONG cluster = file->IsRoot ? Vol->RootDirCluster : file->FirstCluster;
	for (ULONG k = index / entriesPerCluster; k && cluster && !FatxClusterIsEoc(Vol, cluster); --k) {
		NTSTATUS s = FatxNextCluster(Vol, cluster, &cluster);
		if (!NT_SUCCESS(s)) {
			return FatxCompleteRequest(Irp, s, Vol);
		}
	}

	FATX_DIRENT dirent;
	bool found = false;
	ULONG guard = 0;
	while (cluster && !FatxClusterIsEoc(Vol, cluster)) {
		ULONG i = index % entriesPerCluster;
		NTSTATUS s = FatxReadRaw(Vol->TargetDeviceObject, FatxClusterOffset(Vol, cluster) + (ULONGLONG)i * FATX_DIRENT_SIZE,
			FATX_DIRENT_SIZE, &dirent);
		if (!NT_SUCCESS(s)) {
			return FatxCompleteRequest(Irp, s, Vol);
		}
		if (dirent.NameLength == FATX_DIRENT_END1 || dirent.NameLength == FATX_DIRENT_END2) {
			break;   // end of directory
		}
		++index;
		if (dirent.NameLength != FATX_DIRENT_DELETED && dirent.NameLength <= FATX_MAX_NAME_LENGTH &&
			FatxMatchMask(dirent.Name, dirent.NameLength, ccb->DirMask, ccb->DirMaskLength)) {
			found = true;
			break;
		}
		if (index % entriesPerCluster == 0) {
			s = FatxNextCluster(Vol, cluster, &cluster);
			if (!NT_SUCCESS(s)) {
				return FatxCompleteRequest(Irp, s, Vol);
			}
			if (++guard > Vol->NumberOfClusters + 2) {
				return FatxCompleteRequest(Irp, STATUS_IO_DEVICE_ERROR, Vol);   // cycle guard
			}
		}
	}
	ccb->DirScanIndex = index;
	if (!found) {
		Irp->IoStatus.Information = 0;
		return FatxCompleteRequest(Irp, Initial ? STATUS_NO_SUCH_FILE : STATUS_NO_MORE_FILES, Vol);
	}

	// Fill the record.  The directory classes share their layout up to the
	// name; FileNamesInformation is its own.
	PUCHAR Buffer = (PUCHAR)Irp->UserBuffer;
	memset(Buffer, 0, fixed);
	ULONG nameLength = dirent.NameLength;
	ULONG fileIndex = index - 1;
	if (InfoClass == FileNamesInformation) {
		PFILE_NAMES_INFORMATION ni = (PFILE_NAMES_INFORMATION)Buffer;
		ni->FileIndex = fileIndex;
		ni->FileNameLength = nameLength;
	}
	else {
		PFILE_DIRECTORY_INFORMATION di = (PFILE_DIRECTORY_INFORMATION)Buffer;
		bool isDir = (dirent.Attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
		di->FileIndex = fileIndex;
		di->CreationTime = FatxUnpackTimestamp(dirent.CreationTime);
		di->LastAccessTime = FatxUnpackTimestamp(dirent.LastAccessTime);
		di->LastWriteTime = FatxUnpackTimestamp(dirent.LastWriteTime);
		di->ChangeTime = di->LastWriteTime;
		if (!isDir) {
			di->EndOfFile.QuadPart = dirent.FileSize;
			di->AllocationSize.QuadPart = ((ULONGLONG)dirent.FileSize + Vol->BytesPerCluster - 1) & ~(ULONGLONG)(Vol->BytesPerCluster - 1);
		}
		di->FileAttributes = dirent.Attributes ? dirent.Attributes : FILE_ATTRIBUTE_NORMAL;
		di->FileNameLength = nameLength;
	}
	ULONG copy = nameLength;
	NTSTATUS Status = STATUS_SUCCESS;
	if (fixed + copy > Length) {
		copy = Length - fixed;
		Status = STATUS_BUFFER_OVERFLOW;   // the entry is consumed; the name is cut
	}
	memcpy(Buffer + fixed, dirent.Name, copy);
	Irp->IoStatus.Information = fixed + copy;
	return FatxCompleteRequest(Irp, Status, Vol);
}

// ---- Set information ---------------------------------------------------------------

// FileRenameInformation: give the file the last component of the new name, in
// the directory the I/O manager opened as the target (TargetFileObject), or in
// its own directory when the name has no path.  An existing file of that name
// is replaced only with ReplaceIfExists, and never when it is a directory or
// open.  A rename within one directory rewrites the name in place; a move
// writes the entry into the target directory and deletes the old one.
static NTSTATUS FatxRename(PFATX_VOLUME_EXTENSION Vol, PFATX_FCB File, PFILE_RENAME_INFORMATION Info,
	PFILE_OBJECT TargetFileObject)
{
	if (File->IsRoot || File->IsVolume || !File->DirentOffset) {
		return STATUS_INVALID_PARAMETER;
	}
	if (File->DeletePending) {
		return STATUS_DELETE_PENDING;
	}

	// The new name: the last path component.
	OBJECT_STRING name = Info->FileName;
	for (USHORT i = name.Length; i > 0; --i) {
		if (name.Buffer[i - 1] == '\\') {
			name.Buffer += i;
			name.Length = (USHORT)(name.Length - i);
			name.MaximumLength = name.Length;
			break;
		}
	}
	if (name.Length == 0 || name.Length > FATX_MAX_NAME_LENGTH ||
		(name.Buffer[0] == '.' && (name.Length == 1 || (name.Length == 2 && name.Buffer[1] == '.')))) {
		return STATUS_OBJECT_NAME_INVALID;
	}

	ULONG targetDir = File->ParentCluster;
	if (TargetFileObject) {
		PFATX_FCB dir = (PFATX_FCB)TargetFileObject->FsContext;
		if (!dir || !(dir->Attributes & FILE_ATTRIBUTE_DIRECTORY)) {
			return STATUS_INVALID_PARAMETER;
		}
		targetDir = dir->IsRoot ? Vol->RootDirCluster : dir->FirstCluster;
	}
	if ((File->Attributes & FILE_ATTRIBUTE_DIRECTORY) && targetDir == File->FirstCluster) {
		return STATUS_INVALID_PARAMETER;   // a directory into itself
	}

	// An entry of that name already there?
	FATX_DIRENT existing;
	ULONGLONG existingOffset;
	NTSTATUS s = FatxLookupInDirectory(Vol, targetDir, &name, &existing, &existingOffset);
	if (NT_SUCCESS(s) && existingOffset != File->DirentOffset) {
		if (!Info->ReplaceIfExists) {
			return STATUS_OBJECT_NAME_COLLISION;
		}
		if ((existing.Attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY)) ||
			FatxFindFcb(Vol, existingOffset)) {
			return STATUS_ACCESS_DENIED;
		}
		UCHAR deleted = FATX_DIRENT_DELETED;
		s = FatxWriteRaw(Vol->TargetDeviceObject, existingOffset, 1, &deleted);
		if (!NT_SUCCESS(s)) return s;
		s = FatxFreeChain(Vol, existing.FirstCluster);
		if (!NT_SUCCESS(s)) return s;
	}
	else if (!NT_SUCCESS(s) && s != STATUS_OBJECT_NAME_NOT_FOUND) {
		return s;
	}

	FATX_DIRENT dirent;
	s = FatxReadRaw(Vol->TargetDeviceObject, File->DirentOffset, FATX_DIRENT_SIZE, &dirent);
	if (!NT_SUCCESS(s)) return s;
	dirent.NameLength = (UCHAR)name.Length;
	memset(dirent.Name, 0xFF, sizeof(dirent.Name));
	memcpy(dirent.Name, name.Buffer, name.Length);

	if (targetDir == File->ParentCluster) {
		return FatxWriteRaw(Vol->TargetDeviceObject, File->DirentOffset, FATX_DIRENT_SIZE, &dirent);
	}

	// Move: a new entry in the target directory, then the old one goes.
	ULONGLONG newOffset;
	s = FatxCreateDirent(Vol, targetDir, &name, dirent.Attributes, &newOffset);
	if (!NT_SUCCESS(s)) return s;
	s = FatxWriteRaw(Vol->TargetDeviceObject, newOffset, FATX_DIRENT_SIZE, &dirent);
	if (!NT_SUCCESS(s)) return s;
	UCHAR deleted = FATX_DIRENT_DELETED;
	s = FatxWriteRaw(Vol->TargetDeviceObject, File->DirentOffset, 1, &deleted);
	if (!NT_SUCCESS(s)) return s;
	File->DirentOffset = newOffset;
	File->ParentCluster = targetDir;
	return STATUS_SUCCESS;
}

// IRP_MJ_SET_INFORMATION: times and attributes, end of file and allocation
// (truncate or extend), the file position, delete, rename.
static NTSTATUS XBOXAPI FatxIrpSetInformation(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PFATX_VOLUME_EXTENSION Vol = (PFATX_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	FatxVolumeLockExclusive(Vol);

	PIO_STACK_LOCATION isp = IoGetCurrentIrpStackLocation(Irp);
	PFILE_OBJECT FileObject = isp->FileObject;
	PFATX_FCB file = (PFATX_FCB)FileObject->FsContext;
	PVOID Buffer = Irp->UserBuffer;

	if (Vol->Flags & FATX_VOLUME_DISMOUNTED) {
		return FatxCompleteRequest(Irp, STATUS_VOLUME_DISMOUNTED, Vol);
	}
	if (FileObject->Flags & FO_CLEANUP_COMPLETE) {
		return FatxCompleteRequest(Irp, STATUS_FILE_CLOSED, Vol);
	}
	if (!file || file->IsVolume) {
		return FatxCompleteRequest(Irp, STATUS_INVALID_PARAMETER, Vol);
	}
	bool isDir = (file->Attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;

	NTSTATUS Status = STATUS_SUCCESS;
	switch (isp->Parameters.SetFile.FileInformationClass) {
	case FileBasicInformation: {
		// Zero (or -1) leaves a time or the attributes as they are.
		PFILE_BASIC_INFORMATION bi = (PFILE_BASIC_INFORMATION)Buffer;
		if (file->IsRoot) {
			break;   // the root has no directory entry to keep them in
		}
		LARGE_INTEGER* times[3] = { &bi->CreationTime, &bi->LastAccessTime, &bi->LastWriteTime };
		ULONG* fields[3] = { &file->CreationTime, &file->LastAccessTime, &file->LastWriteTime };
		for (int i = 0; i < 3; ++i) {
			if (times[i]->QuadPart != 0 && times[i]->QuadPart != -1) {
				ULONG ts;
				if (!FatxPackTimestamp(times[i], &ts)) {
					Status = STATUS_INVALID_PARAMETER;   // outside FATX's 2000-2127
					break;
				}
				*fields[i] = ts;
			}
		}
		if (!NT_SUCCESS(Status)) {
			break;
		}
		if (bi->FileAttributes) {
			UCHAR attr = (UCHAR)(bi->FileAttributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_HIDDEN |
				FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_ARCHIVE));
			file->Attributes = (UCHAR)((file->Attributes & FILE_ATTRIBUTE_DIRECTORY) | attr);
			Status = FatxWriteAttributes(Vol, file);
		}
		if (NT_SUCCESS(Status)) {
			Status = FatxUpdateDirent(Vol, file);
		}
		break;
	}
	case FileEndOfFileInformation:
		if (isDir) {
			Status = STATUS_INVALID_PARAMETER;
			break;
		}
		Status = FatxSetFileSize(Vol, file, ((PFILE_END_OF_FILE_INFORMATION)Buffer)->EndOfFile.QuadPart);
		break;
	case FileAllocationInformation: {
		// Clusters are allocated as data is written, so only a shrink acts.
		LONGLONG size = ((PFILE_ALLOCATION_INFORMATION)Buffer)->AllocationSize.QuadPart;
		if (isDir) {
			Status = STATUS_INVALID_PARAMETER;
		}
		else if (size >= 0 && (ULONGLONG)size < file->FileSize) {
			Status = FatxSetFileSize(Vol, file, (ULONGLONG)size);
		}
		break;
	}
	case FilePositionInformation: {
		// Synchronous handles are served by NtSetInformationFile; others land here.
		LARGE_INTEGER pos = ((PFILE_POSITION_INFORMATION)Buffer)->CurrentByteOffset;
		if (pos.QuadPart < 0) {
			Status = STATUS_INVALID_PARAMETER;
		}
		else {
			FileObject->CurrentByteOffset = pos;
		}
		break;
	}
	case FileDispositionInformation:
		// The delete happens when the last handle is closed; until then the file
		// cannot be opened again, and FALSE takes the request back.
		if (((PFILE_DISPOSITION_INFORMATION)Buffer)->DeleteFile) {
			Status = FatxCanDelete(Vol, file);
			if (NT_SUCCESS(Status)) {
				file->DeletePending = TRUE;
			}
		}
		else {
			file->DeletePending = FALSE;
		}
		break;
	case FileRenameInformation:
		Status = FatxRename(Vol, file, (PFILE_RENAME_INFORMATION)Buffer, isp->Parameters.SetFile.FileObject);
		break;
	default:
		Status = STATUS_INVALID_PARAMETER;
		break;
	}

	Irp->IoStatus.Information = 0;
	return FatxCompleteRequest(Irp, Status, Vol);
}

static NTSTATUS XBOXAPI FatxIrpCleanup(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PFATX_VOLUME_EXTENSION Vol = (PFATX_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	FatxVolumeLockExclusive(Vol);

	PIO_STACK_LOCATION isp = IoGetCurrentIrpStackLocation(Irp);
	PFILE_OBJECT FileObject = isp->FileObject;
	PFATX_FCB file = (PFATX_FCB)FileObject->FsContext;
	PFATX_CCB ccb = (PFATX_CCB)FileObject->FsContext2;
	if (file && !(FileObject->Flags & FO_CLEANUP_COMPLETE)) {
		IoRemoveShareAccess(FileObject, &file->ShareAccess);
		if (ccb->DeleteOnClose && NT_SUCCESS(FatxCanDelete(Vol, file))) {
			file->DeletePending = TRUE;
		}
		// The last handle of a file marked for deletion deletes it.
		if (--file->CleanupCount == 0 && file->DeletePending && file->DirentOffset) {
			FatxDeleteFile(Vol, file);
		}
	}
	FileObject->Flags |= FO_CLEANUP_COMPLETE;
	// The FAT changes the handle made (allocation, truncation, deletion).
	return FatxCompleteRequest(Irp, FatxFlushFat(Vol), Vol);
}

static NTSTATUS XBOXAPI FatxIrpClose(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PFATX_VOLUME_EXTENSION Vol = (PFATX_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	FatxVolumeLockExclusive(Vol);

	PIO_STACK_LOCATION isp = IoGetCurrentIrpStackLocation(Irp);
	PFILE_OBJECT FileObject = isp->FileObject;
	PFATX_FCB file = (PFATX_FCB)FileObject->FsContext;
	if (file) {
		if (--file->ReferenceCount == 0) {
			FatxUnlinkFcb(Vol, file);
			ExFreePool(file);
		}
		ExFreePool(FileObject->FsContext2);
		FileObject->FsContext = nullptr;
		FileObject->FsContext2 = nullptr;
		InterlockedDecrement(&Vol->OpenFileCount);
	}

	FatxVolumeUnlock(Vol);
	Irp->IoStatus.Status = STATUS_SUCCESS;
	IofCompleteRequest(Irp, IO_NO_INCREMENT);
	return STATUS_SUCCESS;
}

// IRP_MJ_FLUSH_BUFFERS (NtFlushBuffersFile): file data has gone to the
// disk before its write completed (no data cache yet); what is left is the
// dirty FAT sectors, then the drive's write cache.
static NTSTATUS XBOXAPI FatxIrpFlushBuffers(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PFATX_VOLUME_EXTENSION Vol = (PFATX_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	FatxVolumeLockShared(Vol);
	NTSTATUS Status = FatxFlushFat(Vol);
	NTSTATUS Drive = HddFlush();
	return FatxCompleteRequest(Irp, NT_SUCCESS(Status) ? Drive : Status, Vol);
}

// Disk IOCTLs on a volume handle (XAPI asks the utility partition's
// geometry before formatting it) are the partition device's: pass the
// request down (it completes synchronously), then release our lock.
static NTSTATUS XBOXAPI FatxIrpDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PFATX_VOLUME_EXTENSION Vol = (PFATX_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	FatxVolumeLockShared(Vol);
	IoCopyCurrentIrpStackLocationToNext(Irp);
	NTSTATUS Status = IofCallDriver(Vol->TargetDeviceObject, Irp);
	FatxVolumeUnlock(Vol);
	return Status;
}

// FSCTL_DISMOUNT_VOLUME (XAPI, after it formats a partition through the
// volume handle): the volume refuses further requests and leaves the
// partition, so the next open mounts what is on the disk now.  The device
// goes away with its last file.
static NTSTATUS XBOXAPI FatxIrpFileSystemControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PFATX_VOLUME_EXTENSION Vol = (PFATX_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	FatxVolumeLockExclusive(Vol);
	PIO_STACK_LOCATION isp = IoGetCurrentIrpStackLocation(Irp);
	if (isp->Parameters.FileSystemControl.FsControlCode != FSCTL_DISMOUNT_VOLUME) {
		return FatxCompleteRequest(Irp, STATUS_INVALID_DEVICE_REQUEST, Vol);
	}
	if (Vol->Flags & FATX_VOLUME_DISMOUNTED) {
		return FatxCompleteRequest(Irp, STATUS_VOLUME_DISMOUNTED, Vol);
	}
	FatxMarkDismounted(DeviceObject, Vol);
	NTSTATUS Status = FatxCompleteRequest(Irp, STATUS_SUCCESS, Vol);
	IoDeleteDevice(DeviceObject);
	return Status;
}

// The volume lock is held.
static VOID FatxMarkDismounted(PDEVICE_OBJECT DeviceObject, PFATX_VOLUME_EXTENSION Vol)
{
	FatxFlushFat(Vol);
	FatxForgetVolume(Vol);
	Vol->Flags |= FATX_VOLUME_DISMOUNTED;
	KIRQL OldIrql = KeRaiseIrqlToDpcLevel();
	if (Vol->TargetDeviceObject->MountedOrSelfDevice == DeviceObject) {
		Vol->TargetDeviceObject->MountedOrSelfDevice = nullptr;
	}
	KfLowerIrql(OldIrql);
}

// IoDismountVolume: as FSCTL_DISMOUNT_VOLUME, without a request (the dirty
// FAT sectors are written back as it is marked dismounted).
static NTSTATUS XBOXAPI FatxDriverDismountVolume(PDEVICE_OBJECT DeviceObject)
{
	PFATX_VOLUME_EXTENSION Vol = (PFATX_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	FatxVolumeLockExclusive(Vol);
	if (Vol->Flags & FATX_VOLUME_DISMOUNTED) {
		FatxVolumeUnlock(Vol);
		return STATUS_VOLUME_DISMOUNTED;
	}
	FatxMarkDismounted(DeviceObject, Vol);
	FatxVolumeUnlock(Vol);
	IoDeleteDevice(DeviceObject);
	return STATUS_SUCCESS;
}

// Reads and writes on a volume handle reach the partition's sectors.
static NTSTATUS FatxVolumeIo(PFATX_VOLUME_EXTENSION Vol, PIRP Irp, BOOLEAN Write)
{
	PIO_STACK_LOCATION isp = IoGetCurrentIrpStackLocation(Irp);
	PFILE_OBJECT FileObject = isp->FileObject;
	ULONG Length = Write ? isp->Parameters.Write.Length : isp->Parameters.Read.Length;
	LARGE_INTEGER FileOffset = Write ? isp->Parameters.Write.ByteOffset : isp->Parameters.Read.ByteOffset;
	if (FileOffset.QuadPart < 0 || ((FileOffset.u.LowPart | Length) & (Vol->SectorSize - 1))) {
		return FatxCompleteRequest(Irp, STATUS_INVALID_PARAMETER, Vol);
	}
	ULONGLONG Offset = (ULONGLONG)FileOffset.QuadPart;
	if (Offset >= Vol->PartitionLength || Length > Vol->PartitionLength - Offset) {
		return FatxCompleteRequest(Irp, Write ? STATUS_DISK_FULL : STATUS_END_OF_FILE, Vol);
	}
	// The sectors as the FAT cache has them: dirty FAT sectors first; a
	// write (exclusive lock) may replace FAT sectors, so the cache is
	// emptied for it.
	NTSTATUS Status = FatxFlushFat(Vol);
	if (NT_SUCCESS(Status) && Write) {
		KIRQL old = KfRaiseIrql(DISPATCH_LEVEL);
		memset(Vol->FatCacheSector, 0, sizeof(Vol->FatCacheSector));
		KfLowerIrql(old);
	}
	if (NT_SUCCESS(Status) && Length) {
		Status = Write ? HddWritePartition(Vol->TargetDeviceObject, Offset, Length, Irp->UserBuffer)
		               : HddReadPartition(Vol->TargetDeviceObject, Offset, Length, Irp->UserBuffer);
	}
	if (NT_SUCCESS(Status) && (FileObject->Flags & FO_SYNCHRONOUS_IO)) {
		FileObject->CurrentByteOffset.QuadPart = Offset + Length;
	}
	Irp->IoStatus.Information = NT_SUCCESS(Status) ? Length : 0;
	return FatxCompleteRequest(Irp, Status, Vol);
}
