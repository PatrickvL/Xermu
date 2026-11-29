// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// Placeholder DVD driver for the I/O manager, until the device agent provides
// the ATAPI/XDVDFS path.  The HDD driver (hdd.cpp), ATA back end (ata.cpp), raw
// driver (raw.cpp) and FATX file system (fatx.cpp) are real.
#include "io.hpp"
#include "iop.hpp"

BOOLEAN CdromInitDriver()
{
	return TRUE;
}

NTSTATUS XdvdfsCreateVolume(PDEVICE_OBJECT DeviceObject)
{
	return STATUS_UNRECOGNIZED_VOLUME;
}
