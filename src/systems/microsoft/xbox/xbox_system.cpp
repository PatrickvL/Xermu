// The machine's setup (xbox_system.hpp), compiled once into xermu_machine.
#include "systems/microsoft/xbox/xbox_system.hpp"

namespace systems::inline microsoft::xbox {

XboxHardware* xbox_setup(Executor& exec, const XboxOptions& opts) {
    auto* hw = new XboxHardware();
    hw->device_threads = opts.device_threads;
    hw->events.set_wake([](void* e) { static_cast<Executor*>(e)->signal_device_events(); }, &exec);
    exec.device_commit_fn   = hw_commit_device_events;
    exec.device_commit_user = hw;

    hw->pci.init_xbox_devices(exec.ram_size);
    exec.cycle_time_default = opts.cycle_time;
    exec.init(&hw->mmio);
    hw->bars.attach(&exec, &hw->mmio, &hw->pci);
    // Port I/O takes bus time (io_timing.hpp): LPC-class unless registered
    // with another cost (PCI functions, emulator ports).
    exec.io_cost_default = IO_COST_LPC;

    hw->ram = exec.phys;   // devices: physical addresses (Executor::phys)
    hw->cpu = &exec.ctx;
    hw->ram_size = exec.ram_size;

    // The RAM mirror, where it does not overlap RAM (256 MB of RAM covers
    // its first half).
    if (const uint32_t mirror_lo = std::max(RAM_MIRROR_BASE, exec.ram_size);
        mirror_lo < RAM_MIRROR_BASE + RAM_MIRROR_SIZE)
        hw->mmio.add(mirror_lo, RAM_MIRROR_BASE + RAM_MIRROR_SIZE - mirror_lo,
                     ram_mirror_read, ram_mirror_write, exec.phys);
    hw->aperture.ram  = exec.phys;
    hw->aperture.size = std::min(exec.ram_size, NV2A_APERTURE_SIZE);
    // The GPU's BARs: fixed (moving them is not modelled; pci_bars.hpp).
    hw->bars.add_mmio(1, 0, 0, 1, NV2A_APERTURE_SIZE, ram_aperture_read, ram_aperture_write, &hw->aperture, true);
    hw->bars.add_mmio(1, 0, 0, 0, NV2A_SIZE, nv2a_read, nv2a_write, &hw->nv2a, true);


    // Wire PFIFO notification → NV2A thread.
    hw->nv2a.fifo_notify      = nv2a_thread_notify;
    hw->nv2a.fifo_notify_user = &hw->nv2a_thread;

    // Wire NV2A PCI INTA# → PIC IRQ 3.
    hw->nv2a.irq_callback = nv2a_irq_callback;
    hw->nv2a.irq_user     = &hw->pic;
    // PTIMER follows the device clock (deterministic, not wall time).
    hw->nv2a.device_clock    = &hw->device_time;
    hw->nv2a.device_clock_hz = DEVICE_TICKS_PER_SECOND;
    // So does the CPU's time-stamp counter.
    exec.guest_tsc      = xbox_guest_tsc;
    exec.guest_tsc_user = hw;

    // Wire PRAMIN to the Xbox instance memory pages in guest RAM.
    // On Xbox, NV2A instance memory lives at physical 0x03FE0000 (16 pages).
    // The D3D runtime writes RAMFC/DMA objects here via normal RAM access,
    // and MmClaimGpuInstanceMemory may shrink it later.  Wire early so
    // PRAMIN reads see the correct RAMFC context from the start.
    hw->nv2a.pramin_ram      = exec.phys;
    hw->nv2a.pramin_ram_base = 0x03FE0000;
    hw->nv2a.pramin_ram_size = 16 * 4096;  // 64 KB
    hw->nv2a.ram_bytes       = exec.ram_size;

    hw->bars.add_mmio(0, 5, 0, 0, APU_SIZE, chip::apu_read, chip::apu_write, &hw->apu, false, MMIO_COST_PCI_READ, MMIO_COST_PCI_WRITE);
    // APU: voice memory and notifiers in guest RAM, PCI INTA# -> PIC IRQ 5.
    hw->apu.mem          = {exec.phys, exec.ram_size};
    hw->apu.irq          = hw->pic.irq_line(5);
    hw->apu.tick_hz      = DEVICE_TICKS_PER_SECOND;
    // Frames on the CPU thread, results through the device event queue.
    // (Not on the APU thread: a frame reads guest RAM when the host gets to
    // it, so what the guest hears and when a GP command word clears would
    // follow the host's scheduling.)
    apu_start_thread(hw->apu, &hw->events, false);
    // ACI: bus-master DMA from guest RAM, PCI INTA# -> PIC IRQ 6.
    hw->ac97.mem          = {exec.phys, exec.ram_size};
    hw->ac97.irq          = hw->pic.irq_line(6);
    // The GP's six output rings for the host when the guest's own output
    // cannot be heard (surround_tap.hpp); the console mode from the EEPROM.
    hw->surround.eeprom   = hw->smbus.eeprom.data;
    audio_notice::take();                     // the last machine's notices
    apu_set_mix_out(hw->apu, {&hw->surround,
        [](void* u, const SurroundFrame& f) { static_cast<SurroundTap*>(u)->frame(f); },
        [](void* u, bool loaded) { static_cast<SurroundTap*>(u)->ep_rom = loaded; }});
    hw->ac97.surround     = &hw->surround;
    // The host's audio sink outlives machines: nothing the last one queued
    // plays on this one.
    audio_sink_default()->reset();
    hw->bars.add_io(0, 6, 0, 0, {{0, ACI_NAM_IO_SIZE, Ac97State::nam_io_read, Ac97State::nam_io_write, &hw->ac97}}, IO_COST_PCI);
    hw->bars.add_io(0, 6, 0, 1, {{0, ACI_NABM_IO_SIZE, Ac97State::nabm_io_read, Ac97State::nabm_io_write, &hw->ac97}}, IO_COST_PCI);
    hw->bars.add_mmio(0, 6, 0, 2, ACI_SIZE, Ac97State::mmio_read, Ac97State::mmio_write, &hw->ac97, false, MMIO_COST_PCI_READ, MMIO_COST_PCI_WRITE);
    // IDE: bus-master DMA from guest RAM, INTRQ -> PIC IRQ 14 / 15.
    hw->ide.set_ram({exec.phys, exec.ram_size});
    hw->ide.set_tick_rate(DEVICE_TICKS_PER_SECOND);
    hw->ide.set_activity(ide_activity, nullptr);
    // A read DMA's data lands in RAM on this (the CPU) thread: a queued GPU
    // draw that reads those pages runs first (Executor::gpu_flush_before_store).
    hw->ide.set_gpu_flush([](void* user, uint32_t pa, uint32_t size) {
        static_cast<Executor*>(user)->gpu_flush_before_store(pa, size);
    }, &exec);
    // INTRQ: the primary channel (hard disk, DVD drive) on IRQ 14, the
    // secondary (no devices) on IRQ 15.
    hw->ide.set_irq(hw->pic.irq_line(14), hw->pic.irq_line(15));
    // The drives' IDENTIFY model strings.
    hw->ide.set_models(HDD_MODEL, HDD_SERIAL, DVD_MODEL);
    hw->usb0.init(4);
    hw->usb1.init(4);
    for (OhciState* u : {&hw->usb0, &hw->usb1}) {
        u->mem   = {exec.phys, exec.ram_size};
        u->clock = {&hw->device_time, &exec.tick_counter};   // HcFmRemaining to the CPU step
    }
    hw->usb0.irq = hw->pic.irq_line(1);   // OHCI interrupts: USB0 on IRQ 1, USB1 on IRQ 9
    hw->usb1.irq = hw->pic.irq_line(9);
    // A controller in port 1, nothing pressed, until the frontend says
    // otherwise.
    xbox_pad_set_connected(hw, 0, true);
    if (!opts.port_devices.empty()) {
        std::string err;
        if (!xbox_plug_port_devices(hw, opts.port_devices, err))
            xlog::print(xlog::Level::error, "[usb] port devices: %s\n", err.c_str());
    }
    hw->bars.add_mmio(0, 2, 0, 0, USB0_SIZE, OhciState::mmio_read, OhciState::mmio_write, &hw->usb0, false, MMIO_COST_PCI_READ, MMIO_COST_PCI_WRITE);
    hw->bars.add_mmio(0, 3, 0, 0, USB1_SIZE, OhciState::mmio_read, OhciState::mmio_write, &hw->usb1, false, MMIO_COST_PCI_READ, MMIO_COST_PCI_WRITE);
    hw->nvnet.ram = exec.phys;
    hw->nvnet.ram_size = exec.ram_size;
    hw->nvnet.irq_callback = nvnet_irq_callback;
    hw->nvnet.irq_user = &hw->pic;
    hw->nvnet.reset();
    if (opts.network == NetworkMode::Nat) {
        hw->net = make_user_nat(hw->nvnet);
        if (hw->net) {
            hw->nvnet.attach_backend(hw->net.get());
            hw->online.begin();
        }
        if (!hw->net) hw->net_error = "the user-mode NAT failed to start";
        xlog::print(xlog::Level::info, "[net] user-mode NAT %s (guest 10.0.2.15, gateway 10.0.2.2)\n",
                    hw->net ? "on" : "failed to start");
    } else if (opts.network == NetworkMode::Tap) {
        std::string err;
        hw->net = make_tap_bridge(hw->nvnet, opts.tap_name, err);
        if (hw->net) {
            hw->nvnet.attach_backend(hw->net.get());
            hw->online.begin();
            xlog::print(xlog::Level::info, "[net] bridged to tap device %s\n", opts.tap_name.c_str());
        } else {
            hw->net_error = err;
            xlog::print(xlog::Level::error, "[net] bridge not started: %s\n", err.c_str());
        }
    }
    hw->bars.add_mmio(0, 4, 0, 0, NVNET_SIZE, nvnet_read, nvnet_write, &hw->nvnet, false, MMIO_COST_PCI_READ, MMIO_COST_PCI_WRITE);
    hw->mmio.add(BIOS_BASE, BIOS_SIZE, bios_read, bios_write, hw);

    exec.register_io(0x20, pic_master_read, pic_master_write, &hw->pic);
    exec.register_io(0x21, pic_master_read, pic_master_write, &hw->pic);
    exec.register_io(0xA0, pic_slave_read, pic_slave_write, &hw->pic);
    exec.register_io(0xA1, pic_slave_read, pic_slave_write, &hw->pic);

    exec.irq_check = pic_irq_check;
    exec.irq_ack   = pic_irq_ack;
    exec.irq_user  = &hw->pic;

    exec.register_io(0x40, PitState::io_read, PitState::io_write, &hw->pit);
    exec.register_io(0x41, PitState::io_read, PitState::io_write, &hw->pit);
    exec.register_io(0x42, PitState::io_read, PitState::io_write, &hw->pit);
    exec.register_io(0x43, PitState::io_read, PitState::io_write, &hw->pit);

    hw->pit.irq0  = hw->pic.irq_line(0);
    hw->sub_tick  = &exec.tick_counter;
    hw->pit.clock = {&hw->device_time, &exec.tick_counter};
    hw->nv2a.sub_tick = &exec.tick_counter;
    hw->misc.pit = &hw->pit;   // port 0x61: channel 2 gate and OUT

    hw->cmos.irq = hw->pic.irq_line(8);
    hw->cmos.device_clock = &hw->device_time;
    hw->cmos.device_hz = DEVICE_TICKS_PER_SECOND;
    hw->cmos.init();
    exec.register_io(0x70, CmosState::io_read, CmosState::io_write, &hw->cmos);
    exec.register_io(0x71, CmosState::io_read, CmosState::io_write, &hw->cmos);
    exec.register_io(0x72, CmosState::io_read, CmosState::io_write, &hw->cmos);
    exec.register_io(0x4D0, elcr_io_read, elcr_io_write, &hw->pic);
    exec.register_io(0x4D1, elcr_io_read, elcr_io_write, &hw->pic);

    exec.tick_fn       = hw_tick_callback;
    exec.tick_user     = hw;
    exec.tick_period   = DEVICE_STEPS_PER_TICK;

    exec.register_io(0x61, sysctl_read, sysctl_write, &hw->misc);
    exec.register_io(0x80, post_code_read, post_code_write, &hw->misc);
    exec.register_io(0xE9, debug_console_read, debug_console_write, nullptr, IO_COST_HOST);
    exec.register_io_range(0x3F8, 8, uart_io_read, uart_io_write, &hw->uart);   // COM1
    exec.register_io_range(0xCF8, 4, pci_io_read_cf8, pci_io_write_cf8, &hw->pci, IO_COST_PCI);
    exec.register_io_range(0xCFC, 4, pci_io_read_cfc, pci_io_write_cfc, &hw->pci, IO_COST_PCI);
    exec.register_io_range(0x00, 16, dma1_read, dma1_write, &hw->dma);
    exec.register_io_range(0xC0, 32, dma2_read, dma2_write, &hw->dma);
    exec.register_io_range(0x81, 15, dma_page_read, dma_page_write, &hw->dma);
    exec.register_io(0x92, port92_read, port92_write, &hw->port92);
    exec.register_io_range(0x2E, 2, open_bus_read, open_bus_write);   // SuperIO (debug kits only)

    hw->bars.add_io(0, 1, 1, 1, {{0, 16, SmbusState::io_read, SmbusState::io_write, &hw->smbus}}, IO_COST_PCI);
    hw->smbus2.empty_bus = true;
    hw->bars.add_io(0, 1, 1, 2, {{0, 16, SmbusState::io_read, SmbusState::io_write, &hw->smbus2}}, IO_COST_PCI);
    hw->smbus.irq = hw->pic.irq_line(11);
    hw->smbus.eeprom.clock = &hw->device_time;   // the EEPROM's write cycle
    hw->smbus.eeprom.clock_hz = DEVICE_TICKS_PER_SECOND;
    xbox_apply_board(hw, opts.board.board);
    hw->board = opts.board;
    hw->smbus.encoder.power_on(opts.video_encoder_custom ? opts.video_encoder : board_profile(opts.board.board).encoder);
    hw->smbus.encoder.written = hw_encoder_written;
    hw->smbus.encoder.written_user = hw;
    hw->video_standard_requested = opts.video_standard;
    hw->pal60_requested = opts.pal60;
    xbox_apply_video_standard(hw);
    hw->smbus.smc.av_pack   = opts.av_pack;
    // SMC power-off: the console stops; the CPU's run ends (the host reads
    // smc_power_request).  Reset and power cycle are left to the host.
    hw->smbus.smc.power_fn = [](void* e, uint8_t v) {
        if (v & chip::pic16lc_smc::POWER_SHUTDOWN) static_cast<Executor*>(e)->request_exit();
    };
    hw->smbus.smc.power_user = &exec;
    // The SMC's DVD tray is the drive's (primary slave).
    hw->smbus.smc.disc_present = [](void* u) { return static_cast<AtaController*>(u)->dvd.disc_inserted(); };
    hw->smbus.smc.tray_moved   = [](void* u, bool open) { static_cast<AtaController*>(u)->dvd.set_tray(open); };
    hw->smbus.smc.tray_user    = &hw->ide;

    for (uint16_t p = 0x1F0; p <= 0x1F7; p++)
        exec.register_io(p, ide_io_read, ide_io_write, &hw->ide);
    exec.register_io(0x3F6, ide_io_read, ide_io_write, &hw->ide);

    for (uint16_t p = 0x170; p <= 0x177; p++)
        exec.register_io(p, ide_io_read, ide_io_write, &hw->ide);
    exec.register_io(0x376, ide_io_read, ide_io_write, &hw->ide);
    // Their bus cycles follow the controller's timing registers.
    for (uint16_t p : { uint16_t(0x1F0), uint16_t(0x1F1), uint16_t(0x1F2), uint16_t(0x1F3), uint16_t(0x1F4),
                        uint16_t(0x1F5), uint16_t(0x1F6), uint16_t(0x1F7), uint16_t(0x3F6), uint16_t(0x170),
                        uint16_t(0x171), uint16_t(0x172), uint16_t(0x173), uint16_t(0x174), uint16_t(0x175),
                        uint16_t(0x176), uint16_t(0x177), uint16_t(0x376) })
        exec.set_io_cost_fn(p, hw_ide_pio_cost, hw);
    // IDE timing (after the network is set up: online, always accurate).
    hw->ide_timing = opts.ide_timing;
    if (hw->ide_timing == IdeTiming::Instant && !online_safe_allows("Instant IDE timing")) {
        hw->ide_timing = IdeTiming::Accurate;
        xlog::print(xlog::Level::info, "[ide] instant timing ignored: the network is on (accurate timing)\n");
    } else if (hw->ide_timing == IdeTiming::Instant) {
        xlog::print(xlog::Level::info, "[ide] instant timing: DMA and PIO take no bus time (not hardware timing)\n");
    }
    // Accurate: DMA transfers take their bus time (the channel tagged in
    // bit 0).  Instant: no clock, a transfer completes when it starts.
    if (hw->ide_timing == IdeTiming::Accurate) {
        hw->ide.set_dma_timing(&hw->device_time, hw_ide_dma_ticks, hw,
                               reinterpret_cast<void*>(reinterpret_cast<uintptr_t>(hw) | 1));
        hw->ide.hdd.mech_model = true;   // seek, rotation and media time of reads (drive_mechanics.hpp)
        hw->ide.dvd.mech_model = true;   // the DVD drive's too
    }

    // IDE Bus Master DMA (BAR4 = 0xFF60, 16 ports; relocatable)
    hw->bars.add_io(0, 9, 0, 4, {{0, 16, ide_bm_read, ide_bm_write, &hw->ide}}, IO_COST_PCI);

    // ACPI block (I/O 0x8000): PM1a, the PM timer (read from the device
    // clock), GPE0, GPIO.
    hw->acpi.clock = {&hw->device_time, &exec.tick_counter};
    hw->acpi.sci = hw->pic.irq_line(12);
    hw->acpi.vblank_count = &hw->nv2a.vblank_count;
    hw->smbus.smc.extsmi = [](void* a) { static_cast<AcpiState*>(a)->extsmi(); };
    hw->smbus.smc.extsmi_user = &hw->acpi;
    hw->bars.add_io(0, 1, 0, 0, {
        {0x00, 6, AcpiState::pm1a_read, AcpiState::pm1a_write, &hw->acpi},
        {0x08, 4, AcpiState::pmtmr_read, nullptr, &hw->acpi},
        {0x20, 4, AcpiState::gpe0_read, AcpiState::gpe0_write, &hw->acpi},
        {0xC0, 26, AcpiState::gpio_read, AcpiState::gpio_write, &hw->acpi},
        {0x06, 2, AcpiState::other_read, AcpiState::other_write, &hw->acpi},
        {0x0C, 0x14, AcpiState::other_read, AcpiState::other_write, &hw->acpi},
        {0x24, 0x9C, AcpiState::other_read, AcpiState::other_write, &hw->acpi},
        {0xDA, 0x26, AcpiState::other_read, AcpiState::other_write, &hw->acpi},
    });
    // No port is a pure read (Executor::add_pure_io_read: a value that only
    // changes with device ticks): the PM timer counts within a tick too.
    if (const char* ff = std::getenv("XERMU_POLL_FF")) exec.poll_fast_forward = std::atoi(ff) != 0;

    // NV2A PFIFO: the renderer's push buffer parser (on the CPU or the GPU,
    // src/gpu/nv2a_cpu_pusher.hpp / pushbuf_parse.glsl) is the sole method
    // dispatcher.  The NV2A thread is disabled: it would race with the
    // parser by advancing DMA_GET before the parser sees the push buffer
    // data.  Guest-visible DMA_GET comes back from the parser's state.
    // hw->nv2a_thread.start(&hw->nv2a, hw->ram, hw->ram_size);

    return hw;
}

} // namespace systems::xbox
