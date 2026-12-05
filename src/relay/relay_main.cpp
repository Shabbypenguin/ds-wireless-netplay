// fsr-relay: the Four Swords Recomp relay. Players join a room by name; the relay passes each player's packets to the
// others in the room. It never runs the game and stores nothing. One UDP port.
//   fsr-relay [--port N]   (default 27400)
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
using socklen_t = int;
#else
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#endif

#include "protocol.hpp"

using namespace fsr::net;

namespace {

uint64_t now_ms() {
    using namespace std::chrono;
    return uint64_t(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

struct Addr {
    sockaddr_storage sa{};
    socklen_t len = 0;
    std::string key() const { return std::string(reinterpret_cast<const char*>(&sa), size_t(len)); }
};

struct Seat {
    bool used = false;
    Addr addr;
    std::string name;
    uint64_t last_ms = 0;
    uint64_t token = 0;  // the client's: rejoining with it (from any address) gets this seat back
    // Ping: the relay asks every second; the seat's ping is a high-typical one of the last 10 answers (the 8th of 10
    // from the lowest): one spike does not raise everyone's input delay (a late packet only pauses the game briefly).
    uint32_t ping_token = 0;
    uint64_t ping_sent_ms = 0;
    std::vector<uint16_t> pings;
    uint16_t ping_ms() const {
        if (pings.empty()) return 0xFFFF;
        std::vector<uint16_t> s = pings;
        std::sort(s.begin(), s.end());
        return s[std::min(s.size() - 1, s.size() * 8 / 10)];
    }
};

struct Room {
    Seat seats[kMaxSeats];
    uint32_t password = 0;
    uint8_t status = kRoomLobby;
    int host_seat = 0;
    uint64_t last_announce_ms = 0;
    uint8_t mask() const {
        uint8_t m = 0;
        for (int i = 0; i < kMaxSeats; i++)
            if (seats[i].used) m |= uint8_t(1u << i);
        return m;
    }
};

constexpr uint64_t kTimeoutMs = uint64_t(kSeatHoldSeconds + 5) * 1000;  // clients give up at 60 s

int g_sock = -1;
std::map<std::string, Room> g_rooms;
std::map<std::string, std::pair<std::string, int>> g_where;  // address -> room, seat

void send_to(const Addr& a, const std::vector<uint8_t>& b) {
    sendto(g_sock, reinterpret_cast<const char*>(b.data()), int(b.size()), 0, reinterpret_cast<const sockaddr*>(&a.sa), a.len);
}

std::vector<uint8_t> room_packet(const Room& r, int welcome_seat) {
    Writer w;
    w.u8(welcome_seat >= 0 ? kWelcome : kRoom);
    if (welcome_seat >= 0) w.u8(uint8_t(welcome_seat));
    w.u8(r.mask());
    for (const Seat& s : r.seats) w.str(s.used ? s.name : std::string(), kNameLen);
    w.u8(uint8_t(r.host_seat));
    for (const Seat& s : r.seats) w.u16(s.used ? s.ping_ms() : 0xFFFF);
    const uint64_t t = now_ms();
    for (const Seat& s : r.seats) {
        const uint64_t silent = s.used && t > s.last_ms ? (t - s.last_ms) / 1000 : 0;
        w.u8(uint8_t(silent >= uint64_t(kAwaySeconds) ? std::min<uint64_t>(silent, 255) : 0));
    }
    return w.b;
}

void announce(Room& r) {
    const auto b = room_packet(r, -1);
    for (const Seat& s : r.seats)
        if (s.used) send_to(s.addr, b);
    r.last_announce_ms = now_ms();
}

void remove_seat(const std::string& key) {
    auto it = g_where.find(key);
    if (it == g_where.end()) return;
    auto rit = g_rooms.find(it->second.first);
    const int seat = it->second.second;
    g_where.erase(it);
    if (rit == g_rooms.end()) return;
    Room& rm = rit->second;
    rm.seats[seat] = Seat{};
    std::printf("room %s: seat %d left\n", rit->first.c_str(), seat);
    if (rm.mask() == 0) {
        g_rooms.erase(rit);
        return;
    }
    if (seat == rm.host_seat)  // the longest-seated remaining player hosts the room
        for (int i = 0; i < kMaxSeats; i++)
            if (rm.seats[i].used) {
                rm.host_seat = i;
                break;
            }
    announce(rm);
}

void handle(const Addr& from, const uint8_t* p, size_t n) {
    if (n < 1 || n > kMaxPacket) return;
    const std::string key = from.key();
    auto where = g_where.find(key);
    Reader r(p, n);
    switch (r.u8()) {
    case kList: {
        if (r.u16() != kProtocol) return send_to(from, {kRefused, kWrongProtocol});
        Writer w;
        w.u8(kRooms);
        const size_t n = std::min<size_t>(g_rooms.size(), 30);
        w.u8(uint8_t(n));
        size_t i = 0;
        for (const auto& [name, rm] : g_rooms) {
            if (i++ >= n) break;
            w.str(name, kRoomLen);
            w.str(rm.seats[rm.host_seat].used ? rm.seats[rm.host_seat].name : std::string(), kNameLen);
            w.u8(rm.mask());
            w.u8(rm.password ? 1 : 0);
            w.u8(rm.status);
        }
        return send_to(from, w.b);
    }
    case kPong: {
        const uint32_t token = r.u32();
        if (r.bad || where == g_where.end()) return;
        Seat& st = g_rooms[where->second.first].seats[where->second.second];
        if (token != st.ping_token || !st.ping_sent_ms) return;
        st.pings.push_back(uint16_t(std::min<uint64_t>(now_ms() - st.ping_sent_ms, 5000)));
        if (st.pings.size() > 10) st.pings.erase(st.pings.begin());
        st.ping_sent_ms = 0;
        st.last_ms = now_ms();
        return;
    }
    case kStatus: {
        if (where == g_where.end()) return;
        Room& rm = g_rooms[where->second.first];
        if (where->second.second == rm.host_seat) rm.status = r.u8();
        return;
    }
    case kJoin: {
        const uint16_t proto = r.u16();
        const std::string room = r.str(kRoomLen), name = r.str(kNameLen);
        const uint32_t password = r.u32();
        const bool create = r.u8() != 0;
        const uint32_t tlo = r.u32(), thi = r.u32();
        const uint64_t token = uint64_t(thi) << 32 | tlo;
        const int want = r.u8();
        if (proto != kProtocol) return send_to(from, {kRefused, kWrongProtocol});
        if (r.bad || room.empty()) return;
        if (where != g_where.end()) {  // a resend: answer again
            Room& rm = g_rooms[where->second.first];
            rm.seats[where->second.second].last_ms = now_ms();
            return send_to(from, room_packet(rm, where->second.second));
        }
        const bool exists = g_rooms.count(room) != 0;
        if (!exists && !create) return send_to(from, {kRefused, kNoSuchRoom});
        Room& rm = g_rooms[room];
        if (!exists) rm.password = password;
        else if (rm.password && rm.password != password) return send_to(from, {kRefused, kWrongPassword});
        // Coming back after a drop (new address, or the old one forgotten): the same seat.
        if (token)
            for (int i = 0; i < kMaxSeats; i++) {
                Seat& st = rm.seats[i];
                if (!st.used || st.token != token) continue;
                g_where.erase(st.addr.key());
                st.addr = from;
                st.name = name;
                st.last_ms = now_ms();
                g_where[key] = {room, i};
                std::printf("room %s: seat %d back (%s)\n", room.c_str(), i, name.c_str());
                send_to(from, room_packet(rm, i));
                announce(rm);
                return;
            }
        int seat = want >= 0 && want < kMaxSeats && !rm.seats[want].used ? want : -1;
        for (int i = 0; i < kMaxSeats && seat < 0; i++)
            if (!rm.seats[i].used) seat = i;
        if (seat < 0) return send_to(from, {kRefused, kRoomFull});
        if (!exists || !rm.seats[rm.host_seat].used) rm.host_seat = seat;
        rm.seats[seat] = Seat{true, from, name, now_ms(), token};
        g_where[key] = {room, seat};
        std::printf("room %s: seat %d joined (%s)\n", room.c_str(), seat, name.c_str());
        send_to(from, room_packet(rm, seat));
        announce(rm);
        return;
    }
    case kData: {
        if (where == g_where.end()) return;
        Room& rm = g_rooms[where->second.first];
        const int seat = where->second.second;
        rm.seats[seat].last_ms = now_ms();
        std::vector<uint8_t> b;
        b.reserve(n + 1);
        b.push_back(kDataFrom);
        b.push_back(uint8_t(seat));
        b.insert(b.end(), p + 1, p + n);
        for (int i = 0; i < kMaxSeats; i++)
            if (i != seat && rm.seats[i].used) send_to(rm.seats[i].addr, b);
        return;
    }
    case kKeepalive:
        if (where != g_where.end()) g_rooms[where->second.first].seats[where->second.second].last_ms = now_ms();
        return;
    case kLeave: remove_seat(key); return;
    default: return;
    }
}

void expire() {
    const uint64_t t = now_ms();
    std::vector<std::string> gone;
    for (auto& [name, rm] : g_rooms) {
        for (const Seat& s : rm.seats)
            if (s.used && t - s.last_ms > kTimeoutMs) gone.push_back(s.addr.key());
        if (t - rm.last_announce_ms > 1000) {
            for (Seat& s : rm.seats) {
                if (!s.used) continue;
                Writer w;
                w.u8(kPing);
                w.u32(s.ping_token = uint32_t(t * 2654435761u) ^ uint32_t(s.last_ms));
                s.ping_sent_ms = t;
                send_to(s.addr, w.b);
            }
            announce(rm);
        }
    }
    for (const auto& k : gone) remove_seat(k);
}

}  // namespace

int main(int argc, char** argv) {
    int port = 27400;
    for (int i = 1; i < argc; i++)
        if (!std::strcmp(argv[i], "--port") && i + 1 < argc) port = std::atoi(argv[++i]);
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    // Dual-stack IPv6 where available, else IPv4.
    g_sock = int(socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP));
    bool bound = false;
    if (g_sock >= 0) {
        int off = 0;
        setsockopt(g_sock, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&off), sizeof off);
        sockaddr_in6 a{};
        a.sin6_family = AF_INET6;
        a.sin6_port = htons(uint16_t(port));
        a.sin6_addr = in6addr_any;
        bound = bind(g_sock, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
    }
    if (!bound) {
        g_sock = int(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
        if (g_sock < 0) return std::perror("socket"), 1;
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(uint16_t(port));
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(g_sock, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) return std::perror("bind"), 1;
    }
    timeval tv{1, 0};
    setsockopt(g_sock, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof tv);
    std::printf("fsr-relay: listening on UDP %d\n", port);
    std::fflush(stdout);
    uint8_t buf[kMaxPacket + 64];
    uint64_t last_expire = 0;
    while (true) {
        Addr from;
        from.len = sizeof from.sa;
        const auto n = recvfrom(g_sock, reinterpret_cast<char*>(buf), int(sizeof buf), 0, reinterpret_cast<sockaddr*>(&from.sa), &from.len);
        if (n > 0) handle(from, buf, size_t(n));
        if (now_ms() - last_expire > 500) {
            expire();
            last_expire = now_ms();
            std::fflush(stdout);
        }
    }
}
