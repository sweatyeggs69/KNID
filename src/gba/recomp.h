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
    using Block = int (*)(Gba&);  // returns the number of instructions executed (>= 1)
    struct Entry {
        u32 addr;
        bool thumb;
        Block block;
    };

    // Provided by the generated code, or by recomp_none.cpp in builds without it.
    static std::span<const Entry> entries();
    static u64 rom_hash();  // hash() of the ROM the code was generated from (0 = no code)

    static u64 hash(const std::vector<u8>& rom);  // FNV-1a, 64-bit
    static bool matches(const std::vector<u8>& rom);
    static Block find(u32 pc, bool thumb);  // nullptr if pc has no compiled code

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
    static void begin_arm(Gba& g, u32 pc, u32 op) {
        g.branched_ = false;
        g.cycles_ = g.wait_s_[(pc >> 24) & 15] * 2;  // the ROM bus is 16 bits wide
        g.last_fetch_ = op;
        g.r_[15] = pc + 8;
    }
    // The rest of Gba::step(). Returns true when the block must hand back to the dispatcher.
    static bool end(Gba& g, u32 next, u32 tflag) {
        if (!g.branched_) g.pc_ = next;
        g.tick(std::max<u32>(g.cycles_, 1));
        return g.branched_ || g.frame_done_ || g.halted_ || g.recomp_single_ || (g.cpsr_ & cpu_ops::kFlagT) != tflag || irq(g);
    }
};

}  // namespace knid::gba
