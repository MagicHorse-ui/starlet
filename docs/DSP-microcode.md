# DSP microcode

`starlet::dsp` (`starlet_dsp`, `include/starlet/dsp/microcode.hpp`) runs the audio DSP's
microcode as host models at the mailbox. The port's DSP device performs the boot ROM's upload,
hashes the IRAM image with `microcode_hash` and asks `create_microcode` for the model. From then
on the CPU's mails go to `Microcode::mail` in order. The model answers through `Host`: mails,
the DSP interrupt, and DMA between its data memory and main memory or ARAM. C++17 and threads;
it builds on every host.

| Microcode | IRAM hash | Model |
|--|--|--|
| Early JAudio, Luigi's Mansion (GLME01, 6112 bytes) | `64d75375` | `src/dsp/jaudio_early.cpp` |
| Early JAudio, Animal Crossing (GAFE01, 6656 bytes) | `c94d7207` | `src/dsp/jaudio_early.cpp` |
| JASystem, Super Mario Sunshine (GMSE01, 7392 bytes) | `9a483303` | `src/dsp/jasystem.cpp` |
| Later JASystem, The Wind Waker (GZLE01, 7456 bytes) | `b7f560f5` | `src/dsp/jasystem_later.cpp` |
| Later JASystem, Pikmin 2 (GPVE01, 7456 bytes) | `7d3da25c` | `src/dsp/jasystem_later.cpp` |
| Later JASystem, Twilight Princess (GZ2E01, 7936 bytes) | `395266e1` | `src/dsp/jasystem_later.cpp` |
| Later JASystem, Super Mario Galaxy (RMGE01, 7936 bytes) | `3591f8b3` | `src/dsp/jasystem_later.cpp` |
| The SDK's AX library, Resident Evil 4 (GRBE08, 7936 bytes) | `3ea5d488` | `src/dsp/ax.cpp` |
| Early AX, as MusyX uploads it, Mario Party 4 (GMPE01, 6624 bytes) | `64bc6168` | `src/dsp/ax.cpp` |

Each model holds its own mail protocol. The JAudio models share the signal path in
`src/dsp/jaudio_dsp.cpp`, which keeps the microcode's 4K-word data memory and its arithmetic.
The AX model runs the command lists the AX library builds, with its own data-memory mirror and
the free DSP ROM's mixing routines and coefficient tables (`include/starlet/dsp/coef_rom.hpp`).

## Host contract

- `send_mail` and `raise_interrupt` come on the thread that delivers mails (the CPU's), except
  that the later JASystem model sends its mails from its render thread, and the Wii AX model
  its end-of-list mail.
- `post_interrupt` comes from the model's render thread: the host raises the DSP interrupt on
  the CPU side, for example through an event the guest thread runs.
- Every DMA with main memory goes through `read_main` and `write_main`, also on the render
  thread. They get the address the microcode programs and what the words hold (`DmaData`:
  samples, a voice block, the effect-line table, a table of 32-bit values or mixed output). The defaults take
  `address & 0x01FFFFFF` as a physical address, read big-endian bytes from `main_memory` and write
  through `dma_from_dsp`. A port whose game keeps these structures in host byte order overrides
  both and converts each field.
- `main_memory` takes physical addresses and returns big-endian bytes, or nullptr outside RAM.
- `aram` returns `kAramBytes` (16 MiB) that stay valid for the model's lifetime.
- `log` may come from any thread.

By default the models render on their own thread, in parallel with the CPU as on the console:

- Early JAudio renders each sub-frame there.
- JASystem renders the bus side of each block there, one block behind or more.
- Later JASystem runs its whole protocol there and sends its mails from there. The CPU wakes
  a blocked thread only for commands and for the release that completes a block. On Linux it
  is `SCHED_BATCH`, so a wake on the guest CPU's core does not preempt the guest.

- Wii AX renders each command list there and sends the list's DCD10002 from there, while the
  CPU runs its aux callbacks. It is `SCHED_BATCH` too.

The GameCube AX model renders a list on the mail thread when its address arrives, as the list's 5 ms
of work is short. `Options::render_inline` keeps all work on the mail thread. Recording (docs/DSP-replay.md), a
comparison with Dolphin's LLE and deterministic runs need it. Destroying a model waits for its
render thread. `Options::full_reads` makes the model read every word the microcode reads; a
recorder and a host that inspects data memory at `checkpoint` need it.

## Accuracy

The models follow the console microcode as Dolphin's DSP LLE runs it. Luigi's Mansion's model is
bit-exact in gekko-recomp's closed loop (`GCRT_DSP_LLE` with `GCRT_DSP_COMPARE`, docs/DSP-replay.md):
mails, interrupts, output and every DMA word match over 45 s from boot to the title. Sunshine's
model is bit-exact the same way over 120 s from boot with Start and A pressed, sound from 6 s on:
102,604 mails, 54,722 interrupts, 7.66 million output words and 58 million voice and other DMA
words. Animal Crossing's model is bit-exact over the 8 s from boot that gekko-recomp runs, with 5 voices: 483
frames, 539,840 output and 243,456 voice words. Twilight Princess's model is bit-exact over 150 s from
boot in real time (in virtual time the LLE stalls the game before its first command), with 1,729
voices: 118,939 mails, 63,434 interrupts, 8.88 million output and 46.9 million voice and other
DMA words. In 14 places one of the LLE's interrupts lands one to three frames later; the totals
match.

The Wind Waker's, Pikmin 2's and Super Mario Galaxy's models are checked with recordings from their
source ports (`dsp-replay`, docs/DSP-replay.md). Every mail and interrupt matches, so the CPU input
is what the microcode itself would have received. The Wind Waker, 330 s from boot through a new
file's opening and the Outset load: 266,092 mails, 141,915 interrupts and 2.29 GB of compared
memory, all equal. Pikmin 2, 200 s from boot through the file select into play: 166,550 mails,
88,826 interrupts and 144 MB of compared memory, all equal. Super Mario Galaxy, 185 s from boot
through the file select into Peach's Castle Garden: 179,974 mails, 95,985 interrupts and 306 MB of
compared memory, all equal.

The AX model was matched against the microcode in Dolphin's LLE with random command lists:
every command, voice chains with all sample formats, resamplers, filters, ITD, mixer modes and
parameter updates; 10,000 lists with every mail, the 24 MiB of main memory and the data memory
equal after each list.
Resident Evil 4's source port records the game's own lists (`RE4_DSP_RECORD`): 170 s of play in
the village, and 150 s through a door load and a game over, matched 34,793 and 30,893 mails and
915 MB and 749 MB of memory, all equal.
The early AX model is bit-exact in Mario Party 4's closed loop over 30 s (5,879 mails, 20.7 million
words), which plays no voice before the game stops for another reason. Its voices were matched
with random lists after the game's own boot (`dsp-replay`): 10,000 lists, 17,300 sounding voices
over every resampler, sample format and mixer control, 55 MB of memory equal.

`tests/dsp` checks the protocols (greetings, command lengths, acks) and a synthetic workload whose
main memory must match a fixed hash in both render modes.
