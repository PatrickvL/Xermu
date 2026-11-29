// SPDX-License-Identifier: GPL-2.0-or-later
//
// <assert.h> for ported sources.  The kernel is freestanding and built -O2
// (release), so assert() is a no-op, matching NDEBUG.  Real invariant failures
// in ported code surface through the RIP_* macros instead.
#pragma once

#define assert(e) ((void)0)
