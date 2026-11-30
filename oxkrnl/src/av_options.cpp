/*
* SPDX-License-Identifier: GPL-2.0+
*
* ergo720                Copyright (c) 2023
* LukeUsher              Copyright (c) 2018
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

// Ported from nboxkrnl (PatrickvL fork, branch xermu @ 34e7e7b) src/av/av.cpp:
// the AV_* constants, AvpSMCVideoModeToAVPack, AvpQueryAvCapabilities,
// AvpSetFlickerFilter, AvpSetLumaFilter and AvSendTVEncoderOption; see
// oxkrnl/NOTICE.  The display modes are oxkrnl's own (av.cpp).

#include "kernel.h"
#include "ke.h"
#include "av.h"

extern "C" NTSTATUS XBOXAPI HalReadSMBusValue(UCHAR address, UCHAR command, BOOLEAN read_word, ULONG* value);
extern "C" NTSTATUS XBOXAPI HalWriteSMBusValue(UCHAR address, UCHAR command, BOOLEAN write_word, ULONG value);
extern "C" NTSTATUS XBOXAPI ExQueryNonVolatileSetting(ULONG index, ULONG* type, void* value, ULONG length,
                                                      ULONG* result_length);
extern "C" ULONG HalBootSMCVideoMode;

#define CONEXANT_READ_ADDR                0x8B
#define CONEXANT_WRITE_ADDR               0x8A

#define XC_VIDEO                          8
#define XC_FACTORY_AV_REGION              0x103

#define AV_STANDARD_NTSC_M                0x00000100
#define AV_STANDARD_NTSC_J                0x00000200
#define AV_STANDARD_PAL_I                 0x00000300
#define AV_STANDARD_PAL_M                 0x00000400
#define AV_STANDARD_MAX                   0x00000500
#define AV_STANDARD_MASK                  0x00000F00
#define AV_STANDARD_SHIFT                 8

#define AV_PACK_MASK                      0x000000FF

#define AV_FLAGS_60Hz                     0x00400000
#define AV_FLAGS_50Hz                     0x00800000
#define AV_REFRESH_MASK                   0x00C00000 // = AV_FLAGS_60Hz | AV_FLAGS_50Hz

// Options to AvSendTVEncoderOption
#define AV_OPTION_MACROVISION_MODE        1
#define AV_OPTION_ENABLE_CC               2
#define AV_OPTION_DISABLE_CC              3
#define AV_OPTION_SEND_CC_DATA            4
#define AV_QUERY_CC_STATUS                5
#define AV_QUERY_AV_CAPABILITIES          6
#define AV_OPTION_BLANK_SCREEN            9
#define AV_OPTION_MACROVISION_COMMIT      10
#define AV_OPTION_FLICKER_FILTER          11
#define AV_OPTION_ZERO_MODE               12
#define AV_OPTION_QUERY_MODE              13
#define AV_OPTION_ENABLE_LUMA_FILTER      14
#define AV_OPTION_GUESS_FIELD             15
#define AV_QUERY_ENCODER_TYPE             16
#define AV_QUERY_MODE_TABLE_VERSION       17
#define AV_OPTION_CGMS                    18
#define AV_OPTION_WIDESCREEN              19

// Source: Cxbx-Reloaded
ULONG AvpSMCVideoModeToAVPack(ULONG VideoMode)
{
	switch (VideoMode)
	{
	case 0x0: return AV_PACK_SCART; // Scart on Retail/Debug (VGA on Chihiro, which oxkrnl does not run on)
	case 0x1: return AV_PACK_HDTV;
	case 0x2: return AV_PACK_VGA;
	case 0x3: return AV_PACK_RFU;
	case 0x4: return AV_PACK_SVIDEO;
	case 0x6: return AV_PACK_STANDARD;
	}

	return AV_PACK_NONE;
}

// Source: Cxbx-Reloaded
ULONG AvpQueryAvCapabilities()
{
	ULONG AvPack = AvpSMCVideoModeToAVPack(HalBootSMCVideoMode);
	ULONG Type, ResultSize;

	// First, read the factory AV settings
	ULONG AvRegion;
	NTSTATUS Status = ExQueryNonVolatileSetting(
		XC_FACTORY_AV_REGION,
		&Type,
		&AvRegion,
		sizeof(ULONG),
		&ResultSize);

	// If this failed, default to AV_STANDARD_NTSC_M | AV_FLAGS_60Hz
	if ((Status != STATUS_SUCCESS) || (ResultSize != sizeof(ULONG))) {
		AvRegion = AV_STANDARD_NTSC_M | AV_FLAGS_60Hz;
	}

	// Read the user-configurable (via the dashboard) settings
	ULONG UserSettings;
	Status = ExQueryNonVolatileSetting(
		XC_VIDEO,
		&Type,
		&UserSettings,
		sizeof(ULONG),
		&ResultSize);

	// If this failed, default to no user-options set
	if ((Status != STATUS_SUCCESS) || (ResultSize != sizeof(ULONG))) {
		UserSettings = 0;
	}

	return AvPack | (AvRegion & (AV_STANDARD_MASK | AV_REFRESH_MASK)) | (UserSettings & ~(AV_STANDARD_MASK | AV_PACK_MASK));
}

static VOID AvpSetFlickerFilter(ULONG Param)
{
	// This function sets the flicker filter used by the video encoder. We only support the conexant encoder here
	// "Param" specifies the filter level to use. 0=disable, [1-5]=valid levels
	// reg 0x34: ADPT_FF bit[7] -> disable(=0)/enable(=1) adaptive flicker filter
	// reg 0x34: C_ALTFF bit[3-4] -> chroma alternate flicker filter selection (only effective when ADPT_FF=1)
	// reg 0x34: Y_ALTFF bit[0-1] -> luma alternate flicker filter selection (only effective when ADPT_FF=1)
	// reg 0xC8: DIS_YLPF bit[7] -> disable(=1)/enable(=0) luma initial horizontal low pass filter
	// reg 0xC8: DIS_FFILT bit[6] -> disable(=1)/enable(=0) standard flicker filter
	// reg 0xC8: F_SELC bit[3-5] -> chroma standard flicker filter
	// reg 0xC8: F_SELY bit[0-2] -> luma standard flicker filter

	if (Param == 0) {
		ULONG Value = 0;
		HalReadSMBusValue(CONEXANT_READ_ADDR, 0xC8, FALSE, &Value);
		Value |= 0x40; // disable standard filter
		HalWriteSMBusValue(CONEXANT_WRITE_ADDR, 0xC8, FALSE, Value);
	}
	else {
		ULONG Level, Value = 0;
		if (Param == 1) {
			Level = 1; // selects lv 2
		}
		else if (Param == 2) {
			Level = 2; // selects lv 3
		}
		else if (Param == 3) {
			Level = 3; // selects lv 4
		}
		else {
			Level = 0; // selects lv 5 (max)
		}

		HalReadSMBusValue(CONEXANT_READ_ADDR, 0xC8, FALSE, &Value);
		Value &= 0x80; // preserve DIS_YLPF and clear the rest
		Value |= (Level | (Level << 3)); // set level for chroma and luma
		HalWriteSMBusValue(CONEXANT_WRITE_ADDR, 0xC8, FALSE, Value);
		HalWriteSMBusValue(CONEXANT_WRITE_ADDR, 0x34, FALSE, Param == 5 ? 0x80 : 0x00); // also enable the adaptive filter if we have set the standard filter at max level
	}
}

static VOID AvpSetLumaFilter(ULONG Param)
{
	// This function sets the luma post-flicker filter/scaler horizontal low pass filter used by the video encoder. We only support the conexant encoder here
	// "Param" specifies the luma filter level to use. 0=disable, 1=enable
	// reg 0x96: CLPF bit[6-7] -> bypass(=0) chroma post-flicker filter/scaler horizontal low pass filter
	// reg 0x96: YLPF bit[4-5] -> bypass(=0)/LPF1 setting(=1) luma post-flicker filter/scaler horizontal low pass filter

	ULONG Value = 0;
	HalReadSMBusValue(CONEXANT_READ_ADDR, 0x96, FALSE, &Value);
	Value &= 0x0F; // bypass chroma filter
	if (Param) {
		Value |= 0x10; // enable LPF1 setting
	}
	HalWriteSMBusValue(CONEXANT_WRITE_ADDR, 0x96, FALSE, Value);
}

extern "C" VOID XBOXAPI AvSendTVEncoderOption
(
	PVOID RegisterBase,
	ULONG Option,
	ULONG Param,
	ULONG *Result
)
{
	switch (Option)
	{
	case AV_QUERY_AV_CAPABILITIES:
		*Result = AvpQueryAvCapabilities();
		break;

	case AV_OPTION_FLICKER_FILTER:
		if (xk_av_encoder() == AvEncoder::Conexant) {
			AvpSetFlickerFilter(Param);
		}
		break;

	case AV_OPTION_ENABLE_LUMA_FILTER:
		if (xk_av_encoder() == AvEncoder::Conexant) {
			AvpSetLumaFilter(Param);
		}
		break;

	case AV_QUERY_ENCODER_TYPE:
		*Result = 0; // the Conexant's tables: D3D asks this to pick its mode table
		break;

	case AV_QUERY_MODE_TABLE_VERSION:
		*Result = 1;
		break;

	case AV_OPTION_WIDESCREEN:
		// D3D passes the user's widescreen setting (AV_FLAGS_WIDESCREEN):
		// widescreen signalling on SD outputs (av_encoder.cpp)
		xk_av_encoder_set_widescreen(xk_av_encoder(), Param != 0);
		break;

	case AV_OPTION_MACROVISION_MODE:
	case AV_OPTION_BLANK_SCREEN:
	case AV_OPTION_ZERO_MODE:
	case AV_OPTION_GUESS_FIELD:
	case AV_OPTION_CGMS:
	default:
		// Not done: these leave the encoder as it is
		break;
	}
}
XK_EXPORT(AvSendTVEncoderOption);
XK_EXPORT(AvSendTVEncoderOption);
