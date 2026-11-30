# Static recompilation

Goal: a full static recompilation. Every instruction of the game runs as compiled native code, and
the interpreter has no part in normal play. The interpreter stays in the source tree only as the
reference that tests compare against.

Path: hybrid first. Compiled code takes over block by block, the interpreter covers whatever is not
compiled yet, and every step is designed to shrink that share toward zero. That includes the hard
parts: indirect jumps, code that runs from RAM, and BIOS calls.

Status: step 8. In builds made with `-DKNID_RECOMP=ON`, every instruction the game ran in testing
ran as code generated from the user's ROM (and the user's BIOS, if `gba_bios.bin` is in the source
folder): 0 interpreted instructions over 8,000 frames of scripted play, 6,000 frames of random
input, with either BIOS, and from a saved state. Every instruction form is translated, so compiled
code never calls into the interpreter. With `-DKNID_RECOMP_ONLY=ON` there is no interpreter
fallback at all while compiled code is on: missing code stops the game with an error naming the
address. Without it, the interpreter remains as a safety net. Default builds use the interpreter in
`src/gba/cpu.cpp` only, and the interpreter stays in every build as the reference for the tests. This page is the plan and the rules the work follows.

## Trying it

```
cmake -S . -B build-recomp -DCMAKE_BUILD_TYPE=Release -DKNID_RECOMP=ON
cmake --build build-recomp
build-recomp/knid_lockstep --rom "Kirby - Nightmare in Dream Land.gba" --frames 8000
build-recomp/knid
```

Add `-DKNID_RECOMP_ONLY=ON` for the build with no interpreter fallback.

The ROM is read from the source folder by default (`-DKNID_RECOMP_ROM=...` to change it). The
build runs `knid_recomp`, which plays 6,000 frames of scripted input in the interpreter
(`-DKNID_RECOMP_FRAMES`) and then traces the ROM statically to find the code, and writes the C++
into `build-recomp/recomp/` (about 70 MB of C++; the build takes about a minute on an M-series Mac
and the app binary grows to about 50 MB). With `gba_bios.bin` in the source folder
(`-DKNID_RECOMP_BIOS=...`) the user's BIOS is compiled too. `knid_lockstep --random <seed>` plays random input instead of the
script, to check code the generator's own playthrough never reached. The app turns the
compiled code on by itself when its ROM is the one the code was made from; `knid_lockstep` compares
it with the interpreter and reports the share that ran compiled.

## What is there today

- `src/gba/` (about 3,000 lines) is a small GBA machine: ARM7TDMI interpreter, bus, PPU, APU, DMA,
  timers, BIOS HLE (or the user's own BIOS). The interpreter advances the timers, sound and video
  after every single instruction (`Gba::step()` in `system.cpp`), and checks for interrupts before
  every instruction (`cpu_step()`).
- `tools/knid_disasm` traces code statically from the reset vector. On the USA ROM it finds 509
  functions and leaves 42 indirect jumps unresolved (jump tables, `_call_via_rN` calls through
  function pointers). Its output goes to `generated/`, which is gitignored.
- Code that runs from RAM: the game copies its IRQ handler (ARM, ROM `0x08000108`) to IWRAM
  `0x03001030`, copies another block from ROM `0x080CFDE8` to IWRAM `0x030004B0` (code or data,
  not yet known), and calls into IWRAM at `0x03001F40` from at least one place.
- Speed is not a problem: the interpreter runs the game at about seven times real time on an
  Apple Silicon Mac (headless). The aim is native code that is proven equal to the interpreter, not
  a speed rescue.

## Design

**Compiled where proven, interpreter for the rest (for now).** A generator (`knid_recomp`, next PR) reads
the user's ROM and writes C++ for the code blocks it can prove: straight-line ARM/Thumb runs from a
known entry to the next branch, decoded from the raw ARMv4T encodings like `knid_disasm` does.
Each compiled instruction calls the same semantic helpers the interpreter uses (ALU flags, shifts,
bus reads and writes, wait states), so the two cannot drift apart in meaning.

**Dispatch.** `Gba::step()` looks up the current `pc` and ARM/Thumb mode in the table of compiled
blocks. If there is one, it runs; if not, the interpreter runs one instruction as today. Anything
not proven yet simply has no compiled block and stays interpreted until a later step covers it.

**Indirect jumps.** Jump tables are resolved by reading the table bounds the code checks before the
jump. Calls through function pointers (`_call_via_rN`, `bx rN`) jump to a runtime lookup in the
table of all compiled entry points, which is what static recompilers normally do. Every target the
game can reach must be in that table, so the static trace is completed from recorded coverage (see
below) and from the pointer tables in the ROM. A target missing from the table is a bug that the
interpreter-free build reports, not a silent fallback.

**Exact timing, batched.** Compiled code accounts the same cycles as the interpreter and leaves
the block as soon as an interrupt is pending or the frame has ended, so it is bit-for-bit identical
to the interpreter. The interpreter advances timers, sound and video after every instruction;
compiled code sums the cycles and advances them at the instruction that reaches the next timer,
video or sound event (`Gba::cycles_until_event`), which is where the interpreter processes that
event too. Between events, advancing only moves counters that the game can see solely through IO
registers, so every IO access and every BIOS call first catches the peripherals up
(`Gba::recomp_sync`) and the next event is recomputed after it.

**RAM code.** The game copies its sound mixer and other hot code into IWRAM; most of its running
time is there. Blocks in IWRAM are compiled from the bytes recorded when they ran, and run only
while IWRAM still holds exactly those bytes. The check is a byte compare at entry, skipped while no
write has touched the block's 256-byte pages since the last check (per-page write counters, not
part of the machine state). A write to those pages ends the block after that instruction, so code
that changes is checked again before it runs; changed code goes to the interpreter. An address
that ran different code at different times (a small routine the game writes near the stack) gets
one compiled version per variant seen, each with its own byte check.

**BIOS calls.** With the built-in BIOS (the default) every BIOS call is already native C++
(`bios.cpp`); its small interrupt stub is compiled. With the user's own BIOS dump, the whole 16 KiB
image is compiled (as ARM and as Thumb) from the user's file at build time, never shipped. Each set
of BIOS code is used only when the machine's BIOS image is exactly the one it was compiled from.
Interrupt entry switches to the handler and runs it compiled, as `cpu_step()` would.

**Coverage.** Two sources. The generator records what executes during scripted play (ROM and
IWRAM). It then traces Thumb code statically from that code and from code pointers stored in the
ROM: function pointers (odd words pointing at a `push {..., lr}`, or into pages where code ran)
and switch jump tables (even pointers right after their own address in a literal pool). It follows
direct branches and calls and stops at encodings the ARM7TDMI cannot run. Guessing wrong is
harmless for correctness, since a compiled instruction does exactly what the interpreter does with
the same bytes; it only costs code size. The lockstep tool reports the
share of instructions still interpreted, which is the progress measure: it must reach zero.

**Test mode.** `knid_lockstep` runs a reference interpreter and a candidate machine side by side on
the same ROM and input, compares their full save state every frame, and on the first difference
replays that frame instruction by instruction to name the first instruction and state field that
differ. Today both machines are interpreters, so it checks determinism; once compiled blocks exist,
the candidate uses them.

```
knid_lockstep --rom "Kirby - Nightmare in Dream Land.gba" [--bios gba_bios.bin] [--state file] [--frames N]
```

## What must not change

- **Save states.** The state format is frozen: `tests/state_format_test.cpp` fails if its version,
  layout fingerprint or size changes. Compiled code only stops at instruction boundaries, where the
  interpreter's state is complete, so it adds nothing to a state. States saved with or without
  compiled code are the same bytes and load in either build. Rewind uses the same states.
- **Battery saves.** SRAM handling (`bus.cpp`, `flush_save()`) is not touched. Compiled stores go
  through the same bus functions, so SRAM writes are the same.
- **BIOS.** Both BIOS modes (built-in, or the user's own dump) keep working, and so does loading a
  state saved under one mode in the other. Until the BIOS step lands, code below `0x4000` is
  interpreted and a SWI ends a compiled block; after it, the BIOS runs compiled but behaves the same.
- **Video, sound, widescreen, cheats, achievements.** These read or write memory between frames or
  live in the PPU/APU, none of which the compiled path replaces.

## ROM-derived output

Generated C++ is derived from the ROM, so it is never committed. It is generated from the user's
own ROM at build time into the build folder. Release builds stay interpreter-only while the work is
in progress. Shipping a build with no interpreter means the compiled code has to be produced on the
user's machine from their own ROM; how releases do that is an open decision.

## Steps

1. Done: `Gba::step()`, lockstep tool, frozen state format test, corrected comments.
2. Done: `knid_recomp` generator for ROM code with exact per-instruction timing, behind the
   `KNID_RECOMP` build option (off by default), and the compiled-share report. Code is found by
   recording what runs during scripted play. Thumb is translated (push/pop, ldmia/stmia and swi
   still call the interpreter's execute for that one instruction); ARM calls it for every
   instruction. Lockstep is identical over 8,000 frames (built-in BIOS) and 3,000 (real BIOS).
3. Done: ARM translated, plus Thumb push/pop and ldmia/stmia; IWRAM code compiled with the byte
   check. Only rare forms (swi, msr/mrs, long multiplies, swp, some writes to pc) still call the
   interpreter's execute, inside compiled blocks. Lockstep identical over 8,000 frames (built-in
   BIOS, 99.99% compiled) and 4,000 frames (real BIOS, 96.7%; the rest is BIOS code).
4. Done: static trace from the ROM (function pointers, jump tables, direct branches and calls).
   With random input the generator never saw, lockstep stays identical and the interpreted share
   drops from 2.3% to under 0.01%; what is left is the BIOS (HLE interrupt stub) and a little IWRAM
   code that the game rewrites between uses.
5. Done: smaller output (out-of-line instruction epilogue: app ~67 MB -> ~50 MB), BIOS code and
   interrupt entry compiled, IWRAM code that changes compiled per version, more switch cases
   found. 0 instructions interpreted in all lockstep runs.
6. Indirect jumps without the dispatcher (direct calls between compiled functions where the target is known, the entry-point lookup
   otherwise).
7. Done: batched timing. Headless 3,000 frames: 571 fps (interpreter build 425 fps); the CPU is no
   longer the main cost, video rendering is. Lockstep identical in every run, 0 interpreted.
8. Done: every instruction form translated (no calls to the interpreter's execute from compiled
   code), and `KNID_RECOMP_ONLY`, a build with no interpreter fallback while compiled code is on.
   Lockstep identical with 0 interpreted instructions, including 3 x 20,000 frames of random play.
   Coverage is only as good as the scripted play and the static trace: code that neither reaches
   stops that build with an error (the build with the fallback runs it in the interpreter).

## Open questions

- Releases: compiled code is derived from the ROM, so it cannot ship in a release. A release that
  uses it has to generate and compile it on the player's machine from their own ROM, which needs a
  C++ compiler there, or ship the interpreter as today.
- More play coverage (later levels, bosses, minigames) before `KNID_RECOMP_ONLY` is safe for play:
  recording real play sessions into the generator's input is the natural next step.
