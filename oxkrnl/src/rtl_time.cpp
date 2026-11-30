/*
* SPDX-License-Identifier: GPL-2.0+
*
* ergo720                Copyright (c) 2023
* Fisherman166           Copyright (c) 2018
* PatrickvL              Copyright (c) 2018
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

// Ported from nboxkrnl src/rtl/rtl.cpp @ 9c81dbfa358db6872d26652d9c6dc5988de87f58; see oxkrnl/NOTICE.
// The time conversions (RtlTimeFieldsToTime, RtlTimeToTimeFields) and the
// RtlExtendedMagicDivide they use.  Adapted: MSVC i64 literals become ULL
// literals, nboxkrnl's LOWER_32/UPPER_32 and time constants are defined here,
// DWORD/BOOL locals use this kernel's types; the 64-bit divisions compile to
// the _alldiv family in divide.S.

#include "rtl.h"

#define LOWER_32(A) ((A) & 0xFFFFFFFF)
#define UPPER_32(A) ((A) >> 32)

#define TICKSPERMSEC       10000
#define MSECSPERSEC        1000
#define SECSPERDAY         86400
#define SECSPERMIN         60
#define MINSPERHOUR        60
#define HOURSPERDAY        24
#define EPOCHWEEKDAY       1  /* Jan 1, 1601 was Monday */
#define DAYSPERWEEK        7
#define MONSPERYEAR        12
#define DAYSPERQUADRICENTENNIUM (365 * 400 + 97)
#define DAYSPERNORMALQUADRENNIUM (365 * 4 + 1)

extern "C" {

// Source: Cxbx-Reloaded
LARGE_INTEGER XBOXAPI RtlExtendedMagicDivide
(
	LARGE_INTEGER Dividend,
	LARGE_INTEGER MagicDivisor,
	CCHAR ShiftCount
)
{
	LARGE_INTEGER Result;

	ULONGLONG DividendHigh;
	ULONGLONG DividendLow;
	ULONGLONG InverseDivisorHigh;
	ULONGLONG InverseDivisorLow;
	ULONGLONG AhBl;
	ULONGLONG AlBh;
	BOOLEAN Positive;

	if (Dividend.QuadPart < 0) {
		DividendHigh = UPPER_32((ULONGLONG)-Dividend.QuadPart);
		DividendLow = LOWER_32((ULONGLONG)-Dividend.QuadPart);
		Positive = FALSE;
	}
	else {
		DividendHigh = UPPER_32((ULONGLONG)Dividend.QuadPart);
		DividendLow = LOWER_32((ULONGLONG)Dividend.QuadPart);
		Positive = TRUE;
	}

	InverseDivisorHigh = UPPER_32((ULONGLONG)MagicDivisor.QuadPart);
	InverseDivisorLow = LOWER_32((ULONGLONG)MagicDivisor.QuadPart);

	AhBl = DividendHigh * InverseDivisorLow;
	AlBh = DividendLow * InverseDivisorHigh;

	Result.QuadPart =
		(LONGLONG)((DividendHigh * InverseDivisorHigh +
			UPPER_32(AhBl) +
			UPPER_32(AlBh) +
			UPPER_32(LOWER_32(AhBl) + LOWER_32(AlBh) +
				UPPER_32(DividendLow * InverseDivisorLow))) >> ShiftCount);
	if (!Positive) {
		Result.QuadPart = -Result.QuadPart;
	}

	return Result;
}
XK_EXPORT(RtlExtendedMagicDivide);

static const int RtlpMonthLengths[2][MONSPERYEAR] =
{
	{ 31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 },
	{ 31, 29, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31 }
};

static inline BOOL RtlpIsLeapYear(int Year)
{
	return Year % 4 == 0 && (Year % 100 != 0 || Year % 400 == 0);
}

// Source: Cxbx-Reloaded
BOOLEAN XBOXAPI RtlTimeFieldsToTime
(
	PTIME_FIELDS TimeFields,
	PLARGE_INTEGER Time
)
{
	LONG Month, Year, Cleaps, Day;

	/* Verify each TimeFields' variables are within range */
	if (TimeFields->Millisecond < 0 || TimeFields->Millisecond > 999) {
		return FALSE;
	}
	if (TimeFields->Second < 0 || TimeFields->Second > 59) {
		return FALSE;
	}
	if (TimeFields->Minute < 0 || TimeFields->Minute > 59) {
		return FALSE;
	}
	if (TimeFields->Hour < 0 || TimeFields->Hour > 23) {
		return FALSE;
	}
	if (TimeFields->Month < 1 || TimeFields->Month > 12) {
		return FALSE;
	}
	if (TimeFields->Day < 1 ||
		TimeFields->Day > RtlpMonthLengths[RtlpIsLeapYear(TimeFields->Year)][TimeFields->Month - 1]) {
		return FALSE;
	}
	if (TimeFields->Year < 1601) {
		return FALSE;
	}

	/* now calculate a day count from the date
	* First start counting years from March. This way the leap days
	* are added at the end of the year, not somewhere in the middle.
	* Formula's become so much less complicate that way.
	* To convert: add 12 to the month numbers of Jan and Feb, and
	* take 1 from the year */
	if (TimeFields->Month < 3) {
		Month = TimeFields->Month + 13;
		Year = TimeFields->Year - 1;
	}
	else {
		Month = TimeFields->Month + 1;
		Year = TimeFields->Year;
	}
	Cleaps = (3 * (Year / 100) + 3) / 4;   /* nr of "century leap years"*/
	Day = (36525 * Year) / 100 - Cleaps +  /* year * DayPerYear, corrected */
		(1959 * Month) / 64 +              /* months * DayPerMonth */
		TimeFields->Day -                  /* day of the month */
		584817;                            /* zero that on 1601-01-01 */
	/* done */

	/* Convert into Time format */
	Time->QuadPart = Day * HOURSPERDAY;
	Time->QuadPart = (Time->QuadPart + TimeFields->Hour) * MINSPERHOUR;
	Time->QuadPart = (Time->QuadPart + TimeFields->Minute) * SECSPERMIN;
	Time->QuadPart = (Time->QuadPart + TimeFields->Second) * MSECSPERSEC;
	Time->QuadPart = (Time->QuadPart + TimeFields->Millisecond) * TICKSPERMSEC;

	return TRUE;
}
XK_EXPORT(RtlTimeFieldsToTime);

static constexpr LARGE_INTEGER Magic10000 = { .QuadPart = (LONGLONG)0xd1b71758e219652cULL };
#define SHIFT10000 13
static constexpr LARGE_INTEGER Magic86400000 = { .QuadPart = (LONGLONG)0xc6d750ebfa67b90eULL };
#define SHIFT86400000 26

// Source: Cxbx-Reloaded
VOID XBOXAPI RtlTimeToTimeFields
(
	PLARGE_INTEGER Time,
	PTIME_FIELDS TimeFields
)
{
	LONGLONG Days, Cleaps, Years, Yearday, Months;

	/* Extract milliseconds from time and days from milliseconds */
	// NOTE: Reverse engineered native kernel uses RtlExtendedMagicDivide calls.
	// Using similar code of ReactOS does not emulate native kernel's implement for
	// one increment over large integer's max value.
	LARGE_INTEGER MillisecondsTotal = RtlExtendedMagicDivide(*Time, Magic10000, SHIFT10000);
	Days = RtlExtendedMagicDivide(MillisecondsTotal, Magic86400000, SHIFT86400000).u.LowPart;
	MillisecondsTotal.QuadPart -= Days * SECSPERDAY * MSECSPERSEC;

	/* compute time of day */
	TimeFields->Millisecond = MillisecondsTotal.u.LowPart % MSECSPERSEC;
	ULONG RemainderTime = MillisecondsTotal.u.LowPart / MSECSPERSEC;
	TimeFields->Second = RemainderTime % SECSPERMIN;
	RemainderTime /= SECSPERMIN;
	TimeFields->Minute = RemainderTime % MINSPERHOUR;
	RemainderTime /= MINSPERHOUR;
	TimeFields->Hour = RemainderTime; // NOTE: Remaining hours did not received 24 hours modulo treatment.

	/* compute day of week */
	TimeFields->Weekday = (EPOCHWEEKDAY + Days) % DAYSPERWEEK;

	/* compute year, month and day of month. */
	Cleaps = (3 * ((4 * Days + 1227) / DAYSPERQUADRICENTENNIUM) + 3) / 4;
	Days += 28188 + Cleaps;
	Years = (20 * Days - 2442) / (5 * DAYSPERNORMALQUADRENNIUM);
	Yearday = Days - (Years * DAYSPERNORMALQUADRENNIUM) / 4;
	Months = (64 * Yearday) / 1959;
	/* the result is based on a year starting on March.
	* To convert take 12 from January and February and
	* increase the year by one. */
	if (Months < 14) {
		TimeFields->Month = (USHORT)(Months - 1);
		TimeFields->Year = (USHORT)(Years + 1524);
	}
	else {
		TimeFields->Month = (USHORT)(Months - 13);
		TimeFields->Year = (USHORT)(Years + 1525);
	}
	/* calculation of day of month is based on the wonderful
	* sequence of INT( n * 30.6): it reproduces the
	* 31-30-31-30-31-31 month lengths exactly for small n's */
	TimeFields->Day = (USHORT)(Yearday - (1959 * Months) / 64);
}
XK_EXPORT(RtlTimeToTimeFields);

}  // extern "C"
