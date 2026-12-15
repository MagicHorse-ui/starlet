# DSP replay

Checks a DSP model against the console microcode. A port records what the CPU hands the audio
DSP and what its model returns; `dsp-replay` feeds the same input to Dolphin's DSP LLE
interpreter running the game's own uploaded microcode, and compares.

## Recording

`starlet::dsp::Recorder` (`include/starlet/dsp/recording.hpp`) takes, in order:

- CPU writes to the DSP mailbox and control register,
- ARAM written by the CPU's ARAM DMA,
- main memory the model reads or writes, through `main_access` before it does,
- the model's mails and interrupts.

The record holds only what changed: a byte of main memory is written again only when it differs
from what the replay already holds. Each step (the model's work between two CPU events) ends with
the ranges the model touched and the bytes it changed. Recordings hold game data: keep them in
`.agents/`, never in git.

gekko-recomp records with `GCRT_DSP_RECORD=FILE`; while recording, its JAudio model renders on the CPU
thread so each step's work falls between the CPU events that bound it. A recording host sets
`Options::full_reads`, so the record holds every word the microcode reads: Luigi's Mansion's model
otherwise reads only the first two words of a voice block the microcode skips.

Source ports record in their DSP host (The Wind Waker `TWW_DSP_RECORD=FILE`, Pikmin 2
`P2_DSP_RECORD=FILE`, Super Mario Sunshine `SMS_DSP_RECORD=FILE`, Super Mario Galaxy
`GALAXY_DSP_RECORD=FILE`, Resident Evil 4 `RE4_DSP_RECORD=FILE`). Their game memory is not console
memory, so the host keeps a big-endian shadow of what the model reads and writes at physical
addresses, and records the boot ROM's upload itself: the control writes, the mails and the IRAM
image.

## Replaying

```sh
tools/dsp_replay/fetch_dolphin.sh .agents/dolphin
cmake -S . -B build/dsp-replay -G Ninja -DCMAKE_BUILD_TYPE=Release -DSTARLET_TESTS=OFF \
    -DSTARLET_DSP_REPLAY=ON -DDOLPHIN_DIR=$PWD/.agents/dolphin
ninja -C build/dsp-replay dsp-replay
build/dsp-replay/tools/dsp_replay/dsp-replay FILE .agents/dolphin/Data/Sys/GC --verbose 1
```

The ROM is Dolphin's free DSP ROM (`Data/Sys/GC`, source in `docs/DSP/free_dsp_rom`). The
replayer builds Dolphin's interpreter (GPL-2.0-or-later) with `tools/dsp_replay/shim`, which
stands in for Dolphin's logging, memory and timing services.

Main memory covers physical addresses below 512 MiB (addresses masked with 0x3FFFFFFF): a
console's 24 MiB, or a port's larger game memory and an executable image linked above it, such
as Resident Evil 4's at 0x90000000 (physical 0x10000000). The `Recorder` takes the main size a
port needs. Both zero their memory lazily, so only touched pages cost. A DMA of odd byte length
copies length / 2 words, as Dolphin's does.

Per step the replayer loads the recorded main memory, gives the DSP the CPU's input, runs it until
the step's mails and interrupts are out and the DSP waits: it polls an empty mailbox, or it stays
in a loop of at most 16 addresses for 65,536 cycles (the later JASystem microcode waits for an
interrupt-driven flag without polling). It then compares:

- mails, in order, and the interrupt count,
- every byte in the ranges the model touched, against the model's result,
- DSP writes outside those ranges, and DSP reads of memory the record never held.

The step then continues from the recorded result, so a difference shows where it starts and does
not spread. `MATCH` means bit-exact on all of these; `--dump-steps FILE` writes one line per step.

## Known limits

- The free ROM's coefficient table (`dsp_coef.bin`) is a reproduction; microcode that reads it
  (the accelerator's polyphase resampling does not, JAudio's interpolation tables may) can differ
  from a console.
- The replay checks what the model touched. With `--verbose 3` it prints each differing word,
  unrecorded read and outside write. Main memory the DSP writes but the model does not is
  reported as "writes outside the recorded ranges".
- The replay is open loop: the CPU input is what the game sent in answer to the recorded model.
  Where the model's protocol differs from the microcode's (other mail values, interrupts at other
  points), the game would have sent the console other input, and memory differences after that
  step are not meaningful until the model's protocol matches.

## Closed loop

gekko-recomp can run the game against the LLE instead of its model (`GCRT_DSP_LLE=ROM_DIR`, built
with `GC_DSP_LLE=ON`), so the CPU answers the microcode itself. `GCRT_DSP_COMPARE=FILE` also runs
the model on the same CPU input and writes one line per render command: mails, interrupts and
output words that differ. This avoids the open-loop limit above.

## Results

Luigi's Mansion (GLME01, microcode 64d75375):

- The LLE loads the same microcode (same hash) through the free ROM's boot handshake.
- Protocol: the microcode greets with 0x88881111 and acks each command with 0x80000000 | its
  handler's address (0x62 + 2 * command), the 0x82 render command with its sub-frame count
  (0x80000007). Inside a render command each mail starts one 80-sample sub-frame, which raises
  the interrupt after its voices and before its output DMA. Dolphin's Zelda HLE
  (`LIGHT_PROTOCOL`) documents the same acks.
- The replayer must run Dolphin's analyzer on each microcode upload (as Dolphin's own host does):
  without it every `bloop` runs once and the microcode renders one sub-frame per command.
- The microcode prepares each sub-frame (effect-ring reads included) before it waits for that
  sub-frame's mail, so the model reads the ring in the step before the render.
- Boot: Dolphin's DSP starts with the init bit set, and the OS's audio init code
  (`__OSInitAudioSystem`) mails 0x80544348 before the boot ROM's 0x8071FEED; gekko-recomp records both.
- Open loop, 45 s from boot to the title (`GCRT_DSP_RECORD`): `MATCH`, 2572 mails, 17,969
  interrupts, 491,589,428 bytes checked.
- Closed loop, 45 s: 0 differ in 2569 mails, 17,962 interrupts, 2,873,920 output words and
  13,848,000 words of voice write-back and other DMA.

Super Mario Sunshine (GMSE01, microcode 9a483303), source port `SMS_DSP_RECORD`:

- The DSP reads each CPU mail with the mailbox's full flag in bit 31, so the 64-voice mask
  always selects voices 0 and 32; their own enable and done words decide.
- The PCM ARAM readers compare with `$ac1.l` still holding the accelerator setup's `$ar0`, so a
  block that takes exactly the remaining samples takes the end path.
- Open loop, 360 s through the title, file select and a stage load into Bianco Hills: `MATCH`,
  305,480 mails, 162,922 interrupts, 1,143,393,120 bytes checked.
- gekko-recomp closed loop, 120 s: 0 differ in 102,499 mails, 54,666 interrupts and 7,652,960
  output words.

The Wind Waker (`TWW_DSP_RECORD`, 150 s) and Pikmin 2 (`P2_DSP_RECORD`, 200 s), later JASystem
microcode: `MATCH`, 121,432 and 165,545 mails, 235,726,064 and 142,994,144 bytes checked.
