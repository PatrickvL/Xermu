// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// ATAPI packet commands for the Xbox DVD drive (primary IDE channel,
// slave): 12-byte SCSI command packets, PIO data phases limited by the byte
// count the host offers, polled.  The register protocol follows the ATA/ATAPI
// PACKET command as xemu's hw/ide models it and Cromwell drives it.
#pragma once

#include "../ke.h"

constexpr ULONG ATAPI_SECTOR_SIZE = 2048;
constexpr ULONG ATAPI_PACKET_SIZE = 12;

// SCSI operation codes the CD-ROM driver sends.
constexpr UCHAR SCSIOP_TEST_UNIT_READY = 0x00;
constexpr UCHAR SCSIOP_REQUEST_SENSE   = 0x03;
constexpr UCHAR SCSIOP_START_STOP_UNIT = 0x1B;
constexpr UCHAR SCSIOP_READ_CAPACITY   = 0x25;
constexpr UCHAR SCSIOP_READ            = 0x28;   // READ(10)
constexpr UCHAR SCSIOP_MODE_SENSE10    = 0x5A;

// SCSI sense keys.
constexpr UCHAR SCSI_SENSE_NO_SENSE        = 0x00;
constexpr UCHAR SCSI_SENSE_RECOVERED_ERROR = 0x01;
constexpr UCHAR SCSI_SENSE_NOT_READY       = 0x02;
constexpr UCHAR SCSI_SENSE_MEDIUM_ERROR    = 0x03;
constexpr UCHAR SCSI_SENSE_HARDWARE_ERROR  = 0x04;
constexpr UCHAR SCSI_SENSE_ILLEGAL_REQUEST = 0x05;
constexpr UCHAR SCSI_SENSE_UNIT_ATTENTION  = 0x06;
constexpr UCHAR SCSI_ADSENSE_LBA_OUT_OF_RANGE = 0x21;
constexpr UCHAR SCSI_ADSENSE_NO_MEDIA_IN_DEVICE = 0x3A;
constexpr UCHAR SCSI_ADSENSE_MEDIUM_CHANGED = 0x28;   // UNIT ATTENTION: not ready to ready, medium may have changed

// SCSI status bytes.
constexpr UCHAR SCSISTAT_GOOD            = 0x00;
constexpr UCHAR SCSISTAT_CHECK_CONDITION = 0x02;

// Fixed-format sense data (REQUEST SENSE), the fields the driver uses.
struct ATAPI_SENSE {
	UCHAR Key;    // sense key
	UCHAR Asc;    // additional sense code
	UCHAR Ascq;   // its qualifier
};

enum class AtapiDirection { None, In, Out };

// Execute one packet command.  `Buffer`/`Length` is the data phase (`Length`
// is also the most the driver accepts or offers; extra bytes the drive sends
// are dropped, missing ones left as they are).  On a CHECK CONDITION the
// sense data is fetched with REQUEST SENSE and returned in `Sense`, and the
// result is the status it maps to.  `Transferred` (optional) receives the
// bytes moved.  Serialised: one command at a time on the channel.  A
// UNIT ATTENTION for a medium change counts a new media generation; without
// `Sense` the command is then sent once more (the caller wants the medium,
// not the event), with `Sense` (SCSI pass-through) the caller sees it.
NTSTATUS AtapiExecute(const UCHAR Cdb[ATAPI_PACKET_SIZE], AtapiDirection Direction, void* Buffer, ULONG Length,
	ULONG* Transferred, ATAPI_SENSE* Sense);

// The media generation: bumped when the drive reports UNIT ATTENTION 28/00
// (a disc was put in) and when the SMC reports the tray moving.  A mounted
// volume compares it with the generation it was mounted at.
ULONG AtapiMediaGeneration();
VOID AtapiNoteMediaChange();   // any IRQL

// NTSTATUS for a sense key and code (as the original CD-ROM class driver maps them).
NTSTATUS AtapiSenseToStatus(const ATAPI_SENSE& Sense);

// Convenience wrappers.
NTSTATUS AtapiTestUnitReady();
NTSTATUS AtapiReadCapacity(ULONG* SectorCount);   // number of 2048-byte sectors on the disc
NTSTATUS AtapiReadSectors(ULONG Lba, ULONG Count, void* Buffer);
