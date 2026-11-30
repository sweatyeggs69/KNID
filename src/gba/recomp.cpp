// Lookup of recompiled code by pc (see recomp.h).
#include "recomp.h"

#include <array>
#include <memory>

namespace knid::gba {

namespace {
constexpr u32 kPageBits = 12;
constexpr u32 kRomBase = 0x08000000, kRomSize = 0x02000000;  // the 32 MiB ROM window
constexpr u32 kIwramBase = 0x03000000, kIwramSize = 0x8000;  // IWRAM (not its mirrors)
constexpr u32 kBiosSize = 0x4000;

// One table per region and mode, split into 4 KiB pages allocated only where there is code.
template <u32 Base, u32 Size>
struct Table {
    std::array<std::unique_ptr<Recomp::Block[]>, (Size >> kPageBits)> pages;
    static bool in(u32 addr) { return addr - Base < Size; }
    void add(u32 addr, Recomp::Block b) {
        u32 off = addr - Base;
        auto& page = pages[off >> kPageBits];
        if (!page) page = std::make_unique<Recomp::Block[]>((1u << kPageBits) / 2);
        page[(off & ((1u << kPageBits) - 1)) >> 1] = b;
    }
    Recomp::Block get(u32 addr) const {
        u32 off = addr - Base;
        if (off >= Size) return nullptr;
        const auto& page = pages[off >> kPageBits];
        return page ? page[(off & ((1u << kPageBits) - 1)) >> 1] : nullptr;
    }
};

struct Tables {
    std::array<Table<kRomBase, kRomSize>, 2> rom;  // [thumb]
    std::array<Table<kIwramBase, kIwramSize>, 2> iwram;
    std::array<std::array<Table<0, kBiosSize>, 2>, 2> bios;  // [HLE, user's BIOS][thumb]
};

const Tables& tables() {
    static const auto t = [] {
        auto out = std::make_unique<Tables>();
        for (const Recomp::Entry& e : Recomp::entries()) {
            if (e.bios) out->bios[e.bios - 1][e.thumb ? 1 : 0].add(e.addr, e.block);
            else if (Table<kRomBase, kRomSize>::in(e.addr)) out->rom[e.thumb ? 1 : 0].add(e.addr, e.block);
            else if (Table<kIwramBase, kIwramSize>::in(e.addr)) out->iwram[e.thumb ? 1 : 0].add(e.addr, e.block);
        }
        return out;
    }();
    return *t;
}
}  // namespace

u64 Recomp::hash(std::span<const u8> data) {
    u64 h = 1469598103934665603ull;
    for (u8 b : data) { h ^= b; h *= 1099511628211ull; }
    return h;
}

bool Recomp::matches(const std::vector<u8>& rom) {
    return rom_hash() != 0 && !entries().empty() && hash(rom) == rom_hash();
}

// Batched timing: the interpreter calls tick() after every instruction. Between two events (timer
// overflow, HBlank, line end, sound sample: Gba::cycles_until_event) ticking only advances
// counters that nothing can see except through IO registers, and every IO access catches up first
// (Gba::recomp_sync). So cycles are summed and passed to tick() at the instruction that reaches
// the next event, which is where the interpreter would process it too.
bool Recomp::end(Gba& g, u32 next, u32 tflag) {
    if (!g.branched_) g.pc_ = next;
    g.recomp_pending_ += std::max<u32>(g.cycles_, 1);
    if (g.recomp_pending_ >= g.recomp_budget_) {
        const u32 c = g.recomp_pending_;
        g.recomp_pending_ = 0;
        g.tick(c);
        g.recomp_budget_ = g.cycles_until_event();
    }
    return g.branched_ || g.frame_done_ || g.halted_ || g.recomp_single_ || (g.cpsr_ & cpu_ops::kFlagT) != tflag ||
           irq(g);
}

Recomp::Block Recomp::find(Gba& g, u32 pc, bool thumb) {
    const Tables& t = tables();
    switch (pc >> 24) {
        case 0x00: {
            if (pc >= kBiosSize) return nullptr;
            // BIOS-region code was compiled from one BIOS image per mode; use it only if this
            // machine has exactly that image (checked once per BIOS change).
            const int kind = g.real_bios_ ? 2 : 1;
            if (g.recomp_bios_ok_ < 0) g.recomp_bios_ok_ = bios_hash(kind) != 0 && hash(g.bios_) == bios_hash(kind);
            return g.recomp_bios_ok_ ? t.bios[kind - 1][thumb ? 1 : 0].get(pc) : nullptr;
        }
        case 0x03: return t.iwram[thumb ? 1 : 0].get(pc);
        default: return t.rom[thumb ? 1 : 0].get(pc);
    }
}

}  // namespace knid::gba
