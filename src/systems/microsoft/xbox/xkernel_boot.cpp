// Booting a kernel image (xkernel_boot.hpp), compiled once into
// xermu_machine instead of into every program that boots a machine.
#include "systems/microsoft/xbox/xkernel_boot.hpp"

namespace systems::inline microsoft::xbox {

bool boot_xkernel(XboxSystem& sys, const BootConfig& cfg,
                         std::function<void(const char*)> log) {
    auto say = [&](const char* msg) { if (log) log(msg); else xlog::print(xlog::Level::info, "%s\n", msg); };
    char msg[320];
    sys.patch_video_modes = 0;
    // The kernel image, for the save-state key (save_state.hpp): its hash.
    sys.state_id = SaveStateIdentity{};
    {
        const std::vector<uint8_t> k = read_file_to_vec(cfg.kernel_path);
        sys.state_id.kernel = "xkernel " + sha1_detail::sha1_hex(k.data(), k.size());
    }
    // A retail console's 64 MB unless the configuration asks for more (a
    // development kit's 128 MB).
    XboxOptions options = cfg.options;
    if (!options.ram_size) options.ram_size = 64u << 20;
    // Guest kernels run with cycle time (the P6 table, not yet calibrated
    // against hardware); XERMU_CYCLE_TIME=0 turns it off.
    options.cycle_time = true;
    if (!apply_ram_size(*sys.exec, options)) {
        say("[xkernel] unsupported RAM size");
        return false;
    }
    xbe::XisoImage disc;   // open until the drive has it
    options.board = choose_board(cfg, 0, boot_xdk_build(cfg, disc), XK_KERNEL_BUILD, say);
    sys.hw = xbox_setup(*sys.exec, options);
    Executor& exec = *sys.exec;
    // PRAMIN as the hardware maps it: the kernel tells D3D where instance
    // memory is (MmClaimGpuInstanceMemory's padding from the RAM top).
    sys.hw->nv2a.pramin_reversed = true;
    sys.hw->nv2a.pramin_top = exec.ram_size;
    // The RTC at the host's time, or at XERMU_BOOT_TIME for reproducible
    // runs and save-state loads (as HLE and BIOS boots).
    sys.hw->cmos.set_boot_time(xbe::xbox_boot_system_time_from_host());
    load_eeprom(sys, cfg, say);   // the SMBus EEPROM the kernel reads
    vfs::FilePtr served_disc;
    if (!attach_dvd_image(sys, cfg, say, &served_disc)) return false;

    pe::LoadResult krnl = pe::load_pe(exec.ram, exec.ram_size, cfg.kernel_path.c_str(), xkernel::CONTIGUOUS_VA);
    if (!krnl.ok) {
        snprintf(msg, sizeof msg, "[xkernel] cannot load the kernel image %s", cfg.kernel_path.c_str());
        say(msg);
        return false;
    }
    const uint32_t kernel_end_pa = krnl.image_base - xkernel::CONTIGUOUS_VA + krnl.image_size;

    // The XBE, if any, below the top of RAM; the boot information below it.
    std::vector<uint8_t> xbe, trainer;
    const xbe::patches::Planner planner(xbe::patches::default_patch_dir());
    if (!cfg.xbe_path.empty()) {
        xbe = read_file_to_vec(cfg.xbe_path);
        if (xbe.empty()) {
            snprintf(msg, sizeof msg, "[xkernel] cannot read %s", cfg.xbe_path.c_str());
            say(msg);
            return false;
        }
        sys.state_id.program = sha1_detail::sha1_hex(xbe.data(), xbe.size());
        // The enabled game patches for it (game_patch_boot.hpp); the disc's
        // own XBEs are patched in the DVD drive (attach_dvd_image).
        apply_game_patches(planner, xbe, std::filesystem::path(cfg.xbe_path).filename().string(), say, &sys.patch_video_modes);
    }
    // The trainer for the XBE the kernel starts: this one, else the disc's
    // default.xbe (as served, patched).
    const std::vector<uint8_t> launch_xbe = xbe.empty() ? disc_default_xbe(served_disc) : std::vector<uint8_t>();
    const std::vector<uint8_t>& lx = xbe.empty() ? launch_xbe : xbe;
    if (!xbe.empty() && sha1_detail::sha1_hex(xbe.data(), xbe.size()) != sys.state_id.program)
        sys.state_id.patches = "patched XBE " + sha1_detail::sha1_hex(xbe.data(), xbe.size());
    if (xbe.empty() && !launch_xbe.empty()) sys.state_id.program = sha1_detail::sha1_hex(launch_xbe.data(), launch_xbe.size());
    const uint32_t launch_entry = xbe::xbe_entry_point(lx.data(), lx.size());
    if (launch_entry) trainer = game_trainer(planner, lx, launch_entry, say);
    // The video modes the applied patches need (the disc's, from
    // attach_dvd_image, and this XBE's), now that load_eeprom has run.
    apply_patch_video_modes(sys, say);
    const uint32_t xbe_pa = (exec.ram_size - xkernel::TOP_RESERVE - (uint32_t)xbe.size()) & ~0xFFFu;
    const uint32_t info_pa = xbe_pa - 0x1000;
    // The trainer's blob (game_trainer) below it: the kernel keeps those
    // pages and starts the title there.
    const uint32_t trainer_pa = info_pa - ((uint32_t(trainer.size()) + 0xFFFu) & ~0xFFFu);
    if (xbe.size() > exec.ram_size / 2 || trainer_pa < kernel_end_pa) {
        say("[xkernel] the XBE does not fit in RAM");
        return false;
    }
    if (!xbe.empty()) memcpy(exec.ram + xbe_pa, xbe.data(), xbe.size());
    if (!trainer.empty()) memcpy(exec.ram + trainer_pa, trainer.data(), trainer.size());

    XkBootInfo info{};
    info.magic = XK_BOOT_MAGIC;
    info.version = XK_BOOT_VERSION;
    info.size = sizeof info;
    info.ram_size = exec.ram_size;
    info.xbe_pa = xbe.empty() ? 0 : xbe_pa;
    info.xbe_size = (uint32_t)xbe.size();
    info.kernel_build = options.board.kernel_build;
    info.pre_entry_pa = trainer.empty() ? 0 : trainer_pa;
    info.pre_entry_size = uint32_t(trainer.size());
    info.pre_entry_for = launch_entry;   // the title's era (choose_board); 0: its own
    // XERMU_XKERNEL_LAUNCH_PATH names the XBE elsewhere, e.g.
    // \Device\Harddisk0\Partition1\default.xbe: nxdk programs map D: to
    // the XBE's directory and some write their logs there.
    if (!xbe.empty()) {
        const char* launch = getenv("XERMU_XKERNEL_LAUNCH_PATH");
        snprintf(info.xbe_path, sizeof info.xbe_path, "%s",
                 launch && *launch ? launch : xkernel_xbe_nt_path(cfg.xbe_path).c_str());
    }
    // The EEPROM key and the certificate key, as the 2BL passes them (the
    // user's own: cert_keys.hpp says where the certificate key comes from).
    const char* key_env = getenv("XERMU_EEPROM_KEY");
    const std::string key_path = !cfg.eeprom_key_path.empty() ? cfg.eeprom_key_path : key_env ? key_env : "";
    if (!key_path.empty()) {
        uint8_t key[XboxEeprom::KEY_SIZE];
        std::string err;
        if (XboxEeprom::load_key(key_path, key, err)) {
            static_assert(sizeof info.eeprom_key == XboxEeprom::KEY_SIZE, "EEPROM key size");
            memcpy(info.eeprom_key, key, sizeof info.eeprom_key);
            info.flags |= XK_BOOT_HAVE_KEYS;
            // A console's EEPROM holds its security section encrypted with
            // that key (nxbx b6e26e8): so does the built-in one, then.
            if (!sys.eeprom.imported) XboxEeprom::encrypt_security(sys.hw->smbus.eeprom.data, key);
            memset(key, 0, sizeof key);
        }
    }
    {
        uint8_t cert[cert_keys::KEY_SIZE];
        load_cert_key(cfg, key_path, cert, "[xkernel]", say);
        bool nonzero = false;
        for (uint8_t b : cert) nonzero |= b != 0;
        if (nonzero) {
            memcpy(info.cert_key, cert, sizeof info.cert_key);
            info.flags |= XK_BOOT_HAVE_KEYS;   // (an EEPROM key not given stays zero, as without keys)
        }
        bios_cert_key::secure_wipe(cert, sizeof cert);
    }
    // The XBE signing public key, from the user's own BIOS when one is
    // given (the 2BL would hand over a kernel that has it built in); the
    // test stub key only on request (load_kernel_public_key).
    {
        bios_pubkey::Blob key;
        std::string how;
        bool stub;
        if (load_kernel_public_key(cfg, key, how, stub)) {
            memcpy(info.public_key, key.data(), sizeof info.public_key);
            info.flags |= XK_BOOT_HAVE_PUBKEY;
            snprintf(msg, sizeof msg, "[xkernel] XBE public key: %s",
                     stub ? "the test stub key (XERMU_STUB_PUBKEY), not a console key" : how.c_str());
            say(msg);
        } else if (how != "no BIOS image given") {
            snprintf(msg, sizeof msg, "[xkernel] XBE public key: %s", how.c_str());
            say(msg);
        }
    }
    // XERMU_XKERNEL_TRACE=1 asks the kernel to log the title's kernel calls
    // (the first ones of each export), =all every call.
    if (const char* t = getenv("XERMU_XKERNEL_TRACE"); t && *t && strcmp(t, "0") != 0)
        info.flags |= XK_BOOT_TRACE | (strcmp(t, "all") == 0 ? XK_BOOT_TRACE_ALL : 0u);
    memcpy(exec.ram + info_pa, &info, sizeof info);

    xkernel_setup_2bl_state(exec);
    exec.ctx.gp[GP_EAX] = XK_BOOT_MAGIC;
    exec.ctx.gp[GP_EBX] = info_pa;
    exec.ctx.eip = krnl.entry_point;
    sys.entry_eip = krnl.entry_point;
    sys.running = true;

    snprintf(msg, sizeof msg,
             "[xkernel] kernel at %08X (%u KB), entry %08X; XBE %u bytes at PA %08X; boot info at PA %08X",
             krnl.image_base, krnl.image_size >> 10, krnl.entry_point, info.xbe_size, info.xbe_pa, info_pa);
    say(msg);
    return true;
}

} // namespace systems::xbox
