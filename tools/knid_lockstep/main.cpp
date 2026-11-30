// knid_lockstep: runs two machines on the same ROM and input and reports the first point where
// they differ. Today both machines are the interpreter, so this checks determinism. It is the
// harness for the recompiler: in builds with KNID_RECOMP=ON the candidate machine runs compiled
// code where it has it, and any difference from the interpreter is flagged at the first differing
// instruction.
//
// Frames are compared through their full save state (CPU, RAM, VRAM, IO, timers, DMA, sound).
// On a mismatch both machines go back to the last matching frame and advance one instruction at
// a time, comparing registers after every instruction and the full state every kFullEvery
// instructions, then narrowing that window to the exact instruction.
//
// Nothing derived from the ROM is written to disk.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "gba/gba.h"
#include "rom.h"

namespace {
using knid::gba::Gba;
using knid::gba::u16;
using knid::gba::u8;

constexpr long kFullEvery = 2048;

// --random N: after the menus, random input (held for 10-40 frames at a time) from seed N
// instead of the walk-and-jump script, to exercise code the recompiler's own script never ran.
unsigned g_random = 0;

u16 random_keys(long f) {
    using namespace knid::gba;
    long block = f / 10;
    unsigned x = g_random * 2654435761u ^ unsigned(block / 3) * 40503u;
    x ^= x >> 13; x *= 0x5bd1e995u; x ^= x >> 15;
    u16 k = 0;
    switch (x % 6) { case 0: k = kKeyRight; break; case 1: k = kKeyLeft; break; case 2: k = kKeyUp; break;
                     case 3: k = kKeyDown; break; case 4: k = kKeyRight | kKeyUp; break; default: break; }
    if ((x >> 8) % 3 == 0) k |= kKeyA;
    if ((x >> 10) % 4 == 0) k |= kKeyB;
    if ((x >> 12) % 9 == 0) k |= kKeyR;
    if ((x >> 14) % 9 == 0) k |= kKeyL;
    if ((x >> 16) % 50 == 0 && f % 10 < 3) k |= kKeyStart;
    return k;
}

// Same scripted input as tests/state_test.cpp: boot, menus, then walk and jump.
u16 keys_for(long f) {
    using namespace knid::gba;
    if (g_random && f >= 1300) return random_keys(f);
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

std::vector<u8> read_file(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

bool g_bios_boot = false;  // --bios-boot: start in the BIOS intro, as the app does with a BIOS

std::unique_ptr<Gba> make(const std::vector<u8>& rom, const std::vector<u8>& bios) {
    auto g = std::make_unique<Gba>(rom, std::filesystem::path{});  // >500 KB: never on the stack
    if (!bios.empty()) {
        g->use_bios(bios);
        g->set_bios_boot(g_bios_boot);
    }
    g->reset();
    return g;
}

long first_diff(const std::vector<u8>& a, const std::vector<u8>& b) {
    if (a.size() != b.size()) return 0;
    for (size_t i = 0; i < a.size(); ++i)
        if (a[i] != b[i]) return long(i);
    return -1;
}

// Advances the candidate by one step (one compiled block runs several instructions) and the reference by the same number of instructions. Returns that number.
int step_pair(Gba& ref, Gba& cand) {
    int m = cand.step();
    if (m == 0) return ref.step();  // both idle-tick while halted (or the reference executes 1)
    int n = 0;
    while (n < m) {
        int s = ref.step();
        if (s == 0) break;  // reference halted early: the registers will show the difference
        n += s;
    }
    return n;
}

// Both machines are at the same state at the start of `frame`. Step them through that frame and
// report the first instruction after which they differ.
void localize(Gba& ref, Gba& cand, long frame) {
    std::vector<u8> base_ref = ref.save_state(), base_cand = cand.save_state();
    long insns = 0, window_start = 0;
    bool diverged = false;
    ref.set_keys(keys_for(frame));
    cand.set_keys(keys_for(frame));
    // Pass 1: registers every instruction, full state every kFullEvery.
    while (!ref.frame_done() || !cand.frame_done()) {
        if (ref.frame_done() != cand.frame_done()) { diverged = true; break; }
        int n = step_pair(ref, cand);
        insns += n;
        if (ref.cpu_regs() != cand.cpu_regs()) { diverged = true; break; }
        if (insns - window_start >= kFullEvery) {
            if (ref.save_state() != cand.save_state()) { diverged = true; break; }
            window_start = insns;
        }
    }
    if (!diverged && ref.save_state() != cand.save_state()) diverged = true;
    if (!diverged) {
        std::printf("  could not reproduce the difference by stepping (frame %ld)\n", frame);
        return;
    }
    // Pass 2: replay up to the window start, then compare the full state every instruction, with
    // compiled code returning after each instruction so the report names the exact one.
    ref.load_state(base_ref);
    cand.load_state(base_cand);
    cand.set_recomp_single_step(true);
    ref.set_keys(keys_for(frame));
    cand.set_keys(keys_for(frame));
    long done = 0;
    while (done < window_start) done += step_pair(ref, cand);
    for (;;) {
        Gba::CpuRegs before = ref.cpu_regs();
        done += step_pair(ref, cand);
        std::vector<u8> sa = ref.save_state(), sb = cand.save_state();
        long off = first_diff(sa, sb);
        if (off >= 0 || ref.cpu_regs() != cand.cpu_regs()) {
            if (off < 0) off = 0;
            std::printf("  first difference after instruction %ld of frame %ld (pc was %08X, %s)\n", done,
                        frame, before.pc, (before.cpsr & 0x20) ? "Thumb" : "ARM");
            std::printf("  first differing state field: %s\n", Gba::state_field_at(size_t(off)).c_str());
            std::printf("  reference: %s\n  candidate: %s\n", ref.debug_state().c_str(), cand.debug_state().c_str());
            return;
        }
        if (ref.frame_done() && cand.frame_done()) break;
    }
    std::printf("  difference not found in the narrowed window (frame %ld)\n", frame);
}

}  // namespace

int main(int argc, char** argv) {
    std::string rom_path, bios_path, state_path;
    long frames = 1800;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&]() -> std::string { return i + 1 < argc ? argv[++i] : ""; };
        if (a == "--rom") rom_path = next();
        else if (a == "--bios") bios_path = next();
        else if (a == "--state") state_path = next();
        else if (a == "--frames") frames = std::atol(next().c_str());
        else if (a == "--random") g_random = unsigned(std::atol(next().c_str()));
        else if (a == "--bios-boot") g_bios_boot = true;
        else {
            std::fprintf(stderr,
                         "usage: knid_lockstep [--rom game.gba] [--bios gba_bios.bin] [--state file] [--frames N] [--random seed] [--bios-boot]\n"
                         "Runs the reference interpreter and the candidate side by side and reports the\n"
                         "first difference. Exit 0 = identical, 1 = difference, 77 = ROM not available.\n");
            return 2;
        }
    }
    if (rom_path.empty()) {
        const char* env = std::getenv("KNID_ROM");
        rom_path = env && *env ? env : "";
    }
    auto loaded = knid::load_rom(rom_path);
    if (rom_path.empty() || !loaded.ok || !loaded.rom.hash_matches) {
        std::printf("skipped: ROM not available (pass --rom or set KNID_ROM)\n");
        return 77;
    }
    std::vector<u8> bios;
    if (!bios_path.empty()) {
        bios = read_file(bios_path);
        if (bios.size() != 0x4000) {
            std::printf("skipped: BIOS not available at %s\n", bios_path.c_str());
            return 77;
        }
    }
    auto ref = make(loaded.rom.data, bios);
    auto cand = make(loaded.rom.data, bios);
    ref->set_recomp(false);
    const bool compiled = cand->set_recomp(true);
    std::printf("candidate: %s\n", compiled ? "compiled code + interpreter" : "interpreter only (no compiled code in this build)");
    long start = 0;
    if (!state_path.empty()) {
        std::vector<u8> st = read_file(state_path);
        std::string err;
        if (!ref->load_state(st, &err) || !cand->load_state(st, &err)) {
            std::fprintf(stderr, "could not load %s: %s\n", state_path.c_str(), err.c_str());
            return 2;
        }
        start = 1300;  // gameplay part of the input script
    }
    std::vector<u8> last = ref->save_state();
    for (long f = start; f < start + frames; ++f) {
        ref->set_keys(keys_for(f));
        cand->set_keys(keys_for(f));
        ref->run_frame();
        cand->run_frame();
        std::vector<u8> sa = ref->save_state(), sb = cand->save_state();
        if (sa != sb) {
            long off = first_diff(sa, sb);
            std::printf("DIFFERENCE in frame %ld (%s)\n", f, Gba::state_field_at(size_t(off)).c_str());
            ref->load_state(last);
            cand->load_state(last);
            localize(*ref, *cand, f);
            return 1;
        }
        std::vector<knid::gba::s16> audio_a, audio_b;
        ref->take_audio(audio_a);
        cand->take_audio(audio_b);
        if (audio_a != audio_b) {
            std::printf("DIFFERENCE in the audio of frame %ld\n", f);
            return 1;
        }
        last = std::move(sa);
    }
    std::printf("identical for %ld frames%s\n", frames, bios.empty() ? "" : " (real BIOS)");
    if (compiled) {
        auto s = cand->recomp_stats();
        double total = double(s.compiled + s.interpreted);
        std::printf("candidate ran %.1f%% of instructions as compiled code (%llu compiled, %llu interpreted)\n",
                    total > 0 ? 100.0 * double(s.compiled) / total : 0.0, (unsigned long long)s.compiled,
                    (unsigned long long)s.interpreted);
    }
    return 0;
}
