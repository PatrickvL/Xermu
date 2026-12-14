#pragma once
// chips.hpp — the generic chip models as the Xbox instantiates them: each
// bound to the device clock (device_clock.hpp).
#include "device_clock.hpp"
#include "ac97.hpp"
#include "acpi.hpp"
#include "audio_sink.hpp"
#include "cmos.hpp"
#include "flash.hpp"
#include "ohci.hpp"
#include "pit.hpp"
#include "surround_tap.hpp"

namespace xbox {

// The ACI's host side: the frontend's audio sink, the GP output tap
// (surround_tap.hpp) and the frontend's notices.
struct XboxAudioHost {
    using Sink = AudioSink;
    using Tap  = SurroundTap;
    static Sink* default_sink() { return audio_sink_default(); }
    static void spdif_ac3() { audio_notice::post(audio_notice::kSpdifAc3); }
    // The tap's events: logged once, and a notice for the frontend.
    template<class Ac> static void tap_events(Ac& ac) {
        const uint32_t ev = ac.surround->events;
        if (!ev) return;
        ac.surround->events = 0;
        const uint32_t flags = ac.surround->audio_flags();
        const char* mode = (flags & 0x10000) ? "Dolby Digital" : (flags & 0x20000) ? "DTS"
                         : (flags & 0xFFFF) == 2 ? "surround" : (flags & 0xFFFF) == 1 ? "mono" : "stereo";
        if (ev & SurroundTap::kEvSilent)
            xlog::print(xlog::Level::info, "[ACI] console audio mode %s (AudioFlags %08X): the console's output "
                        "has been silent for 1 s while the GP's six output rings carry sound (PCM out %s, "
                        "S/PDIF %s)\n", mode, flags,
                        ac.ch[ac97::CH_PO].samples ? "running" : "never started",
                        ac.spdif_bursts ? "AC-3 bursts" : ac.ch[ac97::CH_SP].samples ? "PCM" : "not started");
        if (ev & SurroundTap::kEvUseMode) {
            xlog::print(xlog::Level::info, "[ACI] console audio mode %s: its EP program needs EP ROM data Xermu "
                        "does not have (XERMU_EP_YROM: a dump of it); the host plays the GP's six rings "
                        "instead\n", mode);
            audio_notice::post((flags & 0x30000) ? audio_notice::kTapDolby : audio_notice::kTapSurround);
        }
        if (ev & SurroundTap::kEvUseSilent) {
            xlog::print(xlog::Level::info, "[ACI] the console's output is silent: the host plays the GP's six "
                        "rings instead\n");
            audio_notice::post(audio_notice::kTapSilent);
        }
    }
};

using Ac97State = Ac97Controller<DeviceClockRef, XboxAudioHost>;
using CmosState  = Mc146818<McpxCmosBank>;
using FlashState = LpcFlash<Sst49lf040>;
using PitState  = Pit8254<DeviceClockRef>;
using AcpiState = McpxAcpi<DeviceClockRef>;
using OhciState = Ohci<DeviceClockRef>;
static_assert(OhciState::BIT_UNITS == 179 * 1024 && OhciState::STEP_UNITS == 3000 && OhciState::FRAME_TICKS == 716);

} // namespace xbox
