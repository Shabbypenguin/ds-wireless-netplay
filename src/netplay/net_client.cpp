#include "net_client.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>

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

NetClient::~NetClient() { stop(); }

bool NetClient::start(const std::string& host, uint16_t port, const std::string& room, const std::string& name) {
    stop();
    error_.clear();
    if (!winsock_ready()) return error_ = "network unavailable", false;
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_DGRAM;
    addrinfo* res = nullptr;
    const std::string ps = std::to_string(port);
    if (getaddrinfo(host.c_str(), ps.c_str(), &hints, &res) != 0 || !res) return error_ = "cannot find " + host, false;
    const intptr_t s = intptr_t(::socket(res->ai_family, SOCK_DGRAM, IPPROTO_UDP));
    if (s < 0) {
        freeaddrinfo(res);
        return error_ = "cannot open a network socket", false;
    }
#ifdef _WIN32
    u_long nb = 1;
    ioctlsocket(SOCKET(s), FIONBIO, &nb);
#else
    fcntl(int(s), F_SETFL, fcntl(int(s), F_GETFL, 0) | O_NONBLOCK);
#endif
    std::memcpy(addr_.data(), res->ai_addr, std::min<size_t>(res->ai_addrlen, addr_.size()));
    addr_len_ = int(std::min<size_t>(res->ai_addrlen, addr_.size()));
    freeaddrinfo(res);
    sock_ = s;
    if (const char* l = std::getenv("FSR_NET_LAG_MS")) {
        lag_ms_ = std::atoi(l);
        if (const char* comma = std::strchr(l, ',')) jitter_ms_ = std::atoi(comma + 1);
    }
    room_ = room;
    name_ = name;
    send_join();
    return true;
}

void NetClient::stop() {
    if (sock_ < 0) return;
    if (seat_ >= 0) send_raw({kLeave});
    close_socket(sock_);
    sock_ = -1;
    seat_ = -1;
    mask_ = 0;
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
    if (sock_ < 0) return;
    ::sendto(socket_t(sock_), reinterpret_cast<const char*>(b.data()), int(b.size()), 0,
             reinterpret_cast<const sockaddr*>(addr_.data()), socklen_t(addr_len_));
    last_send_ms_ = now_ms();
}

void NetClient::send_join() {
    Writer w;
    w.u8(kJoin);
    w.u16(kProtocol);
    w.str(room_, kRoomLen);
    w.str(name_, kNameLen);
    send_raw(w.b);
    last_join_ms_ = now_ms();
}

void NetClient::send(const std::vector<uint8_t>& payload) {
    if (seat_ < 0) return;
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
    // The relay announces the room every few seconds; silence means it restarted or the route changed: join again.
    if (seat_ >= 0 && t - last_recv_ms_ > 8000) seat_ = -1;
    if (seat_ < 0 && t - last_join_ms_ > 500) send_join();
    if (seat_ >= 0 && t - last_send_ms_ > 1000) send_raw({kKeepalive});
}

bool NetClient::poll(int& from_seat, std::vector<uint8_t>& payload) {
    if (sock_ < 0) return false;
    tick();
    uint8_t buf[kMaxPacket + 16];
    while (true) {
        const auto n = ::recvfrom(socket_t(sock_), reinterpret_cast<char*>(buf), int(sizeof buf), 0, nullptr, nullptr);
        if (n <= 0) return false;
        last_recv_ms_ = now_ms();
        Reader r(buf, size_t(n));
        switch (r.u8()) {
        case kDataFrom:
            from_seat = r.u8();
            if (r.bad || seat_ < 0) continue;
            payload.assign(buf + 2, buf + n);
            return true;
        case kWelcome:
        case kRoom: {
            const bool welcome = buf[0] == kWelcome;
            const int s = welcome ? r.u8() : seat_;
            const uint8_t m = r.u8();
            std::array<std::string, kMaxSeats> names;
            for (auto& nm : names) nm = r.str(kNameLen);
            if (r.bad) continue;
            if (welcome) {
                seat_ = s;
                last_recv_ms_ = now_ms();
            }
            mask_ = m;
            names_ = names;
            continue;
        }
        case kRefused:
            error_ = r.u8() == 1 ? "the room is full" : "the relay runs a different version";
            continue;
        default: continue;
        }
    }
}

}  // namespace fsr::net
