// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// Rtl: strings and time conversion (rtl.cpp, rtl_strings.cpp, rtl_time.cpp).
#pragma once

#include "ke.h"

struct UNICODE_STRING {
    USHORT Length;
    USHORT MaximumLength;
    WCHAR* Buffer;
};
using PUNICODE_STRING = UNICODE_STRING*;

struct TIME_FIELDS {
    SHORT Year, Month, Day, Hour, Minute, Second, Millisecond, Weekday;
};
using PTIME_FIELDS = TIME_FIELDS*;

struct GENERIC_MAPPING;

extern "C" {
BOOLEAN XBOXAPI RtlEqualString(const ANSI_STRING* a, const ANSI_STRING* b, BOOLEAN case_insensitive);
ULONG XBOXAPI RtlNtStatusToDosError(NTSTATUS status);
CHAR XBOXAPI RtlUpperChar(CHAR c);
VOID XBOXAPI RtlMapGenericMask(ACCESS_MASK* access_mask, GENERIC_MAPPING* generic_mapping);
VOID XBOXAPI RtlTimeToTimeFields(LARGE_INTEGER* time, TIME_FIELDS* time_fields);
BOOLEAN XBOXAPI RtlTimeFieldsToTime(TIME_FIELDS* time_fields, LARGE_INTEGER* time);
}
