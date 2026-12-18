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

// Ported from nboxkrnl (PatrickvL fork, branch xermu @ 34e7e7b): RtlFreeAnsiString
// from src/rtl/strings.cpp, RtlUnicodeStringToAnsiString and RtlUpcaseUnicodeChar
// from src/rtl/string_conversion.cpp; RtlAnsiStringToUnicodeString from nboxkrnl
// upstream src/rtl/string_conversion.cpp @ b624049; see oxkrnl/NOTICE.

#include "ex.h"
#include "rtl.h"

#define STATUS_INVALID_PARAMETER_2 ((NTSTATUS)0xC00000F0L)
#define ANSI_NULL ((CHAR)0)

extern "C" {

VOID XBOXAPI RtlFreeAnsiString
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

NTSTATUS XBOXAPI RtlUnicodeStringToAnsiString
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

	NTSTATUS Status = STATUS_SUCCESS;
	if (AllocateDestinationString) {
		DestinationString->MaximumLength = (USHORT)AnsiLength;
		DestinationString->Buffer = (PCHAR)ExAllocatePoolWithTag(AnsiLength, 'grtS');
		if (!DestinationString->Buffer) {
			return STATUS_NO_MEMORY;
		}
	}
	else if (AnsiLength > DestinationString->MaximumLength) {
		// Converts what fits, as an NTSC console does (Xbox kernel test suite)
		if (!DestinationString->MaximumLength) {
			return STATUS_BUFFER_OVERFLOW;
		}
		Status = STATUS_BUFFER_OVERFLOW;
		AnsiLength = DestinationString->MaximumLength;
	}
	DestinationString->Length = (USHORT)(AnsiLength - sizeof(ANSI_NULL));

	// Latin-1: a WCHAR above 0xFF has no ANSI character and becomes '?'
	ULONG numChars = DestinationString->Length;
	PWCHAR src = SourceString->Buffer;
	PCHAR dst = DestinationString->Buffer;
	for (ULONG i = 0; i < numChars; i++) {
		dst[i] = src[i] <= 0xFF ? (CHAR)src[i] : '?';
	}
	dst[numChars] = '\0';

	return Status;
}
XK_EXPORT(RtlUnicodeStringToAnsiString);

NTSTATUS XBOXAPI RtlAnsiStringToUnicodeString
(
	PUNICODE_STRING DestinationString,
	PSTRING SourceString,
	BOOLEAN AllocateDestinationString
)
{
	ULONG Total = (SourceString->Length + sizeof(ANSI_NULL)) * sizeof(WCHAR);

	if (Total > 0xFFFF) {
		return STATUS_INVALID_PARAMETER_2;
	}

	DestinationString->Length = (USHORT)(Total - sizeof(WCHAR));
	if (AllocateDestinationString) {
		DestinationString->MaximumLength = (USHORT)Total;
		DestinationString->Buffer = (PWCHAR)ExAllocatePoolWithTag(Total, 'grtS');
		if (!DestinationString->Buffer) {
			return STATUS_NO_MEMORY;
		}
	}
	else {
		// The text and its NUL are written where the text alone fits (kernel
		// test suite on the retail kernel: MaximumLength 7 for 3 characters).
		if (DestinationString->Length >= DestinationString->MaximumLength) {
			return STATUS_BUFFER_OVERFLOW;
		}
	}

	// The Xbox code page is Latin-1: each CHAR widens to a WCHAR (upstream
	// calls RtlMultiByteToUnicodeN, which does the same).
	const UCHAR* src = (const UCHAR*)SourceString->Buffer;
	PWCHAR dst = DestinationString->Buffer;
	for (ULONG i = 0; i < SourceString->Length; i++) {
		dst[i] = (WCHAR)src[i];
	}
	dst[DestinationString->Length / sizeof(WCHAR)] = 0;

	return STATUS_SUCCESS;
}
XK_EXPORT(RtlAnsiStringToUnicodeString);

WCHAR XBOXAPI RtlUpcaseUnicodeChar
(
	WCHAR SourceCharacter
)
{
	if (SourceCharacter >= L'a' && SourceCharacter <= L'z') {
		return SourceCharacter - (L'a' - L'A');
	}
	if (SourceCharacter >= 0xE0 && SourceCharacter <= 0xFE && SourceCharacter != 0xF7) {
		return SourceCharacter - 0x20;   // Latin-1
	}
	if (SourceCharacter == 0xFF) {
		return 0x178;
	}
	return SourceCharacter;
}
XK_EXPORT(RtlUpcaseUnicodeChar);

}  // extern "C"
