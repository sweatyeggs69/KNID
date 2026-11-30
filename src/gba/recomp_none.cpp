// Builds without KNID_RECOMP: no compiled code, everything runs in the interpreter.
#include "recomp.h"

namespace knid::gba {
std::span<const Recomp::Entry> Recomp::entries() { return {}; }
u64 Recomp::rom_hash() { return 0; }
u32 Recomp::ram_blocks() { return 0; }
u64 Recomp::bios_hash(int) { return 0; }
}  // namespace knid::gba
