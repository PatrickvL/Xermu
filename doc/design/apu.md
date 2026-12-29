# MCPX APU and audio output

The status of Xermu's sound emulation: the MCPX APU (voice processor, the
GP and EP DSP56300 cores, the mixbins), the AC'97 controller and the host
audio sink.  xemu (`hw/xbox/mcpx/`) is the hardware reference; features no
documentation describes are kept as named best guesses
([apu-vp-best-guesses.md](apu-vp-best-guesses.md)).

## Signal path

```
guest RAM (buffers, SSL streams)
   │  voice processor (VP): up to 256 voices, 32 samples per frame at 48 kHz
   ▼
32 mixbins ── 24-bit words ──► GP DSP X:$1400 (the mix buffer)
                                   │  DirectSound's GP microcode: effects
                                   │  (reverb, I3DL2), the final mix
                                   ▼
          GP output: circular buffers in GP scratch memory (DMA, one
          512-sample ring of 24-in-32-bit words per speaker channel)
                                   │
                                   ▼  every 8 frames (256 samples)
          EP DSP: DirectSound's EP microcode reads the GP rings and writes
          16-bit PCM blocks of 256 samples into the AC'97 ring (EP scratch)
          and the AC-3 stream for S/PDIF
                                   │
                                   ▼
          AC'97 controller (ACI): PCM out / S/PDIF bus masters, free-running
          over one 8 KB circular buffer at 48 kHz of device time
                                   │
                                   ▼
          host AudioSink: SDL3 stream, or the XERMU_AUDIO_WAV file
```

The guest never sees host timing: frames run at exactly 1500 per second of
device time (48000 / 32), and the AC'97 consumes its buffers at 48 kHz of
device time.  The host sink buffers, resamples by at most ±0.5 % to follow
the host clock (`audio_drift.hpp`) and drops or underruns, never blocks.

DirectSound's mixbin convention (the GP microcode reads them so): 0-5
front left, front right, centre, LFE, rear left, rear right; 6-19 effect
sends (reverb, I3DL2 and the like); 20-31 free for titles.  A voice routes
to up to eight bins, each at its own volume.

## Components

| Part | File | State |
| --- | --- | --- |
| Front end (NV1BA0 methods), voice lists, idle-voice traps, notifiers, VOICE_LOCK, FE memory fence | `src/chip/sound/mcpx_apu/mcpx_apu.hpp` | Implemented. The SE reports each idle voice still linked once per frame (SE2FE_IDLE_VOICE trap + interrupt); DirectSound titles were seen to take these traps and unlink the voices. |
| Voice processor: buffers and SSL streams through the SGE tables, PCM 8/16/24/32, mono/stereo, Xbox ADPCM, pitch (8-point Lagrange resampler), EA/EF envelopes, volumes and headroom, DLS2 low-pass, ParaEQ, LFOs, HRTF for 3D voices, multipass voices | `src/chip/sound/mcpx_apu/mcpx_apu.hpp`, `src/chip/sound/mcpx_apu/mcpx_apu_vp.hpp` | Implemented; unit-tested (`test_apu_vp`). LFO/ParaEQ/EF-cutoff maths are best guesses, untested against hardware (no traced title uses them). |
| GP DSP: DSP56300 core (interpreter with decoded-handler cache, plus an x86-64 JIT), MCPX peripherals, DMA engine (scratch, circular scratch, FIFOs), bootstrap, frame/idle handshake | `src/chip/dsp/dsp563xx/dsp56300.hpp`, `src/chip/dsp/dsp563xx/dsp56300_jit.cpp`, `src/chip/sound/mcpx_apu/mcpx_dsp.hpp` | Runs DirectSound's GP microcode every frame. Titles that used to wait on the scratch command word (scratch+0x810) were seen to get past it and to produce sound. |
| EP DSP: the same core, every 8 frames (256 samples) | same | Runs DirectSound's EP program. Observed: it reads the GP's output rings and writes the 256-sample PCM blocks the AC'97 plays. S/PDIF IEC 61937 (AC-3) bursts are recognised and not played; the AC-3 content itself is unverified. |
| AC'97 controller: codec registers, PCM out / S/PDIF / PCM in / mic bus masters, interrupts | `src/chip/sound/ac97/ac97_controller.hpp` | Implemented; unit-tested, including six-channel PCM out in WAV/SDL order. Inputs are a silent codec. |
| Host sink | `src/systems/microsoft/xbox/audio_sink.hpp`, `src/audio_sdl.hpp`, `src/audio_drift.hpp` | SDL3 stream with drift control (frontend), WAV writer (`XERMU_AUDIO_WAV=<file>`, headless), null sink. Reset at every machine power-on. |

### Threads and cost

Each frame's work (the SE's voice-list scan, the VP, the GP and EP runs)
runs on the CPU thread (since 82a44dd1; before, it was a job on an APU
thread, measured below); its guest-visible results are committed one frame
later through the device event queue (see the header of `mcpx_apu.hpp`).

The DSP JIT is on by default (`XERMU_DSP_JIT=0` turns it off;
`XERMU_DSP_JIT_STATS=1` prints block counts when a core goes away).  Each
core has its own code cache, invalidated per P-memory word written.
Compiled blocks stop at peripheral accesses (DMA control, interrupt
register) and peripheral bit tests, which the interpreter runs.  A
program that polls such a bit in a one-instruction loop until a DMA list
ends (`brclr #7,x:$ffffc5,*`, `jclr` alike) has the passes up to the end
of the list, or of its budget, counted in one step.

DSP cycle counts follow the DSP56300 manual's Table A-1 (T, plus one
cycle each for pre-update ea modes, a long absolute address and a long
immediate where the table says so) and the sequence delays of A.2.6 that
are stated exactly: +1 for a conditional change of flow not taken, +1 /
+3 for an annulled REP / DO, +1 for a one-instruction DO loop.  REP
counts its instruction's cycles once per iteration.  Not modelled: the
data ALU and address-generation interlocks (A.2.3, A.2.4), stack
extension delays (A.2.5), JMP/RTI to LA (A.2.6.1-2) and interrupt abort.
A DMA list takes no cycles from the core (until 2026-12 one cycle per
word was charged, our own guess): it runs for a time beside the program
and reports its end of list when that has passed, fitted to the GP's
polls in Emusyne hardware research (raddad772: snd_G2, snd_G3; within
14 % of every case): a block out max(145 + 0.59 x bytes, 1.22 x bytes)
cycles, in max(260 + 0.56 x bytes, 5.54 x words, 4.73 for 16-bit
items), plus 10 to start; blocks do not overlap.  Time the core idles
between frames counts, so a list started before the idle is done unless
it is longer than the idle.  Measured per GP frame (HLE, frame 6000): Ultra
Bust-A-Move 19 070 -> 22 253 cycles, Halo 12 376 -> 13 294, Galleon
3 798 -> 4 280; output unchanged (the budget was then 106 700).

The GP and EP run one single-cycle instruction each 7.50 ns: 133.3 MHz
(733.33 MHz / 5.5), so a frame has 88 888 cycles (Emusyne hardware
research, raddad772: snd_T and snd_EP time loops of known instructions
with the TSC; XODK's headroom search on a console finds about 88 800).
The same rows give the cycles of each kind of instruction: 20 of 25 match
this model (`test_apu_dsp`, snd_T); the others are the interlocks below
and taken JCLR / RTS to a loop's last address.

The interlocks' size was estimated from interpreter traces (HLE, GP
frames 6000-6199 and EP runs 750-949, the rules of the manual's 3.5 and
A.2.3-A.2.4 applied offline to the executed instructions with a local
tool; an estimate, not a hardware measurement).  GP: Ultra Bust-A-Move
+1 490 cycles per frame (+6.7 %), Halo +1 119 (+8.4 %), Galleon +146
(+3.4 %); almost all are arithmetic stalls in DirectSound's mixing loops
(`add x0,a` followed by `move a,x:(r1)+`, once per sample).  EP: +350 to
+356 cycles per run (+3.3-4.4 %), mostly an address-generation interlock
at the top of a 256-iteration loop.  That is at most 1.4 % of the GP's
frame budget; the titles measured use under a quarter of it, so no frame
overruns, and the GP's progress within a frame is not visible to the CPU
(its results are committed a frame later).  Left unmodelled for that
reason.

Measured 2026-11-30 on three DirectSound titles (Zapper, Halo and Ultra Bust-A-Move; AC power, host lightly
loaded, per frame of 32 samples; real time allows 667 µs per frame for
everything): VP 13-21 µs, GP 73-105 µs (12 000-28 000 of the 106 700 cycles then assumed
a frame allows), EP 7-10 µs.  The APU thread was therefore busy for a fifth
of real time or less, and none of the titles measured was held below real
time by the APU.

Measured 2026-12-01 in Ultra Bust-A-Move (HLE, headless, 77 s of guest
time run in about 15-17 s, so 4-5 times real time; thread CPU time per
frame, three interleaved runs each): it plays 27 voices per frame on
average, 85 % of them pitched down.  The VP's resampler dominated:
VP 57-59 µs, GP 33 µs, EP 3 µs per frame, and at 92 % of the commits
the CPU thread found the frame not yet done, so headless runs of this
title waited on the APU thread.  The resampler now computes four output
samples at a time on x86-64 (same results bit for bit; a mono voice's
second channel is not computed twice): VP 41-42 µs, the run 10 % shorter
(16.6-16.9 s to 14.9-15.1 s).

Measured again 2026-12-01 (Ultra Bust-A-Move, HLE, 27.6 s of guest time,
`XERMU_DEVICE_THREADS=1`, AC power, three interleaved runs each, other
sessions loading the host): GP 122-132 µs per frame, because the effect
code DirectSound runs with SR.SM set (a 32-iteration loop at
P:$0739-$0760 in this title) was left to the interpreter: 11 030 of
about 13 200 GP instructions per frame ran in compiled blocks.  The JIT
now compiles such blocks (13 060 per frame): GP 54-80 µs.  The VP now
reads runs of source samples straight from RAM instead of one sample at
a time through the page and container checks, and the resampler loads
each kernel point as a pair (value, difference to the next): VP 43-46 ->
25-33 µs.  The whole run went from 10.9-12.2 s to 6.9-9.4 s of wall time
(7.9-8.8 s -> 5.0-6.8 s per 20 guest seconds).  Halo (19.4 guest
seconds, two runs each): GP 57-59 -> 47-53 µs, VP 14.4-14.8 ->
11.1-12.1 µs.  Output identical (WAV md5, Ultra Bust-A-Move, Galleon,
Halo, both thread modes).

GP JIT blocks span conditional branches forward inside them (BRCLR,
BRSET, Bcc, Jcc to a later instruction of the block): each path through
the block gets its own code for the instructions after the branch target,
so the flags an exit needs and the cycles and instructions before it stay
constants of the path.  The hot loops of DirectSound's GP program have such
a branch in their body (P:$0189-$0190, P:$0229-$0230 and P:$073B-$0760 in
Ultra Bust-A-Move: two to three block transitions per iteration before).
A block that iterates the current DO loop checks the loop state once and
then only the budget and LC per iteration.  Measured on 32 recorded GP
frames per title, replayed offline (end state checked against the
recording): host instructions in compiled code -26 % (Ultra Bust-A-Move),
-12 % (Halo), -27 % (Galleon); time per frame -19 %, -8 %, -21 % (three
interleaved runs, AC power, host loaded).  In whole runs (Ultra Bust-A-Move,
29.4 guest seconds, `XERMU_DEVICE_THREADS=1`, three interleaved pairs, host
loaded): GP 34.4 / 46.8 / 74.6 -> 31.4 / 36.5 / 67.3 µs per frame.  Output
identical: WAV md5 with the JIT on and off, Ultra Bust-A-Move, Galleon,
Halo, both thread modes.  Keeping A and B in host registers across a block
was tried and measured slower (Ultra Bust-A-Move +3-5 %): not kept.

## Host output: speakers, console audio mode, the six-ring tap

DirectSound's GP program writes its final mix every frame as six blocks of
32 samples, one per speaker mixbin (front left, front right, center, LFE,
back left, back right: X:$1400 + 32 * bin), to rings in its circular
scratch, where the EP reads them to downmix (stereo modes) or encode
(Dolby Digital).  Seen in Ultra Bust-A-Move, Halo and Galleon in the
stereo, surround and Dolby Digital console modes.

The console's audio setting, which titles read from the EEPROM's
AudioFlags, is a frontend setting (Settings > Audio > Console audio mode;
headless `XERMU_AUDIO_MODE=surround|dolby_digital`): Stereo leaves the
EEPROM's own value; Surround sets 0x2, Dolby Digital 0x10002 (surround and
AC-3).  In the surround and Dolby Digital modes DirectSound loads an EP
program that reads tables at EP Y:$800-$FFF (seen: Y:$800-$FC9 in Halo),
which nothing writes: the EP's data ROM on the console, whose contents
Xermu does not have and does not ship.  The EP then makes no output: PCM
out stays silent and S/PDIF carries no AC-3.  Measured (HLE, 20 000
steps): the EP never idles in these modes, it runs its whole budget
(853 330 of 853 600 cycles) every EP run, and its output FIFO cursor
(EPOFCUR0) never moves (Halo and Ultra Bust-A-Move in Dolby Digital,
Galleon in surround); in stereo it idles after 7 900-10 700 cycles and
the cursor moves.  Halo and Ultra Bust-A-Move reached the same frame and
method counts in both modes, so neither waited on the EP's cursor in
that time; Halo read nothing of the EP's memory through the register
window.  Since the EP's output is nothing in that state anyway, an EP
whose program has read the missing ROM is parked (not run any more) after
three EP runs in a row that do not idle, until the next EPRST write
(logged once); never with a dump.  Measured with it (HLE, 20 000 steps):
WAV, frame and method counts identical in Halo and Ultra Bust-A-Move
(Dolby Digital), Galleon (surround) and Halo (stereo, never parked).

EP Y:$800-$FFF is a read-only region of the EP (`EP_YROM_BASE`): reads
give zeros, writes are dropped, and neither is reported as an access
outside memory.  `XERMU_EP_YROM=<file>` loads a dump of the ROM at run
time (8 KB: 2048 words, 32-bit little-endian, low 24 bits used); then the
console mode alone no longer sends the host the GP's rings (the silent-
output fallback below still applies).  No dump has been tried: whether
DirectSound's EP program then produces correct output is untested.

What the host plays (`src/systems/microsoft/xbox/surround_tap.hpp`, `src/chip/sound/ac97/ac97_controller.hpp`):

| Console mode (EEPROM) | Host stereo | Host 5.1 |
|---|---|---|
| Stereo (or mono) | PCM out, unchanged | PCM out on the front pair, the rest silent (no upmix) |
| Surround, Dolby Digital | the six rings, ITU downmix | the six rings |

- The six rings replace the guest's stream (PCM out, else S/PDIF PCM) at
  the same frame count and device time; when
  neither stream runs, the AC'97 clocks the rings itself.  Without the
  six-ring pattern for more than 8 GP frames, the guest's stream goes out.
- Incompatibility detection, any mode: when the guest's stream has carried
  no sample above 4 LSB for 1500 GP frames (1 s) in which the rings carried
  sound, the guest's output counts as silent and the rings play, until the
  guest's stream carries sound again.  An S/PDIF stream with IEC 61937
  (AC-3) bursts is not decoded.  Each case is logged once (`[ACI]`, info)
  and shown as a frontend notice.  It only reads device state: nothing
  guest-visible changes.
- The host's layout is the sink's: stereo, or 5.1 when the device has six
  channels.  The frontend offers 5.1 under Speakers only when the output
  device reports six or more channels (SDL's device format, checked again
  when it opens, and on every audio device change); a stored 5.1 setting is
  kept but played as stereo, with a notice, while the device cannot.
  Headless: `XERMU_AUDIO_SURROUND=1` makes the WAV 5.1, else stereo.
  Conversions are ours (the ITU-R BS.775 downmix L = FL + 0.7071 (FC + BL),
  R likewise, no LFE, saturated), not SDL's or the platform's.

Measured with the six rings in Dolby Digital mode (HLE, 8000 steps, ~7.5
guest seconds): Ultra Bust-A-Move FL -21.4 / FR -22.3 dBFS, other channels
silent; Galleon FC -39.9 dBFS only; Halo FL/FR -23.5, BL/BR -29.5, FC/LFE
-78.8 dBFS.  No real 5.1 device has been tried: 5.1 output is verified only
in WAV files.

## Verifying sound headlessly

    XERMU_AUDIO_WAV=out.wav XERMU_HDD_DIR=<scratch> test_runner --run-steps N game.xbe

writes the AC'97 PCM-out stream (48 kHz, 2 or 6 channels).  `xermu_capture`
takes the same variable.  Check the file with signal measures, since nobody
listens: RMS per second, peak, sample-to-sample jumps above 0.25 (clicks),
repeated non-silent blocks (a stuck buffer), the spectrum of the loudest
second, and the WAV's length against the device time run (frames / 1500).

The GP's output per frame, for comparisons that lost SE frames must not
shift (they shift the AC'97 stream by 32 samples each):

    XERMU_APU_GP_DUMP=gp.dump [XERMU_APU_GP_DUMP_RING=0x800] test_runner ...
    tools/apu_gp_dump.py gp.dump                  # the streams
    tools/apu_gp_dump.py gp.dump 0x8000 ring.raw  # one ring, float32

records every GP DMA to guest memory with its GP frame, buffer, DSP
address, scratch base, offset and ring size (format in `ApuState::gp_dump`,
`src/chip/sound/mcpx_apu/mcpx_apu.hpp`); `XERMU_APU_GP_DUMP_RING` keeps only circular-scratch
transfers into rings of that many bytes.  Off unless the variable is set.
Seen with DirectSound's GP microcode: mixbins 0-5 (X:$1400, 32 words per
bin) go to six 0x800-byte rings at scratch 0x8000-0xAFFF after the
frame's effect code has run, and bins 11-31 (from X:$1560) to scratch
0xB000.

The mix buffer is one backing store in X RAM: its top 0x400 words
(X:$0C00-$0FFF) are also visible at X:$1400-$17FF, the window the GP's
DMA descriptors read (xemu's DSP X address map).  A microcode may write
the final speaker mix at either address; separate arrays silence one
side.  Seen in Black (HLE, 35 guest seconds): its GP program wrote the
speaker bins at X:$0C00-$0CBF and copied them out through X:$1400, so
with separate arrays the EP's input rings were zeros; with the
alias the AC'97 PCM out carries the intro movie from 21 s (peak ~16k,
about half scale) in both device-thread modes.

## Unit tests

- `test_apu_dsp`: DSP56300 instruction semantics against known results
  (ALU, MAC, moves, DO/REP loops, stack, addressing modes), the MCPX glue
  (DMA, bootstrap, frame handshake), threads, voice positions.
  Also the EP's start (its program from EP scratch through the boot
  ROM's copy, as the GP's) and its data ROM region (Y:$800-$FFF:
  zeros or a given dump, writes dropped, interpreter and JIT).
- `test_apu_dsp_jit`: 10 000 random programs, JIT against interpreter,
  bit-exact.
- `test_apu_gp_effects`: XODK's GP effects program (`tests/xodk`, MIT) as
  its driver configures it (reverb, chorus, flanger, compressor,
  distortion, echo, equalizer, gargle; 11 cases of 1000 frames of noise):
  the output of every frame against the hash XODK's `dsp_frame_runner`
  (Matt Borgerson's dsp56300-emu) gives for the same scenario, and the
  cycles a frame against this model's and the console's. With
  `--runner` it is a drop-in for that runner: XODK's
  `tests/apu_effects_host` then compares the output with XODK's reference
  models ([testing.md](testing.md#xodk-apu-effects)).
- `test_apu_dsp_silicon` (optional): the dsp56300 project
  (github.com/xemu-project/dsp56300, MIT) publishes test programs with
  results captured on MCPX silicon (its `tools/difftest/goldens`); none of
  it is in this tree.  With `XERMU_DSP56300_GOLDENS` pointing at a local
  clone's goldens directory, the test runs every case on the interpreter,
  each starting from the silicon state after the previous one, and fails
  on any difference; skipped otherwise (score:
  [testing.md](testing.md#dsp56300-silicon-goldens)).
  Fixed from the comparison: CMPU; LUA into any register; modulo
  addressing (wrap only in the direction of travel, block steps for
  |N| > M+1, a plain add for N = M+1), reverse carry for (Rn)- and -Nn,
  multiple wrap-around for every M with bits 15:14 = 10; REP #0 skips its
  instruction, DO with a count of 0 annuls the loop; SR.SM saturation
  (the JIT compiles a block for the SM it finds and guards it);
  IFcc / IFcc.U (were decoded as register moves); MAX/MAXM set C when no
  transfer happens; multiply-with-shift counts 0 and >= 24 give 0; one
  DO-loop end per instruction (nested loops sharing LA); SC counts pushes
  and pops; CLB, EXTRACT(U), INSERT, MERGE, NORMF and VSL emulated; a
  stack error is taken after a shadow of fetch-stream words that depends
  on the instruction (REP and its instruction count two), with SE set no
  further stack error is taken; DO FOREVER decrements LC every pass.
  `test_apu_dsp` has own programs for each of these rules.  Ultra
  Bust-A-Move, Galleon and Halo (HLE, 8000 steps): WAV identical before
  and after these fixes.
- `test_apu_vp`: ADPCM blocks against a reference IMA decoder, envelopes,
  VP frames (pitch, interpolation, stereo, volume/headroom, streams across
  segments), resampler, best guesses, HRTF, ACI DMA and channel order.
- `test_audio_host`: the drift controller and sink behaviour; host 5.1 (the
  GP ring blocks to channels by mixbin, 5.1 frame order and 24 -> 16-bit
  conversion, the pattern detected and lost, the stereo downmix).
- `tests/apu.asm`, `apu_voice.asm`, `ac97.asm`: register-level guest tests.

## Hardware-only unknowns

Questions that only a measurement on a real console (or documentation we
do not have) can settle.  What Xermu does for each is in brackets; none
of it is verified on hardware.

1. **Resampler.**  How the VP interpolates between source samples
   [8-point Lagrange, weights rounded to 65536ths, no band limit, as
   Emusyne's voice code describes console measurements (an impulse half a
   sample away: 1225, -245, 49, -5 2048ths each side); not measured by
   Xermu].
2. **Envelope curves and units.**  Attack, hold, decay and release shapes
   and their count unit [xemu's rules: counts in frames x16, linear
   attack, exponential decay and release].  No traced title wrote a
   non-zero envelope, so the titles here cannot check them.
3. **Parameter changes within a frame.**  Whether new target volumes and
   pitch apply at the next frame or glide, and where the current values
   live in voice memory [volumes ramp linearly across one frame, pitch
   changes at the frame edge].
4. **LFOs, ParaEQ, the EF cutoff scale, the I3DL2 values of 3D voices**
   [best guesses in `apu_vp::guess`; I3DL2 not applied].
5. **HRTF filter.**  The VP's HRIR length, interpolation and interaural
   delay [31-tap HRIR plus a fractional delay, xemu's model].  The tap
   bytes are sign-magnitude minifloats (`apu_vp::hrir_tap`, values as
   reported by xbased; the HRIRs DirectSound loads in Zapper and Halo are
   decaying impulse responses only when read this way), used at their own
   gain; not compared against hardware output.
6. **VOICE_LOCK.**  Whether a locked voice holds the whole VP back or is
   used as it was [used as it was].
7. **Frames while the front end is stopped.**  Run late or skipped, and
   how fast the hardware takes a trap [owed, up to 8, run late].
8. **XGSCNT granularity.**  Whether the sample counter steps by 32 at
   each frame or counts samples [32 per frame, as xemu].
9. **Clocks.**  Whether the APU's frame clock and the AC'97 link's 48 kHz
   come from one source or drift against each other [one clock: both
   exact in device time].
10. **AC'97 bus master.**  Answered by a console's reads (sy_ac97):
    an output channel fetches 64 samples ahead in bursts of 16, and
    CIV, PICB and the buffer-done status follow the fetch; PIV reads
    CIV; the last valid buffer done sets LVBCI only (CELV stays clear)
    and the walk goes on from descriptor 0; Global Status reads 4- and
    6-channel capable.  The codec is a Wolfson WM9709 with no volume
    registers.  Open: whether a channel reset empties the FIFO (the
    console's first buffer after a reset ran 122 frames of 128, the
    model's 96); S/PDIF out is modelled like PCM out and the inputs a
    frame at a time, both unmeasured.
11. **DSP DMA.**  Cycles a block costs, sub-item alignment of circular
    rings, the "zero generator" DSP address range, peripherals seen in Y
    space [one cycle per word; rings masked to whole items; the other two
    not modelled].
12. **DSP pipeline.**  Data ALU and address interlocks, stack extension
    delays [not modelled].
13. **EP data ROM** (Y:$800-$FFF) contents [none in the tree; a file the
    user supplies, XERMU_EP_YROM].
14. **Unread mixbins.**  What becomes of bins no GP ring reads (Galleon's
    bins 6/7) [dropped].
15. **FE methods 0x104 and 0x10C.**  What they do, and what 0x104's
    argument (2 in DirectSound) selects [0x104 completes global notifier 0
    and sets FENINTSTS; 0x10C is kept only; apu-vp-best-guesses.md].

## Open items

- **Block seams in the analog output (fixed in part).**  DirectSound
  starts the EP and the AC'97 together, with the EP's output FIFO pointer
  384 samples ahead of the AC'97.  Its EP program (as observed) initialises
  on its first run, arms itself on the second and writes a 256-sample block
  from the third.  When the DSPs ran only at frames, the first run was at
  the first frame, each block landed behind the AC'97's position, and the
  AC'97 played the part of every block before its position one ring lap
  (43 ms) stale: a seam at the AC'97's position and one at the block end.
  A DSP released from reset now runs at once, until it idles; the EP's
  blocks then land about 87 samples ahead of the AC'97.  Measured after
  the change: no seams in Halo and Galleon under HLE (Halo had them
  before).  What remains: each SE frame lost while the front end is
  stopped (next item) moves the EP 32 samples further behind the AC'97,
  and three lost frames use up the margin.  In Ultra Bust-A-Move (DirectMusic), which
  traps the front end constantly, seams remain under both kernels: under
  HLE 5-7 % of the frames were lost in two runs, under oxkrnl about 1 %.
  Those HLE runs were mostly loading: measured later in windows of 15000
  frames (10 s) while its music played, 17-25 % were lost, about the same
  before and after the HLE scheduler started to follow thread priorities.
  The cause was under HLE: a kernel call that ended a thread's turn
  fast-forwarded device time to the next interrupt as an HLT does (up to
  1024 ticks, two frames), and a blocked step's 716-tick advance did not
  stop at an interrupt, so DirectSound's ISR, which resumes the front end,
  often ran 8 or more frames after the trap (about half of the traps,
  some 32 or more).  With both changed, in one headless run of 150 s:
  every trap resumed within a frame, and 1.0-2.1 % of the frames were lost
  per 10 s window, and the seams remained (metric 1.3 at the block
  phases).  Since frames due while the front end is stopped run late
  (next item), no seams were measured in that title under HLE (77 s);
  under oxkrnl not re-measured yet.
  Gauntlet Dark Legacy, captured under oxkrnl with scripted input: 20 jumps
  above 0.25 from 7.3 s of a 12 s WAV, seams at the block phases (7/8,
  30/31), and the GP's output per frame (XERMU_APU_GP_DUMP) about 8
  frames shorter than the WAV; around the jumps the WAV matched that
  output only between 256-sample block edges, and none of the jumps was
  in it.  The same title's jumps under HLE (three in 8000 steps) were in
  the GP output: a stream voice ran out of queued data mid-sound and fell
  silent at a frame edge (15 times in that run).  After the HLE timing
  changes above, a headless HLE run of 67 s had no jumps above 0.25 and
  no seams (stream cuts not traced separately).
- **SE frames due while the front end is stopped (run late, a modelling
  choice).**  The SE stalls while the front end is trapped or halted (as
  in xemu).  Frames due meanwhile are now owed, up to 8 (one EP block,
  5.3 ms; beyond that they are lost), and run one after the other at the
  first device tick after the CPU resumes the front end (not within the
  FECTL write: DirectSound reads FECTL back after a resume and writes it
  again, and a trap in between would stick).  Whether the hardware SE runs such
  frames late or skips them is not documented, nor how fast hardware takes
  the trap.  The choice follows xemu, whose frame thread waits while the
  front end is stopped and afterwards runs the frames it fell behind by
  without pacing, as long as it is less than one EP block behind.  A
  skipped frame moves the EP's blocks 32 samples behind the free-running
  AC'97 (the seams above) and slows the sample counter (XGSCNT,
  DirectSound's clock).  Owing up to 32 frames was tried earlier, when
  traps under HLE often took 8-31 frames: the frames ran in bursts and
  the seams got worse.  Measured in Ultra Bust-A-Move (HLE, headless,
  77 s): before the change 1.2-2.1 % of the frames were lost per 10 s
  window, every trap resumed within a frame, seam metric 1.3 at the block
  phases and 221 jumps above 0.25; with the frames owed, 1 frame was
  lost, no seams were measured and 1 jump remained (WAV identical with
  XERMU_DEVICE_THREADS=0 and 1).  Halo (36 s) lost 2 frames before and
  none after; Gauntlet Dark Legacy (67 s) and Rayman Arena (41 s) lost
  none either way.
- **Not verified yet:** reverb and other GP effects against expected
  output, WMA/streaming paths, 3D audio against a reference.  Under oxkrnl
  Ultra Bust-A-Move was run: it plays music.  Checked so far (HLE,
  the mixbins dumped next to the AC'97 output): in The Simpsons: Road Rage, whose GP
  runs the reverb lists, no voice sent to the effect bins, and from 42 s
  on the output matched the front mixbins at unity gain, about 2430
  samples later (residual -55 to -78 dB); in Galleon, the output tracked
  the centre bin at -3 dB in both channels.  Lost SE frames shift the
  output against the frames by 32 samples each, so a wet/dry comparison
  needs output taken per frame (XERMU_APU_GP_DUMP, above).  With it:
  Galleon loads no effect image, its GP passes bins 0-5 to the output
  rings unchanged, and what it sends to bins 6/7 reaches no ring (whether
  hardware drops it too is untested).  In The Simpsons: Road Rage (temporary
  test hook, not committed), an impulse put into bin 0 came out of the
  front-left ring unchanged; impulses into bins 6-13 reached no output
  ring; one into bin 11 reached the effect code's input ring at 0.32 of
  its level, but every reverb delay line stayed zero, so its reverb
  produced nothing.  Whether that is the title's reverb setting (never
  set, or off) or an emulation fault is not known yet.
  Traced further (HLE, headless, 104 s with scripted controller input
  into what looked like gameplay): the title sends nothing to the
  effect bins (the GP's effect-send ring, bins 11-31, stayed zero in
  every frame), so its delay lines stayed zero too.  After the effect
  image loaded, the GP's command block never changed, and DirectSound
  wrote nothing to GP memory through the register window: no effect
  parameters were sent.  Its reverb output therefore says nothing about
  the emulation; checking it needs a title or test program that sends a
  voice to an effect bin.  Every GP scratch DMA (circular and plain) had
  its base, offset and ring size aligned to the item size, in this title
  and in Halo, Turok, Rayman Arena, Gauntlet Dark Legacy, Ultra
  Bust-A-Move and Zapper (30 s each, none of which sent to the effect
  bins either).
  The path a GP reverb takes is now unit-tested with a program of our
  own (`test_apu_dsp`, test_reverb_send): a voice routed to effect bin 6
  only, a feedback comb filter on the GP (y[n] = x[n] + 0.5 y[n-200])
  whose delay line lives in circular scratch memory with separate read
  and write descriptors (offsets written back, the 800-byte ring
  wrapping inside a transfer), output through FIFO 0.  The output
  matches the filter computed in the test sample for sample (echoes
  0.5, 0.25, 0.125, ... every 200 samples), inline and on the APU
  thread, JIT on and off.  DirectSound's own reverb microcode is still
  untested: that needs a title or program that uses it.
- **Quiet Turok Evolution captures (not a fault).**  A capture under the
  guest kernel with START pressed at 13 s guest went from 15-24 % peaks
  to 1-2 %.  The frames show the press skipping the intro movie to the
  title screen, whose ambience is that quiet; an HLE capture with the
  same press gives the same levels (1-2 % peak, RMS 0.2-0.4 %), and runs
  without the press stay in the movie and stay loud (two guest-kernel
  images and three capture builds compared, all the same).
- **Circular scratch rings in whole items (best guess, untested on
  hardware).**  A circular-scratch DMA drops the sub-item bits of its
  base, offset and ring size, so a sample never splits across the wrap.
  The author of another emulator reports DirectSound reverb rings of
  2 mod 4 bytes at odd bases in WWE Raw 2 and Whiplash (size 0x31AC2,
  base 0x7A02B), and static every ~1.06 s from the 16-bit shift at each
  wrap until the masking.  We have not run those titles; all the rings
  of the titles we traced were aligned, so they are unaffected
  (unit test in `test_apu_dsp`).
- **The Simpsons: Road Rage's GP effect setup went wrong (fixed).**  After its effect
  image was loaded, its GP program rebuilt a circular-scratch DMA
  list with zero parameters; the list's transfers overwrote GP X memory
  from $000 and the GP ran into garbage descriptors (logged as "DMA format
  4 not handled" and a DMA to $F0F0F0).  Cause: its effect code calls a
  subroutine (BSR) as the last instruction of a DO loop, and the core did
  not end the loop's pass on the return to LA + 1, so the RTS after the
  loop popped the loop's stack entry and the program restarted at P:0,
  clearing X memory.  RTS now counts as sequential flow for the loop end
  (xemu does the same).  Measured after the fix: no GP DMA errors, and
  the title plays sound from 28 s into a 96 s run (HLE; -27 dBFS).
- **The front end stayed trapped after DirectSound set the APU up again
  (fixed).**  The SE's idle-voice reports wait in a queue and the front
  end traps on the next one when the CPU resumes it.  DirectSound halts
  the front end, resumes it, then reads FECTL back and writes it again;
  a report queued from before the halt trapped the front end within the
  resume, the write-back kept the trap mode, and with the interrupt
  status cleared nothing resumed it: the SE stalled for good and the title
  went silent.  A CPU resume now takes the next queued report at the next
  device tick, not within the write, so the read-back sees the front end
  running.  (A first fix dropped the queued reports at every halt, but
  DirectSound's trap handler halts and resumes the front end after each
  report too: the SE never reached the later idle voices of a frame.
  MechAssault's 3-voice stream group unlinks only on its last voice's
  report, so a FlushEx loop waited for it for good at the mission start.)
  Measured in Rayman Arena (HLE): the SE keeps running past 12 s (audio
  frames for 38 s of a 40 s run); MechAssault reaches its first mission.
- **Movie audio repeated in Kabuki Warriors (open, not the APU as far as
  seen).**  During an intro movie, a looping 16384-sample DirectSound
  buffer played unchanged for 46 s under HLE while the video advanced
  slowly; the buffer was not refilled.  The voice plays as programmed;
  why the title's player falls behind is not yet known.
