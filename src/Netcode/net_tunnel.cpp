#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
#include <string.h>

#include "gekkonet.h"

#include "log.h"
#include "net_tunnel.h"
#include "packet_types.h"

namespace net_tunnel {

namespace {

// Bump when the wire format or anything the two simulations must agree on
// changes. Has to match ROLLBACK_PROTOCOL in netplay_core.nut, which keeps
// mismatched builds on delay netcode; this byte is the second line of defense.
constexpr uint8_t TUNNEL_VERSION = 1;
constexpr size_t  HEADER_SIZE    = 2;      // type, version
constexpr size_t  MAX_PAYLOAD    = 1200;   // stays under any real path MTU
constexpr size_t  QUEUE_SLOTS    = 256;    // over a second of traffic
// The game pings about once a second and gives up after ten misses.
constexpr DWORD   PEER_FRESH_MS  = 12000;

struct Endpoint {
    SOCKET           sock = INVALID_SOCKET;
    sockaddr_storage addr = {};
    int              addr_len = 0;
    DWORD            seen_ms = 0;
};

struct Packet {
    uint16_t size;
    uint8_t  data[MAX_PAYLOAD];
};

SRWLOCK  g_lock = SRWLOCK_INIT;
// Guarded by g_lock.
Endpoint g_parent;
Endpoint g_child;
Endpoint g_peer;
bool     g_open = false;
Packet   g_queue[QUEUE_SLOTS];
size_t   g_head = 0;
size_t   g_count = 0;
uint32_t g_dropped_full = 0;
uint32_t g_dropped_bad = 0;

// Game thread only. GekkoNet consumes the results before it polls again, so
// they can live in fixed storage and free_data has nothing to do.
Packet           g_out[QUEUE_SLOTS];
GekkoNetResult   g_results[QUEUE_SLOTS];
GekkoNetResult*  g_result_ptrs[QUEUE_SLOTS];
uint32_t         g_send_errors = 0;
char             g_peer_token[] = "opponent";

struct Lock {
    Lock()  { AcquireSRWLockExclusive(&g_lock); }
    ~Lock() { ReleaseSRWLockExclusive(&g_lock); }
};

bool same_addr(const sockaddr* a, const sockaddr* b) {
    if (a->sa_family != b->sa_family) return false;
    if (a->sa_family == AF_INET) {
        auto* x = (const sockaddr_in*)a;
        auto* y = (const sockaddr_in*)b;
        return x->sin_port == y->sin_port && x->sin_addr.s_addr == y->sin_addr.s_addr;
    }
    if (a->sa_family == AF_INET6) {
        auto* x = (const sockaddr_in6*)a;
        auto* y = (const sockaddr_in6*)b;
        return x->sin6_port == y->sin6_port && !memcmp(&x->sin6_addr, &y->sin6_addr, sizeof(x->sin6_addr));
    }
    return false;
}

void send_data(GekkoNetAddress*, const char* data, int length) {
    if (length <= 0 || (size_t)length > MAX_PAYLOAD) {
        log_printf("[tunnel] !! refusing to send a %d byte packet (max %zu)\n", length, MAX_PAYLOAD);
        return;
    }
    uint8_t buf[HEADER_SIZE + MAX_PAYLOAD];
    buf[0] = PACKET_TYPE_ROLLBACK;
    buf[1] = TUNNEL_VERSION;
    memcpy(buf + HEADER_SIZE, data, (size_t)length);

    // Held across sendto so the game cannot close the socket under us and hand
    // the same handle value to something else.
    Lock lock;
    if (!g_open || g_peer.sock == INVALID_SOCKET) return;
    if (sendto(g_peer.sock, (const char*)buf, (int)HEADER_SIZE + length, 0,
               (const sockaddr*)&g_peer.addr, g_peer.addr_len) == SOCKET_ERROR) {
        // GekkoNet resends, so one failure is only a lost packet.
        if ((g_send_errors++ % 300) == 0)
            log_printf("[tunnel] send failed: %d (%u so far)\n", WSAGetLastError(), g_send_errors);
    }
}

GekkoNetResult** receive_data(int* length) {
    size_t n = 0;
    {
        Lock lock;
        while (g_count) {
            const Packet& in = g_queue[g_head];
            g_out[n].size = in.size;
            memcpy(g_out[n].data, in.data, in.size);
            g_head = (g_head + 1) % QUEUE_SLOTS;
            --g_count;
            ++n;
        }
    }
    for (size_t i = 0; i < n; ++i) {
        g_results[i].addr = peer_address();
        g_results[i].data = g_out[i].data;
        g_results[i].data_len = g_out[i].size;
        g_result_ptrs[i] = &g_results[i];
    }
    *length = (int)n;
    return g_result_ptrs;
}

void free_data(void*) {}

GekkoNetAdapter g_adapter{ send_data, receive_data, free_data };

} // namespace

void note_peer(SOCKET sock, const sockaddr* addr, int addr_len, bool is_parent) {
    if (addr_len <= 0 || (size_t)addr_len > sizeof(sockaddr_storage)) return;
    Lock lock;
    Endpoint& ep = is_parent ? g_parent : g_child;
    ep.sock = sock;
    memcpy(&ep.addr, addr, (size_t)addr_len);
    ep.addr_len = addr_len;
    ep.seen_ms = GetTickCount();
}

HANDLE arrival_event() {
    static const HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    return e;
}

void receive(const sockaddr* from, int from_len, const uint8_t* data, size_t size) {
    Lock lock;
    if (!g_open) return;   // the opponent armed first; GekkoNet will retry
    if (from_len <= 0 ||
        size <= HEADER_SIZE || size > HEADER_SIZE + MAX_PAYLOAD ||
        data[1] != TUNNEL_VERSION ||
        !same_addr(from, (const sockaddr*)&g_peer.addr)) {
        ++g_dropped_bad;
        return;
    }
    if (g_count == QUEUE_SLOTS) {
        ++g_dropped_full;
        return;
    }
    Packet& slot = g_queue[(g_head + g_count) % QUEUE_SLOTS];
    slot.size = (uint16_t)(size - HEADER_SIZE);
    memcpy(slot.data, data + HEADER_SIZE, slot.size);
    ++g_count;
    SetEvent(arrival_event());
}

void socket_closed(SOCKET sock) {
    if (sock == INVALID_SOCKET) return;
    Lock lock;
    for (Endpoint* ep : { &g_parent, &g_child, &g_peer })
        if (ep->sock == sock) *ep = {};
}

bool open(uint8_t local_idx) {
    const char* problem = nullptr;
    {
        Lock lock;
        const Endpoint& ep = local_idx == 0 ? g_child : g_parent;
        if (ep.sock == INVALID_SOCKET)
            problem = "no connected opponent";
        else if (GetTickCount() - ep.seen_ms > PEER_FRESH_MS)
            problem = "the opponent has gone silent";
        else {
            g_peer = ep;
            g_head = g_count = 0;
            g_dropped_full = g_dropped_bad = 0;
            g_send_errors = 0;
            g_open = true;
        }
    }
    if (problem) {
        log_printf("[tunnel] !! cannot open (local_idx=%u): %s\n", local_idx, problem);
        return false;
    }
    log_printf("[tunnel] open on the game's own connection (local_idx=%u)\n", local_idx);
    return true;
}

void close() {
    uint32_t full, bad;
    {
        Lock lock;
        if (!g_open) return;
        g_open = false;
        g_peer = {};
        g_head = g_count = 0;
        full = g_dropped_full;
        bad = g_dropped_bad;
    }
    log_printf("[tunnel] closed (dropped: %u queue full, %u invalid; send errors: %u)\n",
               full, bad, g_send_errors);
}

GekkoNetAdapter* adapter() { return &g_adapter; }

GekkoNetAddress peer_address() {
    GekkoNetAddress a = {};
    a.data = g_peer_token;
    a.size = sizeof(g_peer_token) - 1;
    return a;
}

} // namespace net_tunnel
