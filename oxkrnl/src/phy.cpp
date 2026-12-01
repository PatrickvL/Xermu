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

// The network PHY (PHY 1 on the NVNet controller's MDIO bus, MMIO
// 0xFEF00000), as XNet asks the kernel about it.  Registers: MDIO address
// 0x190 ((phy << 5) | register, 0x400 write, 0x8000 busy), MDIO data 0x194
// (the nForce layout Linux's forcedeth documents).  PHY registers follow
// IEEE 802.3 clause 22.

#include "ke.h"

namespace {

constexpr ULONG NET = 0xFEF00000u, MDIO_ADDR = 0x190, MDIO_DATA = 0x194;
constexpr ULONG MDIO_INUSE = 0x8000, MDIO_WRITE = 0x0400, PHY_ADDRESS = 1;
constexpr ULONG MII_BMCR = 0, MII_BMSR = 1, MII_ANAR = 4, MII_ANLPAR = 5;
constexpr USHORT BMCR_SPEED100 = 0x2000, BMCR_AUTOEN = 0x1000, BMCR_ANRESTART = 0x0200, BMCR_FULLDUPLEX = 0x0100;
constexpr USHORT BMSR_AN_COMPLETE = 0x0020, BMSR_LINK = 0x0004;
constexpr USHORT AN_100FULL = 0x0100, AN_100HALF = 0x0080, AN_10FULL = 0x0040;
// PhyGetLinkState flags (XNET_ETHERNET_LINK_*).
constexpr ULONG LINK_ACTIVE = 0x01, LINK_100MBPS = 0x02, LINK_10MBPS = 0x04, LINK_FULL_DUPLEX = 0x08,
                LINK_HALF_DUPLEX = 0x10;

volatile ULONG& reg(ULONG off) { return *reinterpret_cast<volatile ULONG*>(NET + off); }

bool mdio_wait() {
    for (ULONG i = 0; i < 100000; ++i)
        if (!(reg(MDIO_ADDR) & MDIO_INUSE)) return true;
    return false;
}

// 0xFFFF when the bus does not answer.
USHORT mdio_read(ULONG r) {
    reg(MDIO_ADDR) = (PHY_ADDRESS << 5) | r;
    return mdio_wait() ? (USHORT)reg(MDIO_DATA) : 0xFFFF;
}

void mdio_write(ULONG r, USHORT v) {
    reg(MDIO_DATA) = v;
    reg(MDIO_ADDR) = (PHY_ADDRESS << 5) | r | MDIO_WRITE;
    mdio_wait();
}

}  // namespace

extern "C" {

// The link as the PHY reports it: active, speed and duplex from what both
// ends advertised (or the forced mode without autonegotiation); 0 without
// a link.  The link bit latches low, so the status is read twice.
ULONG XBOXAPI PhyGetLinkState(BOOLEAN /*update*/) {
    mdio_read(MII_BMSR);
    const USHORT bmsr = mdio_read(MII_BMSR);
    if (bmsr == 0xFFFF || !(bmsr & BMSR_LINK)) return 0;
    const USHORT bmcr = mdio_read(MII_BMCR);
    bool fast, full;
    if ((bmcr & BMCR_AUTOEN) && (bmsr & BMSR_AN_COMPLETE)) {
        const USHORT common = mdio_read(MII_ANAR) & mdio_read(MII_ANLPAR);
        fast = common & (AN_100FULL | AN_100HALF);
        full = fast ? (common & AN_100FULL) != 0 : (common & AN_10FULL) != 0;
    } else {
        fast = bmcr & BMCR_SPEED100;
        full = bmcr & BMCR_FULLDUPLEX;
    }
    return LINK_ACTIVE | (fast ? LINK_100MBPS : LINK_10MBPS) | (full ? LINK_FULL_DUPLEX : LINK_HALF_DUPLEX);
}
XK_EXPORT(PhyGetLinkState);

// Starts autonegotiation when forced or without a link, and returns; XNet
// then follows the link through PhyGetLinkState.  (Whether the console's
// kernel waits here for autonegotiation is not known; not waiting keeps a
// console without a cable from stalling.)
NTSTATUS XBOXAPI PhyInitialize(BOOLEAN force_reset, PVOID /*param*/) {
    if (mdio_read(MII_BMSR) == 0xFFFF) return STATUS_UNSUCCESSFUL;
    if (force_reset || !PhyGetLinkState(1)) mdio_write(MII_BMCR, mdio_read(MII_BMCR) | BMCR_AUTOEN | BMCR_ANRESTART);
    return STATUS_SUCCESS;
}
XK_EXPORT(PhyInitialize);

}  // extern "C"
