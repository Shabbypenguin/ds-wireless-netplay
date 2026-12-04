// Four Swords Recomp online play: the connection to a relay (UDP). Non-blocking; poll() from the emulation thread.
#pragma once

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include "protocol.hpp"

namespace fsr::net {

class NetClient {
public:
    NetClient() = default;
    ~NetClient();
    NetClient(const NetClient&) = delete;
    NetClient& operator=(const NetClient&) = delete;

    // Resolves the relay and starts joining the room. False if the address cannot be used.
    bool start(const std::string& host, uint16_t port, const std::string& room, const std::string& name);
    void stop();

    // Sends to every other seat in the room (dropped until joined).
    void send(const std::vector<uint8_t>& payload);

    // One received program message (from kDataFrom), or false when none is waiting. Also handles the relay's own
    // packets and the keepalive/join resend timers.
    bool poll(int& from_seat, std::vector<uint8_t>& payload);

    bool joined() const { return seat_ >= 0; }
    int seat() const { return seat_; }
    uint8_t seat_mask() const { return mask_; }
    const std::string& seat_name(int s) const { return names_[size_t(s) & 3]; }
    const std::string& error() const { return error_; }

private:
    void send_raw(const std::vector<uint8_t>& b);
    void send_now(const std::vector<uint8_t>& b);
    // Testing: FSR_NET_LAG_MS=a[,j] delays every outgoing packet by a ms (+ up to j ms of jitter).
    int lag_ms_ = 0, jitter_ms_ = 0;
    std::vector<std::pair<uint64_t, std::vector<uint8_t>>> delayed_;
    uint32_t rng_ = 12345;
    void send_join();
    void tick();

    intptr_t sock_ = -1;
    std::array<uint8_t, 32> addr_{};  // sockaddr_storage-sized, filled by start()
    int addr_len_ = 0;
    std::string room_, name_;
    int seat_ = -1;
    uint8_t mask_ = 0;
    std::array<std::string, kMaxSeats> names_;
    uint64_t last_send_ms_ = 0, last_join_ms_ = 0, last_recv_ms_ = 0;
    std::string error_;
};

uint64_t now_ms();

}  // namespace fsr::net
