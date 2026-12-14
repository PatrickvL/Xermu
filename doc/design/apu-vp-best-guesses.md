# MCPX voice processor: documented best guesses

Some voice processor (VP) features are not described by any documentation
we have: xemu (`hw/xbox/mcpx/apu`), Cxbx-Reloaded (HLE stubs) and nxbx.
For these, the **register layout** comes from evidence: DirectSound's own
code, which titles link in statically. The **maths** (rates, units, curves)
is a guess. It is kept in named constants (`apu_vp::guess` in
`src/chip/sound/mcpx_apu/mcpx_apu_vp.hpp`) so it can be replaced when documentation turns up.

## Evidence

**DirectSound's code.** Disassembly of the DSOUND section of Halo, Zapper,
Galleon, Ultra Bust-A-Move and AMF Extreme Bowling. All five write the same
set of front-end methods by absolute address (`0xFE82xxxx`). The routines
that build the method arguments are:

- **`SetFilter(DSFILTERDESC)`**: `{dwMode, dwQCoefficient, adwCoefficients[4]}`.
  - CFG_MISC: FMODE in 17:16, `dwQCoefficient & 7` in 20:18. A 3D voice that
    asks for bypass gets mode 3.
  - FCA = `coef[1] << 16 | coef[0]`.
  - FCB = `coef[3] << 16 | coef[2]` for 2D voices. For 3D voices FCB comes
    from DirectSound's own I3DL2 state (voice object +0x138/+0x13C), or 0.
- **`SetEG(DSENVELOPEDESC)`**: `{dwEG, dwMode, dwDelay, dwAttack, dwHold,
  dwDecay, dwRelease, dwSustain, lPitchScale, lFilterCutOff}`.
  - Filter/pitch envelope (`dwEG` 0): ENV1 (attack 11:0, delay 23:12,
    **lFilterCutOff in 31:24**), ENVF (decay, hold, sustain), CFG_MISC 11:0
    (release), ENV0 31:24 (pitch scale).
  - Amplitude envelope (`dwEG` 1): ENV0, ENVA and LFO_ENV 11:0.
- **`SetLFO(DSLFODESC)`**: `{dwLFO, dwDelay, dwDelta, lPitchModulation,
  lFilterCutOffRange, lAmplitudeModulation}`.

  | Field | Multi LFO (`dwLFO` 0) | Pitch LFO (`dwLFO` 1) |
  | --- | --- | --- |
  | CFG_MISC enable bit (set when `dwDelay != 0`) | 14 | 15 |
  | Delay in method `0x350` (voice word 0x50) | 14:0 | 30:16 |
  | Delta in `LFO_ENV` (`0x36C`, voice 0x6C) | 21:12 | 31:22 |
  | Depths in method `0x370` (voice word 0x70), signed 8-bit | amplitude 7:0, pitch 15:8, cutoff 23:16 | pitch 31:24 |

- **Voice setup** writes these shadow words in order:
  0x318, 0x308..0x314, 0x350, 0x36C, 0x370, 0x374, 0x378. Methods
  0x300-0x37C map 1:1 onto voice words 0x00-0x7C, except the SSL methods.
- **Device init** writes methods 0x2A0-0x2B0 once, 0xFFF each, and never
  again. Their meaning is unknown; they are kept as state.
- **Synchronise (0x10C, 0x104)**: no source we have names these. Ultra
  Bust-A-Move's DirectSound (0x15A7D0) writes them only while the FE and SE run.
  It writes 0x10C = 0, sets the status of global notifier 0 (FENADDR + 15) to
  IN_PROGRESS (0x80), writes 0x104 = 2, then polls that status for
  DONE_SUCCESS (1), with a 1 us stall per try and a bounded count. Xermu's
  guess: 0x104 completes global notifier 0 when the FE reaches it, and sets
  ISTS FENINTSTS. 0x10C and the argument 2 are kept but not interpreted.
  Without this the poll always ran to its limit.
- **Voice updates** are bracketed by VOICE_LOCK (0x2FC: 1, then 0).

**Traces.** `XERMU_APU_TRACE=1` logs every front-end method. Halo, Galleon and
Zapper were traced for 200 s each (menus and early play). In all three:

- No filters, LFOs or EF cutoff scales: all those words are 0.
- HRTF is used heavily: in Zapper, 5177 SET_VOICE_TAR_HRTF and about 4800
  HRTF entry loads.
- Target volumes change constantly in small steps. In Zapper the median
  change is 3/64 dB and the 90th percentile 1.6 dB.

## Guesses (`apu_vp::guess`)

| Feature | Guess |
| --- | --- |
| LFO waveform and rate | Triangle in [-1, 1] on a 16-bit phase advanced by `delta` each 32-sample frame (0.023 Hz per unit, up to 23 Hz), after `delay` frames from voice start. |
| LFO and EF pitch/cutoff depth | `depth × 32` in the 4.12 log2 pitch/cutoff units at full swing. This is how the EF pitch scale is applied (xemu), and the EF cutoff scale is its counterpart in ENV1. |
| LFO amplitude depth | gain × (1 + depth/128 × lfo), not below 0. |
| DLS2 channels | **Evidence-based change**: FCA serves both channels. xemu used FCB for the right channel, but DirectSound puts ParaEQ (2D) or I3DL2 (3D) values there. |
| ParaEQ (2D voices, FMODE 2, or 3 when mono) | Peaking biquad (RBJ cookbook). Frequency 2^(FCB[15:0]/4096) of the half sample rate (the DLS2 cutoff encoding); gain FCB[31:16]/256 dB; Q = 2^(q−2) from CFG_MISC 20:18. |
| CUR_VOL ramping | Volumes ramp linearly across each frame from the last frame's gains (unchanged; xemu does not ramp). |

## Open questions

1. LFO rate unit, delay unit (frames? samples? ×16 like the envelopes?) and
   waveform.
2. Units of the LFO depths, and of the ParaEQ gain, frequency and Q.
3. What the I3DL2 FCB values of 3D voices are (DirectSound's 3D/occlusion
   code computes them) and how the VP applies them. Not applied here.
4. ParaEQ for 3D voices: their FCB holds I3DL2 values, so where would the
   ParaEQ parameters go?
5. Where the hardware keeps current volumes (voice words 0x28-0x30?) and at
   what rate they track the targets. Nothing is written to those words.
6. Methods 0x2A0-0x2B0, and 0x104/0x10C (Halo).
7. VOICE_LOCK. A frame that starts while a voice is locked uses that voice
   as it was at the frame before; xemu instead holds the voice processor back
   until the unlock. Either way the VP never sees a half-made update. Which
   of the two the hardware does is open.

To test a guess against a title, trace it with `XERMU_APU_TRACE=1` and
look for non-zero FCA/FCB, 0x350/0x370 and ENV1 31:24 writes. None of the
traced titles exercised them.
