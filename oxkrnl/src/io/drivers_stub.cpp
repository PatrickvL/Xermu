// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// Placeholder XDVDFS mount for the I/O manager, until the file system lands.
// The HDD driver (hdd.cpp), ATA back end (ata.cpp), CD-ROM driver (cdrom.cpp,
// atapi.cpp), raw driver (raw.cpp) and FATX file system (fatx.cpp) are real.
#include "io.hpp"
#include "iop.hpp"

NTSTATUS XdvdfsCreateVolume(PDEVICE_OBJECT DeviceObject)
{
	return STATUS_UNRECOGNIZED_VOLUME;
}
