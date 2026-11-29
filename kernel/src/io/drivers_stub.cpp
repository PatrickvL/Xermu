// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// Placeholder drivers for the I/O manager, until the real ones land:
//   - FatxCreateVolume     -> the FATX file system (later commit)
//   - CdromInitDriver / XdvdfsCreateVolume -> the DVD path (device agent; stub)
//
// The HDD driver (hdd.cpp), the ATA back end (ata.cpp) and the raw driver
// (raw.cpp) are real.
#include "io.hpp"
#include "iop.hpp"

BOOLEAN CdromInitDriver()
{
	return TRUE;
}

NTSTATUS FatxCreateVolume(PDEVICE_OBJECT DeviceObject)
{
	return STATUS_UNRECOGNIZED_VOLUME;
}

NTSTATUS XdvdfsCreateVolume(PDEVICE_OBJECT DeviceObject)
{
	return STATUS_UNRECOGNIZED_VOLUME;
}
