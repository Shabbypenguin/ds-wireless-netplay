#include "online_ui.hpp"

#include <algorithm>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <fstream>
#include <vector>

#include <SDL3/SDL.h>
#include "imgui.h"
#include "netplay/wm_net.hpp"
#include "netplay/protocol.hpp"
#include "ui_theme.hpp"

namespace kq9e {

using net::NetClient;

namespace {
bool g_check_text_bounds = false;
int g_text_item_count = 0;
int g_text_outside_count = 0;
struct TextBoundRecord { ImVec2 min, max, content_min, content_max; };
std::vector<TextBoundRecord> g_text_bounds;
ImVec2 g_online_content_min, g_online_content_max;
ImVec2 g_online_window_size;

void log_modal_item_width(const char* label) {
    if (!std::getenv("KQ9E_UI_SCENE")) return;
    const ImVec2 sz = ImGui::GetItemRectSize();
    std::fprintf(stderr, "ui-modal-item: %s w=%.1f h=%.1f\n", label, sz.x, sz.y);
}

void record_text_item() {
    if (!g_check_text_bounds) return;
    ++g_text_item_count;
    const ImVec2 min = ImGui::GetItemRectMin();
    const ImVec2 max = ImGui::GetItemRectMax();
    ImVec2 content_min = g_online_content_min;
    ImVec2 content_max = g_online_content_max;
    if (ImGui::GetWindowSize().x < g_online_window_size.x - 60.f * ui_scale()) {
        const ImVec2 pos = ImGui::GetWindowPos(), size = ImGui::GetWindowSize();
        const ImVec2 padding = ImGui::GetStyle().WindowPadding;
        content_min = ImVec2(std::floor(pos.x + padding.x), std::floor(pos.y + padding.y));
        content_max = ImVec2(std::ceil(pos.x + size.x - padding.x), std::ceil(pos.y + size.y - padding.y));
    }
    const bool outside = min.x < content_min.x || min.y < content_min.y ||
                         max.x > content_max.x || max.y > content_max.y;
    g_text_bounds.push_back({min, max, content_min, content_max});
    if (outside)
        ++g_text_outside_count;
}

void checked_text(const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    ImGui::TextV(fmt, args);
    va_end(args);
    record_text_item();
}
void checked_text_disabled(const char* fmt, ...) {
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    va_list args;
    va_start(args, fmt);
    ImGui::TextV(fmt, args);
    va_end(args);
    ImGui::PopStyleColor();
    record_text_item();
}
void checked_text_colored(const ImVec4& color, const char* fmt, ...) {
    ImGui::PushStyleColor(ImGuiCol_Text, color);
    va_list args;
    va_start(args, fmt);
    ImGui::TextV(fmt, args);
    va_end(args);
    ImGui::PopStyleColor();
    record_text_item();
}
void checked_text_wrapped(const char* fmt, ...) {
    ImGui::PushTextWrapPos(0.f);
    va_list args;
    va_start(args, fmt);
    ImGui::TextV(fmt, args);
    va_end(args);
    ImGui::PopTextWrapPos();
    record_text_item();
}
void checked_text_unformatted(const char* text, const char* text_end = nullptr) {
    ImGui::TextUnformatted(text, text_end);
    record_text_item();
}

void copy_to(char* dst, size_t n, const std::string& s) {
    if (!n) return;
    const std::string safe = kq9e::truncate_utf8(s, n - 1);
    std::memcpy(dst, safe.data(), safe.size());
    dst[safe.size()] = '\0';
}
std::string relay_label(const Settings::Relay& r) {
    return (r.name.empty() ? r.host : r.name) + "  (" + r.host + ":" + std::to_string(r.port) + ")";
}
struct SeatRow {
    int seat = 0;
    std::string name;
    int ping = -1;
    int away = 0;
    int direct_rtt = 0;
    bool local = false;
    bool host = false;
    bool direct = false;
    bool mismatch = false;
};
int draw_seat_table(const std::vector<SeatRow>& rows, bool local_is_host) {
    const float em = ImGui::GetFontSize();
    const float ui = ui_scale();
    int kick_seat = -1;
    if (!ImGui::BeginTable("seats", 5, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH))
        return kick_seat;
    const float cell_pad = ImGui::GetStyle().CellPadding.x * 2.f;
    ImGui::TableSetupColumn("#", ImGuiTableColumnFlags_WidthFixed, em * 2.f - cell_pad);
    ImGui::TableSetupColumn("Player", ImGuiTableColumnFlags_WidthStretch, 1.f);
    ImGui::TableSetupColumn("Ping", ImGuiTableColumnFlags_WidthFixed, em * 5.f - cell_pad);
    ImGui::TableSetupColumn("Link", ImGuiTableColumnFlags_WidthFixed, em * 5.f - cell_pad);
    ImGui::TableSetupColumn("Host", ImGuiTableColumnFlags_WidthFixed, em * 6.f - cell_pad);
    ImGui::PushFont(font_heading_small());
    ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(.89f, .76f, .39f, 1));
    ImGui::TableHeadersRow();
    ImGui::PopStyleColor();
    ImGui::PopFont();
    for (const SeatRow& row : rows) {
        ImGui::PushID(row.seat);
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        static const ImU32 seat_cols[4] = {
            IM_COL32(0x38, 0xA8, 0x56, 255), IM_COL32(0xCF, 0x44, 0x3C, 255),
            IM_COL32(0x3C, 0x78, 0xD0, 255), IM_COL32(0x8C, 0x52, 0xC4, 255)};
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 p = ImGui::GetCursorScreenPos();
        const float r = 5.f * ui;
        draw_gem(dl, ImVec2(p.x + r, p.y + 14.f * ui), r, seat_cols[row.seat & 3]);
        ImGui::Dummy(ImVec2(r * 2.f + 4.f, ImGui::GetTextLineHeight()));
        ImGui::SameLine();
        checked_text("%d", row.seat + 1);

        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        const std::string name = row.name.empty() ? "Player" : row.name;
        const std::string full = name + (row.local ? " (you)" : "");
        const float avail = ImGui::GetContentRegionAvail().x;
        if (ImGui::CalcTextSize(full.c_str()).x <= avail) {
            checked_text_unformatted(name.c_str());
            if (row.local) {
                ImGui::SameLine(0.f, 4.f * ui);
                checked_text_disabled("(you)");
            }
            if (row.mismatch && ImGui::IsItemHovered())
                ImGui::SetTooltip("%s [mod mismatch]", full.c_str());
        } else {
            std::string shortened = full;
            while (!shortened.empty() && ImGui::CalcTextSize((shortened + "...").c_str()).x > avail)
                shortened = kq9e::truncate_utf8(shortened, shortened.size() - 1);
            shortened += "...";
            checked_text_unformatted(shortened.c_str());
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("%s%s", full.c_str(), row.mismatch ? " [mod mismatch]" : "");
        }

        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        if (row.away > 0) {
            checked_text_colored(ImVec4(1, .6f, .4f, 1), "away");
        } else if (row.ping >= 0) {
            if (std::getenv("KQ9E_UI_SCENE")) {
                static bool logged_ping_font = false;
                if (!logged_ping_font) {
                    logged_ping_font = true;
                    std::fprintf(stderr, "ui-font-heights: body=%.1f mono=%.1f mono_small=%.1f\n",
                                 ImGui::GetFontSize(), font_mono()->FontSize, font_mono_small()->FontSize);
                }
            }
            ImGui::PushFont(font_mono());
            checked_text("%d ms", row.ping);
            ImGui::PopFont();
        } else {
            checked_text_disabled("...");
        }
        if (ImGui::IsItemHovered()) ImGui::SetTooltip("Round trip to the relay.");

        ImGui::TableNextColumn();
        ImGui::AlignTextToFramePadding();
        if (row.local) {
            checked_text_disabled("—");
        } else if (row.direct) {
            checked_text_colored(ImVec4(.5f, .9f, .6f, 1), "direct");
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Direct path round trip: %d ms.", row.direct_rtt);
        } else {
            checked_text_disabled("relay");
            if (ImGui::IsItemHovered())
                ImGui::SetTooltip("Packets to this player go through the relay.");
        }

        ImGui::TableNextColumn();
        if (row.host) {
            checked_text_disabled("Host");
        } else if (local_is_host && !row.local && danger_button("Remove")) {
            kick_seat = row.seat;
        }
        ImGui::PopID();
    }
    ImGui::EndTable();
    return kick_seat;
}
bool begin_themed_modal(const char* id, const char* title, bool manual_backdrop = false) {
    const float ui = ui_scale();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float margin = 24.f * ui;
    const float max_w = std::max(100.f * ui, vp->Size.x - margin);
    const float w = std::clamp(293.f * ui, 100.f * ui, max_w);
    // Fixed width (clamped to viewport) + auto height: prevents AlwaysAutoResize
    // from collapsing to the label width when inputs use SetNextItemWidth(-1).
    ImGui::SetNextWindowSizeConstraints(ImVec2(w, 0.f), ImVec2(w, FLT_MAX));
    ImGui::SetNextWindowSize(ImVec2(w, 0.f), ImGuiCond_Appearing);
    ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(14.f * ui, 14.f * ui));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0xE0 / 255.f, 0xC0 / 255.f, 0x68 / 255.f, 1.f));
    ImGui::PushStyleColor(ImGuiCol_ModalWindowDimBg,
                          manual_backdrop ? ImVec4(.031f, .039f, .055f, 0.f)
                                          : ImVec4(.031f, .039f, .055f, .62f));
    if (!ImGui::BeginPopupModal(id, nullptr, ImGuiWindowFlags_NoTitleBar |
                                             ImGuiWindowFlags_AlwaysAutoResize |
                                             ImGuiWindowFlags_NoResize)) {
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar();
        return false;
    }
    const ImVec2 p = ImGui::GetWindowPos(), s = ImGui::GetWindowSize();
    ImDrawList* dl = ImGui::GetWindowDrawList();
    if (manual_backdrop) {
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        dl->PushClipRect(vp->Pos, ImVec2(vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y), false);
        dl->AddRectFilled(vp->Pos, ImVec2(vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y),
                          IM_COL32(0x08, 0x0A, 0x0E, 184));
        dl->AddRectFilled(p, ImVec2(p.x + s.x, p.y + s.y), ImGui::GetColorU32(ImGuiCol_PopupBg));
        dl->AddRect(p, ImVec2(p.x + s.x, p.y + s.y),
                    IM_COL32(0xE0, 0xC0, 0x68, 255), 0.f, 0, ui);
        dl->PopClipRect();
    }
    const float title_h = 34.f * ui;
    dl->AddRectFilled(p, ImVec2(p.x + s.x, p.y + title_h), IM_COL32(0x1E, 0x25, 0x33, 255));
    draw_gem(dl, ImVec2(p.x + 15.f * ui, p.y + title_h * .5f), 5.f * ui, IM_COL32(0x38, 0xA8, 0x56, 255));
    dl->AddText(font_title(), font_title()->FontSize, ImVec2(p.x + 27.f * ui, p.y + (title_h - font_title()->FontSize) * .5f),
                IM_COL32(0xE0, 0xC0, 0x68, 255), title);
    ImGui::SetCursorPosY(title_h + 6.f * ui);
    draw_four_colour_rule(dl, ImVec2(p.x, p.y + title_h), s.x, 2.f * ui);
    draw_corner_brackets(dl, p, ImVec2(p.x + s.x, p.y + s.y));
    return true;
}
void end_themed_modal() {
    ImGui::EndPopup();
    ImGui::PopStyleColor(2);
    ImGui::PopStyleVar();
}
}  // namespace

void OnlineWindow::dev_scene(const char* scene) {
    if (!scene || std::strncmp(scene, "online-", 7) != 0) return;
    std::string s = scene;
    if (s.size() > 7 && s.compare(s.size() - 7, 7, "-narrow") == 0) s.erase(s.size() - 7);
    dev_scene_ = s;
    open = true;
    const bool real_seat_scene = dev_scene_ == "online-real-1p" || dev_scene_ == "online-real-3p";
    if (!name_loaded_) {
        copy_to(name_buf_, sizeof name_buf_, "Shabby");
        settings_.player_name = name_buf_;
        name_loaded_ = true;
    }
    if (settings_.relays.empty()) settings_.relays = Settings().relays;
    if (!real_seat_scene && !net::client().is_open() && !settings_.relays.empty()) {
        settings_.relay_index = 0;
        use_relay(0);
    }
    if (dev_scene_ == "online-create-room-dialog") want_create_ = true;
    if (dev_scene_ == "online-password-dialog") { want_password_ = true; join_room_ = "Death Mountain 100%"; }
    if (dev_scene_ == "online-relay-dialog") { want_relay_ = true; editing_relay_ = 0; }
}

void OnlineWindow::use_relay(int index) {
    if (settings_.relays.empty()) return;
    index = std::clamp(index, 0, int(settings_.relays.size()) - 1);
    const Settings::Relay& r = settings_.relays[size_t(index)];
    NetClient& c = net::client();
    if (settings_.relay_index != index) {
        settings_.relay_index = index;
        save_();
    }
    const std::string key = r.host + ":" + std::to_string(r.port);
    if (c.is_open() && c.relay() == key) {
        if (tracked_relay_ != key) {
            tracked_relay_ = key;
            relay_open_ms_ = net::now_ms();
            relay_rooms_ms_at_open_ = c.rooms_time_ms();
            last_logged_rooms_ms_ = relay_rooms_ms_at_open_;
            net::log_always("relay selected -> %s %s (existing socket)\n", r.name.c_str(), key.c_str());
        }
        return;
    }
    if (!c.is_open() && relay_open_failed_ && attempted_relay_ == key) return;
    attempted_relay_ = key;
    relay_open_failed_ = false;
    const bool opened = c.open(r.host, r.port);
    tracked_relay_ = key;
    relay_open_ms_ = net::now_ms();
    relay_rooms_ms_at_open_ = c.rooms_time_ms();
    last_logged_rooms_ms_ = relay_rooms_ms_at_open_;
    if (!opened) notify_("Relay: " + c.error());
    relay_open_failed_ = !c.is_open();
    net::log_always("relay -> %s %s:%u %s%s\n", r.name.c_str(), r.host.c_str(), unsigned(r.port),
                    opened ? "socket opened" : "open failed", opened ? "" : (": " + c.error()).c_str());
    clear_selected_room();
    last_list_ms_ = 0;
}

OnlineSnapshot OnlineWindow::snapshot() const {
    OnlineSnapshot out{};
    out.relays.reserve(settings_.relays.size());
    for (const auto& r : settings_.relays) out.relays.push_back({r.name, r.host, r.port});
    out.relay_index = settings_.relay_index;
    if (!settings_.relays.empty()) {
        const auto& r = settings_.relays[size_t(std::clamp(settings_.relay_index, 0, int(settings_.relays.size()) - 1))];
        out.relay_name = r.name;
        out.relay_addr = r.host + ":" + std::to_string(r.port);
    }
    const NetClient& c = net::client();
    out.relay_ok = c.is_open();
    out.relay_failed = relay_open_failed_;
    const uint64_t rooms_ms = c.rooms_time_ms();
    out.relay_heard = rooms_ms > relay_rooms_ms_at_open_ && rooms_ms >= relay_open_ms_;
    out.relay_silent_ms = c.silent_ms();
    out.relay_error = c.error();
    out.relay_ping_ms = -1;
    if (out.relay_heard && rooms_ms != last_logged_rooms_ms_) {
        net::log_always("rooms reply %zu rooms from %s\n", c.rooms().size(), tracked_relay_.c_str());
        last_logged_rooms_ms_ = rooms_ms;
    }
    out.rooms.reserve(c.rooms().size());
    for (const auto& r : c.rooms())
        out.rooms.push_back({r.name, r.host, r.players, 4, r.locked, r.status == net::kRoomPlaying});
    out.notice = !notice_.empty() ? notice_ : c.error();
    out.in_room = c.joined() || c.reconnecting();
    out.room_name = c.room();
    out.is_host = c.seat() == c.host_seat();
    out.group_started = net::group_active();
    out.delay_frames = net::group_delay();
    out.rollback_on = net::rollback_active();
    if (out.in_room) for (int s = 0; s < 4; ++s) if (c.seat_mask() & (1u << s))
        out.seats.push_back({s, c.seat_name(s), c.seat_ping(s), s == c.host_seat(), s == c.seat(), c.direct(s) ? 2 : 1});
    for (const auto& l : net::chat_lines()) out.chat.push_back({l.system ? l.text : l.who + ": " + l.text, l.system ? 0 : 1});
    return out;
}

bool OnlineWindow::select_relay(int index) {
    if (index < 0 || index >= int(settings_.relays.size())) return false;
    use_relay(index);
    return true;
}

bool OnlineWindow::add_relay(const std::string& name, const std::string& host, int port) {
    return save_relay(-1, name, host, port);
}

bool OnlineWindow::save_relay(int edit_index, const std::string& name, const std::string& host, int port) {
    if (host.empty() || port < 1 || port > 65535 || edit_index < -1 ||
        (edit_index >= 0 && edit_index >= int(settings_.relays.size()))) return false;
    Settings::Relay r{name, host, uint16_t(port)};
    if (edit_index >= 0) settings_.relays[size_t(edit_index)] = r;
    else { settings_.relays.push_back(r); edit_index = int(settings_.relays.size()) - 1; }
    save_();
    net::client().close();
    use_relay(edit_index);
    return true;
}

bool OnlineWindow::remove_relay(int index) {
    if (index < 0 || index >= int(settings_.relays.size()) || settings_.relays.size() <= 1) return false;
    settings_.relays.erase(settings_.relays.begin() + index);
    settings_.relay_index = 0;
    save_();
    net::client().close();
    use_relay(0);
    return true;
}

void OnlineWindow::join_room(int index) {
    const auto& rooms = net::client().rooms();
    if (index < 0 || index >= int(rooms.size()) || net::offline_wireless_active() || rooms[size_t(index)].players >= 4) return;
    selected_room_ = index;
    selected_room_name_ = rooms[size_t(index)].name;
    selected_room_host_ = rooms[size_t(index)].host;
    join_room_ = rooms[size_t(index)].name;
    if (rooms[size_t(index)].locked) want_password_ = true;
    else net::client().join(join_room_, net::player_name(), "", false);
}

void OnlineWindow::prepare_password_room(int index) {
    const auto& rooms = net::client().rooms();
    if (index < 0 || index >= int(rooms.size()) || !rooms[size_t(index)].locked) return;
    selected_room_ = index;
    selected_room_name_ = rooms[size_t(index)].name;
    selected_room_host_ = rooms[size_t(index)].host;
    join_room_ = rooms[size_t(index)].name;
}

void OnlineWindow::join_room_password(const std::string& password) {
    if (!join_room_.empty()) net::client().join(join_room_, net::player_name(), password, false);
}
void OnlineWindow::create_room(const std::string& name, const std::string& password) {
    if (!name.empty()) net::client().join(name, net::player_name(), password, true);
}
void OnlineWindow::leave_room() { net::client().leave(); }
void OnlineWindow::send_chat(const std::string& text) { if (net::client().joined() && !text.empty()) net::send_chat(text); }
void OnlineWindow::refresh_rooms() {
    if (settings_.relays.empty()) return;
    if (!net::client().is_open() && relay_open_failed_) {
        attempted_relay_.clear();
        relay_open_failed_ = false;
    }
    use_relay(settings_.relay_index);
    NetClient& c = net::client();
    if (!c.is_open()) return;
    c.request_rooms();
    last_list_ms_ = net::now_ms();
    if (net::net_log_enabled())
        net::log_always("rooms request (%llu) relay=%s\n",
                        static_cast<unsigned long long>(++room_request_count_), tracked_relay_.c_str());
}
void OnlineWindow::tick_browser() {
    if (settings_.relays.empty()) return;
    use_relay(settings_.relay_index);
    const uint64_t now = net::now_ms();
    if (net::client().is_open() && (last_list_ms_ == 0 || now - last_list_ms_ >= 2000))
        refresh_rooms();
}

void OnlineWindow::clear_selected_room() {
    selected_room_ = -1;
    selected_room_name_.clear();
    selected_room_host_.clear();
}

void OnlineWindow::menu_items() {
    NetClient& c = net::client();
    if (ImGui::MenuItem("Online play...", nullptr, open)) {
        open = !open;
        if (open) opened_ms_ = net::now_ms();
    }
    if (c.joined() || c.reconnecting()) {
        checked_text_disabled("In room \"%s\" (%d players)", c.room().c_str(), __builtin_popcount(c.seat_mask()));
        if (ImGui::MenuItem("Leave room")) {
            if (net::group_active()) want_leave_ = open = true;
            else c.leave();
        }
    }
}

void OnlineWindow::tick() {
    if (open) net::ui_tick();
    if (!name_loaded_) {
        name_loaded_ = true;
        net::set_player_name(settings_.player_name);
        copy_to(name_buf_, sizeof name_buf_, settings_.player_name);
    }
    const std::string e = net::last_event();
    if (!e.empty()) {
        notify_(e);
        net::add_chat_notice(e);
    }
    room_notices();
    // New chat lines: shown in the window when it is open, else as a message at the bottom.
    const auto& lines = net::chat_lines();
    if (net::chat_unread() > 0) {
        if (!open)
            for (size_t i = lines.size() - std::min<size_t>(lines.size(), size_t(net::chat_unread())); i < lines.size(); i++)
                if (!lines[i].system) notify_(lines[i].who + ": " + lines[i].text);
        net::chat_mark_read();
        chat_scroll_ = true;
    }
}

// "<name> joined / left the room" in the chat, from the relay's seat list.
void OnlineWindow::room_notices() {
    NetClient& c = net::client();
    const bool in_room = c.joined();
    // Removed by the room host (or refused on rejoin): say so in the chat too.
    if (c.room_state() == NetClient::RoomState::Refused && last_in_room_ && c.error() != last_error_) {
        last_error_ = c.error();
        net::add_chat_notice(c.error());
        notify_(c.error());
    }
    if (c.room_state() != NetClient::RoomState::Refused) last_error_.clear();
    if (!in_room) {
        if (last_in_room_ && !c.reconnecting()) last_mask_ = 0;
        last_in_room_ = c.reconnecting() && last_in_room_;
        return;
    }
    const uint8_t m = c.seat_mask();
    if (!last_in_room_) {
        net::add_chat_notice("You joined \"" + c.room() + "\".");
        last_in_room_ = true;
        last_mask_ = m;
        for (int s = 0; s < 4; s++) last_names_[s] = c.seat_name(s);
        net::chat_mark_read();
        return;
    }
    for (int s = 0; s < 4; s++) {
        const int away = (m & (1u << s)) ? c.seat_away(s) : 0;
        if (s != c.seat()) {
            const std::string who = c.seat_name(s).empty() ? "A player" : c.seat_name(s);
            if (away > 0 && last_away_[s] == 0) net::add_chat_notice(who + "'s connection dropped. Waiting for them...");
            if (away == 0 && last_away_[s] > 0 && (m & (1u << s))) net::add_chat_notice(who + " is back.");
        }
        last_away_[s] = away;
    }
    for (int s = 0; s < 4; s++) {
        const bool was = last_mask_ & (1u << s), is = m & (1u << s);
        if (is && !was) net::add_chat_notice((c.seat_name(s).empty() ? "A player" : c.seat_name(s)) + " joined the room.");
        if (was && !is) net::add_chat_notice((last_names_[s].empty() ? "A player" : last_names_[s]) + " left the room.");
        if (is) last_names_[s] = c.seat_name(s);
    }
    last_mask_ = m;
}

void OnlineWindow::draw_overlay() {
    draw_hold();
    if (net::hold_info().kind == net::HoldKind::Away || net::hold_info().kind == net::HoldKind::SelfLost) return;
    const std::string w = net::wait_status();
    if (w.empty()) return;
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + 8), ImGuiCond_Always, ImVec2(0.5f, 0.f));
    ImGui::SetNextWindowBgAlpha(0.85f);
    ImGui::Begin("##netwait", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoInputs |
                                           ImGuiWindowFlags_NoFocusOnAppearing | ImGuiWindowFlags_NoNav);
    checked_text_colored(ImVec4(1.f, 0.85f, 0.4f, 1.f), "%s", w.c_str());
    ImGui::End();
}

void OnlineWindow::draw() {
    if (dev_scene_.empty()) {
        if (const char* scene = std::getenv("KQ9E_UI_SCENE")) dev_scene(scene);
    }
    if (!open) return;
    net::ui_tick();
    const char* shot_path = std::getenv("KQ9E_UI_SHOT");
    const bool check_text = shot_path && std::getenv("KQ9E_UI_SCENE") &&
                            std::strncmp(std::getenv("KQ9E_UI_SCENE"), "online-", 7) == 0;
    if (check_text) {
        g_text_item_count = 0;
        g_text_outside_count = 0;
        g_text_bounds.clear();
        g_check_text_bounds = true;
    }
    const float em = ImGui::GetFontSize();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    const float ui = ui_scale();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x - 8.f * ui, vp->WorkPos.y + 8.f * ui), ImGuiCond_FirstUseEver, ImVec2(1.f, 0.f));
    const float window_width = std::min(416.f * ui, vp->Size.x - 24.f * ui);
    ImGui::SetNextWindowSize(ImVec2(window_width, 695.f * ui), ImGuiCond_FirstUseEver);
    // No keyboard navigation inside: the game's keys must not press its buttons (text boxes still take typing).
    if (!begin_themed_window("Online play###online", "ONLINE PLAY", &open, ImVec2(window_width, 695.f * ui),
                             ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoNavInputs | ImGuiWindowFlags_NoTitleBar,
                             ("Protocol " + std::to_string(net::kProtocol)).c_str())) {
        return;
    }
    window_pos_ = ImGui::GetWindowPos();
    window_size_ = ImGui::GetWindowSize();
    g_online_window_size = window_size_;
    const ImVec2 padding = ImGui::GetStyle().WindowPadding;
    g_online_content_min = ImVec2(std::floor(window_pos_.x + padding.x), std::floor(window_pos_.y + padding.y));
    g_online_content_max = ImVec2(std::ceil(window_pos_.x + window_size_.x - padding.x),
                                  std::ceil(window_pos_.y + window_size_.y - padding.y));
    begin_section("Identity & Relay Server");
        // Your name
        ImGui::AlignTextToFramePadding();
        checked_text_unformatted("Your name");
        ImGui::SameLine(em * 6);
        ImGui::SetNextItemWidth(-FLT_MIN);
        if (ImGui::InputTextWithHint("##name", "Player", name_buf_, sizeof name_buf_)) {
            settings_.player_name = name_buf_;
            net::set_player_name(settings_.player_name);
            save_();
        }
        draw_relays();
    end_section();

    ImGui::Spacing();

    const bool real_seat_scene = dev_scene_ == "online-real-1p" || dev_scene_ == "online-real-3p";
    const bool in_room = net::client().joined() || net::client().reconnecting() ||
                         dev_scene_ == "online-in-room" || dev_scene_ == "online-connection-lost" || real_seat_scene;
    if (in_room) {
        if (dev_scene_ == "online-connection-lost" || net::client().reconnecting()) {
            const float ui = ui_scale();
            ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0x26 / 255.f, 0x15 / 255.f, 0x18 / 255.f, 1.f));
            ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0xCF / 255.f, 0x44 / 255.f, 0x3C / 255.f, 1.f));
            if (ImGui::BeginChild("##connlost", ImVec2(0, 30.f * ui), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar)) {
                ImGui::AlignTextToFramePadding();
                checked_text_colored(ImVec4(0xF2 / 255.f, 0x73 / 255.f, 0x73 / 255.f, 1.f), "Lost the relay: reconnecting...");
                const char* tag = "UDP :27400";
                ImGui::PushFont(font_mono());
                const float tw = ImGui::CalcTextSize(tag).x;
                ImGui::PopFont();
                ImGui::SameLine(ImGui::GetWindowWidth() - tw - ImGui::GetStyle().WindowPadding.x * 2.f);
                ImGui::PushFont(font_mono());
                checked_text_disabled("%s", tag);
                ImGui::PopFont();
            }
            ImGui::EndChild();
            ImGui::PopStyleColor(2);
            ImGui::Spacing();
        }
        ImGui::BeginChild("##room-panel", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY);
        draw_room();
        ImGui::EndChild();
        ImGui::Spacing();
        begin_section("Room Chat", true);
        draw_chat();
        end_section();
    } else {
        begin_section("Rooms on This Relay");
        draw_browser();
        end_section();
    }
    end_themed_window();
    draw_popups();
    draw_hold();
    if (check_text) {
        g_check_text_bounds = false;
        std::ofstream log(std::string(shot_path) + ".layout.txt");
        log << "scene=" << std::getenv("KQ9E_UI_SCENE") << " text_items=" << g_text_item_count
            << " text_outside_content=" << g_text_outside_count << "\n";
        for (const auto& r : g_text_bounds) {
            if (r.min.x < r.content_min.x || r.min.y < r.content_min.y ||
                r.max.x > r.content_max.x || r.max.y > r.content_max.y)
                log << "outside=(" << r.min.x << "," << r.min.y << ")-(" << r.max.x << "," << r.max.y
                    << ") content=(" << r.content_min.x << "," << r.content_min.y << ")-("
                    << r.content_max.x << "," << r.content_max.y << ")\n";
        }
    }
}

void OnlineWindow::draw_relays() {
    const float em = ImGui::GetFontSize();
    if (settings_.relays.empty()) settings_.relays = Settings().relays;
    const int idx = std::clamp(settings_.relay_index, 0, int(settings_.relays.size()) - 1);
    NetClient& c = net::client();
    const bool in_room = (c.room_state() != NetClient::RoomState::None && c.room_state() != NetClient::RoomState::Refused) ||
                         dev_scene_ == "online-in-room" || dev_scene_ == "online-connection-lost" ||
                         dev_scene_ == "online-real-1p" || dev_scene_ == "online-real-3p";
    ImGui::AlignTextToFramePadding();
    checked_text_unformatted("Relay");
    ImGui::SameLine(em * 6);
    ImGui::BeginDisabled(in_room);
    const float spacing = ImGui::GetStyle().ItemSpacing.x;
    const float add_width = ImGui::CalcTextSize("Add").x + ImGui::GetStyle().FramePadding.x * 2.f;
    const float edit_width = ImGui::CalcTextSize("Edit").x + ImGui::GetStyle().FramePadding.x * 2.f;
    ImGui::SetNextItemWidth(ImGui::GetContentRegionAvail().x - add_width - edit_width - spacing * 2.f);
    std::string relay_preview = relay_label(settings_.relays[size_t(idx)]);
    {
        const float combo_w = ImGui::GetContentRegionAvail().x - add_width - edit_width - spacing * 2.f;
        const float arrow_w = ImGui::GetFrameHeight();
        while (!relay_preview.empty() && ImGui::CalcTextSize(relay_preview.c_str()).x > combo_w - arrow_w - 8.f * ui_scale())
            relay_preview = kq9e::truncate_utf8(relay_preview, relay_preview.size() - 1);
        if (relay_preview != relay_label(settings_.relays[size_t(idx)])) relay_preview += "...";
    }
    if (ImGui::BeginCombo("##relay", relay_preview.c_str())) {
        for (int i = 0; i < int(settings_.relays.size()); i++) {
            const std::string label = relay_label(settings_.relays[size_t(i)]);
            ImGui::PushID(i);
            if (ImGui::Selectable("##relay-choice", i == idx)) use_relay(i);
            const ImVec2 item_min = ImGui::GetItemRectMin();
            ImGui::GetWindowDrawList()->PushClipRect(item_min, ImGui::GetItemRectMax(), true);
            ImGui::GetWindowDrawList()->AddText(ImVec2(item_min.x + 4.f, item_min.y + ImGui::GetStyle().FramePadding.y),
                                                ImGui::GetColorU32(ImGuiCol_Text), label.c_str());
            ImGui::GetWindowDrawList()->PopClipRect();
            if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", label.c_str());
            ImGui::PopID();
        }
        ImGui::EndCombo();
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Add")) {
        editing_relay_ = -1;
        relay_name_[0] = relay_host_[0] = 0;
        relay_port_ = 27400;
        want_relay_ = true;
    }
    ImGui::SameLine();
    if (ImGui::SmallButton("Edit")) {
        editing_relay_ = idx;
        const auto& r = settings_.relays[size_t(idx)];
        copy_to(relay_name_, sizeof relay_name_, r.name);
        copy_to(relay_host_, sizeof relay_host_, r.host);
        relay_port_ = r.port;
        want_relay_ = true;
    }
    ImGui::EndDisabled();
    const Settings::Relay& relay = settings_.relays[size_t(idx)];
    const std::string relay_key = relay.host + ":" + std::to_string(relay.port);
    if (dev_scene_.empty() && !c.is_open() && !in_room && attempted_relay_ != relay_key)
        use_relay(idx);
    if (dev_scene_.empty() && relay_open_failed_) {
        checked_text_colored(ImVec4(1.f, .55f, .4f, 1.f), "Relay resolution/connection failed.");
        ImGui::SameLine();
        if (ImGui::SmallButton("Retry relay")) {
            attempted_relay_.clear();
            use_relay(idx);
        }
    }
}

void OnlineWindow::draw_browser() {
    const float em = ImGui::GetFontSize();
    NetClient& c = net::client();
    if (dev_scene_ == "online-connecting") {
        checked_text("Joining \"Chambers Run\"...");
        ImGui::Button("Cancel");
        return;
    }
    if (dev_scene_.rfind("online-", 0) == 0) {
        checked_text_disabled("Rooms on this relay (double-click a room or select and click Join):");
        if (ImGui::BeginTable("dev-rooms", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY, ImVec2(0, em * 11))) {
            ImGui::TableSetupColumn("Room", ImGuiTableColumnFlags_WidthStretch, 2.4f);
            ImGui::TableSetupColumn("Host", ImGuiTableColumnFlags_WidthStretch, 1.4f);
            ImGui::TableSetupColumn("Players", ImGuiTableColumnFlags_WidthFixed, em * 5.0f);
            ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthStretch, 1.6f);
            ImGui::TableHeadersRow();
            const char* rooms[] = {"Chambers Run", "Death Mountain 100%", "Realm of Memories"};
            const char* hosts[] = {"Shabby", "VaatiSlayer", "ZeldaDSi"};
            const char* statuses[] = {"Open", "Locked", "Open, playing"};
            for (int i = 0; i < 3; ++i) {
                ImGui::TableNextRow(); ImGui::TableNextColumn();
                {
                    const float avail = ImGui::GetContentRegionAvail().x;
                    std::string r = rooms[i];
                    if (ImGui::CalcTextSize(r.c_str()).x > avail) {
                        while (!r.empty() && ImGui::CalcTextSize((r + "...").c_str()).x > avail)
                            r = kq9e::truncate_utf8(r, r.size() - 1);
                        r += "...";
                    }
                    ImGui::Selectable(r.c_str(), i == 0, ImGuiSelectableFlags_SpanAllColumns);
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", rooms[i]);
                }
                ImGui::TableNextColumn(); checked_text_unformatted(hosts[i]);
                ImGui::TableNextColumn(); ImGui::PushFont(font_mono()); checked_text("%d/4", i == 2 ? 4 : i == 1 ? 2 : 3); ImGui::PopFont();
                ImGui::TableNextColumn();
                {
                    const float avail = ImGui::GetContentRegionAvail().x;
                    std::string st = statuses[i];
                    if (ImGui::CalcTextSize(st.c_str()).x > avail) {
                        while (!st.empty() && ImGui::CalcTextSize((st + "...").c_str()).x > avail)
                            st = kq9e::truncate_utf8(st, st.size() - 1);
                        st += "...";
                    }
                    checked_text_disabled("%s", st.c_str());
                    if (ImGui::IsItemHovered()) ImGui::SetTooltip("%s", statuses[i]);
                }
            }
            ImGui::EndTable();
        }
        primary_button("Join"); ImGui::SameLine(); ImGui::Button("Create room...");
        ImGui::Spacing();
        checked_text_wrapped("Everyone in a room plays together: join a room here first, then use the game's own multiplayer menu (Create a group / Join a group).");
        return;
    }
    const uint64_t t = net::now_ms();
    if (c.is_open() && t - last_list_ms_ > 3000) refresh_rooms();
    if (c.room_state() == NetClient::RoomState::Joining) {
        checked_text("Joining \"%s\"...", c.room().c_str());
        if (ImGui::Button("Cancel")) c.leave();
        return;
    }
    if (c.room_state() == NetClient::RoomState::Refused) {
        ImGui::PushTextWrapPos(0);
        checked_text_colored(ImVec4(1, 0.5f, 0.4f, 1), "%s", c.error().c_str());
        ImGui::PopTextWrapPos();
    }

    const auto& rooms = c.rooms();
    if (selected_room_ >= 0) {
        const auto found = std::find_if(rooms.begin(), rooms.end(), [&](const net::RoomInfo& room) {
            return room.name == selected_room_name_ && room.host == selected_room_host_;
        });
        if (found == rooms.end()) clear_selected_room();
        else selected_room_ = int(found - rooms.begin());
    }
    const bool heard = c.rooms_time_ms() != 0 && t - c.rooms_time_ms() < 10000;
    checked_text_disabled("%s", !c.is_open() ? "Relay not set." : !heard ? (t - opened_ms_ > 4000 ? "No answer from the relay." : "Asking the relay...")
                              : rooms.empty() ? "No rooms yet: create one."
                                              : "Rooms on this relay:");
    if (ImGui::BeginTable("rooms", 4, ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH | ImGuiTableFlags_ScrollY,
                          ImVec2(0, em * 11))) {
        ImGui::TableSetupColumn("Room", ImGuiTableColumnFlags_WidthStretch, 2.4f);
        ImGui::TableSetupColumn("Host", ImGuiTableColumnFlags_WidthStretch, 1.4f);
        ImGui::TableSetupColumn("Players", ImGuiTableColumnFlags_WidthFixed, em * 5.0f);
        ImGui::TableSetupColumn("Status", ImGuiTableColumnFlags_WidthStretch, 1.6f);
        ImGui::PushFont(font_heading_small());
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(.89f,.76f,.39f,1));
        ImGui::TableHeadersRow();
        ImGui::PopStyleColor(); ImGui::PopFont();
        for (int i = 0; i < int(rooms.size()); i++) {
            const net::RoomInfo& r = rooms[size_t(i)];
            ImGui::TableNextRow();
            ImGui::TableNextColumn();
            ImGui::PushID(i);
            if (ImGui::Selectable("##room", selected_room_ == i,
                                  ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick)) {
                selected_room_ = i;
                selected_room_name_ = r.name;
                selected_room_host_ = r.host;
                if (ImGui::IsMouseDoubleClicked(0) && r.players < 4 && !net::offline_wireless_active()) {
                    join_room_ = r.name;
                    if (r.locked) want_password_ = true;
                    else c.join(r.name, net::player_name(), "", false);
                }
            }
            const ImVec2 room_min = ImGui::GetItemRectMin();
            const ImVec2 room_max = ImGui::GetItemRectMax();
            ImGui::GetWindowDrawList()->PushClipRect(room_min, room_max, true);
            std::string room_label = r.name;
            const float room_width = std::max(0.f, room_max.x - room_min.x - 8.f);
            while (!room_label.empty() && ImGui::CalcTextSize(room_label.c_str()).x > room_width)
                room_label = kq9e::truncate_utf8(room_label, room_label.size() - 1);
            ImGui::GetWindowDrawList()->AddText(ImVec2(room_min.x + 4.f, room_min.y + ImGui::GetStyle().FramePadding.y),
                                               ImGui::GetColorU32(ImGuiCol_Text), room_label.c_str());
            ImGui::GetWindowDrawList()->PopClipRect();
            ImGui::PopID();
            ImGui::TableNextColumn();
            checked_text_unformatted(r.host.c_str());
            ImGui::TableNextColumn();
            checked_text("%d/4", r.players);
            ImGui::TableNextColumn();
            checked_text_colored(r.locked ? ImVec4(.89f,.76f,.39f,1) : ImVec4(.49f,.82f,.57f,1),
                               "%s%s", r.locked ? "Locked" : "Open", r.status == kq9e::net::kRoomPlaying ? ", playing" : "");
        }
        ImGui::EndTable();
    }
    const bool busy = net::offline_wireless_active();
    ImGui::BeginDisabled(busy || !c.is_open());
    const bool can_join = selected_room_ >= 0 && selected_room_ < int(rooms.size()) && rooms[size_t(selected_room_)].players < 4;
    ImGui::BeginDisabled(!can_join);
    if (primary_button("Join")) {
        const auto& r = rooms[size_t(selected_room_)];
        join_room_ = r.name;
        if (r.locked) want_password_ = true;
        else c.join(r.name, net::player_name(), "", false);
    }
    ImGui::EndDisabled();
    ImGui::SameLine();
    if (ImGui::Button("Create room...")) {
        copy_to(room_name_, sizeof room_name_, net::player_name() + "'s room");
        password_[0] = 0;
        want_create_ = true;
    }
    ImGui::SameLine();
    if (selected_room_ >= 0 && selected_room_ < int(rooms.size())) {
        const auto& selected = rooms[size_t(selected_room_)];
        checked_text_disabled("Selected: %s (%s)", selected.name.c_str(), selected.locked ? "Locked" : "Open");
    }
    ImGui::EndDisabled();
    ImGui::Spacing();
    ImGui::PushTextWrapPos(0);
    if (busy)
        checked_text_colored(ImVec4(1, 0.8f, 0.4f, 1), "The game's local wireless is on. Back out of the game's multiplayer "
                                                     "menu to join a room.");
    ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyle().Colors[ImGuiCol_TextDisabled]);
    checked_text_wrapped("Everyone in a room plays together: join a room here first, then use the game's own "
                       "multiplayer menu (Create a group / Join a group).");
    ImGui::PopStyleColor();
    ImGui::PopTextWrapPos();
}

void OnlineWindow::draw_room() {
    NetClient& c = net::client();
    if (dev_scene_ == "online-in-room" || dev_scene_ == "online-connection-lost") {
        const float leave_w = ImGui::CalcTextSize("Leave room").x + ImGui::GetStyle().FramePadding.x * 2.f;
        ImGui::SetCursorPosX(ImGui::GetCursorPosX());
        ImGui::PushFont(font_heading());
        checked_text_colored(ImVec4(0.89f, 0.76f, 0.39f, 1), "Room \"Chambers Run\"");
        ImGui::PopFont();
        ImGui::SameLine();
        ImGui::PushFont(font_mono()); checked_text_disabled("(3/4 players)"); ImGui::PopFont();
        ImGui::SameLine(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - leave_w);
        danger_button("Leave room");
        checked_text_disabled("Mods: %s", net::local_mod_summary().c_str());
        const std::vector<SeatRow> rows = {
            {0, "Shabby", 18, 0, 0, true, true, false, false},
            {1, "Vatti", 34, 0, 0, false, false, false, false},
            {2, "Maple", 22, 0, 0, false, false, true, false},
        };
        draw_seat_table(rows, true);
        ImGui::Separator();
        checked_text("Group playing: 3 players, input delay 2 frames (33 ms)");
        checked_text_wrapped("Rollback: your buttons respond at once, the others' are guessed until they arrive.");
        return;
    }
    if (c.reconnecting())
        checked_text_colored(ImVec4(1, 0.7f, 0.4f, 1), "Lost the relay: reconnecting...");
    const bool real_fixture = dev_scene_ == "online-real-1p" || dev_scene_ == "online-real-3p";
    checked_text("Room \"%s\"", real_fixture ? "Shabby's room" : c.room().c_str());
    ImGui::SameLine();
    if (danger_button("Leave room")) {
        if (net::group_active()) want_leave_ = true;
        else c.leave();
    }
    // [MODS] Show active mod status and warn immediately if any peer in the room has mismatched mods.
    checked_text_disabled("Mods: %s", net::local_mod_summary().c_str());
    if (net::any_mod_mismatch()) {
        ImGui::PushTextWrapPos(0);
        checked_text_colored(ImVec4(1.0f, 0.55f, 0.35f, 1.0f),
                           "Mod mismatch: players whose mods differ cannot join the same group.");
        ImGui::PopTextWrapPos();
    }
    std::vector<SeatRow> rows;
    bool i_host = true;
    if (real_fixture) {
        if (dev_scene_ == "online-real-1p") {
            rows.push_back({0, "Shabby", 40, 0, 0, true, true, false, false});
        } else {
            rows.push_back({0, "Shabby", 40, 0, 0, true, true, false, false});
            rows.push_back({1, "Vatti", 34, 0, 0, false, false, false, false});
            rows.push_back({2, "Maple", 22, 0, 22, false, false, true, false});
        }
    } else {
        i_host = c.seat() == c.host_seat();
        for (int s = 0; s < 4; s++) {
            if (!(c.seat_mask() & (1u << s))) continue;
            const bool mod_mismatch = (s != c.seat() && net::peer_mod_known(s) && !net::peer_mod_match(s));
            rows.push_back({s, c.seat_name(s), c.seat_ping(s), c.seat_away(s), c.direct_rtt(s),
                            s == c.seat(), s == c.host_seat(), c.direct(s), mod_mismatch});
        }
    }
    const int kicked = draw_seat_table(rows, i_host);
    if (kicked >= 0 && !real_fixture) {
        kick_seat_ = kicked;
        kick_name_ = c.seat_name(kicked);
        ImGui::OpenPopup("Remove player?");
    }
    if (i_host && !real_fixture) {
        const ImVec2 mid(window_pos_.x + window_size_.x * 0.5f, window_pos_.y + window_size_.y * 0.5f);
        ImGui::SetNextWindowPos(mid, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0xE0 / 255.f, 0xC0 / 255.f, 0x68 / 255.f, 1.f));
        if (begin_themed_modal("Remove player?", "Remove player?")) {
            ImGui::PushTextWrapPos(0);
            checked_text_wrapped("Remove %s from the room?", kick_name_.c_str());
            checked_text_wrapped("They cannot come back to this room for 30 minutes.");
            if (net::group_active()) checked_text_wrapped("The group playing now ends.");
            ImGui::PopTextWrapPos();
            if (ImGui::Button("Remove")) {
                net::client().kick(kick_seat_);
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
            {
                ImDrawList* dl = ImGui::GetWindowDrawList();
                ImVec2 wpos = ImGui::GetWindowPos();
                ImVec2 wsz = ImGui::GetWindowSize();
                float title_h = ImGui::GetFrameHeight();
                kq9e::draw_four_colour_rule(dl, ImVec2(wpos.x, wpos.y + title_h), wsz.x, 2.f);
                kq9e::draw_corner_brackets(dl, wpos, ImVec2(wpos.x + wsz.x, wpos.y + wsz.y));
            }
            end_themed_modal();
        }
        ImGui::PopStyleColor();
    }
    ImGui::Spacing();
    ImGui::PushTextWrapPos(0);
    const bool playing = net::group_delay() > 0;
    if (playing) {
        checked_text("Group playing: %d players, input delay %d frames (%d ms)", net::group_players(),
                    net::group_delay(), net::group_delay() * 1000 / 60);
    } else {
        const int d = net::auto_delay();
        checked_text("Input delay for a new group: %d frames (%d ms)", d, d * 1000 / 60);
    }
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip("Set automatically from everyone's ping when the group is made. Each button press takes\n"
                          "this long to show up, for everyone alike; if the network gets slower than this, the game\n"
                          "slows down rather than breaking.");
    if (playing && net::rollback_active()) {
        checked_text_wrapped("Rollback: your buttons respond at once, the others' are guessed until they arrive.");
    } else if (!playing && net::rollback_for_new_group()) {
        checked_text_disabled("Rollback for a new group: every player here has it.");
    } else if (net::rollback_too_slow()) {
        checked_text_disabled("Rollback is off: this PC could not keep up with it.");
    }
    if (!playing)
        checked_text_disabled("Start the game's multiplayer: one player chooses Create a group, the others Join a group.");
    ImGui::PopTextWrapPos();
}

void OnlineWindow::draw_chat() {
    const float em = ImGui::GetFontSize();
    if (dev_scene_ == "online-in-room" || dev_scene_ == "online-connection-lost") {
        const float input_h = ImGui::GetFrameHeightWithSpacing();
        const float chat_h = std::max(0.f, ImGui::GetContentRegionAvail().y - input_h);
        ImGui::BeginChild("dev-chat", ImVec2(0, chat_h), ImGuiChildFlags_Borders, ImGuiWindowFlags_NoScrollbar);
        checked_text_disabled("You joined \"Chambers Run\".");
        checked_text_disabled("Vatti joined the room.");
        checked_text_disabled("Maple joined the room.");
        const char* speakers[] = {"Shabby", "Vatti", "Maple"};
        const char* messages[] = {"Welcome! Everyone on the v0.5.2 build?", "Clean save ready. Chambers first.", "Right warp pad set now!"};
        const ImVec4 colors[] = {ImVec4(.46f,.85f,.56f,1), ImVec4(.95f,.52f,.49f,1), ImVec4(.55f,.76f,1,1)};
        for (int i = 0; i < 3; ++i) { checked_text_colored(colors[i], "%s:", speakers[i]); ImGui::SameLine(); checked_text_wrapped("%s", messages[i]); }
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(.95f,.45f,.45f,1));
        checked_text_wrapped("Connection to the relay lost. Reconnecting...");
        ImGui::PopStyleColor();
        ImGui::EndChild();
        ImGui::SetNextItemWidth(-ImGui::GetFontSize() * 4);
        ImGui::InputTextWithHint("##chat", "Say something", chat_buf_, sizeof chat_buf_);
        ImGui::SameLine();
        primary_button("Send");
        return;
    }
    const auto& lines = net::chat_lines();
    const float input_h = ImGui::GetFrameHeightWithSpacing();
    if (ImGui::BeginChild("chat", ImVec2(0, -input_h), ImGuiChildFlags_None)) {
        ImGui::PushTextWrapPos(0);
        for (const auto& l : lines) {
            if (l.system) checked_text_disabled("%s", l.text.c_str());
            else {
                NetClient& c = net::client();
                int seat = -1;
                for (int s = 0; s < 4; s++) if (c.seat_name(s) == l.who) { seat = s; break; }
                ImVec4 col(0.55f, 0.85f, 1.f, 1.f);
                if (seat >= 0) {
                    static const ImVec4 seat_cols[4] = { ImVec4(0x75 / 255.f, 0xD9 / 255.f, 0x8E / 255.f, 1.f),
                                                         ImVec4(0xF2 / 255.f, 0x84 / 255.f, 0x7E / 255.f, 1.f),
                                                         ImVec4(0x8C / 255.f, 0xC2 / 255.f, 0xFF / 255.f, 1.f),
                                                         ImVec4(0xC4 / 255.f, 0x97 / 255.f, 0xF2 / 255.f, 1.f) };
                    col = seat_cols[seat];
                }
                checked_text_colored(col, "%s:", l.who.c_str());
                ImGui::SameLine();
                checked_text_unformatted(l.text.c_str());
            }
        }
        ImGui::PopTextWrapPos();
        if (chat_scroll_ || lines.size() != chat_seen_) ImGui::SetScrollHereY(1.f);
        chat_scroll_ = false;
        chat_seen_ = lines.size();
    }
    ImGui::EndChild();
    if (chat_refocus_) {
        ImGui::SetKeyboardFocusHere();
        chat_refocus_ = false;
    }
    ImGui::SetNextItemWidth(-em * 4);
    const bool enter = ImGui::InputTextWithHint("##chat", "Say something", chat_buf_, sizeof chat_buf_,
                                                ImGuiInputTextFlags_EnterReturnsTrue);
    ImGui::SameLine();
    const bool joined = net::client().joined();
    ImGui::BeginDisabled(!joined || chat_buf_[0] == 0);
    const bool send = primary_button("Send");
    ImGui::EndDisabled();
    if ((enter || send) && joined && chat_buf_[0]) {
        net::send_chat(chat_buf_);
        chat_buf_[0] = 0;
        chat_refocus_ = enter;  // keep typing after Enter
    }
}

// A player dropped (or this console lost the relay): the game is held; a countdown and "Return to lobby".
void OnlineWindow::draw_hold() {
    if (dev_scene_ == "online-connection-lost") {
        const float ui = ui_scale();
        const ImGuiViewport* vp = ImGui::GetMainViewport();
        const ImVec2 centre = open && window_size_.x > 0.f
            ? ImVec2((vp->WorkPos.x + window_pos_.x) * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f)
            : ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.5f);
        ImGui::SetNextWindowPos(centre, ImGuiCond_Always, ImVec2(0.5f, 0.5f));
        ImGui::SetNextWindowSizeConstraints(ImVec2(302.f * ui, 0.f), ImVec2(302.f * ui, FLT_MAX));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 1.f * ui);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.f * ui, 7.f * ui));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0xCF / 255.f, 0x44 / 255.f, 0x3C / 255.f, 1.f));
        ImGui::PushStyleColor(ImGuiCol_WindowBg, ImVec4(0x12 / 255.f, 0x16 / 255.f, 0x1F / 255.f, 1.f));
        ImGui::SetNextWindowBgAlpha(1.f);
        ImGui::Begin("##dev-hold", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoSavedSettings);
        // red gem + heading
        {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            ImVec2 p = ImGui::GetCursorScreenPos();
            kq9e::draw_gem(dl, ImVec2(p.x + 6.f * ui, p.y + 8.f * ui), 6.f * ui, IM_COL32(0xCF, 0x44, 0x3C, 255));
        }
        ImGui::SameLine();
        ImGui::PushFont(font_heading());
        ImGui::PushStyleColor(ImGuiCol_Text, ImVec4(0xF2 / 255.f, 0x73 / 255.f, 0x73 / 255.f, 1.f));
        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 24.f);
        checked_text_unformatted("CONNECTION TO THE RELAY LOST.");
        checked_text_unformatted("RECONNECTING...");
        ImGui::PopTextWrapPos();
        ImGui::PopStyleColor();
        ImGui::PopFont();
        ImGui::PushTextWrapPos(0);
        checked_text_unformatted("The game is paused for everyone until this console is back.");
        ImGui::PopTextWrapPos();
        // boxed countdown row
        ImGui::PushStyleColor(ImGuiCol_ChildBg, ImVec4(0x12 / 255.f, 0x16 / 255.f, 0x1F / 255.f, 1.f));
        ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0x4A / 255.f, 0x41 / 255.f, 0x2A / 255.f, 1.f));
        if (ImGui::BeginChild("##cd", ImVec2(0, 0), ImGuiChildFlags_Borders | ImGuiChildFlags_AutoResizeY)) {
            ImGui::PushFont(font_mono());
            checked_text_colored(ImVec4(0xE0 / 255.f, 0xC0 / 255.f, 0x68 / 255.f, 1.f), "0:48");
            ImGui::PopFont();
            ImGui::SameLine();
            checked_text_disabled("then the group ends");
        }
        ImGui::EndChild();
        ImGui::PopStyleColor(2);
        danger_button("Return to lobby"); ImGui::SameLine(); checked_text_disabled("or hold Start (1.5s)");
        {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            ImVec2 wpos = ImGui::GetWindowPos();
            ImVec2 wsz = ImGui::GetWindowSize();
            const ImU32 red = IM_COL32(0xCF, 0x44, 0x3C, 255);
            const float arm = 8.f * ui, line = 1.f * ui;
            const float inset = 2.f * ui;
            const ImVec2 tl(wpos.x + inset, wpos.y + inset);
            const ImVec2 tr(wpos.x + wsz.x - inset, wpos.y + inset);
            const ImVec2 bl(wpos.x + inset, wpos.y + wsz.y - inset);
            const ImVec2 br(wpos.x + wsz.x - inset, wpos.y + wsz.y - inset);
            dl->AddLine(tl, ImVec2(tl.x + arm, tl.y), red, line);
            dl->AddLine(tl, ImVec2(tl.x, tl.y + arm), red, line);
            dl->AddLine(tr, ImVec2(tr.x - arm, tr.y), red, line);
            dl->AddLine(tr, ImVec2(tr.x, tr.y + arm), red, line);
            dl->AddLine(bl, ImVec2(bl.x + arm, bl.y), red, line);
            dl->AddLine(bl, ImVec2(bl.x, bl.y - arm), red, line);
            dl->AddLine(br, ImVec2(br.x - arm, br.y), red, line);
            dl->AddLine(br, ImVec2(br.x, br.y - arm), red, line);
        }
        ImGui::End();
        ImGui::PopStyleColor(2);
        ImGui::PopStyleVar(2);
        return;
    }

    const net::HoldInfo h = net::hold_info();
    if (h.kind != net::HoldKind::Away && h.kind != net::HoldKind::SelfLost) return;
    const float em = ImGui::GetFontSize();
    const ImGuiViewport* vp = ImGui::GetMainViewport();
    ImGui::SetNextWindowPos(ImVec2(vp->WorkPos.x + vp->WorkSize.x * 0.5f, vp->WorkPos.y + vp->WorkSize.y * 0.4f),
                            ImGuiCond_Always, ImVec2(0.5f, 0.5f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0xCF / 255.f, 0x44 / 255.f, 0x3C / 255.f, 1.f));
    ImGui::SetNextWindowBgAlpha(0.92f);
    ImGui::Begin("##hold", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                        ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoMove |
                                        ImGuiWindowFlags_NoNavInputs | ImGuiWindowFlags_NoFocusOnAppearing);
    ImGui::PushTextWrapPos(em * 22);
    if (h.kind == net::HoldKind::Away) {
        checked_text("Waiting for %s...", h.who.c_str());
        checked_text_disabled("Their connection dropped. The game is paused for everyone until they are back.");
    } else {
        checked_text_colored(ImVec4(0xF2 / 255.f, 0x84 / 255.f, 0x7E / 255.f, 1.f), "Connection to the relay lost. Reconnecting...");
        checked_text_disabled("The game is paused for everyone until this console is back.");
    }
    ImGui::PopTextWrapPos();
    checked_text("%d:%02d", h.seconds_left / 60, h.seconds_left % 60);
    ImGui::SameLine();
    checked_text_disabled("then the group ends");
    if (ImGui::Button("Return to lobby")) net::return_to_lobby();
    ImGui::SameLine();
    if (hold_progress > 0)
        ImGui::ProgressBar(hold_progress, ImVec2(em * 6, 0), "");
    else
        checked_text_disabled("or hold Start");
    if (ImGui::IsItemHovered())
        ImGui::SetTooltip(h.kind == net::HoldKind::Away ? "Stop waiting: the game's session ends for everyone (you stay in the room)."
                                                       : "Stop waiting: the game's session ends on this console.");
    {
        ImDrawList* dl = ImGui::GetWindowDrawList();
        ImVec2 wpos = ImGui::GetWindowPos();
        ImVec2 wsz = ImGui::GetWindowSize();
        kq9e::draw_corner_brackets(dl, wpos, ImVec2(wpos.x + wsz.x, wpos.y + wsz.y));
    }
    ImGui::End();
    ImGui::PopStyleColor();
}

void OnlineWindow::draw_popups() {
    NetClient& c = net::client();
    const float em = ImGui::GetFontSize();
    if (dev_scene_ == "online-create-room-dialog") { copy_to(room_name_, sizeof room_name_, "Shabby's room"); }
    if (dev_scene_ == "online-relay-dialog" && !settings_.relays.empty()) {
        const auto& r = settings_.relays.front();
        copy_to(relay_name_, sizeof relay_name_, r.name);
        copy_to(relay_host_, sizeof relay_host_, r.host);
        relay_port_ = r.port;
    }
    if (want_create_) {
        ImGui::OpenPopup("Create room");
        want_create_ = false;
    }
    if (want_password_) {
        ImGui::OpenPopup("Room password");
        want_password_ = false;
        password_[0] = 0;
    }
    if (want_relay_) {
        ImGui::OpenPopup("Relay");
        want_relay_ = false;
    }
    if (want_leave_) {
        ImGui::OpenPopup("Leave room?");
        want_leave_ = false;
    }
    const ImVec2 mid(window_pos_.x + window_size_.x * 0.5f, window_pos_.y + window_size_.y * 0.5f);
    const bool dev_modal = dev_scene_ == "online-create-room-dialog" || dev_scene_ == "online-password-dialog" ||
                           dev_scene_ == "online-relay-dialog";
    ImGui::SetNextWindowPos(mid, dev_modal ? ImGuiCond_Always : ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0xE0 / 255.f, 0xC0 / 255.f, 0x68 / 255.f, 1.f));
    if (begin_themed_modal("Create room", "Create room", dev_modal)) {
        ImGui::AlignTextToFramePadding(); checked_text_unformatted("Room name");
        ImGui::SameLine(96.f * ui_scale()); ImGui::SetNextItemWidth(-1);
        ImGui::InputText("##room-name", room_name_, sizeof room_name_);
        log_modal_item_width("CreateRoom.RoomName");
        ImGui::AlignTextToFramePadding(); checked_text_unformatted("Password");
        ImGui::SameLine(96.f * ui_scale()); ImGui::SetNextItemWidth(-1);
        ImGui::InputTextWithHint("##room-password", "none (open room)", password_, sizeof password_, ImGuiInputTextFlags_Password);
        log_modal_item_width("CreateRoom.Password");
        ImGui::PushTextWrapPos(0);
        checked_text_disabled("Up to 4 players. Same build and matching mods required.");
        ImGui::PopTextWrapPos();
        const float button_gap = ImGui::GetStyle().ItemSpacing.x;
        const float buttons_w = ImGui::CalcTextSize("Create").x + ImGui::GetStyle().FramePadding.x * 2.f +
                                button_gap + ImGui::CalcTextSize("Cancel").x + ImGui::GetStyle().FramePadding.x * 2.f;
        ImGui::SetCursorPosX(ImGui::GetWindowWidth() - ImGui::GetStyle().WindowPadding.x - buttons_w);
        ImGui::BeginDisabled(room_name_[0] == 0);
        if (primary_button("Create")) {
            c.join(room_name_, net::player_name(), password_, true);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            ImVec2 wpos = ImGui::GetWindowPos();
            ImVec2 wsz = ImGui::GetWindowSize();
            kq9e::draw_corner_brackets(dl, wpos, ImVec2(wpos.x + wsz.x, wpos.y + wsz.y));
        }
        end_themed_modal();
    }
    ImGui::PopStyleColor();
    ImGui::SetNextWindowPos(mid, dev_modal ? ImGuiCond_Always : ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0xE0 / 255.f, 0xC0 / 255.f, 0x68 / 255.f, 1.f));
    if (begin_themed_modal("Room password", "Room password", dev_modal)) {
        ImGui::PushTextWrapPos(0);
        checked_text_wrapped("\"%s\" is locked.", join_room_.c_str());
        ImGui::PopTextWrapPos();
        ImGui::AlignTextToFramePadding(); checked_text_unformatted("Password");
        ImGui::SameLine(96.f * ui_scale()); ImGui::SetNextItemWidth(-1);
        if (ImGui::IsWindowAppearing()) ImGui::SetKeyboardFocusHere();
        const bool enter = ImGui::InputText("##password", password_, sizeof password_,
                                            ImGuiInputTextFlags_Password | ImGuiInputTextFlags_EnterReturnsTrue);
        log_modal_item_width("RoomPassword.Password");
        if (primary_button("Join") || enter) {
            c.join(join_room_, net::player_name(), password_, false);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) {
            join_room_.clear();
            ImGui::CloseCurrentPopup();
        }
        {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            ImVec2 wpos = ImGui::GetWindowPos();
            ImVec2 wsz = ImGui::GetWindowSize();
            kq9e::draw_corner_brackets(dl, wpos, ImVec2(wpos.x + wsz.x, wpos.y + wsz.y));
        }
        end_themed_modal();
    }
    ImGui::PopStyleColor();
    ImGui::SetNextWindowPos(mid, dev_modal ? ImGuiCond_Always : ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0xE0 / 255.f, 0xC0 / 255.f, 0x68 / 255.f, 1.f));
    if (begin_themed_modal("Relay", "Relay", dev_modal)) {
        ImGui::AlignTextToFramePadding(); checked_text_unformatted("Name");
        ImGui::SameLine(96.f * ui_scale()); ImGui::SetNextItemWidth(-1);
        ImGui::InputTextWithHint("##relay-name", "e.g. My relay", relay_name_, sizeof relay_name_);
        log_modal_item_width("Relay.Name");
        ImGui::AlignTextToFramePadding(); checked_text_unformatted("Address");
        ImGui::SameLine(96.f * ui_scale()); ImGui::SetNextItemWidth(-1);
        ImGui::InputTextWithHint("##relay-host", "host name or IP", relay_host_, sizeof relay_host_);
        log_modal_item_width("Relay.Address");
        ImGui::AlignTextToFramePadding(); checked_text_unformatted("Port");
        ImGui::SameLine(96.f * ui_scale()); ImGui::SetNextItemWidth(-1);
        ImGui::InputInt("##relay-port", &relay_port_, 0);
        log_modal_item_width("Relay.Port");
        relay_port_ = std::clamp(relay_port_, 1, 65535);
        ImGui::BeginDisabled(relay_host_[0] == 0);
        if (primary_button("Save")) {
            Settings::Relay r{relay_name_, relay_host_, uint16_t(relay_port_)};
            if (editing_relay_ >= 0 && editing_relay_ < int(settings_.relays.size())) settings_.relays[size_t(editing_relay_)] = r;
            else {
                settings_.relays.push_back(r);
                editing_relay_ = int(settings_.relays.size()) - 1;
            }
            save_();
            net::client().close();
            use_relay(editing_relay_);
            ImGui::CloseCurrentPopup();
        }
        ImGui::EndDisabled();
        ImGui::SameLine();
        if (editing_relay_ >= 0 && settings_.relays.size() > 1 && ImGui::Button("Remove")) {
            settings_.relays.erase(settings_.relays.begin() + editing_relay_);
            settings_.relay_index = 0;
            save_();
            net::client().close();
            use_relay(0);
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Cancel")) ImGui::CloseCurrentPopup();
        {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            ImVec2 wpos = ImGui::GetWindowPos();
            ImVec2 wsz = ImGui::GetWindowSize();
            kq9e::draw_corner_brackets(dl, wpos, ImVec2(wpos.x + wsz.x, wpos.y + wsz.y));
        }
        end_themed_modal();
    }
    ImGui::PopStyleColor();
    ImGui::SetNextWindowPos(mid, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
    ImGui::PushStyleColor(ImGuiCol_Border, ImVec4(0xE0 / 255.f, 0xC0 / 255.f, 0x68 / 255.f, 1.f));
    if (begin_themed_modal("Leave room?", "Leave room?")) {
        ImGui::PushTextWrapPos(em * 20);
        checked_text_unformatted("A group is playing. Leaving ends the game's multiplayer session for everyone in it.");
        ImGui::PopTextWrapPos();
        if (ImGui::Button("Leave")) {
            c.leave();
            ImGui::CloseCurrentPopup();
        }
        ImGui::SameLine();
        if (ImGui::Button("Stay")) ImGui::CloseCurrentPopup();
        {
            ImDrawList* dl = ImGui::GetWindowDrawList();
            ImVec2 wpos = ImGui::GetWindowPos();
            ImVec2 wsz = ImGui::GetWindowSize();
            float title_h = ImGui::GetFrameHeight();
            kq9e::draw_four_colour_rule(dl, ImVec2(wpos.x, wpos.y + title_h), wsz.x, 2.f);
            kq9e::draw_corner_brackets(dl, wpos, ImVec2(wpos.x + wsz.x, wpos.y + wsz.y));
        }
        end_themed_modal();
    }
    ImGui::PopStyleColor();
}

}  // namespace kq9e
