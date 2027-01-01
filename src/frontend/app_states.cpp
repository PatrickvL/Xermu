// app_states.cpp — App (app.hpp): save states in slots (frontend/state_slots.hpp,
// doc/design/save-states.md step 7).  The core (systems/microsoft/xbox/
// save_state.hpp) writes, checks and refuses; this file picks the file,
// the moment and the words around the core's reason.
#include "frontend/app.hpp"

#include <filesystem>
#include <functional>
#include <memory>
#include <fstream>
#include <iterator>

namespace {
std::string slot_name(int slot) { return "slot " + std::to_string(slot); }
}  // namespace

systems::xbox::SaveStateIdentity App::state_identity() const {
    systems::xbox::SaveStateIdentity id = sys.state_id;   // the boot's (boot_hle)
    id.gpu_model = pusher_sync.state_key();
    id.input_script = replaying ? replay_script.digest() : std::string();
    return id;
}

// The machine is set up (pads, the GPU pusher) and does not run yet: the
// boot mark, the key a load is checked against, and a load asked for.
void App::mark_state() {
    state_key.clear();
    state_dir.clear();
    if (boot_mode != systems::xbox::BootMode::Hle || !sys.hw) { state_pending.clear(); return; }
    systems::xbox::save_state_mark_boot(*sys.exec, *sys.hw);
    state_key = systems::xbox::save_state_key(*sys.exec, *sys.hw, state_opts, state_identity());
    state_dir = frontend::state_slot_dir(pref_dir, sys.xbe_info.title_id, sys.state_id.program);
    if (state_pending.empty()) return;
    const std::vector<uint8_t> bytes = std::move(state_pending);
    state_pending.clear();
    const std::string slot = slot_name(state_pending_slot);
    std::string err;
    if (systems::xbox::save_state_load(*sys.exec, *sys.hw, state_opts, state_identity(), bytes.data(), bytes.size(),
                                       err)) {
        sys.hw->device_threads = state_opts.device_threads;   // on again as set: the caller's job (save_state.hpp)
        log(("[ui] Loaded " + slot + " (" + frontend::state_slot_path(state_dir, state_pending_slot) + ")").c_str());
        ui.notify("Loaded " + slot);
    } else {
        log(("[ui] Not loaded " + slot + ": " + err).c_str());
        ui.error("The state was not loaded", "Slot " + std::to_string(state_pending_slot) + ": " + err +
                                                 "\n\nThe title started from the beginning.");
    }
}

// The thumbnail first (the frame loop reads back the picture shown, then
// calls save_state_now).
void App::save_state(int slot) {
    if (state != AppState::Running || !sys.hw || emu_thread.halted() || state_saving) return;
    state_saving = true;
    state_saved = false;
    state_shot_slot = slot;
}

void App::save_state_now(int slot, std::vector<uint8_t> png) {
    const std::string path = frontend::state_slot_path(state_dir, slot);
    if (state != AppState::Running || !sys.hw) { state_saving = false; return; }
    const systems::xbox::SaveStateIdentity id = state_identity();
    const systems::xbox::XboxOptions opts = state_opts;
    // Between slices, also while paused: the core stops the device threads,
    // drains (the GPU's pending work) and saves, or refuses and leaves the
    // machine as it was.
    // A save waits for the GPU's lag model to settle (PusherSync::save_busy):
    // tried again after the next slices, a bounded number of times (it
    // settles within a fraction of a millisecond of guest time), before the
    // refusal is shown.
    constexpr int SETTLE_TRIES = 64;
    auto attempt = std::make_shared<std::function<void(systems::xbox::XboxSystem&)>>();
    std::weak_ptr<std::function<void(systems::xbox::XboxSystem&)>> self = attempt;
    *attempt = [this, slot, path, id, opts, png = std::move(png), self, tries = 0](systems::xbox::XboxSystem& s) mutable {
        systems::xbox::SaveStateOptions so;
        so.version = XERMU_VERSION;
        so.thumbnail_png = png;
        so.drain.push_back({&systems::xbox::PusherSync::drain_for_save, &systems::xbox::PusherSync::save_busy, &pusher_sync});
        std::vector<uint8_t> out;
        std::string err, note, line;
        const std::string name = slot_name(slot);
        if (!s.hw) {
            note = "Not saved: the title stopped";
        } else if (!systems::xbox::save_state_save(*s.exec, *s.hw, opts, id, so, out, err)) {
            if (systems::xbox::PusherSync::save_not_settled(err) && ++tries < SETTLE_TRIES) {
                if (auto again = self.lock())
                    emu_thread.post([again](systems::xbox::XboxSystem& x) { (*again)(x); });   // (after the next slice)
                return;
            }
            note = "Slot " + std::to_string(slot) + ": " + err;
        } else {
            s.hw->device_threads = opts.device_threads;   // on again as set: the caller's job (save_state.hpp)
            if (path.empty()) {
                note = "Not saved: no folder for the title's states (no user data folder)";
            } else {
                // Written aside, then over the slot: a failed write keeps the old one.
                namespace fs = std::filesystem;
                const fs::path p = frontend::path_from_utf8(path), tmp = frontend::path_from_utf8(path + ".tmp");
                std::error_code ec;
                fs::create_directories(p.parent_path(), ec);
                bool ok;
                {
                    std::ofstream f(tmp, std::ios::binary);
                    f.write(reinterpret_cast<const char*>(out.data()), std::streamsize(out.size()));
                    ok = f.good();
                }
                if (ok) fs::rename(tmp, p, ec);
                ok = ok && !ec;
                if (!ok) fs::remove(tmp, ec);
                note = ok ? "Saved to " + name : "Not saved: cannot write " + path;
                if (ok) line = "[ui] State saved to " + path;
            }
        }
        std::lock_guard<std::mutex> lock(state_mtx);
        state_note = note;
        state_note_log = line.empty() ? "[ui] " + note : line;
        state_saved = true;
    };
    emu_thread.post_even_paused([attempt](systems::xbox::XboxSystem& s) { (*attempt)(s); });
    end_guest_slice();
}

void App::load_state(int slot) {
    if (state != AppState::Running || !sys.hw || emu_thread.halted() || state_saving) return;
    const std::string name = "Slot " + std::to_string(slot);
    auto refuse = [&](const std::string& why) {
        log(("[ui] " + name + " not loaded: " + why).c_str());
        ui.notify(name + ": " + why);
    };
    if (record_wanted() || replaying) {
        refuse("not while input is recorded or replayed (those start at the title's boot)");
        return;
    }
    const std::string path = frontend::state_slot_path(state_dir, slot);
    std::vector<uint8_t> bytes;
    {
        std::ifstream f(frontend::path_from_utf8(path), std::ios::binary);
        if (!path.empty() && f) bytes.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    if (bytes.empty()) {
        log(("[ui] " + name + " is empty").c_str());
        ui.notify(name + " is empty");
        return;
    }
    // Checked before the restart that a load takes: the file, then the key
    // but its boot time (the restart boots with the state's).
    systems::xbox::SaveStateHeader h;
    std::string err;
    if (!systems::xbox::save_state_read_header(bytes.data(), bytes.size(), h, err)) { refuse("load refused: " + err); return; }
    if (state_key.empty()) {   // an unmarked machine: the core says why, read between slices
        emu_thread.post_even_paused([this, name](systems::xbox::XboxSystem& s) {
            std::string why;
            if (s.hw)
                for (const std::string& w : systems::xbox::save_state_blockers(*s.exec, *s.hw))
                    why += (why.empty() ? "" : "; ") + w;
            std::lock_guard<std::mutex> lock(state_mtx);
            state_note = name + ": load refused: " + why;
            state_note_log = "[ui] " + state_note;
        });
        end_guest_slice();
        return;
    }
    if (const std::string d = systems::xbox::save_state_key_difference(h.key, state_key, "boot_time"); !d.empty()) {
        refuse("load refused: " + d);
        return;
    }
    state_pending = std::move(bytes);
    state_pending_slot = slot;
    state_pending_boot = systems::xbox::save_state_boot_time_env(h);
    log(("[ui] Loading " + path + ": the title starts again").c_str());
    if (!boot(last)) state_pending.clear();
    state_pending_boot.clear();
}

void App::states_to_ui() {
    {
        std::lock_guard<std::mutex> lock(state_mtx);
        if (!state_note.empty()) {
            ui.notify(state_note);
            log(state_note_log.c_str());
            state_note.clear();
            state_labels_stale = true;
        }
    }
    if (state_saved.exchange(false)) state_saving = false;
    if (state_labels_stale || state_labels_dir != state_dir) {
        state_labels.clear();
        for (int i = 1; i <= frontend::kStateSlots; ++i) state_labels.push_back(frontend::state_slot_label(state_dir, i));
        state_labels_dir = state_dir;
        state_labels_stale = false;
    }
    frontend::UiState::StateSlotsView& v = ui.state_slots;
    v.labels = state_labels;
    v.slot = state_slot;
    v.usable = state == AppState::Running && sys.hw && !emu_thread.halted();
    v.busy = state_saving;
}
