// Round-trip test for protocol.hpp Writer/Reader primitives (no game data).
#include "protocol.hpp"
#include "region_compat.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace fsr::net;

static int failures = 0;
#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                   \
        }                                                                 \
    } while (0)

int main() {
    const uint64_t usa = fsr::net::region_compat_hash(0x0123456789ABCDEFULL, "KQ9E");
    const uint64_t eu = fsr::net::region_compat_hash(0x0123456789ABCDEFULL, "KQ9V");
    const uint64_t usa_fr = fsr::net::region_compat_hash(0x0123456789ABCDEFULL, "KQ9E", 2);
    const uint64_t eu_fr = fsr::net::region_compat_hash(0x0123456789ABCDEFULL, "KQ9V", 2);
    CHECK(usa != eu);
    CHECK(fsr::net::different_game_region(usa, eu));
    CHECK(fsr::net::different_game_language(usa, usa_fr));
    CHECK(fsr::net::different_game_language(usa, eu_fr));
    CHECK(!fsr::net::different_game_language(usa_fr, eu_fr));
    CHECK(!fsr::net::different_game_language(usa, usa));
    CHECK(!fsr::net::different_game_region(usa, usa_fr));
    CHECK(!fsr::net::different_game_region(
        fsr::net::region_compat_hash(0x1234, "KQ9E", 5),
        fsr::net::region_compat_hash(0x5678, "KQ9E", 5)));
    CHECK((fsr::net::region_compat_hash(0x1234, "KQ9V") >> 62) == 2);
    CHECK(!fsr::net::different_game_region(
        fsr::net::region_compat_hash(0x1234, "KQ9E"),
        fsr::net::region_compat_hash(0x5678, "KQ9E")));
    CHECK(!fsr::net::different_game_region(usa, usa));
    CHECK(!fsr::net::different_game_region(usa, 0));
    // Encode a message using every Writer primitive, including the 64-bit mod hash.
    Writer w;
    w.u8(0xAB);
    w.u16(0x1234);
    w.u32(0x87654321u);
    const uint64_t mod_hash = 0x0123456789ABCDEFULL;
    w.u64(mod_hash);
    const uint8_t raw[4] = {0x10, 0x20, 0x30, 0x40};
    w.bytes(raw, 4);
    Endpoint ep{};
    ep.ip[0] = 10; ep.ip[1] = 0; ep.ip[2] = 0; ep.ip[3] = 1;
    ep.port = 27015;
    w.endpoint(ep);
    w.str("FourSwords", 16);

    const std::vector<uint8_t> original = w.b;

    // Read it back and assert every field.
    Reader r(original.data(), original.size());
    CHECK(r.u8() == 0xAB);
    CHECK(r.u16() == 0x1234);
    CHECK(r.u32() == 0x87654321u);
    CHECK(r.u64() == mod_hash);
    uint8_t out[4] = {};
    r.bytes(out, 4);
    CHECK(std::memcmp(out, raw, 4) == 0);
    Endpoint ep2 = r.endpoint();
    CHECK(ep2 == ep);
    std::string name = r.str(16);
    CHECK(name == "FourSwords");
    CHECK(r.remaining() == 0);
    CHECK(!r.bad);

    // Re-encoding the same fields must produce identical bytes.
    Writer w2;
    w2.u8(0xAB);
    w2.u16(0x1234);
    w2.u32(0x87654321u);
    w2.u64(mod_hash);
    w2.bytes(raw, 4);
    w2.endpoint(ep);
    w2.str("FourSwords", 16);
    CHECK(w2.b == original);

    // A truncated read must mark the reader bad rather than crash.
    Reader shortr(original.data(), 1);
    (void)shortr.u32();
    CHECK(shortr.bad);

    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::puts("all tests passed");
    return 0;
}
