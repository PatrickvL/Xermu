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

// Ported from nboxkrnl (PatrickvL fork, branch xermu @ 34e7e7b): src/phy/phy.cpp,
// ExReadWriteRefurbInfo from src/ex/ex.cpp, RtlFreeAnsiString from
// src/rtl/strings.cpp, RtlUnicodeStringToAnsiString and RtlUpcaseUnicodeChar from
// src/rtl/string_conversion.cpp; see oxkrnl/NOTICE.

#include "nbox.hpp"

#define STATUS_INVALID_PARAMETER_2 ((NTSTATUS)0xC00000F0L)
#define ANSI_NULL ((CHAR)0)

extern "C" {

// ---- Phy (src/phy/phy.cpp) ---------------------------------------------------------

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

// ---- Ex (src/ex/ex.cpp) ------------------------------------------------------------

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

// ---- Rtl (src/rtl/strings.cpp, src/rtl/string_conversion.cpp) -------------------------

EXPORTNUM(286) VOID XBOXAPI RtlFreeAnsiString
(
	PSTRING AnsiString
)
{
	if (AnsiString->Buffer) {
		ExFreePool(AnsiString->Buffer);
		AnsiString->Buffer = nullptr;
	}
	AnsiString->Length = 0;
	AnsiString->MaximumLength = 0;
}
XK_EXPORT(RtlFreeAnsiString);

EXPORTNUM(308) NTSTATUS XBOXAPI RtlUnicodeStringToAnsiString
(
	PSTRING DestinationString,
	PUNICODE_STRING SourceString,
	BOOLEAN AllocateDestinationString
)
{
	ULONG AnsiLength = (SourceString->Length / sizeof(WCHAR)) + sizeof(ANSI_NULL);

	if (AnsiLength > 0xFFFF) {
		return STATUS_INVALID_PARAMETER_2;
	}

	DestinationString->Length = (USHORT)(AnsiLength - sizeof(ANSI_NULL));
	if (AllocateDestinationString) {
		DestinationString->MaximumLength = (USHORT)AnsiLength;
		DestinationString->Buffer = (PCHAR)ExAllocatePoolWithTag(AnsiLength, 'grtS');
		if (!DestinationString->Buffer) {
			return STATUS_NO_MEMORY;
		}
	}
	else {
		if (AnsiLength > DestinationString->MaximumLength) {
			return STATUS_BUFFER_OVERFLOW;
		}
	}

	// Simple Unicode to ANSI: truncate each WCHAR to CHAR
	ULONG numChars = DestinationString->Length;
	PWCHAR src = SourceString->Buffer;
	PCHAR dst = DestinationString->Buffer;
	for (ULONG i = 0; i < numChars; i++) {
		dst[i] = (CHAR)src[i];
	}
	dst[numChars] = '\0';

	return STATUS_SUCCESS;
}
XK_EXPORT(RtlUnicodeStringToAnsiString);

EXPORTNUM(313) WCHAR XBOXAPI RtlUpcaseUnicodeChar
(
	WCHAR SourceCharacter
)
{
	if (SourceCharacter >= L'a' && SourceCharacter <= L'z') {
		return SourceCharacter - (L'a' - L'A');
	}
	return SourceCharacter;
}
XK_EXPORT(RtlUpcaseUnicodeChar);

}  // extern "C"
