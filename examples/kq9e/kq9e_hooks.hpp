#pragma once

#include <array>
#include <cstdint>

namespace kq9e {

struct GameAddressRange {
    uint32_t begin;
    uint32_t end;
    uint32_t stride;
    uint32_t len;
};

struct NetplayGameAddresses {
    uint32_t busy_flag;
    uint32_t group_id;
    uint32_t entity_pool_begin;
    uint32_t entity_pool_end;
    std::array<GameAddressRange, 6> mask_ranges;
    // These two debug-only addresses have no verified EU mapping; zero disables those reads.
    std::array<uint32_t, 2> rbdbg_swap_slots;
    uint32_t rbdbg_queue_end;
    uint32_t rbdbg_rng_counter;
    uint32_t rbdbg_frame;
    uint32_t rbdbg_input_base;
};

struct GameAddresses {
    uint32_t irq_table, irq_thread_switch;
    uint32_t link_frame, link_state, input_ring, pad_now, pad_trig;
    uint32_t guest_call_0, guest_call_1, guest_call_2, guest_call_3, copy8;
    uint32_t wm_step, wm_status, svc_wait, svc_crc;
    uint32_t arm7_irq_ie_if, arm7_irq_ie2_if2, arm7_irq_registers, arm7_irq_thread_switch;
    uint32_t ds_trace_frame;
    std::array<uint32_t, 16> unmapped_svc_wrappers;
    NetplayGameAddresses netplay;
};

inline constexpr GameAddresses make_usa_game_addresses() {
    GameAddresses a{};
    a.irq_table = 0x02FE0020;
    a.irq_thread_switch = 0x01FF8148;
    a.link_frame = 0x0212C518;
    a.link_state = 0x0212C988;
    a.input_ring = 0x02134C90;
    a.pad_now = 0x0212C564;
    a.pad_trig = 0x0212C56C;
    a.guest_call_0 = 0x020909A8;
    a.guest_call_1 = 0x0208DA2C;
    a.guest_call_2 = 0x0208DE34;
    a.guest_call_3 = 0x02092190;
    a.copy8 = 0x02015AC8;
    a.wm_step = 0x02020564;
    a.wm_status = 0x021CC860;
    a.svc_wait = 0x02004146;
    a.svc_crc = 0x020044AA;
    a.arm7_irq_ie_if = 0x037E4F84;
    a.arm7_irq_ie2_if2 = 0x037E4F48;
    a.arm7_irq_registers = 0x037FC4C8;
    a.arm7_irq_thread_switch = 0x037C3E90;
    a.ds_trace_frame = 0x027FFC3C;
    a.unmapped_svc_wrappers = {{
        0x0200406E, 0x020040D8, 0x020041A6, 0x02004224,
        0x020042A4, 0x02004302, 0x0200437A, 0x020043D4,
        0x0200443C, 0x020044FC, 0x02004558, 0x020045C6,
        0x02004640, 0x020046BC, 0x02004728, 0x02004798,
    }};
    a.netplay.busy_flag = 0x02FFFF96;  // fixed literal-pool slot below the EU insertion
    a.netplay.group_id = 0x00401345;
    a.netplay.entity_pool_begin = 0x0212F870;
    a.netplay.entity_pool_end = 0x02134870;
    a.netplay.mask_ranges = {{
        {0x0212F870u + 24u, 0x02134870u, 0x80u, 1u},
        {0x0216EF9Cu, 0x0216F000u, 0u, 0u},
        {0x0212CC90u, 0x0212CE90u, 0u, 0u},
        {0x02176218u, 0x021762D8u, 0u, 0u},
        {0x0212C818u, 0x0212C828u, 0u, 0u},
        {0x0212E4E0u, 0x0212E570u, 0u, 0u},
    }};
    a.netplay.rbdbg_swap_slots = {{0x0212E578u, 0x0212E608u}};
    a.netplay.rbdbg_queue_end = 0x0212CE90u;
    a.netplay.rbdbg_rng_counter = 0x021349C8u;
    a.netplay.rbdbg_frame = 0x0212C530u;
    a.netplay.rbdbg_input_base = 0x0212C7A8u;
    return a;
}

inline constexpr GameAddresses make_europe_game_addresses() {
    GameAddresses a = make_usa_game_addresses();
    // +0x20 RAM-layout delta, verified in the EU literal pools listed in docs/research/kq9e-eu-port.md.
    a.link_frame = 0x0212C538;
    a.link_state = 0x0212C9A8;
    a.input_ring = 0x02134CB0;
    a.pad_now = 0x0212C584;
    a.pad_trig = 0x0212C58C;
    a.guest_call_0 = 0x020909C8;
    a.guest_call_1 = 0x0208DA4C;
    a.guest_call_2 = 0x0208DE54;
    a.guest_call_3 = 0x020921B0;
    a.wm_status = 0x021CC880;  // diagnostic-only inferred address; see research note §55-68
    a.svc_wait = 0x020046B8;
    a.svc_crc = 0x0200457C;
    a.unmapped_svc_wrappers.fill(0);  // shuffled EU secure-area targets are deliberately unmapped
    a.netplay.group_id = 0x00800602;
    a.netplay.entity_pool_begin = 0x0212F890;
    a.netplay.entity_pool_end = 0x02134890;
    a.netplay.mask_ranges = {{
        {0x0212F890u + 24u, 0x02134890u, 0x80u, 1u},
        {0x0216EFBCu, 0x0216F020u, 0u, 0u},
        {0x0212CCB0u, 0x0212CEB0u, 0u, 0u},
        {0x02176238u, 0x021762F8u, 0u, 0u},
        {0x0212C838u, 0x0212C848u, 0u, 0u},
        {0x0212E500u, 0x0212E590u, 0u, 0u},
    }};
    a.netplay.rbdbg_swap_slots = {{0, 0}};  // no verified EU literals; suppress only this optional diagnostic
    // These debug-only reads have no independently verified EU literal mapping.
    a.netplay.rbdbg_queue_end = 0;
    a.netplay.rbdbg_rng_counter = 0;
    a.netplay.rbdbg_frame = 0;
    a.netplay.rbdbg_input_base = 0;
    return a;
}

inline constexpr GameAddresses kUsaGameAddresses = make_usa_game_addresses();
inline constexpr GameAddresses kEuropeGameAddresses = make_europe_game_addresses();

constexpr const GameAddresses& game_addresses_for_code(const char* game_code) {
    return game_code && game_code[0] == 'K' && game_code[1] == 'Q' &&
                   game_code[2] == '9' && game_code[3] == 'V'
               ? kEuropeGameAddresses
               : kUsaGameAddresses;
}

// The hook the game module asks for by name (null when this program lacks it).
void set_game_code(const char* game_code);
const GameAddresses& game_addresses();
void* find_hook(const char* name);

}  // namespace kq9e
