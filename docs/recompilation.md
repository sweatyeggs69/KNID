# Hybrid static recompilation (pilot)

Status: groundwork. Today every instruction of the game runs through the interpreter in
`src/gba/cpu.cpp`. Nothing is recompiled yet. This page is the plan and the rules the work follows.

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
  Apple Silicon Mac (headless). The aim of the pilot is a proven path to native code, not a rescue.

## Design

**Compiled where proven, interpreter everywhere else.** A generator (`knid_recomp`, next PR) reads
the user's ROM and writes C++ for the code blocks it can prove: straight-line ARM/Thumb runs from a
known entry to the next branch, decoded from the raw ARMv4T encodings like `knid_disasm` does.
Each compiled instruction calls the same semantic helpers the interpreter uses (ALU flags, shifts,
bus reads and writes, wait states), so the two cannot drift apart in meaning.

**Dispatch.** `Gba::step()` looks up the current `pc` and ARM/Thumb mode in the table of compiled
blocks. If there is one, it runs; if not, the interpreter runs one instruction as today. Anything
unproven (unresolved jumps, self-modifying code, BIOS code, unusual modes) simply never has a
compiled block and stays interpreted.

**Exact timing first.** In the first version a compiled block does exactly what the interpreter
does between instructions: account the same cycles, advance the timers, sound and video, and leave
the block as soon as an interrupt is pending or the frame has ended. That makes the compiled path
bit-for-bit identical to the interpreter. A later step batches the peripheral updates inside a
block when the block provably finishes before the next timer, video or sound event and touches no
IO register; that is where the speed comes from.

**RAM code.** Blocks in IWRAM are compiled from the ROM bytes they are copied from, and run only
while the RAM still holds exactly those bytes (checked against a hash on entry). Otherwise the
interpreter runs them.

**Coverage.** Static tracing misses code reached through function pointers. The interpreter can
record which block entries actually execute during play; that list (derived from the ROM, so kept
in `generated/`) feeds the generator alongside the static trace.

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
- **BIOS.** Code below `0x4000` (the user's BIOS, or the HLE stubs) is always interpreted. A SWI
  ends a compiled block and is executed by the interpreter, so both BIOS modes and the conversion of
  states between them work as today.
- **Video, sound, widescreen, cheats, achievements.** These read or write memory between frames or
  live in the PPU/APU, none of which the compiled path replaces.

## ROM-derived output

Generated C++ is derived from the ROM, so it is never committed. It is generated from the user's
own ROM at build time into the build folder. Release builds stay interpreter-only for the pilot.

## Steps

1. Groundwork (this PR): `Gba::step()`, lockstep tool, frozen state format test, corrected comments.
2. `knid_recomp` generator for ROM Thumb/ARM blocks with exact per-instruction timing, behind a
   `KNID_RECOMP` build option (off by default); lockstep must stay identical.
3. Execution coverage recording to reach code the static trace misses.
4. RAM-resident blocks with the hash guard.
5. Batched timing inside blocks, with a measured speed-up.
