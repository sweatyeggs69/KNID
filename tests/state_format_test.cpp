// Save state format guard. Existing save states must keep loading, so the state layout is frozen:
// this test fails if a change alters the version, the layout fingerprint or the size of a state.
// The hybrid recompiler in particular must not add anything to the state (compiled code only
// ever stops at instruction boundaries, where the interpreter's state is complete). If the format
// really has to change, that needs a migration path for old states, not just new constants here.
// Runs on a blank machine: no ROM or game data needed.
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <vector>

#include "gba/gba.h"

namespace {
int failures = 0;
#define CHECK(c) do { if (!(c)) { std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

std::uint32_t u32_at(const std::vector<std::uint8_t>& v, size_t off) {
    std::uint32_t x = 0;
    std::memcpy(&x, v.data() + off, 4);
    return x;
}
}  // namespace

int main() {
    using namespace knid::gba;
    auto gba = std::make_unique<Gba>(std::vector<u8>(0x200), std::filesystem::path{});
    gba->reset();
    std::vector<u8> st = gba->save_state();
    std::printf("state: %zu bytes, version %u, fingerprint %08X\n", st.size(), u32_at(st, 8), u32_at(st, 12));
    CHECK(st.size() == 506643);
    CHECK(std::memcmp(st.data(), "KNIDGBAS", 8) == 0);
    CHECK(u32_at(st, 8) == 1);
    CHECK(u32_at(st, 12) == 0x77247C98u);
    // And it loads back into a fresh machine.
    auto other = std::make_unique<Gba>(std::vector<u8>(0x200), std::filesystem::path{});
    std::string err;
    CHECK(other->load_state(st, &err));
    CHECK(other->save_state() == st);
    return failures ? 1 : 0;
}
