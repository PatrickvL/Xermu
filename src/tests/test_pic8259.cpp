// test_pic8259.cpp — the dual 8259A PIC (src/chip/io/i8259.hpp): edge against
// level triggering (ELCR), a level line held across INTA and EOI, ICW1
// re-initialisation with a line held, fully nested priorities, the cascade
// and the ELCR registers at 0x4D0/0x4D1.
#include "chip/io/i8259.hpp"

#include <cstdio>

using namespace chip;

static int g_failures = 0;
#define CHECK(cond) do { if (!(cond)) { printf("  FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++g_failures; } } while (0)

// The kernels' initialisation: ICW1-4, vectors 0x30 and 0x38, everything
// unmasked.
static void init(PicPair& p) {
    pic_master_write(0x20, 0x11, 1, &p);
    pic_master_write(0x21, 0x30, 1, &p);
    pic_master_write(0x21, 0x04, 1, &p);
    pic_master_write(0x21, 0x01, 1, &p);
    pic_slave_write(0xA0, 0x11, 1, &p);
    pic_slave_write(0xA1, 0x38, 1, &p);
    pic_slave_write(0xA1, 0x02, 1, &p);
    pic_slave_write(0xA1, 0x01, 1, &p);
    pic_master_write(0x21, 0x00, 1, &p);
    pic_slave_write(0xA1, 0x00, 1, &p);
}
static void eoi_master(PicPair& p) { pic_master_write(0x20, 0x20, 1, &p); }
static void eoi_slave(PicPair& p) { pic_slave_write(0xA0, 0x20, 1, &p); }

static void edge_line_held_across_inta() {
    PicPair p;
    init(p);
    p.raise_irq(3);                       // edge (ELCR 0)
    CHECK(pic_irq_check(&p));
    CHECK(pic_irq_ack(&p) == 0x33);
    eoi_master(p);
    CHECK(!pic_irq_check(&p));            // consumed: held high, no new edge
    p.raise_irq(3);                       // the device signals again
    CHECK(pic_irq_check(&p));
    CHECK(pic_irq_ack(&p) == 0x33);
    eoi_master(p);
    p.lower_irq(3);
    CHECK(!pic_irq_check(&p));
}

static void level_line_held_across_inta() {
    PicPair p;
    init(p);
    elcr_io_write(0x4D0, 0x08, 1, &p);    // IRQ 3 level triggered
    CHECK(elcr_io_read(0x4D0, 1, &p) == 0x08);
    p.raise_irq(3);
    CHECK(pic_irq_ack(&p) == 0x33);
    CHECK(!pic_irq_check(&p));            // in service: not again before the EOI
    CHECK(pic_master_read(0x20, 1, &p) & 0x08);   // IRR keeps the held line
    eoi_master(p);
    CHECK(pic_irq_check(&p));             // still asserted: interrupts again
    CHECK(pic_irq_ack(&p) == 0x33);
    p.lower_irq(3);                       // the ISR acknowledged the device
    eoi_master(p);
    CHECK(!pic_irq_check(&p));
    // Lowered before INTA: the request is withdrawn.
    p.raise_irq(3);
    p.lower_irq(3);
    CHECK(!pic_irq_check(&p));
}

static void level_line_on_the_slave() {
    PicPair p;
    init(p);
    elcr_io_write(0x4D1, 0x02, 1, &p);    // IRQ 9 level triggered
    CHECK(elcr_io_read(0x4D1, 1, &p) == 0x02);
    p.raise_irq(9);
    CHECK(pic_irq_ack(&p) == 0x39);
    eoi_slave(p);
    eoi_master(p);
    CHECK(pic_irq_check(&p));             // held: through the cascade again
    CHECK(pic_irq_ack(&p) == 0x39);
    p.lower_irq(9);
    eoi_slave(p);
    eoi_master(p);
    CHECK(!pic_irq_check(&p));
}

static void icw1_reinit_keeps_held_level_lines() {
    PicPair p;
    init(p);
    elcr_io_write(0x4D0, 0x18, 1, &p);    // IRQ 3 and 4 level
    p.raise_irq(3);                       // held
    p.raise_irq(5);                       // edge, latched
    init(p);                              // ICW1 again
    CHECK(elcr_io_read(0x4D0, 1, &p) == 0x18);   // ICW1 leaves ELCR alone
    CHECK(pic_irq_check(&p));
    CHECK(pic_irq_ack(&p) == 0x33);       // the held level line requests
    eoi_master(p);
    p.lower_irq(3);
    CHECK(!pic_irq_check(&p));            // the edge latch was cleared
}

static void elcr_masks() {
    PicPair p;
    elcr_io_write(0x4D0, 0xFF, 1, &p);
    elcr_io_write(0x4D1, 0xFF, 1, &p);
    CHECK(elcr_io_read(0x4D0, 1, &p) == 0xFA);   // IRQ 0 and 2 edge only
    CHECK(elcr_io_read(0x4D1, 1, &p) == 0xDE);   // IRQ 8 and 13 edge only
}

static void fully_nested_priorities() {
    PicPair p;
    init(p);
    p.raise_irq(4);
    CHECK(pic_irq_ack(&p) == 0x34);
    p.raise_irq(5);                       // lower priority: waits for the EOI
    CHECK(!pic_irq_check(&p));
    p.raise_irq(3);                       // higher priority: nests
    CHECK(pic_irq_ack(&p) == 0x33);
    eoi_master(p);                        // non-specific: IRQ 3
    CHECK(!pic_irq_check(&p));            // 4 still in service
    eoi_master(p);
    CHECK(pic_irq_ack(&p) == 0x35);
    eoi_master(p);
    CHECK(!pic_irq_check(&p));
    // A slave line in service holds off lower master lines (IR2 in service).
    p.raise_irq(10);
    CHECK(pic_irq_ack(&p) == 0x3A);
    p.raise_irq(6);
    CHECK(!pic_irq_check(&p));
    eoi_slave(p);
    eoi_master(p);
    CHECK(pic_irq_ack(&p) == 0x36);
}

static void masked_and_spurious() {
    PicPair p;
    init(p);
    pic_slave_write(0xA1, 0x04, 1, &p);   // mask IRQ 10
    p.raise_irq(10);
    CHECK(!pic_irq_check(&p));
    CHECK(pic_irq_ack(&p) == 0x37);       // nothing pending: IR7, spurious
    pic_slave_write(0xA1, 0x00, 1, &p);
    CHECK(pic_irq_check(&p));
    CHECK(pic_irq_ack(&p) == 0x3A);
}

int main() {
    edge_line_held_across_inta();
    level_line_held_across_inta();
    level_line_on_the_slave();
    icw1_reinit_keeps_held_level_lines();
    elcr_masks();
    fully_nested_priorities();
    masked_and_spurious();
    printf("%s\n", g_failures ? "FAIL" : "PASS");
    return g_failures ? 1 : 0;
}
