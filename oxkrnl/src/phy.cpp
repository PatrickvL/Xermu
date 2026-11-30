/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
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

// Ported from nboxkrnl (PatrickvL fork, branch xermu @ 34e7e7b) src/phy/phy.cpp;
// see oxkrnl/NOTICE.  Stubs: no NVNet MII driver yet.

#include "nbox.hpp"

extern "C" {

EXPORTNUM(252) ULONG XBOXAPI PhyGetLinkState
(
	BOOLEAN Param
)
{
	// Return 0 = link down (no network cable connected)
	return 0;
}
XK_EXPORT(PhyGetLinkState);

EXPORTNUM(253) NTSTATUS XBOXAPI PhyInitialize
(
	BOOLEAN Param1,
	PVOID Param2
)
{
	// Stub: network PHY initialization
	return STATUS_SUCCESS;
}
XK_EXPORT(PhyInitialize);

}  // extern "C"
