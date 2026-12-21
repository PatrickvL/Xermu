// SPDX-License-Identifier: GPL-2.0-or-later
//
// Hardware abstraction: the 8259A PIC pair, the 8254 PIT, PCI configuration
// space, and returning to firmware.  Real registers only.
#include "kernel.h"

#include <xboxkrnl/pci_boot.hpp>

namespace {

constexpr USHORT PIC1_CMD = 0x20, PIC1_DATA = 0x21, PIC2_CMD = 0xA0, PIC2_DATA = 0xA1;
constexpr USHORT PIT_CH0 = 0x40, PIT_CMD = 0x43;
constexpr USHORT PCI_ADDR = 0xCF8, PCI_DATA = 0xCFC;

// The Xbox PIT input clock is 1.125 MHz, about 6% below a PC's 1.193 MHz:
// 1125 counts are one millisecond.
constexpr USHORT PIT_COUNT_1MS = 1125;

UCHAR g_mask1 = 0xFB, g_mask2 = 0xFF;   // all masked but the cascade line

void pci_write32(ULONG bus, ULONG dev, ULONG fn, ULONG reg, ULONG v) {
    outl(PCI_ADDR, 0x80000000u | (bus << 16) | (dev << 11) | (fn << 8) | (reg & 0xFC));
    outl(PCI_DATA, v);
}

}  // namespace

void xk_hal_init() {
    // ICW1-4: edge triggered, cascaded, vectors 0x30 and 0x38, 8086 mode.
    outb(PIC1_CMD, 0x11);
    outb(PIC2_CMD, 0x11);
    outb(PIC1_DATA, XK_IRQ_VECTOR_BASE);
    outb(PIC2_DATA, XK_IRQ_VECTOR_BASE + 8);
    outb(PIC1_DATA, 0x04);   // slave on IRQ 2
    outb(PIC2_DATA, 0x02);   // cascade identity
    outb(PIC1_DATA, 0x01);
    outb(PIC2_DATA, 0x01);
    outb(PIC1_DATA, g_mask1);
    outb(PIC2_DATA, g_mask2);

    // PIT channel 0: rate generator (mode 2), 1 ms period.
    outb(PIT_CMD, 0x34);
    outb(PIT_CH0, PIT_COUNT_1MS & 0xFF);
    outb(PIT_CH0, PIT_COUNT_1MS >> 8);

    // The NV2A's AGP command as the stock boot programs it (pci_boot.hpp).
    pci_write32(1, 0, 0, xboxkrnl::NV2A_AGP_COMMAND, xboxkrnl::NV2A_AGP_COMMAND_BOOT);
}

void xk_pic_unmask(ULONG irq) {
    if (irq < 8) {
        g_mask1 &= (UCHAR)~(1u << irq);
        outb(PIC1_DATA, g_mask1);
    } else if (irq < 16) {
        g_mask2 &= (UCHAR)~(1u << (irq - 8));
        outb(PIC2_DATA, g_mask2);
    }
}

void xk_pic_eoi(ULONG irq) {
    if (irq >= 8) outb(PIC2_CMD, 0x60 | (irq - 8));   // specific EOI
    outb(PIC1_CMD, 0x60 | (irq >= 8 ? 2 : irq));
}

ULONG xk_pci_read32(ULONG bus, ULONG dev, ULONG fn, ULONG reg) {
    outl(PCI_ADDR, 0x80000000u | (bus << 16) | (dev << 11) | (fn << 8) | (reg & 0xFC));
    return inl(PCI_DATA);
}

void xk_pci_log_devices() {
    for (ULONG bus = 0; bus < 2; ++bus)
        for (ULONG dev = 0; dev < 32; ++dev)
            for (ULONG fn = 0; fn < 8; ++fn) {
                ULONG id = xk_pci_read32(bus, dev, fn, 0);
                if (id == 0xFFFFFFFF || id == 0) {
                    if (fn == 0) break;
                    continue;
                }
                ULONG cls = xk_pci_read32(bus, dev, fn, 8);
                xk_printf("[hal] pci %u:%02u.%u %04x:%04x class %06x\n", bus, dev, fn, id & 0xFFFF, id >> 16,
                          cls >> 8);
                if (fn == 0 && !(xk_pci_read32(bus, dev, 0, 0x0C) & 0x00800000)) break;   // single function
            }
}

// ---- Exports ------------------------------------------------------------------

// HalReadWritePCISpace(Bus, Slot, Register, Buffer, Length, WritePCISpace)
extern "C" VOID XBOXAPI HalReadWritePCISpace(ULONG bus, ULONG slot, ULONG reg, void* buffer, ULONG length,
                                              BOOLEAN write) {
    // Slot: device in bits 0-4, function in bits 5-7.
    ULONG dev = slot & 0x1F, fn = (slot >> 5) & 7;
    auto* p = static_cast<UCHAR*>(buffer);
    ULONG flags = xk_save_flags_cli();
    for (ULONG i = 0; i < length; ++i) {
        ULONG r = reg + i, shift = (r & 3) * 8;
        ULONG v = xk_pci_read32(bus, dev, fn, r);
        if (write) {
            v = (v & ~(0xFFu << shift)) | ((ULONG)p[i] << shift);
            pci_write32(bus, dev, fn, r, v);
        } else {
            p[i] = (UCHAR)(v >> shift);
        }
    }
    xk_restore_flags(flags);
}
XK_EXPORT(HalReadWritePCISpace);

extern "C" NTSTATUS XBOXAPI HalWriteSMBusValue(UCHAR address, UCHAR command, BOOLEAN write_word, ULONG value);

// HalReturnToFirmware(Routine): 0 halt, 1 reboot, 2 quick reboot, 3 hard
// reboot, 4 fatal error.  A quick reboot restarts the kernel in place
// (reboot.cpp).  A reboot runs the shutdown notifications and asks the SMC
// to reset the console (command 0x02, value 0x01: reset); the CPU then
// waits for the reset.  The others report and stop.
extern "C" VOID XBOXAPI HalReturnToFirmware(ULONG routine) {
    if (routine == 2) xk_quick_reboot();
    if (routine == 1) {
        xk_begin_shutdown();
        xk_run_shutdown_notifications();
        xk_printf("[hal] HalReturnToFirmware(1): reset through the SMC\n");
        HalWriteSMBusValue(0x20, 0x02, 0, 0x01);
    } else if (routine == 0) {
        // Halt: the notifications, then the SMC powers the console off.
        xk_begin_shutdown();
        xk_run_shutdown_notifications();
        xk_printf("[hal] HalReturnToFirmware(0): power off through the SMC\n");
        HalWriteSMBusValue(0x20, 0x02, 0, 0x80);
    } else {
        xk_printf("[hal] HalReturnToFirmware(%u): halting\n", routine);
    }
    xk_halt_forever();
}
XK_EXPORT(HalReturnToFirmware);
