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

// Ported from nboxkrnl src/io/cdrom/cdrom.cpp @ 9c81dbfa358db6872d26652d9c6dc5988de87f58; see oxkrnl/NOTICE.
// Adapted: nboxkrnl's driver forwards to its host and leaves the requests
// unimplemented.  Here the device and its symbolic link are created as there,
// and the requests are served by a real ATAPI driver (atapi.cpp): IRP_MJ_READ
// with READ(10), the CD-ROM IOCTLs (drive geometry from READ CAPACITY, media
// checks with TEST UNIT READY, SCSI pass-through, eject/load), and a direct
// sector helper for XDVDFS.

#include "cdrom.hpp"
#include "atapi.hpp"
#include "io.hpp"
#include <string.h>


static NTSTATUS XBOXAPI CdromIrpCreateClose(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI CdromIrpRead(PDEVICE_OBJECT DeviceObject, PIRP Irp);
static NTSTATUS XBOXAPI CdromIrpDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp);

static DRIVER_OBJECT CdromDriverObject = {
	IopUnimplementedDriverStartIo,         // DriverStartIo
	nullptr,                               // DriverDeleteDevice
	nullptr,                               // DriverDismountVolume
	{
		CdromIrpCreateClose,            // IRP_MJ_CREATE
		CdromIrpCreateClose,            // IRP_MJ_CLOSE
		CdromIrpRead,                   // IRP_MJ_READ
		IoInvalidDeviceRequest,         // IRP_MJ_WRITE
		IoInvalidDeviceRequest,         // IRP_MJ_QUERY_INFORMATION
		IoInvalidDeviceRequest,         // IRP_MJ_SET_INFORMATION
		IoInvalidDeviceRequest,         // IRP_MJ_FLUSH_BUFFERS
		IoInvalidDeviceRequest,         // IRP_MJ_QUERY_VOLUME_INFORMATION
		IoInvalidDeviceRequest,         // IRP_MJ_DIRECTORY_CONTROL
		IoInvalidDeviceRequest,         // IRP_MJ_FILE_SYSTEM_CONTROL
		CdromIrpDeviceControl,          // IRP_MJ_DEVICE_CONTROL
		IoInvalidDeviceRequest,         // IRP_MJ_INTERNAL_DEVICE_CONTROL
		IoInvalidDeviceRequest,         // IRP_MJ_SHUTDOWN
		IoInvalidDeviceRequest,         // IRP_MJ_CLEANUP
	}
};

PDEVICE_OBJECT CdromDeviceObject;
static ULONG CdromVerifiedGeneration;   // the media generation CHECK_VERIFY last reported


BOOLEAN CdromInitDriver()
{
	// This will also create an object of type IoDeviceObjectType with the name "CdRom0". This is used by OB to resolve paths to the CDROM device

	INITIALIZE_GLOBAL_OBJECT_STRING(CdromDirectoryName, "\\Device\\CdRom0");
	INITIALIZE_GLOBAL_OBJECT_STRING(CdromDosDirectoryName, "\\??\\CdRom0:");

	NTSTATUS Status = IoCreateDevice(&CdromDriverObject, 0, &CdromDirectoryName, FILE_DEVICE_CD_ROM, FALSE, &CdromDeviceObject);
	if (!NT_SUCCESS(Status)) {
		return FALSE;
	}

	// The device must exist first: IoCreateSymbolicLink checks the target.
	Status = IoCreateSymbolicLink(&CdromDosDirectoryName, &CdromDirectoryName);
	if (!NT_SUCCESS(Status)) {
		return FALSE;
	}

	CdromDeviceObject->Flags |= (DO_DIRECT_IO | DO_SCATTER_GATHER_IO);
	CdromDeviceObject->AlignmentRequirement = CDROM_ALIGNMENT_REQUIREMENT;
	CdromDeviceObject->SectorSize = CDROM_SECTOR_SIZE;
	CdromDeviceObject->Flags &= ~DO_DEVICE_INITIALIZING;

	return TRUE;
}

// ---- Block access used by XDVDFS -----------------------------------------------------

NTSTATUS CdromReadSectors(ULONG Lba, ULONG Count, PVOID Buffer)
{
	if (Count == 0) {
		return STATUS_SUCCESS;
	}
	return AtapiReadSectors(Lba, Count, Buffer);
}

NTSTATUS CdromGetSectorCount(ULONG* SectorCount)
{
	return AtapiReadCapacity(SectorCount);
}

// ---- IRPs ------------------------------------------------------------------------------

static NTSTATUS CdromCompleteRequest(PIRP Irp, NTSTATUS Status)
{
	Irp->IoStatus.Status = Status;
	IofCompleteRequest(Irp, IO_NO_INCREMENT);
	return Status;
}

static NTSTATUS XBOXAPI CdromIrpCreateClose(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	Irp->IoStatus.Information = 0;
	return CdromCompleteRequest(Irp, STATUS_SUCCESS);
}

static NTSTATUS XBOXAPI CdromIrpRead(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PIO_STACK_LOCATION IrpStackPointer = IoGetCurrentIrpStackLocation(Irp);
	ULONG Length = IrpStackPointer->Parameters.Read.Length;
	LARGE_INTEGER ByteOffset = IrpStackPointer->Parameters.Read.ByteOffset;

	Irp->IoStatus.Information = 0;
	if ((ByteOffset.u.LowPart & (CDROM_SECTOR_SIZE - 1)) || (Length & (CDROM_SECTOR_SIZE - 1)) || (ByteOffset.QuadPart < 0)) {
		return CdromCompleteRequest(Irp, STATUS_INVALID_PARAMETER);
	}
	ULONGLONG Lba = (ULONGLONG)ByteOffset.QuadPart >> 11;
	if (Lba > 0xFFFFFFFFull) {
		return CdromCompleteRequest(Irp, STATUS_NONEXISTENT_SECTOR);
	}

	NTSTATUS Status = CdromReadSectors((ULONG)Lba, Length / CDROM_SECTOR_SIZE, Irp->UserBuffer);
	if (NT_SUCCESS(Status)) {
		Irp->IoStatus.Information = Length;
	}
	return CdromCompleteRequest(Irp, Status);
}

static NTSTATUS CdromGetDriveGeometry(PIRP Irp)
{
	PIO_STACK_LOCATION IrpStackPointer = IoGetCurrentIrpStackLocation(Irp);

	if (IrpStackPointer->Parameters.DeviceIoControl.OutputBufferLength < sizeof(DISK_GEOMETRY)) {
		return STATUS_BUFFER_TOO_SMALL;
	}

	ULONG SectorCount;
	NTSTATUS Status = CdromGetSectorCount(&SectorCount);
	if (!NT_SUCCESS(Status)) {
		return Status;
	}

	PDISK_GEOMETRY DiskGeometry = (PDISK_GEOMETRY)Irp->UserBuffer;
	DiskGeometry->Cylinders.QuadPart = SectorCount;
	DiskGeometry->MediaType = RemovableMedia;
	DiskGeometry->TracksPerCylinder = 1;
	DiskGeometry->SectorsPerTrack = 1;
	DiskGeometry->BytesPerSector = CDROM_SECTOR_SIZE;

	Irp->IoStatus.Information = sizeof(DISK_GEOMETRY);
	return STATUS_SUCCESS;
}

// SCSI pass-through: send the caller's CDB to the drive.  As with the NT port
// drivers, a command the drive rejects completes with STATUS_SUCCESS and
// ScsiStatus = CHECK CONDITION, the sense data copied after the structure
// when asked for; only a failure to talk to the drive fails the request.
static NTSTATUS CdromScsiPassThrough(PIRP Irp)
{
	PIO_STACK_LOCATION IrpStackPointer = IoGetCurrentIrpStackLocation(Irp);

	if (IrpStackPointer->Parameters.DeviceIoControl.InputBufferLength < sizeof(SCSI_PASS_THROUGH_DIRECT)) {
		return STATUS_INVALID_PARAMETER;
	}
	PSCSI_PASS_THROUGH_DIRECT PassThrough = (PSCSI_PASS_THROUGH_DIRECT)IrpStackPointer->Parameters.DeviceIoControl.InputBuffer;

	// The packet is the CDB's first 12 bytes whatever CdbLength says:
	// titles leave it 0 (Otogi's MODE SENSE of the security page) and expect
	// the command to run (nboxkrnl ignores the field too).
	UCHAR Cdb[ATAPI_PACKET_SIZE];
	memcpy(Cdb, PassThrough->Cdb, ATAPI_PACKET_SIZE);
	AtapiDirection Direction = AtapiDirection::None;
	if (PassThrough->DataTransferLength) {
		Direction = (PassThrough->DataIn == SCSI_IOCTL_DATA_OUT) ? AtapiDirection::Out : AtapiDirection::In;
	}

	ULONG Transferred = 0;
	ATAPI_SENSE Sense = {};
	NTSTATUS Status = AtapiExecute(Cdb, Direction, PassThrough->DataBuffer, PassThrough->DataTransferLength, &Transferred, &Sense);
	if (Status == STATUS_IO_DEVICE_ERROR && Sense.Key == 0) {
		return Status;   // the drive did not answer
	}

	PassThrough->DataTransferLength = Transferred;
	if (NT_SUCCESS(Status)) {
		PassThrough->ScsiStatus = SCSISTAT_GOOD;
	}
	else {
		PassThrough->ScsiStatus = SCSISTAT_CHECK_CONDITION;
		if (PassThrough->SenseInfoLength >= 14) {
			UCHAR SenseData[18] = {};
			SenseData[0] = 0x70;   // current error, fixed format
			SenseData[2] = Sense.Key;
			SenseData[7] = 10;
			SenseData[12] = Sense.Asc;
			SenseData[13] = Sense.Ascq;
			ULONG n = PassThrough->SenseInfoLength < sizeof(SenseData) ? PassThrough->SenseInfoLength : sizeof(SenseData);
			memcpy((PUCHAR)PassThrough + PassThrough->SenseInfoOffset, SenseData, n);
		}
	}

	Irp->IoStatus.Information = 0;
	return STATUS_SUCCESS;
}

static NTSTATUS CdromStartStopUnit(BOOLEAN Load)
{
	// START STOP UNIT with LoEj: eject (Start = 0) or load (Start = 1).
	UCHAR Cdb[ATAPI_PACKET_SIZE] = { SCSIOP_START_STOP_UNIT, 0, 0, 0, (UCHAR)(Load ? 0x03 : 0x02) };
	return AtapiExecute(Cdb, AtapiDirection::None, nullptr, 0, nullptr, nullptr);
}

static NTSTATUS XBOXAPI CdromIrpDeviceControl(PDEVICE_OBJECT DeviceObject, PIRP Irp)
{
	PIO_STACK_LOCATION IrpStackPointer = IoGetCurrentIrpStackLocation(Irp);

	NTSTATUS Status;
	Irp->IoStatus.Information = 0;
	switch (IrpStackPointer->Parameters.DeviceIoControl.IoControlCode)
	{
	case IOCTL_CDROM_GET_DRIVE_GEOMETRY:
	case IOCTL_DISK_GET_DRIVE_GEOMETRY:
		Status = CdromGetDriveGeometry(Irp);
		break;

	case IOCTL_CDROM_CHECK_VERIFY:
	case IOCTL_STORAGE_CHECK_VERIFY:
		// Is there a readable disc?  TEST UNIT READY, with REQUEST SENSE on a
		// CHECK CONDITION (no media, becoming ready).  A medium change since
		// the last check is reported once, as STATUS_VERIFY_REQUIRED.
		Status = AtapiTestUnitReady();
		if (NT_SUCCESS(Status)) {
			const ULONG Generation = AtapiMediaGeneration();
			if (Generation != CdromVerifiedGeneration) {
				CdromVerifiedGeneration = Generation;
				Status = STATUS_VERIFY_REQUIRED;
			}
		}
		break;

	case IOCTL_SCSI_PASS_THROUGH_DIRECT:
		Status = CdromScsiPassThrough(Irp);
		break;

	case IOCTL_STORAGE_EJECT_MEDIA:
		Status = CdromStartStopUnit(FALSE);
		break;

	case IOCTL_STORAGE_LOAD_MEDIA:
		Status = CdromStartStopUnit(TRUE);
		break;

	default:
		xk_printf("[cdrom] unsupported IOCTL %08x\n", IrpStackPointer->Parameters.DeviceIoControl.IoControlCode);
		Status = STATUS_INVALID_DEVICE_REQUEST;
	}

	return CdromCompleteRequest(Irp, Status);
}
