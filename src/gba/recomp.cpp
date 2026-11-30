// Lookup of recompiled code by pc (see recomp.h).
#include "recomp.h"

#include <array>
#include <memory>

namespace knid::gba {

namespace {
constexpr u32 kRomBase = 0x08000000;
constexpr u32 kPageBits = 12;
constexpr u32 kPages = 0x02000000 >> kPageBits;  // the 32 MiB ROM window

// One table per mode, split into 4 KiB pages allocated only where there is code.
struct Table {
    std::array<std::unique_ptr<Recomp::Block[]>, kPages> pages;
    void add(u32 addr, Recomp::Block b) {
        u32 off = addr - kRomBase;
        auto& page = pages[off >> kPageBits];
        if (!page) page = std::make_unique<Recomp::Block[]>((1u << kPageBits) / 2);
        page[(off & ((1u << kPageBits) - 1)) >> 1] = b;
    }
    Recomp::Block get(u32 addr) const {
        u32 off = addr - kRomBase;
        if (off >= 0x02000000) return nullptr;
        const auto& page = pages[off >> kPageBits];
        return page ? page[(off & ((1u << kPageBits) - 1)) >> 1] : nullptr;
    }
};

const std::array<Table, 2>& tables() {
    static const auto t = [] {
        auto out = std::make_unique<std::array<Table, 2>>();
        for (const Recomp::Entry& e : Recomp::entries())
            if (e.addr >= kRomBase && e.addr < kRomBase + 0x02000000) (*out)[e.thumb ? 1 : 0].add(e.addr, e.block);
        return out;
    }();
    return *t;
}
}  // namespace

u64 Recomp::hash(const std::vector<u8>& rom) {
    u64 h = 1469598103934665603ull;
    for (u8 b : rom) { h ^= b; h *= 1099511628211ull; }
    return h;
}

bool Recomp::matches(const std::vector<u8>& rom) {
    return rom_hash() != 0 && !entries().empty() && hash(rom) == rom_hash();
}

Recomp::Block Recomp::find(u32 pc, bool thumb) { return tables()[thumb ? 1 : 0].get(pc); }

}  // namespace knid::gba
