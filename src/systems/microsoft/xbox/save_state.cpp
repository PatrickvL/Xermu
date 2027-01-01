// Save states of the Xbox machine (save_state.hpp, doc/design/save-states.md).
//
// A device's state is its field list, state(ar, device), next to the
// device (i8254.hpp, i8259.hpp, mc146818.hpp; the HLE kernel's in
// bootstrap.hpp, hle_kernel.hpp, hle_fs.hpp and the headers of its
// parts); SECTIONS below lists the
// sections: 4cc, version, the field list, an optional post_load.  The file,
// the framing, versions, zstd, the key and every error message are here;
// a device adds none of them.
#include "systems/microsoft/xbox/save_state.hpp"
#include "systems/microsoft/xbox/xbox_system.hpp"
#include "systems/microsoft/xbox/hle/bootstrap.hpp"
#include "systems/microsoft/xbox/sha1.hpp"
#include "core/save_state_format.hpp"

#include <zstd.h>

#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <mutex>

namespace systems::inline microsoft::xbox {

using save_state::Hasher;
using save_state::Reader;
using save_state::SectionView;
using save_state::Writer;
using save_state::fourcc_name;
using save_state::slice;

namespace {

// ---------------------------------------------------------------------------
// File layout (all integers little-endian):
//   "XERMUSAV"  magic
//   u32         format version (FORMAT_VERSION)
//   u32         header length, then the header: version, commit (strings:
//               u32 length + bytes), timestamp, guest steps, device time
//               (u64), the key (u32 count, then name and value strings)
//   u64         body length, uncompressed
//   u64         body length, compressed; then the body (one zstd frame):
//               sections {u32 4cc id, u32 version, u64 length, bytes}
//   u8[20]      SHA-1 of everything before it
//   u32         thumbnail length, then the PNG (outside the checksum)
constexpr uint8_t MAGIC[8] = {'X', 'E', 'R', 'M', 'U', 'S', 'A', 'V'};
constexpr uint32_t FORMAT_VERSION = 1;
// A body larger than this is refused before it is allocated (256 MB of RAM
// and every device fit well within it).
constexpr uint64_t BODY_MAX = uint64_t(1) << 30;
constexpr uint32_t PAGE = 4096;

std::string hex(const uint8_t* p, size_t n) {
    static const char* d = "0123456789abcdef";
    std::string s;
    s.reserve(n * 2);
    for (size_t i = 0; i < n; ++i) { s += d[p[i] >> 4]; s += d[p[i] & 15]; }
    return s;
}
std::string sha1_hex(const uint8_t* p, size_t n) {
    sha1_detail::SHA1_CTX c;
    uint8_t dg[20];
    sha1_detail::sha1_init(&c);
    sha1_detail::sha1_update(&c, p, n);
    sha1_detail::sha1_final(&c, dg);
    return hex(dg, sizeof dg);
}
std::string u64s(uint64_t v) { return std::to_string(v); }
// A host pointer or function, for the idle check only (never in a file).
template<class P> uint64_t ptr(P p) { return uint64_t(reinterpret_cast<uintptr_t>(p)); }

// Layout guards: a field added to one of these structs fails the build
// here until it is in the struct's state() and its section's version is up.
static_assert(sizeof(chip::I8259) == 20, "I8259 changed: update state(ar, I8259&) and the PIC section version");
static_assert(sizeof(chip::I8254Channel) == 28,
              "I8254Channel changed: update state(ar, I8254Channel&) and the PIT section version");

// ---------------------------------------------------------------------------
// Event kinds (save_state_register_event_kind).
std::mutex& kinds_mutex() { static std::mutex m; return m; }
std::vector<SaveEventKind>& kinds() {
    static std::vector<SaveEventKind> k = [] {
        std::vector<SaveEventKind> v;
        // The APU's frame results (mcpx_apu.hpp apu_frame_start).
        v.push_back({save_section::id('A', 'P', 'U', 'F'), "APU frame", chip::apu_frame_commit_event,
                     [](XboxHardware& hw) -> void* { return &hw.apu; }, DeviceWorker::help_fn,
                     [](XboxHardware& hw) -> void* { return &hw.apu.worker; }});
        return v;
    }();
    return k;
}
const SaveEventKind* kind_by_fn(DeviceEventQueue::CommitFn fn) {
    std::lock_guard<std::mutex> lock(kinds_mutex());
    for (const SaveEventKind& k : kinds()) if (k.fn == fn) return &k;
    return nullptr;
}
const SaveEventKind* kind_by_id(uint32_t id) {
    std::lock_guard<std::mutex> lock(kinds_mutex());
    for (const SaveEventKind& k : kinds()) if (k.id == id) return &k;
    return nullptr;
}

// ---------------------------------------------------------------------------
// The sections.  Each is one function over the archive (Writer, Reader,
// Hasher) and the machine; the devices' own fields are their state().

struct Machine {
    Executor& exec;
    XboxHardware& hw;
    XboxSystem* hle;   // the HLE kernel's machine, or null
};

// The XboxSystem whose HLE kernel runs on `exec` (boot_hle: its interrupt
// check is run_step's, its user the system), or null.
XboxSystem* hle_of(const Executor& exec) {
    return exec.irq_check == hle_irq_check ? static_cast<XboxSystem*>(exec.irq_user) : nullptr;
}

// The guest CPU: GuestContext's architectural state (not its host and
// per-dispatch fields, which the run loop sets), and the run loop's state
// between two runs: the steps into the next device tick, the boundary work
// pending (STI shadow, guest TF; a debugger's bits are not the guest's and
// are not saved), legacy IRQs, I/O time not yet charged.
template<class Ar> void state_cpu(Ar& ar, Machine& m) {
    Executor& x = m.exec;
    GuestContext& c = x.ctx;
    ar(c.gp, c.eip, c.eflags, c.cr0, c.cr2, c.cr3, c.cr4, c.gdtr_base, c.gdtr_limit, c.idtr_base, c.idtr_limit,
       c.virtual_if, c.halted, c.irq_window, c.fs_base, c.gs_base, c.pf_error_code, c.guest_fpu, c.sysenter_cs,
       c.sysenter_esp, c.sysenter_eip, c.mtrr_physbase, c.mtrr_physmask, c.mtrr_fix64k, c.mtrr_fix16k, c.mtrr_fix4k,
       c.mtrr_def_type, c.dr, c.tr_sel, c.ldtr_sel, c.es_sel, c.cs_sel, c.ss_sel, c.ds_sel, c.fs_sel, c.gs_sel,
       c.cache_flushes, c.nm_checks, c.perfctr, c.perfevtsel, c.guest_tf, c.guest_vflags, c.pat);
    uint32_t tick = x.tick_counter;
    uint8_t flags = uint8_t(x.boundary_flags_ & ~Executor::BOUNDARY_DEBUG);
    ar.local(tick, flags);
    ar.check(!x.tick_period || tick < x.tick_period, "the tick counter is past the tick period");
    ar.check(!(flags & Executor::BOUNDARY_DEBUG), "a debugger's boundary flags are set");
    if (ar.stores()) {
        x.tick_counter = tick;
        x.boundary_flags_ = flags;
    }
    ar(x.step_after_, x.pending_irq, x.io_steps_, x.shutdown);
    // The code pages that data is written next to (note_data_write_fault):
    // the stores counted, and whether the page's traces check themselves.
    // Guest time depends on it: such traces end after every store, and the
    // run loop's checks between dispatches (the HLE scheduler's quantum)
    // then fall at other instructions.  The pages, in order.
    const uint32_t pages = uint32_t(x.data_write_faults_.size());
    auto used = [&](uint32_t p) { return x.data_write_faults_[p] || x.self_check_page_[p]; };
    uint32_t n = 0;
    if constexpr (!Ar::loading)
        for (uint32_t p = 0; p < pages; ++p) n += used(p);
    ar.local(n);
    ar.check(n <= pages, "more written code pages than RAM");
    if (!ar.ok()) return;
    if (ar.stores()) {
        std::fill(x.data_write_faults_.begin(), x.data_write_faults_.end(), uint16_t(0));
        std::fill(x.self_check_page_.begin(), x.self_check_page_.end(), uint8_t(0));
        x.self_check_pages_ = 0;
    }
    for (uint32_t i = 0, p = 0, prev = 0; i < n && ar.ok(); ++i) {
        uint32_t page = 0;
        uint16_t faults = 0;
        uint8_t self_check = 0;
        if constexpr (!Ar::loading) {
            while (!used(p)) ++p;
            page = p++;
            faults = x.data_write_faults_[page];
            self_check = x.self_check_page_[page];
        }
        ar.local(page, faults, self_check);
        ar.check(page < pages && (i == 0 || page > prev) && self_check <= 1,
                 "a written code page is out of order or past the end of RAM");
        if (!ar.ok()) break;
        prev = page;
        if (ar.stores()) {
            x.data_write_faults_[page] = faults;
            x.self_check_page_[page] = self_check;
            x.self_check_pages_ += self_check;
        }
    }
}

// RAM: its size, then the pages that are not all zero, in order.
template<class Ar> void state_ram(Ar& ar, Machine& m) {
    const uint32_t pages = m.exec.ram_size / PAGE;
    uint32_t ram = m.exec.ram_size, page = PAGE;
    std::vector<uint32_t> used;
    if constexpr (!Ar::loading) {
        static const uint8_t zero[PAGE] = {};
        for (uint32_t p = 0; p < pages; ++p)
            if (std::memcmp(m.hw.ram + size_t(p) * PAGE, zero, PAGE) != 0) used.push_back(p);
    }
    uint32_t n = uint32_t(used.size());
    ar.local(ram, page, n);
    ar.check(ram == m.exec.ram_size && page == PAGE, "RAM of " + u64s(ram) + " bytes in pages of " + u64s(page));
    ar.check(n <= pages, "more pages than RAM");
    if (!ar.ok()) return;
    if (ar.stores()) std::memset(m.hw.ram, 0, m.exec.ram_size);
    uint32_t prev = 0;
    for (uint32_t i = 0; i < n && ar.ok(); ++i) {
        uint32_t p = 0;
        if constexpr (!Ar::loading) p = used[i];
        ar.local(p);
        ar.check(p < pages && (i == 0 || p > prev), "a page is out of order or past the end of RAM");
        if (!ar.ok()) break;
        prev = p;
        ar.bytes(m.hw.ram + size_t(p) * PAGE, PAGE);
    }
}

// The device event queue: commit functions as registered kinds.
struct SavedEvent {
    uint32_t kind = 0;
    DeviceTime due = 0;
    uint64_t seq = 0, arg = 0;
};
template<class Ar> void state(Ar& ar, SavedEvent& e) { ar(e.kind, e.due, e.seq, e.arg); }

template<class Ar> void state_events(Ar& ar, Machine& m) {
    std::vector<DeviceEventQueue::Record> recs;
    uint64_t seq = 0;
    DeviceTime now = 0;
    std::vector<SavedEvent> list;
    if constexpr (!Ar::loading) {
        m.hw.events.save(recs, seq, now);
        for (const DeviceEventQueue::Record& e : recs) {   // (event_refusal checked each has a kind)
            const SaveEventKind* k = kind_by_fn(e.fn);
            list.push_back({k ? k->id : 0u, e.due, e.seq, e.arg});
        }
    }
    ar.local(seq, now, list);
    if constexpr (Ar::loading) {
        for (size_t i = 0; i < list.size() && ar.ok(); ++i) {
            const SavedEvent& s = list[i];
            const SaveEventKind* k = kind_by_id(s.kind);
            ar.check(k != nullptr, "event kind " + fourcc_name(s.kind) + " is not registered in this build");
            ar.check(!i || s.due > list[i - 1].due || (s.due == list[i - 1].due && s.seq > list[i - 1].seq),
                     "events out of order");
            ar.check(s.seq <= seq, "an event's sequence number is past the queue's");
            if (!ar.ok()) break;
            DeviceEventQueue::Record e{};
            e.due = s.due;
            e.seq = s.seq;
            e.arg = s.arg;
            e.fn = k->fn;
            e.user = k->user_of ? k->user_of(m.hw) : nullptr;
            e.ready = true;
            e.help = k->help;
            e.help_user = k->help_user_of ? k->help_user_of(m.hw) : nullptr;
            recs.push_back(e);
        }
        if (ar.stores()) m.hw.events.restore(recs, seq, now);
    }
}

// What the devices step 1 does not serialise change while idle, on their
// own: the NV2A's vblank phase and count, PTIMER's monotonic step, its
// alarm check and the interrupt bits it sets (PTIMER_INTR bit 0 also while
// masked, once TIME_0 passes ALARM_0, and PMC_INTR_0's summary of it); the
// APU's and ACI's frame pacing; the NIC's wire clock and polling timer.
// Left out of the idle check (device_fingerprints) and saved here.  A
// device's own section replaces its part of this one.
template<class Ar> void state_idle(Ar& ar, Machine& m) {
    Nv2aState& n = m.hw.nv2a;
    ar(n.vblank_counter, n.vblank_count, n.vblank_len, n.vblank_rem, n.ptimer_last, n.alarm_prev,
       n.alarm_prev_valid, n.ptimer_regs[ptimer::INTR / 4], n.pmc_regs[pmc::INTR_0 / 4]);
    ar(m.hw.apu.frame_accum, m.hw.ac97.sample_accum);
    ar(m.hw.nvnet.wire_now, m.hw.nvnet.timer_phase, m.hw.nvnet.autoneg_left);
}

// The HLE kernel's sections: a flag, then (with the kernel) its part.
// Without the kernel a section holds the flag only.
template<class Ar, class F> void if_hle(Ar& ar, Machine& m, F&& part) {
    bool hle = m.hle != nullptr;
    ar.local(hle);
    ar.check(hle == (m.hle != nullptr), hle ? "the state has the HLE kernel, this machine does not"
                                            : "this machine runs the HLE kernel, the state has none");
    if (ar.ok() && m.hle) part(*m.hle);
}

// A page table of the executor's (system region, paged user range, XBE
// image): its mapped entries, {index, RAM page | 1}, in order.
template<class Ar> void page_table(Ar& ar, std::vector<uint32_t>& t, size_t size, uint32_t ram_size) {
    std::vector<std::pair<uint32_t, uint32_t>> e;
    if constexpr (!Ar::loading)
        for (size_t i = 0; i < t.size(); ++i)
            if (t[i]) e.emplace_back(uint32_t(i), t[i]);
    ar.local(e);
    for (size_t i = 0; i < e.size() && ar.ok(); ++i)
        ar.check(e[i].first < size && (!i || e[i].first > e[i - 1].first) && (e[i].second & ~0xFFFu) < ram_size &&
                 (e[i].second & 0xFFFu) == 1, "a page table entry is out of order or past RAM");
    if (!ar.stores() || (e.empty() && t.empty())) return;
    t.assign(size, 0);
    for (const auto& [i, v] : e) t[i] = v;
}

// The kernel: its objects, threads' waits, memory (xbe::state(ar, XbeHeap&)),
// the page tables a title keeps (HlePaging) and the executor's tables of the
// pages the kernel maps.
template<class Ar> void state_hle_kernel(Ar& ar, Machine& m) {
    if_hle(ar, m, [&](XboxSystem& s) {
        Executor& x = m.exec;
        ar(s.hle_heap, s.hle_paging);
        page_table(ar, x.system_map_, SYSTEM_VA_SIZE >> 12, x.ram_size);
        page_table(ar, x.user_map_, USER_PAGED_SIZE >> 12, x.ram_size);
        page_table(ar, x.image_map_, x.image_map_.size(), x.ram_size);
    });
}
// What the host keeps of them: the fast path, the SEH frames' notes.
void hle_kernel_post_load(Machine& m) {
    if (!m.hle) return;
    Executor& x = m.exec;
    x.ctx.sysmap = x.system_map_.empty() ? nullptr : x.system_map_.data();
    x.ctx.usermap = x.user_map_.empty() ? nullptr : x.user_map_.data();
    xbe::hle_after_load(x, m.hle->hle_heap);
}

struct Section {
    uint32_t id;
    uint32_t version;   // up by one whenever the field list changes
    const char* what;
    void (*save)(Writer&, Machine&);
    void (*load)(Reader&, Machine&);
    void (*post_load)(Machine&);   // rebuilds host-only members, or nullptr
};
template<class F> Section section(uint32_t id, uint32_t version, const char* what, F fn,
                                  void (*post_load)(Machine&) = nullptr) {
    return {id, version, what, fn, fn, post_load};
}

// Every section, in file order.  A device: one line.
const Section SECTIONS[] = {
    section(save_section::CPU,  2, "CPU",        [](auto& ar, Machine& m) { state_cpu(ar, m); }),
    section(save_section::RAM,  1, "RAM",        [](auto& ar, Machine& m) { state_ram(ar, m); }),
    section(save_section::PIC,  1, "PIC (8259A pair)", [](auto& ar, Machine& m) { ar(m.hw.pic); }),
    section(save_section::PIT,  1, "PIT (8254)", [](auto& ar, Machine& m) { ar(m.hw.pit); }),
    section(save_section::CMOS, 1, "CMOS (MC146818)", [](auto& ar, Machine& m) { ar(m.hw.cmos); }),
    section(save_section::CLCK, 1, "device clock",
            [](auto& ar, Machine& m) { ar(m.hw.device_time, m.hw.tsc_last, m.hw.tick_accum); }),
    section(save_section::EVNT, 1, "device events", [](auto& ar, Machine& m) { state_events(ar, m); }),
    section(save_section::IDLE, 1, "idle devices' counters", [](auto& ar, Machine& m) { state_idle(ar, m); }),
    section(save_section::HLES, 1, "HLE scheduler and threads", [](auto& ar, Machine& m) {
        if_hle(ar, m, [&](XboxSystem& s) {
            ar(s, m.exec.hle_halted_, m.exec.hle_idt_base, m.exec.hle_idt_gate, m.hw.ke_tick_addr,
               m.hw.ke_interrupt_time_addr, m.hw.ke_system_time_addr, m.hw.ke_boot_system_time);
        });
    }),
    section(save_section::HLEK, 1, "HLE kernel", [](auto& ar, Machine& m) { state_hle_kernel(ar, m); },
            hle_kernel_post_load),
    section(save_section::HLEF, 1, "HLE file system",
            [](auto& ar, Machine& m) { if_hle(ar, m, [&](XboxSystem& s) { ar(s.hle_heap.fs); }); },
            [](Machine& m) { if (m.hle) m.hle->hle_heap.fs.reopen_files(); }),
    section(save_section::HDD, 1, "hard disk (HLE)",
            [](auto& ar, Machine& m) { if_hle(ar, m, [&](XboxSystem& s) { state_hdd(ar, s.hle_heap.fs); }); }),
};

// ---------------------------------------------------------------------------
// The idle check: each device step 1 does not serialise, as the fields that
// a guest or the host can change (registers, memories, transfer state),
// less the free-running ones state_idle saves.  Equal to the values at the
// boot mark: the device was not used since, or was left as it was.  These
// lists go when the device gets a section of its own.

void idle_fields(Hasher& h, const device::usb::UsbDevice& d) {
    // (Its control-transfer state is private to UsbDevice and not covered.)
    h(d.address, d.configuration, d.low_speed);
}
void idle_fields(Hasher& h, const device::usb::Hub& d) {
    idle_fields(h, static_cast<const device::usb::UsbDevice&>(d));
    for (const auto& p : d.ports) h(ptr(p.dev), p.status, p.change);
    h(d.nports);
}
void idle_fields(Hasher& h, const chip::McpxDsp& d) {
    const auto& c = d.core;
    h(c.xmem, c.ymem, c.pmem, c.pc, c.r, c.n, c.m, c.sr, c.omr, c.sp, c.cycles, c.instructions, c.idle, c.halted);
    h(d.interrupts, d.periph, d.dma_config, d.dma_control, d.dma_start, d.dma_next, d.dma_eol, d.dma_eol_due,
      d.dma_done, d.frames, d.xfer);
}
void idle_fields(Hasher& h, const AtaDevice& d) {
    h(d.regs, d.features, d.present, d.is_atapi, d.identify, ptr(d.disk), d.image_size, d.capacity, d.irq_pending,
      d.xfer, d.dma, d.buf, d.buf_pos, d.buf_len, d.total_left, d.drq_left, d.cur_lba, d.sectors_left,
      d.block_sectors, d.multi_count, d.xfer_mode, d.packet, d.byte_limit, d.packet_dma, d.disc_lba,
      d.disc_sectors_left, d.sense_key, d.sense_asc, d.sense_ascq, d.tray_open, d.medium_changed, d.mech_ready_at,
      d.pio_pending, d.pio_due, d.dma_busy, d.dma_due, d.dma_clear_active);
}
void idle_fields(Hasher& h, const OhciState& u) {
    h(u.regs, u.num_ports, u.frame_counter, u.frame_pos, u.frame_fi, u.frame_frt, u.periodic_done, u.fno_pending,
      u.done_head, u.done_count, u.port_status, u.bus_bits, u.cb_left, u.so_pending);
    for (const auto* d : u.port_dev) h(ptr(d));
}

using Fingerprint = std::pair<const char*, uint64_t>;

std::vector<Fingerprint> device_fingerprints(const Executor& exec, const XboxHardware& hw) {
    std::vector<Fingerprint> out;
    auto add = [&](const char* name, auto&& body) {
        Hasher h;
        body(h);
        out.emplace_back(name, h.hash());
    };
    add("NV2A (GPU)", [&](Hasher& h) {
        const Nv2aState& n = hw.nv2a;
        constexpr size_t pmc_intr = pmc::INTR_0 / 4, ptimer_intr = ptimer::INTR / 4;   // (state_idle)
        h(slice(n.pmc_regs, 0, pmc_intr), slice(n.pmc_regs, pmc_intr + 1, std::size(n.pmc_regs)));
        h(n.pbus_regs, n.pfifo_regs, n.pvideo_regs);
        h(slice(n.ptimer_regs, 0, ptimer_intr), slice(n.ptimer_regs, ptimer_intr + 1, std::size(n.ptimer_regs)));
        h(n.pfb_regs, n.pgraph_regs, n.pcrtc_regs, n.pramdac_regs, n.pramin);
        h(n.pramin_ram_base, n.pramin_ram_size, n.pramin_reversed, n.pramin_top, n.ptimer_offset, n.pbus_pci_mirror);
        h(n.av_mode, n.av_format, n.av_pitch, n.crtc_index, n.crtc_cr, n.dac_palette, n.dac_write_pos,
          n.dac_read_pos, n.dac_palette_written, n.refresh_num, n.refresh_den, n.raster_lines);
        h(n.fifo_get, n.fifo_get_valid, n.cache1_pointers_written, n.gpu_pusher, n.pgraph_trap_pending,
          n.pgraph_hung, n.pgraph_held, n.dma_state_written, n.ctx_switch1_written, n.kelvin_disabled,
          n.cache1_methods);
        h(n.fifo_run.get, n.fifo_run.method, n.fifo_run.subchan, n.fifo_run.left, n.fifo_run.increasing);
        h(n.lag_busy, n.lag_get, n.lag_next_due, n.notifier_ctx, n.subchan_class, n.semaphore_ctx, n.report_ctx,
          n.semaphore_offset, n.rdi_bank0, n.rdi_bank1, n.rdi_apart, n.pull0_stopped);
    });
    add("APU (VP, GP, EP)", [&](Hasher& h) {
        const chip::McpxApu& a = hw.apu;
        h(a.regs, a.voices, a.frames_owed, uint64_t(a.idle_queue.size()), a.voice_locked, a.ssl_base_page,
          a.inbuf_sge, a.global_2a0, a.outbuf_ba, a.outbuf_len, a.outbuf_sge, a.outbuf_sge_page, a.hrtf_entry,
          a.hrtf_seq, a.gp_ctl, a.ep_ctl, a.ep_frame_div, a.image_lo, a.image_hi, a.frame_in_flight, a.frame_seq);
        idle_fields(h, a.gp);
        idle_fields(h, a.ep);
    });
    add("AC97 (ACI)", [&](Hasher& h) {
        const Ac97State& a = hw.ac97;
        h(a.regs, a.codec.regs, a.irq_level);
        for (const auto& c : a.ch)
            h(c.bd_valid, c.bd_addr, c.bd_ctl, c.samples, c.buffers, c.fifo, c.fifo_rd, c.fifo_n);
        h(a.spdif_bursts, a.spdif_frames);
    });
    add("IDE (ATA, DVD)", [&](Hasher& h) {
        for (const AtaChannel* ch : {&hw.ide.primary, &hw.ide.secondary}) {
            const AtaBus& b = ch->bus;
            h(b.sel, b.irq_level, b.bm_cmd, b.bm_status, b.bm_prdt);
            idle_fields(h, ch->dev[0]);
            idle_fields(h, ch->dev[1]);
        }
    });
    add("USB0 (OHCI, hub, controllers)", [&](Hasher& h) {
        idle_fields(h, hw.usb0);
        if (hw.internal_hub) idle_fields(h, *hw.internal_hub);
        for (int p = 0; p < XBOX_PAD_PORTS; ++p) {
            const XboxPadInput& in = hw.pads[p];
            h(in.connected, in.buttons, in.analog, in.thumb, in.rumble_left, in.rumble_right);
            if (hw.controllers[p]) {
                idle_fields(h, hw.controllers[p]->hub);
                idle_fields(h, hw.controllers[p]->pad);
            }
            h(hw.port_devices[p] != nullptr);
            if (hw.port_devices[p]) idle_fields(h, *hw.port_devices[p]);
        }
    });
    add("USB1 (OHCI)", [&](Hasher& h) { idle_fields(h, hw.usb1); });
    add("NVNet (Ethernet)", [&](Hasher& h) {
        const NvNetState& n = hw.nvnet;
        h(n.regs, n.phy, uint64_t(n.tx_done_descs.size()), n.tx_busy, n.tx_done_at, n.tx_free_at, n.tx_kicks,
          uint64_t(n.rx_frame.size()), n.rx_busy, n.rx_done_at, n.rx_free_at, uint64_t(n.tx_frame.size()),
          n.rx_queued.load(std::memory_order_acquire), n.backend != nullptr);
    });
    add("flash and MCPX ROM", [&](Hasher& h) {
        h(hw.flash.data, hw.flash.mode, hw.flash.status_reg, hw.mcpx_rom.loaded, hw.mcpx_rom.data);
        // The CPU's cached stores into the flash's window: guest stores the
        // chip never saw (they are dropped at WBINVD, never written back).
        h(uint64_t(hw.flash_cache.lines.size()));
        for (const auto& l : hw.flash_cache.lines) h(l.base, l.data);
    });
    add("PCI configuration", [&](Hasher& h) { h(hw.pci.config_address, hw.pci.reset_control, hw.pci.config); });
    add("SMBus (SMC, EEPROM, ADM1032, video encoder)", [&](Hasher& h) {
        for (const SmbusState* s : {&hw.smbus, &hw.smbus2}) {
            h(s->regs, s->fifo, s->fifo_pos, s->fifo_len, s->fifo_in);
            const auto& m = s->smc;
            h(m.fan_mode, m.fan_speed, m.led_mode, m.led_states, m.scratch, m.kernel_scratch, m.ver_index,
              m.reset_eject, m.irq_enabled, m.irq_reason, m.tray_open, m.av_pack,
              m.power_request.load(std::memory_order_acquire));
            h(s->eeprom.data, s->eeprom.busy_until, s->temp.regs, s->temp.ptr, s->encoder.part, s->encoder.regs,
              s->encoder.ptr);
        }
    });
    add("legacy I/O (DMA, port 61, port 92, UART)", [&](Hasher& h) {
        for (const Dma8237* d : {&hw.dma.dma1, &hw.dma.dma2})
            h(d->base, d->count, d->mode, d->command, d->mask, d->request, d->flipflop);
        h(hw.dma.page, hw.misc.sysctl, hw.misc.post_code, hw.port92);
        const Ns16550& u = hw.uart;
        h(u.ier, u.fcr, u.lcr, u.mcr, u.scr, u.dll, u.dlm, u.line);
    });
    add("ACPI", [&](Hasher& h) {
        const AcpiState& a = hw.acpi;
        h(a.pm1a_sts, a.pm1a_en, a.pm1a_cnt, a.gpe0_sts, a.gpe0_en, a.sci_level, a.gpio, a.other, a.tmr_msb_seen);
    });
    // Host hooks into the machine that the state does not describe: an I/O
    // bridge (nboxkrnl's), BARs moved, a device added.
    add("I/O port and MMIO handlers", [&](Hasher& h) {
        for (const IoPortEntry& e : exec.io_ports)
            h(e.first, e.count, ptr(e.read),
              ptr(e.write), ptr(e.user), e.cost);
        for (const MmioRegion& r : hw.mmio.regions())
            h(r.base, r.size, ptr(r.read), ptr(r.write),
              ptr(r.user));
    });
    return out;
}

}  // namespace

// The machine as marked at boot.
struct SaveStateBaseline {
    std::vector<Fingerprint> devices;
    std::string bios_sha1, mcpx_rom_sha1, eeprom_sha1, controllers;
    uint64_t boot_time = 0;
    uint32_t hle_dvd_gen = 0;   // the discs the HLE file system had (HleFs::dvd_gen)
};

namespace {

// Reasons a save or load cannot proceed on this machine, whatever the file.
void machine_blockers(const Executor& exec, const XboxHardware& hw, std::vector<std::string>& why) {
    if (!hw.save_baseline) {
        why.push_back("the boot was not marked (save_state_mark_boot): this boot path does not support save states yet");
        return;
    }
    if (online_session_active() || hw.net)
        why.push_back("an online session is active (save states are off while the network is on)");
    if (const XboxSystem* s = hle_of(exec)) {
        // What the HLE kernel's sections cannot describe.
        const xbe::XbeHeap& k = s->hle_heap;
        if (s->in_isr_phase || s->in_callback)
            why.push_back("the HLE kernel is running an ISR or a DPC (save between two run_step calls)");
        if (k.relaunch.pending) why.push_back("a relaunch is pending (HalReturnToFirmware with a launch path)");
        if (k.seh_parked.count.load(std::memory_order_acquire) || k.seh_parked.fatal.load(std::memory_order_acquire))
            why.push_back("a thread stopped on an exception nothing handled");
        if (const std::string b = k.fs.save_blocker(); !b.empty()) why.push_back("HLE file system: " + b);
        if (k.fs.dvd_gen() != hw.save_baseline->hle_dvd_gen)
            why.push_back("another disc was put in since boot (the state names the boot's disc only)");
    } else if (exec.hle_handler || exec.hle_paging || exec.hle_exception || hw.ke_tick_addr ||
               hw.ke_interrupt_time_addr || hw.ke_system_time_addr) {
        why.push_back("an HLE kernel that boot_hle did not set up (no XboxSystem to save)");
    }
    if (!exec.hooks_.empty()) why.push_back("host hooks on guest code are set (not serialised)");
    if (!exec.ctx.cycle_time)
        why.push_back("cycle time is off: guest time then counts trace dispatches, which depend on the JIT "
                      "state a load rebuilds");
    // (The HLE kernel image's watches only report a patch: xbe::watch_kernel_image.)
    if (exec.watch_count_.load(std::memory_order_acquire) && exec.on_watched_write != xbe::on_kernel_patch)
        why.push_back("RAM write watches are set (their owners are not serialised)");
    const auto now = device_fingerprints(exec, hw);
    const auto& base = hw.save_baseline->devices;
    for (size_t i = 0; i < now.size() && i < base.size(); ++i)
        if (now[i].second != base[i].second)
            why.push_back(std::string(now[i].first) + " is not serialised yet and is not as it was at boot");
}

// A queued event a save cannot describe: no registered kind, another
// machine's, or still being worked on.  `before_drain`: leaves out the
// events the drain commits (due by now).
bool event_refusal(XboxHardware& hw, bool before_drain, std::string& err) {
    std::vector<DeviceEventQueue::Record> recs;
    uint64_t seq = 0;
    DeviceTime now = 0;
    hw.events.save(recs, seq, now);
    for (const DeviceEventQueue::Record& e : recs) {
        if (before_drain && e.due <= hw.device_time) continue;
        const SaveEventKind* k = kind_by_fn(e.fn);
        if (!k) {
            char addr[32];
            std::snprintf(addr, sizeof addr, "%p", reinterpret_cast<void*>(e.fn));
            err = std::string("a queued device event has no registered kind (commit function ") + addr + ")";
            return true;
        }
        if (k->user_of && k->user_of(hw) != e.user) {
            err = std::string("a queued ") + k->name + " event is not this machine's";
            return true;
        }
        if (!e.ready) {
            err = std::string("a queued ") + k->name + " event is still being worked on";
            return true;
        }
    }
    return false;
}

std::string join(const std::vector<std::string>& v) {
    std::string s;
    for (const std::string& x : v) s += (s.empty() ? "" : "; ") + x;
    return s;
}

// The device threads, stopped for a save or load (their jobs finish and
// publish; nothing then reads or writes device state behind the checks),
// and started again as they were unless the save or load went through
// (keep()): a refused save or load leaves the machine running as before.
class ThreadsStopped {
public:
    explicit ThreadsStopped(XboxHardware& hw)
        : hw_(hw), apu_threaded_(hw.apu.worker.threaded()), device_threads_(hw.device_threads) {
        hw.stop_device_threads();
    }
    ~ThreadsStopped() {
        if (keep_) return;
        if (apu_threaded_) chip::apu_start_thread(hw_.apu, &hw_.events, true);
        hw_.device_threads = device_threads_;
    }
    ThreadsStopped(const ThreadsStopped&) = delete;
    ThreadsStopped& operator=(const ThreadsStopped&) = delete;
    void keep() { keep_ = true; }

private:
    XboxHardware& hw_;
    bool apu_threaded_, device_threads_;
    bool keep_ = false;
};

// The drain before a save (save-states.md, "Save: drain first"), with the
// device threads already stopped: host work outside the machine (the
// hooks), then every event now due commits; again until a pass does no
// work, since a commit can start host work (a GPU run) and host work can
// make events due.  False and `err` if it does not settle, or a hook says
// the host is still busy.
constexpr int DRAIN_PASSES = 8;
bool drain(XboxHardware& hw, const SaveStateOptions& so, std::string& err) {
    bool settled = false;
    for (int pass = 0; pass < DRAIN_PASSES && !settled; ++pass) {
        bool work = false;
        for (const SaveDrainHook& h : so.drain) if (h.fn) work |= h.fn(h.user);
        if (hw.events.has_due(hw.device_time)) {
            hw.commit_device_events();
            work = true;
        }
        settled = !work;
    }
    if (!settled) {
        err = "the drain did not settle in " + u64s(DRAIN_PASSES) + " passes (host work or due events keep coming)";
        return false;
    }
    for (const SaveDrainHook& h : so.drain)
        if (const char* why = h.busy ? h.busy(h.user) : nullptr) {
            assert(!"the drain settled with the host still busy");
            err = std::string("after the drain: ") + why;
            return false;
        }
    return true;
}

bool parse_header(Reader& r, SaveStateHeader& h) {
    uint8_t magic[8] = {};
    r(magic);
    if (!r.ok()) return false;
    if (std::memcmp(magic, MAGIC, sizeof magic) != 0) { r.fail("not an Xermu save state (bad magic)"); return false; }
    r(h.format_version);
    if (r.ok() && h.format_version != FORMAT_VERSION) {
        r.fail("format version " + u64s(h.format_version) + ", this build reads " + u64s(FORMAT_VERSION));
        return false;
    }
    uint32_t hlen = 0;
    r(hlen);
    const uint8_t* hp = r.skip(hlen);
    if (!hp) return false;
    Reader hr(hp, hlen, "header");
    hr(h.version, h.commit, h.timestamp, h.guest_steps, h.device_time, h.key);
    if (hr.ok() && !hr.at_end()) hr.fail("trailing bytes");
    if (!hr.ok()) { r.fail(hr.error()); return false; }
    return true;
}

// Checks the checksum and splits the file: header, compressed body.
bool open_file(const uint8_t* data, size_t size, SaveStateHeader& h, const uint8_t*& zbody, uint64_t& zlen,
               uint64_t& raw_len, std::string& err) {
    Reader r(data, size, "save state");
    if (!parse_header(r, h)) { err = r.error(); return false; }
    r(raw_len, zlen);
    if (r.ok() && (raw_len > BODY_MAX || zlen > r.left())) {
        err = "save state: body of " + u64s(raw_len) + " bytes (" + u64s(zlen) + " compressed) does not fit the file";
        return false;
    }
    zbody = r.skip(size_t(zlen));
    const size_t hashed = r.pos();
    uint8_t digest[20] = {};
    uint32_t thumb = 0;
    r(digest, thumb);
    r.skip(thumb);
    if (!r.ok()) { err = r.error(); return false; }
    if (!r.at_end()) { err = "save state: " + u64s(r.left()) + " bytes after the thumbnail"; return false; }
    sha1_detail::SHA1_CTX c;
    uint8_t mine[20];
    sha1_detail::sha1_init(&c);
    sha1_detail::sha1_update(&c, data, hashed);
    sha1_detail::sha1_final(&c, mine);
    if (std::memcmp(mine, digest, sizeof mine) != 0) { err = "save state: checksum mismatch (the file is corrupt)"; return false; }
    return true;
}

}  // namespace

// ---------------------------------------------------------------------------

void save_state_mark_boot(Executor& exec, XboxHardware& hw) {
    auto b = std::make_shared<SaveStateBaseline>();
    b->devices = device_fingerprints(exec, hw);
    b->bios_sha1 = sha1_hex(hw.flash.data, sizeof hw.flash.data);
    b->mcpx_rom_sha1 = hw.mcpx_rom.loaded ? sha1_hex(hw.mcpx_rom.data, sizeof hw.mcpx_rom.data) : std::string();
    b->eeprom_sha1 = sha1_hex(hw.smbus.eeprom.data, sizeof hw.smbus.eeprom.data);
    for (int p = 0; p < XBOX_PAD_PORTS; ++p) {
        b->controllers += hw.pads[p].connected ? "pad" : "-";
        b->controllers += p + 1 < XBOX_PAD_PORTS ? "," : "";
    }
    b->boot_time = hw.cmos.boot_time;
    if (const XboxSystem* s = hle_of(exec)) b->hle_dvd_gen = s->hle_heap.fs.dvd_gen();
    hw.save_baseline = std::move(b);
}

SaveStateKey save_state_key(const Executor& exec, const XboxHardware& hw, const XboxOptions& opts,
                            const SaveStateIdentity& id) {
    // Every XboxOptions field, by name: a field added to XboxOptions stops
    // this from compiling until it is put in the key below or named here as
    // not guest-visible.  Where the machine holds the value in effect
    // (clamped, or chosen from the board), the key takes that.
    [[maybe_unused]] const auto& [device_threads, ram_size, network, tap_name, port_devices, board,
                                  video_encoder_custom, video_encoder, av_pack, ide_timing, video_standard, pal60,
                                  cycle_time] = opts;
    // Not in the key: tap_name (the host's tap device; states are refused
    // while the network is on), video_encoder_custom / video_encoder (the
    // encoder in effect is), cycle_time (the value in effect, with the
    // environment's override, is), device_threads (forced off, below).
    const SaveStateBaseline* b = hw.save_baseline.get();
    SaveStateKey k;
    auto put = [&](const char* name, std::string v) { k.emplace_back(name, std::move(v)); };
    put("program", id.program);
    put("disc", id.disc);
    put("kernel", id.kernel);
    put("bios_sha1", b ? b->bios_sha1 : std::string());
    put("mcpx_rom_sha1", b ? b->mcpx_rom_sha1 : std::string());
    put("eeprom_sha1", b ? b->eeprom_sha1 : std::string());
    put("patches", id.patches);
    put("board", u64s(unsigned(hw.board.board)) + " kernel " + u64s(hw.board.kernel_build) + " (options " +
                     u64s(unsigned(board.board)) + ")");
    put("ram_size", u64s(exec.ram_size));
    put("av_pack", u64s(hw.smbus.smc.av_pack));
    put("video_encoder", u64s(unsigned(hw.smbus.encoder.part)));
    put("video_standard", video_standard_name(hw.video_standard));
    put("pal60", hw.pal60 ? "1" : "0");
    put("ide_timing", ide_timing_name(hw.ide_timing));
    put("cycle_time", exec.ctx.cycle_time ? "1" : "0");
    put("cpu_model", "spin_fast_forward " + u64s(exec.spin_fast_forward) + ", ram_aliases " + u64s(exec.ram_aliases) +
                         ", halt_sentinels " + u64s(exec.halt_sentinels) + ", tick_period " + u64s(exec.tick_period));
    put("gpu_model", id.gpu_model);
    put("hle_call_time", id.hle_call_time);
    // The HLE kernel sizes and aligns its memory to the host's fastmem
    // granule (XbeHeap::sys_alloc, vm_commit, the image's pages): guest-visible.
    put("hle_host_granule", hle_of(exec) ? u64s(exec.user_host_granule()) : std::string());
    put("device_threads", "off");   // forced off while states are saved and loaded (save_state.hpp)
    put("network", u64s(unsigned(network)));
    put("hdd", id.hdd);
    put("memory_units", id.memory_units);
    put("controller_ports", (b ? b->controllers : std::string()) + (port_devices.empty() ? "" : "; " + port_devices));
    put("input_script", id.input_script);
    put("boot_time", u64s(b ? b->boot_time : hw.cmos.boot_time));
    return k;
}

std::vector<std::string> save_state_blockers(const Executor& exec, const XboxHardware& hw) {
    std::vector<std::string> why;
    machine_blockers(exec, hw, why);
    return why;
}

bool save_state_register_event_kind(const SaveEventKind& kind) {
    std::lock_guard<std::mutex> lock(kinds_mutex());
    for (const SaveEventKind& k : kinds())
        if (k.id == kind.id || k.fn == kind.fn) return false;
    kinds().push_back(kind);
    return true;
}

bool save_state_save(Executor& exec, XboxHardware& hw, const XboxOptions& opts, const SaveStateIdentity& id,
                     const SaveStateOptions& so, std::vector<uint8_t>& out, std::string& err) {
    // The device threads stop first: the checks read device state.  A
    // refusal below starts them again (threads' destructor).
    ThreadsStopped threads(hw);
    // Every check that does not need the drain, before the drain changes
    // anything.
    {
        std::vector<std::string> why;
        machine_blockers(exec, hw, why);
        if (!why.empty()) { err = "save refused: " + join(why); return false; }
    }
    if (event_refusal(hw, /*before_drain=*/true, err)) { err = "save refused: " + err; return false; }
    if (!drain(hw, so, err)) { err = "save refused: " + err; return false; }
    // Again after the drain (it may commit device work).
    {
        std::vector<std::string> why;
        machine_blockers(exec, hw, why);
        if (!why.empty()) { err = "save refused: " + join(why); return false; }
    }
    if (event_refusal(hw, /*before_drain=*/false, err)) { err = "save refused: " + err; return false; }

    Machine m{exec, hw, hle_of(exec)};
    std::vector<uint8_t> body;
    Writer w(body);
    for (const Section& s : SECTIONS) w.section(s.id, s.version, [&](Writer& sw) { s.save(sw, m); });

    std::vector<uint8_t> z(ZSTD_compressBound(body.size()));
    const size_t zn = ZSTD_compress(z.data(), z.size(), body.data(), body.size(), 3);
    if (ZSTD_isError(zn)) { err = std::string("save failed: zstd: ") + ZSTD_getErrorName(zn); return false; }
    z.resize(zn);

    std::vector<uint8_t> header;
    Writer h(header);
    const uint64_t timestamp = so.timestamp == ~0ull ? uint64_t(std::time(nullptr)) : so.timestamp;
    const uint64_t guest_steps = hw.device_time * exec.tick_period + exec.tick_counter;
    const SaveStateKey key = save_state_key(exec, hw, opts, id);
    h(so.version, so.commit, timestamp, guest_steps, hw.device_time, key);

    std::vector<uint8_t> file;
    Writer f(file);
    f(MAGIC, FORMAT_VERSION, uint32_t(header.size()));
    f.bytes(header.data(), header.size());
    f(uint64_t(body.size()), uint64_t(z.size()));
    f.bytes(z.data(), z.size());
    sha1_detail::SHA1_CTX c;
    uint8_t digest[20];
    sha1_detail::sha1_init(&c);
    sha1_detail::sha1_update(&c, file.data(), file.size());
    sha1_detail::sha1_final(&c, digest);
    f(digest, uint32_t(so.thumbnail_png.size()));
    f.bytes(so.thumbnail_png.data(), so.thumbnail_png.size());
    out.swap(file);
    threads.keep();   // saved: the device threads stay off (save_state.hpp)
    return true;
}

bool save_state_read_header(const uint8_t* data, size_t size, SaveStateHeader& h, std::string& err) {
    const uint8_t* zbody = nullptr;
    uint64_t zlen = 0, raw_len = 0;
    return open_file(data, size, h, zbody, zlen, raw_len, err);
}

std::string save_state_key_difference(const SaveStateKey& state, const SaveStateKey& mine, const char* skip) {
    auto skipped = [&](const std::string& name) { return skip && name == skip; };
    for (const auto& [name, value] : mine) {
        if (skipped(name)) continue;
        auto it = std::find_if(state.begin(), state.end(), [&](const auto& kv) { return kv.first == name; });
        if (it == state.end()) return "key field " + name + " is missing from the state";
        if (it->second != value)
            return "key field " + name + " differs (state: \"" + it->second + "\", this machine: \"" + value + "\")";
    }
    for (const auto& kv : state)
        if (!skipped(kv.first) &&
            std::none_of(mine.begin(), mine.end(), [&](const auto& m) { return m.first == kv.first; }))
            return "key field " + kv.first + " is unknown to this build";
    return {};
}

std::string save_state_boot_time_env(const SaveStateHeader& h) {
    // The key's boot_time is the RTC's boot time (100 ns units since 1601),
    // which a boot sets from whole Unix seconds (XERMU_BOOT_TIME or the
    // host's clock).
    constexpr uint64_t UNIX_EPOCH = 116444736000000000ull, SECOND = 10'000'000ull;
    for (const auto& [name, value] : h.key) {
        if (name != "boot_time") continue;
        char* end = nullptr;
        const uint64_t t = std::strtoull(value.c_str(), &end, 10);
        if (value.empty() || !end || *end || t < UNIX_EPOCH) return {};
        return u64s((t - UNIX_EPOCH) / SECOND);
    }
    return {};
}

bool save_state_load(Executor& exec, XboxHardware& hw, const XboxOptions& opts, const SaveStateIdentity& id,
                     const uint8_t* data, size_t size, std::string& err) {
    SaveStateHeader h;
    const uint8_t* zbody = nullptr;
    uint64_t zlen = 0, raw_len = 0;
    if (!open_file(data, size, h, zbody, zlen, raw_len, err)) { err = "load refused: " + err; return false; }
    // The device threads stop before the checks read device state; a
    // refusal below starts them again (threads' destructor).
    ThreadsStopped threads(hw);
    {
        std::vector<std::string> why;
        machine_blockers(exec, hw, why);
        if (!why.empty()) { err = "load refused: " + join(why); return false; }
    }
    // The key, field by field.
    if (const std::string d = save_state_key_difference(h.key, save_state_key(exec, hw, opts, id)); !d.empty()) {
        err = "load refused: " + d;
        return false;
    }

    std::vector<uint8_t> body(static_cast<size_t>(raw_len));
    const size_t got = ZSTD_decompress(body.data(), body.size(), zbody, static_cast<size_t>(zlen));
    if (ZSTD_isError(got) || got != raw_len) {
        err = "load refused: the body does not decompress to its " + u64s(raw_len) + " bytes";
        return false;
    }
    Reader br(body.data(), body.size(), "body");
    std::vector<SectionView> sections;
    if (!save_state::split_sections(br, sections)) { err = "load refused: " + br.error(); return false; }

    // Each section of the file to its entry: every entry once, each at the
    // version this build reads.
    constexpr size_t N = std::size(SECTIONS);
    const SectionView* found[N] = {};
    for (const SectionView& s : sections) {
        size_t i = 0;
        while (i < N && SECTIONS[i].id != s.id) ++i;
        if (i == N) { err = "load refused: unknown section " + fourcc_name(s.id); return false; }
        if (s.version != SECTIONS[i].version) {
            err = "load refused: section " + fourcc_name(s.id) + " (" + SECTIONS[i].what + ") is version " +
                  u64s(s.version) + ", this build reads " + u64s(SECTIONS[i].version);
            return false;
        }
        if (found[i]) { err = "load refused: section " + fourcc_name(s.id) + " appears twice"; return false; }
        found[i] = &s;
    }
    for (size_t i = 0; i < N; ++i)
        if (!found[i]) { err = std::string("load refused: the state has no ") + SECTIONS[i].what + " section"; return false; }

    // Two passes over the same field lists: the first (dry) reads and checks
    // every section and changes nothing; the second applies.  A file the
    // first pass accepts cannot fail the second.
    Machine m{exec, hw, hle_of(exec)};
    auto pass = [&](bool dry) {
        for (size_t i = 0; i < N; ++i) {
            Reader r(found[i]->data, found[i]->size,
                     "section " + fourcc_name(SECTIONS[i].id) + " (" + SECTIONS[i].what + ")", dry);
            SECTIONS[i].load(r, m);
            if (r.ok() && !r.at_end()) r.fail(u64s(r.left()) + " trailing bytes");
            if (!r.ok()) { err = r.error(); return false; }
        }
        return true;
    };
    if (!pass(true)) { err = "load refused: " + err; return false; }

    // Apply.  The device threads stay off (save_state.hpp); RAM is about to
    // change under the JIT: drop the code-page protection first.
    threads.keep();
    exec.flush_translations();
    exec.prepare_host_write(0, exec.ram_size);
    // The writes into RAM are the load's, not the guest's: the watches that
    // report kernel patches (the only ones a load allows) hear nothing.
    const auto on_watched = exec.on_watched_write;
    exec.on_watched_write = nullptr;
    const bool applied = pass(false);
    exec.on_watched_write = on_watched;
    if (!applied) { err = "load failed after the check passed (a bug; the machine is not usable): " + err; return false; }
    for (const Section& s : SECTIONS) if (s.post_load) s.post_load(m);
    // RAM and the CPU state were replaced: drop every translation, the
    // soft TLB and the paged window's mappings (built again as the guest
    // runs), and count every watched page as written.
    exec.flush_translations();
    exec.sync_nm();
    return true;
}

}  // namespace systems::xbox
