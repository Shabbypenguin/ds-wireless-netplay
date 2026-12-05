#include "net_client.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <random>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
using socklen_t = int;
using socket_t = SOCKET;
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
using socket_t = int;
#endif

namespace fsr::net {

uint64_t now_ms() {
    using namespace std::chrono;
    return uint64_t(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

namespace {
#ifdef _WIN32
bool winsock_ready() {
    static const bool ok = [] {
        WSADATA w;
        return WSAStartup(MAKEWORD(2, 2), &w) == 0;
    }();
    return ok;
}
void close_socket(intptr_t s) { closesocket(SOCKET(s)); }
#else
bool winsock_ready() { return true; }
void close_socket(intptr_t s) { ::close(int(s)); }
#endif
}  // namespace

NetClient::~NetClient() { close(); }

bool NetClient::open(const std::string& host, uint16_t port) {
    close();
    error_.clear();
    if (!winsock_ready()) return error_ = "network unavailable", false;
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    const std::string ps = std::to_string(port);
    if (getaddrinfo(host.c_str(), ps.c_str(), &hints, &res) != 0 || !res) return error_ = "cannot find " + host, false;
    family_ = res->ai_family;
    addr_len_ = int(std::min<size_t>(res->ai_addrlen, addr_.size()));
    std::memcpy(addr_.data(), res->ai_addr, size_t(addr_len_));
    freeaddrinfo(res);
    if (!new_socket()) return error_ = "cannot open a network socket", false;
    relay_ = host + ":" + ps;
    if (const char* l = std::getenv("FSR_NET_LAG_MS")) {
        lag_ms_ = std::atoi(l);
        if (const char* comma = std::strchr(l, ',')) jitter_ms_ = std::atoi(comma + 1);
    }
    last_recv_ms_ = now_ms();
    open_ms_ = now_ms();
    if (const char* b = std::getenv("FSR_NET_BLACKOUT")) {
        blackout_from_ = open_ms_ + uint64_t(std::atof(b) * 1000);
        if (const char* comma = std::strchr(b, ',')) blackout_to_ = blackout_from_ + uint64_t(std::atof(comma + 1) * 1000);
    }
    return true;
}

bool NetClient::blacked_out() const {
    const uint64_t t = now_ms();
    return blackout_to_ && t >= blackout_from_ && t < blackout_to_;
}

bool NetClient::new_socket() {
    const intptr_t s = intptr_t(::socket(family_, SOCK_DGRAM, IPPROTO_UDP));
    if (s < 0) return false;
    stop_rx();
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(SOCKET(s), FIONBIO, &nb);
#else
    fcntl(int(s), F_SETFL, fcntl(int(s), F_GETFL, 0) | O_NONBLOCK);
#endif
    if (sock_ >= 0) close_socket(sock_);
    sock_ = s;
    start_rx();
    return true;
}

void NetClient::start_rx() {
    rx_stop_ = false;
    rx_ = std::thread([this] { rx_loop(); });
}

void NetClient::stop_rx() {
    if (!rx_.joinable()) return;
    rx_stop_ = true;
    rx_.join();
}

void NetClient::rx_loop() {
    const intptr_t s = sock_;
    uint8_t buf[kMaxPacket + 64];
    while (!rx_stop_) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(socket_t(s), &fds);
        timeval tv{0, 50000};
        if (::select(int(s) + 1, &fds, nullptr, nullptr, &tv) <= 0) continue;
        while (true) {
            const auto n = ::recvfrom(socket_t(s), reinterpret_cast<char*>(buf), int(sizeof buf), 0, nullptr, nullptr);
            if (n <= 0) break;
            if (blacked_out()) continue;
            last_recv_ms_ = now_ms();
            if (buf[0] == kPing && n >= 5 && lag_ms_ == 0) {  // answer now (test lag goes through poll() instead)
                const uint8_t pong[5] = {kPong, buf[1], buf[2], buf[3], buf[4]};
                ::sendto(socket_t(s), reinterpret_cast<const char*>(pong), 5, 0,
                         reinterpret_cast<const sockaddr*>(addr_.data()), socklen_t(addr_len_));
                continue;
            }
            std::lock_guard<std::mutex> l(rx_m_);
            rx_q_.emplace_back(buf, buf + n);
            if (rx_q_.size() > 4096) rx_q_.pop_front();
        }
    }
}

void NetClient::close() {
    if (sock_ < 0) return;
    leave();
    for (auto& d : delayed_) send_now(d.second);
    delayed_.clear();
    stop_rx();
    close_socket(sock_);
    sock_ = -1;
    rooms_.clear();
}

void NetClient::send_raw(const std::vector<uint8_t>& b) {
    if (lag_ms_ > 0) {
        rng_ = rng_ * 1103515245u + 12345u;
        const uint64_t j = jitter_ms_ > 0 ? (rng_ >> 16) % uint32_t(jitter_ms_ + 1) : 0;
        delayed_.push_back({now_ms() + uint64_t(lag_ms_) + j, b});
        last_send_ms_ = now_ms();
        return;
    }
    send_now(b);
}

void NetClient::send_now(const std::vector<uint8_t>& b) {
    if (sock_ < 0 || blacked_out()) return;
    ::sendto(socket_t(sock_), reinterpret_cast<const char*>(b.data()), int(b.size()), 0,
             reinterpret_cast<const sockaddr*>(addr_.data()), socklen_t(addr_len_));
    last_send_ms_ = now_ms();
}

void NetClient::request_rooms() {
    Writer w;
    w.u8(kList);
    w.u16(kProtocol);
    send_raw(w.b);
}

void NetClient::join(const std::string& room, const std::string& name, const std::string& password, bool create) {
    leave();
    room_ = room.substr(0, kRoomLen);
    name_ = name.substr(0, kNameLen);
    password_ = password_hash(room_, password);
    create_ = create;
    std::random_device rd;
    token_ = (uint64_t(rd()) << 32 | rd()) | 1;
    was_joined_ = false;
    state_ = RoomState::Joining;
    error_.clear();
    send_join();
}

void NetClient::send_join() {
    Writer w;
    w.u8(kJoin);
    w.u16(kProtocol);
    w.str(room_, kRoomLen);
    w.str(name_, kNameLen);
    w.u32(password_);
    // Rejoining after a drop: create the room again if the relay lost it (restarted), and ask for the same seat.
    w.u8(create_ || was_joined_ ? 1 : 0);
    w.u32(uint32_t(token_));
    w.u32(uint32_t(token_ >> 32));
    w.u8(was_joined_ && seat_ >= 0 ? uint8_t(seat_) : 0xFF);
    send_raw(w.b);
    last_join_ms_ = now_ms();
}

void NetClient::leave() {
    if (state_ == RoomState::Joined || was_joined_) send_raw({kLeave});
    state_ = RoomState::None;
    was_joined_ = false;
    away_ = {};
    seat_ = -1;
    mask_ = 0;
    pings_ = {-1, -1, -1, -1};
}

void NetClient::set_room_status(uint8_t status) {
    if (joined()) send_raw({kStatus, status});
}

void NetClient::send(const std::vector<uint8_t>& payload) {
    if (!joined()) return;
    std::vector<uint8_t> b;
    b.reserve(payload.size() + 1);
    b.push_back(kData);
    b.insert(b.end(), payload.begin(), payload.end());
    send_raw(b);
}

void NetClient::tick() {
    const uint64_t t = now_ms();
    for (size_t i = 0; i < delayed_.size();)
        if (delayed_[i].first <= t) {
            send_now(delayed_[i].second);
            delayed_.erase(delayed_.begin() + long(i));
        } else {
            i++;
        }
    // The relay announces the room every second; silence means it restarted or the route changed: join again.
    if (state_ == RoomState::Joined && t - last_recv_ms_ > 2500) {
        state_ = RoomState::Joining;
        was_joined_ = true;
        new_socket();  // a fresh local port: the old route (Wi-Fi change, router mapping) may be gone; the token keeps the seat
    }
    if (state_ == RoomState::Joining && t - last_join_ms_ > 500) send_join();
    if (state_ == RoomState::Joined && t - last_send_ms_ > 1000) send_raw({kKeepalive});
}

uint64_t NetClient::silent_ms() const { return sock_ >= 0 ? now_ms() - last_recv_ms_.load() : 0; }

bool NetClient::poll(int& from_seat, std::vector<uint8_t>& payload) {
    if (sock_ < 0) return false;
    tick();
    std::vector<uint8_t> pkt;
    while (true) {
        {
            std::lock_guard<std::mutex> l(rx_m_);
            if (rx_q_.empty()) return false;
            pkt = std::move(rx_q_.front());
            rx_q_.pop_front();
        }
        const uint8_t* buf = pkt.data();
        const auto n = long(pkt.size());
        Reader r(buf, size_t(n));
        switch (r.u8()) {
        case kDataFrom:
            from_seat = r.u8();
            if (r.bad || !joined()) continue;
            payload.assign(buf + 2, buf + n);
            return true;
        case kWelcome:
        case kRoom: {
            const bool welcome = buf[0] == kWelcome;
            const int s = welcome ? r.u8() : seat_;
            const uint8_t m = r.u8();
            std::array<std::string, kMaxSeats> names;
            for (auto& nm : names) nm = r.str(kNameLen);
            const int host = r.u8();
            std::array<int, kMaxSeats> pings{};
            for (int& p : pings) {
                const uint16_t v = r.u16();
                p = v == 0xFFFF ? -1 : v;
            }
            std::array<int, kMaxSeats> away{};
            for (int& a : away) a = r.u8();
            if (r.bad || state_ == RoomState::None || state_ == RoomState::Refused) continue;
            if (welcome) {
                seat_ = s;
                state_ = RoomState::Joined;
                was_joined_ = true;
            }
            mask_ = m;
            names_ = names;
            host_seat_ = host;
            pings_ = pings;
            away_ = away;
            continue;
        }
        case kRefused: {
            const uint8_t why = r.u8();
            error_ = why == kRoomFull        ? "The room is full."
                     : why == kWrongPassword ? "Wrong password."
                     : why == kNoSuchRoom    ? "That room no longer exists."
                                             : "The relay runs a different version of Four Swords Recomp.";
            if (state_ == RoomState::Joining) {
                state_ = RoomState::Refused;
                was_joined_ = false;
            }
            continue;
        }
        case kRooms: {
            const int count = r.u8();
            std::vector<RoomInfo> list;
            for (int i = 0; i < count; i++) {
                RoomInfo ri;
                ri.name = r.str(kRoomLen);
                ri.host = r.str(kNameLen);
                const uint8_t m = r.u8();
                for (int b = 0; b < kMaxSeats; b++) ri.players += (m >> b) & 1;
                ri.locked = r.u8() != 0;
                ri.status = r.u8();
                if (r.bad) break;
                list.push_back(ri);
            }
            if (!r.bad) {
                rooms_ = std::move(list);
                rooms_ms_ = now_ms();
            }
            continue;
        }
        case kPing: {
            const uint32_t token = r.u32();
            if (r.bad) continue;
            Writer w;
            w.u8(kPong);
            w.u32(token);
            send_raw(w.b);  // (with test lag, the relay's ping includes it, as a real slow link would)
            continue;
        }
        default: continue;
        }
    }
}

}  // namespace fsr::net
