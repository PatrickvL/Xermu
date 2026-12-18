/*
* SPDX-License-Identifier: GPL-2.0+
*
* ergo720                Copyright (c) 2023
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

// Ported from nboxkrnl src/io/hdd/hdd.cpp @ 9c81dbfa358db6872d26652d9c6dc5988de87f58; see oxkrnl/NOTICE.
// Adapted: the host-hypercall reads become real ATA PIO (ata.cpp); the driver
// services IRP_MJ_READ/WRITE with ATA; a direct block helper backs the FATX
// cache and the raw driver.  If the disk cannot be read at init, the standard
// Xbox partition layout is assumed so the kernel still boots.

#include "hdd.hpp"
#include "ata.hpp"
#include <assert.h>
#include <string.h>


/*
Drive Letter  Description  Offset (bytes)  Size (bytes)  Filesystem       Device Object
N/A           Config Area  0x00000000      0x00080000    Fixed Structure  \Device\Harddisk0\Partition0
X             Game Cache   0x00080000      0x2ee00000    FATX 	          \Device\Harddisk0\Partition3
Y             Game Cache   0x2ee80000      0x2ee00000    FATX 	          \Device\Harddisk0\Partition4
Z             Game Cache   0x5dc80000      0x2ee00000    FATX 	          \Device\Harddisk0\Partition5
C             System       0x8ca80000      0x1f400000    FATX 	          \Device\Harddisk0\Partition2
E             Data         0xabe80000      0x131f00000   FATX 	          \Device\Harddisk0\Partition1
*/
// NOTE: the above table ignores the non-standard partitions with drive letters F: and G:

static constexpr XBOX_PARTITION_TABLE HddPartitionTable = {
	{ '*', '*', '*', '*', 'P', 'A', 'R', 'T', 'I', 'N', 'F', 'O', '*', '*', '*', '*' },
	{ 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00 },
		{
			{ { 'X', 'B', 'O', 'X', ' ', 'D', 'A', 'T', 'A', ' ', ' ', ' ', ' ', ' ', ' ', ' ' }, PE_PARTFLAGS_IN_USE, XBOX_MUSICPART_LBA_START, XBOX_MUSICPART_LBA_SIZE, 0 },
			{ { 'X', 'B', 'O', 'X', ' ', 'S', 'H', 'E', 'L', 'L', ' ', ' ', ' ', ' ', ' ', ' ' }, PE_PARTFLAGS_IN_USE, XBOX_SYSPART_LBA_START, XBOX_SYSPART_LBA_SIZE, 0 },
			{ { 'X', 'B', 'O', 'X', ' ', 'G', 'A', 'M', 'E', ' ', 'S', 'W', 'A', 'P', ' ', '1' }, PE_PARTFLAGS_IN_USE, XBOX_SWAPPART1_LBA_START, XBOX_SWAPPART_LBA_SIZE, 0 },
			{ { 'X', 'B', 'O', 'X', ' ', 'G', 'A', 'M', 'E', ' ', 'S', 'W', 'A', 'P', ' ', '2' }, PE_PARTFLAGS_IN_USE, XBOX_SWAPPART2_LBA_START, XBOX_SWAPPART_LBA_SIZE, 0 },
			{ { 'X', 'B', 'O', 'X', ' ', 'G', 'A', 'M', 'E', ' ', 'S', 'W', 'A', 'P', ' ', '3' }, PE_PARTFLAGS_IN_USE, XBOX_SWAPPART3_LBA_START, XBOX_SWAPPART_LBA_SIZE, 0 },
			{ { ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' }, 0, 0, 0, 0 },
			{ { ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' }, 0, 0, 0, 0 },
			{ { ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' }, 0, 0, 0, 0 },
			{ { ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' }, 0, 0, 0, 0 },
			{ { ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' }, 0, 0, 0, 0 },
			{ { ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' }, 0, 0, 0, 0 },
			{ { ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' }, 0, 0, 0, 0 },
			{ { ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' }, 0, 0, 0, 0 },
			{ { ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ', ' ' }, 0, 0, 0, 0 },
		}
};

NTSTATUS XBOXAPI HddParseDirectory(PVOID ParseObject, POBJECT_TYPE ObjectType, ULONG Attributes, POBJECT_STRING Name, POBJECT_STRING RemainingName,
	PVOID Context, PVOID *Object);

OBJECT_TYPE HddDirectoryObjectType = {
	ExAllocatePoolWithTag,
	ExFreePool,
	nullptr,
	nullptr,
	HddParseDirectory,
	&ObpDefaultObject,
	'ksiD'
};

static NTSTATUS XBOXAPI HddIrpReadWrite(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI HddIrpDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI HddIrpFlushBuffers(PDEVICE_OBJECT DeviceObject, PIRP Irp);

static DRIVER_OBJECT HddDriverObject = {
	IopUnimplementedDriverStartIo,         // DriverStartIo
	nullptr,                               // DriverDeleteDevice
	nullptr,                               // DriverDismountVolume
	{
		IopUnimplementedDeviceRequest,  // IRP_MJ_CREATE
		IopUnimplementedDeviceRequest,  // IRP_MJ_CLOSE
		HddIrpReadWrite,                // IRP_MJ_READ
		HddIrpReadWrite,                // IRP_MJ_WRITE
		IoInvalidDeviceRequest,         // IRP_MJ_QUERY_INFORMATION
		IoInvalidDeviceRequest,         // IRP_MJ_SET_INFORMATION
		HddIrpFlushBuffers,             // IRP_MJ_FLUSH_BUFFERS
		IoInvalidDeviceRequest,         // IRP_MJ_QUERY_VOLUME_INFORMATION
		IoInvalidDeviceRequest,         // IRP_MJ_DIRECTORY_CONTROL
		IoInvalidDeviceRequest,         // IRP_MJ_FILE_SYSTEM_CONTROL
		HddIrpDeviceControl,            // IRP_MJ_DEVICE_CONTROL
		IoInvalidDeviceRequest,         // IRP_MJ_INTERNAL_DEVICE_CONTROL
		IoInvalidDeviceRequest,         // IRP_MJ_SHUTDOWN
		IoInvalidDeviceRequest,         // IRP_MJ_CLEANUP
	}
};

static PDEVICE_OBJECT HddPartitionObjectsArray[XBOX_MAX_NUM_OF_PARTITIONS];
INITIALIZE_GLOBAL_OBJECT_STRING(HddPartitionString, "Partition");


// Read the partition table from sector 0 of the disk.  Returns TRUE if the disk
// could be read (whether or not it carried a ****PARTINFO**** table).
static BOOLEAN HddReadPartitionTable(XBOX_PARTITION_TABLE *PartitionTable)
{
	static const UCHAR ExpectedMagic[16] = { '*', '*', '*', '*', 'P', 'A', 'R', 'T', 'I', 'N', 'F', 'O', '*', '*', '*', '*' };
	UCHAR Sector[ATA_SECTOR_SIZE];
	if (!AtaReadSectors(0, 1, Sector)) {
		// No readable disk: assume the standard Xbox layout so the kernel boots.
		*PartitionTable = HddPartitionTable;
		return FALSE;
	}
	memcpy(PartitionTable, Sector, sizeof(XBOX_PARTITION_TABLE));
	if (memcmp(&PartitionTable->Magic[0], &ExpectedMagic[0], sizeof(ExpectedMagic))) {
		// No explicit table on the disk: use the standard Xbox partitioning layout
		*PartitionTable = HddPartitionTable;
	}
	return TRUE;
}

// Shutdown and quick reboot: what the drive's write cache holds goes to the
// media before the power goes or the machine restarts.
static VOID XBOXAPI HddShutdownNotification(HAL_SHUTDOWN_REGISTRATION*)
{
	AtaFlushCache();
}

NTSTATUS HddFlush()
{
	return AtaFlushCache() ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
}

BOOLEAN HddInitDriver()
{
	// Note that, for ObCreateObject to work, an object with a name "\\Device" must have already been created previously. This is done with the object ObpIoDevicesDirectoryObject
	// with a name ObpIoDevicesString, which is created by ObpCreatePermanentObjects, called from ObInitSystem before this routine gains control

	OBJECT_ATTRIBUTES ObjectAttributes;
	INITIALIZE_GLOBAL_OBJECT_STRING(HddDirectoryName, "\\Device\\Harddisk0");
	InitializeObjectAttributes(&ObjectAttributes, &HddDirectoryName, OBJ_PERMANENT | OBJ_CASE_INSENSITIVE, nullptr);

	PVOID DiskDirectoryObject;
	NTSTATUS Status = ObCreateObject(&HddDirectoryObjectType, &ObjectAttributes, 0, &DiskDirectoryObject);

	if (!NT_SUCCESS(Status)) {
		return FALSE;
	}

	HANDLE Handle;
	Status = ObInsertObject(DiskDirectoryObject, &ObjectAttributes, 0, &Handle);

	if (!NT_SUCCESS(Status)) {
		return FALSE;
	}

	NtClose(Handle);

	// The drive's model and serial number for HalDiskModelNumber /
	// HalDiskSerialNumber.
	static USHORT Identify[256];
	if (AtaIdentify(Identify)) {
		xk_set_disk_identity(Identify);
	}

	XBOX_PARTITION_TABLE PartitionTable;
	HddReadPartitionTable(&PartitionTable);

	HddTotalSectorCount = 0;
	for (unsigned i = 0; i < XBOX_MAX_NUM_OF_PARTITIONS; ++i) {
		HddTotalSectorCount += PartitionTable.TableEntries[i].LBASize;
	}
	HddTotalByteSize = HddTotalSectorCount * HDD_SECTOR_SIZE;

	// Create all device objects required by the HDD, one for each partition and the whole disk
	for (unsigned i = 0; i < XBOX_MAX_NUM_OF_PARTITIONS; ++i) {
		PDEVICE_OBJECT HddDeviceObject;
		Status = IoCreateDevice(&HddDriverObject, sizeof(IDE_DISK_EXTENSION), nullptr, FILE_DEVICE_DISK, FALSE, &HddDeviceObject);
		if (!NT_SUCCESS(Status)) {
			return FALSE;
		}

		PIDE_DISK_EXTENSION HddExtension = (PIDE_DISK_EXTENSION)HddDeviceObject->DeviceExtension;
		if (i == 0) {
			// Whole disk
			HddDeviceObject->Flags |= (DO_DIRECT_IO | DO_SCATTER_GATHER_IO | DO_RAW_MOUNT_ONLY);
			HddExtension->PartitionInformation.StartingOffset.QuadPart = XBOX_CONFIG_AREA_LBA_START * HDD_SECTOR_SIZE;
			HddExtension->PartitionInformation.PartitionLength.QuadPart = HddTotalByteSize;
			HddExtension->PartitionInformation.HiddenSectors = 0;
		}
		else {
			// Data partition, system partition or cache partitions
			HddDeviceObject->Flags |= (DO_DIRECT_IO | DO_SCATTER_GATHER_IO);
			HddExtension->PartitionInformation.StartingOffset.QuadPart = (ULONGLONG)PartitionTable.TableEntries[i - 1].LBAStart * HDD_SECTOR_SIZE;
			HddExtension->PartitionInformation.PartitionLength.QuadPart = (ULONGLONG)PartitionTable.TableEntries[i - 1].LBASize * HDD_SECTOR_SIZE;
			HddExtension->PartitionInformation.HiddenSectors = PartitionTable.TableEntries[i - 1].Reserved * HDD_SECTOR_SIZE;
		}

		HddDeviceObject->AlignmentRequirement = HDD_ALIGNMENT_REQUIREMENT;
		HddDeviceObject->SectorSize = HDD_SECTOR_SIZE;
		HddExtension->DeviceObject = HddDeviceObject;
		HddExtension->PartitionInformation.RecognizedPartition = i != 0;   // the whole disk is none (retail kernel)
		HddExtension->PartitionInformation.PartitionNumber = i;
		HddDeviceObject->Flags &= ~DO_DEVICE_INITIALIZING;

		HddPartitionObjectsArray[i] = HddDeviceObject;
	}

	static HAL_SHUTDOWN_REGISTRATION HddShutdown = { (void*)HddShutdownNotification, 0, {} };
	HalRegisterShutdownNotification(&HddShutdown, TRUE);
	return TRUE;
}

NTSTATUS XBOXAPI HddParseDirectory(PVOID ParseObject, POBJECT_TYPE ObjectType, ULONG Attributes, POBJECT_STRING Name, POBJECT_STRING RemainingName,
	PVOID Context, PVOID *Object)
{
	// This is the parse routine that is invoked by OB when it needs to reference path/files on the HDD, in particular, those that start with "\\Device\\Harddisk0"

	*Object = NULL_HANDLE;

	if (RemainingName->Length == 0) {
		return STATUS_ACCESS_DENIED;
	}

	BOOLEAN HasBackslashAtEnd = FALSE;
	if (RemainingName->Buffer[RemainingName->Length - 1] == OB_PATH_DELIMITER) {
		HasBackslashAtEnd = TRUE; // creating or opening a directory
	}

	// Extract the partition name
	OBJECT_STRING FirstName, LocalRemainingName, OriName = *RemainingName;
	ObpParseName(&OriName, &FirstName, &LocalRemainingName);

	if (LocalRemainingName.Length && (LocalRemainingName.Buffer[0] == OB_PATH_DELIMITER)) {
		// Another delimiter in the name is invalid
		return STATUS_OBJECT_NAME_INVALID;
	}

	// FirstName must be "Partition" since we are here when we access the HDD
	if (FirstName.Length >= HddPartitionString.Length) {
		ULONG OriFirstNameLength = FirstName.Length;
		FirstName.Length = HddPartitionString.Length;
		if (RtlEqualString(&FirstName, &HddPartitionString, TRUE)) {
			// Sanity check: ensure that the partition number is valid

			FirstName.Length = OriFirstNameLength;
			PCHAR PartitionNumberStart = FirstName.Buffer + HddPartitionString.Length;
			PCHAR PartitionNumberEnd = FirstName.Buffer + FirstName.Length;
			ULONG PartitionNumber = 0;

			while (PartitionNumberStart < PartitionNumberEnd) {
				CHAR CurrChar = *PartitionNumberStart;
				if ((CurrChar >= '0') && (CurrChar <= '9')) {
					PartitionNumber = PartitionNumber * 10 + (CurrChar - '0');
					++PartitionNumberStart;
					continue;
				}
				break;
			}

			if ((PartitionNumberStart == PartitionNumberEnd) && (PartitionNumber < XBOX_MAX_NUM_OF_PARTITIONS)) {
				if (LocalRemainingName.Length || HasBackslashAtEnd) {
					// Always pass an absolute path to the fatx driver so that it can open directories
					LocalRemainingName.Buffer -= 1;
					LocalRemainingName.Length += 1;
					LocalRemainingName.MaximumLength = LocalRemainingName.Length;
					assert(*LocalRemainingName.Buffer == OB_PATH_DELIMITER);
				}

				return IoParseDevice(HddPartitionObjectsArray[PartitionNumber], ObjectType, Attributes, Name, &LocalRemainingName, Context, Object);
			}
		}
		FirstName.Length = OriFirstNameLength;
	}

	return LocalRemainingName.Length ? STATUS_OBJECT_PATH_NOT_FOUND : STATUS_OBJECT_NAME_NOT_FOUND;
}

// ---- Block access used by the file-system layer and the raw driver -----------------

NTSTATUS HddReadPartition(PDEVICE_OBJECT PartitionDevice, ULONGLONG ByteOffset, ULONG Length, PVOID buffer)
{
	PIDE_DISK_EXTENSION Extension = (PIDE_DISK_EXTENSION)PartitionDevice->DeviceExtension;
	ULONGLONG Absolute = Extension->PartitionInformation.StartingOffset.QuadPart + ByteOffset;
	if ((Absolute & (HDD_SECTOR_SIZE - 1)) || (Length & (ULONG)(HDD_SECTOR_SIZE - 1))) {
		return STATUS_INVALID_PARAMETER;
	}
	if (Length == 0) {
		return STATUS_SUCCESS;
	}
	ULONG Lba = (ULONG)(Absolute / HDD_SECTOR_SIZE);
	ULONG Count = (ULONG)(Length / HDD_SECTOR_SIZE);
	return AtaReadSectors(Lba, Count, buffer) ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
}

NTSTATUS HddWritePartition(PDEVICE_OBJECT PartitionDevice, ULONGLONG ByteOffset, ULONG Length, const void* buffer)
{
	PIDE_DISK_EXTENSION Extension = (PIDE_DISK_EXTENSION)PartitionDevice->DeviceExtension;
	ULONGLONG Absolute = Extension->PartitionInformation.StartingOffset.QuadPart + ByteOffset;
	if ((Absolute & (HDD_SECTOR_SIZE - 1)) || (Length & (ULONG)(HDD_SECTOR_SIZE - 1))) {
		return STATUS_INVALID_PARAMETER;
	}
	if (Length == 0) {
		return STATUS_SUCCESS;
	}
	ULONG Lba = (ULONG)(Absolute / HDD_SECTOR_SIZE);
	ULONG Count = (ULONG)(Length / HDD_SECTOR_SIZE);
	return AtaWriteSectors(Lba, Count, buffer) ? STATUS_SUCCESS : STATUS_IO_DEVICE_ERROR;
}

static NTSTATUS XBOXAPI HddIrpReadWrite(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PIO_STACK_LOCATION IrpStackPointer = IoGetCurrentIrpStackLocation(Irp);
	ULONG Length = IrpStackPointer->Parameters.Read.Length;
	LARGE_INTEGER ByteOffset = IrpStackPointer->Parameters.Read.ByteOffset;

	NTSTATUS Status;
	if (IrpStackPointer->MajorFunction == IRP_MJ_READ) {
		Status = HddReadPartition(DeviceObject, (ULONGLONG)ByteOffset.QuadPart, Length, Irp->UserBuffer);
	}
	else {
		Status = HddWritePartition(DeviceObject, (ULONGLONG)ByteOffset.QuadPart, Length, Irp->UserBuffer);
	}

	Irp->IoStatus.Information = NT_SUCCESS(Status) ? Length : 0;
	Irp->IoStatus.Status = Status;
	IofCompleteRequest(Irp, IO_NO_INCREMENT);
	return Status;
}

// IRP_MJ_FLUSH_BUFFERS on the disk or a partition: the drive's write cache.
static NTSTATUS XBOXAPI HddIrpFlushBuffers(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	NTSTATUS Status = HddFlush();
	Irp->IoStatus.Information = 0;
	Irp->IoStatus.Status = Status;
	IofCompleteRequest(Irp, IO_NO_INCREMENT);
	return Status;
}

static NTSTATUS HddGetDriveGeometry(PIRP Irp)
{
	PIO_STACK_LOCATION IrpStackPointer = IoGetCurrentIrpStackLocation(Irp);

	if (IrpStackPointer->Parameters.DeviceIoControl.OutputBufferLength < sizeof(DISK_GEOMETRY)) {
		return STATUS_BUFFER_TOO_SMALL;
	}

	PDISK_GEOMETRY DiskGeometry = (PDISK_GEOMETRY)Irp->UserBuffer;
	DiskGeometry->MediaType = FixedMedia;
	DiskGeometry->TracksPerCylinder = 1;
	DiskGeometry->SectorsPerTrack = 1;
	DiskGeometry->BytesPerSector = HDD_SECTOR_SIZE;
	DiskGeometry->Cylinders.QuadPart = HddTotalSectorCount;

	Irp->IoStatus.Information = sizeof(DISK_GEOMETRY);
	return STATUS_SUCCESS;
}

static NTSTATUS HddGetPartitionInfo(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PIO_STACK_LOCATION IrpStackPointer = IoGetCurrentIrpStackLocation(Irp);

	if (IrpStackPointer->Parameters.DeviceIoControl.OutputBufferLength < sizeof(PARTITION_INFORMATION)) {
		return STATUS_BUFFER_TOO_SMALL;
	}

	// NOTE: this is only setup during initialization by HddInitDriver() and read from FatxSetupVolumeExtension(), then never changed again
	PPARTITION_INFORMATION PartitionInformation = (PPARTITION_INFORMATION)Irp->UserBuffer;
	PIDE_DISK_EXTENSION HddExtension = (PIDE_DISK_EXTENSION)DeviceObject->DeviceExtension;
	*PartitionInformation = HddExtension->PartitionInformation;

	Irp->IoStatus.Information = sizeof(PARTITION_INFORMATION);
	return STATUS_SUCCESS;
}

static NTSTATUS HddDiskVerify(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PIO_STACK_LOCATION IrpStackPointer = IoGetCurrentIrpStackLocation(Irp);

	if (IrpStackPointer->Parameters.DeviceIoControl.InputBufferLength < sizeof(VERIFY_INFORMATION)) {
		return STATUS_INFO_LENGTH_MISMATCH;
	}

	PVERIFY_INFORMATION Verify = (PVERIFY_INFORMATION)IrpStackPointer->Parameters.DeviceIoControl.InputBuffer;
	if (Verify->Length > HDD_MAXIMUM_TRANSFER_BYTES) {
		return STATUS_INVALID_DEVICE_REQUEST;
	}

	PIDE_DISK_EXTENSION HddExtension = (PIDE_DISK_EXTENSION)DeviceObject->DeviceExtension;
	ULONGLONG HddOffset = Verify->StartingOffset.QuadPart + HddExtension->PartitionInformation.StartingOffset.QuadPart;
	if ((HddOffset + Verify->Length) < HddTotalByteSize) {
		Irp->IoStatus.Information = Verify->Length;
		return STATUS_SUCCESS;
	}

	return STATUS_IO_DEVICE_ERROR;
}

static NTSTATUS XBOXAPI HddIrpDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PIO_STACK_LOCATION IrpStackPointer = IoGetCurrentIrpStackLocation(Irp);

	NTSTATUS Status;
	switch (IrpStackPointer->Parameters.DeviceIoControl.IoControlCode)
	{
	case IOCTL_DISK_GET_DRIVE_GEOMETRY:
		Status = HddGetDriveGeometry(Irp);
		break;

	case IOCTL_DISK_GET_PARTITION_INFO:
		Status = HddGetPartitionInfo(DeviceObject, Irp);
		break;

	case IOCTL_DISK_VERIFY:
		Status = HddDiskVerify(DeviceObject, Irp);
		break;

	case IOCTL_IDE_PASS_THROUGH:
		// This is used to send ATA commands to the disk; not supported yet
		Status = STATUS_INVALID_DEVICE_REQUEST;
		break;

	default:
		Status = STATUS_INVALID_DEVICE_REQUEST;
	}

	if (Status != STATUS_PENDING) {
		Irp->IoStatus.Status = Status;
		IofCompleteRequest(Irp, IO_NO_INCREMENT);
	}

	return Status;
}
