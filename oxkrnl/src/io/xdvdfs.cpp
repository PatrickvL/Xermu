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

// Ported from nboxkrnl src/io/cdrom/xdvdfs.cpp @ 9c81dbfa358db6872d26652d9c6dc5988de87f58; see oxkrnl/NOTICE.
// Adapted: nboxkrnl hands opens and reads to its host, which parses the disc.
// Kept from it: the driver object, the volume lock, the volume-file and
// read-only checks of IRP_MJ_CREATE, the read checks, the authentication
// pass-through answer as a fallback, and the query-information classes.
// Written here (oxkrnl): mounting from the volume descriptor, the directory
// tree lookup and the reads over the CD-ROM driver's sectors (cdrom.cpp),
// directory enumeration, query volume information, passing the other
// device controls down to the CD-ROM device, and the media change: when the
// drive's media generation (atapi.cpp) moves on, the volume dismounts, so its
// handles fail and the next open mounts the disc in the drive.

#include "atapi.hpp"
#include "cdrom.hpp"
#include "xdvdfs.hpp"
#include <string.h>


#define XDVDFS_VOLUME_FILE_ID     0xFFFFFFFF
#define XDVDFS_DIRENT_PADDING     0xFFFF

static NTSTATUS XBOXAPI XdvdfsIrpCreate(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI XdvdfsIrpClose(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI XdvdfsIrpRead(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI XdvdfsIrpDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI XdvdfsIrpQueryInformation(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI XdvdfsIrpQueryVolumeInformation(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI XdvdfsIrpDirectoryControl(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI XdvdfsIrpCleanup(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static VOID XBOXAPI XdvdfsDriverDeleteDevice(PDEVICE_OBJECT DeviceObject);
static NTSTATUS XBOXAPI XdvdfsDriverDismountVolume(PDEVICE_OBJECT DeviceObject);

static DRIVER_OBJECT XdvdfsDriverObject = {
	nullptr,                               // DriverStartIo
	XdvdfsDriverDeleteDevice,              // DriverDeleteDevice
	XdvdfsDriverDismountVolume,            // DriverDismountVolume
	{
		XdvdfsIrpCreate,                // IRP_MJ_CREATE
		XdvdfsIrpClose,                 // IRP_MJ_CLOSE
		XdvdfsIrpRead,                  // IRP_MJ_READ
		IoInvalidDeviceRequest,         // IRP_MJ_WRITE
		XdvdfsIrpQueryInformation,      // IRP_MJ_QUERY_INFORMATION
		IoInvalidDeviceRequest,         // IRP_MJ_SET_INFORMATION (read-only media)
		IoInvalidDeviceRequest,         // IRP_MJ_FLUSH_BUFFERS
		XdvdfsIrpQueryVolumeInformation,// IRP_MJ_QUERY_VOLUME_INFORMATION
		XdvdfsIrpDirectoryControl,      // IRP_MJ_DIRECTORY_CONTROL
		IoInvalidDeviceRequest,         // IRP_MJ_FILE_SYSTEM_CONTROL
		XdvdfsIrpDeviceControl,         // IRP_MJ_DEVICE_CONTROL
		IoInvalidDeviceRequest,         // IRP_MJ_INTERNAL_DEVICE_CONTROL
		IoInvalidDeviceRequest,         // IRP_MJ_SHUTDOWN
		XdvdfsIrpCleanup,               // IRP_MJ_CLEANUP
	}
};

// ---- Locking and completion -------------------------------------------------------
// Every request takes the volume lock exclusively: the directory walks share
// the volume's one-sector cache.

static VOID XdvdfsVolumeLockExclusive(PXISO_VOLUME_EXTENSION VolumeExtension)
{
	KeEnterCriticalRegion();
	ExAcquireReadWriteLockExclusive(&VolumeExtension->VolumeMutex);
}

static VOID XdvdfsVolumeUnlock(PXISO_VOLUME_EXTENSION VolumeExtension)
{
	ExReleaseReadWriteLock(&VolumeExtension->VolumeMutex);
	KeLeaveCriticalRegion();
}

static NTSTATUS XdvdfsCompleteRequest(PIRP Irp, NTSTATUS Status, PXISO_VOLUME_EXTENSION VolumeExtension)
{
	XdvdfsVolumeUnlock(VolumeExtension);
	Irp->IoStatus.Status = Status;
	IofCompleteRequest(Irp, IO_NO_INCREMENT);
	return Status;
}

// ---- Media changes -------------------------------------------------------------------

// The volume refuses further requests and leaves the drive, so the next open
// mounts what is in it now.  The lock is held.  `Delete`: also drop the
// device's creation reference (from a request, whose file keeps the device
// alive until it closes); the device goes away with its last file.
static VOID XdvdfsMarkDismounted(PXISO_VOLUME_EXTENSION Vol, BOOLEAN Delete)
{
	Vol->Dismounted = TRUE;
	Vol->CachedSector = ~0u;
	KIRQL OldIrql = KeRaiseIrqlToDpcLevel();
	if (Vol->TargetDeviceObject->MountedOrSelfDevice == Vol->VolumeDeviceObject) {
		Vol->TargetDeviceObject->MountedOrSelfDevice = nullptr;
	}
	KfLowerIrql(OldIrql);
	if (Delete) {
		IoDeleteDevice(Vol->VolumeDeviceObject);
	}
}

// TRUE when the volume is no longer the disc in the drive (dismounted, or the
// media generation moved on, which dismounts it now).  The lock is held.
static BOOLEAN XdvdfsMediaGone(PXISO_VOLUME_EXTENSION Vol)
{
	if (Vol->Dismounted) {
		return TRUE;
	}
	if (AtapiMediaGeneration() == Vol->MediaGeneration) {
		return FALSE;
	}
	xk_printf("[xdvdfs] the disc changed: volume dismounted\n");
	XdvdfsMarkDismounted(Vol, TRUE);
	return TRUE;
}

static NTSTATUS XBOXAPI XdvdfsDriverDismountVolume(PDEVICE_OBJECT DeviceObject)
{
	PXISO_VOLUME_EXTENSION Vol = (PXISO_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	XdvdfsVolumeLockExclusive(Vol);
	if (Vol->Dismounted) {
		XdvdfsVolumeUnlock(Vol);
		return STATUS_VOLUME_DISMOUNTED;
	}
	XdvdfsMarkDismounted(Vol, FALSE);
	XdvdfsVolumeUnlock(Vol);
	IoDeleteDevice(DeviceObject);
	return STATUS_SUCCESS;
}

// The last reference is gone.
static VOID XBOXAPI XdvdfsDriverDeleteDevice(PDEVICE_OBJECT DeviceObject)
{
	PXISO_VOLUME_EXTENSION Vol = (PXISO_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	if (Vol->SectorCache) {
		ExFreePool(Vol->SectorCache);
		Vol->SectorCache = nullptr;
	}
	ObfDereferenceObject(DeviceObject);
}

// ---- On-disc access -----------------------------------------------------------------

// One sector through the volume's cache.
static NTSTATUS XdvdfsReadCachedSector(PXISO_VOLUME_EXTENSION Vol, ULONG Sector, PUCHAR *Data)
{
	if (Vol->CachedSector != Sector) {
		Vol->CachedSector = ~0u;
		NTSTATUS Status = CdromReadSectors(Sector, 1, Vol->SectorCache);
		if (XdvdfsMediaGone(Vol)) {
			return STATUS_VOLUME_DISMOUNTED;   // read from another disc, or none
		}
		if (!NT_SUCCESS(Status)) {
			return Status;
		}
		Vol->CachedSector = Sector;
	}
	*Data = Vol->SectorCache;
	return STATUS_SUCCESS;
}

// [ByteOffset, ByteOffset + Length) of the disc into Buffer: whole sectors
// straight into the buffer, the partial head and tail through the cache.
static NTSTATUS XdvdfsReadBytes(PXISO_VOLUME_EXTENSION Vol, ULONGLONG ByteOffset, ULONG Length, PUCHAR Buffer)
{
	while (Length) {
		ULONG Sector = (ULONG)(ByteOffset >> 11);
		ULONG Within = (ULONG)ByteOffset & (CDROM_SECTOR_SIZE - 1);
		if ((Within == 0) && (Length >= CDROM_SECTOR_SIZE)) {
			ULONG Count = Length >> 11;
			NTSTATUS Status = CdromReadSectors(Sector, Count, Buffer);
			if (XdvdfsMediaGone(Vol)) {
				return STATUS_VOLUME_DISMOUNTED;
			}
			if (!NT_SUCCESS(Status)) {
				return Status;
			}
			ULONG n = Count << 11;
			Buffer += n;
			ByteOffset += n;
			Length -= n;
		}
		else {
			PUCHAR Data;
			NTSTATUS Status = XdvdfsReadCachedSector(Vol, Sector, &Data);
			if (!NT_SUCCESS(Status)) {
				return Status;
			}
			ULONG n = CDROM_SECTOR_SIZE - Within;
			if (n > Length) {
				n = Length;
			}
			memcpy(Buffer, Data + Within, n);
			Buffer += n;
			ByteOffset += n;
			Length -= n;
		}
	}
	return STATUS_SUCCESS;
}

// A directory entry as found on the disc.
struct XDVDFS_DIRENT {
	USHORT LeftOffset;    // in 4-byte units from the start of the directory, 0 = none
	USHORT RightOffset;
	ULONG FirstSector;
	ULONG FileSize;
	UCHAR Attributes;
	UCHAR NameLength;
	ULONG FileId;         // disc byte offset of the entry >> 2
	CHAR Name[XDVDFS_MAX_NAME_LENGTH];
};

// The entry at byte `Offset` of the directory at (DirSector, DirSize).
// STATUS_NO_MORE_FILES if the bytes there are sector padding.
static NTSTATUS XdvdfsReadDirent(PXISO_VOLUME_EXTENSION Vol, ULONG DirSector, ULONG DirSize, ULONG Offset, XDVDFS_DIRENT *Dirent)
{
	ULONG Within = Offset & (CDROM_SECTOR_SIZE - 1);
	if ((Offset >= DirSize) || (Within + XDVDFS_DIRENT_FIXED_SIZE > CDROM_SECTOR_SIZE)) {
		return STATUS_DISK_CORRUPT_ERROR;
	}
	PUCHAR Data;
	NTSTATUS Status = XdvdfsReadCachedSector(Vol, DirSector + (Offset >> 11), &Data);
	if (!NT_SUCCESS(Status)) {
		return Status;
	}
	PUCHAR p = Data + Within;
	memcpy(&Dirent->LeftOffset, p + 0, 2);
	memcpy(&Dirent->RightOffset, p + 2, 2);
	if ((Dirent->LeftOffset == XDVDFS_DIRENT_PADDING) && (Dirent->RightOffset == XDVDFS_DIRENT_PADDING)) {
		return STATUS_NO_MORE_FILES;
	}
	memcpy(&Dirent->FirstSector, p + 4, 4);
	memcpy(&Dirent->FileSize, p + 8, 4);
	Dirent->Attributes = p[12];
	Dirent->NameLength = p[13];
	if ((Dirent->NameLength == 0) || (Within + XDVDFS_DIRENT_FIXED_SIZE + Dirent->NameLength > CDROM_SECTOR_SIZE)) {
		return STATUS_DISK_CORRUPT_ERROR;
	}
	memcpy(Dirent->Name, p + XDVDFS_DIRENT_FIXED_SIZE, Dirent->NameLength);
	Dirent->FileId = (ULONG)((((ULONGLONG)DirSector << 11) + Offset) >> 2);
	return STATUS_SUCCESS;
}

static CHAR XdvdfsUpcase(CHAR c)
{
	return (c >= 'a' && c <= 'z') ? (CHAR)(c - 'a' + 'A') : c;
}

// The order of the directory tree: names compare upper-cased, byte by byte,
// a name before every longer name it begins.
static LONG XdvdfsCompareNames(const CHAR *a, ULONG aLength, const CHAR *b, ULONG bLength)
{
	ULONG n = aLength < bLength ? aLength : bLength;
	for (ULONG i = 0; i < n; ++i) {
		UCHAR ca = (UCHAR)XdvdfsUpcase(a[i]), cb = (UCHAR)XdvdfsUpcase(b[i]);
		if (ca != cb) {
			return (LONG)ca - (LONG)cb;
		}
	}
	return (LONG)aLength - (LONG)bLength;
}

// Find `Name` in the directory at (DirSector, DirSize) by walking its tree.
static NTSTATUS XdvdfsLookup(PXISO_VOLUME_EXTENSION Vol, ULONG DirSector, ULONG DirSize, POBJECT_STRING Name, XDVDFS_DIRENT *Dirent)
{
	if (Name->Length > XDVDFS_MAX_NAME_LENGTH) {
		return STATUS_OBJECT_NAME_INVALID;
	}
	ULONG Offset = 0;
	for (ULONG Steps = 0; DirSize && (Steps <= DirSize / 4); ++Steps) {
		NTSTATUS Status = XdvdfsReadDirent(Vol, DirSector, DirSize, Offset, Dirent);
		if (Status == STATUS_NO_MORE_FILES) {
			return STATUS_OBJECT_NAME_NOT_FOUND;   // an empty directory
		}
		if (!NT_SUCCESS(Status)) {
			return Status;
		}
		LONG Order = XdvdfsCompareNames(Name->Buffer, Name->Length, Dirent->Name, Dirent->NameLength);
		if (Order == 0) {
			return STATUS_SUCCESS;
		}
		USHORT Next = Order < 0 ? Dirent->LeftOffset : Dirent->RightOffset;
		if (Next == 0) {
			return STATUS_OBJECT_NAME_NOT_FOUND;
		}
		Offset = (ULONG)Next * 4;
	}
	return (DirSize == 0) ? STATUS_OBJECT_NAME_NOT_FOUND : STATUS_DISK_CORRUPT_ERROR;
}

// ---- Mount ---------------------------------------------------------------------------

NTSTATUS XdvdfsCreateVolume(PDEVICE_OBJECT DeviceObject)
{
	// Called while holding DeviceObject->DeviceLock.
	if (DeviceObject->DeviceType != FILE_DEVICE_CD_ROM) {
		return STATUS_UNRECOGNIZED_VOLUME;
	}

	// Is there a disc, and how big is it?
	ULONG SectorCount;
	NTSTATUS Status = CdromGetSectorCount(&SectorCount);
	if (!NT_SUCCESS(Status)) {
		return Status;
	}

	PUCHAR Cache = (PUCHAR)ExAllocatePoolWithTag(CDROM_SECTOR_SIZE, 'cfdX');
	if (Cache == nullptr) {
		return STATUS_INSUFFICIENT_RESOURCES;
	}
	Status = CdromReadSectors(XDVDFS_VOLUME_DESCRIPTOR_SECTOR, 1, Cache);
	if (!NT_SUCCESS(Status) ||
		memcmp(Cache, XDVDFS_SIGNATURE, XDVDFS_SIGNATURE_LENGTH) ||
		memcmp(Cache + XDVDFS_TAIL_SIGNATURE_OFFSET, XDVDFS_SIGNATURE, XDVDFS_SIGNATURE_LENGTH)) {
		// FIXME: this could also be a regular CD/DVD with UDF or ISO 9660 instead of XDVDFS
		ExFreePool(Cache);
		return NT_SUCCESS(Status) ? STATUS_UNRECOGNIZED_VOLUME : Status;
	}

	PDEVICE_OBJECT XdvdfsDeviceObject;
	Status = IoCreateDevice(&XdvdfsDriverObject, sizeof(XISO_VOLUME_EXTENSION), nullptr, FILE_DEVICE_CD_ROM_FILE_SYSTEM, FALSE, &XdvdfsDeviceObject);
	if (!NT_SUCCESS(Status)) {
		ExFreePool(Cache);
		return Status;
	}

	XdvdfsDeviceObject->StackSize = XdvdfsDeviceObject->StackSize + DeviceObject->StackSize;
	XdvdfsDeviceObject->SectorSize = CDROM_SECTOR_SIZE;

	if (XdvdfsDeviceObject->AlignmentRequirement < DeviceObject->AlignmentRequirement) {
		XdvdfsDeviceObject->AlignmentRequirement = DeviceObject->AlignmentRequirement;
	}

	if (DeviceObject->Flags & DO_SCATTER_GATHER_IO) {
		XdvdfsDeviceObject->Flags |= DO_SCATTER_GATHER_IO;
	}

	PXISO_VOLUME_EXTENSION VolumeExtension = (PXISO_VOLUME_EXTENSION)XdvdfsDeviceObject->DeviceExtension;
	memset(VolumeExtension, 0, sizeof(XISO_VOLUME_EXTENSION));

	VolumeExtension->TargetDeviceObject = DeviceObject;
	VolumeExtension->SectorSize = CDROM_SECTOR_SIZE;
	VolumeExtension->PartitionSectorCount = SectorCount;
	VolumeExtension->PartitionLength.QuadPart = (ULONGLONG)SectorCount << 11;
	memcpy(&VolumeExtension->RootDirectorySector, Cache + 20, 4);
	memcpy(&VolumeExtension->RootDirectorySize, Cache + 24, 4);
	memcpy(&VolumeExtension->Timestamp, Cache + 28, 8);
	VolumeExtension->CachedSector = XDVDFS_VOLUME_DESCRIPTOR_SECTOR;
	VolumeExtension->SectorCache = Cache;
	VolumeExtension->VolumeDeviceObject = XdvdfsDeviceObject;
	// The generation of the disc just read: READ CAPACITY took any pending
	// UNIT ATTENTION, so what was read is the disc in the drive now.
	VolumeExtension->MediaGeneration = AtapiMediaGeneration();
	ExInitializeReadWriteLock(&VolumeExtension->VolumeMutex);

	XdvdfsDeviceObject->Flags &= ~DO_DEVICE_INITIALIZING;

	DeviceObject->MountedOrSelfDevice = XdvdfsDeviceObject;

	xk_printf("[xdvdfs] mounted: %u sectors, root directory at sector %u (%u bytes)\n", SectorCount,
		VolumeExtension->RootDirectorySector, VolumeExtension->RootDirectorySize);

	return STATUS_SUCCESS;
}

// ---- Create / close ------------------------------------------------------------------

static NTSTATUS XBOXAPI XdvdfsIrpCreate(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PXISO_VOLUME_EXTENSION VolumeExtension = (PXISO_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	XdvdfsVolumeLockExclusive(VolumeExtension);

	PIO_STACK_LOCATION IrpStackPointer = IoGetCurrentIrpStackLocation(Irp);
	POBJECT_STRING RemainingName = IrpStackPointer->Parameters.Create.RemainingName;
	PFILE_OBJECT FileObject = IrpStackPointer->FileObject;
	PFILE_OBJECT RelatedFileObject = FileObject->RelatedFileObject;
	ACCESS_MASK DesiredAccess = IrpStackPointer->Parameters.Create.DesiredAccess;
	ULONG Disposition = (IrpStackPointer->Parameters.Create.Options >> 24) & 0xFF;
	ULONG CreateOptions = IrpStackPointer->Parameters.Create.Options & 0xFFFFFF;

	if (XdvdfsMediaGone(VolumeExtension)) {
		return XdvdfsCompleteRequest(Irp, STATUS_VOLUME_DISMOUNTED, VolumeExtension);
	}

	if (IrpStackPointer->Flags & SL_OPEN_TARGET_DIRECTORY) { // cannot rename directories (xiso is read-only media)
		return XdvdfsCompleteRequest(Irp, STATUS_ACCESS_DENIED, VolumeExtension);
	}

	if (DesiredAccess & (FILE_WRITE_ATTRIBUTES | FILE_WRITE_DATA | // don't allow any write access (xiso is read-only media)
		FILE_WRITE_EA | FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY |
		FILE_APPEND_DATA | FILE_DELETE_CHILD | DELETE | WRITE_DAC)) {
		return XdvdfsCompleteRequest(Irp, STATUS_ACCESS_DENIED, VolumeExtension);
	}

	if (CreateOptions & FILE_OPEN_BY_FILE_ID) { // not supported on xiso
		return XdvdfsCompleteRequest(Irp, STATUS_NOT_IMPLEMENTED, VolumeExtension);
	}

	if ((Disposition != FILE_OPEN) && (Disposition != FILE_OPEN_IF)) { // only allow open operations (xiso is read-only media)
		return XdvdfsCompleteRequest(Irp, STATUS_ACCESS_DENIED, VolumeExtension);
	}

	XISO_FILE_INFO Target = {};
	if (RelatedFileObject) {
		PXISO_FILE_INFO Related = (PXISO_FILE_INFO)RelatedFileObject->FsContext2;
		if (!Related || !Related->IsDirectory) {
			return XdvdfsCompleteRequest(Irp, STATUS_INVALID_PARAMETER, VolumeExtension);
		}
		Target.FirstSector = Related->FirstSector;
		Target.FileSize = Related->FileSize;
		Target.FileId = Related->FileId;
	}
	else if (RemainingName->Length == 0) {
		// Special case: open the volume itself
		if (CreateOptions & FILE_DIRECTORY_FILE) { // volume is not a directory
			return XdvdfsCompleteRequest(Irp, STATUS_NOT_A_DIRECTORY, VolumeExtension);
		}
		Target.IsVolume = TRUE;
		Target.FileId = XDVDFS_VOLUME_FILE_ID;
		FileObject->Flags |= FO_NO_INTERMEDIATE_BUFFERING;
	}
	else {
		// The root directory; its id is its sector's byte offset >> 2, which no entry has.
		Target.FirstSector = VolumeExtension->RootDirectorySector;
		Target.FileSize = VolumeExtension->RootDirectorySize;
		Target.FileId = VolumeExtension->RootDirectorySector << 9;
	}
	if (!Target.IsVolume) {
		Target.IsDirectory = TRUE;
		Target.Attributes = FILE_ATTRIBUTE_DIRECTORY;
	}

	// Walk the path from the starting directory.
	BOOLEAN HasBackslashAtEnd = (RemainingName->Length && (RemainingName->Buffer[RemainingName->Length - 1] == OB_PATH_DELIMITER));
	OBJECT_STRING FirstName, LocalRemainingName, OriName = *RemainingName;
	while (!Target.IsVolume && OriName.Length) {
		ObpParseName(&OriName, &FirstName, &LocalRemainingName);
		if (FirstName.Length == 0) {
			break; // "\" or the related directory itself
		}

		// NOTE: ObpParseName discards the backslash from a name, so LocalRemainingName must be checked separately
		if (LocalRemainingName.Length && (LocalRemainingName.Buffer[0] == OB_PATH_DELIMITER)) {
			// Another delimiter in the name is invalid
			return XdvdfsCompleteRequest(Irp, STATUS_OBJECT_NAME_INVALID, VolumeExtension);
		}

		if (!Target.IsDirectory) {
			return XdvdfsCompleteRequest(Irp, STATUS_OBJECT_PATH_NOT_FOUND, VolumeExtension);
		}

		XDVDFS_DIRENT Dirent;
		NTSTATUS Status = XdvdfsLookup(VolumeExtension, Target.FirstSector, Target.FileSize, &FirstName, &Dirent);
		if (Status == STATUS_OBJECT_NAME_NOT_FOUND) {
			if (LocalRemainingName.Length) {
				Status = STATUS_OBJECT_PATH_NOT_FOUND;
			}
			else if (Disposition == FILE_OPEN_IF) {
				Status = STATUS_ACCESS_DENIED; // it would have to be created (xiso is read-only media)
			}
		}
		if (!NT_SUCCESS(Status)) {
			return XdvdfsCompleteRequest(Irp, Status, VolumeExtension);
		}

		Target.FirstSector = Dirent.FirstSector;
		Target.FileSize = Dirent.FileSize;
		Target.FileId = Dirent.FileId;
		Target.Attributes = Dirent.Attributes;
		Target.IsDirectory = (Dirent.Attributes & FILE_ATTRIBUTE_DIRECTORY) ? TRUE : FALSE;
		OriName = LocalRemainingName;
	}

	if (Target.IsDirectory) {
		if (CreateOptions & FILE_NON_DIRECTORY_FILE) {
			return XdvdfsCompleteRequest(Irp, STATUS_FILE_IS_A_DIRECTORY, VolumeExtension);
		}
	}
	else if (!Target.IsVolume) {
		if (HasBackslashAtEnd || (CreateOptions & FILE_DIRECTORY_FILE)) {
			return XdvdfsCompleteRequest(Irp, STATUS_NOT_A_DIRECTORY, VolumeExtension);
		}
	}

	PXISO_FILE_INFO FileInfo = (PXISO_FILE_INFO)ExAllocatePoolWithTag(sizeof(XISO_FILE_INFO), 'ifdX');
	if (FileInfo == nullptr) {
		return XdvdfsCompleteRequest(Irp, STATUS_INSUFFICIENT_RESOURCES, VolumeExtension);
	}
	*FileInfo = Target;

	SHARE_ACCESS ShareAccess;
	IoSetShareAccess(DesiredAccess, 0, FileObject, &ShareAccess);
	FileObject->FsContext = FileInfo;
	FileObject->FsContext2 = FileInfo;
	++VolumeExtension->FileObjectCount;

	Irp->IoStatus.Information = FILE_OPENED;
	return XdvdfsCompleteRequest(Irp, STATUS_SUCCESS, VolumeExtension);
}

static NTSTATUS XBOXAPI XdvdfsIrpClose(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PXISO_VOLUME_EXTENSION VolumeExtension = (PXISO_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	XdvdfsVolumeLockExclusive(VolumeExtension);

	PIO_STACK_LOCATION IrpStackPointer = IoGetCurrentIrpStackLocation(Irp);
	PFILE_OBJECT FileObject = IrpStackPointer->FileObject;
	PXISO_FILE_INFO FileInfo = (PXISO_FILE_INFO)FileObject->FsContext2;

	if (FileInfo) {
		ExFreePool(FileInfo);
		FileObject->FsContext = nullptr;
		FileObject->FsContext2 = nullptr;
		--VolumeExtension->FileObjectCount;
	}

	// (A dismounted volume's device goes away with its last reference.)
	XdvdfsVolumeUnlock(VolumeExtension);

	Irp->IoStatus.Status = STATUS_SUCCESS;
	IofCompleteRequest(Irp, IO_NO_INCREMENT);

	return STATUS_SUCCESS;
}

static NTSTATUS XBOXAPI XdvdfsIrpCleanup(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	// Nothing to delete or flush on read-only media; only set FO_CLEANUP_COMPLETE to make other irp requests fail

	IoGetCurrentIrpStackLocation(Irp)->FileObject->Flags |= FO_CLEANUP_COMPLETE;
	Irp->IoStatus.Status = STATUS_SUCCESS;
	IofCompleteRequest(Irp, IO_NO_INCREMENT);
	return STATUS_SUCCESS;
}

// ---- Read ----------------------------------------------------------------------------

static NTSTATUS XBOXAPI XdvdfsIrpRead(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PXISO_VOLUME_EXTENSION VolumeExtension = (PXISO_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	XdvdfsVolumeLockExclusive(VolumeExtension);

	PIO_STACK_LOCATION IrpStackPointer = IoGetCurrentIrpStackLocation(Irp);
	PFILE_OBJECT FileObject = IrpStackPointer->FileObject;
	ULONG Length = IrpStackPointer->Parameters.Read.Length;
	LARGE_INTEGER FileOffset = IrpStackPointer->Parameters.Read.ByteOffset;
	PVOID Buffer = Irp->UserBuffer;
	PXISO_FILE_INFO FileInfo = (PXISO_FILE_INFO)FileObject->FsContext2;

	Irp->IoStatus.Information = 0;

	if (XdvdfsMediaGone(VolumeExtension)) {
		return XdvdfsCompleteRequest(Irp, STATUS_VOLUME_DISMOUNTED, VolumeExtension);
	}

	// Don't allow to operate on the file after all its handles are closed
	if (FileObject->Flags & FO_CLEANUP_COMPLETE) {
		return XdvdfsCompleteRequest(Irp, STATUS_FILE_CLOSED, VolumeExtension);
	}

	// Cannot read from a directory
	if (FileInfo->IsDirectory) {
		return XdvdfsCompleteRequest(Irp, STATUS_INVALID_DEVICE_REQUEST, VolumeExtension);
	}

	// At or past the end of a file: the end of the file before the alignment
	// check.  An unbuffered read that ends a file leaves the position at its
	// (unaligned) size, and the next read there gets STATUS_END_OF_FILE
	// (Morrowind's copy loop reads until it does).
	if (Length && !FileInfo->IsVolume && (FileOffset.u.HighPart || (FileOffset.u.LowPart >= FileInfo->FileSize))) {
		return XdvdfsCompleteRequest(Irp, STATUS_END_OF_FILE, VolumeExtension);
	}

	if (FileObject->Flags & FO_NO_INTERMEDIATE_BUFFERING) {
		// NOTE: for the dvd drive, SectorSize is 2048
		if ((FileOffset.u.LowPart & (DeviceObject->SectorSize - 1)) || (Length & (DeviceObject->SectorSize - 1))) {
			return XdvdfsCompleteRequest(Irp, STATUS_INVALID_PARAMETER, VolumeExtension);
		}
	}

	if (Length == 0) {
		return XdvdfsCompleteRequest(Irp, STATUS_SUCCESS, VolumeExtension);
	}

	ULONGLONG Start;
	if (FileInfo->IsVolume) {
		// Raw sectors of the disc
		ULONGLONG End = VolumeExtension->PartitionLength.QuadPart;
		if ((FileOffset.QuadPart < 0) || ((ULONGLONG)FileOffset.QuadPart >= End)) {
			return XdvdfsCompleteRequest(Irp, STATUS_END_OF_FILE, VolumeExtension);
		}
		if ((ULONGLONG)FileOffset.QuadPart + Length > End) {
			Length = (ULONG)(End - (ULONGLONG)FileOffset.QuadPart);
		}
		Start = (ULONGLONG)FileOffset.QuadPart;
	}
	else {
		// Cannot read past the end of the file
		if (FileOffset.u.HighPart || (FileOffset.u.LowPart >= FileInfo->FileSize)) {
			return XdvdfsCompleteRequest(Irp, STATUS_END_OF_FILE, VolumeExtension);
		}

		if ((FileOffset.u.LowPart + Length) > FileInfo->FileSize || (FileOffset.u.LowPart + Length) < Length) {
			// Reduce the number of bytes transferred to avoid reading past the end of the file
			Length = FileInfo->FileSize - FileOffset.u.LowPart;
		}
		Start = ((ULONGLONG)FileInfo->FirstSector << 11) + FileOffset.u.LowPart;
	}

	NTSTATUS Status = XdvdfsReadBytes(VolumeExtension, Start, Length, (PUCHAR)Buffer);
	if (NT_SUCCESS(Status)) {
		if (FileObject->Flags & FO_SYNCHRONOUS_IO) {
			FileObject->CurrentByteOffset.QuadPart = FileOffset.QuadPart + Length;
		}
		Irp->IoStatus.Information = Length;
		// The drive pends every transfer: an overlapped read returns
		// STATUS_PENDING even when its data is in at once, and completes
		// through the status block, event (or the file object's) and APC.
		// Otogi's stream reader (XDK 5455) counts the bytes only after
		// ERROR_IO_PENDING and took a read done in the call as 0 bytes, a
		// dirty disc (xbased, native/kernel/io.c).  A failure up front
		// (end of file, above) still returns at once.
		if (!(FileObject->Flags & FO_SYNCHRONOUS_IO)) {
			IoMarkIrpPending(Irp);
			XdvdfsCompleteRequest(Irp, Status, VolumeExtension);
			return STATUS_PENDING;
		}
	}

	return XdvdfsCompleteRequest(Irp, Status, VolumeExtension);
}

// ---- Device control ------------------------------------------------------------------

static NTSTATUS XBOXAPI XdvdfsIrpDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PXISO_VOLUME_EXTENSION VolumeExtension = (PXISO_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	XdvdfsVolumeLockExclusive(VolumeExtension);

	if (XdvdfsMediaGone(VolumeExtension)) {
		return XdvdfsCompleteRequest(Irp, STATUS_VOLUME_DISMOUNTED, VolumeExtension);
	}

	// The SCSI commands (the dvd authentication among them), drive geometry
	// and media checks are the CD-ROM device's: pass the request down (it
	// completes synchronously), then release our lock.
	IoCopyCurrentIrpStackLocationToNext(Irp);
	NTSTATUS Status = IofCallDriver(VolumeExtension->TargetDeviceObject, Irp);
	XdvdfsVolumeUnlock(VolumeExtension);

	return Status;
}

// ---- Query information -----------------------------------------------------------------

static NTSTATUS XBOXAPI XdvdfsIrpQueryInformation(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PXISO_VOLUME_EXTENSION VolumeExtension = (PXISO_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	XdvdfsVolumeLockExclusive(VolumeExtension);
	PIO_STACK_LOCATION IrpStackPointer = IoGetCurrentIrpStackLocation(Irp);
	PFILE_OBJECT FileObject = IrpStackPointer->FileObject;
	PXISO_FILE_INFO FileInfo = (PXISO_FILE_INFO)FileObject->FsContext2;

	if (XdvdfsMediaGone(VolumeExtension)) {
		return XdvdfsCompleteRequest(Irp, STATUS_VOLUME_DISMOUNTED, VolumeExtension);
	}

	if (FileInfo->IsVolume && (IrpStackPointer->Parameters.QueryFile.FileInformationClass != FilePositionInformation)) {
		return XdvdfsCompleteRequest(Irp, STATUS_INVALID_PARAMETER, VolumeExtension);
	}

	memset(Irp->UserBuffer, 0, IrpStackPointer->Parameters.QueryFile.Length);

	ULONG BytesWritten;
	NTSTATUS Status = STATUS_SUCCESS;
	ULONG FileAttributes = FileInfo->IsDirectory ? (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_READONLY) :
		((FileInfo->Attributes & ~FILE_ATTRIBUTE_DIRECTORY) | FILE_ATTRIBUTE_READONLY);
	ULONGLONG Size = FileInfo->IsDirectory ? 0 : (ULONGLONG)FileInfo->FileSize;
	ULONGLONG Allocation = (Size + CDROM_SECTOR_SIZE - 1) & ~(ULONGLONG)(CDROM_SECTOR_SIZE - 1);
	switch (IrpStackPointer->Parameters.QueryFile.FileInformationClass)
	{
	case FileInternalInformation:
		PFILE_INTERNAL_INFORMATION(Irp->UserBuffer)->IndexNumber.u.LowPart = FileInfo->FileId;
		BytesWritten = sizeof(FILE_INTERNAL_INFORMATION);
		break;

	case FilePositionInformation:
		PFILE_POSITION_INFORMATION(Irp->UserBuffer)->CurrentByteOffset = FileObject->CurrentByteOffset;
		BytesWritten = sizeof(FILE_POSITION_INFORMATION);
		break;

	case FileBasicInformation: {
		PFILE_BASIC_INFORMATION BasicInformation = (PFILE_BASIC_INFORMATION)Irp->UserBuffer;
		BasicInformation->CreationTime = BasicInformation->LastAccessTime = BasicInformation->LastWriteTime =
		BasicInformation->ChangeTime = VolumeExtension->Timestamp;
		BasicInformation->FileAttributes = FileAttributes;
		BytesWritten = sizeof(FILE_BASIC_INFORMATION);
	}
	break;

	case FileStandardInformation: {
		PFILE_STANDARD_INFORMATION StandardInformation = (PFILE_STANDARD_INFORMATION)Irp->UserBuffer;
		StandardInformation->AllocationSize.QuadPart = Allocation;
		StandardInformation->EndOfFile.QuadPart = Size;
		StandardInformation->NumberOfLinks = 1;
		StandardInformation->DeletePending = FALSE;
		StandardInformation->Directory = FileInfo->IsDirectory;
		BytesWritten = sizeof(FILE_STANDARD_INFORMATION);
	}
	break;

	case FileNetworkOpenInformation: {
		PFILE_NETWORK_OPEN_INFORMATION NetworkOpenInformation = (PFILE_NETWORK_OPEN_INFORMATION)Irp->UserBuffer;
		NetworkOpenInformation->CreationTime = NetworkOpenInformation->LastAccessTime = NetworkOpenInformation->LastWriteTime =
		NetworkOpenInformation->ChangeTime = VolumeExtension->Timestamp;
		NetworkOpenInformation->FileAttributes = FileAttributes;
		NetworkOpenInformation->AllocationSize.QuadPart = Allocation;
		NetworkOpenInformation->EndOfFile.QuadPart = Size;
		BytesWritten = sizeof(FILE_NETWORK_OPEN_INFORMATION);
	}
	break;

	case FileAlignmentInformation:
		PFILE_ALIGNMENT_INFORMATION(Irp->UserBuffer)->AlignmentRequirement = DeviceObject->AlignmentRequirement;
		BytesWritten = sizeof(FILE_ALIGNMENT_INFORMATION);
		break;

	default:
		BytesWritten = 0;
		Status = STATUS_INVALID_PARAMETER;
	}

	Irp->IoStatus.Information = BytesWritten;
	return XdvdfsCompleteRequest(Irp, Status, VolumeExtension);
}

static NTSTATUS XBOXAPI XdvdfsIrpQueryVolumeInformation(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PXISO_VOLUME_EXTENSION VolumeExtension = (PXISO_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	XdvdfsVolumeLockExclusive(VolumeExtension);
	PIO_STACK_LOCATION IrpStackPointer = IoGetCurrentIrpStackLocation(Irp);

	if (XdvdfsMediaGone(VolumeExtension)) {
		return XdvdfsCompleteRequest(Irp, STATUS_VOLUME_DISMOUNTED, VolumeExtension);
	}

	memset(Irp->UserBuffer, 0, IrpStackPointer->Parameters.QueryVolume.Length);
	ULONG BytesWritten = 0;
	NTSTATUS Status = STATUS_SUCCESS;

	switch (IrpStackPointer->Parameters.QueryVolume.FsInformationClass)
	{
	case FileFsVolumeInformation: {
		PFILE_FS_VOLUME_INFORMATION VolumeInformation = (PFILE_FS_VOLUME_INFORMATION)Irp->UserBuffer;
		VolumeInformation->VolumeCreationTime = VolumeExtension->Timestamp;
		VolumeInformation->VolumeSerialNumber = VolumeExtension->Timestamp.u.LowPart ^ VolumeExtension->Timestamp.u.HighPart;
		BytesWritten = offsetof(FILE_FS_VOLUME_INFORMATION, VolumeLabel);
	}
	break;

	case FileFsSizeInformation: {
		PFILE_FS_SIZE_INFORMATION SizeInformation = (PFILE_FS_SIZE_INFORMATION)Irp->UserBuffer;
		SizeInformation->TotalAllocationUnits.QuadPart = VolumeExtension->PartitionSectorCount;
		SizeInformation->AvailableAllocationUnits.QuadPart = 0;
		SizeInformation->SectorsPerAllocationUnit = 1;
		SizeInformation->BytesPerSector = CDROM_SECTOR_SIZE;
		BytesWritten = sizeof(FILE_FS_SIZE_INFORMATION);
	}
	break;

	case FileFsFullSizeInformation: {   // as FileFsSizeInformation: nothing free on a disc
		PFILE_FS_FULL_SIZE_INFORMATION FullInformation = (PFILE_FS_FULL_SIZE_INFORMATION)Irp->UserBuffer;
		FullInformation->TotalAllocationUnits.QuadPart = VolumeExtension->PartitionSectorCount;
		FullInformation->CallerAvailableAllocationUnits.QuadPart = 0;
		FullInformation->ActualAvailableAllocationUnits.QuadPart = 0;
		FullInformation->SectorsPerAllocationUnit = 1;
		FullInformation->BytesPerSector = CDROM_SECTOR_SIZE;
		BytesWritten = sizeof(FILE_FS_FULL_SIZE_INFORMATION);
	}
	break;

	case FileFsDeviceInformation: {
		PFILE_FS_DEVICE_INFORMATION DeviceInformation = (PFILE_FS_DEVICE_INFORMATION)Irp->UserBuffer;
		DeviceInformation->DeviceType = FILE_DEVICE_CD_ROM;
		DeviceInformation->Characteristics = 0x1 | 0x2; // FILE_REMOVABLE_MEDIA | FILE_READ_ONLY_DEVICE
		BytesWritten = sizeof(FILE_FS_DEVICE_INFORMATION);
	}
	break;

	case FileFsAttributeInformation: {
		PFILE_FS_ATTRIBUTE_INFORMATION AttributeInformation = (PFILE_FS_ATTRIBUTE_INFORMATION)Irp->UserBuffer;
		AttributeInformation->FileSystemAttributes = 0;
		AttributeInformation->MaximumComponentNameLength = XDVDFS_MAX_NAME_LENGTH;
		AttributeInformation->FileSystemNameLength = 6;
		const ULONG NameOffset = offsetof(FILE_FS_ATTRIBUTE_INFORMATION, FileSystemName);
		if (IrpStackPointer->Parameters.QueryVolume.Length < NameOffset + 6) {
			BytesWritten = NameOffset;
			Status = STATUS_BUFFER_OVERFLOW;
		}
		else {
			memcpy((PCHAR)&AttributeInformation->FileSystemName, "XDVDFS", 6);
			BytesWritten = NameOffset + 6;
		}
	}
	break;

	default:
		Status = STATUS_INVALID_PARAMETER;
	}

	Irp->IoStatus.Information = BytesWritten;
	return XdvdfsCompleteRequest(Irp, Status, VolumeExtension);
}

// ---- Directory enumeration -------------------------------------------------------------

// Case-insensitive wildcard match: '*' matches any run of characters, '?' any
// one character.
static bool XdvdfsMatchMask(const CHAR *Name, ULONG NameLength, const CHAR *Mask, ULONG MaskLength)
{
	ULONG n = 0, m = 0, starM = ~0u, starN = 0;
	while (n < NameLength) {
		if (m < MaskLength && Mask[m] == '*') {
			starM = m++;
			starN = n;
		}
		else if (m < MaskLength && (Mask[m] == '?' || XdvdfsUpcase(Mask[m]) == XdvdfsUpcase(Name[n]))) {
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

// IRP_MN_QUERY_DIRECTORY: the next entry of the directory that matches the
// handle's mask, one per request, in the order the entries sit on the disc.
// The mask comes with the first request on the handle (or a restart);
// without one every entry matches.
static NTSTATUS XBOXAPI XdvdfsIrpDirectoryControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PXISO_VOLUME_EXTENSION VolumeExtension = (PXISO_VOLUME_EXTENSION)DeviceObject->DeviceExtension;
	XdvdfsVolumeLockExclusive(VolumeExtension);

	PIO_STACK_LOCATION IrpStackPointer = IoGetCurrentIrpStackLocation(Irp);
	PFILE_OBJECT FileObject = IrpStackPointer->FileObject;
	PXISO_FILE_INFO FileInfo = (PXISO_FILE_INFO)FileObject->FsContext2;

	if (XdvdfsMediaGone(VolumeExtension)) {
		return XdvdfsCompleteRequest(Irp, STATUS_VOLUME_DISMOUNTED, VolumeExtension);
	}
	if (FileObject->Flags & FO_CLEANUP_COMPLETE) {
		return XdvdfsCompleteRequest(Irp, STATUS_FILE_CLOSED, VolumeExtension);
	}
	if (IrpStackPointer->MinorFunction != IRP_MN_QUERY_DIRECTORY) {
		return XdvdfsCompleteRequest(Irp, STATUS_INVALID_DEVICE_REQUEST, VolumeExtension);
	}
	if (!FileInfo || !FileInfo->IsDirectory) {
		return XdvdfsCompleteRequest(Irp, STATUS_INVALID_PARAMETER, VolumeExtension);
	}

	FILE_INFORMATION_CLASS InfoClass = IrpStackPointer->Parameters.QueryDirectory.FileInformationClass;
	ULONG Fixed;
	switch (InfoClass) {
	case FileDirectoryInformation:     Fixed = offsetof(FILE_DIRECTORY_INFORMATION, FileName); break;
	case FileFullDirectoryInformation: Fixed = offsetof(FILE_FULL_DIR_INFORMATION, FileName); break;
	case FileBothDirectoryInformation: Fixed = offsetof(FILE_BOTH_DIR_INFORMATION, FileName); break;
	case FileNamesInformation:         Fixed = offsetof(FILE_NAMES_INFORMATION, FileName); break;
	default:
		return XdvdfsCompleteRequest(Irp, STATUS_INVALID_INFO_CLASS, VolumeExtension);
	}
	ULONG Length = IrpStackPointer->Parameters.QueryDirectory.Length;
	if (Length < Fixed) {
		return XdvdfsCompleteRequest(Irp, STATUS_BUFFER_TOO_SMALL, VolumeExtension);
	}

	// Take the mask on the first query of this handle or on a restart with one.
	POBJECT_STRING Mask = IrpStackPointer->Parameters.QueryDirectory.FileName;
	BOOLEAN Restart = (IrpStackPointer->Flags & SL_RESTART_SCAN) != 0;
	BOOLEAN Initial = !FileInfo->DirMaskSet || Restart;
	if (!FileInfo->DirMaskSet || (Restart && Mask)) {
		if (Mask && Mask->Length) {
			if (Mask->Length > XDVDFS_DIR_MASK_MAX) {
				return XdvdfsCompleteRequest(Irp, STATUS_OBJECT_NAME_INVALID, VolumeExtension);
			}
			memcpy(FileInfo->DirMask, Mask->Buffer, Mask->Length);
			FileInfo->DirMaskLength = (UCHAR)Mask->Length;
			// "*.*" means every name, with or without a dot (DOS semantics).
			if (FileInfo->DirMaskLength == 3 && !memcmp(FileInfo->DirMask, "*.*", 3)) {
				FileInfo->DirMaskLength = 1;
			}
		}
		else {
			FileInfo->DirMask[0] = '*';
			FileInfo->DirMaskLength = 1;
		}
		FileInfo->DirMaskSet = TRUE;
	}
	if (Initial) {
		FileInfo->DirScanOffset = 0;
	}

	// The entries in the tree's order (upper-cased names, as the retail kernel lists
	// them): each call finds the successor of the last entry returned by a walk
	// from the root.  DirScanOffset: 0 before the first entry, else the last
	// entry's offset + 1 (offsets are multiples of 4), 0xFFFFFFFF at the end.
	constexpr ULONG SCAN_END = 0xFFFFFFFFu;
	XDVDFS_DIRENT Dirent, Last;
	bool Found = false;
	ULONG LastOffset = FileInfo->DirScanOffset;
	if (LastOffset != SCAN_END && LastOffset) {
		NTSTATUS Status = XdvdfsReadDirent(VolumeExtension, FileInfo->FirstSector, FileInfo->FileSize, LastOffset - 1, &Last);
		if (!NT_SUCCESS(Status)) {
			return XdvdfsCompleteRequest(Irp, Status, VolumeExtension);
		}
	}
	while (LastOffset != SCAN_END) {
		ULONG Node = 0, Best = SCAN_END;
		for (ULONG Steps = 0; FileInfo->FileSize && (Steps <= FileInfo->FileSize / 4); ++Steps) {
			NTSTATUS Status = XdvdfsReadDirent(VolumeExtension, FileInfo->FirstSector, FileInfo->FileSize, Node, &Dirent);
			if (Status == STATUS_NO_MORE_FILES) {
				break;   // an empty directory
			}
			if (!NT_SUCCESS(Status)) {
				return XdvdfsCompleteRequest(Irp, Status, VolumeExtension);
			}
			const bool After = !LastOffset || XdvdfsCompareNames(Dirent.Name, Dirent.NameLength, Last.Name, Last.NameLength) > 0;
			if (After) {
				Best = Node;
			}
			const USHORT Next = After ? Dirent.LeftOffset : Dirent.RightOffset;
			if (!Next) {
				break;
			}
			Node = (ULONG)Next * 4;
		}
		if (Best == SCAN_END) {
			LastOffset = SCAN_END;
			break;
		}
		NTSTATUS Status = XdvdfsReadDirent(VolumeExtension, FileInfo->FirstSector, FileInfo->FileSize, Best, &Last);
		if (!NT_SUCCESS(Status)) {
			return XdvdfsCompleteRequest(Irp, Status, VolumeExtension);
		}
		LastOffset = Best + 1;
		if (XdvdfsMatchMask(Last.Name, Last.NameLength, FileInfo->DirMask, FileInfo->DirMaskLength)) {
			Dirent = Last;
			Found = true;
			break;
		}
	}
	FileInfo->DirScanOffset = LastOffset;
	if (!Found) {
		Irp->IoStatus.Information = 0;
		return XdvdfsCompleteRequest(Irp, Initial ? STATUS_NO_SUCH_FILE : STATUS_NO_MORE_FILES, VolumeExtension);
	}

	// Fill the record.  The directory classes share their layout up to the
	// name; FileNamesInformation is its own.
	PUCHAR Buffer = (PUCHAR)Irp->UserBuffer;
	memset(Buffer, 0, Fixed);
	ULONG NameLength = Dirent.NameLength;
	if (InfoClass == FileNamesInformation) {
		PFILE_NAMES_INFORMATION NamesInformation = (PFILE_NAMES_INFORMATION)Buffer;
		NamesInformation->FileIndex = Dirent.FileId;
		NamesInformation->FileNameLength = NameLength;
	}
	else {
		PFILE_DIRECTORY_INFORMATION DirectoryInformation = (PFILE_DIRECTORY_INFORMATION)Buffer;
		bool IsDirectory = (Dirent.Attributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
		DirectoryInformation->FileIndex = Dirent.FileId;
		DirectoryInformation->CreationTime = DirectoryInformation->LastAccessTime = DirectoryInformation->LastWriteTime =
		DirectoryInformation->ChangeTime = VolumeExtension->Timestamp;
		if (!IsDirectory) {
			DirectoryInformation->EndOfFile.QuadPart = Dirent.FileSize;
			DirectoryInformation->AllocationSize.QuadPart = ((ULONGLONG)Dirent.FileSize + CDROM_SECTOR_SIZE - 1) & ~(ULONGLONG)(CDROM_SECTOR_SIZE - 1);
		}
		DirectoryInformation->FileAttributes = Dirent.Attributes | FILE_ATTRIBUTE_READONLY;
		DirectoryInformation->FileNameLength = NameLength;
	}
	ULONG Copy = NameLength;
	NTSTATUS Status = STATUS_SUCCESS;
	if (Fixed + Copy > Length) {
		Copy = Length - Fixed;
		Status = STATUS_BUFFER_OVERFLOW;   // the entry is consumed; the name is cut
	}
	memcpy(Buffer + Fixed, Dirent.Name, Copy);
	Irp->IoStatus.Information = Fixed + Copy;
	return XdvdfsCompleteRequest(Irp, Status, VolumeExtension);
}
