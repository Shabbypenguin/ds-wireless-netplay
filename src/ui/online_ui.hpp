// Four Swords Recomp: the "Online play" window (relays, room browser, room). Drawn with Dear ImGui on the emulation
// thread, like the rest of the UI.
#pragma once

#include <functional>
#include <string>

#include "app_settings.hpp"
#include "imgui.h"

namespace kq9e {

class OnlineWindow {
public:
    // settings: the program's settings (relays, player name); save: call after changing them; notify: a short
    // message at the bottom of the window.
    OnlineWindow(Settings& settings, std::function<void()> save, std::function<void(const std::string&)> notify)
        : settings_(settings), save_(std::move(save)), notify_(std::move(notify)) {}

    bool open = false;
    void dev_scene(const char* scene);

    void draw();          // the window (when open)
    float hold_progress = 0;  // the app: how far "hold Start" has got (Return to lobby at 1)
    void draw_overlay();  // "Waiting for ..." over the game while the network holds it up, and the drop countdown
    void tick();          // every frame: events from the online session (someone left, ...)
    void menu_items();    // the Multiplayer menu's online entries

private:
    void use_relay(int index);
    void draw_relays();
    void draw_browser();
    void draw_room();
    void draw_popups();
    void draw_chat();
    void draw_hold();
    void room_notices();
    void clear_selected_room();

    Settings& settings_;
    std::function<void()> save_;
    std::function<void(const std::string&)> notify_;
    int selected_room_ = -1;
    std::string selected_room_name_, selected_room_host_;
    std::string attempted_relay_;
    bool relay_open_failed_ = false;
    uint64_t last_list_ms_ = 0, opened_ms_ = 0;
    // popups
    bool want_create_ = false, want_password_ = false, want_relay_ = false, want_leave_ = false;
    int editing_relay_ = -1;  // -1: adding
    char room_name_[17] = "", password_[33] = "", relay_name_[48] = "", relay_host_[128] = "";
    int relay_port_ = 27400;
    std::string join_room_;
    char name_buf_[17] = "";
    bool name_loaded_ = false;
    std::string dev_scene_;
    ImVec2 window_pos_{};
    ImVec2 window_size_{};
    // chat
    char chat_buf_[201] = "";
    bool chat_scroll_ = false, chat_refocus_ = false;
    size_t chat_seen_ = 0;
    int kick_seat_ = -1;
    std::string kick_name_;
    // room members, for "joined / left the room" lines
    uint8_t last_mask_ = 0;
    std::string last_names_[4];
    bool last_in_room_ = false;
    int last_away_[4] = {};
    std::string last_error_;
};

}  // namespace kq9e
