// Four Swords Recomp online play: the connection to a relay (UDP). Non-blocking; everything runs on the emulation
// thread (the app's UI and the game hooks share it).
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <thread>
#include <string>
#include <vector>

#include "protocol.hpp"

namespace kq9e::net {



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

    // Sends to every other seat in the room (dropped until joined): straight to the players reached directly, through
    // the relay to the rest. via_relay: always through the relay (for what must not be lost, e.g. chat).
    void send(const std::vector<uint8_t>& payload, bool via_relay = false);
    void kick(int seat);  // room host only: the relay removes that player
    // Direct connections (off by default): when on, this player's addresses are shared (through the relay) with the
    // others in the room who have it on too, and packets go straight between them where possible.
    void set_direct(bool on);
    bool direct_allowed() const { return allow_direct_; }

    // Direct connections: the relay tells the room's players where the others are; each tries to reach the others
    // straight (UDP hole punching). Where it works, packets skip the relay; where not, the relay carries them.
    bool direct(int s) const { return peers_[size_t(s) & 3].direct; }
    int direct_rtt(int s) const { return peers_[size_t(s) & 3].direct ? peers_[size_t(s) & 3].rtt : -1; }

    // One received program message (kDataFrom), or false when none is waiting. Also handles the relay's own packets
    // and the timers (join resend, keepalive, ping).
    bool poll(int& from_seat, std::vector<uint8_t>& payload);

    bool joined() const { return state_ == RoomState::Joined; }
    // Was in the room and lost the relay (no word for a few seconds): rejoining, to the same seat.
    bool reconnecting() const { return state_ == RoomState::Joining && was_joined_; }
    uint64_t silent_ms() const;  // since the relay was last heard
    // Seconds the relay has not heard from a seat (0 = here; counted once it is kAwaySeconds).
    int seat_away(int s) const { return away_[size_t(s) & 3]; }
    int seat() const { return seat_; }
    int host_seat() const { return host_seat_; }
    uint8_t seat_mask() const { return mask_; }
    const std::string& seat_name(int s) const { return names_[size_t(s) & 3]; }
    // Each seat's ping to the relay as the relay measured it (high-typical of the last 10, ms); -1 until known.
    int seat_ping(int s) const { return pings_[size_t(s) & 3]; }
    const std::string& error() const { return error_; }

private:
    void send_raw(const std::vector<uint8_t>& b);
    void send_now(const std::vector<uint8_t>& b);
    void send_join();
    void tick();
    bool new_socket();
    // A thread receives (so the relay's pings are answered at once, not at the next frame); poll() takes the rest.
    void start_rx();
    void stop_rx();
    void rx_loop();
    std::thread rx_;
    std::atomic<bool> rx_stop_{false};
    std::mutex rx_m_;
    struct Rx {
        std::vector<uint8_t> b;
        std::array<uint8_t, 32> from{};
        int from_len = 0;
        bool relay = false;
        uint64_t at = 0;  // arrival time (for direct round trips)
    };
    std::deque<Rx> rx_q_;

    struct Peer {
        Endpoint pub, local;          // as the relay reported them
        std::array<uint8_t, 32> addr{};  // the address that works (direct)
        int addr_len = 0;
        bool direct = false;
        uint64_t last_heard = 0, last_probe = 0;
        int rtt = -1;
    };
    std::array<Peer, kMaxSeats> peers_;
    std::atomic<uint32_t> room_key_{0};
    std::atomic<int> my_seat_{-1};
    bool no_direct_ = false;  // testing: KQ9E_NET_NO_DIRECT=1 (as behind a router that blocks it)
    std::atomic<bool> allow_direct_{false};  // the player's choice (default off: addresses are not shared)
    bool direct_off() const { return no_direct_ || !allow_direct_; }
    bool sent_local_ = false;
    void probe_peers();
    void send_local_addr();
    int to_sockaddr(const Endpoint& e, std::array<uint8_t, 32>& out) const;
    void on_direct(const Rx& rx, int& from_seat, std::vector<uint8_t>& payload, bool& got);

    intptr_t sock_ = -1;
    std::array<uint8_t, 32> addr_{};
    int addr_len_ = 0;
    int family_ = 0;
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
    uint64_t last_send_ms_ = 0, last_join_ms_ = 0;
    std::atomic<uint64_t> last_recv_ms_{0};
    uint64_t reconnect_ms_ = 0;
    std::array<int, kMaxSeats> pings_{-1, -1, -1, -1};
    std::array<int, kMaxSeats> away_{};
    uint64_t token_ = 0;
    bool was_joined_ = false;
    std::string error_;
    // Testing: KQ9E_NET_LAG_MS=a[,j] delays every outgoing packet by a ms (+ up to j ms of jitter).
    int lag_ms_ = 0, jitter_ms_ = 0;
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> delayed_;
    uint32_t rng_ = 12345;
    // Testing: KQ9E_NET_BLACKOUT=start_s,length_s drops all traffic for a while (a lost connection).
    uint64_t open_ms_ = 0, blackout_from_ = 0, blackout_to_ = 0;
    bool blacked_out() const;
};

uint64_t now_ms();

}  // namespace kq9e::net
