/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * ergo720                Copyright (c) 2018
 * PatrickvL              Copyright (c) 2026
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

// Ported from nboxkrnl (PatrickvL fork, branch xermu @ 34e7e7b) src/ex/ex.cpp:
// ExReadWriteRefurbInfo only; see oxkrnl/NOTICE.

#include "nbox.hpp"

extern "C" {

EXPORTNUM(25) NTSTATUS XBOXAPI ExReadWriteRefurbInfo
(
	PVOID Buffer,
	ULONG Length,
	BOOLEAN Write
)
{
	if (Write) {
		// Stub: writing refurb info is not supported
		return STATUS_SUCCESS;
	}
	else {
		// Return zeroed refurb info
		memset(Buffer, 0, Length);
		return STATUS_SUCCESS;
	}
}
XK_EXPORT(ExReadWriteRefurbInfo);

}  // extern "C"
