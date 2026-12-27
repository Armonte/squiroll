#include <winsock2.h>
#include <ws2tcpip.h>
#include <mstcpip.h>
#include <windows.h>

#include <algorithm>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <string.h>
#include <string>
#include <thread>
#include <vector>

#include <weyvelength.h>

#ifndef SIO_UDP_CONNRESET
#define SIO_UDP_CONNRESET _WSAIOW(IOC_VENDOR, 12)
#endif

#include "room.h"
#include "config.h"
#include "log.h"

SOCKET get_punch_socket();   // lobby.cpp

namespace room {
namespace {

constexpr char GAME_ID[] = "th155";       // listing slot "game"
constexpr size_t MAX_PEERS = 8;           // the opponent and 7 viewers
constexpr uint32_t MAX_DATAGRAM = 16384;  // more than the game ever sends at once
constexpr uint32_t MAX_PAYLOAD = 1000;    // below Weyvelength's 1024 with our header
constexpr ULONGLONG HEARTBEAT_MS = 10000; // home routers forget an idle connection
constexpr ULONGLONG SERVER_SILENT_MS = 30000;
constexpr ULONGLONG LIST_MS = 3000;

// First byte of every datagram between two players.
enum Frame : uint8_t {
    Whole = 0,      // payload
    Fragment = 1,   // id, index, count, payload
    Hello = 2,      // opens the link
};

enum class Mode { Host, Join, Browse };

struct Shared {
    std::atomic<bool> stop{false};
    std::atomic<bool> playing{false};   // Host: set by the game. Join: read from the room
    std::atomic<bool> relayed{false};
    std::atomic<int> state{Connecting};
    std::atomic<const char*> error{""};
    std::atomic<uint16_t> port{0};
    std::atomic<uint16_t> game_port{0}; // Host: where the game listens
    std::atomic<ULONGLONG> wanted{0};   // Browse: when the list was last on screen
    std::mutex lock;
    std::string code;                   // under lock
    std::vector<Game> games;            // under lock
    bool have_games = false;            // under lock

    void fail(const char* why) {
        error = why;
        state = Failed;
    }
};

std::string convert(const std::string& text, UINT from, UINT to) {
    wchar_t wide[256];
    char out[512];
    const int n = MultiByteToWideChar(from, 0, text.data(), (int)text.size(), wide, 256);
    const int m = n > 0 ? WideCharToMultiByte(to, 0, wide, n, out, sizeof(out), nullptr, nullptr) : 0;
    return std::string(out, m > 0 ? m : 0);
}

// The game's text drawing reads lead bytes blindly, so nothing half or unprintable.
std::string display_name(const char* text, uint32_t len) {
    std::string name = convert(std::string(text, std::min<uint32_t>(len, 128)), CP_UTF8, 932);
    std::string out;
    for (size_t i = 0; i < name.size() && out.size() < 30; ++i) {
        const uint8_t c = (uint8_t)name[i];
        if (IsDBCSLeadByteEx(932, c)) {
            if (i + 1 >= name.size()) break;
            out += name[i++];
            out += name[i];
        } else if (c >= 0x20 && c != 0x7F) {
            out += c == '\\' ? '/' : name[i];   // "\n" is a line break to the game
        }
    }
    return out.empty() ? "?" : out;
}

sockaddr_in loopback(uint16_t port) {
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    return a;
}

SOCKET open_loopback(uint16_t* port = nullptr) {
    SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (s == INVALID_SOCKET) return s;
    sockaddr_in a = loopback(0);
    int len = sizeof(a);
    u_long nonblocking = 1;
    BOOL off = FALSE;
    DWORD bytes = 0;
    if (bind(s, (sockaddr*)&a, sizeof(a)) || getsockname(s, (sockaddr*)&a, &len) || ioctlsocket(s, FIONBIO, &nonblocking)) {
        closesocket(s);
        return INVALID_SOCKET;
    }
    // Without this a send to a closed port makes the next receive fail.
    WSAIoctl(s, SIO_UDP_CONNRESET, &off, sizeof(off), nullptr, 0, &bytes, nullptr, nullptr);
    int buffer = 256 * 1024;
    setsockopt(s, SOL_SOCKET, SO_RCVBUF, (const char*)&buffer, sizeof(buffer));
    if (port) *port = ntohs(a.sin_port);
    return s;
}

// One remote player.
struct Peer {
    SOCKET sock = INVALID_SOCKET;
    uint16_t port = 0;
    sockaddr_in game{};       // where the game listens to this player
    bool game_known = false;
    bool left = false;        // not in the room any more; kept while the link works
    std::string route;        // kinds of address in use, for the log
    uint8_t next_id = 0;
    // the datagram being put together again
    uint8_t frag_id = 0;
    uint8_t frag_count = 0;
    uint32_t frag_have = 0;   // one bit per fragment
    std::vector<uint8_t> frag_data;
    size_t frag_size = 0;

    ~Peer() { if (sock != INVALID_SOCKET) closesocket(sock); }
};

struct Session {
    std::shared_ptr<Shared> shared;
    Mode mode;
    std::string name, code, server;
    uint16_t server_port = 0;
    bool listed = false, viewers = false;

    WeyveClient* client = nullptr;
    std::map<uint32_t, std::unique_ptr<Peer>> peers;
    SOCKET wake_sock = INVALID_SOCKET;
    sockaddr_in wake_addr{};
    std::atomic<bool> wake_pending{false};
    bool server_up = false;
    uint32_t host_id = 0;
    bool was_playing = false;
    ULONGLONG last_beat = 0, last_pong = 0, last_list = 0, last_routes = 0;

    // juice's threads
    static void wake(void* user) {
        Session* self = (Session*)user;
        if (self->wake_pending.exchange(true)) return;
        const char byte = 0;
        sendto(self->wake_sock, &byte, 1, 0, (const sockaddr*)&self->wake_addr, sizeof(self->wake_addr));
    }

    Peer* peer(uint32_t id) {
        auto it = peers.find(id);
        if (it != peers.end()) return it->second.get();
        if (peers.size() >= MAX_PEERS) return nullptr;
        auto p = std::make_unique<Peer>();
        p->sock = open_loopback(&p->port);
        if (p->sock == INVALID_SOCKET) {
            log_printf("[room] no local socket: %d\n", WSAGetLastError());
            return nullptr;
        }
        if (mode == Mode::Host) {
            p->game = loopback(shared->game_port);
            p->game_known = true;
        }
        return peers.emplace(id, std::move(p)).first->second.get();
    }

    // game -> other player
    void forward_out(uint32_t id, Peer& p) {
        uint8_t in[MAX_DATAGRAM], out[MAX_PAYLOAD + 4];
        for (int budget = 64; budget > 0; --budget) {
            sockaddr_in from{};
            int from_len = sizeof(from);
            const int n = recvfrom(p.sock, (char*)in, sizeof(in), 0, (sockaddr*)&from, &from_len);
            if (n <= 0) return;
            if (mode == Mode::Join) {
                p.game = from;
                p.game_known = true;
            } else if (from.sin_port != p.game.sin_port) continue;
            if ((uint32_t)n <= MAX_PAYLOAD) {
                out[0] = Whole;
                memcpy(out + 1, in, n);
                weyve_send_p2p(client, id, out, n + 1);
                continue;
            }
            const uint8_t count = (uint8_t)((n + MAX_PAYLOAD - 1) / MAX_PAYLOAD);
            const uint8_t frag = ++p.next_id;
            for (uint8_t i = 0; i < count; ++i) {
                const uint32_t at = i * MAX_PAYLOAD;
                const uint32_t size = std::min<uint32_t>(MAX_PAYLOAD, n - at);
                out[0] = Fragment; out[1] = frag; out[2] = i; out[3] = count;
                memcpy(out + 4, in + at, size);
                weyve_send_p2p(client, id, out, size + 4);
            }
        }
    }

    void to_game(Peer& p, const uint8_t* data, size_t size) {
        if (p.game_known && size)
            sendto(p.sock, (const char*)data, (int)size, 0, (const sockaddr*)&p.game, sizeof(p.game));
    }

    // other player -> game
    void forward_in(uint32_t from, const uint8_t* data, uint32_t len) {
        if (!len) return;
        if (mode == Mode::Join && from != host_id) return;
        Peer* p = peer(from);
        if (!p) return;
        if (data[0] == Whole) return to_game(*p, data + 1, len - 1);
        if (data[0] != Fragment || len <= 4) return;
        const uint8_t id = data[1], index = data[2], count = data[3];
        const uint32_t size = len - 4;
        const bool last = index + 1 == count;
        if (count < 2 || count > (MAX_DATAGRAM + MAX_PAYLOAD - 1) / MAX_PAYLOAD || index >= count
            || size > MAX_PAYLOAD || (!last && size != MAX_PAYLOAD)) return;
        if (!p->frag_have || p->frag_id != id || p->frag_count != count) {
            p->frag_id = id;
            p->frag_count = count;
            p->frag_have = 0;
            p->frag_data.resize(count * MAX_PAYLOAD);
        }
        memcpy(&p->frag_data[index * MAX_PAYLOAD], data + 4, size);
        p->frag_have |= 1u << index;
        if (last) p->frag_size = index * MAX_PAYLOAD + size;
        if (p->frag_have == (1u << count) - 1) {
            p->frag_have = 0;
            to_game(*p, p->frag_data.data(), p->frag_size);
        }
    }

    bool connect() {
        if (client) weyve_client_destroy(client);
        client = weyve_client_create();
        weyve_set_wake(client, wake, this);
        server_up = weyve_connect(client, server.c_str(), server_port);
        if (!server_up || shared->stop) return false;
        last_pong = last_beat = GetTickCount64();
        last_list = 0;
        host_id = 0;
        was_playing = false;
        if (mode != Mode::Browse) {
            const std::string utf8 = convert(name, 932, CP_UTF8);
            weyve_set_name(client, utf8.c_str());
        }
        if (mode == Mode::Host) weyve_create_room(client);
        if (mode == Mode::Join) weyve_join_room(client, code.c_str(), "");
        return true;
    }

    void publish_state() {
        weyve_set_room_listing(client, "st", shared->playing ? "play" : "open");
    }

    void read_games() {
        std::vector<Game> games;
        const uint32_t count = weyve_room_list_count(client);
        for (uint32_t i = 0; i < count && games.size() < 64; ++i) {
            const auto slot = [&](const char* key) {
                uint32_t len = 0;
                const char* text = weyve_room_list_listing(client, i, key, &len);
                return text ? std::string(text, len) : std::string();
            };
            uint32_t len = 0;
            const char* id = weyve_room_list_id(client, i, &len);
            if (!id || len > 16 || !weyve_room_list_joinable(client, i) || slot("game") != GAME_ID) continue;
            const std::string host = slot("host");
            games.push_back({std::string(id, len), display_name(host.data(), (uint32_t)host.size()),
                             slot("st") == "play", slot("watch") == "1"});
        }
        // Games to join first.
        std::stable_sort(games.begin(), games.end(), [](const Game& a, const Game& b) { return a.playing < b.playing; });
        std::lock_guard<std::mutex> guard(shared->lock);
        shared->games = std::move(games);
        shared->have_games = true;
    }

    void on_event(const WeyveEvent& e) {
        switch (e.type) {
            case WEYVE_EVENT_HEARTBEAT:
                last_pong = GetTickCount64();
                break;
            case WEYVE_EVENT_ROOM_ID_ASSIGNED: {
                {
                    std::lock_guard<std::mutex> guard(shared->lock);
                    shared->code.assign(e.data.room_assigned.id, e.data.room_assigned.id_len);
                }
                if (mode == Mode::Host) {
                    const std::string utf8 = convert(name, 932, CP_UTF8);
                    weyve_set_room_listing(client, "game", GAME_ID);
                    weyve_set_room_listing(client, "host", utf8.empty() ? "?" : utf8.c_str());
                    weyve_set_room_listing(client, "watch", viewers ? "1" : "0");
                    publish_state();
                    if (listed) weyve_set_room_listed(client, true);
                    log_printf("[room] open%s\n", listed ? ", in the games list" : "");
                }
                shared->state = Open;
                break;
            }
            case WEYVE_EVENT_ROOM_ERROR:
                log_printf("[room] server error %d\n", (int)e.data.room_error.code);
                if (mode == Mode::Join && !host_id)
                    shared->fail(e.data.room_error.code == WEYVE_ROOM_ERROR_NO_SUCH_ROOM ? "room_code" : "room_closed");
                break;
            case WEYVE_EVENT_HOST_CHANGED:
                if (mode != Mode::Join) break;
                if (!host_id) {
                    host_id = e.data.host_changed.id;
                    if (host_id == weyve_id(client)) return shared->fail("room_closed");
                    const uint8_t hello = Hello;
                    if (!peer(host_id)) return shared->fail("room_link");
                    weyve_send_p2p(client, host_id, &hello, 1);
                } else if (shared->state != Linked) shared->fail("room_closed");   // the host left
                break;
            case WEYVE_EVENT_PEER_LEFT: {
                auto it = peers.find(e.data.peer_left.id);
                if (it != peers.end()) it->second->left = true;
                break;
            }
            case WEYVE_EVENT_ROOM_LIST:
                read_games();
                break;
            default:
                break;
        }
    }

    std::string listing(const char* key) {
        uint32_t len = 0;
        const char* text = weyve_room_listing(client, key, &len);
        return text ? std::string(text, len) : std::string();
    }

    // The route can still get better after the link is up (relay first, then direct).
    void check_routes() {
        bool relayed = false;
        for (auto& [id, p] : peers) {
            char local[16] = "", remote[16] = "";
            if (!weyve_peer_route(client, id, local, sizeof(local), remote, sizeof(remote))) continue;
            relayed |= !strncmp(local, "relay", 5) || !strncmp(remote, "relay", 5);
            const std::string route = std::string(local) + "/" + remote;
            if (route != p->route) log_printf("[room] player %u: %s\n", id, route.c_str());
            p->route = route;
        }
        shared->relayed = relayed;
    }

    void check_links() {
        for (auto it = peers.begin(); it != peers.end();) {
            const WeyveLinkState link = weyve_peer_link_state(client, it->first);
            if (mode == Mode::Join && shared->state != Linked) {
                if (link == WEYVE_LINK_UP) {
                    // The server is shared with other games.
                    if (listing("game") != GAME_ID) return shared->fail("room_code");
                    shared->playing = listing("st") == "play";
                    shared->port = it->second->port;
                    shared->state = Linked;
                } else if (link == WEYVE_LINK_GAVE_UP) shared->fail("room_link");
            }
            if (mode == Mode::Host && it->second->left && link != WEYVE_LINK_UP) it = peers.erase(it);
            else ++it;
        }
    }

    bool any_link() {
        for (auto& [id, p] : peers)
            if (weyve_peer_connected(client, id)) return true;
        return false;
    }

    void wait() {
        fd_set set;
        FD_ZERO(&set);
        FD_SET(wake_sock, &set);
        for (auto& [id, p] : peers) FD_SET(p->sock, &set);
        // Everything between players wakes this up; only the room server is polled.
        timeval timeout{0, 15000};
        if (select(0, &set, nullptr, nullptr, &timeout) <= 0) return;
        if (FD_ISSET(wake_sock, &set)) {
            char drop[16];
            wake_pending = false;
            while (recv(wake_sock, drop, sizeof(drop), 0) > 0) {}
        }
        for (auto& [id, p] : peers)
            if (FD_ISSET(p->sock, &set)) forward_out(id, *p);
    }

    void step() {
        const ULONGLONG now = GetTickCount64();
        const bool up = weyve_poll(client);
        if (server_up && !up) log_printf("[room] lost the room server\n");
        server_up = up;

        WeyveEvent e;
        while (weyve_next(client, &e)) on_event(e);
        uint32_t from = 0, len = 0;
        while (const uint8_t* data = weyve_next_p2p(client, &from, &len)) forward_in(from, data, len);
        check_links();
        if (now - last_routes >= 250) {
            last_routes = now;
            check_routes();
        }
        if (!server_up) return;

        if (now - last_beat >= HEARTBEAT_MS) {
            last_beat = now;
            weyve_send_heartbeat(client, now);
        }
        if (mode == Mode::Host && shared->state == Open && shared->playing && !was_playing) {
            was_playing = true;
            publish_state();
            if (!viewers) weyve_set_room_joinable(client, false);
        }
        if (mode == Mode::Browse && now - last_list >= LIST_MS) {
            last_list = now;
            const WeyveRoomFilter filter{"game", WEYVE_FILTER_EQUALS, GAME_ID};
            weyve_list_rooms(client, &filter, 1);
        }
    }

    bool wanted() {
        if (shared->stop) return false;
        return mode != Mode::Browse || GetTickCount64() - shared->wanted < 10000;
    }

    void run() {
        wake_sock = open_loopback();
        int len = sizeof(wake_addr);
        if (wake_sock == INVALID_SOCKET || getsockname(wake_sock, (sockaddr*)&wake_addr, &len))
            return shared->fail("room_server");
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);

        bool ever = false;
        while (wanted() && shared->state != Failed) {
            if (!connect()) {
                if (shared->stop) break;
                if (!ever) {
                    log_printf("[room] cannot reach the room server\n");
                    shared->fail("room_server");
                    break;
                }
                for (int i = 0; i < 30 && wanted(); ++i) Sleep(100);
                continue;
            }
            ever = true;
            while (wanted() && shared->state != Failed) {
                wait();
                step();
                const bool silent = GetTickCount64() - last_pong > SERVER_SILENT_MS;
                // A running match does not need the server; without one, start over.
                if ((!server_up || silent) && !any_link()) break;
            }
            if (shared->stop || shared->state == Failed) break;
            if (mode == Mode::Join) { shared->fail("room_server"); break; }
            peers.clear();
            shared->state = Connecting;
        }
        // The other side is told at once instead of waiting for silence.
        if (client && server_up) {
            weyve_leave_room(client);
            weyve_poll(client);
        }
        if (client) weyve_client_destroy(client);   // joins juice's callbacks
        peers.clear();
        closesocket(wake_sock);
    }
};

std::shared_ptr<Shared> g_play, g_browse;   // game thread only

bool test_run() {
    char b[8];
    return GetEnvironmentVariableA("SQUIROLL_HIDDEN", b, sizeof(b)) > 0;
}

std::shared_ptr<Shared> start(std::unique_ptr<Session> s) {
    auto shared = std::make_shared<Shared>();
    s->shared = shared;
    s->server = get_room_server();
    s->server_port = (uint16_t)get_room_port();
    // Automated runs never touch the public server.
    if (test_run() && s->server != "127.0.0.1" && s->server.rfind("192.168.", 0) != 0) {
        log_printf("[room] refused: a hidden test run needs a local room server\n");
        shared->fail("room_server");
        return shared;
    }
    shared->wanted = GetTickCount64();
    std::thread([s = std::move(s)] { s->run(); }).detach();
    return shared;
}

void end(std::shared_ptr<Shared>& s) {
    if (s) s->stop = true;
    s.reset();
}

}   // namespace

void host(const char* name, uint16_t game_port, bool listed, bool viewers) {
    close();
    auto s = std::make_unique<Session>();
    s->mode = Mode::Host;
    s->name = name;
    s->listed = listed;
    s->viewers = viewers;
    g_play = start(std::move(s));
    set_port(game_port);
}

void join(const char* name, const char* code) {
    close();
    auto s = std::make_unique<Session>();
    s->mode = Mode::Join;
    s->name = name;
    s->code = code;
    g_play = start(std::move(s));
}

void close() { end(g_play); }
void set_port(uint16_t game_port) {
    // The game may have been given a socket the lobby opened before.
    sockaddr_in a{};
    int len = sizeof(a);
    const SOCKET s = get_punch_socket();
    if (s != INVALID_SOCKET && !getsockname(s, (sockaddr*)&a, &len) && a.sin_port) game_port = ntohs(a.sin_port);
    if (g_play) g_play->game_port = game_port;
}
void set_playing() { if (g_play) g_play->playing = true; }

bool playing() { return g_play && g_play->playing; }
bool relayed() { return g_play && g_play->relayed; }

State state() { return g_play ? (State)g_play->state.load() : Off; }
const char* error() { return g_play ? g_play->error.load() : ""; }
uint16_t port() { return g_play ? g_play->port.load() : 0; }

std::string code() {
    if (!g_play || g_play->state != Open) return "";
    std::lock_guard<std::mutex> guard(g_play->lock);
    return g_play->code;
}

void browse() {
    if (g_browse && g_browse->state != Failed) {
        g_browse->wanted = GetTickCount64();
        return;
    }
    // After a failure, try again every 5 s.
    if (g_browse && GetTickCount64() - g_browse->wanted < 5000) return;
    auto s = std::make_unique<Session>();
    s->mode = Mode::Browse;
    g_browse = start(std::move(s));
}

void stop_browsing() { end(g_browse); }
bool browse_failed() { return g_browse && g_browse->state == Failed; }

bool games(std::vector<Game>& out) {
    if (!g_browse) return false;
    std::lock_guard<std::mutex> guard(g_browse->lock);
    out = g_browse->games;
    return g_browse->have_games;
}

}
