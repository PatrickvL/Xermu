#pragma once
// chip_link.hpp — what a chip model is given by the machine it sits in,
// instead of other chips' types or the machine's constants
// (doc/design/chip-catalog.md):
//   - IrqLine: an interrupt line the chip raises and lowers;
//   - ChipInfo: the chip's identity, for the cold side (lists, debuggers).
// A chip's own clock rate is a constant of the chip; the machine's time
// reaches it as a `Clock` policy (a template parameter: inline, no call)
// with `explicit operator bool()` (attached) and `uint64_t cycles(uint64_t
// hz)` (the machine's current time in cycles of an `hz` clock).
#include <cstdint>

namespace xbox {

// An interrupt line: the machine's interrupt controller input `line`.  An
// unconnected line (no function) does nothing.
struct IrqLine {
    void (*fn)(void* user, unsigned line, bool level) = nullptr;
    void* user = nullptr;
    unsigned line = 0;

    explicit operator bool() const { return fn != nullptr; }
    void set(bool level) const { if (fn) fn(user, line, level); }
    void raise() const { set(true); }
    void lower() const { set(false); }
};

// A chip's identity (as cermu's ChipInfo).
struct ChipInfo {
    const char* part_number;    // "8259A"
    const char* manufacturer;   // "Intel"
    const char* display_name;   // "Intel 8259A PIC"
};

} // namespace xbox
