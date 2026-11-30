// SPDX-License-Identifier: GPL-2.0-or-later
//
// oxkrnl - the open Xbox kernel.
//
// The IDE channel object (data export IdexChannelObject) and the channel
// ownership the ATA and ATAPI drivers take around each command.
#pragma once

#include "../ke.h"

// Owns the channel for one command: waits for the other drivers' commands
// to finish, then starts the request through the channel object's
// StartPacketRoutine.  False if that routine did not take the request (a
// title replaced it to hold the channel, as XAPI does before it reboots):
// then the channel is not owned and the command must fail.
bool IdexAcquireChannel();
// Ends the command through the channel object's StartNextPacketRoutine and
// lets the next one start.
void IdexReleaseChannel();

void IdexInitializeChannel();   // once, before the first command
