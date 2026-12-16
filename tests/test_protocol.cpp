// Round-trip test for protocol.hpp Writer/Reader primitives (no game data).
#include "protocol.hpp"
#include "region_compat.hpp"

#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

using namespace kq9e::net;

static int failures = 0;
#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) {                                                    \
            std::fprintf(stderr, "%s:%d: CHECK failed: %s\n", __FILE__, __LINE__, #cond); \
            failures++;                                                   \
        }                                                                 \
    } while (0)

int main() {
    const uint64_t usa = kq9e::net::region_compat_hash(0x0123456789ABCDEFULL, "KQ9E");
    const uint64_t eu = kq9e::net::region_compat_hash(0x0123456789ABCDEFULL, "KQ9V");
    CHECK(usa != eu);
    CHECK(kq9e::net::different_game_region(usa, eu));
    CHECK(!kq9e::net::different_game_region(usa, usa));
    CHECK((kq9e::net::region_compat_hash(0x1234, "KQ9V") >> 62) == 2);
    CHECK(!kq9e::net::different_game_region(
        kq9e::net::region_compat_hash(0x1234, "KQ9E"),
        kq9e::net::region_compat_hash(0x5678, "KQ9E")));
    CHECK(!kq9e::net::different_game_region(usa, usa));
    CHECK(!kq9e::net::different_game_region(usa, 0));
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

    // Finding #1 (kq9e_hooks): rollback replay can rewind cur_frame below the last
    // sampled frame. The old delay-increase workaround (reconsume) zeroed triggers on
    // that replay and dropped real button presses when delay was negotiated > 2.
    // Delay is latched/frozen per session now, so suppression must be warmup-only.
    {
        const auto suppress = [](int32_t frame) { return frame < 8; };
        CHECK(suppress(0));
        CHECK(suppress(7));
        CHECK(!suppress(8));
        CHECK(!suppress(100));
        CHECK(!suppress(100000));
    }

    // Finding #9: saturating elapsed arithmetic (no unsigned underflow).
    {
        CHECK(kq9e::net::elapsed_ms(5000, 1000) == 4000);
        CHECK(kq9e::net::elapsed_ms(1000, 1000) == 0);
        CHECK(kq9e::net::elapsed_ms(999, 1000) == 0); // clock went backwards
    }

    // Finding D: preserve prior roster during reconnect grace (reconstruction, not explicit leave).
    {
        const uint8_t prev = 0b00000111; // seats 0,1,2
        const uint8_t announced = 0b00000001; // relay restart: only self back
        CHECK(kq9e::net::reconcile_room_mask(announced, prev, true, 0) == 0b00000111);
        CHECK(kq9e::net::reconcile_room_mask(announced, prev, false, 0) == 0b00000001);
        // explicit leave is handled by leave() clearing state; grace only applies to reconnect.
        CHECK(kq9e::net::reconcile_room_mask(0b00000011, prev, true, 0) == 0b00000111);
    }

    // Finding E: direct path promotion requires confirmed round trip.
    {
        CHECK(kq9e::net::direct_path_confirmed(true, 30));
        CHECK(!kq9e::net::direct_path_confirmed(true, -1));
        CHECK(!kq9e::net::direct_path_confirmed(true, 5000));
        CHECK(!kq9e::net::direct_path_confirmed(false, 30));
    }

    // A: oldest unresolved prediction snapshot eviction/hold rule (ring=16).
    {
        // pred set 100 consumed at delay 2 => snapshot needed at k=102, ring 16
        CHECK(!kq9e::net::prediction_snapshot_evicted(100, 2, 110, 16));
        CHECK(!kq9e::net::prediction_snapshot_evicted(100, 2, 117, 16));
        CHECK(kq9e::net::prediction_snapshot_evicted(100, 2, 118, 16)); // next == k+16
        CHECK(kq9e::net::prediction_snapshot_evicted(100, 2, 200, 16));
        // hold before overwriting
        CHECK(!kq9e::net::must_hold_for_prediction(100, 2, 110, 16));
        CHECK(kq9e::net::must_hold_for_prediction(100, 2, 117, 16)); // next+1 >= k+16
        CHECK(kq9e::net::must_hold_for_prediction(100, 2, 118, 16));
        // oldest unresolved among table: {105 d2, 108 d2} => oldest is 105
        CHECK(kq9e::net::must_hold_for_prediction(105, 2, 122, 16));
        CHECK(!kq9e::net::must_hold_for_prediction(105, 2, 100, 16));
    }

    // B: accept correction when snapshot exists even if not guessing new predictions.
    {
        CHECK(kq9e::net::should_accept_correction(true, true));
        CHECK(!kq9e::net::should_accept_correction(true, false));
        CHECK(!kq9e::net::should_accept_correction(false, true));
        CHECK(!kq9e::net::should_accept_correction(false, false));
    }

    // C: reordered/stale revision guard (no wire field). Only accept when different from
    // current and different from last applied.
    {
        const uint8_t a[4] = {1,2,3,4};
        const uint8_t b[4] = {1,2,3,5};
        const uint8_t c[4] = {1,2,3,4};
        const uint8_t d[4] = {9,9,9,9};
        CHECK(kq9e::net::should_accept_revision(a, b, 4, nullptr, false)); // different
        CHECK(!kq9e::net::should_accept_revision(a, c, 4, nullptr, false)); // same as current
        CHECK(!kq9e::net::should_accept_revision(b, a, 4, a, true)); // equals last applied (stale reorder)
        CHECK(!kq9e::net::should_accept_revision(b, c, 4, a, true)); // equals last applied (stale reorder)
        CHECK(kq9e::net::should_accept_revision(b, d, 4, a, true)); // different from both current and last applied

        const uint32_t ah = kq9e::net::payload_hash(a, 4);
        CHECK(kq9e::net::should_accept_revision_hash(a, b, 4, 0, false));
        CHECK(!kq9e::net::should_accept_revision_hash(a, c, 4, 0, false));
        CHECK(!kq9e::net::should_accept_revision_hash(b, a, 4, ah, true)); // stale reorder by hash
        CHECK(kq9e::net::should_accept_revision_hash(b, d, 4, ah, true));
    }

    // B+C: pure on_remote_revision decision table.
    {
        using A = kq9e::net::RevisionAction;
        const uint32_t oldh = kq9e::net::payload_hash((const uint8_t*)"abcd", 4);
        const uint32_t newh = kq9e::net::payload_hash((const uint8_t*)"abce", 4);
        auto d1 = kq9e::net::on_remote_revision(true, false, newh, false, 0, true, true);
        CHECK(d1.action == A::IgnoreSame);
        auto d2 = kq9e::net::on_remote_revision(false, true, newh, false, 0, true, true);
        CHECK(d2.action == A::IgnoreTooOld);
        auto d3 = kq9e::net::on_remote_revision(false, false, oldh, true, oldh, true, true);
        CHECK(d3.action == A::IgnoreStaleReorder);
        auto d4 = kq9e::net::on_remote_revision(false, false, newh, true, oldh, true, true);
        CHECK(d4.action == A::Accept && d4.can_apply_correction);
        auto d5 = kq9e::net::on_remote_revision(false, false, newh, true, oldh, true, false);
        CHECK(d5.action == A::Accept && !d5.can_apply_correction); // B: accept but no snapshot => cannot correct
        auto d6 = kq9e::net::on_remote_revision(false, false, newh, false, 0, false, false);
        CHECK(d6.action == A::Accept && !d6.can_apply_correction);
    }

    if (failures) {
        std::fprintf(stderr, "%d failure(s)\n", failures);
        return 1;
    }
    std::puts("all tests passed");
    return 0;
}
