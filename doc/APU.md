# MCPX APU and audio output

The status of Xermu's sound emulation: the MCPX APU (voice processor, the
GP and EP DSP56300 cores, the mixbins), the AC'97 controller and the host
audio sink.  xemu (`hw/xbox/mcpx/`) is the hardware reference; features no
documentation describes are kept as named best guesses
([APU_VP_BEST_GUESSES.md](APU_VP_BEST_GUESSES.md)).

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
| Front end (NV1BA0 methods), voice lists, idle-voice traps, notifiers, VOICE_LOCK, FE memory fence | `src/xbox/apu.hpp` | Implemented. The SE reports each idle voice still linked once per frame (SE2FE_IDLE_VOICE trap + interrupt); DirectSound titles were seen to take these traps and unlink the voices. |
| Voice processor: buffers and SSL streams through the SGE tables, PCM 8/16/24/32, mono/stereo, Xbox ADPCM, pitch (windowed-sinc resampler), EA/EF envelopes, volumes and headroom, DLS2 low-pass, ParaEQ, LFOs, HRTF for 3D voices, multipass voices | `src/xbox/apu.hpp`, `src/xbox/apu_vp.hpp` | Implemented; unit-tested (`test_apu_vp`). LFO/ParaEQ/EF-cutoff maths are best guesses, untested against hardware (no traced title uses them). |
| GP DSP: DSP56300 core (interpreter with decoded-handler cache, plus an x86-64 JIT), MCPX peripherals, DMA engine (scratch, circular scratch, FIFOs), bootstrap, frame/idle handshake | `src/xbox/apu_dsp.hpp`, `src/xbox/apu_dsp_jit.cpp` | Runs DirectSound's GP microcode every frame. Titles that used to wait on the scratch command word (scratch+0x810) were seen to get past it and to produce sound. |
| EP DSP: the same core, every 8 frames (256 samples) | same | Runs DirectSound's EP program. Observed: it reads the GP's output rings and writes the 256-sample PCM blocks the AC'97 plays. S/PDIF IEC 61937 (AC-3) bursts are recognised and not played; the AC-3 content itself is unverified. |
| AC'97 controller: codec registers, PCM out / S/PDIF / PCM in / mic bus masters, interrupts | `src/xbox/ac97.hpp` | Implemented; unit-tested, including six-channel PCM out in WAV/SDL order. Inputs are a silent codec. |
| Host sink | `src/xbox/audio_sink.hpp`, `src/audio_sdl.hpp`, `src/audio_drift.hpp` | SDL3 stream with drift control (frontend), WAV writer (`XERMU_AUDIO_WAV=<file>`, headless), null sink. Reset at every machine power-on. |

### Threads and cost

Each frame's work (the SE's voice-list scan, the VP, the GP and EP runs) is
a job on the APU thread; its guest-visible results are committed on the CPU
thread one frame later (see the header of `apu.hpp`).
`XERMU_DEVICE_THREADS=0` runs it inline with the same results.

The DSP JIT is on by default (`XERMU_DSP_JIT=0` turns it off;
`XERMU_DSP_JIT_STATS=1` prints block counts when a core goes away).  Each
core has its own code cache, invalidated per P-memory word written.
Compiled blocks stop at peripheral accesses (DMA control, interrupt
register), which the interpreter runs.

Measured 2026-11-30 on three DirectSound titles (Zapper, Halo and Ultra Bust-A-Move; AC power, host lightly
loaded, per frame of 32 samples; real time allows 667 µs per frame for
everything): VP 13-21 µs, GP 73-105 µs (12 000-28 000 of the 106 700 cycles
a frame allows), EP 7-10 µs.  The APU thread was therefore busy for a fifth
of real time or less, and none of the titles measured was held below real
time by the APU.

## Verifying sound headlessly

    XERMU_AUDIO_WAV=out.wav XERMU_HDD_DIR=<scratch> test_runner --run-steps N game.xbe

writes the AC'97 PCM-out stream (48 kHz, 2 or 6 channels).  `xermu_capture`
takes the same variable.  Check the file with signal measures, since nobody
listens: RMS per second, peak, sample-to-sample jumps above 0.25 (clicks),
repeated non-silent blocks (a stuck buffer), the spectrum of the loudest
second, and the WAV's length against the device time run (frames / 1500).

## Unit tests

- `test_apu_dsp`: DSP56300 instruction semantics against known results
  (ALU, MAC, moves, DO/REP loops, stack, addressing modes), the MCPX glue
  (DMA, bootstrap, frame handshake), threads, voice positions.
- `test_apu_dsp_jit`: 10 000 random programs, JIT against interpreter,
  bit-exact.
- `test_apu_vp`: ADPCM blocks against a reference IMA decoder, envelopes,
  VP frames (pitch, interpolation, stereo, volume/headroom, streams across
  segments), resampler, best guesses, HRTF, ACI DMA and channel order.
- `test_audio_host`: the drift controller and sink behaviour.
- `tests/apu.asm`, `apu_voice.asm`, `ac97.asm`: register-level guest tests.

## Open items

- **Block seams in the analog output.**  The EP writes each 256-sample
  block into the AC'97 ring while the AC'97 is already some way into that
  block: the samples before the AC'97 position are one ring lap (43 ms)
  old, the rest are new, so the output has a seam at the AC'97's position
  and one at the block end, once per block (visible as excess
  second-difference energy at two fixed phases of the 32-sample frame
  grid).  The VP's mixbins and the GP's output rings are seamless; the
  seams come in between the EP and the AC'97.  The AC'97's offset into the
  block follows the AC'97's own position, not the EP's frame phase (moving
  the AC'97 start by 200 samples moves the seam by as much; by 256
  samples, not at all).  Hypothesis, untested: DirectSound chooses the
  block from a position it read earlier, from the AC'97 or the sample
  counter.  The
  seams are there under both kernels (so the HLE interrupt latency below
  is not their cause), and running the SE frames strictly on time (owing
  the frames a stopped front end misses) makes them worse.  How the
  hardware keeps the EP's blocks ahead of the AC'97 is open; candidates
  (untested): the AC'97 start position, an AC'97 read-ahead, the EP's
  frame phase.  Tested: running the EP one frame earlier or later than now
  makes the seams worse.
- **APU interrupt latency under the HLE kernel.**  The HLE delivers device
  interrupts only at the start of a scheduler step, and a step can run for
  many frames of device time.  With frequent idle-voice traps (DirectMusic
  ends notes all the time), the CPU took 8-31 frames to take nearly half of
  the traps measured.  The SE stalls while the front end is trapped or
  halted (as in xemu), so those frames are lost: the sample counter
  (XGSCNT, DirectSound's clock) ran 13 % slow in Ultra Bust-A-Move.  How fast
  hardware takes the trap is not measured.  Proposed, untested: deliver
  the interrupt when the line rises (at the next trace boundary).  Tried
  and not committed: owing the missed frames and running them when the
  front end resumes; it kept the clock right but made the block seams
  worse.
- **Not verified yet:** reverb and other GP effects against expected
  output, WMA/streaming paths, 3D audio against a reference.  Under oxkrnl
  Ultra Bust-A-Move was run: it plays music, with the same block
  seams; its frame loss was not measured.
