// knid_recomp: writes C++ for the game's code from the user's own ROM (docs/recompilation.md).
//
// Everything this tool writes is derived from the ROM. It goes into the build folder and must
// never be committed or published.
//
// Which addresses are code: the tool runs the game in the interpreter with a scripted input and
// records every instruction that executes in ROM or IWRAM (in ARM or Thumb). A static trace then
// follows direct branches and calls from that code and from code pointers stored in the ROM, so
// code the scripted play never reached is compiled too. Anything not found stays with the
// interpreter. Recorded code is grouped into runs of
// consecutive instructions, and each run becomes one function that can be entered at any of its
// instructions (see src/gba/recomp.h for what each compiled instruction does).
//
// Code that runs from IWRAM (copied there by the game) is recorded the same way, with the bytes it
// had when it ran; its blocks only run while IWRAM still holds those bytes (src/gba/recomp.h).
// Addresses that ran different code at different times get one check per version seen.
//
// ARM and Thumb instructions are translated with their operands folded into the code. A few rare
// forms (swi, msr/mrs, long multiplies, swp, some writes to pc) call the interpreter's execute
// function for that one instruction, still inside the compiled block. The summary line reports
// how much is translated.
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <span>
#include <sstream>
#include <string>
#include <vector>

#include "gba/gba.h"
#include "gba/recomp.h"
#include "rom.h"

namespace {
using knid::gba::Gba;
using knid::gba::u16;
using knid::gba::u32;
using knid::gba::u8;
using knid::gba::s8;
using knid::gba::s32;

constexpr u32 kRomBase = 0x08000000;
constexpr int kShards = 8;            // fixed, so the build knows the file names in advance
constexpr size_t kMaxRun = 256;      // instructions per function

// Same scripted input as tests/state_test.cpp and knid_lockstep: boot, menus, walk and jump.
u16 keys_for(long f) {
    using namespace knid::gba;
    if (f >= 650 && f < 656) return kKeyStart;
    if ((f >= 800 && f < 806) || (f >= 950 && f < 956) || (f >= 1100 && f < 1106)) return kKeyA;
    if (f >= 1300) {
        u16 k = (f / 90) % 2 ? kKeyRight : kKeyLeft;
        if (f % 40 < 6) k |= kKeyA;
        if (f % 70 < 10) k |= kKeyB;
        return k;
    }
    return 0;
}

std::string hex(u32 v, int digits = 8) {
    char b[16];
    std::snprintf(b, sizeof b, "0x%0*X", digits, v);
    return b;
}

struct Stats {
    long thumb = 0, thumb_native = 0, arm = 0, arm_native = 0;
};

// One Thumb instruction at `pc`, mirroring Gba::exec_thumb with the operands folded in. Returns
// the statement(s); `native` is false when it defers to the interpreter's execute function.
std::string thumb_body(u32 pc, u16 op, bool& native) {
    native = true;
    std::ostringstream o;
    auto R = [](u32 i) { return "R(" + std::to_string(i) + ")"; };
    const std::string kC = "cpu_ops::kFlagC";
    switch (op >> 13) {
        case 0: {
            u32 rd = op & 7, rs = (op >> 3) & 7;
            if ((op & 0x1800) == 0x1800) {
                std::string v = (op & 0x400) ? std::to_string((op >> 6) & 7) + "u" : R((op >> 6) & 7);
                o << R(rd) << " = " << ((op & 0x200) ? "g.alu_sub(" : "g.alu_add(") << R(rs) << ", " << v
                  << ((op & 0x200) ? ", 1, true);" : ", 0, true);");
            } else {
                o << "{ u32 c = (g.cpsr_ >> 29) & 1; u32 v = cpu_ops::shift_imm(" << R(rs) << ", " << ((op >> 11) & 3)
                  << ", " << ((op >> 6) & 31) << ", c); " << R(rd) << " = v; g.set_nz(v); g.cpsr_ = (g.cpsr_ & ~" << kC
                  << ") | (c ? " << kC << " : 0); }";
            }
            return o.str();
        }
        case 1: {
            u32 rd = (op >> 8) & 7, imm = op & 0xFF;
            switch ((op >> 11) & 3) {
                case 0: o << R(rd) << " = " << imm << "u; g.set_nz(" << imm << "u);"; break;
                case 1: o << "g.alu_sub(" << R(rd) << ", " << imm << "u, 1, true);"; break;
                case 2: o << R(rd) << " = g.alu_add(" << R(rd) << ", " << imm << "u, 0, true);"; break;
                case 3: o << R(rd) << " = g.alu_sub(" << R(rd) << ", " << imm << "u, 1, true);"; break;
            }
            return o.str();
        }
        case 2: {
            if ((op & 0xFC00) == 0x4000) {  // ALU operations
                u32 rd = op & 7, rs = (op >> 3) & 7, alu = (op >> 6) & 15;
                o << "{ u32 a = " << R(rd) << ", b = " << R(rs) << "; ";
                auto shift = [&](u32 type) {
                    o << "u32 c = (g.cpsr_ >> 29) & 1; u32 v = cpu_ops::shift_reg(a, " << type << ", b & 0xFF, c); "
                      << R(rd) << " = v; g.set_nz(v); g.cpsr_ = (g.cpsr_ & ~" << kC << ") | (c ? " << kC
                      << " : 0); g.cycles_ += 1;";
                };
                switch (alu) {
                    case 0x0: o << R(rd) << " = a & b; g.set_nz(" << R(rd) << ");"; break;
                    case 0x1: o << R(rd) << " = a ^ b; g.set_nz(" << R(rd) << ");"; break;
                    case 0x2: shift(0); break;
                    case 0x3: shift(1); break;
                    case 0x4: shift(2); break;
                    case 0x5: o << R(rd) << " = g.alu_add(a, b, (g.cpsr_ >> 29) & 1, true);"; break;
                    case 0x6: o << R(rd) << " = g.alu_sub(a, b, (g.cpsr_ >> 29) & 1, true);"; break;
                    case 0x7: shift(3); break;
                    case 0x8: o << "g.set_nz(a & b);"; break;
                    case 0x9: o << R(rd) << " = g.alu_sub(0, b, 1, true);"; break;
                    case 0xA: o << "g.alu_sub(a, b, 1, true);"; break;
                    case 0xB: o << "g.alu_add(a, b, 0, true);"; break;
                    case 0xC: o << R(rd) << " = a | b; g.set_nz(" << R(rd) << ");"; break;
                    case 0xD: o << R(rd) << " = a * b; g.set_nz(" << R(rd) << "); g.cycles_ += 2;"; break;
                    case 0xE: o << R(rd) << " = a & ~b; g.set_nz(" << R(rd) << ");"; break;
                    case 0xF: o << R(rd) << " = ~b; g.set_nz(" << R(rd) << ");"; break;
                }
                o << " (void)a; (void)b; }";
                return o.str();
            }
            if ((op & 0xFC00) == 0x4400) {  // hi register ops / BX
                u32 rd = (op & 7) | ((op >> 4) & 8), rs = (op >> 3) & 15;
                switch ((op >> 8) & 3) {
                    case 0:
                        if (rd == 15) o << "g.set_pc(" << R(rd) << " + " << R(rs) << ");";
                        else o << R(rd) << " = " << R(rd) << " + " << R(rs) << ";";
                        break;
                    case 1: o << "g.alu_sub(" << R(rd) << ", " << R(rs) << ", 1, true);"; break;
                    case 2:
                        if (rd == 15) o << "g.set_pc(" << R(rs) << ");";
                        else o << R(rd) << " = " << R(rs) << ";";
                        break;
                    case 3:
                        o << "{ u32 v = " << R(rs) << "; if (!(v & 1)) g.cpsr_ &= ~cpu_ops::kFlagT; g.set_pc(v); }";
                        break;
                }
                return o.str();
            }
            if ((op & 0xF800) == 0x4800) {  // ldr rd, [pc, #imm]: the address is a constant
                o << R((op >> 8) & 7) << " = g.read32(" << hex(((pc + 4) & ~3u) + (op & 0xFF) * 4) << "); g.cycles_ += 1;";
                return o.str();
            }
            u32 rd = op & 7, rb = (op >> 3) & 7, ro = (op >> 6) & 7;
            o << "{ u32 addr = " << R(rb) << " + " << R(ro) << "; ";
            if (!(op & 0x200)) {
                switch ((op >> 10) & 3) {
                    case 0: o << "g.write32(addr & ~3u, " << R(rd) << ");"; break;
                    case 1: o << "g.write8(addr, u8(" << R(rd) << "));"; break;
                    case 2: o << R(rd) << " = g.load32_rot(addr); g.cycles_ += 1;"; break;
                    case 3: o << R(rd) << " = g.read8(addr); g.cycles_ += 1;"; break;
                }
            } else {
                switch ((op >> 10) & 3) {
                    case 0: o << "g.write16(addr & ~1u, u16(" << R(rd) << "));"; break;
                    case 1: o << R(rd) << " = u32(s32(s8(g.read8(addr)))); g.cycles_ += 1;"; break;
                    case 2: o << R(rd) << " = g.load16_rot(addr); g.cycles_ += 1;"; break;
                    case 3: o << R(rd) << " = g.load16_signed(addr); g.cycles_ += 1;"; break;
                }
            }
            o << " }";
            return o.str();
        }
        case 3: {  // ldr/str immediate offset
            u32 rd = op & 7, rb = (op >> 3) & 7, off = (op >> 6) & 31;
            bool byte = op & 0x1000, load = op & 0x800;
            std::string addr = R(rb) + " + " + std::to_string(byte ? off : off * 4) + "u";
            if (load) o << R(rd) << " = " << (byte ? "g.read8(" : "g.load32_rot(") << addr << "); g.cycles_ += 1;";
            else if (byte) o << "g.write8(" << addr << ", u8(" << R(rd) << "));";
            else o << "g.write32((" << addr << ") & ~3u, " << R(rd) << ");";
            return o.str();
        }
        case 4: {
            if (!(op & 0x1000)) {  // ldrh/strh immediate
                u32 rd = op & 7, rb = (op >> 3) & 7;
                std::string addr = R(rb) + " + " + std::to_string(((op >> 6) & 31) * 2) + "u";
                if (op & 0x800) o << R(rd) << " = g.load16_rot(" << addr << "); g.cycles_ += 1;";
                else o << "g.write16((" << addr << ") & ~1u, u16(" << R(rd) << "));";
            } else {  // sp-relative
                u32 rd = (op >> 8) & 7;
                std::string addr = R(13) + " + " + std::to_string((op & 0xFF) * 4) + "u";
                if (op & 0x800) o << R(rd) << " = g.load32_rot(" << addr << "); g.cycles_ += 1;";
                else o << "g.write32((" << addr << ") & ~3u, " << R(rd) << ");";
            }
            return o.str();
        }
        case 5: {
            if (!(op & 0x1000)) {  // add rd, pc/sp, #imm
                u32 rd = (op >> 8) & 7, imm = (op & 0xFF) * 4;
                if (op & 0x800) o << R(rd) << " = " << R(13) << " + " << imm << "u;";
                else o << R(rd) << " = " << hex(((pc + 4) & ~3u) + imm) << ";";
                return o.str();
            }
            if ((op & 0x0F00) == 0x0000) {  // add sp, #+/-imm
                u32 imm = (op & 0x7F) * 4;
                o << R(13) << " = " << R(13) << ((op & 0x80) ? " - " : " + ") << imm << "u;";
                return o.str();
            }
            if ((op & 0x0600) == 0x0400) {  // push/pop
                bool pop = op & 0x800, extra = op & 0x100;
                u32 list = op & 0xFF, n = u32(__builtin_popcount(list)) + (extra ? 1 : 0);
                o << "{ g.cycles_ += " << n << "; ";
                if (!pop) {
                    o << "u32 addr = " << R(13) << " - " << n * 4 << "u; " << R(13) << " = addr; ";
                    for (u32 i = 0; i < 8; ++i)
                        if (list & (1u << i)) o << "g.write32(addr, " << R(i) << "); addr += 4; ";
                    if (extra) o << "g.write32(addr, " << R(14) << "); ";
                    o << "(void)addr; }";
                } else {
                    o << "u32 addr = " << R(13) << "; ";
                    for (u32 i = 0; i < 8; ++i)
                        if (list & (1u << i)) o << R(i) << " = g.read32(addr); addr += 4; ";
                    if (extra) o << "u32 v = g.read32(addr); addr += 4; " << R(13) << " = addr; g.set_pc(v); }";
                    else o << R(13) << " = addr; }";
                }
                return o.str();
            }
            return "";  // BKPT and other non-v4T encodings do nothing (as in the interpreter)
        }
        case 6: {
            if (!(op & 0x1000)) {  // ldmia/stmia
                u32 rb = (op >> 8) & 7, list = op & 0xFF;
                if (list == 0) {  // ARM7 quirk: transfers r15, base moves by 0x40
                    o << "{ u32 addr = " << R(rb) << "; ";
                    if (op & 0x800) o << "g.set_pc(g.read32(addr & ~3u)); ";
                    else o << "g.write32(addr & ~3u, " << R(15) << " + 2); ";
                    o << R(rb) << " = addr + 0x40; }";
                    return o.str();
                }
                u32 cnt = u32(__builtin_popcount(list));
                o << "{ u32 addr = " << R(rb) << "; u32 end = addr + " << cnt * 4 << "u; g.cycles_ += " << cnt << "; ";
                if (op & 0x800) {
                    for (u32 i = 0; i < 8; ++i)
                        if (list & (1u << i)) o << R(i) << " = g.read32(addr & ~3u); addr += 4; ";
                    if (!(list & (1u << rb))) o << R(rb) << " = end; ";
                } else {
                    bool first = true;
                    for (u32 i = 0; i < 8; ++i) {
                        if (!(list & (1u << i))) continue;
                        o << "g.write32(addr & ~3u, " << ((i == rb && !first) ? std::string("end") : R(i)) << "); addr += 4; ";
                        first = false;
                    }
                    o << R(rb) << " = end; ";
                }
                o << "(void)addr; (void)end; }";
                return o.str();
            }
            u32 cond = (op >> 8) & 15;
            if (cond == 15) {  // swi: the user's BIOS, or the built-in BIOS calls (native C++)
                o << "g.recomp_sync(); if (g.real_bios_) g.raise_swi(); else if (!g.hle_swi(" << (op & 0xFF)
                  << ")) g.branched_ = true;";
                return o.str();
            }
            if (cond == 14) return "";
            o << "if (g.cond_passed(" << cond << ")) g.set_pc(" << hex(pc + 4 + u32(s32(s8(op & 0xFF)) * 2)) << ");";
            return o.str();
        }
        case 7: {
            switch ((op >> 11) & 3) {
                case 0: o << "g.set_pc(" << hex(pc + 4 + u32(s32(u32(op & 0x7FF) << 21) >> 20)) << ");"; break;
                case 2: o << R(14) << " = " << hex(pc + 4 + u32(s32(u32(op & 0x7FF) << 21) >> 9)) << ";"; break;
                case 3:
                    o << "{ u32 target = " << R(14) << " + " << ((op & 0x7FF) << 1) << "u; " << R(14) << " = "
                      << hex((pc + 2) | 1) << "; g.set_pc(target); }";
                    break;
                default: return "";  // BLX suffix (ARMv5)
            }
            return o.str();
        }
    }
    native = false;
    return "g.recomp_sync(); g.exec_thumb(" + hex(op, 4) + ");";
}

// One ARM instruction at `pc`, mirroring Gba::exec_arm (same decode order) with the operands
// folded in. Rarer forms call the interpreter's execute for that one instruction.
// Static trace of Thumb code in the ROM, from known code (what ran, pointers in the ROM) along
// direct branches and calls. A wrong guess is harmless for correctness: a compiled instruction
// does exactly what the interpreter does with the same bytes, so compiling data only costs code
// size. Paths stop at encodings the ARM7TDMI cannot run and at instructions that end the flow.
long trace_thumb(const std::vector<u8>& rom, std::vector<u8>& seen, const std::vector<u32>& seeds) {
    auto rd16 = [&](u32 a) { u32 o = a - kRomBase; return u16(rom[o] | (rom[o + 1] << 8)); };
    auto in_rom = [&](u32 a) { return a >= kRomBase && a - kRomBase + 1 < rom.size(); };
    std::vector<u8> traced(rom.size() / 2);
    std::vector<u32> work(seeds);
    long added = 0;
    auto mark = [&](u32 a) {
        traced[(a - kRomBase) >> 1] = 1;
        if (!seen[(a - kRomBase) >> 1]) { seen[(a - kRomBase) >> 1] = 1; ++added; }
    };
    while (!work.empty()) {
        u32 pc = work.back();
        work.pop_back();
        for (;;) {
            if (!in_rom(pc) || traced[(pc - kRomBase) >> 1]) break;
            const u16 op = rd16(pc);
            if ((op & 0xF800) == 0xE800) break;                      // BLX suffix (ARMv5)
            if ((op & 0xFF00) == 0xDE00) break;                      // undefined
            if ((op & 0xF000) == 0xB000 && (op & 0x0F00) != 0 && (op & 0x0600) != 0x0400) break;  // bkpt etc.
            if ((op & 0xF800) == 0xF000) {  // BL: prefix and suffix
                if (!in_rom(pc + 2) || (rd16(pc + 2) & 0xF800) != 0xF800) break;
                u32 hi = u32(s32(u32(op & 0x7FF) << 21) >> 9), lo = (rd16(pc + 2) & 0x7FF) << 1;
                mark(pc);
                mark(pc + 2);
                work.push_back(pc + 4 + hi + lo);
                pc += 4;
                continue;
            }
            mark(pc);
            if ((op & 0xF800) == 0xE000) {  // B
                work.push_back(pc + 4 + u32(s32(u32(op & 0x7FF) << 21) >> 20));
                break;
            }
            if ((op & 0xF000) == 0xD000 && (op & 0x0F00) < 0x0E00)  // B<cond>
                work.push_back(pc + 4 + u32(s32(s8(op & 0xFF)) * 2));
            if ((op & 0xFF00) == 0x4700) break;                                    // BX
            if ((op & 0xFC00) == 0x4400 && (op & 0x0300) != 0x0100 && (op & 0x87) == 0x87) break;  // add/mov pc
            if ((op & 0xFF00) == 0xBD00) break;                                    // pop {.., pc}
            pc += 2;
        }
    }
    return added;
}

std::string arm_body(u32 pc, u32 op, bool& native) {
    native = true;
    auto R = [](u32 i) { return "R(" + std::to_string(i) + ")"; };
    const std::string kC = "cpu_ops::kFlagC";
    std::ostringstream o;
    auto inner = [&]() -> std::string {
        if ((op & 0x0FFFFFF0) == 0x012FFF10) {  // BX
            o << "{ u32 v = " << R(op & 15) << "; if (v & 1) g.cpsr_ |= cpu_ops::kFlagT; else g.cpsr_ &= ~cpu_ops::kFlagT; g.set_pc(v); }";
            return o.str();
        }
        if ((op & 0x0E000000) == 0x0A000000) {  // B, BL
            s32 off = s32(op << 8) >> 6;
            if (op & (1u << 24)) o << R(14) << " = " << hex(pc + 4) << "; ";
            o << "g.set_pc(" << hex(pc + 8 + u32(off)) << ");";
            return o.str();
        }
        if ((op & 0x0F000000) == 0x0F000000) {  // SWI
            o << "g.recomp_sync(); if (g.real_bios_) g.raise_swi(); else if (!g.hle_swi(" << ((op >> 16) & 0xFF)
              << ")) g.branched_ = true;";
            return o.str();
        }
        if ((op & 0x0FC000F0) == 0x00000090) {  // MUL, MLA
            u32 rd = (op >> 16) & 15, rn = (op >> 12) & 15, rs = (op >> 8) & 15, rm = op & 15;
            o << "{ u32 res = " << R(rm) << " * " << R(rs) << "; ";
            if (op & (1u << 21)) o << "res += " << R(rn) << "; ";
            o << R(rd) << " = res; ";
            if (op & (1u << 20)) o << "g.set_nz(res); ";
            o << "g.cycles_ += 2; }";
            return o.str();
        }
        if ((op & 0x0F8000F0) == 0x00800090) {  // UMULL, UMLAL, SMULL, SMLAL
            u32 hi = (op >> 16) & 15, lo = (op >> 12) & 15, rs = (op >> 8) & 15, rm = op & 15;
            o << "{ u64 res = " << ((op & (1u << 22)) ? "u64(s64(s32(" + R(rm) + ")) * s64(s32(" + R(rs) + ")))"
                                                      : "u64(" + R(rm) + ") * " + R(rs)) << "; ";
            if (op & (1u << 21)) o << "res += (u64(" << R(hi) << ") << 32) | " << R(lo) << "; ";
            o << R(lo) << " = u32(res); " << R(hi) << " = u32(res >> 32); ";
            if (op & (1u << 20))
                o << "g.cpsr_ = (g.cpsr_ & ~(cpu_ops::kFlagN | cpu_ops::kFlagZ)) | ((res >> 63) ? cpu_ops::kFlagN : 0) | "
                     "(res == 0 ? cpu_ops::kFlagZ : 0); ";
            o << "g.cycles_ += 3; }";
            return o.str();
        }
        if ((op & 0x0FB00FF0) == 0x01000090) {  // SWP, SWPB
            u32 rn = (op >> 16) & 15, rd = (op >> 12) & 15, rm = op & 15;
            o << "{ u32 addr = " << R(rn) << ", src = " << R(rm) << "; ";
            if (op & (1u << 22)) o << "u32 v = g.read8(addr); g.write8(addr, u8(src)); ";
            else o << "u32 v = g.load32_rot(addr); g.write32(addr & ~3u, src); ";
            o << R(rd) << " = v; g.cycles_ += 2; }";
            return o.str();
        }
        if ((op & 0x0E000090) == 0x00000090 && (op & 0x60)) {  // halfword / signed transfers
            bool pre = op & (1u << 24), up = op & (1u << 23), imm = op & (1u << 22);
            bool wb = op & (1u << 21), load = op & (1u << 20);
            u32 rn = (op >> 16) & 15, rd = (op >> 12) & 15, sh = (op >> 5) & 3;
            std::string off = imm ? std::to_string(((op >> 4) & 0xF0) | (op & 0xF)) + "u" : R(op & 15);
            o << "{ u32 base = " << R(rn) << "; u32 moved = base " << (up ? "+ " : "- ") << off << "; u32 addr = "
              << (pre ? "moved" : "base") << "; (void)moved; ";
            if (load) {
                o << "u32 v = "
                  << (sh == 1 ? "g.load16_rot(addr)" : sh == 2 ? "u32(s32(s8(g.read8(addr))))" : "g.load16_signed(addr)")
                  << "; ";
                if (!pre || wb) o << R(rn) << " = moved; ";
                o << (rd == 15 ? std::string("g.set_pc(v);") : R(rd) + " = v;") << " g.cycles_ += 1; }";
            } else {
                if (sh == 1) o << "g.write16(addr & ~1u, u16(" << R(rd) << (rd == 15 ? " + 4" : "") << ")); ";
                if (!pre || wb) o << R(rn) << " = moved; ";
                o << "}";
            }
            return o.str();
        }
        if ((op & 0x0FBF0FFF) == 0x010F0000) {  // MRS
            o << R((op >> 12) & 15) << " = " << ((op & (1u << 22)) ? "g.get_spsr()" : "g.cpsr_") << ";";
            return o.str();
        }
        if ((op & 0x0DB0F000) == 0x0120F000) {  // MSR
            u32 mask = 0;
            if (op & (1u << 16)) mask |= 0x000000FF;
            if (op & (1u << 17)) mask |= 0x0000FF00;
            if (op & (1u << 18)) mask |= 0x00FF0000;
            if (op & (1u << 19)) mask |= 0xFF000000;
            std::string v;
            if (op & (1u << 25)) {
                u32 rot = ((op >> 8) & 15) * 2, imm = op & 0xFF;
                v = hex(rot ? (imm >> rot) | (imm << (32 - rot)) : imm);
            } else {
                v = R(op & 15);
            }
            if (op & (1u << 22)) {
                o << "g.set_spsr((g.get_spsr() & ~" << hex(mask) << "u) | (" << v << " & " << hex(mask) << "u));";
            } else {
                o << "{ u32 mask = " << hex(mask) << "u; if ((g.cpsr_ & 0x1F) == 0x10) mask &= 0xFF000000u; "
                  << "mask &= ~cpu_ops::kFlagT; g.set_cpsr((g.cpsr_ & ~mask) | (" << v << " & mask)); }";
            }
            return o.str();
        }
        if ((op & 0x0C000000) == 0) {  // data processing
            u32 opc = (op >> 21) & 15;
            bool s = op & (1u << 20);
            u32 rn = (op >> 16) & 15, rd = (op >> 12) & 15;
            bool regshift = !(op & (1u << 25)) && (op & 0x10);
            o << "{ [[maybe_unused]] u32 carry = (g.cpsr_ >> 29) & 1; [[maybe_unused]] u32 sc = carry; u32 op2; ";
            if (op & (1u << 25)) {
                u32 rot = ((op >> 8) & 15) * 2;
                u32 v = rot ? ((op & 0xFF) >> rot) | ((op & 0xFF) << (32 - rot)) : (op & 0xFF);
                o << "op2 = " << hex(v) << "; ";
                if (rot) o << "sc = " << (v >> 31) << "; ";
            } else if (regshift) {
                o << "op2 = cpu_ops::shift_reg(" << R(op & 15) << ((op & 15) == 15 ? " + 4" : "") << ", " << ((op >> 5) & 3)
                  << ", " << R((op >> 8) & 15) << " & 0xFF, sc); g.cycles_ += 1; ";
            } else {
                o << "op2 = cpu_ops::shift_imm(" << R(op & 15) << ", " << ((op >> 5) & 3) << ", " << ((op >> 7) & 31) << ", sc); ";
            }
            o << "[[maybe_unused]] u32 a = " << R(rn) << ((regshift && rn == 15) ? " + 4" : "") << "; ";
            // As Gba::arm_data_processing: no flags from arithmetic ops writing r15.
            const bool flags = s && rd != 15;
            const char* f = flags ? "true" : "false";
            std::string res;
            bool write = true, logical = false;
            switch (opc) {
                case 0x0: res = "a & op2"; logical = true; break;
                case 0x1: res = "a ^ op2"; logical = true; break;
                case 0x2: res = std::string("g.alu_sub(a, op2, 1, ") + f + ")"; break;
                case 0x3: res = std::string("g.alu_sub(op2, a, 1, ") + f + ")"; break;
                case 0x4: res = std::string("g.alu_add(a, op2, 0, ") + f + ")"; break;
                case 0x5: res = std::string("g.alu_add(a, op2, carry, ") + f + ")"; break;
                case 0x6: res = std::string("g.alu_sub(a, op2, carry, ") + f + ")"; break;
                case 0x7: res = std::string("g.alu_sub(op2, a, carry, ") + f + ")"; break;
                case 0x8: res = "a & op2"; logical = true; write = false; break;
                case 0x9: res = "a ^ op2"; logical = true; write = false; break;
                case 0xA: res = std::string("g.alu_sub(a, op2, 1, ") + (s ? "true" : "false") + ")"; write = false; break;
                case 0xB: res = std::string("g.alu_add(a, op2, 0, ") + (s ? "true" : "false") + ")"; write = false; break;
                case 0xC: res = "a | op2"; logical = true; break;
                case 0xD: res = "op2"; logical = true; break;
                case 0xE: res = "a & ~op2"; logical = true; break;
                case 0xF: res = "~op2"; logical = true; break;
            }
            o << "u32 res = " << res << "; ";
            if (logical && (write ? flags : s))
                o << "g.set_nz(res); g.cpsr_ = (g.cpsr_ & ~" << kC << ") | (sc ? " << kC << " : 0); ";
            if (!write) o << "(void)res; ";
            else if (rd == 15) o << (s ? "g.set_cpsr(g.get_spsr()); " : "") << "g.set_pc(res); ";
            else o << R(rd) << " = res; ";
            o << "}";
            return o.str();
        }
        if ((op & 0x0C000000) == 0x04000000) {  // single data transfer
            if ((op & 0x02000010) == 0x02000010) return "";  // undefined: nothing, as in the interpreter
            bool pre = op & (1u << 24), up = op & (1u << 23), byte = op & (1u << 22);
            bool wb = op & (1u << 21), load = op & (1u << 20);
            u32 rn = (op >> 16) & 15, rd = (op >> 12) & 15;
            o << "{ ";
            if (op & (1u << 25))
                o << "u32 c = (g.cpsr_ >> 29) & 1; u32 off = cpu_ops::shift_imm(" << R(op & 15) << ", " << ((op >> 5) & 3)
                  << ", " << ((op >> 7) & 31) << ", c); ";
            else
                o << "u32 off = " << (op & 0xFFF) << "u; ";
            o << "u32 base = " << R(rn) << "; u32 moved = " << (up ? "base + off" : "base - off") << "; u32 addr = "
              << (pre ? "moved" : "base") << "; (void)moved; ";
            if (load) {
                o << "u32 v = " << (byte ? "g.read8(addr)" : "g.load32_rot(addr)") << "; ";
                if (!pre || wb) o << R(rn) << " = moved; ";
                o << (rd == 15 ? std::string("g.set_pc(v);") : R(rd) + " = v;") << " g.cycles_ += 1; }";
            } else {
                o << "u32 v = " << R(rd) << (rd == 15 ? " + 4" : "") << "; ";
                o << (byte ? "g.write8(addr, u8(v)); " : "g.write32(addr & ~3u, v); ");
                if (!pre || wb) o << R(rn) << " = moved; ";
                o << "}";
            }
            return o.str();
        }
        if ((op & 0x0E000000) == 0x08000000) {  // block transfer, as Gba::arm_block_transfer
            const bool pre = op & (1u << 24), up = op & (1u << 23), s = op & (1u << 22);
            const bool wb = op & (1u << 21), load = op & (1u << 20);
            const u32 rn = (op >> 16) & 15;
            u32 list = op & 0xFFFF, bytes;
            if (list == 0) {  // ARM7 quirk: empty list transfers r15 and moves the base by 0x40
                list = 0x8000;
                bytes = 0x40;
            } else {
                bytes = u32(__builtin_popcount(list)) * 4;
            }
            const bool user = s && !(load && (list & 0x8000));
            o << "{ u32 base = " << R(rn) << "; u32 addr = ";
            if (up) o << (pre ? "base + 4" : "base");
            else o << "base - " << bytes << "u" << (pre ? "" : " + 4");
            o << "; u32 new_base = base " << (up ? "+ " : "- ") << bytes << "u; (void)new_base; g.cycles_ += "
              << __builtin_popcount(list) << "; ";
            if (load) {
                if (wb) o << R(rn) << " = new_base; ";
                for (u32 i = 0; i < 16; ++i) {
                    if (!(list & (1u << i))) continue;
                    o << "{ u32 v = g.read32(addr & ~3u); addr += 4; ";
                    if (user) o << "g.set_user_reg(" << i << ", v); ";
                    else if (i == 15) o << (s ? "g.set_cpsr(g.get_spsr()); " : "") << "g.set_pc(v); ";
                    else o << R(i) << " = v; ";
                    o << "} ";
                }
            } else {
                bool first = true;
                for (u32 i = 0; i < 16; ++i) {
                    if (!(list & (1u << i))) continue;
                    std::string v = user ? "g.user_reg(" + std::to_string(i) + ")" : R(i);
                    if (i == 15) v = "(" + v + " + 4)";
                    if (i == rn && wb) v = first ? "base" : "new_base";
                    o << "g.write32(addr & ~3u, " << v << "); addr += 4; ";
                    first = false;
                }
                if (wb) o << R(rn) << " = new_base; ";
            }
            o << "(void)addr; }";
            return o.str();
        }
        return "";  // coprocessor / undefined: ignored, as in the interpreter
    };
    std::string body = inner();
    u32 cond = op >> 28;
    if (cond == 14) return body;
    return "if (g.cond_passed(" + std::to_string(cond) + ")) { " + body + " }";
}

}  // namespace

int main(int argc, char** argv) {
    std::string rom_path, out_dir, bios_path;
    long frames = 6000;
    bool no_static = false;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--rom") rom_path = next();
        else if (a == "--out") out_dir = next();
        else if (a == "--frames") frames = std::atol(next().c_str());
        else if (a == "--no-static") no_static = true;
        else if (a == "--bios") bios_path = next();
        else {
            std::fprintf(stderr, "usage: knid_recomp --rom game.gba --out dir [--frames N] [--no-static] [--bios gba_bios.bin]\n");
            return 2;
        }
    }
    namespace fs = std::filesystem;
    if (out_dir.empty()) {
        std::fprintf(stderr, "knid_recomp: --out is required\n");
        return 2;
    }
    fs::create_directories(out_dir);
    auto loaded = knid::load_rom(rom_path);
    const bool have_rom = !rom_path.empty() && loaded.ok && loaded.rom.hash_matches;
    if (!have_rom) std::fprintf(stderr, "knid_recomp: ROM not available, writing empty code (interpreter only)\n");

    // ---- record executed instructions -------------------------------------------------------------
    // ROM: one flag per halfword and mode. IWRAM: the opcode seen at each address and mode; an
    // address that ran different code at different times (or in both modes) is left out.
    constexpr u32 kIwramBase = 0x03000000, kIwramSize = 0x8000;
    std::vector<u8> seen_thumb(loaded.rom.data.size() / 2), seen_arm(loaded.rom.data.size() / 2);
    struct RamSeen {
        u32 op = 0;
        u8 mode = 0;  // 1 ARM, 2 Thumb
        bool conflict = false;
        std::vector<std::pair<u8, u32>> variants;  // every (mode, opcode) seen, when it changed
    };
    std::vector<RamSeen> ram(kIwramSize / 2);
    // BIOS images (0 = built-in HLE stubs, 1 = the user's BIOS), compiled whole further down.
    std::array<std::vector<u8>, 2> bios_image;
    std::vector<u8> user_bios;
    if (!bios_path.empty()) {
        std::ifstream bf(bios_path, std::ios::binary);
        user_bios.assign(std::istreambuf_iterator<char>(bf), std::istreambuf_iterator<char>());
        if (user_bios.size() != 0x4000) {
            std::fprintf(stderr, "knid_recomp: %s is not a 16 KiB BIOS, compiling without it\n", bios_path.c_str());
            user_bios.clear();
        }
    }
    auto play = [&](int kind) {
        auto g = std::make_unique<Gba>(loaded.rom.data, fs::path{});  // >500 KB: never on the stack
        if (kind == 1) {
            g->use_bios(user_bios);
            g->set_bios_boot(false);
        }
        g->reset();
        bios_image[size_t(kind)].assign(g->bios().begin(), g->bios().end());
        std::vector<knid::gba::s16> audio;
        for (long f = 0; f < frames; ++f) {
            g->set_keys(keys_for(f));
            g->start_frame();
            while (!g->frame_done()) {
                // Record the instruction at the pc before each step. (If an interrupt is taken first,
                // that instruction runs later instead; it is code either way.)
                Gba::CpuRegs before = g->cpu_regs();
                const bool thumb = before.cpsr & 0x20;
                const u32 pc = before.pc;
                auto op_at = [&](std::span<const u8> m, u32 o) {
                    return thumb ? u32(m[o] | (m[o + 1] << 8))
                                 : u32(m[o] | (m[o + 1] << 8) | (m[o + 2] << 16) | (u32(m[o + 3]) << 24));
                };
                if (pc - kRomBase < loaded.rom.data.size()) {
                    (thumb ? seen_thumb : seen_arm)[(pc - kRomBase) >> 1] = 1;
                } else if (pc - kIwramBase < kIwramSize) {
                    u32 o = pc - kIwramBase;
                    u32 op = op_at(g->iwram(), o);
                    RamSeen& r = ram[o >> 1];
                    u8 mode = thumb ? 2 : 1;
                    if (r.mode == 0) { r.mode = mode; r.op = op; }
                    else if (r.mode != mode || r.op != op) r.conflict = true;
                    if (r.conflict) {
                        if (r.variants.empty()) r.variants.push_back({r.mode, r.op});
                        if (std::find(r.variants.begin(), r.variants.end(), std::make_pair(mode, op)) == r.variants.end() &&
                            r.variants.size() < 64)
                            r.variants.push_back({mode, op});
                    }
                }
                g->step();
            }
            g->finish_frame();
            audio.clear();
            g->take_audio(audio);
        }
    };
    if (have_rom) {
        play(0);
        if (!user_bios.empty()) play(1);
    }
    const std::vector<u8>& rom = loaded.rom.data;
    auto rd16 = [&](u32 a) { u32 o = a - kRomBase; return u16(rom[o] | (rom[o + 1] << 8)); };
    auto rd32 = [&](u32 a) { u32 o = a - kRomBase; return u32(rom[o] | (rom[o + 1] << 8) | (rom[o + 2] << 16) | (u32(rom[o + 3]) << 24)); };

    // ---- group into runs -----------------------------------------------------------------------
    struct Run {
        bool thumb = false, ram = false;
        u8 bios = 0;  // 1 = HLE stubs, 2 = the user's BIOS
        std::vector<u32> pcs, ops;
    };
    std::vector<Run> runs;
    auto add = [&](u32 pc, u32 op, bool thumb, bool in_ram, u8 bios = 0) {
        u32 step = thumb ? 2 : 4;
        if (runs.empty() || runs.back().thumb != thumb || runs.back().ram != in_ram || runs.back().bios != bios ||
            runs.back().pcs.back() + step != pc || runs.back().pcs.size() >= kMaxRun)
            runs.push_back({thumb, in_ram, bios, {}, {}});
        runs.back().pcs.push_back(pc);
        runs.back().ops.push_back(op);
    };
    // Static trace from what ran plus Thumb code pointers stored in the ROM: function pointers
    // (odd words) and jump table entries (even words), see below.
    long traced = 0, executed = 0;
    if (have_rom && !no_static) {
        std::vector<u32> seeds;
        std::vector<u8> code_page(rom.size() >> 12);
        for (size_t i = 0; i < seen_thumb.size(); ++i)
            if (seen_thumb[i]) { seeds.push_back(kRomBase + u32(i) * 2); code_page[(i * 2) >> 12] = 1; }
        executed = long(seeds.size());
        for (size_t o = 0; o + 4 <= rom.size(); o += 4) {
            u32 w = rd32(kRomBase + u32(o));
            if ((w >> 24) != 0x08 || (w & 0x00FFFFFF) + 4 > rom.size()) continue;
            const u32 t = w & ~1u;
            if (!code_page[(t - kRomBase) >> 12]) {
                // Outside pages where code ran: only Thumb function pointers to a function entry
                // (push {..., lr}), which data rarely looks like.
                if (!(w & 1) || (rd16(t) & 0xFF00) != 0xB500) continue;
            }
            seeds.push_back(t);
        }
        // Jump tables (the code of a switch): a run of even ROM pointers close to the table, whose
        // address is loaded from the literal pool right before it (as GCC lays out a Thumb switch).
        for (size_t o = 0; o + 8 <= rom.size(); o += 4) {
            const u32 here = kRomBase + u32(o);
            auto near = [&](u32 w) {
                return (w >> 24) == 0x08 && !(w & 1) && (w & 0x00FFFFFF) + 2 <= rom.size() &&
                       (w > here ? w - here : here - w) < 0x10000;
            };
            size_t n = 0;
            while (o + 4 * (n + 1) <= rom.size() && near(rd32(here + u32(4 * n)))) ++n;
            // The table's own address sits in the literal pool just before it (ldr rN, =table).
            auto addressed = [&] {
                for (u32 back = 4; back <= 64 && back <= o; back += 4)
                    if (rd32(here - back) == here) return true;
                return false;
            };
            if (n >= 1 && addressed())
                for (size_t i = 0; i < n; ++i) seeds.push_back(rd32(here + u32(4 * i)));
        }
        traced = trace_thumb(rom, seen_thumb, seeds);
        // Then repeat with pointers into pages where code has now been found: function pointers
        // (odd), and entries of tables of two or more even pointers close to the table (switch
        // cases), until nothing new turns up.
        for (int round = 0; round < 8; ++round) {
            std::fill(code_page.begin(), code_page.end(), 0);
            for (size_t i = 0; i < seen_thumb.size(); ++i)
                if (seen_thumb[i]) code_page[(i * 2) >> 12] = 1;
            std::vector<u32> more;
            for (size_t o = 0; o + 4 <= rom.size(); o += 4) {
                const u32 here = kRomBase + u32(o);
                u32 w = rd32(here);
                if ((w >> 24) != 0x08 || (w & 0x00FFFFFF) + 4 > rom.size() || !code_page[((w & ~1u) - kRomBase) >> 12]) continue;
                if (w & 1) { more.push_back(w & ~1u); continue; }
                auto near = [&](u32 v, u32 at) {
                    return (v >> 24) == 0x08 && !(v & 1) && (v > at ? v - at : at - v) < 0x10000;
                };
                const bool prev = o >= 4 && near(rd32(here - 4), here - 4);
                const bool next = o + 8 <= rom.size() && near(rd32(here + 4), here + 4);
                if (near(w, here) && (prev || next)) more.push_back(w);
            }
            long added = trace_thumb(rom, seen_thumb, more);
            traced += added;
            if (added == 0) break;
        }
    }
    for (size_t i = 0; i < seen_thumb.size(); ++i)
        if (seen_thumb[i]) add(kRomBase + u32(i) * 2, rd16(kRomBase + u32(i) * 2), true, false);
    for (size_t i = 0; i < seen_arm.size(); ++i)
        if (seen_arm[i]) add(kRomBase + u32(i) * 2, rd32(kRomBase + u32(i) * 2), false, false);
    long ram_conflicts = 0;
    for (int mode = 1; mode <= 2; ++mode)
        for (u32 i = 0; i < ram.size(); ++i) {
            if (ram[i].mode != mode) continue;
            if (ram[i].conflict) continue;  // compiled one instruction per version, below
            add(kIwramBase + i * 2, ram[i].op, mode == 2, true);
        }
    // The BIOS is small and fixed, so all of it is compiled, as ARM and as Thumb (code that never
    // runs costs only size; see trace_thumb).
    long bios_insns = 0;
    for (int kind = 0; kind < 2; ++kind) {
        const std::vector<u8>& im = bios_image[size_t(kind)];
        if (im.size() != 0x4000) continue;
        for (u32 a = 0; a < 0x4000; a += 4, ++bios_insns)
            add(a, u32(im[a] | (im[a + 1] << 8) | (im[a + 2] << 16) | (u32(im[a + 3]) << 24)), false, false, u8(kind + 1));
        for (u32 a = 0; a < 0x4000; a += 2, ++bios_insns) add(a, u32(im[a] | (im[a + 1] << 8)), true, false, u8(kind + 1));
    }

    // ---- write ---------------------------------------------------------------------------------
    Stats st;
    long ram_insns = 0;
    u32 ram_blocks = 0;
    std::vector<std::ofstream> shards;
    for (int s = 0; s < kShards; ++s) {
        shards.emplace_back(fs::path(out_dir) / ("recomp_" + std::to_string(s) + ".cpp"));
        shards.back() << "// Generated by knid_recomp from the user's ROM. Do not commit or distribute.\n"
                         "#include \"gba/recomp.h\"\n\n"
                         "// Shorthands for the per-instruction bookkeeping (see recomp.h).\n"
                         "#define R(i) g.r_[i]\n"
                         "#define BT(pc, op) begin_thumb(g, pc, op);\n"
                         "#define BA(pc, op, m) begin_arm(g, pc, op, m);\n"
                         "#define E(next, t) ++n; if (end(g, next, t)) return n;\n"
                         "#define ER(next, t, i, s, l) ++n; if (end(g, next, t) || ram_changed(g, i, s, l)) return n;\n\n"
                         "namespace knid::gba {\n\n";
    }
    for (size_t id = 0; id < runs.size(); ++id) {
        const Run& r = runs[id];
        std::ostream& o = shards[id % kShards];
        o << "template <> int Recomp::block<" << id << ">(Gba& g) {\n";
        std::string ram_args;  // IWRAM blocks: also stop when their code bytes may have changed
        if (r.ram) {
            const u32 idx = ram_blocks++;
            const u32 start = r.pcs.front(), len = r.pcs.back() + (r.thumb ? 2 : 4) - start;
            o << "    static constexpr u8 kCode[] = {";
            for (size_t i = 0; i < r.ops.size(); ++i)
                for (int b = 0; b < (r.thumb ? 2 : 4); ++b) o << ((r.ops[i] >> (8 * b)) & 0xFF) << ",";
            o << "};\n    if (!ram_enter(g, " << idx << ", " << hex(start) << ", kCode, " << len << ")) return 0;\n";
            ram_args = ", " + std::to_string(idx) + ", " + hex(start) + ", " + std::to_string(len);
            ram_insns += long(r.pcs.size());
        }
        o << "    int n = 0;\n    switch (g.pc_) {\n";
        for (size_t i = 0; i < r.pcs.size(); ++i) {
            u32 pc = r.pcs[i];
            bool native = false;
            o << "    case " << hex(pc) << ": ";
            if (r.thumb) {
                u16 op = u16(r.ops[i]);
                std::string body = thumb_body(pc, op, native);
                ++st.thumb;
                if (native) ++st.thumb_native;
                o << "BT(" << hex(pc) << ", " << hex(op, 4) << ") ";
                if (r.bios) {  // fetch16 from the BIOS latches the aligned word
                    const std::vector<u8>& im = bios_image[r.bios - 1u];
                    u32 w = pc & 0x3FFC;
                    o << "bios_latch(g, " << hex(u32(im[w] | (im[w + 1] << 8) | (im[w + 2] << 16) | (u32(im[w + 3]) << 24)))
                      << "); ";
                }
                o << body << (r.ram ? " ER(" : " E(") << hex(pc + 2)
                  << ", 0x20" << ram_args << ")";
            } else {
                u32 op = r.ops[i];
                std::string body = arm_body(pc, op, native);
                ++st.arm;
                if (native) ++st.arm_native;
                o << "BA(" << hex(pc) << ", " << hex(op) << ", " << ((r.ram || r.bios) ? 1 : 2) << ") ";
                if (r.bios) o << "bios_latch(g, " << hex(op) << "); ";
                o << body << (r.ram ? " ER(" : " E(")
                  << hex(pc + 4) << ", 0" << ram_args << ")";
            }
            o << (i + 1 < r.pcs.size() ? " [[fallthrough]];\n" : "\n");
        }
        o << "    }\n    return n;\n}\n\n";
    }
    // IWRAM addresses that ran different code at different times: one block per address and mode
    // that tries each version seen, one instruction at a time, each with its own byte check.
    struct Multi { u32 pc; bool thumb; size_t id; };
    std::vector<Multi> multis;
    for (u32 i = 0; i < ram.size(); ++i) {
        if (!ram[i].conflict) continue;
        ++ram_conflicts;
        for (int mode = 1; mode <= 2; ++mode) {
            const bool thumb = mode == 2;
            const u32 pc = kIwramBase + i * 2;
            std::vector<u32> ops;
            for (auto [m, op] : ram[i].variants)
                if (m == mode) ops.push_back(op);
            if (ops.empty()) continue;
            const size_t id = runs.size() + multis.size();
            multis.push_back({pc, thumb, id});
            std::ostream& o = shards[id % kShards];
            o << "template <> int Recomp::block<" << id << ">(Gba& g) {\n";
            for (u32 op : ops) {
                const u32 idx = ram_blocks++;
                const int len = thumb ? 2 : 4;
                bool native = false;
                o << "    {\n        static constexpr u8 kCode[] = {";
                for (int b = 0; b < len; ++b) o << ((op >> (8 * b)) & 0xFF) << ",";
                o << "};\n        if (ram_enter(g, " << idx << ", " << hex(pc) << ", kCode, " << len << ")) { ";
                if (thumb) {
                    std::string body = thumb_body(pc, u16(op), native);
                    o << "BT(" << hex(pc) << ", " << hex(op, 4) << ") " << body << " (void)end(g, " << hex(pc + 2) << ", 0x20);";
                } else {
                    std::string body = arm_body(pc, op, native);
                    o << "BA(" << hex(pc) << ", " << hex(op) << ", 1) " << body << " (void)end(g, " << hex(pc + 4) << ", 0);";
                }
                o << " return 1; }\n    }\n";
                ++ram_insns;
            }
            o << "    return 0;\n}\n\n";
        }
    }
    for (auto& s : shards) s << "}  // namespace knid::gba\n";

    std::ofstream t(fs::path(out_dir) / "recomp_table.cpp");
    t << "// Generated by knid_recomp from the user's ROM. Do not commit or distribute.\n"
         "#include \"gba/recomp.h\"\n\nnamespace knid::gba {\n\n";
    for (size_t id = 0; id < runs.size() + multis.size(); ++id) t << "template <> int Recomp::block<" << id << ">(Gba&);\n";
    t << "\nnamespace {\nconst Recomp::Entry kEntries[] = {\n";
    size_t entries = 0;
    for (size_t id = 0; id < runs.size(); ++id)
        for (u32 pc : runs[id].pcs) {
            t << "    {" << hex(pc) << ", " << (runs[id].thumb ? "true" : "false") << ", &Recomp::block<" << id << ">, "
              << int(runs[id].bios) << "},\n";
            ++entries;
        }
    for (const Multi& m : multis) {
        t << "    {" << hex(m.pc) << ", " << (m.thumb ? "true" : "false") << ", &Recomp::block<" << m.id << ">, 0},\n";
        ++entries;
    }
    if (entries == 0) t << "    {0, false, nullptr},\n";
    t << "};\n}  // namespace\n\n"
      << "std::span<const Recomp::Entry> Recomp::entries() { return {kEntries, " << entries << "}; }\n"
      << "u64 Recomp::rom_hash() { return " << (have_rom ? knid::gba::Recomp::hash(rom) : 0) << "ull; }\n"
      << "u32 Recomp::ram_blocks() { return " << ram_blocks << "; }\n"
      << "u64 Recomp::bios_hash(int kind) {\n    switch (kind) {\n"
      << "        case 1: return " << (bios_image[0].empty() ? 0 : knid::gba::Recomp::hash(bios_image[0])) << "ull;\n"
      << "        case 2: return " << (bios_image[1].empty() ? 0 : knid::gba::Recomp::hash(bios_image[1])) << "ull;\n"
      << "        default: return 0;\n    }\n}\n\n}  // namespace knid::gba\n";
    std::printf("knid_recomp: Thumb code in ROM: %ld instructions ran during play, %ld more found by the static trace\n",
                executed, traced);
    std::printf("knid_recomp: BIOS region: %ld instructions (%s)\n", bios_insns,
                user_bios.empty() ? "built-in BIOS only" : "built-in BIOS and the user's BIOS");
    std::printf("knid_recomp: %zu functions (%u from IWRAM, %ld instructions; %ld IWRAM addresses with code that changed, compiled per version)\n"
                "  Thumb: %ld instructions, %ld translated, %ld via the interpreter's execute\n"
                "  ARM:   %ld instructions, %ld translated, %ld via the interpreter's execute\n",
                runs.size(), ram_blocks, ram_insns, ram_conflicts, st.thumb, st.thumb_native, st.thumb - st.thumb_native,
                st.arm, st.arm_native, st.arm - st.arm_native);
    return 0;
}
