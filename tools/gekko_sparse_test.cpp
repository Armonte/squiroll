// Two GekkoNet sessions over a simulated bad connection, in virtual time.
//
// Checks what the game relies on when deep rollbacks leave saves out
// (GekkoConfig::sparse_saving_depth): every load asks for the frame its buffer
// really holds, never for one that was left out, and both sides end up with the
// same history. Build and run: tools/gekko_sparse_test.sh
#include <gekkonet.h>

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <random>
#include <vector>

static uint64_t g_now_us = 1000000;
// GekkoNet reads the clock itself; this replaces the library's version.
namespace std::chrono { inline namespace _V2 {
steady_clock::time_point steady_clock::now() noexcept { return time_point(microseconds(g_now_us)); }
} }

struct Packet { uint64_t at; std::vector<char> data; };
static std::multimap<uint64_t, std::vector<char>> g_wire[2];   // by receiver
static int g_self = 0;
static std::mt19937 g_rng;
static double g_delay_ms, g_jitter_ms, g_loss;
static uint64_t g_silent_until = 0;

static double rnd() { return std::uniform_real_distribution<double>(0, 1)(g_rng); }

static void net_send(GekkoNetAddress*, const char* data, int len) {
    if (g_now_us < g_silent_until || rnd() < g_loss) return;
    const uint64_t at = g_now_us + (uint64_t)((g_delay_ms + g_jitter_ms * rnd()) * 1000);
    g_wire[1 - g_self].emplace(at, std::vector<char>(data, data + len));
}
static GekkoNetResult** net_recv(int* count) {
    static std::vector<GekkoNetResult*> out;
    out.clear();
    auto& w = g_wire[g_self];
    while (!w.empty() && w.begin()->first <= g_now_us) {
        const auto& d = w.begin()->second;
        auto* r = (GekkoNetResult*)malloc(sizeof(GekkoNetResult));
        r->addr.data = malloc(4); r->addr.size = 4;
        const int other = 1 - g_self;
        memcpy(r->addr.data, &other, 4);
        r->data_len = (unsigned)d.size();
        r->data = malloc(d.size());
        memcpy(r->data, d.data(), d.size());
        out.push_back(r);
        w.erase(w.begin());
    }
    *count = (int)out.size();
    return out.data();
}
static void net_free(void* p) { free(p); }

struct State { int frame; uint32_t hash; uint32_t saved; };
struct Peer {
    GekkoSession* s = nullptr;
    int local = 0, depth = 0;
    State st = {-1, 1, 0};
    std::vector<uint32_t> history;
    uint16_t held = 0;
};
static bool g_do_early = true;
static int g_early = 0, g_bad = 0, g_depths[32], g_skipped = 0, g_saved = 0;

static void fail(unsigned seed, const char* what, int a, int b) {
    if (++g_bad <= 5) printf("seed %u: %s (%d, %d)\n", seed, what, a, b);
}

static void handle(Peer& p, unsigned seed, GekkoGameEvent** ev, int n) {
    int resim = 0;
    for (int i = 0; i < n; ++i) {
        GekkoGameEvent& e = *ev[i];
        if (e.type == GekkoSaveEvent) {
            if (e.data.save.frame != p.st.frame) fail(seed, "save of the wrong frame", e.data.save.frame, p.st.frame);
            State out = p.st;
            out.saved = !e.data.save.skip;
            if (!out.saved) out.hash = 0xDEAD;
            ++(out.saved ? g_saved : g_skipped);
            memcpy(e.data.save.state, &out, sizeof out);
            *e.data.save.state_len = sizeof out;
            *e.data.save.checksum = p.st.hash;
        } else if (e.type == GekkoLoadEvent) {
            State in; memcpy(&in, e.data.load.state, sizeof in);
            if (in.frame != e.data.load.frame) fail(seed, "load got another frame", e.data.load.frame, in.frame);
            else if (!in.saved) fail(seed, "load of a frame that was not saved", in.frame, p.st.frame);
            p.st = in;
        } else if (e.type == GekkoAdvanceEvent) {
            if (e.data.adv.frame != p.st.frame + 1) fail(seed, "advance skips frames", e.data.adv.frame, p.st.frame);
            p.st.frame = e.data.adv.frame;
            for (unsigned b = 0; b < e.data.adv.input_len; ++b)
                p.st.hash = (p.st.hash ^ e.data.adv.inputs[b]) * 16777619u;
            if ((int)p.history.size() <= p.st.frame) p.history.resize(p.st.frame + 1);
            p.history[p.st.frame] = p.st.hash;
            if (e.data.adv.rolling_back) ++resim;
        }
    }
    ++g_depths[resim < 31 ? resim : 31];
}

static void tick(Peer& p, unsigned seed) {
    if (rnd() < 0.15) p.held = (uint16_t)(g_rng() & 0xFFF);
    gekko_add_local_input(p.s, p.local, &p.held);
    int n = 0;
    gekko_session_events(p.s, &n);
    GekkoGameEvent** ev = gekko_update_session(p.s, &n);
    handle(p, seed, ev, n);
}

// Rollbacks done while waiting for the next frame.
static void early(Peer& p, unsigned seed) {
    int n = 0;
    GekkoGameEvent** ev = gekko_correct_past(p.s, (int)(rnd() * 10), &n);
    const int at = p.st.frame;
    if (n) { handle(p, seed, ev, n); ++g_early; }
    if (p.st.frame != at) fail(seed, "an early rollback moved the match", at, p.st.frame);
}

int main(int argc, char** argv) {
    const unsigned matches = argc > 1 ? atoi(argv[1]) : 400, sparse = argc > 2 ? atoi(argv[2]) : 1;
    g_do_early = argc <= 3 || atoi(argv[3]) != 0;
    long frames = 0;
    for (unsigned seed = 1; seed <= matches; ++seed) {
        g_rng.seed(seed);
        g_delay_ms = 10 + 90 * rnd(); g_jitter_ms = 60 * rnd(); g_loss = 0.15 * rnd();
        g_wire[0].clear(); g_wire[1].clear(); g_silent_until = 0;
        GekkoNetAdapter ad = {net_send, net_recv, net_free};
        Peer p[2];
        for (int i = 0; i < 2; ++i) {
            g_self = i;
            gekko_create(&p[i].s, GekkoGameSession);
            GekkoConfig c = {};
            c.num_players = 2; c.input_prediction_window = 8; c.input_size = 2;
            c.state_size = 64; c.desync_detection = true; c.sparse_saving_depth = (unsigned char)sparse;
            gekko_start(p[i].s, &c);
            gekko_net_adapter_set(p[i].s, &ad);
            for (int h = 0; h < 2; ++h) {
                int other = 1 - i; GekkoNetAddress a = {&other, 4};
                const int handle = gekko_add_actor(p[i].s, h == i ? GekkoLocalPlayer : GekkoRemotePlayer, h == i ? nullptr : &a);
                if (h == i) { p[i].local = handle; gekko_set_local_delay(p[i].s, handle, (unsigned char)(rnd() * 5)); }
            }
        }
        for (int f = 0; f < 3000; ++f) {
            if (rnd() < 0.004) g_silent_until = g_now_us + (uint64_t)(rnd() * 400000);   // the line goes dead
            for (int i = 0; i < 2; ++i) {
                g_now_us += 8333;
                if (rnd() < 0.01) continue;          // a late frame
                g_self = i;
                tick(p[i], seed);
                if (rnd() < 0.02) tick(p[i], seed);  // a catch-up frame
                while (g_do_early && rnd() < 0.6) { g_now_us += 1000; early(p[i], seed); }
            }
        }
        const int last = (p[0].st.frame < p[1].st.frame ? p[0].st.frame : p[1].st.frame) - 30;
        if (last < 500) fail(seed, "the match hardly ran", last, 0);
        for (int f = 0; f <= last; ++f)
            if (p[0].history[f] != p[1].history[f]) { fail(seed, "the two sides differ from this frame on", f, last); break; }
        frames += last;
        for (int i = 0; i < 2; ++i) { g_self = i; gekko_destroy(&p[i].s); }
    }
    printf("%u matches, %ld frames, %d saves kept, %d left out, %d early, failures: %d\nrollback depths:", matches, frames, g_saved, g_skipped, g_early, g_bad);
    for (int d = 1; d < 32; ++d) if (g_depths[d]) printf(" %d:%d", d, g_depths[d]);
    printf("\n");
    return g_bad != 0;
}
