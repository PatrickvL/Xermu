#pragma once
// ---------------------------------------------------------------------------
// input_tools.hpp — what the frontend shows of its input tools: recording
// controller 1 (input_script.hpp), replaying a recording into it
// (input_replay.hpp) and frame advance (systems/microsoft/xbox/
// frame_advance.hpp).  The App fills the view every frame; the running
// bar's Input menu, Settings > Emulation and the badge over the title show
// it.  SDL-free (test_frontend).
// ---------------------------------------------------------------------------

#include <cstdint>
#include <cstdio>
#include <string>

namespace frontend {

struct InputToolsView {
    // Recording: the running title's file ("" none), and a file chosen
    // with Record input to... for the next start ("" none).
    std::string recording, record_armed;
    // Replay: a file chosen for the next start ("" none); the one the
    // running title replays (until its last change), its changes applied of
    // all, and the guest time against the script's end (µs).
    std::string replay_armed, replay;
    bool        replaying = false;
    size_t      replay_done = 0, replay_total = 0;
    uint64_t    replay_us = 0, replay_end_us = 0;
    // Frame advance: on; paused at the end of a frame (waiting for Next
    // frame), and the frames it has paused after since it was turned on.
    bool        frame_advance = false, frame_waiting = false;
    uint64_t    frames = 0;
};

// The file's name without its folders.
inline std::string input_tools_file_name(const std::string& path) {
    const size_t s = path.find_last_of("/\\");
    return s == std::string::npos ? path : path.substr(s + 1);
}

// The lines the badge over the title shows, '\n' between them ("" when
// nothing is on): "Recording rec.txt", "Replaying rec.txt: 12 of 40 changes,
// 3.2 of 9.5 s", "Frame advance: paused at frame 3 (F10: next frame)".
inline std::string input_tools_status(const InputToolsView& v, const std::string& next_frame_key = "") {
    std::string out;
    auto line = [&out](const std::string& l) { out += (out.empty() ? "" : "\n") + l; };
    if (!v.recording.empty()) line("Recording " + input_tools_file_name(v.recording));
    if (v.replaying) {
        char b[96];
        snprintf(b, sizeof b, ": %zu of %zu changes, %.1f of %.1f s", v.replay_done, v.replay_total,
                 double(v.replay_us) / 1e6, double(v.replay_end_us) / 1e6);
        line("Replaying " + input_tools_file_name(v.replay) + b);
    }
    if (v.frame_advance) {
        const std::string key = next_frame_key.empty() ? std::string() : " (" + next_frame_key + ": next frame)";
        if (v.frame_waiting)
            line("Frame advance: paused at frame " + std::to_string(v.frames) + key);
        else
            line("Frame advance: running to the end of the frame");
    }
    return out;
}

} // namespace frontend
