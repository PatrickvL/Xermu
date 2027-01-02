#pragma once
// save_state.hpp — save states of the Xbox machine (doc/design/save-states.md).
//
// Step 1 of the design: the file format, the reproducibility key, the
// drain before a save, and the state of the CPU (GuestContext and the run
// loop's boundary state), RAM (its non-zero pages), the PIC, the PIT, the
// CMOS/RTC, the device clock and the device event queue; then the HLE
// kernel (its scheduler and threads, kernel objects, memory and page
// tables, open files) and the HLE hard disk's written sectors, with a
// digest of its host folders that a load must match.  Every other device
// is not serialised yet: a save refuses, naming it, unless it is still as it
// was when the boot was marked (save_state_mark_boot).
//
// Device threads are off while a state is saved or loaded, and stay off
// after a save or load that went through (one that is refused starts them
// again as they were): the APU's GP DSP scratch DMA reads live guest RAM at host time
// (mcpx_apu.hpp, apu_gp_dma_load), so with the APU thread on, what a frame
// reads depends on the host's scheduling and a resumed run could differ.
//
// Nothing here runs unless a state is saved or loaded: the run loop and the
// devices are unchanged.
#include "cpu/executor.hpp"
#include "core/device_events.hpp"
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace systems::inline microsoft::xbox {

struct XboxHardware;
struct XboxOptions;

// The inputs of the reproducibility key that only the boot path knows
// (save-states.md, "Reproducibility key"); the rest come from XboxOptions,
// the executor and the machine as marked at boot.  Text, compared as is:
// an empty field means "none".
struct SaveStateIdentity {
    std::string program;        // SHA-1 of the XBE, or of a flat guest program
    std::string disc;           // the disc or archive identity
    std::string kernel;         // the kernel kind and build ("hle", "oxkrnl", "bios", "none")
    std::string patches;        // patch ids and hashes
    std::string hdd;            // HDD identity, initial hash and overlay generation
    std::string memory_units;   // memory units in the controllers
    std::string input_script;   // SHA-1 of the input script
    std::string gpu_model;      // GPU model options where guest-visible (model, lag ticks, render thread or pusher)
    std::string hle_call_time;  // the HLE kernel's call time in effect (XbeHeap::call_time, hle_kernel.cpp
                                // call_time_on): "on" or "off"; empty without the HLE kernel
};

// The key, as (field, value) pairs in a fixed order.
using SaveStateKey = std::vector<std::pair<std::string, std::string>>;

// Host work outside the machine to finish before a save (the design's
// drain, steps 2-3: the renderer's lag barrier and write-back of GPU
// resources to guest RAM).  The drain runs every hook's `fn`, then commits
// the device events now due, and repeats until a pass does no work (`fn`
// returns whether it did any); a drain still busy after 8 passes refuses
// the save.  Then `busy` (optional) says why the host is not settled (a
// render in flight, a surface not written back to RAM), or null: a reason
// refuses the save (and asserts in debug builds: the drain should have
// settled it).
struct SaveDrainHook {
    bool (*fn)(void* user) = nullptr;
    const char* (*busy)(void* user) = nullptr;
    void* user = nullptr;
};

struct SaveStateOptions {
    // Header fields.  timestamp: Unix seconds; ~0: the time of the save.
    uint64_t timestamp = ~0ull;
    std::string version;        // Xermu's version (XERMU_VERSION)
    std::string commit;
    // A PNG for a slot list, after the checksum (never compared).
    std::vector<uint8_t> thumbnail_png;
    std::vector<SaveDrainHook> drain;
};

// The boot is complete: the machine is set up and the host has loaded what
// it loads (kernel, program, EEPROM, RTC time).  Records what the key takes
// from the machine (the flash's, MCPX ROM's and EEPROM's hashes, the
// controllers, the RTC's boot time) and the state of every device step 1
// does not serialise.  A machine without the mark refuses saves and loads.
void save_state_mark_boot(Executor& exec, XboxHardware& hw);

// The key this machine's states carry (what save_state_load compares).
SaveStateKey save_state_key(const Executor& exec, const XboxHardware& hw, const XboxOptions& opts,
                            const SaveStateIdentity& id);

// The devices step 1 does not serialise that are not as marked at boot
// (empty: all idle), and the other reasons a save or load must refuse.
std::vector<std::string> save_state_blockers(const Executor& exec, const XboxHardware& hw);

// Save the machine, stopped between two runs (a trace boundary), into
// `out`.  Stops the device threads, then drains (hooks, due events).  False and
// `err` when it refuses; `out` is then unchanged.
bool save_state_save(Executor& exec, XboxHardware& hw, const XboxOptions& opts, const SaveStateIdentity& id,
                     const SaveStateOptions& so, std::vector<uint8_t>& out, std::string& err);

// Load a state into a machine booted the same way (same key) and marked,
// with its unserialised devices still as marked.  The whole file is checked
// (checksum, header, key, every section and its version) before anything
// changes; a state that does not pass is refused with a message naming
// what failed and the machine is left as it was.  The JIT's translations
// and the soft TLB are dropped; resume with exec.run(exec.ctx.eip, ...).
bool save_state_load(Executor& exec, XboxHardware& hw, const XboxOptions& opts, const SaveStateIdentity& id,
                     const uint8_t* data, size_t size, std::string& err);

// A device event kind (save-states.md: event function pointers become
// registered ids).  `user_of` / `help_user_of` give the commit's and the
// help function's user pointer on a machine; a queued event is saved only
// if its fn and user match a registered kind on the machine saving it.
struct SaveEventKind {
    uint32_t id = 0;            // stable: written into states
    const char* name = "";
    DeviceEventQueue::CommitFn fn = nullptr;
    void* (*user_of)(XboxHardware& hw) = nullptr;
    DeviceEventQueue::HelpFn help = nullptr;
    void* (*help_user_of)(XboxHardware& hw) = nullptr;
};
// False if the id or the function is registered already.
bool save_state_register_event_kind(const SaveEventKind& kind);
// The NV2A lag model's commit events' user on a machine (Nv2aState::lag_user),
// for its kind (registered where the lag model is installed).
void* save_state_nv2a_lag_user(XboxHardware& hw);

// The file header, for tools and tests.
struct SaveStateHeader {
    uint32_t format_version = 0;
    std::string version, commit;
    uint64_t timestamp = 0;
    uint64_t guest_steps = 0;   // device_time * tick_period + tick_counter
    uint64_t device_time = 0;
    SaveStateKey key;
};
bool save_state_read_header(const uint8_t* data, size_t size, SaveStateHeader& h, std::string& err);
// A file's sections as framed in its body ({id, bytes}, in file order), for
// tools and tests (save_state_test.py compares states through it).
bool save_state_read_sections(const uint8_t* data, size_t size, std::vector<std::pair<uint32_t, std::vector<uint8_t>>>& out,
                              std::string& err);

// The first field in which a state's key and this machine's differ, as a
// load names it ("key field X differs (state: ..., this machine: ...)");
// empty when they match.  `skip`: a field left out (a host that boots the
// machine again for the load, with the state's boot time, skips
// "boot_time").  save_state_load compares the whole key with it.
std::string save_state_key_difference(const SaveStateKey& state, const SaveStateKey& mine, const char* skip = nullptr);

// The state's boot time (the key's boot_time) as XERMU_BOOT_TIME takes it:
// Unix seconds, as text; empty when the key has none.  A host boots the
// machine a load goes into with it, so the key matches.
std::string save_state_boot_time_env(const SaveStateHeader& h);

// Section ids (body of the file).  The timing work needs none: HLE call
// time keeps no guest state (its setting is in the key), and the GPU cost
// model's in-flight work (cost batches, the lag model's commit event) is
// empty after the drain.
namespace save_section {
constexpr uint32_t id(char a, char b, char c, char d) {
    return uint32_t(uint8_t(a)) | uint32_t(uint8_t(b)) << 8 | uint32_t(uint8_t(c)) << 16 | uint32_t(uint8_t(d)) << 24;
}
inline constexpr uint32_t CPU  = id('C', 'P', 'U', ' ');
inline constexpr uint32_t RAM  = id('R', 'A', 'M', ' ');
inline constexpr uint32_t PIC  = id('P', 'I', 'C', ' ');
inline constexpr uint32_t PIT  = id('P', 'I', 'T', ' ');
inline constexpr uint32_t CMOS = id('C', 'M', 'O', 'S');
inline constexpr uint32_t CLCK = id('C', 'L', 'C', 'K');
inline constexpr uint32_t EVNT = id('E', 'V', 'N', 'T');
// The HLE kernel (a flag only on other machines): its scheduler and
// threads, the kernel (objects, waits, memory, page tables), the file system
// (open files, links), the hard disk (raw sectors written, the folders' digest).
inline constexpr uint32_t HLES = id('H', 'L', 'E', 'S');
inline constexpr uint32_t HLEK = id('H', 'L', 'E', 'K');
inline constexpr uint32_t HLEF = id('H', 'L', 'E', 'F');
inline constexpr uint32_t HDD  = id('H', 'D', 'D', ' ');
// The MCPX audio: the APU (VP, GP and EP DSPs, the frame in flight) and
// the ACI (AC'97 controller and codec).
inline constexpr uint32_t APU  = id('A', 'P', 'U', ' ');
inline constexpr uint32_t ACI  = id('A', 'C', 'I', ' ');
// The NV2A: its registers and units (Nv2aState), and PGRAPH's and the
// pusher's state the renderer keeps (nv2a_pgrs.hpp).
inline constexpr uint32_t NV2A = id('N', 'V', '2', 'A');
inline constexpr uint32_t PGRS = id('P', 'G', 'R', 'S');
// The other MCPX devices: USB0 (the OHCI, the internal hub, the controllers
// and port devices), USB1, NVNet, the PCI configuration, both SMBus host
// controllers with their devices (SMC, EEPROM, ADM1032, video encoder), ACPI.
inline constexpr uint32_t USB0 = id('U', 'S', 'B', '0');
inline constexpr uint32_t USB1 = id('U', 'S', 'B', '1');
inline constexpr uint32_t NVNT = id('N', 'V', 'N', 'T');
inline constexpr uint32_t PCI  = id('P', 'C', 'I', ' ');
inline constexpr uint32_t SMBS = id('S', 'M', 'B', 'S');
inline constexpr uint32_t ACPI = id('A', 'C', 'P', 'I');
// The IDE controller: both channels' buses and devices, the hard disk's and
// the DVD drive's mechanics (their images are the key's).
inline constexpr uint32_t IDE  = id('I', 'D', 'E', ' ');
// Legacy I/O and the flash: the 8237s, ports 61 and 92 with the POST code,
// the UART, the flash (its array once written) with the CPU's cached stores.
inline constexpr uint32_t DMA  = id('D', 'M', 'A', ' ');
inline constexpr uint32_t MISC = id('M', 'I', 'S', 'C');
inline constexpr uint32_t UART = id('U', 'A', 'R', 'T');
inline constexpr uint32_t FLSH = id('F', 'L', 'S', 'H');
// A guest kernel's hard disk (tracked_disk.hpp): the chunks written since it
// was attached, and for an image written in place the session they are of.
inline constexpr uint32_t HDDB = id('H', 'D', 'D', 'B');
}  // namespace save_section

}  // namespace systems::xbox
