#pragma once
// ARM7TDMI helpers shared by the interpreter (cpu.cpp) and recompiled code: flag bits, modes and
// the barrel shifter. Header-only so compiled blocks inline exactly the same code.
#include <bit>

#include "gba.h"

namespace knid::gba::cpu_ops {

constexpr u32 kFlagN = 1u << 31, kFlagZ = 1u << 30, kFlagC = 1u << 29, kFlagV = 1u << 28;
constexpr u32 kFlagI = 1u << 7, kFlagT = 1u << 5;
constexpr u32 kModeUsr = 0x10, kModeIrq = 0x12, kModeSvc = 0x13, kModeSys = 0x1F;

inline int bank_of(u32 mode) {
    switch (mode & 0x1F) {
        case 0x11: return 1;
        case 0x12: return 2;
        case 0x13: return 3;
        case 0x17: return 4;
        case 0x1B: return 5;
        default: return 0;  // usr, sys
    }
}

inline u32 ror32(u32 v, u32 r) { return std::rotr(v, int(r & 31)); }

// Barrel shifter with an immediate amount (ARM encoding rules for amount 0).
inline u32 shift_imm(u32 v, u32 type, u32 amt, u32& carry) {
    switch (type) {
        case 0:  // LSL
            if (amt == 0) return v;
            carry = (v >> (32 - amt)) & 1;
            return v << amt;
        case 1:  // LSR (0 means 32)
            if (amt == 0) { carry = v >> 31; return 0; }
            carry = (v >> (amt - 1)) & 1;
            return v >> amt;
        case 2:  // ASR (0 means 32)
            if (amt == 0) { carry = v >> 31; return u32(s32(v) >> 31); }
            carry = (v >> (amt - 1)) & 1;
            return u32(s32(v) >> amt);
        default:  // ROR (0 means RRX)
            if (amt == 0) {
                u32 out = (carry << 31) | (v >> 1);
                carry = v & 1;
                return out;
            }
            carry = (v >> (amt - 1)) & 1;
            return ror32(v, amt);
    }
}

// Barrel shifter with a register amount (bottom byte of Rs).
inline u32 shift_reg(u32 v, u32 type, u32 amt, u32& carry) {
    if (amt == 0) return v;
    switch (type) {
        case 0:
            if (amt < 32) { carry = (v >> (32 - amt)) & 1; return v << amt; }
            carry = amt == 32 ? (v & 1) : 0;
            return 0;
        case 1:
            if (amt < 32) { carry = (v >> (amt - 1)) & 1; return v >> amt; }
            carry = amt == 32 ? (v >> 31) : 0;
            return 0;
        case 2:
            if (amt < 32) { carry = (v >> (amt - 1)) & 1; return u32(s32(v) >> amt); }
            carry = v >> 31;
            return u32(s32(v) >> 31);
        default: {
            u32 r = amt & 31;
            if (r == 0) { carry = v >> 31; return v; }
            carry = (v >> (r - 1)) & 1;
            return ror32(v, r);
        }
    }
}

}  // namespace knid::gba::cpu_ops
