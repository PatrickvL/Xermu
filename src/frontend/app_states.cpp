// app_states.cpp — App (app.hpp): save states in slots (frontend/state_slots.hpp,
// doc/design/save-states.md step 7).  The core (systems/microsoft/xbox/
// save_state.hpp) writes, checks and refuses; this file picks the file,
// the moment and the words around the core's reason.
#include "frontend/app.hpp"
#include "systems/microsoft/xbox/sha1.hpp"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <fstream>
#include <iterator>

namespace {
std::string slot_name(int slot) { return "slot " + std::to_string(slot); }
}  // namespace

systems::xbox::SaveStateIdentity App::state_identity() const {
    systems::xbox::SaveStateIdentity id = sys.state_id;   // the boot's (boot_hle, boot_xkernel, boot_lle)
    id.gpu_model = pusher_sync.state_key();
    id.input_script = replaying ? replay_script.digest() : std::string();
    return id;
}

// The machine is set up (pads, the GPU pusher) and does not run yet: the
// boot mark, the key a load is checked against, and a load asked for.
void App::mark_state() {
    state_key.clear();
    state_dir.clear();
    snap_dir.clear();
    snap_stopped = false;
    snap_busy = false;
    snap_list_stale = true;
    {
        std::lock_guard<std::mutex> lock(state_mtx);
        snap_stop_note.clear();
    }
    frontend::ControlRequestPtr req = std::move(state_pending_req);
    state_pending_req.reset();
    // Not nboxkrnl: its host bridge holds state no section describes.
    using systems::xbox::BootMode;
    if (boot_mode == BootMode::None || boot_mode == BootMode::Nboxkrnl || !sys.hw) {
        state_pending.clear();
        if (req) req->answer("error save states need an HLE, guest kernel or BIOS start");
        return;
    }
    systems::xbox::save_state_mark_boot(*sys.exec, *sys.hw);
    state_key = systems::xbox::save_state_key(*sys.exec, *sys.hw, state_opts, state_identity());
    // A BIOS boot has no XBE yet: its folder is the BIOS's; a guest kernel
    // without one, the kernel image's.
    const bool bios = boot_mode == BootMode::Lle;
    const std::string& k = sys.state_id.kernel;
    const std::string boot_sha1 = bios ? sha1_detail::sha1_hex(sys.hw->flash.data, sizeof sys.hw->flash.data)
                                  : k.rfind("xkernel ", 0) == 0 ? k.substr(8) : std::string();
    state_dir = frontend::state_slot_dir(pref_dir, sys.xbe_info.title_id, sys.state_id.program, bios ? "bios" : "kernel",
                                         boot_sha1);
    snap_dir = snapshot_dir_cli.empty() ? frontend::snapshot_auto_dir(state_dir) : snapshot_dir_cli;
    if (!state_pending.empty()) {
        const std::vector<uint8_t> bytes = std::move(state_pending);
        state_pending.clear();
        const std::string name = state_pending_name;
        std::string err;
        if (systems::xbox::save_state_load(*sys.exec, *sys.hw, state_opts, state_identity(), bytes.data(), bytes.size(),
                                           err)) {
            sys.hw->device_threads = state_opts.device_threads;   // on again as set: the caller's job (save_state.hpp)
            log(("[ui] Loaded " + name + " (" + state_pending_path + ")").c_str());
            ui.notify("Loaded " + name);
            if (req) {
                char t[32];
                std::snprintf(t, sizeof t, "%.3f", double(guest_ms()) / 1000);
                req->answer("ok loaded " + state_pending_path + " guest " + t + " s");
            }
        } else {
            std::string cap = name;
            if (!cap.empty()) cap[0] = char(std::toupper(static_cast<unsigned char>(cap[0])));
            log(("[ui] Not loaded " + name + ": " + err).c_str());
            ui.error("The state was not loaded", cap + ": " + err + "\n\nThe title started from the beginning.");
            if (req) req->answer("error " + err + " (the title started from the beginning)");
        }
    }
    snap_clock.start(uint64_t(snapshot_every()) * 1000, guest_ms());   // (from a load: the next multiple after its time)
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

void App::load_state(int slot) { load_state_from(frontend::state_slot_path(state_dir, slot), slot_name(slot), nullptr); }

void App::load_state_from(const std::string& path, const std::string& name_in, frontend::ControlRequestPtr req) {
    if (state != AppState::Running || !sys.hw || emu_thread.halted() || state_saving) {
        if (req) req->answer("error no title is running, or a save is on its way");
        return;
    }
    std::string name = name_in;   // "Slot 1", a file's name
    if (!name.empty()) name[0] = char(std::toupper(static_cast<unsigned char>(name[0])));
    auto refuse = [&](const std::string& why) {
        log(("[ui] " + name + " not loaded: " + why).c_str());
        ui.notify(name + ": " + why);
        if (req) req->answer("error " + why);
    };
    if (record_wanted() || replaying) {
        refuse("not while input is recorded or replayed (those start at the title's boot)");
        return;
    }
    std::vector<uint8_t> bytes;
    {
        std::ifstream f(frontend::path_from_utf8(path), std::ios::binary);
        if (!path.empty() && f) bytes.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
    }
    if (bytes.empty()) {
        log(("[ui] " + name + " is empty").c_str());
        ui.notify(name + " is empty");
        if (req) req->answer("error " + path + " is empty or cannot be read");
        return;
    }
    // Checked before the restart that a load takes: the file, then the key
    // but its boot time (the restart boots with the state's).
    systems::xbox::SaveStateHeader h;
    std::string err;
    if (!systems::xbox::save_state_read_header(bytes.data(), bytes.size(), h, err)) { refuse("load refused: " + err); return; }
    if (state_key.empty()) {   // an unmarked machine: the core says why, read between slices
        emu_thread.post_even_paused([this, name, req](systems::xbox::XboxSystem& s) {
            std::string why;
            if (s.hw)
                for (const std::string& w : systems::xbox::save_state_blockers(*s.exec, *s.hw))
                    why += (why.empty() ? "" : "; ") + w;
            if (req) req->answer("error load refused: " + why);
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
    state_pending_name = name_in;
    state_pending_path = path;
    state_pending_req = req;
    state_pending_boot = systems::xbox::save_state_boot_time_env(h);
    log(("[ui] Loading " + path + ": the title starts again").c_str());
    if (!boot(last)) {
        state_pending.clear();
        if (state_pending_req) state_pending_req->answer("error the title did not start again");
        state_pending_req.reset();
    }
    state_pending_boot.clear();
}

void App::make_state(StateDone done, bool even_paused) {
    const systems::xbox::SaveStateIdentity id = state_identity();
    const systems::xbox::XboxOptions opts = state_opts;
    constexpr int SETTLE_TRIES = 64;   // (as a slot's save: save_state_now)
    auto attempt = std::make_shared<std::function<void(systems::xbox::XboxSystem&)>>();
    std::weak_ptr<std::function<void(systems::xbox::XboxSystem&)>> self = attempt;
    *attempt = [this, id, opts, done = std::move(done), self, tries = 0](systems::xbox::XboxSystem& s) mutable {
        if (!s.hw) { done({}, "the title stopped", false, 0); return; }
        systems::xbox::SaveStateOptions so;
        so.version = XERMU_VERSION;
        so.drain.push_back({&systems::xbox::PusherSync::drain_for_save, &systems::xbox::PusherSync::save_busy, &pusher_sync});
        std::vector<uint8_t> out;
        std::string err;
        if (!systems::xbox::save_state_save(*s.exec, *s.hw, opts, id, so, out, err)) {
            const bool busy = systems::xbox::PusherSync::save_not_settled(err);
            if (busy && ++tries < SETTLE_TRIES) {
                if (auto again = self.lock()) emu_thread.post([again](systems::xbox::XboxSystem& x) { (*again)(x); });
                return;
            }
            done({}, err, busy, 0);
            return;
        }
        s.hw->device_threads = opts.device_threads;   // on again as set: the caller's job (save_state.hpp)
        done(std::move(out), std::string(), false, s.hw->device_time * 1000 / systems::xbox::DEVICE_TICKS_PER_SECOND);
    };
    if (even_paused) emu_thread.post_even_paused([attempt](systems::xbox::XboxSystem& s) { (*attempt)(s); });
    else emu_thread.post([attempt](systems::xbox::XboxSystem& s) { (*attempt)(s); });
    end_guest_slice();
}

void App::snapshots_tick() {
    const uint64_t every_ms = uint64_t(std::max(0, snapshot_every())) * 1000;
    if (snap_clock.every_ms != every_ms) snap_clock.start(every_ms, guest_ms());   // the setting changed: from now
    {
        std::string note;
        std::vector<std::string> lines;
        {
            std::lock_guard<std::mutex> lock(state_mtx);
            note.swap(snap_stop_note);
            lines.swap(snap_log);
        }
        for (const std::string& l : lines) log(("[ui] Snapshot " + l).c_str());
        if (!note.empty() && !snap_stopped) {   // once, until the title starts again
            snap_stopped = true;
            log(("[ui] Rolling snapshots stop until the title starts again: " + note).c_str());
            ui.notify("Rolling snapshots stopped: " + note);
        }
    }
    if (!every_ms || snap_stopped || snap_busy || state != AppState::Running || !sys.hw || emu_thread.halted() ||
        state_key.empty() || snap_dir.empty())
        return;
    const uint64_t now = guest_ms();
    if (!snap_clock.due(now)) return;
    snap_clock.taken(now);
    snap_busy = true;
    make_state([this, dir = snap_dir, keep = snapshot_keep()](std::vector<uint8_t> bytes, const std::string& err, bool busy, uint64_t ms) {
        if (!err.empty()) {   // not settled: the next one is tried at its time
            if (!busy) {
                std::lock_guard<std::mutex> lock(state_mtx);
                snap_stop_note = err;
            }
            snap_busy = false;
            return;
        }
        frontend::SnapshotWriter::Job j;
        j.path = frontend::path_to_utf8(frontend::path_from_utf8(dir) / frontend::snapshot_name(ms));
        j.bytes = std::move(bytes);
        j.keep = keep;
        j.min_free = frontend::kSnapshotMinFree;
        j.done = [this](frontend::SnapshotWriter::Result r, const std::string& note, const std::vector<std::string>& removed) {
            {
                std::lock_guard<std::mutex> lock(state_mtx);
                if (r == frontend::SnapshotWriter::Result::Written) {
                    std::string line = note;
                    for (const std::string& n : removed) line += (&n == &removed.front() ? "; removed " : ", ") + n;
                    snap_log.push_back(line);
                } else {
                    snap_stop_note = note;
                }
            }
            snap_list_stale = true;
            snap_busy = false;
        };
        snap_writer.post(std::move(j));
    }, false);
}

void App::load_snapshot(int index) {
    if (index < 0 || index >= int(snap_list.size())) return;
    const frontend::SnapshotFile f = snap_list[size_t(index)];
    load_state_from(f.path, f.name, nullptr);
}

std::vector<std::string> App::control_roots() const {
    std::vector<std::string> r;
    if (!state_dir.empty()) r.push_back(state_dir);
    if (!snapshot_dir_cli.empty()) r.push_back(snapshot_dir_cli);
    return r;
}

// The control pipe's commands (control_pipe.hpp): list, save [FILE], load FILE.
void App::control_tick() {
    if (!control) return;
    for (const frontend::ControlRequestPtr& r : control->take()) {
        const frontend::ControlCommand c = frontend::parse_control_line(r->line);
        log(("[ui] control: " + r->line).c_str());
        const bool running = state == AppState::Running && sys.hw && !emu_thread.halted();
        if (c.verb == "list") {
            if (!running) { r->answer("error no title is running"); continue; }
            std::string out = "states folder " + state_dir + "\n";
            for (int i = 1; i <= frontend::kStateSlots; ++i)
                out += frontend::state_slot_label(state_dir, i) + " " + frontend::state_slot_path(state_dir, i) + "\n";
            const std::vector<frontend::SnapshotFile> v = frontend::list_snapshots(snap_dir);
            for (const frontend::SnapshotFile& f : v)
                out += "snapshot " + f.path + " guest " + frontend::snapshot_label(f) + " " + frontend::snapshot_mb(f.bytes) + "\n";
            r->answer(out + "ok " + std::to_string(v.size()) + " snapshot" + (v.size() == 1 ? "" : "s") + " in " + snap_dir);
        } else if (c.verb == "save") {
            if (!running) { r->answer("error no title is running"); continue; }
            if (state_key.empty()) { r->answer("error this start does not take save states (HLE starts do)"); continue; }
            std::string path, err;
            const std::string name = c.arg.empty() ? "control/" + frontend::snapshot_name(guest_ms()) : c.arg;
            if (!frontend::resolve_state_path(control_roots(), name, path, err)) { r->answer("error " + err); continue; }
            make_state([this, r, path](std::vector<uint8_t> bytes, const std::string& e, bool, uint64_t ms) {
                if (!e.empty()) { r->answer("error " + e); return; }
                frontend::SnapshotWriter::Job j;
                j.path = path;
                j.bytes = std::move(bytes);
                j.min_free = frontend::kSnapshotMinFree;
                j.done = [this, r, path, ms](frontend::SnapshotWriter::Result res, const std::string& note, const std::vector<std::string>&) {
                    char t[32];
                    std::snprintf(t, sizeof t, "%llu.%03llu", static_cast<unsigned long long>(ms / 1000),
                                  static_cast<unsigned long long>(ms % 1000));
                    const bool ok = res == frontend::SnapshotWriter::Result::Written;
                    r->answer(ok ? "ok saved " + path + " guest " + t + " s" : "error " + note);
                    std::lock_guard<std::mutex> lock(state_mtx);
                    snap_log.push_back("(control) " + note);
                };
                snap_writer.post(std::move(j));
            }, true);
        } else if (c.verb == "load") {
            std::string path, err;
            if (c.arg.empty()) { r->answer("error load needs a file"); continue; }
            if (!frontend::resolve_state_path(control_roots(), c.arg, path, err)) { r->answer("error " + err); continue; }
            load_state_from(path, frontend::path_to_utf8(frontend::path_from_utf8(path).filename()), r);
        } else {
            r->answer("error unknown command \"" + c.verb + "\" (list, save [FILE], load FILE)");
        }
    }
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
    snapshots_tick();
    control_tick();
    // The rolling snapshots for the menu and the setting's use: listed again
    // after a write, and every 2 s while the settings show (at most once a
    // second).
    const uint64_t now = uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                                      std::chrono::steady_clock::now().time_since_epoch()).count());
    if ((snap_list_stale || (ui.show_settings && now - snap_list_ms > 2000)) && now - snap_list_ms > 1000) {
        snap_list_stale = false;
        snap_list_ms = now;
        snap_list = frontend::list_snapshots(snap_dir);
        std::reverse(snap_list.begin(), snap_list.end());   // newest guest time first
        v.snapshots.clear();
        for (const frontend::SnapshotFile& f : snap_list) v.snapshots.push_back(frontend::snapshot_label(f));
        ui.snapshot_use = snap_dir.empty() ? std::string() : frontend::snapshot_use_text(snapshot_keep(), snap_list);
    }
    ui.snapshot_cli = snapshot_every_cli >= 0 || snapshot_keep_cli > 0;
}
