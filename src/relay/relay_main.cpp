// kq9e-relay: the Four Swords Recomp relay. Players join a room by name; the relay passes each player's packets to the
// others in the room, and tells the players of a room where the others are so they can also talk directly (the relay
// stays the fallback). It never runs the game and stores nothing. One UDP port, plus an optional status page.
//
//   kq9e-relay [--port N]                 UDP port (default 27400)
//             [--status ADDR:PORT]       status page over HTTP, e.g. 127.0.0.1:27401 (off by default)
//             [--bans FILE]              addresses to refuse, one per line (a.b.c.d, a.b.c.d/n, IPv6, IPv6/n; # comments);
//                                        re-read when it changes
//             [--max-rooms N]            (default 500)
//             [--max-seats-per-ip N]     seats one address may hold across rooms (default 8)
//             [--max-new-rooms N]        rooms one address may create per minute (default 10)
//             [--max-pps N]              packets per second per address, averaged; more are dropped (default 1500)
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <map>
#include <random>
#include <string>
#include <sys/stat.h>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
using socklen_t = int;
#define close_sock closesocket
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#define close_sock ::close
#endif

#include "protocol.hpp"

using namespace kq9e::net;

namespace {

uint64_t now_ms() {
    using namespace std::chrono;
    return uint64_t(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

// ---- options ----
int g_port = 27400;
std::string g_status_addr;
std::string g_bans_file;
size_t g_max_rooms = 500;
int g_max_seats_per_ip = 8;
int g_max_new_rooms = 10;
double g_max_pps = 1500;

// ---- addresses ----
struct Addr {
    sockaddr_storage sa{};
    socklen_t len = 0;
    std::string key() const { return std::string(reinterpret_cast<const char*>(&sa), size_t(len)); }
    // The address as 16 bytes (IPv4 mapped) and the port.
    Endpoint endpoint() const {
        Endpoint e;
        if (sa.ss_family == AF_INET6) {
            const auto* a = reinterpret_cast<const sockaddr_in6*>(&sa);
            std::memcpy(e.ip, &a->sin6_addr, 16);
            e.port = ntohs(a->sin6_port);
        } else if (sa.ss_family == AF_INET) {
            const auto* a = reinterpret_cast<const sockaddr_in*>(&sa);
            e.ip[10] = e.ip[11] = 0xFF;
            std::memcpy(e.ip + 12, &a->sin_addr, 4);
            e.port = ntohs(a->sin_port);
        }
        return e;
    }
    std::string ip_key() const {  // the address without the port (limits and bans are per address)
        const Endpoint e = endpoint();
        return std::string(reinterpret_cast<const char*>(e.ip), 16);
    }
};

std::string ip_text(const std::string& ip16) {
    char buf[64] = "?";
    const auto* b = reinterpret_cast<const uint8_t*>(ip16.data());
    static const uint8_t mapped[12] = {0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xFF, 0xFF};
    if (std::memcmp(b, mapped, 12) == 0) std::snprintf(buf, sizeof buf, "%u.%u.%u.%u", b[12], b[13], b[14], b[15]);
    else inet_ntop(AF_INET6, b, buf, sizeof buf);
    return buf;
}

// ---- bans ----
struct Ban {
    uint8_t ip[16];
    int bits;  // prefix length over the 16 bytes
};
std::vector<Ban> g_bans;
time_t g_bans_mtime = 0;

bool parse_ban(std::string line, Ban& b) {
    const size_t hash = line.find('#');
    if (hash != std::string::npos) line.resize(hash);
    while (!line.empty() && std::isspace(uint8_t(line.back()))) line.pop_back();
    while (!line.empty() && std::isspace(uint8_t(line.front()))) line.erase(line.begin());
    if (line.empty()) return false;
    int bits = -1;
    const size_t slash = line.find('/');
    if (slash != std::string::npos) {
        bits = std::atoi(line.c_str() + slash + 1);
        line.resize(slash);
    }
    std::memset(b.ip, 0, 16);
    in_addr a4{};
    in6_addr a6{};
    if (inet_pton(AF_INET, line.c_str(), &a4) == 1) {
        b.ip[10] = b.ip[11] = 0xFF;
        std::memcpy(b.ip + 12, &a4, 4);
        b.bits = bits < 0 ? 128 : 96 + std::clamp(bits, 0, 32);
        return true;
    }
    if (inet_pton(AF_INET6, line.c_str(), &a6) == 1) {
        std::memcpy(b.ip, &a6, 16);
        b.bits = bits < 0 ? 128 : std::clamp(bits, 0, 128);
        return true;
    }
    std::printf("bans: cannot read \"%s\"\n", line.c_str());
    return false;
}

void load_bans() {
    if (g_bans_file.empty()) return;
    struct stat st{};
    if (stat(g_bans_file.c_str(), &st) != 0 || st.st_mtime == g_bans_mtime) return;
    g_bans_mtime = st.st_mtime;
    FILE* f = std::fopen(g_bans_file.c_str(), "r");
    if (!f) return;
    std::vector<Ban> bans;
    char line[256];
    while (std::fgets(line, sizeof line, f)) {
        Ban b;
        if (parse_ban(line, b)) bans.push_back(b);
    }
    std::fclose(f);
    g_bans = std::move(bans);
    std::printf("bans: %zu entries\n", g_bans.size());
}

bool banned(const std::string& ip16) {
    const auto* ip = reinterpret_cast<const uint8_t*>(ip16.data());
    for (const Ban& b : g_bans) {
        int bits = b.bits, i = 0;
        bool match = true;
        for (; bits >= 8; bits -= 8, i++)
            if (ip[i] != b.ip[i]) {
                match = false;
                break;
            }
        if (match && bits > 0) {
            const uint8_t m = uint8_t(0xFF << (8 - bits));
            match = (ip[i] & m) == (b.ip[i] & m);
        }
        if (match) return true;
    }
    return false;
}

// ---- per-address accounting ----
struct Source {
    double tokens = 0;
    uint64_t last_ms = 0;
    uint64_t dropped = 0, last_drop_log = 0;
    std::vector<uint64_t> rooms_made;  // times, last minute
};
std::map<std::string, Source> g_sources;

bool allow_packet(const std::string& ip) {
    Source& s = g_sources[ip];
    const uint64_t t = now_ms();
    if (!s.last_ms) s.tokens = g_max_pps * 2;
    s.tokens = std::min(g_max_pps * 2, s.tokens + double(t - s.last_ms) * g_max_pps / 1000.0);
    s.last_ms = t;
    if (s.tokens >= 1) {
        s.tokens -= 1;
        return true;
    }
    s.dropped++;
    if (t - s.last_drop_log > 60000) {
        s.last_drop_log = t;
        std::printf("limit: dropping packets from %s (%llu so far)\n", ip_text(ip).c_str(), (unsigned long long)s.dropped);
    }
    return false;
}

// ---- rooms ----
struct Seat {
    bool used = false;
    Addr addr;
    std::string name;
    uint64_t last_ms = 0;
    uint64_t token = 0;  // the client's: rejoining with it (from any address) gets this seat back
    Endpoint local;      // its address on its own network, as it reported it
    bool direct = false; // allows direct connections (kDirect): only then are its addresses shared, and only with
                         // players who allow them too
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
    uint32_t key = 0;  // given to the room's players for their direct packets
    uint8_t status = kRoomLobby;
    int host_seat = 0;
    uint64_t last_announce_ms = 0, created_ms = 0;
    std::map<uint64_t, uint64_t> kicked_tokens;  // token -> until
    std::map<std::string, uint64_t> kicked_ips;  // address -> until
    uint8_t mask() const {
        uint8_t m = 0;
        for (int i = 0; i < kMaxSeats; i++)
            if (seats[i].used) m |= uint8_t(1u << i);
        return m;
    }
};

constexpr uint64_t kTimeoutMs = uint64_t(kSeatHoldSeconds + 5) * 1000;  // clients give up at 60 s
constexpr uint64_t kKickTokenMs = 30 * 60 * 1000, kKickIpMs = 2 * 60 * 1000;

int g_sock = -1;
std::map<std::string, Room> g_rooms;
std::map<std::string, std::pair<std::string, int>> g_where;  // address -> room, seat
std::mt19937 g_rng{std::random_device{}()};
uint64_t g_start_ms = 0, g_packets = 0, g_bytes = 0;

void send_to(const Addr& a, const std::vector<uint8_t>& b) {
    sendto(g_sock, reinterpret_cast<const char*>(b.data()), int(b.size()), 0, reinterpret_cast<const sockaddr*>(&a.sa), a.len);
}

std::string clean(std::string s) {  // names shown to others: no control characters
    for (char& c : s)
        if (uint8_t(c) < 0x20 || c == 0x7F) c = ' ';
    return s;
}

int seats_of_ip(const std::string& ip) {
    int n = 0;
    for (const auto& [name, rm] : g_rooms)
        for (const Seat& s : rm.seats)
            if (s.used && s.addr.ip_key() == ip) n++;
    return n;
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

// Where the others in the room are, for direct packets: only to the room's own players, and a player's addresses
// only when both that player and the receiver allow direct connections (an address is not shared without consent).
std::vector<uint8_t> peers_packet(const Room& r, int to) {
    Writer w;
    w.u8(kPeers);
    w.u32(r.key);
    const bool receiver_ok = to >= 0 && to < kMaxSeats && r.seats[to].used && r.seats[to].direct;
    for (const Seat& s : r.seats) {
        const bool share = receiver_ok && s.used && s.direct;
        w.endpoint(share ? s.addr.endpoint() : Endpoint{});
        w.endpoint(share ? s.local : Endpoint{});
    }
    return w.b;
}

void announce(Room& r) {
    const auto b = room_packet(r, -1);
    for (int i = 0; i < kMaxSeats; i++)
        if (r.seats[i].used) {
            send_to(r.seats[i].addr, b);
            send_to(r.seats[i].addr, peers_packet(r, i));
        }
    r.last_announce_ms = now_ms();
}

void remove_seat(const std::string& key, const char* why) {
    auto it = g_where.find(key);
    if (it == g_where.end()) return;
    auto rit = g_rooms.find(it->second.first);
    const int seat = it->second.second;
    g_where.erase(it);
    if (rit == g_rooms.end()) return;
    Room& rm = rit->second;
    rm.seats[seat] = Seat{};
    std::printf("room %s: seat %d %s\n", rit->first.c_str(), seat, why);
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

void refuse(const Addr& to, Refusal why) { send_to(to, {kRefused, uint8_t(why)}); }

void handle(const Addr& from, const uint8_t* p, size_t n) {
    if (n < 1 || n > kMaxPacket) return;
    const std::string ip = from.ip_key();
    if (banned(ip)) {
        if (p[0] == kJoin || p[0] == kList) refuse(from, kBanned);
        return;
    }
    if (!allow_packet(ip)) return;
    g_packets++;
    g_bytes += n;
    const std::string key = from.key();
    auto where = g_where.find(key);
    Reader r(p, n);
    switch (r.u8()) {
    case kList: {
        if (r.u16() != kProtocol) return refuse(from, kWrongProtocol);
        Writer w;
        w.u8(kRooms);
        const size_t count = std::min<size_t>(g_rooms.size(), 30);
        w.u8(uint8_t(count));
        size_t i = 0;
        for (const auto& [name, rm] : g_rooms) {
            if (i++ >= count) break;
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
    case kLocalAddr: {
        const Endpoint e = r.endpoint();
        if (r.bad || where == g_where.end()) return;
        Seat& st = g_rooms[where->second.first].seats[where->second.second];
        if (st.direct) st.local = e;
        return;
    }
    case kDirect: {
        const bool on = r.u8() != 0;
        if (r.bad || where == g_where.end()) return;
        Room& rm = g_rooms[where->second.first];
        Seat& st = rm.seats[where->second.second];
        if (st.direct == on) return;
        st.direct = on;
        if (!on) st.local = {};
        announce(rm);  // everyone's view of who can be reached directly changes now
        return;
    }
    case kKick: {
        const int target = r.u8();
        if (r.bad || where == g_where.end() || target >= kMaxSeats) return;
        const std::string room = where->second.first;
        Room& rm = g_rooms[room];
        if (where->second.second != rm.host_seat || target == rm.host_seat || !rm.seats[target].used) return;
        Seat& st = rm.seats[target];
        const uint64_t t = now_ms();
        rm.kicked_tokens[st.token] = t + kKickTokenMs;
        rm.kicked_ips[st.addr.ip_key()] = t + kKickIpMs;
        const Addr victim = st.addr;
        refuse(victim, kKicked);
        std::printf("room %s: seat %d (%s) removed by the room host\n", room.c_str(), target, st.name.c_str());
        remove_seat(victim.key(), "removed");
        return;
    }
    case kJoin: {
        const uint16_t proto = r.u16();
        const std::string room = clean(r.str(kRoomLen)), name = clean(r.str(kNameLen));
        const uint32_t password = r.u32();
        const bool create = r.u8() != 0;
        const uint32_t tlo = r.u32(), thi = r.u32();
        const uint64_t token = uint64_t(thi) << 32 | tlo;
        const int want = r.u8();
        if (proto != kProtocol) return refuse(from, kWrongProtocol);
        if (r.bad || room.empty()) return;
        if (where != g_where.end()) {  // a resend: answer again
            Room& rm = g_rooms[where->second.first];
            rm.seats[where->second.second].last_ms = now_ms();
            send_to(from, room_packet(rm, where->second.second));
            return send_to(from, peers_packet(rm, where->second.second));
        }
        const uint64_t t = now_ms();
        const bool exists = g_rooms.count(room) != 0;
        if (!exists && !create) return refuse(from, kNoSuchRoom);
        if (!exists) {
            if (g_rooms.size() >= g_max_rooms) return refuse(from, kRelayBusy);
            auto& made = g_sources[ip].rooms_made;
            made.erase(std::remove_if(made.begin(), made.end(), [&](uint64_t m) { return t - m > 60000; }), made.end());
            if (int(made.size()) >= g_max_new_rooms) return refuse(from, kTooMany);
        } else {
            Room& rm = g_rooms[room];
            if (rm.password && rm.password != password) return refuse(from, kWrongPassword);
            auto kt = rm.kicked_tokens.find(token);
            auto ki = rm.kicked_ips.find(ip);
            if ((token && kt != rm.kicked_tokens.end() && kt->second > t) || (ki != rm.kicked_ips.end() && ki->second > t))
                return refuse(from, kKicked);
            // Coming back after a drop (new address, or the old one forgotten): the same seat.
            if (token)
                for (int i = 0; i < kMaxSeats; i++) {
                    Seat& st = rm.seats[i];
                    if (!st.used || st.token != token) continue;
                    g_where.erase(st.addr.key());
                    st.addr = from;
                    st.direct = false;  // it says again (kDirect) once back
                    st.local = {};
                    st.name = name;
                    st.last_ms = t;
                    g_where[key] = {room, i};
                    std::printf("room %s: seat %d back (%s)\n", room.c_str(), i, name.c_str());
                    send_to(from, room_packet(rm, i));
                    announce(rm);
                    return;
                }
        }
        if (seats_of_ip(ip) >= g_max_seats_per_ip) return refuse(from, kTooMany);
        Room& rm = g_rooms[room];
        if (!exists) {
            rm.password = password;
            rm.key = uint32_t(g_rng()) | 1;
            rm.created_ms = t;
            g_sources[ip].rooms_made.push_back(t);
        }
        int seat = want >= 0 && want < kMaxSeats && !rm.seats[want].used ? want : -1;
        for (int i = 0; i < kMaxSeats && seat < 0; i++)
            if (!rm.seats[i].used) seat = i;
        if (seat < 0) return refuse(from, kRoomFull);
        if (!exists || !rm.seats[rm.host_seat].used) rm.host_seat = seat;
        Seat st;
        st.used = true;
        st.addr = from;
        st.name = name;
        st.last_ms = t;
        st.token = token;
        rm.seats[seat] = st;
        g_where[key] = {room, seat};
        std::printf("room %s: seat %d joined (%s)\n", room.c_str(), seat, name.c_str());
        send_to(from, room_packet(rm, seat));
        announce(rm);
        return;
    }
    case kData:
    case kDataTo: {
        if (where == g_where.end()) return;
        Room& rm = g_rooms[where->second.first];
        const int seat = where->second.second;
        rm.seats[seat].last_ms = now_ms();
        uint8_t to = 0xFF;
        const uint8_t* body = p + 1;
        size_t len = n - 1;
        if (p[0] == kDataTo) {
            if (n < 2) return;
            to = p[1];
            body++;
            len--;
        }
        std::vector<uint8_t> b;
        b.reserve(len + 2);
        b.push_back(kDataFrom);
        b.push_back(uint8_t(seat));
        b.insert(b.end(), body, body + len);
        for (int i = 0; i < kMaxSeats; i++)
            if (i != seat && rm.seats[i].used && (to & (1u << i))) send_to(rm.seats[i].addr, b);
        return;
    }
    case kKeepalive:
        if (where != g_where.end()) g_rooms[where->second.first].seats[where->second.second].last_ms = now_ms();
        return;
    case kLeave: remove_seat(key, "left"); return;
    default: return;
    }
}

void expire() {
    const uint64_t t = now_ms();
    std::vector<std::string> gone;
    for (auto& [name, rm] : g_rooms) {
        for (const Seat& s : rm.seats)
            if (s.used && t - s.last_ms > kTimeoutMs) gone.push_back(s.addr.key());
        for (auto it = rm.kicked_tokens.begin(); it != rm.kicked_tokens.end();)
            it = it->second < t ? rm.kicked_tokens.erase(it) : std::next(it);
        for (auto it = rm.kicked_ips.begin(); it != rm.kicked_ips.end();)
            it = it->second < t ? rm.kicked_ips.erase(it) : std::next(it);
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
    for (const auto& k : gone) remove_seat(k, "timed out");
    for (auto it = g_sources.begin(); it != g_sources.end();) {  // forget quiet addresses
        auto& made = it->second.rooms_made;
        made.erase(std::remove_if(made.begin(), made.end(), [&](uint64_t m) { return t - m > 60000; }), made.end());
        it = (t - it->second.last_ms > 120000 && made.empty()) ? g_sources.erase(it) : std::next(it);
    }
}

// ---- status page ----
int g_http = -1;

std::string html_escape(const std::string& s) {
    std::string o;
    for (char c : s) {
        switch (c) {
        case '<': o += "&lt;"; break;
        case '>': o += "&gt;"; break;
        case '&': o += "&amp;"; break;
        case '"': o += "&quot;"; break;
        default: o += c;
        }
    }
    return o;
}

std::string json_escape(const std::string& s) {
    std::string o;
    for (char c : s) {
        if (c == '"' || c == '\\') o += '\\', o += c;
        else if (uint8_t(c) < 0x20) o += ' ';
        else o += c;
    }
    return o;
}

std::string status_json() {
    const uint64_t t = now_ms();
    std::string o = "{\"uptime_s\":" + std::to_string((t - g_start_ms) / 1000) + ",\"rooms\":[";
    bool first = true;
    int players = 0;
    for (const auto& [name, rm] : g_rooms) {
        o += first ? "" : ",";
        first = false;
        o += "{\"name\":\"" + json_escape(name) + "\",\"locked\":" + (rm.password ? "true" : "false") +
             ",\"playing\":" + (rm.status == kRoomPlaying ? "true" : "false") + ",\"age_s\":" +
             std::to_string((t - rm.created_ms) / 1000) + ",\"players\":[";
        bool f2 = true;
        for (int i = 0; i < kMaxSeats; i++) {
            const Seat& s = rm.seats[i];
            if (!s.used) continue;
            players++;
            const uint64_t silent = t > s.last_ms ? (t - s.last_ms) / 1000 : 0;
            o += f2 ? "" : ",";
            f2 = false;
            o += "{\"seat\":" + std::to_string(i) + ",\"name\":\"" + json_escape(s.name) + "\",\"host\":" +
                 (i == rm.host_seat ? "true" : "false") + ",\"ping_ms\":" +
                 (s.ping_ms() == 0xFFFF ? std::string("null") : std::to_string(s.ping_ms())) + ",\"away_s\":" +
                 std::to_string(silent >= uint64_t(kAwaySeconds) ? silent : 0) + "}";
        }
        o += "]}";
    }
    o += "],\"players\":" + std::to_string(players) + ",\"packets\":" + std::to_string(g_packets) +
         ",\"bytes\":" + std::to_string(g_bytes) + ",\"protocol\":" + std::to_string(kProtocol) + "}";
    return o;
}

std::string status_html() {
    const uint64_t t = now_ms();
    int players = 0;
    for (const auto& [name, rm] : g_rooms) players += __builtin_popcount(rm.mask());
    std::string o =
        "<!DOCTYPE html><html><head><meta charset=\"utf-8\"><meta http-equiv=\"refresh\" content=\"5\">"
        "<meta name=\"viewport\" content=\"width=device-width,initial-scale=1\"><title>kq9e-relay</title><style>"
        "body{font:14px system-ui,sans-serif;margin:2em;background:#111;color:#ddd}table{border-collapse:collapse;"
        "margin:.5em 0 1.5em}td,th{padding:.25em .8em;border-bottom:1px solid #333;text-align:left}"
        "th{color:#999;font-weight:normal}h2{font-size:1.05em;margin:1em 0 .2em}.d{color:#888}</style></head><body>";
    o += "<h1>Four Swords relay</h1><p class=\"d\">" + std::to_string(g_rooms.size()) + " rooms, " +
         std::to_string(players) + " players. Up " + std::to_string((t - g_start_ms) / 3600000) + " h " +
         std::to_string((t - g_start_ms) / 60000 % 60) + " min. Protocol " + std::to_string(kProtocol) +
         ". Refreshes every 5 s. <a href=\"/status.json\" style=\"color:#8ac\">JSON</a></p>";
    for (const auto& [name, rm] : g_rooms) {
        o += "<h2>" + html_escape(name) + (rm.password ? " &#128274;" : "") +
             (rm.status == kRoomPlaying ? " <span class=\"d\">(playing)</span>" : "") +
             "</h2><table><tr><th>Seat</th><th>Player</th><th>Ping</th><th></th></tr>";
        for (int i = 0; i < kMaxSeats; i++) {
            const Seat& s = rm.seats[i];
            if (!s.used) continue;
            const uint64_t silent = t > s.last_ms ? (t - s.last_ms) / 1000 : 0;
            o += "<tr><td>" + std::to_string(i + 1) + "</td><td>" + html_escape(s.name) + "</td><td>" +
                 (s.ping_ms() == 0xFFFF ? std::string("...") : std::to_string(s.ping_ms()) + " ms") + "</td><td>" +
                 (i == rm.host_seat ? "room host " : "") +
                 (silent >= uint64_t(kAwaySeconds) ? "away " + std::to_string(silent) + " s" : "") + "</td></tr>";
        }
        o += "</table>";
    }
    if (g_rooms.empty()) o += "<p class=\"d\">No rooms right now.</p>";
    return o + "</body></html>";
}

bool open_status() {
    if (g_status_addr.empty()) return true;
    std::string host = "127.0.0.1", port = g_status_addr;
    const size_t colon = g_status_addr.rfind(':');
    if (colon != std::string::npos) {
        host = g_status_addr.substr(0, colon);
        port = g_status_addr.substr(colon + 1);
    }
    if (host.size() > 1 && host.front() == '[') host = host.substr(1, host.size() - 2);
    if (host == "localhost") host = "127.0.0.1";
    addrinfo hints{}, *res = nullptr;
    hints.ai_socktype = SOCK_STREAM;
    // Numbers only: no name lookup (the static relay runs in an empty container, without the system's resolver).
    hints.ai_flags = AI_PASSIVE | AI_NUMERICHOST | AI_NUMERICSERV;
    if (getaddrinfo(host.c_str(), port.c_str(), &hints, &res) != 0 || !res) return false;
    g_http = int(socket(res->ai_family, SOCK_STREAM, IPPROTO_TCP));
    int one = 1;
    if (g_http >= 0) setsockopt(g_http, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof one);
    const bool ok = g_http >= 0 && bind(g_http, res->ai_addr, socklen_t(res->ai_addrlen)) == 0 && listen(g_http, 8) == 0;
    freeaddrinfo(res);
    if (!ok) {
        g_http = -1;
        return false;
    }
    std::printf("kq9e-relay: status page on http://%s/\n", g_status_addr.c_str());
    return true;
}

void serve_status() {
    const int c = int(accept(g_http, nullptr, nullptr));
    if (c < 0) return;
#ifdef _WIN32
    DWORD tv = 300;
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof tv);
    setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof tv);
#else
    timeval tv{0, 300000};
    setsockopt(c, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&tv), sizeof tv);
    setsockopt(c, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&tv), sizeof tv);
#endif
    char req[1024];
    const auto n = recv(c, req, int(sizeof req - 1), 0);
    std::string path = "/";
    if (n > 0) {
        req[n] = 0;
        const char* sp = std::strchr(req, ' ');
        if (sp) {
            const char* e = std::strchr(sp + 1, ' ');
            if (e) path.assign(sp + 1, e);
        }
    }
    const bool json = path == "/status.json", page = path == "/";
    const std::string body = json ? status_json() : page ? status_html() : std::string("not found");
    const std::string all = std::string("HTTP/1.0 ") + (json || page ? "200 OK" : "404 Not Found") +
                            "\r\nContent-Type: " + (json ? "application/json" : "text/html; charset=utf-8") +
                            "\r\nCache-Control: no-store\r\nContent-Length: " + std::to_string(body.size()) +
                            "\r\nConnection: close\r\n\r\n" + body;
    send(c, all.data(), int(all.size()), 0);
    close_sock(c);
}

}  // namespace

int main(int argc, char** argv) {
    for (int i = 1; i < argc; i++) {
        const std::string a = argv[i];
        const bool more = i + 1 < argc;
        if (a == "--port" && more) g_port = std::atoi(argv[++i]);
        else if (a == "--status" && more) g_status_addr = argv[++i];
        else if (a == "--bans" && more) g_bans_file = argv[++i];
        else if (a == "--max-rooms" && more) g_max_rooms = size_t(std::atoi(argv[++i]));
        else if (a == "--max-seats-per-ip" && more) g_max_seats_per_ip = std::atoi(argv[++i]);
        else if (a == "--max-new-rooms" && more) g_max_new_rooms = std::atoi(argv[++i]);
        else if (a == "--max-pps" && more) g_max_pps = std::atof(argv[++i]);
        else {
            std::printf("usage: kq9e-relay [--port N] [--status ADDR:PORT] [--bans FILE] [--max-rooms N]\n"
                        "                 [--max-seats-per-ip N] [--max-new-rooms N] [--max-pps N]\n");
            return a == "--help" || a == "-h" ? 0 : 2;
        }
    }
#ifdef _WIN32
    WSADATA wsa;
    WSAStartup(MAKEWORD(2, 2), &wsa);
#endif
    g_start_ms = now_ms();
    // Dual-stack IPv6 where available, else IPv4.
    g_sock = int(socket(AF_INET6, SOCK_DGRAM, IPPROTO_UDP));
    bool bound = false;
    if (g_sock >= 0) {
        int off = 0;
        setsockopt(g_sock, IPPROTO_IPV6, IPV6_V6ONLY, reinterpret_cast<const char*>(&off), sizeof off);
        sockaddr_in6 a{};
        a.sin6_family = AF_INET6;
        a.sin6_port = htons(uint16_t(g_port));
        a.sin6_addr = in6addr_any;
        bound = bind(g_sock, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
    }
    if (!bound) {
        g_sock = int(socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP));
        if (g_sock < 0) return std::perror("socket"), 1;
        sockaddr_in a{};
        a.sin_family = AF_INET;
        a.sin_port = htons(uint16_t(g_port));
        a.sin_addr.s_addr = htonl(INADDR_ANY);
        if (bind(g_sock, reinterpret_cast<sockaddr*>(&a), sizeof a) != 0) return std::perror("bind"), 1;
    }
    if (!open_status()) std::printf("kq9e-relay: cannot open the status page on %s\n", g_status_addr.c_str());
    load_bans();
    std::printf("kq9e-relay: listening on UDP %d\n", g_port);
    std::fflush(stdout);
    uint8_t buf[kMaxPacket + 64];
    uint64_t last_expire = 0, last_bans = 0;
    while (true) {
        fd_set fds;
        FD_ZERO(&fds);
        FD_SET(g_sock, &fds);
        int top = g_sock;
        if (g_http >= 0) {
            FD_SET(g_http, &fds);
            top = std::max(top, g_http);
        }
        timeval tv{0, 200000};
        const int ready = select(top + 1, &fds, nullptr, nullptr, &tv);
        if (ready > 0 && FD_ISSET(g_sock, &fds))
            for (int k = 0; k < 256; k++) {  // drain, but keep the timers going under load
                if (k) {
                    fd_set again;
                    FD_ZERO(&again);
                    FD_SET(g_sock, &again);
                    timeval zero{0, 0};
                    if (select(g_sock + 1, &again, nullptr, nullptr, &zero) <= 0) break;
                }
                Addr from;
                from.len = sizeof from.sa;
                const auto n = recvfrom(g_sock, reinterpret_cast<char*>(buf), int(sizeof buf), 0,
                                        reinterpret_cast<sockaddr*>(&from.sa), &from.len);
                if (n <= 0) break;
                handle(from, buf, size_t(n));
            }
        if (ready > 0 && g_http >= 0 && FD_ISSET(g_http, &fds)) serve_status();
        const uint64_t t = now_ms();
        if (t - last_expire > 500) {
            expire();
            last_expire = t;
            std::fflush(stdout);
        }
        if (t - last_bans > 5000) {
            load_bans();
            last_bans = t;
        }
    }
}
