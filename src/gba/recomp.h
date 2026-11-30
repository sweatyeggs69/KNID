#pragma once
// Recompiled code support (docs/recompilation.md). The generator (tools/knid_recomp) writes C++
// from the user's ROM: one function per run of consecutive instructions, entered at any of its
// instructions through a switch on the pc. Each compiled instruction does exactly what one
// Gba::step() does for it in the interpreter: same fetch timing, same semantics (the same member
// helpers and cpu_ops.h), the same peripheral tick afterwards, and it hands back to the dispatcher
// whenever the interpreter could do something other than run the next instruction (a branch, an
// interrupt pending, the frame ending, a halt). That keeps the machine state identical, so save
// states, battery saves and both BIOS modes behave exactly as without compiled code.
//
// Generated code is derived from the ROM: it is written into the build folder, never committed.
#include <algorithm>
#include <span>
#include <vector>

#include "cpu_ops.h"
#include "gba.h"

namespace knid::gba {

struct Recomp {
    // Returns the number of instructions executed, or 0 if the block did not run (an IWRAM block
    // whose bytes in RAM no longer match the code it was compiled from).
    using Block = int (*)(Gba&);
    struct Entry {
        u32 addr;
        bool thumb;
        Block block;
        u8 bios = 0;  // BIOS-region code: 1 = built-in HLE stubs, 2 = the user's BIOS
    };

    // Provided by the generated code, or by recomp_none.cpp in builds without it.
    static std::span<const Entry> entries();
    static u64 rom_hash();  // hash() of the ROM the code was generated from (0 = no code)
    static u32 ram_blocks();  // number of IWRAM blocks (each has its own verification slot)
    static u64 bios_hash(int kind);  // hash() of the BIOS image the BIOS-region code came from

    static u64 hash(std::span<const u8> data);  // FNV-1a, 64-bit
    static bool matches(const std::vector<u8>& rom);
    static Block find(Gba& g, u32 pc, bool thumb);  // nullptr if pc has no compiled code

    // The generator emits specialisations of this, one per block.
    template <u32 Id>
    static int block(Gba& g);

    // ---- used by generated code ---------------------------------------------------------------
    static bool irq(const Gba& g) {
        return (g.io_[0x208] & 1) && ((g.io_[0x200] | (g.io_[0x201] << 8)) & (g.io_[0x202] | (g.io_[0x203] << 8))) &&
               !(g.cpsr_ & cpu_ops::kFlagI);
    }
    // Gba::cpu_step() up to the execute: reset the per-instruction counters, then fetch16/fetch32
    // from the ROM (sequential access, no side effects besides timing and the open-bus latch).
    static void begin_thumb(Gba& g, u32 pc, u16 op) {
        g.branched_ = false;
        g.cycles_ = g.wait_s_[(pc >> 24) & 15];
        g.last_fetch_ = op | (u32(op) << 16);
        g.r_[15] = pc + 4;
    }
    // fetch_mult: 2 on the 16-bit ROM bus, 1 in IWRAM (as Gba::fetch32).
    static void begin_arm(Gba& g, u32 pc, u32 op, u32 fetch_mult) {
        g.branched_ = false;
        g.cycles_ = g.wait_s_[(pc >> 24) & 15] * fetch_mult;
        g.last_fetch_ = op;
        g.r_[15] = pc + 8;
    }
    // Fetches from the BIOS region also update the BIOS read latch (as Gba::fetch16/fetch32).
    static void bios_latch(Gba& g, u32 v) { g.bios_latch_ = v; }
    // The rest of Gba::step(). Returns true when the block must hand back to the dispatcher.
    // Out of line (recomp.cpp): it follows every compiled instruction, so inlining it would make
    // the generated code several times larger for little gain.
    static bool end(Gba& g, u32 next, u32 tflag);

    // ---- code that runs from IWRAM ----------------------------------------------------------------
    // A block compiled from IWRAM code runs only while IWRAM holds exactly the bytes it was compiled
    // from. The check is a byte compare, skipped while no write has touched the block's pages since
    // the last successful check (Gba::iwram_gen_). Inside the block, a write to those pages ends it
    // after the current instruction, so changed code is checked again before it runs.
    static u64 ram_pages(const Gba& g, u32 start, u32 len) {
        u64 sum = 0;
        for (u32 p = (start & 0x7FFF) >> 8; p <= ((start + len - 1) & 0x7FFF) >> 8; ++p) sum += g.iwram_gen_[p];
        return sum;
    }
    static bool ram_enter(Gba& g, u32 idx, u32 start, const u8* code, u32 len) {
        if (g.ram_ok_.size() <= idx) {
            g.ram_ok_.resize(ram_blocks());
            g.ram_snap_.resize(ram_blocks());
        }
        const u64 now = ram_pages(g, start, len);
        if (g.ram_ok_[idx] && g.ram_snap_[idx] == now) return true;
        g.ram_ok_[idx] = std::equal(code, code + len, g.iwram_.begin() + (start & 0x7FFF));
        g.ram_snap_[idx] = now;
        return g.ram_ok_[idx];
    }
    static bool ram_changed(const Gba& g, u32 idx, u32 start, u32 len) {
        return ram_pages(g, start, len) != g.ram_snap_[idx];
    }
};

}  // namespace knid::gba
