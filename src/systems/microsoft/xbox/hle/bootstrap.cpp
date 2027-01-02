// The machine's boot paths and run loop (bootstrap.hpp), compiled once
// into xermu_machine instead of into every program that boots a machine.
#include "systems/microsoft/xbox/hle/bootstrap.hpp"

namespace systems::inline microsoft::xbox {

bool boot_hle(XboxSystem& sys, const BootConfig& cfg,
                     std::function<void(const char*)> log)
{
    sys.patch_video_modes = 0;
    sys.state_id = SaveStateIdentity{};
    sys.state_id.kernel = "hle";
    if (!apply_ram_size(*sys.exec, cfg.options)) {
        xlog::print(xlog::Level::error, "[boot] unsupported RAM size %u MB\n", cfg.options.ram_size >> 20);
        return false;
    }
    auto say = [&](const char* msg) { if (log) log(msg); else xlog::print(xlog::Level::info, "%s\n", msg); };

    // HLE runs unpaged but titles use the contiguous (0x80000000) and
    // write-combined (0xF0000000) views of RAM directly (e.g. D3D's push
    // buffer setup).
    sys.exec->unpaged_aliases = true;
    // The kernel range shows the HLE kernel image (kernel_image.hpp), kept
    // at the top of RAM.
    const uint32_t kimage_pa = xbe::kernel_image_pa(sys.exec->ram_size);
    if (!sys.exec->set_unpaged_overlay(xbe::KIMAGE_VA, xbe::KIMAGE_SIZE, kimage_pa)) {
        say("[boot] cannot map the HLE kernel image");
        return false;
    }

    // A direct XISO boot: the image alone (no XBE path, or one inside it,
    // "<xiso>/name.xbe", after a relaunch): its default.xbe runs with D: on
    // the image, no dashboard needed.  An XBE path outside the image runs
    // instead; the image is in the drive when that XBE is the dashboard
    // (is_host_dashboard).
    // The disc may be in an archive, also named by an XBE in it
    // ("a.7z!/Game/default.xbe": that XBE, D: on its folder; "a.7z!/x.xbe":
    // D: on the archive's root).
    std::shared_ptr<xbe::XisoImage> xiso;
    std::string xbe_path = cfg.xbe_path;
    std::string disc_path = cfg.xiso_path;
    if (const std::string dir = archive_xbe_folder(disc_path); !dir.empty()) {
        if (xbe_path.empty()) xbe_path = std::string(xbe::HleFs::XISO_ROOT) + "/" + vfs::filename(disc_path);
        disc_path = dir;
    }
    const bool dashboard_hosts_disc = !disc_path.empty() && is_host_dashboard(xbe_path);
    if (!disc_path.empty() && (xbe_path.empty() || xbe::HleFs::in_image(xbe_path) || dashboard_hosts_disc)) {
        xiso = std::make_shared<xbe::XisoImage>();
        std::string err;
        if (!xiso->open(disc_path, err)) {
            say(("[boot] cannot use the XISO " + cfg.xiso_path + ": " + err +
                 (dashboard_hosts_disc ? "; the dashboard starts with the drive empty" : "")).c_str());
            // (The dashboard runs all the same, as a console's does with a
            // disc it cannot read.)
            if (!dashboard_hosts_disc) return false;
            xiso.reset();
        }
        if (xbe_path.empty()) xbe_path = std::string(xbe::HleFs::XISO_ROOT) + "/default.xbe";
    }

    // Load XBE file.
    std::vector<uint8_t> xbe_data;
    if (xiso && !dashboard_hosts_disc) {
        xbe::XisoImage::Entry e;
        if (xiso->lookup(xbe_path.substr(std::strlen(xbe::HleFs::XISO_ROOT)), e) && !e.dir && e.size) {
            xbe_data.resize(e.size);
            if (xiso->read(e, 0, xbe_data.data(), e.size) != e.size) xbe_data.clear();
        }
    } else {
        xbe_data = read_file_to_vec(cfg.xbe_path);
    }
    if (xbe_data.empty()) {
        say(xiso && !dashboard_hosts_disc ? "[boot] Failed to read the XBE from the XISO" : "[boot] Failed to read XBE file");
        return false;
    }
    // The title and its disc, for the save-state key (save_state.hpp).
    sys.state_id.program = sha1_detail::sha1_hex(xbe_data.data(), xbe_data.size());
    if (xiso)
        sys.state_id.disc = "xdvdfs root " + std::to_string(xiso->root().sector) + ":" + std::to_string(xiso->root().size) +
                            ", mastered " + std::to_string(xiso->timestamp());
    // Its section digests, before anything patches it: a failure names a
    // bad dump or a patched image in the log and in a stop's message.
    {
        const xbe::XbeIntegrity integrity = xbe::check_xbe_integrity(xbe_data.data(), xbe_data.size());
        sys.hle_heap.xbe_digest_failure = integrity.modified ? integrity.detail : std::string();
        if (integrity.modified)
            xlog::print(xlog::Level::warning, "[xbe] %s: the image may be a bad dump, or patched\n", integrity.detail.c_str());
    }
    if (xiso && dashboard_hosts_disc) {
        say(("[boot] XISO " + cfg.xiso_path + ": in the drive, the dashboard runs").c_str());
    } else if (xiso) {
        char msg[1024];
        snprintf(msg, sizeof msg, "[boot] XISO %s%s%s: %s from the image (XDVDFS at byte 0x%llX)", cfg.xiso_path.c_str(),
                 xiso->source() != cfg.xiso_path ? " -> " : "",
                 xiso->source() != cfg.xiso_path ? xiso->source().c_str() : "",
                 xbe_path.c_str() + std::strlen(xbe::HleFs::XISO_ROOT) + 1, (unsigned long long)xiso->partition_base());
        say(msg);
    }

    // The kernel pages the XBE image: its virtual addresses (from 0x10000)
    // are not its physical pages, and titles claim that physical memory
    // with MmAllocateContiguousMemoryEx (Halo: [0x61000, 0x19A6000)).  Here
    // the image's virtual range is a paged identity remap: its headers and
    // preloaded sections get RAM from the allocator (top-down: just below
    // the kernel image), any other section at XeLoadSection (image_load).
    // The physical RAM under that range is free.  Where the host cannot map
    // pages, the whole image goes to RAM just below the kernel image (a
    // linear remap), if it fits there.
    uint32_t image_lo = 0, image_size = 0, image_ram = 0;
    if (xbe_data.size() >= 0x110 && memcmp(xbe_data.data(), "XBEH", 4) == 0) {
        uint32_t base = 0, size_of_image = 0;
        memcpy(&base, xbe_data.data() + 0x104, 4);
        memcpy(&size_of_image, xbe_data.data() + 0x10C, 4);
        image_lo = base & ~0xFFFFu;
        const uint64_t hi = (uint64_t(base) + size_of_image + 0xFFFFu) & ~0xFFFFull;
        if (image_lo && hi > image_lo && hi <= kimage_pa) image_size = uint32_t(hi - image_lo);
    }
    // After a quick reboot, the pages the last image persisted stay where
    // they are: the image's pages go around them.
    const std::vector<const PersistedRange*> keep = persisted_ranges_to_keep(cfg, sys.exec->ram_size, kimage_pa);
    if (image_size) {
        image_ram = place_image_pages(kimage_pa, image_size, image_lo + image_size, keep);
        if (!sys.exec->set_identity_remap(image_lo, image_size, image_ram ? image_ram : Executor::NO_LINEAR_REMAP,
                                          true)) {
            say("[boot] cannot remap the XBE image");
            return false;
        }
    }
    // The HLE kernel runs with cycle time too, as the guest kernels do
    // (the P6 table, not yet calibrated against hardware);
    // XERMU_CYCLE_TIME=0 turns it off.
    XboxOptions options = cfg.options;
    options.cycle_time = true;
    options.board = choose_board(cfg, 0, xbe_kernel_build(xbe_data.data(), xbe_data.size()), xbe::HLE_KERNEL_VERSION.build, say);
    xbe::hle_kernel_build = options.board.kernel_build ? options.board.kernel_build : xbe::HLE_KERNEL_VERSION.build;
    sys.hw = xbox_setup(*sys.exec, options);
    // Community game patches the user enabled (game_patch_boot.hpp), applied
    // to the bytes read, never to the file; off while online.
    const xbe::patches::Planner patch_planner(xbe::patches::default_patch_dir());
    if (apply_game_patches(patch_planner, xbe_data, std::filesystem::path(xbe_path).filename().string(), say,
                           &sys.patch_video_modes))
        sys.state_id.patches = "patched XBE " + sha1_detail::sha1_hex(xbe_data.data(), xbe_data.size());
    // Device time under HLE is the time the guest's instructions take,
    // plus what run_step adds for a thread that waits or polls.  A kernel
    // call that ends a thread's turn, or an ISR or DPC returning, is not an
    // idle CPU: it must not fast-forward to the next interrupt as an HLT
    // does (up to 1024 ticks, ~1.4 ms, each: they took more than half of
    // the device time of Kabuki Warriors, which switches threads often, and its
    // movie ran at about 40 % speed).
    sys.exec->hle_halt_fast_forward = false;

    // Copy raw file into RAM at the load PA for load_xbe to parse.
    uint32_t load_pa = 0x1000;
    sys.exec->load_guest(load_pa, xbe_data.data(), xbe_data.size());

    // Parse XBE headers and map sections.
    sys.xbe_info = xbe::load_xbe(sys.exec->phys, sys.exec->ram_size, xbe_data.data(), xbe_data.size(), kimage_pa);
    // The loader wrote the image at its virtual addresses as physical ones:
    // move it to its pages (paged: kept aside until they have RAM), leaving
    // that physical RAM free.
    const bool image_paged = image_size && sys.exec->image_paged();
    std::vector<uint8_t> image_bytes;
    if (image_paged) image_bytes.assign(sys.exec->phys + image_lo, sys.exec->phys + image_lo + image_size);
    else if (image_size) memcpy(sys.exec->phys + image_ram, sys.exec->phys + image_lo, image_size);
    if (image_size) memset(sys.exec->phys + image_lo, 0, image_size);
    hle_kernel_time_setup(sys.hw, xbe::xbox_boot_system_time_from_host());
    sys.hle_heap.boot_system_time  = sys.hw->ke_boot_system_time;
    sys.hle_heap.hw_boot_system_time = &sys.hw->ke_boot_system_time;
    sys.hw->cmos.set_boot_time(sys.hw->ke_boot_system_time);
    // Files the title creates or changes carry its system time (HleFs::stamp).
    sys.hle_heap.fs.guest_now = [heap = &sys.hle_heap] { return heap->boot_system_time + heap->interrupt_time(); };
    if (!sys.xbe_info.valid) {
        say("[boot] XBE parsing failed");
        return false;
    }
    xbe::write_kernel_image(sys.exec->phys);
    load_title_keys(sys, cfg, xbe_data, say);

    char msg[256];
    snprintf(msg, sizeof(msg), "[boot] XBE entry=0x%08X sections=%u",
             sys.xbe_info.entry_point, sys.xbe_info.num_sections);
    say(msg);

    // Memory: the allocator hands out all RAM between the XBE image (its
    // virtual range; its physical pages are free memory, see above) and
    // the system's (image pages, HLE kernel image) top-down, as the
    // kernel's allocators do, so low physical memory stays free for the
    // fixed regions titles claim.  The main thread's stack (the size the
    // XBE asks for, in 64 KB units, 1 MB at most, like the kernel's) and its
    // KPCR come from it too.
    const uint32_t image_end =
        (sys.xbe_info.base_address + sys.xbe_info.image_size + 0xFFFFu) & ~0xFFFFu;
    constexpr uint32_t MAIN_STACK_GRANULE = 0x1'0000u;   // 64 KB units
    constexpr uint32_t MAIN_STACK_MIN     = 0x1'0000u;   // 64 KB
    constexpr uint32_t MAIN_STACK_MAX     = 0x10'0000u;  // 1 MB
    const uint32_t STACK_RESERVE = std::clamp<uint32_t>(
        (sys.xbe_info.stack_size + MAIN_STACK_GRANULE - 1) & ~(MAIN_STACK_GRANULE - 1),
        MAIN_STACK_MIN, MAIN_STACK_MAX);
    sys.hle_heap.reset(image_size ? image_lo : image_end);
    sys.hle_heap.set_ram(sys.exec->ram_size, sys.xbe_info.init_flags);
    if (image_size) {
        sys.hle_heap.image_pa_lo = image_lo;
        sys.hle_heap.image_pa_hi = image_lo + image_size;
        sys.hle_heap.set_reserve();
    }
    sys.hle_heap.ram_exec = sys.exec.get();
    sys.hle_heap.reserve_top(image_size && !image_paged ? image_ram : kimage_pa);
    // The contiguous view shows the HLE kernel image over the RAM at
    // KIMAGE_VA's physical address (the retail kernel's own frames, never
    // handed out on hardware): memory there would be returned as
    // 0x80000000 + PA (contiguous_va) and its stores would land in the image.
    sys.hle_heap.reserve_range(xbe::KIMAGE_VA - CONTIGUOUS_MEMORY_BASE, xbe::KIMAGE_SIZE);
    // The persisted pages, back at their physical addresses (after the
    // loader, which used low RAM as scratch), allocated and still persisted;
    // the saved frame buffer address with them.
    for (const PersistedRange* r : keep) {
        const uint32_t size = uint32_t(r->data.size());
        claim_physical(sys.hle_heap, r->pa, size);
        memcpy(sys.exec->phys + r->pa, r->data.data(), size);
        for (uint32_t p = r->pa >> 12; p < (r->pa + size) >> 12; ++p) sys.hle_heap.persisted_pages.insert(p);
    }
    if (image_size && !load_image_pages(sys, image_lo, image_size, xbe_data, image_bytes)) {
        say("[boot] no RAM for the XBE image's preloaded sections");
        return false;
    }
    // An access to it the window does not take (a page it does not map, a
    // patched MMIO site): Executor::image_region_read.
    if (image_size)
        sys.hw->mmio.add(image_lo, image_size, Executor::image_region_read, Executor::image_region_write,
                         sys.exec.get());
    if (cfg.av_saved_data) {
        const uint32_t fb_page = unpaged_alias(sys.exec->ctx, cfg.av_saved_data) >> 12;
        if (sys.hle_heap.persisted_pages.count(fb_page)) sys.hle_heap.av_saved_data = cfg.av_saved_data;
    }
    if (!keep.empty()) {
        snprintf(msg, sizeof(msg), "[boot] quick reboot: %zu persisted ranges kept, saved frame buffer %08X",
                 keep.size(), sys.hle_heap.av_saved_data);
        say(msg);
    }
    // The title's main thread: a system thread like any other (the kernel
    // starts the XBE on one, PsCreateSystemThreadEx), given its stack, KPCR
    // and TLS by the scheduler (materialize_thread).  It returns into
    // PsTerminateSystemThread.
    sys.exec->ctx.eflags = 0x0000'0202;
    sys.exec->ctx.gs_base = 0;
    // Control registers as a console's title reads them (Emusyne hardware
    // research, kernel 5838: CR0 80010031h, CR4 610h): CR0 PE, ET, NE and
    // WP (PG reads set: Executor's MOV from CR0 under HlePaging); CR4 PSE,
    // OSFXSR and OSXMMEXCPT.  WP and PSE do nothing with paging off.
    sys.exec->ctx.cr0 = 0x0001'0031u;
    sys.exec->ctx.cr4 = 0x0000'0610u;
    xbe::ps_create_thread(sys.hle_heap, *sys.exec,
                          xbe::PendingThread{hle_title_start(sys, patch_planner, xbe_data, say), 0, STACK_RESERVE,
                                             xbe::xbe_tls_data_size(*sys.exec, sys.xbe_info.tls_addr)},
                          false);

    // Write HLE stubs and install handler.
    xbe::write_hle_stubs(sys.exec->phys);
    sys.hle_heap.set_xbe_path(xbe_path);
    // DSP DMA warning (apu.hpp): the image's physical pages.
    sys.hw->apu.image_lo = image_size && !image_paged ? image_ram : sys.xbe_info.base_address;
    sys.hw->apu.image_hi = image_size && !image_paged ? image_ram + image_size : image_end;
    const std::string& xbe_dir = sys.hle_heap.xbe_directory;

    // ---- Xbox devices and drive letters ----
    // D: is the title media (the XBE's directory, or an XISO's), the
    // hard disk partitions live under cfg.hdd_dir.  XAPI links T:, U: and
    // Z: itself (IoCreateSymbolicLink) when the title starts.
    const bool dashboard = setup_hle_fs(sys, cfg, xbe_dir);
    // A reboot without a launch path starts C:\xboxdash.xbe: there, or
    // installed from the dashboard sources then (plan_relaunch).
    {
        std::error_code ec;
        const xbe::HleFs::Resolved r = sys.hle_heap.fs.resolve(xbe::DASHBOARD_NT_PATH);
        sys.hle_heap.relaunch.dashboard_available =
            !cfg.dashboards.empty() || (!r.host.empty() && std::filesystem::is_regular_file(r.host, ec));
    }
    // (A dashboard from an archive was installed on C:; the drive stays
    // empty.  A host dashboard given a disc has it in the drive.)
    if (xiso && (dashboard_hosts_disc || !(dashboard && !xbe::HleFs::in_image(sys.hle_heap.xbe_path))))
        sys.hle_heap.fs.set_dvd_image(xiso);
    else if (dashboard_hosts_disc)
        sys.hle_heap.fs.set_dvd_none();   // (a disc it cannot read)
    // The SMC's tray is the title media's drive: the HLE kernel reads its
    // disc from HleFs, not through the IDE drive (the frontend swaps discs
    // there while the tray is open).
    sys.hw->smbus.smc.disc_present = [](void* u) { return static_cast<xbe::HleFs*>(u)->dvd_medium(); };
    sys.hw->smbus.smc.tray_moved   = [](void* u, bool open) { static_cast<xbe::HleFs*>(u)->set_dvd_tray(open); };
    sys.hw->smbus.smc.tray_user    = &sys.hle_heap.fs;
    sys.hle_heap.fs.set_dvd_tray(sys.hw->smbus.smc.tray_open);
    // XeImageFileName, as the kernel sets it (the dashboard keeps its own).
    if (!dashboard) {
        std::string image = cfg.image_nt_path;
        // XERMU_XKERNEL_LAUNCH_PATH (as with oxkrnl, xkernel_boot.hpp) names
        // the XBE as if it had been launched from there, e.g.
        // \Device\Harddisk0\Partition1\default.xbe.  D: is then the image's
        // directory, as for a title the kernel launches from the hard disk
        // (the Xbox kernel test suite writes its log to D:).  A copy of the
        // XBE is put there on the hard disk if none is, so D:\<name> opens.
        if (const char* launch = getenv("XERMU_XKERNEL_LAUNCH_PATH"); launch && *launch && image.empty()) {
            image = launch;
            const xbe::HleFs::Resolved r = sys.hle_heap.fs.resolve(image);
            std::error_code ec;
            if (r.device >= 0 && !r.host.empty() && sys.hle_heap.fs.device_partition(r.device) >= 1 &&
                !std::filesystem::exists(r.host, ec)) {
                std::filesystem::create_directories(std::filesystem::path(r.host).parent_path(), ec);
                std::filesystem::copy_file(cfg.xbe_path, r.host, ec);
            }
            const size_t dir = image.find_last_of('\\');
            if (dir != std::string::npos && dir > 0)
                xbe::io_create_symbolic_link(sys.hle_heap, "\\??\\D:", image.substr(0, dir));
            xlog::print(xlog::Level::info, "[boot] launch path %s (%s)\n", launch, r.host.c_str());
        }
        if (image.empty() && (cfg.xiso_path.empty() || xiso))
            image = "\\Device\\CdRom0\\" + std::filesystem::path(xbe_path).filename().string();
        if (!image.empty()) xbe::set_image_file_name(*sys.exec, image);
    }

    // The system region (0xD0000000-0xEFFFFFFF): the pages the HLE maps
    // there (Executor::map_system_page) for an access the JIT emulates
    // through the MMIO path instead of resolving it; unmapped ones float.
    sys.hw->mmio.remove(SYSTEM_VA_BASE);
    sys.hw->mmio.add(SYSTEM_VA_BASE, SYSTEM_VA_SIZE, Executor::system_region_read, Executor::system_region_write,
                     sys.exec.get());
    // The paged user range (Executor::map_user_page), the same way.
    sys.hw->mmio.remove(USER_PAGED_BASE);
    sys.hw->mmio.add(USER_PAGED_BASE, USER_PAGED_SIZE, Executor::user_region_read, Executor::user_region_write,
                     sys.exec.get());

    // Page tables a title edits itself (Fable): applied to the paged user range.
    sys.hle_paging = xbe::HlePaging{};
    sys.hle_paging.alloc_page = [](void* u) { return static_cast<xbe::XbeHeap*>(u)->alloc(0x1000, 0x1000, true); };
    sys.hle_paging.alloc_user = &sys.hle_heap;
    sys.hle_paging.kernel_gate = xbe::hle_stub_addr(xbe::ORD_KeBugCheck);   // a fault the title passes on
    sys.hle_paging.attach(*sys.exec);

    sys.exec->hle_handler = xbe::default_hle_handler;
    sys.exec->hle_exception = xbe::hle_exception_handler;
    sys.exec->hle_user    = &sys.hle_heap;
    // Kernel call time (hle_call_cost.hpp) also skips loops that poll only
    // a time query, their iterations charged.
    if (sys.hle_heap.call_time || xbe::HLE_CALL_TIME_DEFAULT) sys.exec->hle_pure_call = xbe::hle_pure_time_query;
    sys.exec->irq_check   = hle_irq_check;   // device interrupts: see run_step
    sys.exec->irq_user    = &sys;
    sys.hle_heap.nv2a_ptr = &sys.hw->nv2a;
    // PRAMIN as the hardware maps it (the last MB of RAM, top down), where
    // MmClaimGpuInstanceMemory reports the instance memory.
    sys.hw->nv2a.pramin_reversed = true;
    sys.hw->nv2a.pramin_top = sys.exec->ram_size;
    sys.hw->nv2a.pmc_regs[systems::xbox::pmc::ENABLE / 4] = systems::xbox::pmc::ENABLE_LAUNCH;   // as the kernel leaves it
    hle_launch_pic_acpi(*sys.hw);
    sys.hle_heap.smbus_ptr = &sys.hw->smbus;   // HalRead/WriteSMBusValue reach the SMBus devices
    sys.hle_heap.cmos_ptr = &sys.hw->cmos;
    sys.hle_heap.set_refresh = [](void* u, uint64_t num, uint64_t den, uint32_t lines) {
        xbox_set_refresh(static_cast<XboxHardware*>(u), num, den, lines);
    };
    sys.hle_heap.set_refresh_user = sys.hw;
    {
        // As the kernel's HAL start-up (nboxkrnl HalpInitSMCstate /
        // HalInitSystem): HalBootSMCVideoMode is the SMC's AV pack at boot,
        // and the SMC reports its events (INTERRUPT_ENABLE 1; run_step
        // services them, hle_service_smc).
        uint32_t pack = 0;
        if (xbe::hle_smbus_transact(&sys.hw->smbus, 0x21, chip::pic16lc_smc::AV_PACK, false, false, &pack) == 0)
            memcpy(xbe::pptr(*sys.exec, xbe::KDATA_HalBootSMCVideoMode()), &pack, 4);
        uint32_t one = 1;
        xbe::hle_smbus_transact(&sys.hw->smbus, 0x20, chip::pic16lc_smc::INTERRUPT_ENABLE, false, true, &one);
    }
    {
        // XboxHardwareInfo as the kernel fills it at boot: NV2A PMC_BOOT_0's
        // low byte, the LPC bridge's PCI revision ID, flags from that, the
        // flash's BIOS version byte, a GPIO port and the PEXTDEV straps
        // (xboxkrnl/hardware_info.hpp).
        namespace sx = systems::xbox;
        constexpr uint32_t PEXTDEV_STRAPS = 0x101000;
        uint8_t* info = xbe::pptr(*sys.exec, xbe::KDATA_XboxHardwareInfo());
        const uint8_t mcp = sys.hw->pci.config[0][1][0][sx::pci_cfg::REVISION];
        const uint32_t straps = sx::nv2a_read(sx::NV2A_BASE + PEXTDEV_STRAPS, 4, &sys.hw->nv2a);
        const uint8_t gpio = uint8_t(AcpiState::gpio_read(xboxkrnl::GPIO_CE_PORT, 1, &sys.hw->acpi));
        const uint32_t flags = xboxkrnl::hardware_flags(xbe::hle_kernel_build,
                                                        sys.hw->flash.data[xboxkrnl::BIOS_VERSION_OFFSET], gpio, mcp,
                                                        straps);
        memcpy(info, &flags, 4);
        info[4] = uint8_t(sys.hw->nv2a.pmc_regs[sx::pmc::BOOT_0 / 4]);
        info[5] = mcp;
    }
    sys.hle_heap.nvnet = &sys.hw->nvnet;    // PhyInitialize / PhyGetLinkState
    load_eeprom(sys, cfg, say);   // with the saved user settings and the video modes
    load_public_key(sys, cfg, say);
    sys.hle_heap.device_clock = &sys.hw->device_time;   // kernel time (KeQuery*)
    // Accurate IDE timing: the title media's reads take the DVD drive's
    // time, on the IDE device's model of the drive (drive_mechanics.hpp).
    sys.hle_heap.dvd_mech = nullptr;
    sys.hle_heap.hdd_mech = sys.hw->ide.hdd.mech_model ? &sys.hw->ide.hdd.hdd_mech : nullptr;   // the hard disk's likewise
    if (sys.hw->ide.dvd.mech_model) {
        sys.hw->ide.dvd.dvd_mech.xbox_disc = true;   // the title media: an Xbox disc's game partition
        sys.hle_heap.dvd_mech = &sys.hw->ide.dvd.dvd_mech;
        // The kernel loads the launch XBE from the title media before its
        // entry point runs, as oxkrnl's loader reads it (xbe.cpp): the
        // path's directory sectors, the image header, the headers, then
        // each preload section; the title's threads start when the drive has
        // them (run_step).  ASSUMPTION: the retail loader reads the same
        // ranges (not measured), through the file system cache as a
        // buffered file (XDVDFS_READS_THROUGH_FSCACHE).
        auto& fs = sys.hle_heap.fs;
        uint64_t xs = 0, xn = 0;
        if (fs.dvd_file_extent(xbe_path, xs, xn) && xbe_data.size() >= 0x124) {
            const uint64_t now = sys.hw->device_time;
            uint64_t ready = now;
            auto read = [&](uint64_t off, uint64_t len) {
                if (!len || off >= xn) return;
                xbe::HleFs::DvdExtent e;
                e.disc_offset = xs + off;
                e.length = (uint32_t)std::min<uint64_t>(len, xn - off);
                ready = std::max(ready, xbe::hle_dvd_drive_ready(sys.hle_heap, e, now));
            };
            std::string rel;
            if (const xbe::XisoImage* img = fs.dvd_image_of(xbe_path, rel)) {
                std::vector<uint32_t> sectors;
                xbe::XisoImage::Entry e;
                img->lookup(rel, e, &sectors);
                ready = std::max(ready, xbe::hle_dvd_sectors_ready(sys.hle_heap, sectors, now));
            }
            uint32_t size_of_headers, num_sections, sections_va, base;
            memcpy(&base, xbe_data.data() + 0x104, 4);
            memcpy(&size_of_headers, xbe_data.data() + 0x108, 4);
            memcpy(&num_sections, xbe_data.data() + 0x11C, 4);
            memcpy(&sections_va, xbe_data.data() + 0x120, 4);
            read(0, 0x178);                                     // the image header (XbeImageHeader)
            read(0, size_of_headers);
            const uint64_t sh = uint64_t(sections_va) - base;   // section headers, 0x38 bytes each
            for (uint32_t i = 0; i < num_sections && sh + 0x38ull * (i + 1) <= xbe_data.size(); ++i) {
                const uint8_t* p = xbe_data.data() + sh + 0x38ull * i;
                uint32_t flags, vsize, raw, rsize;
                memcpy(&flags, p, 4);
                memcpy(&vsize, p + 8, 4);
                memcpy(&raw, p + 0x0C, 4);
                memcpy(&rsize, p + 0x10, 4);
                if (flags & 0x2u) read(raw, std::min(rsize, vsize));   // XBE_SECTION_PRELOAD
            }
            sys.hle_heap.boot_ready_at = ready;
        }
    }
    // After a relaunch: the launch data page the last image wrote (the
    // kernel keeps it across the quick reboot), in contiguous memory.
    if (cfg.launch_data_page.size() == xbe::LAUNCH_DATA_PAGE_SIZE)
        xbe::restore_launch_data_page(sys.hle_heap, *sys.exec, cfg.launch_data_page.data());
    xbe::watch_kernel_image(*sys.exec);     // report kernel patches

    snprintf(msg, sizeof(msg), "[boot] HLE kernel image: 0x%08X-0x%08X at RAM 0x%08X (stubs 0x%08X, data 0x%08X)",
             xbe::KIMAGE_VA, xbe::KIMAGE_VA + xbe::KIMAGE_USED - 1, kimage_pa,
             xbe::hle_stub_addr(0), xbe::hle_guest_addr(xbe::KDATA_BASE));
    say(msg);

    sys.state_id.hle_call_time = sys.hle_heap.call_time ? "on" : "off";
    sys.entry_eip = sys.xbe_info.entry_point;
    sys.running = true;
    return true;
}

bool boot_lle(XboxSystem& sys, const BootConfig& cfg,
                     std::function<void(const char*)> log)
{
    sys.patch_video_modes = 0;
    // For the save-state key: the flash's and MCPX ROM's hashes are the
    // boot mark's (save_state_mark_boot).
    sys.state_id = SaveStateIdentity{};
    sys.state_id.kernel = "bios";
    if (!apply_ram_size(*sys.exec, cfg.options)) {
        xlog::print(xlog::Level::error, "[boot] unsupported RAM size %u MB\n", cfg.options.ram_size >> 20);
        return false;
    }
    auto say = [&](const char* msg) { if (log) log(msg); else xlog::print(xlog::Level::info, "%s\n", msg); };

    // The kernel in flash is a guest kernel: cycle time, as for the others
    // (the P6 table, not yet calibrated against hardware);
    // XERMU_CYCLE_TIME=0 turns it off.
    XboxOptions options = cfg.options;
    options.cycle_time = true;
    {   // A known BIOS fixes the board by its kernel build, a known MCPX ROM by its generation.
        const std::vector<uint8_t> bios = read_file_to_vec(cfg.bios_path);
        const KnownImage* k = bios.empty() ? nullptr : known_image(bios.data(), bios.size());
        uint8_t boot_rom = 0;
        if (!cfg.mcpx_path.empty()) {
            const std::vector<uint8_t> rom = read_file_to_vec(cfg.mcpx_path);
            const KnownImage* m = rom.empty() ? nullptr : known_image(rom.data(), rom.size());
            if (m && m->kind == KnownKind::mcpx10_rom) boot_rom = 10;
            if (m && m->kind == KnownKind::mcpx11_rom) boot_rom = 11;
        }
        options.board = choose_board(cfg, k ? k->kernel_build : 0, 0, 0, say, boot_rom);
    }
    sys.hw = xbox_setup(*sys.exec, options);
    // PRAMIN as the hardware maps it (the last MB of RAM, top down), as for
    // the guest kernels: the kernel in flash writes instance memory through
    // the PRAMIN window beyond the first 64 KB (its semaphore DMA object),
    // and the pushers read it from RAM.
    sys.hw->nv2a.pramin_reversed = true;
    sys.hw->nv2a.pramin_top = sys.exec->ram_size;
    // The RTC at the host's time, or at XERMU_BOOT_TIME for reproducible
    // runs (as HLE boots).
    sys.hw->cmos.set_boot_time(xbe::xbox_boot_system_time_from_host());
    if (!attach_dvd_image(sys, cfg, say)) return false;
    sys.hw->smbus.eeprom_before_read = lle_eeprom_before_read;
    sys.hw->smbus.eeprom_user        = &sys;
    // No EEPROM import here: the built-in one, with the install's MAC.
    apply_console_mac(sys, cfg, false, say);

    if (!sys.hw->flash.load_bios(cfg.bios_path.c_str())) {
        say("[boot] Failed to load BIOS image");
        return false;
    }
    // Which known image each supplied file is (known_images.hpp: hashes only).
    auto known_name = [](const std::string& path) -> const char* {
        const std::vector<uint8_t> d = read_file_to_vec(path);
        const char* n = d.empty() ? nullptr : known_image_name(d.data(), d.size());
        return n ? n : "unknown";
    };
    const char* bios_name = known_name(cfg.bios_path);
    {
        char msg[160];
        snprintf(msg, sizeof msg, "[boot] BIOS loaded into flash (%s)", bios_name);
        say(msg);
    }

    // --- Restore inner RC4 key if provided ---
    // Pre-decrypted BIOS dumps often have the inner key at flash offset
    // 0x3FF9C NOP-filled (0x90) to prevent key redistribution.  If the
    // correct 16-byte inner key is supplied, write it into the flash to
    // restore the 2BL's kernel verification + decryption chain.
    if (!cfg.inner_key_path.empty()) {
        auto ik = read_file_to_vec(cfg.inner_key_path);
        if (ik.size() == 16) {
            constexpr uint32_t INNER_KEY_OFF = 0x3FF9C;
            memcpy(sys.hw->flash.data + INNER_KEY_OFF, ik.data(), 16);
            // Mirror into all 4 copies
            for (uint32_t m = 1; m < 4; ++m)
                memcpy(sys.hw->flash.data + m * 0x40000 + INNER_KEY_OFF,
                       ik.data(), 16);
            say("[boot] Inner RC4 key restored in flash");
        } else {
            char msg[256];
            snprintf(msg, sizeof(msg),
                     "[boot] Inner key file must be 16 bytes (got %zu)",
                     ik.size());
            say(msg);
        }
    }

    // --- An MCPX ROM: the machine runs it from the reset vector ---
    if (!cfg.mcpx_path.empty()) {
        if (!sys.hw->mcpx_rom.load(cfg.mcpx_path.c_str())) {
            say("[boot] Failed to load MCPX ROM");
            return false;
        }
        if (!sys.exec->interpret_real_mode_boot()) {
            say("[boot] The MCPX ROM's real-mode start failed");
            return false;
        }
        char msg[160];
        snprintf(msg, sizeof msg, "[boot] MCPX ROM loaded (%s); running it from 0x%08X", known_name(cfg.mcpx_path),
                 sys.exec->ctx.eip);
        say(msg);
        sys.entry_eip = sys.exec->ctx.eip;
        sys.running = true;
        return true;
    }

    // --- Else its model (mcpx_boot.hpp), with the 2BL key from a file ---
    uint8_t rc4_key[MCPX_KEY_LEN] = {};
    bool have_key = false;
    if (!cfg.rc4_key_path.empty()) {
        auto key_data = read_file_to_vec(cfg.rc4_key_path);
        if (key_data.size() != MCPX_KEY_LEN) {
            char msg[256];
            snprintf(msg, sizeof(msg), "[boot] RC4 key file must be %u bytes (got %zu)", MCPX_KEY_LEN,
                     key_data.size());
            say(msg);
            return false;
        }
        memcpy(rc4_key, key_data.data(), MCPX_KEY_LEN);
        have_key = true;
        char msg[160];
        snprintf(msg, sizeof msg, "[boot] RC4 key loaded from key file (%s)", known_name(cfg.rc4_key_path));
        say(msg);
    }

    // --- The MCPX: X-codes, then the 2BL when the key decrypts it ---
    std::vector<uint8_t> bl2(BL2_SIZE);
    const bool bl2_ok = have_key && decrypt_2bl(sys.hw->flash.data, FlashState::SIZE, rc4_key, bl2.data());
    if (have_key && !bl2_ok) {
        // Why: a different key (retail and debug 2BL keys differ), or a BIOS
        // for MCPX 1.1 consoles, whose ROM checks the flash's top 512 bytes
        // instead of decrypting a 2BL (not modelled without the ROM).
        const bool retail_key = !strcmp(known_name(cfg.rc4_key_path), KNOWN_RC4_KEY_RETAIL);
        say(retail_key ? "[boot] The retail MCPX 1.0 key does not decrypt this BIOS's 2BL: it may need the debug key, "
                         "or it is a BIOS for MCPX 1.1 consoles (pass their MCPX 1.1 ROM with --mcpx)"
                       : "[boot] This key is not the retail MCPX 1.0 key, and it does not decrypt this BIOS's 2BL");
        say("[boot] Booting it as an open BIOS");
    }
    uint32_t entry = 0;
    const XcodeResult xr = mcpx_boot_open_bios(*sys.exec, *sys.hw, &entry);
    char msg[160];
    snprintf(msg, sizeof msg, "[boot] X-codes: %u executed, %s at 0x%08X", xr.steps,
             xr.ended ? "ended" : "did not end", xr.pc);
    say(msg);
    if (!xr.ended) return false;
    if (bl2_ok) {
        memcpy(gptr(*sys.exec, BL2_LOAD_ADDR), bl2.data(), BL2_SIZE);
        memcpy(&entry, bl2.data(), 4);
        sys.exec->ctx.eip = entry;
        snprintf(msg, sizeof msg, "[boot] 2BL decrypted to 0x%08X; entering it at 0x%08X", BL2_LOAD_ADDR, entry);
    } else {
        snprintf(msg, sizeof msg, "[boot] MCPX ROM hidden; continuing at 0x%08X", entry);
    }
    say(msg);
    sys.entry_eip = entry;
    sys.running = true;
    return true;
}

bool run_step(XboxSystem& sys, uint32_t max_steps) {
    if (!sys.running) return false;

    // --- Helper: promote pending threads to live thread slots ---
    auto promote_pending = [&]() {
        while (!sys.hle_heap.pending_threads.empty()) {
            xbe::PendingThread t = sys.hle_heap.pending_threads.front();
            sys.hle_heap.pending_threads.erase(sys.hle_heap.pending_threads.begin());
            materialize_thread(sys, t);
        }
    };

    // --- Promote any pending threads queued before this call ---
    promote_pending();

    // --- Initialize thread 0 from current CPU state if needed ---
    if (sys.threads.empty()) {
        // First call: the main thread becomes thread 0.
        ThreadSlot main_t;
        memcpy(main_t.gp, sys.exec->ctx.gp, sizeof(main_t.gp));
        main_t.eip     = sys.started ? sys.exec->ctx.eip : sys.entry_eip;
        main_t.eflags  = sys.exec->ctx.eflags;
        main_t.fs_base = sys.exec->ctx.fs_base;
        main_t.alive   = true;
        if (sys.started) sys.exec->save_fpu_state(main_t.fpu);
        else sys.exec->load_fpu_state(main_t.fpu);   // a new thread's (control word 027F)
        sys.threads.push_back(main_t);
        sys.current_thread = 0;
    } else if (sys.current_thread < 0) {
        // The main thread boot_hle queued as a system thread: its context is
        // loaded before an ISR or DPC runs on its stack (with none loaded, the
        // first ISR pushed below ESP 0).
        sys.current_thread = 0;
        sys.restore_thread(0);
    }
    sys.started = true;

    // --- The kernel still loads the launch XBE (drive timing): nothing of
    // the title runs yet, no thread and no ISR, DPC or timer of its (the
    // thread contexts are not loaded: an ISR called now would run on no
    // stack).  The SMC is served; a power button pressed meanwhile shuts
    // down at once ---
    if (sys.hw->device_time < sys.hle_heap.boot_ready_at && !sys.hle_heap.shutdown_requested) {
        hle_service_smc(sys);
        if (sys.exec->tick_fn)
            for (uint64_t t = 0, n = std::min<uint64_t>(716, sys.hle_heap.boot_ready_at - sys.hw->device_time); t < n; ++t)
                sys.exec->tick_fn(sys.exec->tick_user);
        return true;
    }

    // --- Title media reads the drive has finished (drive timing) ---
    xbe::hle_complete_dvd_reads(*sys.exec, sys.hle_heap, sys.hw->device_time);

    // --- Device interrupts: call the connected ISR while its device's
    // interrupt is pending: the NV2A (bus level 3; vblank, for D3D), the
    // APU (level 5; DirectSound's voice notifications), the USB host
    // controllers (levels 1 and 9; XAPI's USB stack), the AC'97
    // controller (level 6; DirectSound's output buffer service) and the NIC
    // (level 4; XNet's driver).  The ISR runs on the
    // current thread's stack, like a DPC, and queues its DPC for the loop
    // below.  The lines are level triggered: one that a DPC raises or
    // unmasks again is taken before the thread runs on, as on hardware,
    // where the interrupt preempts the DPC.  (D3D's DPC acknowledges a
    // software method trap, the pusher reaches the next one, and the DPC
    // re-enables the NV2A interrupt; the main thread then reuses push
    // buffer memory right behind that trap.)
    // The ISRs run at their interrupt object's IRQL, the DPCs at
    // DISPATCH_LEVEL.  An interrupt at or below the interrupted thread's
    // IRQL is held (pending: KfLowerIrql takes it when the thread lowers its
    // IRQL below it); a thread that waits is not running, so nothing is held
    // for it.
    Executor& ex = *sys.exec;
    const uint32_t irql_fs = ex.ctx.fs_base;
    const uint8_t thread_irql = xbe::hle_irql(ex, irql_fs);
    const uint8_t irql = sys.waiting.count(irql_fs) ? 0 : thread_irql;
    // An ISR or a DPC runs to its end (its return to HLE_CALLBACK_RETURN
    // halts the run), however long it is: a run that stops at the step limit
    // or at a spin-wait goes on from where it stopped, as on hardware, where
    // the devices keep running meanwhile (a tick passes before a wait loop
    // is entered again; the run loop ticks by itself otherwise).  Left
    // half-way, pbkit's DPC never gave PGRAPH its FIFO access back nor
    // re-enabled the interrupt.  The bound only keeps a routine that never
    // returns from holding the host.
    auto run_to_end = [&](uint32_t routine, const char* what) {
        constexpr int MAX_ROUNDS = 4096;
        uint32_t eip = routine;
        struct InCallback {
            bool& flag;
            explicit InCallback(bool& f) : flag(f) { flag = true; }
            ~InCallback() { flag = false; }
        } in_callback(sys.in_callback);
        for (int round = 0; round < MAX_ROUNDS; ++round) {
            const RunExit why = sys.exec->run(eip, max_steps);
            if (why == RunExit::halted || sys.exec->ctx.halted) return;
            if (why == RunExit::yielded && sys.exec->tick_fn) sys.exec->tick_fn(sys.exec->tick_user);
            eip = sys.exec->ctx.eip;
        }
        if (!sys.callback_overrun_logged)
            xlog::print(xlog::Level::warning, "[hle] %s %08X did not return within %d scheduler steps: left where it stood\n",
                        what, routine, MAX_ROUNDS);
        sys.callback_overrun_logged = true;
    };
    auto call_isr = [&](uint32_t level) {
        auto it = sys.hle_heap.isrs.find(level);
        if (it == sys.hle_heap.isrs.end()) return false;
        const uint8_t isr_irql = xbe::hle_isr_irql(ex, it->second.object, level);
        if (isr_irql <= irql) {
            xbe::hle_set_irql_pending(ex, xbe::hle_irql_pending(ex) | (1u << isr_irql));
            return false;
        }
        xbe::hle_set_irql(ex, irql_fs, isr_irql);
        uint32_t esp = sys.exec->ctx.gp[GP_ESP];
        auto push = [&](uint32_t v) {
            esp -= 4;
            xbe::gwrite(*sys.exec, esp, &v, 4);
        };
        push(it->second.context);
        push(it->second.object);
        push(xbe::hle_stub_addr(xbe::HLE_CALLBACK_RETURN));  // ends the run
        sys.exec->ctx.gp[GP_ESP] = esp;
        sys.exec->ctx.halted = false;
        sys.exec->ctx.stop_reason = StopReason::none;
        xbe::hle_clear_direction_flag(*sys.exec);
        run_to_end(it->second.routine, "ISR");
        xbe::hle_set_irql(ex, irql_fs, thread_irql);
        return true;
    };
    auto line_pending = [&](uint32_t level) { return hle_line_pending(sys, level); };
    // The first delivery takes every pending line; later ones only a line
    // that was not still pending when its ISR last returned (an ISR that
    // leaves its line asserted is not called again in this step).
    struct Line { uint32_t level; bool after_isr; };
    Line lines[] = {{3, false}, {5, false}, {1, false}, {9, false}, {6, false}, {4, false}};
    auto deliver = [&](bool first) {
        bool any = false;
        for (Line& l : lines) {
            if (!line_pending(l.level)) { l.after_isr = false; continue; }
            if (!first && l.after_isr) continue;
            const bool called = call_isr(l.level);
            l.after_isr = !called || line_pending(l.level);
            any |= called;
        }
        return any;
    };
    // Device time passes in ticks; an advance ends early at an interrupt,
    // as an idle CPU wakes for one: a line with a connected ISR that rises
    // ends it, so the next step calls the ISR within a device tick.  (Run
    // to its end, the blocked-step advance below delayed the APU's front-end
    // traps, which DirectSound's ISR resumes, by up to 1.5 audio frames
    // each; the SE skips a frame while the front end is trapped.)
    // (`busy`: lines that do not end it.)
    auto advance = [&](uint64_t ticks, uint32_t busy = 0) {
        if (!sys.exec->tick_fn) return;
        uint32_t seen = sys.irq_lines_seen;
        for (uint64_t t = 0; t < ticks; ++t) {
            sys.exec->tick_fn(sys.exec->tick_user);
            if (sys.hle_heap.isrs.empty()) continue;
            const uint32_t lines = hle_pending_lines(sys);
            if (lines & ~seen & ~busy) break;
            seen = lines;
        }
        sys.irq_lines_seen = seen;
    };
    auto& nv = sys.hw->nv2a;
    const uint32_t gpu_get_before = nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4];

    sys.in_isr_phase = true;   // ISRs and DPCs run to their end (hle_irq_check)
    sys.hle_heap.in_dispatch = true;   // KeInsertQueueDpc queues
    deliver(true);

    // --- Kernel timers that are due: signaled, their DPCs queued (by the
    // DISPATCH interrupt: held at DISPATCH_LEVEL and above) ---
    const bool dispatch = irql < 2;
    if (dispatch) {
        xbe::hle_fire_timers(sys.hle_heap, sys.exec->phys, sys.exec->ram_size, sys.hle_heap.boot_system_time, sys.exec->ctx);
        xbe::hle_set_irql_pending(ex, xbe::hle_irql_pending(ex) & ~4u);
    } else if (!sys.hle_heap.pending_dpcs.empty() || sys.hle_heap.timer_due(sys.hle_heap.interrupt_time())) {
        xbe::hle_set_irql_pending(ex, xbe::hle_irql_pending(ex) | 4u);
    }

    // --- Fire pending DPCs (run on current thread's stack), then the
    // interrupts they raised or unmasked, and so on (bounded) ---
    for (int round = 0; round < 8; ++round) {
        while (dispatch && !sys.hle_heap.pending_dpcs.empty()) {
            xbe::PendingDpc dpc = sys.hle_heap.pending_dpcs.front();
            sys.hle_heap.pending_dpcs.erase(sys.hle_heap.pending_dpcs.begin());
            // Off the queue (Inserted clear) and running (DpcRoutineActive set:
            // KeIsExecutingDpc, and a DPC it inserts is queued).
            const uint32_t dpc_pa = xbe::hle_ram_pa(sys.exec->ctx, dpc.dpc_va);
            if (dpc_pa + 3 <= sys.exec->ram_size) sys.exec->phys[dpc_pa + 2] = 0;
            const uint32_t fs = sys.exec->ctx.fs_base;
            const uint32_t active_pa = xbe::hle_ram_pa(sys.exec->ctx, fs + xbe::KPCR_DPC_ROUTINE_ACTIVE);
            const bool mark = fs && active_pa + 4 <= sys.exec->ram_size;
            if (mark) { const uint32_t one = 1; memcpy(sys.exec->phys + active_pa, &one, 4); }

            uint32_t esp = sys.exec->ctx.gp[GP_ESP];
            esp -= 4; xbe::gwrite(*sys.exec, esp, &dpc.arg2, 4);
            esp -= 4; xbe::gwrite(*sys.exec, esp, &dpc.timer_va, 4);
            esp -= 4; xbe::gwrite(*sys.exec, esp, &dpc.context, 4);
            esp -= 4; xbe::gwrite(*sys.exec, esp, &dpc.dpc_va, 4);
            uint32_t sentinel = xbe::hle_stub_addr(xbe::HLE_CALLBACK_RETURN);  // ends the run
            esp -= 4; xbe::gwrite(*sys.exec, esp, &sentinel, 4);
            sys.exec->ctx.gp[GP_ESP] = esp;

            sys.exec->ctx.halted = false;
            sys.exec->ctx.stop_reason = StopReason::none;
            xbe::hle_set_irql(ex, irql_fs, 2);
            xbe::hle_clear_direction_flag(*sys.exec);
            run_to_end(dpc.routine, "DPC");
            xbe::hle_set_irql(ex, irql_fs, thread_irql);
            if (mark) { const uint32_t zero = 0; memcpy(sys.exec->phys + active_pa, &zero, 4); }
        }
        if (!deliver(false)) break;
    }
    if (!dispatch && !sys.hle_heap.pending_dpcs.empty())
        xbe::hle_set_irql_pending(ex, xbe::hle_irql_pending(ex) | 4u);

    // The lines as the ISRs left them: only a line that rises from here on
    // ends the thread's run early (hle_irq_check).
    sys.irq_lines_seen = hle_pending_lines(sys);
    sys.in_isr_phase = false;
    sys.hle_heap.in_dispatch = false;
    // GPU time (a stand-in, not a GPU timing model): the pusher takes no
    // device time, so when the ISRs and DPCs released it (D3D acknowledging
    // a software method trap) it ran to the next trap at once, and that
    // interrupt ended the thread's run a tick or two later.  A title that
    // renders through traps then saw almost no time pass per frame
    // (ZSprite's animation, driven by the performance counter, stood still:
    // 2800 steps, 12 ms of device time).  On hardware the GPU works through
    // those commands first, so a release that let the pusher go on costs
    // GPU_TRAP_TICKS of device time (about 1.4 ms, as much as the HLT-style
    // fast-forward after every ISR and DPC used to add, now only where the
    // GPU had work), during which the GPU's own interrupt does not end the
    // advance (the other lines do).  Chosen to keep the trap/ISR loop from
    // starving device time; the pusher charging the time its work takes
    // would replace it.
    // The lag model (XERMU_GPU_MODEL=lag) is that charge: the next trap's
    // interrupt is seen only when the run's effects commit, the lag after
    // the release, so it adds no GPU_TRAP_TICKS.
    constexpr uint64_t GPU_TRAP_TICKS = 1024;
    if (!nv.pusher_input && nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] != gpu_get_before)
        advance(GPU_TRAP_TICKS, 1u << 3);
    if (sys.hle_heap.sync_progress) ++sys.signal_gen;   // see hle_choose_thread

    hle_service_smc(sys);

    // --- Run the current thread: the one the priorities choose ---
    if (const int c = hle_choose_thread(sys); c >= 0 && c < (int)sys.threads.size()) sys.current_thread = c;
    int cur = sys.current_thread;
    if (cur < 0 || cur >= (int)sys.threads.size() || !sys.runnable(cur)) {
        cur = sys.next_alive_thread(cur >= 0 ? cur : 0);
        if (cur < 0) { sys.running = false; return false; }
        sys.current_thread = cur;
    }

    sys.restore_thread(cur);
    sys.exec->ctx.halted = false;
    sys.exec->ctx.stop_reason = StopReason::none;
    if (const uint32_t y = sys.hle_heap.nt_yield_fs) {   // NtYieldExecution's status
        if (y == sys.exec->ctx.fs_base) sys.exec->ctx.gp[GP_EAX] = 0x40000024u;   // STATUS_NO_YIELD_PERFORMED
        sys.hle_heap.nt_yield_fs = 0;
    }
    // Kernel APCs queued to it by another thread: delivered first, below
    // APC_LEVEL, as the APC interrupt takes them (it then goes on where it was).
    if (sys.hle_heap.kernel_apcs.count(sys.exec->ctx.fs_base) && xbe::hle_irql(*sys.exec, sys.exec->ctx.fs_base) < 1) {
        Executor& e = *sys.exec;
        const uint32_t esp = e.ctx.gp[GP_ESP] - 4, pa = xbe::hle_ram_pa(e.ctx, esp);
        if (pa + 4 <= e.ram_size) {
            memcpy(e.phys + pa, &e.ctx.eip, 4);
            e.ctx.gp[GP_ESP] = esp;
            if (!xbe::hle_deliver_kernel_apc(e, sys.hle_heap)) e.ctx.gp[GP_ESP] = esp + 4;
        }
    }
    // The power button: the shutdown runs in this thread (it does not come back).
    if (sys.hle_heap.shutdown_requested && !sys.hle_heap.shutdown_started)
        xbe::hle_begin_shutdown(*sys.exec, sys.hle_heap);
    sys.hle_heap.wait_retry = false;
    sys.hle_heap.wait_alertable = false;
    sys.hle_heap.waits_done = 0;
    sys.hle_heap.wait_budget = hle_wait_budget(sys, cur);
    sys.hle_heap.yield_step = false;
    sys.hle_heap.irql_exit = false;
    sys.hle_heap.priority_exit = false;
    sys.hle_heap.readied.clear();   // (the ISRs' and DPCs': the choice above saw them)
    const uint64_t step_start_time = sys.hw->device_time;
    const bool was_blocked = sys.waiting.count(sys.exec->ctx.fs_base) != 0;
    if (was_blocked) hle_apply_unwait_boost(sys, cur);
    // (or a read of a drive completes: its reader may preempt)
    sys.run_end_at = sys.threads.size() > 1 ? std::min(step_start_time + (uint64_t)std::max<int64_t>(sys.threads[cur].quantum, 1),
                                                       sys.hle_heap.next_read_ready(step_start_time))
                                            : ~0ull;
    const RunExit ran_to = sys.exec->run(sys.exec->ctx.eip, max_steps);
    sys.run_end_at = ~0ull;
    // A thread that yielded in a kernel call (a zero sleep, NtYieldExecution)
    // is polling, as one the spin heuristics yielded.
    const RunExit why = ran_to == RunExit::halted && sys.hle_heap.yield_step ? RunExit::yielded : ran_to;

    // Deadlock breaker: when the runnable threads have kept retrying waits
    // (or spinning, like a main thread parked in `jmp $`) for DEADLOCK_TICKS
    // of device time (1 s) and nothing got signaled, release the wait of
    // the first thread that waits with no timeout (the main thread, when it
    // waits).  A safety net only: the devices signal their events (vblank,
    // GPU, audio) through the ISRs and DPCs.  It used to release a wait after
    // a few failed retries (2 per thread, about 1 ms each), sooner than a
    // frame: D3D's vblank wait (Kabuki Warriors, Gauntlet Dark Legacy) and
    // push buffer wait (Gunvalkyrie) were released before the vblank or
    // the GPU signaled them, hundreds of times in 30 s, and Smashing Drive's
    // 1 s sleep at boot ended after 4 ms.
    // A thread blocked in a wait runs almost no instructions, and device time
    // only advances with executed instructions: advance it by about 1 ms
    // (716 device ticks, see hw_tick_callback) per blocked step, so sleeps
    // and timeouts end and vblanks keep coming while every thread waits.
    // The same when a spin heuristic yielded: the guest is polling for
    // something (a DSP, a timer, the GPU) that only device time brings.
    // A thread that spins on the GPU (D3D waiting for a push buffer
    // semaphore or a fence) sees the GPU's progress only once the pusher
    // has run, and the pusher otherwise runs once per scheduler step: each
    // wait then cost a step of every thread (Smashing Drive, waiting once per
    // draw, drew about a frame a second).  The GPU works alongside the CPU
    // on hardware, so the pusher runs now; when it consumed push buffer the
    // spinning thread goes on in the next step, without the blocked-step
    // time advance, up to GPU_WAIT_RUN_TICKS of device time (about 10 ms,
    // a choice, not a hardware quantum) before the next thread's turn.
    // Each such round costs GPU_ROUND_TICKS of device time (about 0.1 ms;
    // a stand-in for the GPU's work, as GPU_TRAP_TICKS above, not a GPU
    // timing model): the spin's own few ticks alone let no time pass while
    // the GPU rendered, and the GPU_WAIT_RUN_TICKS limit, which counts
    // device time, never gave the other threads their turn.
    bool gpu_progress = false;
    if (why == RunExit::yielded && !sys.hle_heap.wait_retry) {
        const uint32_t get = nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4];
        if (get != nv.pfifo_regs[pfifo::CACHE1_DMA_PUT / 4]) {
            if (nv.pusher_input) {
                // The lag model (XERMU_GPU_MODEL=lag): the pusher ran at the
                // kick; device time passes up to the commit of its effects.
                const uint64_t now = sys.hw->device_time;
                if (nv.lag_next_due != ~0ull && nv.lag_next_due > now) advance(nv.lag_next_due - now, 1u << 3);
            } else {
                nv.resume_fifo(systems::xbox::Nv2aS0Stats::HLE_YIELD);
            }
            gpu_progress = nv.pfifo_regs[pfifo::CACHE1_DMA_GET / 4] != get;
        }
    }
    constexpr uint64_t GPU_WAIT_RUN_TICKS = 7160, GPU_ROUND_TICKS = 72, DEADLOCK_TICKS = DEVICE_TICKS_PER_SECOND;
    if (gpu_progress && !nv.pusher_input) advance(GPU_ROUND_TICKS, 1u << 3);
    const uint64_t ran = sys.hw->device_time - step_start_time;
    uint64_t blocked_ticks = 0;   // the time a blocked thread let pass (not charged to its quantum)
    const bool keep_running = gpu_progress && sys.gpu_wait_run_ticks + ran < GPU_WAIT_RUN_TICKS;
    sys.gpu_wait_run_ticks = keep_running ? sys.gpu_wait_run_ticks + ran : 0;
    if (sys.hle_heap.wait_retry || (why == RunExit::yielded && !keep_running)) {
        // Up to a read of the title media's device time, so that it
        // completes on time (drive timing; none with instant IDE timing).
        uint64_t ticks = 716;
        if (const uint64_t at = sys.hle_heap.next_read_ready(sys.hw->device_time); at != ~0ull)
            ticks = std::min<uint64_t>(ticks, at - sys.hw->device_time);
        advance(ticks);
        if (sys.hle_heap.wait_retry) blocked_ticks = ticks;
    }
    // KeStallExecutionProcessor: the thread busy-waits; the time up to its
    // end passes now, or up to an interrupt (taken in the next step's
    // interrupt phase, then the stall goes on), and the thread keeps the
    // processor.
    const bool stalled = sys.hle_heap.stall_ticks != 0;
    if (stalled) {
        const uint64_t ticks = sys.hle_heap.stall_ticks;
        sys.hle_heap.stall_ticks = 0;
        advance(ticks);
    }
    if (sys.hle_heap.wait_retry) sys.waiting.insert(sys.exec->ctx.fs_base);
    else if (why != RunExit::yielded) sys.waiting.erase(sys.exec->ctx.fs_base);
    if (sys.hle_heap.sync_progress || sys.hle_heap.next_read_ready(sys.hw->device_time) != ~0ull) {
        sys.quiet_since = ~0ull;   // (a read in the drive completes: not a deadlock)
    } else if (sys.hle_heap.wait_retry) {
        if (sys.quiet_since == ~0ull) sys.quiet_since = step_start_time;
        if (sys.hw->device_time - sys.quiet_since >= DEADLOCK_TICKS) {
            for (int i = 0; i < (int)sys.threads.size(); ++i) {
                uint32_t fs = (i == cur) ? sys.exec->ctx.fs_base : sys.threads[i].fs_base;
                if (sys.runnable(i) && sys.waiting.count(fs) && !sys.hle_heap.wait_deadline.count(fs)) {
                    sys.hle_heap.wake_fs = fs;
                    xlog::print(xlog::Level::warning, "[sched] every thread waited %.1f s with nothing signaled: "
                                "the wait of thread fs=%08X is released\n",
                                (double)(sys.hw->device_time - sys.quiet_since) / DEVICE_TICKS_PER_SECOND, fs);
                    break;
                }
            }
            sys.quiet_since = ~0ull;
        }
    } else if (why != RunExit::yielded) {
        sys.quiet_since = ~0ull;   // a thread did real work
    }
    if (sys.hle_heap.sync_progress) ++sys.signal_gen;
    sys.hle_heap.sync_progress = false;
    sys.threads[cur].blocked_gen = sys.hle_heap.wait_retry ? sys.signal_gen : ~0ull;
    sys.threads[cur].alertable = sys.hle_heap.wait_retry && sys.hle_heap.wait_alertable;
    sys.threads[cur].last_run = sys.hw->device_time;
    sys.last_ran = cur;
    // A thread whose run the step limit or an interrupt ended runs on to
    // the end of its quantum while no thread of a higher priority is ready.
    const bool quantum_ended = !(sys.hle_heap.nt_yield_fs == sys.exec->ctx.fs_base && hle_yield_quantum(sys, cur)) &&
        hle_charge_quantum(sys, cur, sys.hw->device_time - step_start_time - blocked_ticks, sys.hle_heap.waits_done, was_blocked);
    const bool quantum_left = !quantum_ended && (why == RunExit::step_limit || why == RunExit::exit_requested);
    // A thread a resume released preempts the resuming thread only when
    // its priority is higher, as NT readies a thread: otherwise the caller
    // keeps the processor (Xbox kernel test suite, KeSuspendThread and
    // KeResumeThread; Kabuki Warriors' worker has the higher priority).
    // A thread not started yet (created suspended in this step) is at its
    // object's priority.
    bool resumer_keeps = false;
    if (const uint32_t h = sys.hle_heap.resume_handle) {
        int prio = -1;
        for (int i = 0; i < (int)sys.threads.size() && prio < 0; ++i)
            if (sys.threads[i].alive && sys.threads[i].handle == h) prio = hle_thread_priority(sys, i);
        if (auto o = sys.hle_heap.thread_objects.find(h); prio < 0 && o != sys.hle_heap.thread_objects.end() &&
            std::any_of(sys.hle_heap.pending_threads.begin(), sys.hle_heap.pending_threads.end(),
                        [&](const xbe::PendingThread& t) { return t.handle == h; }))
            prio = xbe::hle_priority_of(sys.hle_heap, xbe::hle_ram_pa(sys.exec->ctx, o->second)).priority;
        if (prio >= 0 && prio <= hle_thread_priority(sys, cur)) {
            sys.hle_heap.resume_handle = 0;
            resumer_keeps = true;
        }
    }
    // A thread at DISPATCH_LEVEL or above runs on (no thread preempts it),
    // unless it waits.
    sys.last_ran_raised = !sys.hle_heap.wait_retry && xbe::hle_irql(*sys.exec, sys.exec->ctx.fs_base) >= 2;
    // Likewise a thread a signal readied (see XbeHeap::readied).
    bool waker_keeps = false;
    if (!sys.hle_heap.readied.empty()) {
        int top = -1;
        for (int i = 0; i < (int)sys.threads.size(); ++i)
            if (i != cur && std::find(sys.hle_heap.readied.begin(), sys.hle_heap.readied.end(), sys.threads[i].fs_base) !=
                                sys.hle_heap.readied.end())
                top = std::max(top, hle_thread_priority(sys, i));
        waker_keeps = top <= hle_thread_priority(sys, cur);
        sys.hle_heap.readied.clear();
    }
    sys.last_ran_keeps = keep_running || stalled || sys.timer_exit || sys.hle_heap.irql_exit ||
                         sys.hle_heap.priority_exit || sys.last_ran_raised ||
                         resumer_keeps || waker_keeps || quantum_left;
    if (quantum_left) sys.preempted = cur;
    else if (sys.preempted == cur) sys.preempted = -1;
    sys.timer_exit = false;
    sys.hle_heap.irql_exit = false;
    sys.hle_heap.priority_exit = false;

    // Save back
    sys.save_thread(cur);

    // --- The console powered off (HalInitiateShutdown, the power button),
    //     or stopped on an exception nothing handled (a bug check) ---
    if (sys.hle_heap.powered_off || sys.hle_heap.seh_parked.fatal.load(std::memory_order_acquire)) {
        sys.running = false;
        return false;
    }

    // --- Check for error stops (and a triple fault's shutdown) ---
    const StopReason sr = sys.exec->ctx.stop_reason;
    if (sr == StopReason::invalid_opcode || sr == StopReason::divide_error || sys.exec->shutdown) {
        sys.running = false;
        return false;
    }

    // --- Check for permanent halt (thread exit) ---
    uint32_t eip = sys.exec->ctx.eip;
    bool real_halt = sys.exec->ctx.halted &&
        (eip == 0xFFFFFFFF ||
         eip == xbe::hle_stub_addr(xbe::ORD_HalReturnToFirmware));

    if (real_halt) {
        // This thread is done; its stack goes back, as the kernel deletes
        // a terminated thread's kernel stack (its KPCR stays: the HLE keys
        // threads by it).
        sys.threads[cur].alive = false;
        sys.hle_heap.sys_release(*sys.exec, sys.threads[cur].stack);
        sys.hle_heap.signal_thread_object(sys.exec->phys, sys.exec->ram_size, sys.threads[cur].handle);
        xlog::print(xlog::Level::info, "[sched] Thread %d exited (EIP=%08X)\n", cur, eip);

        // A relaunch (HalReturnToFirmware with a launch path) reboots the
        // whole console, not just the calling thread: the title's other
        // threads stop with it.  Running them on kept the machine alive and
        // the relaunch was never followed (Namco Museum 50th's shell
        // launching Namco50.xbe).
        if (sys.hle_heap.relaunch.pending) {
            sys.running = false;
            return false;
        }

        // Promote any threads that were queued during this execution
        promote_pending();

        // Switch to next alive thread
        int next = sys.next_alive_thread(cur);
        if (next < 0) {
            // No threads left
            sys.running = false;
            return false;
        }
        sys.current_thread = next;
        sys.restore_thread(next);
        return true;
    }

    // --- Yield (spin-wait or max_steps exhausted): switch to next thread ---
    if (!keep_running && (sys.exec->ctx.halted || why == RunExit::yielded || sys.threads.size() > 1)) {
        int next = sys.next_alive_thread(cur);
        // A thread NtResumeThread just released runs next (see there).
        if (const uint32_t h = sys.hle_heap.resume_handle) {
            sys.hle_heap.resume_handle = 0;
            for (int i = 0; i < (int)sys.threads.size(); ++i)
                if (sys.threads[i].alive && sys.threads[i].handle == h && sys.runnable(i)) { next = i; break; }
        }
        if (next >= 0 && next != cur) {
            sys.current_thread = next;
            // Context for `next` will be restored on the next run_step call
        }
    }

    // Check for bad jump (the kernel image and other RAM aliases are fine)
    if (unpaged_alias(sys.exec->ctx, eip) >= sys.exec->ram_size && eip < 0xF0000000u) {
        sys.running = false;
        return false;
    }

    return true;
}

bool boot_nboxkrnl_system(XboxSystem& sys, const BootConfig& cfg,
                                 NboxkrnlState& nbox,
                                 std::function<void(const char*)> log)
{
    if (!apply_ram_size(*sys.exec, cfg.options)) {
        xlog::print(xlog::Level::error, "[boot] unsupported RAM size %u MB\n", cfg.options.ram_size >> 20);
        return false;
    }
    auto say = [&](const char* msg) { if (log) log(msg); else xlog::print(xlog::Level::info, "%s\n", msg); };

    // ---- Xbox hardware (MMIO, PIC, PIT, SMBus, NV2A, etc.) ----
    XboxOptions options = cfg.options;
    xbe::XisoImage disc;
    options.board = choose_board(cfg, 0, boot_xdk_build(cfg, disc), 0, say);
    options.board.kernel_build = 0;   // nboxkrnl reports its own version
    sys.hw = xbox_setup(*sys.exec, options);
    apply_console_mac(sys, cfg, false, say);   // the built-in EEPROM nboxkrnl reads

    // ---- Keys ----
    nbox.keys = nboxkrnl::default_keys();
    char kmsg[256];
    snprintf(kmsg, sizeof(kmsg), "[nboxkrnl] keys: %s",
             nbox.keys.is_zero() ? "zero (unencrypted EEPROM)" : "loaded from file");
    say(kmsg);

    // ---- Paths (set up partitions, XBE path) + I/O system ----
    if (!nboxkrnl::setup_paths(nbox.host, nbox.io, cfg.xbe_path.c_str())) {
        say("[nboxkrnl] path setup failed");
        return false;
    }

    // Initialize the I/O system (sets exec pointer, starts worker thread).
    // Game patches for the XBEs it opens from the DVD device (game_patch_boot.hpp).
    nbox.io.xbe_patcher = [](const std::string& name, std::vector<uint8_t>& bytes) {
        return apply_game_patches(bytes, name, [](const char* m) { xlog::print(xlog::Level::info, "%s\n", m); }) > 0;
    };
    nbox.io.init(sys.exec.get(), nbox.io.dvd_dir, nbox.io.hdd_dir);

    // ---- Host I/O ports ----
    nbox.host.exec = sys.exec.get();
    nbox.host.io   = &nbox.io;
    nbox.host.device_clock = &sys.hw->device_time;   // the ACPI time = the PM timer's count
    nboxkrnl::register_host_ports(*sys.exec, nbox.host);

    // ---- Load kernel PE ----
    nboxkrnl::BootConfig bcfg;
    bcfg.kernel_pe_path = cfg.kernel_path.c_str();
    bcfg.input_path     = cfg.xbe_path.c_str();
    bcfg.keys           = nbox.keys.data;

    uint32_t entry = nboxkrnl::boot_nboxkrnl(*sys.exec, bcfg);
    if (!entry) {
        say("[nboxkrnl] boot failed — could not load kernel PE");
        return false;
    }

    sys.entry_eip = entry;
    sys.exec->ctx.eip = entry;   // Set EIP so the first run() call starts here.
    sys.running   = true;

    snprintf(kmsg, sizeof(kmsg), "[nboxkrnl] boot ready — EIP=0x%08X ESP=0x%08X CR3=0x%08X",
             entry, sys.exec->ctx.gp[GP_ESP], sys.exec->ctx.cr3);
    say(kmsg);

    return true;
}

BootMode auto_boot(XboxSystem& sys, BootConfig& cfg,
                          NboxkrnlState& nbox,
                          std::function<void(const char*)> log)
{
    auto say = [&](const char* msg) { if (log) log(msg); else xlog::print(xlog::Level::info, "%s\n", msg); };

    // 1. nboxkrnl — preferred
    if (!cfg.nboxkrnl_path.empty() && !cfg.xbe_path.empty()) {
        say("[auto] trying nboxkrnl boot...");
        // boot_nboxkrnl_system uses cfg.kernel_path for the PE path
        std::string saved_kernel = cfg.kernel_path;
        cfg.kernel_path = cfg.nboxkrnl_path;
        if (boot_nboxkrnl_system(sys, cfg, nbox, log)) {
            cfg.kernel_path = saved_kernel;
            return BootMode::Nboxkrnl;
        }
        cfg.kernel_path = saved_kernel;
        say("[auto] nboxkrnl boot failed, trying next...");
    }

    // 2. BIOS LLE
    if (!cfg.bios_path.empty()) {
        say("[auto] trying BIOS LLE boot...");
        if (boot_lle(sys, cfg, log))
            return BootMode::Lle;
        say("[auto] BIOS LLE boot failed, trying next...");
    }

    // 3. HLE fallback (an XBE, or an XISO alone: its default.xbe)
    if (!cfg.xbe_path.empty() || !cfg.xiso_path.empty()) {
        say("[auto] trying HLE boot...");
        if (boot_hle(sys, cfg, log))
            return BootMode::Hle;
        say("[auto] HLE boot failed");
    }

    return BootMode::None;
}

} // namespace systems::xbox
