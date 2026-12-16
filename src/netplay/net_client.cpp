#include "net_client.hpp"
#include "wm_net.hpp"

#ifndef KQ9E_DEV_NET_SWITCHES
#define KQ9E_DEV_NET_SWITCHES 1
#endif

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdlib>
#include <cstdio>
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

namespace kq9e::net {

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
    last_recv_ms_ = now_ms();
    open_ms_ = now_ms();
#if KQ9E_DEV_NET_SWITCHES
    if (const char* l = std::getenv("KQ9E_NET_LAG_MS")) {
        lag_ms_ = std::atoi(l);
        if (const char* comma = std::strchr(l, ',')) jitter_ms_ = std::atoi(comma + 1);
    }
    no_direct_ = std::getenv("KQ9E_NET_NO_DIRECT") != nullptr;
    if (std::getenv("KQ9E_NET_DIRECT")) allow_direct_ = true;  // testing (the app sets it from its settings)
    if (const char* b = std::getenv("KQ9E_NET_BLACKOUT")) {
        blackout_from_ = open_ms_ + uint64_t(std::atof(b) * 1000);
        if (const char* comma = std::strchr(b, ',')) blackout_to_ = blackout_from_ + uint64_t(std::atof(comma + 1) * 1000);
    }
#endif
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
    if (family_ == AF_INET6) {  // dual stack: players with IPv4 addresses are reached too
        int off = 0;
        setsockopt(socket_t(s), IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&off), sizeof off);
    }
    // A local port of our own (bound now, so it can be reported before the first send).
    sockaddr_storage any{};
    any.ss_family = static_cast<decltype(any.ss_family)>(family_);
    ::bind(socket_t(s), reinterpret_cast<const sockaddr*>(&any),
           socklen_t(family_ == AF_INET6 ? sizeof(sockaddr_in6) : sizeof(sockaddr_in)));
    peers_ = {};
    sent_local_ = false;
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

namespace {
bool same_addr(const uint8_t* a, int alen, const uint8_t* b, int blen) {
    const auto* sa = reinterpret_cast<const sockaddr*>(a);
    const auto* sb = reinterpret_cast<const sockaddr*>(b);
    if (alen <= 0 || blen <= 0 || sa->sa_family != sb->sa_family) return false;
    if (sa->sa_family == AF_INET) {
        const auto* x = reinterpret_cast<const sockaddr_in*>(a);
        const auto* y = reinterpret_cast<const sockaddr_in*>(b);
        return x->sin_port == y->sin_port && x->sin_addr.s_addr == y->sin_addr.s_addr;
    }
    const auto* x = reinterpret_cast<const sockaddr_in6*>(a);
    const auto* y = reinterpret_cast<const sockaddr_in6*>(b);
    return x->sin6_port == y->sin6_port && std::memcmp(&x->sin6_addr, &y->sin6_addr, 16) == 0;
}
}  // namespace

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
            Rx rx;
            sockaddr_storage from{};
            socklen_t flen = sizeof from;
            const auto n = ::recvfrom(socket_t(s), reinterpret_cast<char*>(buf), int(sizeof buf), 0,
                                      reinterpret_cast<sockaddr*>(&from), &flen);
            if (n <= 0) break;
            if (blacked_out()) continue;
            rx.at = now_ms();
            rx.from_len = int(std::min<size_t>(size_t(flen), rx.from.size()));
            std::memcpy(rx.from.data(), &from, size_t(rx.from_len));
            rx.relay = same_addr(rx.from.data(), rx.from_len, addr_.data(), addr_len_);
            if (rx.relay) {
                last_recv_ms_ = rx.at;
                if (buf[0] == kPing && n >= 5 && lag_ms_ == 0) {  // answer now (test lag goes through poll() instead)
                    const uint8_t pong[5] = {kPong, buf[1], buf[2], buf[3], buf[4]};
                    ::sendto(socket_t(s), reinterpret_cast<const char*>(pong), 5, 0,
                             reinterpret_cast<const sockaddr*>(addr_.data()), socklen_t(addr_len_));
                    continue;
                }
            } else {
                // Straight from another player: only with this room's key.
                if (n < 6 || buf[0] < kP2PProbe || buf[0] > kP2PData) continue;
                // Direct turned off: no answers (the other side falls back to the relay), but game data still in
                // flight is taken (it would be lost otherwise; the sender knows this address already).
                if (direct_off() && buf[0] != kP2PData) continue;
                uint32_t key;
                std::memcpy(&key, buf + 2, 4);
                if (!room_key_ || key != room_key_.load()) continue;
                if (buf[0] == kP2PProbe && n >= 10 && my_seat_ >= 0) {  // answer at once (the round trip is measured)
                    uint8_t ack[10] = {kP2PAck, uint8_t(my_seat_.load())};
                    std::memcpy(ack + 2, buf + 2, 8);
                    ::sendto(socket_t(s), reinterpret_cast<const char*>(ack), 10, 0, reinterpret_cast<const sockaddr*>(&from), flen);
                }
            }
            rx.b.assign(buf, buf + n);
            std::lock_guard<std::mutex> l(rx_m_);
            rx_q_.push_back(std::move(rx));
            if (rx_q_.size() > 4096) rx_q_.pop_front();
        }
    }
}

// An endpoint as an address our socket can send to (0 if it cannot: IPv6 from an IPv4 socket).
int NetClient::to_sockaddr(const Endpoint& e, std::array<uint8_t, 32>& out) const {
    if (!e.valid()) return 0;
    static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF};
    const bool v4 = std::memcmp(e.ip, mapped, 12) == 0;
    out = {};
    if (family_ == AF_INET) {
        if (!v4) return 0;
        auto* a = reinterpret_cast<sockaddr_in*>(out.data());
        a->sin_family = AF_INET;
        a->sin_port = htons(e.port);
        std::memcpy(&a->sin_addr, e.ip + 12, 4);
        return int(sizeof(sockaddr_in));
    }
    auto* a = reinterpret_cast<sockaddr_in6*>(out.data());
    a->sin6_family = AF_INET6;
    a->sin6_port = htons(e.port);
    std::memcpy(&a->sin6_addr, e.ip, 16);
    return int(sizeof(sockaddr_in6));
}

// Tells the relay whether this player allows direct connections; if so, also our address on our own network (for
// players behind the same router, where the public address may not loop back).
void NetClient::send_local_addr() {
    {
        Writer d;
        d.u8(kDirect);
        d.u8(allow_direct_ ? 1 : 0);
        send_raw(d.b);
    }
    if (!allow_direct_) {
        sent_local_ = true;
        return;
    }
    sockaddr_storage me{};
    socklen_t len = sizeof me;
    if (::getsockname(socket_t(sock_), reinterpret_cast<sockaddr*>(&me), &len) != 0) return;
    // Which interface the relay is reached through: a connected UDP socket tells (nothing is sent).
    const intptr_t t = intptr_t(::socket(family_, SOCK_DGRAM, IPPROTO_UDP));
    if (t < 0) return;
    sockaddr_storage via{};
    socklen_t vlen = sizeof via;
    const bool ok = ::connect(socket_t(t), reinterpret_cast<const sockaddr*>(addr_.data()), socklen_t(addr_len_)) == 0 &&
                    ::getsockname(socket_t(t), reinterpret_cast<sockaddr*>(&via), &vlen) == 0;
    close_socket(t);
    if (!ok) return;
    Endpoint e;
    if (via.ss_family == AF_INET) {
        e.ip[10] = e.ip[11] = 0xFF;
        std::memcpy(e.ip + 12, &reinterpret_cast<sockaddr_in*>(&via)->sin_addr, 4);
        e.port = ntohs(reinterpret_cast<sockaddr_in*>(&me)->sin_port);
    } else {
        std::memcpy(e.ip, &reinterpret_cast<sockaddr_in6*>(&via)->sin6_addr, 16);
        e.port = ntohs(reinterpret_cast<sockaddr_in6*>(&me)->sin6_port);
    }
    Writer w;
    w.u8(kLocalAddr);
    w.endpoint(e);
    send_raw(w.b);
    sent_local_ = true;
}

void NetClient::set_direct(bool on) {
    if (allow_direct_ == on) return;
    allow_direct_ = on;
    sent_local_ = false;  // tell the relay (next tick)
    if (!on)
        for (Peer& p : peers_) p = Peer{};  // forget addresses and direct paths: everything goes through the relay
}

// Tries every known address of every other player; keeps working paths alive (and their round trip measured).
void NetClient::probe_peers() {
    if (direct_off() || !joined() || !room_key_) return;
    const uint64_t t = now_ms();
    for (int i = 0; i < kMaxSeats; i++) {
        Peer& p = peers_[size_t(i)];
        if (i == seat_ || !(mask_ & (1u << i))) continue;
        if (p.direct && t - p.last_heard > 3000) {  // the direct path stopped working: back to the relay
            p.direct = false;
            p.rtt = -1;
        }
        if (t - p.last_probe < (p.direct ? 1000u : 250u)) continue;
        p.last_probe = t;
        uint8_t probe[10] = {kP2PProbe, uint8_t(seat_)};
        const uint32_t key = room_key_, nonce = uint32_t(t);
        std::memcpy(probe + 2, &key, 4);
        std::memcpy(probe + 6, &nonce, 4);
        auto to = [&](const uint8_t* a, int len) {
            if (len > 0 && !blacked_out())
                ::sendto(socket_t(sock_), reinterpret_cast<const char*>(probe), 10, 0, reinterpret_cast<const sockaddr*>(a), socklen_t(len));
        };
        if (p.direct) {
            to(p.addr.data(), p.addr_len);
        } else {
            std::array<uint8_t, 32> a;
            to(a.data(), to_sockaddr(p.pub, a));
            if (!(p.local == p.pub)) to(a.data(), to_sockaddr(p.local, a));
        }
    }
}

void NetClient::on_direct(const Rx& rx, int& from_seat, std::vector<uint8_t>& payload, bool& got) {
    Reader r(rx.b.data(), rx.b.size());
    const uint8_t type = r.u8();
    const int seat = r.u8();
    r.u32();  // key (checked on arrival)
    if (r.bad || seat >= kMaxSeats || seat == seat_ || !(mask_ & (1u << seat))) return;
    Peer& p = peers_[size_t(seat)];
    if (direct_off()) {  // only data still in flight from before direct was turned off (see the receive thread)
        if (type == kP2PData) {
            from_seat = seat;
            payload.assign(rx.b.begin() + 6, rx.b.end());
            got = true;
        }
        return;
    }
    // Remember the sender address as a candidate, but only promote to direct-for-sending
    // after a confirmed round trip (P2PAck). Receiving one-way data must not mark the path
    // usable for sending.
    if (!p.direct || !same_addr(p.addr.data(), p.addr_len, rx.from.data(), rx.from_len)) {
        p.addr = rx.from;
        p.addr_len = rx.from_len;
    }
    if (type == kP2PAck) {
        const uint32_t nonce = r.u32();
        if (!r.bad) {
            const int rtt = int(uint32_t(rx.at) - nonce);
            if (rtt >= 0 && rtt < 5000) {
                p.direct = true;  // confirmed round trip
                p.last_heard = rx.at;
                p.rtt = p.rtt < 0 ? rtt : (p.rtt * 3 + rtt) / 4;
            }
        }
    } else if (type == kP2PData) {
        // Accept data, but do not promote an unconfirmed path to direct-for-sending.
        if (p.direct) p.last_heard = rx.at;
        from_seat = seat;
        payload.assign(rx.b.begin() + 6, rx.b.end());
        got = true;
    } else if (type == kP2PProbe) {
        // Probe received (ack already sent by recv thread); do not promote.
    }
}

void NetClient::close() {
    if (sock_ < 0) return;
    leave();
    for (auto& d : delayed_) send_now(d.second);
    delayed_.clear();
    stop_rx();
    {
        // Join the receiver before draining so packets from the old relay cannot be queued afterward.
        std::lock_guard<std::mutex> l(rx_m_);
        rx_q_.clear();
    }
    close_socket(sock_);
    sock_ = -1;
    rooms_.clear();
    rooms_ms_ = 0;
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
    reconnect_ms_ = 0;
    away_ = {};
    seat_ = -1;
    my_seat_ = -1;
    room_key_ = 0;
    peers_ = {};
    mask_ = 0;
    pings_ = {-1, -1, -1, -1};
}

void NetClient::set_room_status(uint8_t status) {
    if (joined()) send_raw({kStatus, status});
}

void NetClient::send(const std::vector<uint8_t>& payload, bool via_relay) {
    if (!joined()) return;
    uint8_t rest = 0;  // the others the relay has to carry it to
    for (int i = 0; i < kMaxSeats; i++) {
        if (i == seat_ || !(mask_ & (1u << i))) continue;
        const Peer& p = peers_[size_t(i)];
        if (via_relay || !p.direct || lag_ms_ > 0 || blacked_out()) {
            rest |= uint8_t(1u << i);
            continue;
        }
        std::vector<uint8_t> b;
        b.reserve(payload.size() + 6);
        const uint32_t key = room_key_;
        b.push_back(kP2PData);
        b.push_back(uint8_t(seat_));
        b.insert(b.end(), reinterpret_cast<const uint8_t*>(&key), reinterpret_cast<const uint8_t*>(&key) + 4);
        b.insert(b.end(), payload.begin(), payload.end());
        ::sendto(socket_t(sock_), reinterpret_cast<const char*>(b.data()), int(b.size()), 0,
                 reinterpret_cast<const sockaddr*>(p.addr.data()), socklen_t(p.addr_len));
    }
    if (!rest) return;
    const uint8_t others = uint8_t(mask_ & ~(1u << seat_));
    std::vector<uint8_t> b;
    b.reserve(payload.size() + 2);
    if (rest == others) {
        b.push_back(kData);
    } else {
        b.push_back(kDataTo);
        b.push_back(rest);
    }
    b.insert(b.end(), payload.begin(), payload.end());
    send_raw(b);
}

void NetClient::kick(int seat) {
    if (joined() && seat_ == host_seat_ && seat != seat_) send_raw({kKick, uint8_t(seat)});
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
    const uint64_t last_recv = last_recv_ms_.load();
    const uint64_t last_join = last_join_ms_;
    const uint64_t last_send = last_send_ms_;
    if (state_ == RoomState::Joined && elapsed_ms(t, last_recv) > 2500) {
        state_ = RoomState::Joining;
        was_joined_ = true;
        reconnect_ms_ = t;
        new_socket();  // a fresh local port: the old route (Wi-Fi change, router mapping) may be gone; the token keeps the seat
    }
    if (state_ == RoomState::Joining && elapsed_ms(t, last_join) > 500) send_join();
    if (state_ == RoomState::Joined && elapsed_ms(t, last_send) > 1000) send_raw({kKeepalive});
    if (state_ == RoomState::Joined && !sent_local_) send_local_addr();
    probe_peers();
}

uint64_t NetClient::silent_ms() const { return sock_ >= 0 ? now_ms() - last_recv_ms_.load() : 0; }

bool NetClient::poll(int& from_seat, std::vector<uint8_t>& payload) {
    if (sock_ < 0) return false;
    tick();
    Rx rx;
    while (true) {
        {
            std::lock_guard<std::mutex> l(rx_m_);
            if (rx_q_.empty()) return false;
            rx = std::move(rx_q_.front());
            rx_q_.pop_front();
        }
        if (!rx.relay) {
            bool got = false;
            if (joined()) on_direct(rx, from_seat, payload, got);
            if (got) return true;
            continue;
        }
        const std::vector<uint8_t>& pkt = rx.b;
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
                my_seat_ = s;
                state_ = RoomState::Joined;
                was_joined_ = true;
                reconnect_ms_ = 0;
                sent_local_ = false;
            }
            // Relay restart can produce an incomplete room mask during reconnect. During a
            // bounded grace period after a silence-triggered reconnect, preserve previously
            // known seats so they are not treated as immediate departures (reconstruction,
            // not explicit leave). Local explicit leave clears state via leave().
            const uint64_t now = now_ms();
            const bool in_reconnect_grace =
                was_joined_ && reconnect_ms_ != 0 && elapsed_ms(now, reconnect_ms_) < 10000;
            uint8_t effective_m = m;
            if (in_reconnect_grace) effective_m = uint8_t(effective_m | (mask_ & ~(1u << seat_)));
            else reconnect_ms_ = 0;
            for (int i = 0; i < kMaxSeats; i++)  // a seat that emptied: forget its paths
                if (!(effective_m & (1u << i))) peers_[size_t(i)] = Peer{};
            mask_ = effective_m;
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
                     : why == kKicked        ? "The room host removed you from the room."
                     : why == kBanned        ? "This relay does not accept your connection."
                     : why == kRelayBusy     ? "The relay is full right now. Try again later."
                     : why == kTooMany       ? "Too many rooms or players from your connection."
                                             : "The relay runs a different version of Four Swords Recomp.";
            if (state_ == RoomState::Joining || (why == kKicked && state_ == RoomState::Joined)) {
                kq9e::net::log_always("refused by relay (%u): %s\n", why, error_.c_str());
                state_ = RoomState::Refused;
                was_joined_ = false;
                mask_ = 0;
                peers_ = {};
            }
            continue;
        }
        case kPeers: {
            const uint32_t key = r.u32();
            std::array<Endpoint, kMaxSeats> pub, local;
            for (int i = 0; i < kMaxSeats; i++) {
                pub[size_t(i)] = r.endpoint();
                local[size_t(i)] = r.endpoint();
            }
            if (r.bad || !joined()) continue;
            room_key_ = key;
            if (static const bool dbg = kq9e::net::net_log_enabled(); dbg)  // testing: who learns whose address
                for (int i = 0; i < kMaxSeats; i++)
                    if (i != seat_ && pub[size_t(i)].valid() && !(peers_[size_t(i)].pub == pub[size_t(i)]))
                        kq9e::net::log_always("the relay sent seat %d's address%s\n", i, direct_off() ? " (direct is off!)" : "");
            if (direct_off()) continue;  // not wanted: addresses are not kept (the relay sends none then anyway)
            for (int i = 0; i < kMaxSeats; i++) {
                Peer& p = peers_[size_t(i)];
                if (!(p.pub == pub[size_t(i)])) {  // someone else in that seat, or they moved: start over
                    const bool known = p.pub.valid();
                    if (known) p = Peer{};
                    p.pub = pub[size_t(i)];
                }
                p.local = local[size_t(i)];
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

}  // namespace kq9e::net
