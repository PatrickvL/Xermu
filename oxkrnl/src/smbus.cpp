// SPDX-License-Identifier: GPL-2.0-or-later
//
// SMBus host controller (MCPX, I/O 0xC000) and what hangs off it: the
// EEPROM (0x54), the SMC (0x10), the video encoder.  Transactions are
// polled; one at a time behind a mutant-free lock (raised IRQL), as they
// are short.
//
// ExQueryNonVolatileSetting reads the EEPROM copy taken at boot: the user
// section (0x60-0xBF) and the factory section (0x30-0x5F).  The game
// region and the hard disk key live in the security section (0x00-0x2F),
// decrypted at boot with the EEPROM key the 2BL passed (XboxEEPROMKey):
// the RC4 key is HMAC-SHA1(EEPROM key, stored hash), and the stored hash
// is HMAC-SHA1(EEPROM key, decrypted confounder, HDD key and region).
// Without the key, or when the hash does not verify, the game region is
// North America and XboxHDKey stays zero.
#include "ke.h"
#include "ps.h"

extern "C" ULONG HalBootSMCVideoMode;
extern "C" NTSTATUS XBOXAPI HalInitiateShutdown();
VOID AtapiNoteMediaChange();   // io/atapi.cpp

extern "C" UCHAR XboxEEPROMKey[16];
extern "C" UCHAR XboxHDKey[16];

namespace {

constexpr USHORT SMB_STATUS = 0xC000, SMB_CONTROL = 0xC002, SMB_ADDRESS = 0xC004, SMB_DATA = 0xC006,
                 SMB_COMMAND = 0xC008;
constexpr UCHAR ST_DONE = 0x10, ST_ERRORS = 0x0F & ~0x08;   // collision, protocol, timeout... (bit 3: busy)
constexpr UCHAR CT_BYTE = 0x02, CT_WORD = 0x03, CT_START = 0x08;
constexpr UCHAR EEPROM_ADDRESS = 0x54;

UCHAR g_eeprom[256];
bool g_eeprom_valid;
ULONG g_game_region = 1;   // North America unless the security section says otherwise

extern "C" VOID XBOXAPI KeStallExecutionProcessor(ULONG microseconds);

NTSTATUS transact(UCHAR address, UCHAR command, bool word, bool write, ULONG* value) {
    ULONG flags = xk_save_flags_cli();
    outb(SMB_STATUS, 0xFF);   // clear
    outb(SMB_ADDRESS, (UCHAR)((address << 1) | (write ? 0 : 1)));
    outb(SMB_COMMAND, command);
    if (write) outw(SMB_DATA, (USHORT)*value);
    outb(SMB_CONTROL, (UCHAR)((word ? CT_WORD : CT_BYTE) | CT_START));
    UCHAR st = 0;
    for (int i = 0; i < 1000000; ++i) {
        st = inb(SMB_STATUS);
        if (st & (ST_DONE | ST_ERRORS)) break;
    }
    NTSTATUS s = X_STATUS_SUCCESS;
    if (!(st & ST_DONE) || (st & ST_ERRORS)) s = (NTSTATUS)0xC0000185;   // STATUS_IO_DEVICE_ERROR
    else if (!write) *value = word ? inw(SMB_DATA) : inb(SMB_DATA);
    outb(SMB_STATUS, st);
    xk_restore_flags(flags);
    return s;
}

ULONG rd32(ULONG off) {
    ULONG v;
    memcpy(&v, g_eeprom + off, 4);
    return v;
}

// The security section: hash [20], then RC4: confounder [8], HDD key [16],
// game region [4].
bool decrypt_security() {
    bool have_key = false;
    for (ULONG i = 0; i < 16; ++i) have_key |= XboxEEPROMKey[i] != 0;
    if (!have_key) return false;
    UCHAR seed[20], secure[0x1C], check[20];
    XcHMAC(XboxEEPROMKey, 16, g_eeprom, 20, nullptr, 0, seed);
    memcpy(secure, g_eeprom + 0x14, sizeof secure);
    UCHAR rc4[258];
    XcRC4Key(rc4, sizeof seed, seed);
    XcRC4Crypt(rc4, sizeof secure, secure);
    XcHMAC(XboxEEPROMKey, 16, secure, sizeof secure, nullptr, 0, check);
    bool ok = memcmp(check, g_eeprom, 20) == 0;
    if (ok) {
        memcpy(XboxHDKey, secure + 8, 16);
        memcpy(&g_game_region, secure + 24, 4);
    }
    memset(seed, 0, sizeof seed);
    memset(secure, 0, sizeof secure);
    memset(rc4, 0, sizeof rc4);
    return ok;
}

}  // namespace

void xk_smbus_init() {
    g_eeprom_valid = true;
    for (ULONG i = 0; i < 256; ++i) {
        ULONG v = 0;
        if (!XK_NT_SUCCESS(transact(EEPROM_ADDRESS, (UCHAR)i, false, false, &v))) {
            g_eeprom_valid = false;
            break;
        }
        g_eeprom[i] = (UCHAR)v;
    }
    if (g_eeprom_valid) {
        char serial[13] = {};
        memcpy(serial, g_eeprom + 0x34, 12);
        xk_printf("[hal] EEPROM read: serial %s, video standard %08x, language %u\n", serial, rd32(0x58), rd32(0x90));
        if (decrypt_security())
            xk_printf("[hal] EEPROM security section decrypted: game region %08x\n", g_game_region);
        else
            xk_printf("[hal] EEPROM security section not decrypted (no or another EEPROM key): game region North America\n");
    }
    else
        xk_printf("[hal] EEPROM not readable; defaults\n");
}

// ---- Exports ------------------------------------------------------------------

extern "C" NTSTATUS XBOXAPI HalReadSMBusValue(UCHAR address, UCHAR command, BOOLEAN read_word, ULONG* value) {
    // Callers pass the 8-bit address (read bit set).
    return transact((UCHAR)(address >> 1), command, read_word, false, value);
}
XK_EXPORT(HalReadSMBusValue);

extern "C" NTSTATUS XBOXAPI HalWriteSMBusValue(UCHAR address, UCHAR command, BOOLEAN write_word, ULONG value) {
    return transact((UCHAR)(address >> 1), command, write_word, true, &value);
}
XK_EXPORT(HalWriteSMBusValue);

// ---- SMC events ---------------------------------------------------------------
//
// The SMC reports button presses, tray movements and A/V pack changes on
// EXTSMI#: GPE0_STS bit 1 in the ACPI block, which raises the SCI on IRQ 12
// until written back.  The ISR acknowledges it and queues a DPC; the DPC
// reads INTERRUPT_REASON (0x11, which clears it) and acts, as nboxkrnl's
// HalpSciIsr / HalpSciDpcRoutine and Xbox Linux's xbox-extsmi do:
//   0x20 eject button: open the tray if it is closed, else close it (TRAY_EJECT);
//   0x04 tray opening, 0x02 tray closed, 0x40 tray closing: count a change and
//        read TRAY_STATE afresh next time;
//   0x01 power button: HalInitiateShutdown (on a thread of its own, not in the DPC);
//   0x08 / 0x10 A/V pack plugged in / unplugged: read AV_PACK again.
namespace {

constexpr UCHAR SMC = 0x10;
constexpr UCHAR SMC_TRAY_STATE = 0x03, SMC_AV_PACK = 0x04, SMC_TRAY_EJECT = 0x0C, SMC_INTERRUPT_REASON = 0x11,
                SMC_INTERRUPT_ENABLE = 0x1A;
constexpr ULONG TRAY_OPEN = 0x10, TRAY_NO_MEDIA = 0x40, TRAY_MEDIA = 0x60;
constexpr USHORT ACPI_PM1_CNT = 0x8004, ACPI_GPE0_STS = 0x8020, ACPI_GPE0_EN = 0x8022, ACPI_GLOBAL_SMI_CNT = 0x8028;
constexpr USHORT SCI_EN = 0x0001, GPE0_EXTSMI = 0x0002, GLOBAL_SMI_EN = 0x0001;

KDPC g_sci_dpc;
KEVENT g_power_event;
ULONG g_tray_state = ~0u;   // ~0: read TRAY_STATE next time
ULONG g_tray_changes;
ULONG g_av_pack = ~0u;      // the SMC's AV_PACK now; ~0: not read yet

ULONG read_tray() {
    ULONG v = 0;
    if (!XK_NT_SUCCESS(transact(SMC, SMC_TRAY_STATE, false, false, &v))) return ~0u;
    v &= 0x70;
    return v == TRAY_NO_MEDIA || v == TRAY_MEDIA ? v : TRAY_OPEN;
}

void sci_isr() {
    outw(ACPI_GPE0_STS, GPE0_EXTSMI);   // dismiss
    KeInsertQueueDpc(&g_sci_dpc, nullptr, nullptr);
}

VOID XBOXAPI sci_dpc(KDPC*, void*, void*, void*) {
    ULONG reason = 0;
    if (!XK_NT_SUCCESS(transact(SMC, SMC_INTERRUPT_REASON, false, false, &reason))) return;
    if (reason & 0x20) {   // eject button
        const ULONG tray = read_tray();
        ULONG eject = tray == TRAY_NO_MEDIA || tray == TRAY_MEDIA ? 0 : 1;
        transact(SMC, SMC_TRAY_EJECT, false, true, &eject);
    }
    if (reason & (0x04 | 0x02 | 0x40)) {   // the tray moved
        ++g_tray_changes;
        g_tray_state = ~0u;
        AtapiNoteMediaChange();   // a mounted disc volume is no longer the disc in the drive
    }
    if (reason & (0x08 | 0x10)) {   // A/V pack plugged in or unplugged
        ULONG v = 0;
        if (XK_NT_SUCCESS(transact(SMC, SMC_AV_PACK, false, false, &v))) g_av_pack = v & 0xFF;
    }
    if (reason & 0x01) KeSetEvent(&g_power_event, 0, false);   // power button
}

VOID XBOXAPI power_thread(void*, void*) {
    KeWaitForSingleObject(&g_power_event, 0 /*Executive*/, 0 /*KernelMode*/, false, nullptr);
    xk_printf("[hal] power button: shutting down\n");
    HalInitiateShutdown();
}

}  // namespace

// Once the scheduler runs: the SMC's events on, IRQ 12 taken.
void xk_smc_start() {
    KeInitializeDpc(&g_sci_dpc, (void*)sci_dpc, nullptr);
    KeInitializeEvent(&g_power_event, xboxkrnl::object_type::EVENT_SYNCHRONIZATION, false);
    xk_create_thread(nullptr, 0, 0x2000, 0, nullptr, reinterpret_cast<void*>(power_thread), nullptr, false, nullptr,
                     nullptr);
    xk_set_irq_handler(12, sci_isr, 0);
    // The SMI routed to the SCI, EXTSMI and SMIs enabled (nboxkrnl's HalpInitACPI).
    outw(ACPI_PM1_CNT, (USHORT)(inw(ACPI_PM1_CNT) | SCI_EN));
    outw(ACPI_GPE0_EN, (USHORT)(inw(ACPI_GPE0_EN) | GPE0_EXTSMI));
    outw(ACPI_GLOBAL_SMI_CNT, (USHORT)(inw(ACPI_GLOBAL_SMI_CNT) | GLOBAL_SMI_EN));
    ULONG one = 1;
    transact(SMC, SMC_INTERRUPT_ENABLE, false, true, &one);
}

// The A/V pack connected now (the SMC's AV_PACK); HalBootSMCVideoMode keeps
// the one present at boot.
ULONG xk_current_av_pack() {
    if (g_av_pack == ~0u) {
        ULONG v = 0;
        if (!XK_NT_SUCCESS(transact(SMC, SMC_AV_PACK, false, false, &v))) return HalBootSMCVideoMode;
        g_av_pack = v & 0xFF;
    }
    return g_av_pack;
}

// State: TRAY_OPEN, TRAY_NO_MEDIA or TRAY_MEDIA; Count: how often the tray
// moved since boot.
extern "C" NTSTATUS XBOXAPI HalReadSMCTrayState(ULONG* state, ULONG* count) {
    KIRQL old = xk_raise_irql(DISPATCH_LEVEL);
    ULONG tray = g_tray_state, changes = g_tray_changes;
    xk_lower_irql(old);
    NTSTATUS s = X_STATUS_SUCCESS;
    if (tray == ~0u) {
        tray = read_tray();
        if (tray == ~0u) {
            s = (NTSTATUS)0xC0000185;   // STATUS_IO_DEVICE_ERROR
            tray = TRAY_OPEN;
        } else {
            old = xk_raise_irql(DISPATCH_LEVEL);
            if (changes == g_tray_changes) g_tray_state = tray;
            xk_lower_irql(old);
        }
    }
    if (state) *state = tray;
    if (count) *count = changes;
    return s;
}
XK_EXPORT(HalReadSMCTrayState);

extern "C" NTSTATUS XBOXAPI HalWriteSMCScratchRegister(ULONG value) {
    return transact(0x10, 0x0E, false, true, &value);
}
XK_EXPORT(HalWriteSMCScratchRegister);

// The EEPROM section checksum: the 32-bit words summed with their carries
// folded back in, inverted (the user section's, at 0x60, covers 0x64-0xBF).
ULONG xk_eeprom_checksum(const UCHAR* data, ULONG length) {
    ULONGLONG sum = 0;
    for (ULONG i = 0; i + 4 <= length; i += 4) {
        ULONG v;
        memcpy(&v, data + i, 4);
        sum += v;
    }
    const ULONG low = (ULONG)sum;
    ULONG s = (ULONG)(sum >> 32) + low;
    if (s < low) ++s;   // the fold's own carry back in (add, adc 0)
    return ~s;
}

namespace {
constexpr ULONG FACTORY = 0x30, USER = 0x60, SECTION = 0x30, USER_SIZE = 0x60;
constexpr ULONG XC_MAX_OS = 0xFF, XC_SERIAL = 0x100, XC_GAME_REGION = 0x104, XC_FACTORY_SECTION = 0x1FF,
                XC_ENCRYPTED_SECTION = 0xFFFE, XC_MAX_ALL = 0xFFFF;
// XC index -> offset in the user section (names and dates are 4 bytes).
constexpr UCHAR USER_OFF[0x13] = {0x04, 0x08, 0x18, 0x28, 0x0C, 0x1C, 0x2C, 0x30, 0x34, 0x38,
                                  0x3C, 0x40, 0x44, 0x48, 0x4C, 0x50, 0x54, 0x58, 0x5C};
bool user_index(ULONG index) { return index < 0x13 || index == XC_MAX_OS; }
bool factory_index(ULONG index) { return (index >= XC_SERIAL && index < XC_GAME_REGION) || index == XC_FACTORY_SECTION; }
// A section's stored checksum matches its contents (the copy taken at boot,
// with the saves since; without a chip the defaults count as valid).
bool section_ok(ULONG at, ULONG size) {
    return !g_eeprom_valid || rd32(at) == xk_eeprom_checksum(g_eeprom + at + 4, size - 4);
}
}  // namespace

// ExQueryNonVolatileSetting(ValueIndex, Type*, Value, ValueLength, ResultLength*),
// as measured on the retail kernel under LLE: an index it does not know
// returns STATUS_OBJECT_NAME_NOT_FOUND, a user or factory value whose
// section checksum does not match STATUS_DEVICE_DATA_ERROR (the game region,
// the security section and the whole EEPROM are not checked), a buffer too
// small STATUS_BUFFER_TOO_SMALL; each failure writes nothing.  On success
// the rest of the buffer comes back zeroed.  0x1FF is the factory section,
// 0xFFFE the security section as stored.
extern "C" NTSTATUS XBOXAPI ExQueryNonVolatileSetting(ULONG index, ULONG* type, void* value, ULONG length,
                                                      ULONG* result_length) {
    constexpr ULONG REG_BINARY = 3, REG_DWORD = 4;
    UCHAR user[USER_SIZE] = {};
    if (g_eeprom_valid) {
        memcpy(user, g_eeprom + USER, sizeof user);
    } else {
        user[0x30] = 1;   // English
        user[0x5C] = 1;   // DVD region 1
    }
    UCHAR data[256] = {};
    ULONG size = 4, t = REG_DWORD;
    if (index < 0x13) {
        memcpy(data, user + USER_OFF[index], 4);
        if (index == 1 || index == 4) t = REG_BINARY;
    } else if (index == XC_MAX_OS) {
        memcpy(data, user, sizeof user);
        size = sizeof user;
        t = REG_BINARY;
    } else if (index == XC_SERIAL) {
        memcpy(data, g_eeprom_valid ? (const char*)g_eeprom + 0x34 : "000000000000", 12);
        size = 12;
        t = REG_BINARY;
    } else if (index == 0x101) {   // Ethernet address
        static const UCHAR mac[6] = {0x00, 0x50, 0xF2, 0x00, 0x00, 0x01};
        memcpy(data, g_eeprom_valid ? g_eeprom + 0x40 : mac, 6);
        size = 6;
        t = REG_BINARY;
    } else if (index == 0x102) {   // online key
        if (g_eeprom_valid) memcpy(data, g_eeprom + 0x48, 16);
        size = 16;
        t = REG_BINARY;
    } else if (index == 0x103) {   // AV region
        ULONG v = g_eeprom_valid ? rd32(0x58) : 0x00400100;   // NTSC-M
        memcpy(data, &v, 4);
    } else if (index == XC_GAME_REGION) {   // security section, decrypted at boot
        memcpy(data, &g_game_region, 4);
    } else if (index == XC_ENCRYPTED_SECTION || index == XC_FACTORY_SECTION || index == XC_MAX_ALL) {
        // The bytes the chip holds (XOnline hashes the whole EEPROM).
        const ULONG start = index == XC_FACTORY_SECTION ? FACTORY : 0;
        size = index == XC_MAX_ALL ? 256 : SECTION;
        if (g_eeprom_valid) memcpy(data, g_eeprom + start, size);
        t = REG_BINARY;
    } else {
        return X_STATUS_OBJECT_NAME_NOT_FOUND;
    }
    if (length < size) return X_STATUS_BUFFER_TOO_SMALL;
    if ((user_index(index) && !section_ok(USER, USER_SIZE)) || (factory_index(index) && !section_ok(FACTORY, SECTION)))
        return X_STATUS_DEVICE_DATA_ERROR;
    if (type) *type = t;
    if (result_length) *result_length = size;
    memset(value, 0, length);
    memcpy(value, data, size);
    return X_STATUS_SUCCESS;
}
XK_EXPORT(ExQueryNonVolatileSetting);

// ExSaveNonVolatileSetting, as measured on the retail kernel under LLE: a
// user value (4 bytes at most) or the user section (XC_MAX_OS, 0x60 bytes
// at most) is stored zero-padded and the user checksum recomputed; the
// whole EEPROM (XC_MAX_ALL, exactly 256 bytes) is stored as given, no
// checksum touched; a longer value is STATUS_INVALID_PARAMETER; the type is
// not checked.  Factory values, the security section and unknown indices
// return STATUS_OBJECT_NAME_NOT_FOUND.  The bytes that changed are written
// to the chip (byte writes to 0x54, command = offset).
extern "C" NTSTATUS XBOXAPI ExSaveNonVolatileSetting(ULONG index, ULONG type, const void* value, ULONG length) {
    (void)type;
    UCHAR before[256];
    memcpy(before, g_eeprom, sizeof before);
    if (index == XC_MAX_ALL) {
        if (length != sizeof g_eeprom) return X_STATUS_INVALID_PARAMETER;
        memcpy(g_eeprom, value, sizeof g_eeprom);
    } else if (user_index(index)) {
        const ULONG at = index == XC_MAX_OS ? USER : USER + USER_OFF[index];
        const ULONG field = index == XC_MAX_OS ? USER_SIZE : 4;
        if (length > field) return X_STATUS_INVALID_PARAMETER;
        memset(g_eeprom + at, 0, field);
        memcpy(g_eeprom + at, value, length);
        const ULONG sum = xk_eeprom_checksum(g_eeprom + USER + 4, USER_SIZE - 4);
        memcpy(g_eeprom + USER, &sum, 4);
    } else {
        return X_STATUS_OBJECT_NAME_NOT_FOUND;
    }
    if (!g_eeprom_valid) return X_STATUS_SUCCESS;   // no chip answered at boot: the copy only
    NTSTATUS s = X_STATUS_SUCCESS;
    ULONG last = USER;
    for (ULONG i = 0; i < sizeof before && XK_NT_SUCCESS(s); ++i) {
        if (g_eeprom[i] == before[i]) continue;
        ULONG v = g_eeprom[i];
        last = i;
        // The chip does not acknowledge during the internal write cycle of
        // the previous byte (24C02: 5 ms at most): acknowledge polling,
        // retried every 100 us for up to 10 ms.
        for (int t = 0; t < 100; ++t) {
            s = transact(EEPROM_ADDRESS, (UCHAR)i, false, true, &v);
            if (XK_NT_SUCCESS(s)) break;
            KeStallExecutionProcessor(100);
        }
    }
    // Return once the last write cycle is over (the chip acknowledges a
    // read again), so readers that follow find it ready.
    for (int t = 0; t < 100 && XK_NT_SUCCESS(s); ++t) {
        ULONG v = 0;
        if (XK_NT_SUCCESS(transact(EEPROM_ADDRESS, (UCHAR)last, false, false, &v))) break;
        KeStallExecutionProcessor(100);
    }
    return s;
}
XK_EXPORT(ExSaveNonVolatileSetting);
