// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// Placeholder drivers for the I/O manager, until the real ones land:
//   - HddInitDriver        -> the ATA HDD driver (next commit)
//   - FatxCreateVolume     -> the FATX file system (later commit)
//   - RawCreateVolume      -> raw partition access (with the HDD driver)
//   - CdromInitDriver / XdvdfsCreateVolume -> the DVD path (device agent; stub)
//
// With these stubs the I/O manager builds and a file open fails cleanly at the
// name-space lookup (no \Device\Harddisk0 yet) instead of crashing.
#include "io.hpp"
#include "iop.hpp"

BOOLEAN HddInitDriver()
{
	return TRUE;
}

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

NTSTATUS RawCreateVolume(PDEVICE_OBJECT DeviceObject)
{
	return STATUS_UNRECOGNIZED_VOLUME;
}
