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

// Ported from nboxkrnl src/io/cdrom/cdrom.hpp @ 9c81dbfa358db6872d26652d9c6dc5988de87f58; see oxkrnl/NOTICE.
// Adapted: the fixed DVD-9 sector count is gone (the driver asks the drive with
// READ CAPACITY); the CD-ROM IOCTL codes and the block helpers of the real
// ATAPI driver (cdrom.cpp, atapi.cpp) are added.

#pragma once

#include "io.hpp"
#include "iop.hpp"

#define CDROM_ALIGNMENT_REQUIREMENT 1
#define CDROM_SECTOR_SIZE 2048

// CD-ROM and storage IOCTLs (CTL_CODE(device, function, method, access)).
#define IOCTL_CDROM_READ_TOC            0x00024000   // CTL_CODE(FILE_DEVICE_CD_ROM, 0x0000, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_CDROM_GET_DRIVE_GEOMETRY  0x0002404C   // CTL_CODE(FILE_DEVICE_CD_ROM, 0x0013, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_CDROM_CHECK_VERIFY        0x00024800   // CTL_CODE(FILE_DEVICE_CD_ROM, 0x0200, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_STORAGE_CHECK_VERIFY      0x002D4800   // CTL_CODE(IOCTL_STORAGE_BASE, 0x0200, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_STORAGE_EJECT_MEDIA       0x002D4808   // CTL_CODE(IOCTL_STORAGE_BASE, 0x0202, METHOD_BUFFERED, FILE_READ_ACCESS)
#define IOCTL_STORAGE_LOAD_MEDIA        0x002D480C   // CTL_CODE(IOCTL_STORAGE_BASE, 0x0203, METHOD_BUFFERED, FILE_READ_ACCESS)

// SCSI_PASS_THROUGH_DIRECT::DataIn
#define SCSI_IOCTL_DATA_OUT          0
#define SCSI_IOCTL_DATA_IN           1
#define SCSI_IOCTL_DATA_UNSPECIFIED  2


// Source: Cxbx-Reloaded
struct SCSI_PASS_THROUGH_DIRECT {
	USHORT Length;
	UCHAR ScsiStatus;
	UCHAR PathId;
	UCHAR TargetId;
	UCHAR Lun;
	UCHAR CdbLength;
	UCHAR SenseInfoLength;
	UCHAR DataIn;
	ULONG DataTransferLength;
	ULONG TimeOutValue;
	PVOID DataBuffer;
	ULONG SenseInfoOffset;
	UCHAR Cdb[16];
};
using PSCSI_PASS_THROUGH_DIRECT = SCSI_PASS_THROUGH_DIRECT *;

struct DVDX2_AUTHENTICATION_PAGE {
	UCHAR Unknown[2];
	UCHAR PartitionArea;
	UCHAR CDFValid;
	UCHAR Authentication;
	UCHAR Unknown2[3];
	ULONG Unknown3[3];
};
using PDVDX2_AUTHENTICATION_PAGE = DVDX2_AUTHENTICATION_PAGE *;

struct MODE_PARAMETER_HEADER10 {
	UCHAR ModeDataLength[2];
	UCHAR MediumType;
	UCHAR DeviceSpecificParameter;
	UCHAR Reserved[2];
	UCHAR BlockDescriptorLength[2];
};
using PMODE_PARAMETER_HEADER10 = MODE_PARAMETER_HEADER10 *;

struct DVDX2_AUTHENTICATION {
	MODE_PARAMETER_HEADER10 Header;
	DVDX2_AUTHENTICATION_PAGE AuthenticationPage;
};
using PDVDX2_AUTHENTICATION = DVDX2_AUTHENTICATION *;

BOOLEAN CdromInitDriver();

// Synchronous sector access for the file system (XDVDFS): whole 2048-byte
// sectors from `Lba`.  The disc's sector count comes from READ CAPACITY.
NTSTATUS CdromReadSectors(ULONG Lba, ULONG Count, PVOID Buffer);
NTSTATUS CdromGetSectorCount(ULONG* SectorCount);

extern PDEVICE_OBJECT CdromDeviceObject;
