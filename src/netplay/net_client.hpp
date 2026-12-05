// Four Swords Recomp online play: the connection to a relay (UDP). Non-blocking; everything runs on the emulation
// thread (the app's UI and the game hooks share it).
#pragma once

#include <array>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

#include "protocol.hpp"

namespace fsr::net {

struct RoomInfo {
    std::string name, host;
    int players = 0;
    bool locked = false;
    uint8_t status = kRoomLobby;
};

class NetClient {
public:
    enum class RoomState { None, Joining, Joined, Refused };

    NetClient() = default;
    ~NetClient();
    NetClient(const NetClient&) = delete;
    NetClient& operator=(const NetClient&) = delete;

    // The relay to use (resolves the address). False if it cannot be used; error() says why.
    bool open(const std::string& host, uint16_t port);
    void close();
    bool is_open() const { return sock_ >= 0; }
    const std::string& relay() const { return relay_; }

    void request_rooms();
    const std::vector<RoomInfo>& rooms() const { return rooms_; }
    uint64_t rooms_time_ms() const { return rooms_ms_; }

    // Joins a room (creating it if create is set and it does not exist).
    void join(const std::string& room, const std::string& name, const std::string& password, bool create);
    void leave();
    void set_room_status(uint8_t status);
    RoomState room_state() const { return state_; }
    const std::string& room() const { return room_; }

    // Sends to every other seat in the room (dropped until joined).
    void send(const std::vector<uint8_t>& payload);

    // One received program message (kDataFrom), or false when none is waiting. Also handles the relay's own packets
    // and the timers (join resend, keepalive, ping).
    bool poll(int& from_seat, std::vector<uint8_t>& payload);

    bool joined() const { return state_ == RoomState::Joined; }
    int seat() const { return seat_; }
    int host_seat() const { return host_seat_; }
    uint8_t seat_mask() const { return mask_; }
    const std::string& seat_name(int s) const { return names_[size_t(s) & 3]; }
    // Each seat's ping to the relay as the relay measured it (recent worst, ms); -1 until known.
    int seat_ping(int s) const { return pings_[size_t(s) & 3]; }
    const std::string& error() const { return error_; }

private:
    void send_raw(const std::vector<uint8_t>& b);
    void send_now(const std::vector<uint8_t>& b);
    void send_join();
    void tick();

    intptr_t sock_ = -1;
    std::array<uint8_t, 32> addr_{};
    int addr_len_ = 0;
    std::string relay_;
    RoomState state_ = RoomState::None;
    std::string room_, name_;
    uint32_t password_ = 0;
    bool create_ = false;
    int seat_ = -1, host_seat_ = 0;
    uint8_t mask_ = 0;
    std::array<std::string, kMaxSeats> names_;
    std::vector<RoomInfo> rooms_;
    uint64_t rooms_ms_ = 0;
    uint64_t last_send_ms_ = 0, last_join_ms_ = 0, last_recv_ms_ = 0;
    std::array<int, kMaxSeats> pings_{-1, -1, -1, -1};
    std::string error_;
    // Testing: FSR_NET_LAG_MS=a[,j] delays every outgoing packet by a ms (+ up to j ms of jitter).
    int lag_ms_ = 0, jitter_ms_ = 0;
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> delayed_;
    uint32_t rng_ = 12345;
};

uint64_t now_ms();

}  // namespace fsr::net
