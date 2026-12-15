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

// Ported from nboxkrnl src/rtl/rtl.cpp @ b624049 (RtlWalkFrameChain, from
// Cxbx-Reloaded and ReactOS); see oxkrnl/NOTICE.  The __try/__except around
// the walk is gone (no compiler SEH here): the walk stays inside the thread's
// stack, so it reads only mapped memory.
//
// A frame whose saved frame pointer does not lead further up the stack ends
// the walk without its return address being taken (ReactOS takes that last
// one).  The outermost frame of a thread, whose saved EBP is the 0 the
// thread starts with (xk_call_thread_routine), is thus left out: a console's
// walk stops in the title's outermost function, as the hardware log of the
// suite's RtlWalkFrameChain test shows (xbox_kernel_test_suite pull request
// 75: 10 frames, the last a return into the title's thread start routine,
// none into the kernel).

#include "ke.h"

extern "C" ULONG XBOXAPI RtlWalkFrameChain
(
	PVOID *Callers,
	ULONG Count,
	ULONG Flags
)
{
	(void)Flags;

	// Note that this works even if there is a KTRAP_FRAME in the stack. This, because the exception handler sets ebp to the frame itself,
	// and its first two members are DbgEbp and DbgEip, the old values of ebp and eip of the caller
	// This function's own frame (the file is built with frame pointers;
	// without its frame the walk started one frame too high)
	ULONG Stack = (ULONG)__builtin_frame_address(0);

	/* Get the actual stack limits */
	XkThread *Thread = KeGetCurrentThread();

	/* Start with defaults */
	ULONG StackBegin = Thread->StackLimit; // base stack address
	ULONG StackEnd = Thread->StackBase; // highest stack address

	/* Check if EBP is inside the stack */
	if ((StackBegin <= Stack) && (Stack <= StackEnd)) {
		/* Then make the stack start at EBP */
		StackBegin = Stack;
	}
	else {
		/* We're somewhere else entirely... use EBP for safety */
		StackBegin = Stack;
		StackEnd = StackBegin & ~0xFFFu;   // ROUND_DOWN_4K: no frames
	}

	ULONG i = 0;
	/* Loop the frames */
	for (i = 0; i < Count; i++) {
		/*
		 * Leave if we're past the stack,
		 * if we're before the stack,
		 * or if we've reached ourselves.
		 */
		if ((Stack >= StackEnd) ||
			(!i ? (Stack < StackBegin) : (Stack <= StackBegin)) ||
			((StackEnd - Stack) < (2 * sizeof(ULONG))))
		{
			/* We're done or hit a bad address */
			break;
		}

		/* Get new stack and EIP */
		ULONG NewStack = *(ULONG *)Stack;
		ULONG Eip = *(ULONG *)(Stack + sizeof(ULONG));

		/* Check if Eip is not in the forbidden 64 KiB block */
		if (Eip < 0x10000) {
			break;
		}

		/* The new pointer must be above the old one and below the end */
		if (!((Stack < NewStack) && (NewStack < StackEnd))) {
			break;
		}

		/* Also make sure that the EIP isn't a stack address */
		if ((StackBegin < Eip) && (Eip < StackEnd)) {
			break;
		}

		/* Save this frame */
		Callers[i] = reinterpret_cast<PVOID>(Eip);

		/* Move to the next stack */
		Stack = NewStack;
	}

	return i;
}
XK_EXPORT(RtlWalkFrameChain);
