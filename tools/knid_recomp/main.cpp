// knid_recomp: writes C++ for the game's code from the user's own ROM (docs/recompilation.md).
//
// Everything this tool writes is derived from the ROM. It goes into the build folder and must
// never be committed or published.
//
// Which addresses are code: the tool runs the game in the interpreter with a scripted input and
// records every ROM instruction that executes (in ARM or Thumb). Only those addresses are
// compiled; anything else stays with the interpreter. Recorded code is grouped into runs of
// consecutive instructions, and each run becomes one function that can be entered at any of its
// instructions (see src/gba/recomp.h for what each compiled instruction does).
//
// Thumb instructions are translated with their operands folded into the code. A few rarer forms
// (push/pop, ldmia/stmia, swi) and, for now, all ARM instructions call the interpreter's own
// execute function for that one instruction, still inside the compiled block. The summary line
// reports how much is translated.
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <set>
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
    long thumb = 0, thumb_native = 0, arm = 0;
};

// One Thumb instruction at `pc`, mirroring Gba::exec_thumb with the operands folded in. Returns
// the statement(s); `native` is false when it defers to the interpreter's execute function.
std::string thumb_body(u32 pc, u16 op, bool& native) {
    native = true;
    std::ostringstream o;
    auto R = [](u32 i) { return "g.r_[" + std::to_string(i) + "]"; };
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
            if ((op & 0x0600) == 0x0400) break;  // push/pop: interpreter
            return "";  // BKPT and other non-v4T encodings do nothing (as in the interpreter)
        }
        case 6: {
            if (!(op & 0x1000)) break;  // ldmia/stmia: interpreter
            u32 cond = (op >> 8) & 15;
            if (cond == 15) break;  // swi: interpreter (HLE or the user's BIOS)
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
    return "g.exec_thumb(" + hex(op, 4) + ");";
}

std::string arm_body(u32 op) {
    u32 cond = op >> 28;
    if (cond == 14) return "g.exec_arm(" + hex(op) + ");";
    return "if (g.cond_passed(" + std::to_string(cond) + ")) g.exec_arm(" + hex(op) + ");";
}

}  // namespace

int main(int argc, char** argv) {
    std::string rom_path, out_dir;
    long frames = 6000;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--rom") rom_path = next();
        else if (a == "--out") out_dir = next();
        else if (a == "--frames") frames = std::atol(next().c_str());
        else {
            std::fprintf(stderr, "usage: knid_recomp --rom game.gba --out dir [--frames N]\n");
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

    // ---- record executed ROM instructions --------------------------------------------------------
    // One flag per halfword of ROM and mode.
    std::vector<u8> seen_thumb(loaded.rom.data.size() / 2), seen_arm(loaded.rom.data.size() / 2);
    if (have_rom) {
        auto g = std::make_unique<Gba>(loaded.rom.data, fs::path{});  // >500 KB: never on the stack
        g->reset();
        std::vector<knid::gba::s16> audio;
        for (long f = 0; f < frames; ++f) {
            g->set_keys(keys_for(f));
            g->start_frame();
            while (!g->frame_done()) {
                // Record the instruction at the pc before each step. (If an interrupt is taken first,
                // that instruction runs later instead; it is code either way.)
                Gba::CpuRegs before = g->cpu_regs();
                g->step();
                u32 pc = before.pc;
                if (pc >= kRomBase && pc - kRomBase < loaded.rom.data.size())
                    ((before.cpsr & 0x20) ? seen_thumb : seen_arm)[(pc - kRomBase) >> 1] = 1;
            }
            g->finish_frame();
            audio.clear();
            g->take_audio(audio);
        }
    }
    std::set<u32> thumb_pcs, arm_pcs;
    for (size_t i = 0; i < seen_thumb.size(); ++i) {
        if (seen_thumb[i]) thumb_pcs.insert(kRomBase + u32(i) * 2);
        if (seen_arm[i]) arm_pcs.insert(kRomBase + u32(i) * 2);
    }
    const std::vector<u8>& rom = loaded.rom.data;
    auto rd16 = [&](u32 a) { u32 o = a - kRomBase; return u16(rom[o] | (rom[o + 1] << 8)); };
    auto rd32 = [&](u32 a) { u32 o = a - kRomBase; return u32(rom[o] | (rom[o + 1] << 8) | (rom[o + 2] << 16) | (u32(rom[o + 3]) << 24)); };

    // ---- group into runs -----------------------------------------------------------------------
    struct Run { bool thumb; std::vector<u32> pcs; };
    std::vector<Run> runs;
    auto group = [&](const std::set<u32>& pcs, bool thumb) {
        u32 step = thumb ? 2 : 4;
        for (u32 pc : pcs) {
            if (runs.empty() || runs.back().thumb != thumb || runs.back().pcs.back() + step != pc ||
                runs.back().pcs.size() >= kMaxRun)
                runs.push_back({thumb, {}});
            runs.back().pcs.push_back(pc);
        }
    };
    group(thumb_pcs, true);
    group(arm_pcs, false);

    // ---- write ---------------------------------------------------------------------------------
    Stats st;
    std::vector<std::ofstream> shards;
    for (int s = 0; s < kShards; ++s) {
        shards.emplace_back(fs::path(out_dir) / ("recomp_" + std::to_string(s) + ".cpp"));
        shards.back() << "// Generated by knid_recomp from the user's ROM. Do not commit or distribute.\n"
                         "#include \"gba/recomp.h\"\n\nnamespace knid::gba {\n\n";
    }
    for (size_t id = 0; id < runs.size(); ++id) {
        const Run& r = runs[id];
        std::ostream& o = shards[id % kShards];
        o << "template <> int Recomp::block<" << id << ">(Gba& g) {\n    int n = 0;\n    switch (g.pc_) {\n";
        for (size_t i = 0; i < r.pcs.size(); ++i) {
            u32 pc = r.pcs[i];
            o << "    case " << hex(pc) << ": ";
            if (r.thumb) {
                u16 op = rd16(pc);
                bool native = false;
                std::string body = thumb_body(pc, op, native);
                ++st.thumb;
                if (native) ++st.thumb_native;
                o << "begin_thumb(g, " << hex(pc) << ", " << hex(op, 4) << "); " << body
                  << " ++n; if (end(g, " << hex(pc + 2) << ", 0x20)) return n;";
            } else {
                u32 op = rd32(pc);
                ++st.arm;
                o << "begin_arm(g, " << hex(pc) << ", " << hex(op) << "); " << arm_body(op)
                  << " ++n; if (end(g, " << hex(pc + 4) << ", 0)) return n;";
            }
            o << (i + 1 < r.pcs.size() ? " [[fallthrough]];\n" : "\n");
        }
        o << "    }\n    return n;\n}\n\n";
    }
    for (auto& s : shards) s << "}  // namespace knid::gba\n";

    std::ofstream t(fs::path(out_dir) / "recomp_table.cpp");
    t << "// Generated by knid_recomp from the user's ROM. Do not commit or distribute.\n"
         "#include \"gba/recomp.h\"\n\nnamespace knid::gba {\n\n";
    for (size_t id = 0; id < runs.size(); ++id) t << "template <> int Recomp::block<" << id << ">(Gba&);\n";
    t << "\nnamespace {\nconst Recomp::Entry kEntries[] = {\n";
    size_t entries = 0;
    for (size_t id = 0; id < runs.size(); ++id)
        for (u32 pc : runs[id].pcs) {
            t << "    {" << hex(pc) << ", " << (runs[id].thumb ? "true" : "false") << ", &Recomp::block<" << id << ">},\n";
            ++entries;
        }
    if (entries == 0) t << "    {0, false, nullptr},\n";
    t << "};\n}  // namespace\n\n"
      << "std::span<const Recomp::Entry> Recomp::entries() { return {kEntries, " << entries << "}; }\n"
      << "u64 Recomp::rom_hash() { return " << (have_rom ? knid::gba::Recomp::hash(rom) : 0) << "ull; }\n\n}  // namespace knid::gba\n";
    std::printf("knid_recomp: %zu functions, %ld Thumb instructions (%ld translated, %ld via the interpreter's execute), "
                "%ld ARM instructions (via the interpreter's execute)\n",
                runs.size(), st.thumb, st.thumb_native, st.thumb - st.thumb_native, st.arm);
    return 0;
}
