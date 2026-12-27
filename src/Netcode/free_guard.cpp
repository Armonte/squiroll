#include <windows.h>
#include <safetyhook.hpp>
#include <intrin.h>

#include "free_guard.h"
#include "log.h"
#include "util.h"

namespace gekko_bridge { extern int g_trace_frame, g_trace_rb; }

namespace free_guard {
namespace {

constexpr uint32_t SLOTS     = 1u << 15;
constexpr size_t   MAX_BLOCK = 1u << 20;  // larger blocks go straight back to the heap
constexpr size_t   MAX_HELD  = 96u << 20; // total payload held back
constexpr uint32_t FILL      = 0xFDFDFDFD;
constexpr int      CALLERS   = 10;

struct Held {
    HANDLE   heap;
    uint32_t* block;
    uint32_t words, tid;
    int      frame, rb;
    uint32_t callers[CALLERS];
};
Held     g_held[SLOTS];
uint32_t g_next = 0, g_tail = 0;        // g_tail..g_next are held, oldest first
size_t   g_bytes = 0;
SRWLOCK  g_lock = SRWLOCK_INIT;
bool     g_on = false, g_wanted = false;
int      g_reports = 24;
volatile DWORD g_owner = 0;     // thread holding g_lock: its own frees pass straight through

void lock()   { AcquireSRWLockExclusive(&g_lock); g_owner = GetCurrentThreadId(); }
void unlock() { g_owner = 0; ReleaseSRWLockExclusive(&g_lock); }

typedef BOOLEAN (NTAPI* free_fn)(HANDLE, ULONG, void*);
SafetyHookInline g_h_free{}, g_h_realloc{};

// Return addresses inside the game or this DLL, read straight off the stack:
// frame pointers are not reliable across the CRT and the driver.
void capture(uint32_t* out) {
    static const uint32_t game = (uint32_t)base_address, game_end = game + 0x4E0000;
    static const uint32_t self = (uint32_t)(uintptr_t)GetModuleHandleW(L"Netcode.dll");
    const uint32_t* sp  = (const uint32_t*)_AddressOfReturnAddress();
    const uint32_t* top = (const uint32_t*)((NT_TIB*)NtCurrentTeb())->StackBase;
    int n = 0;
    for (int i = 0; i < 400 && n < CALLERS && sp + i < top; ++i) {
        const uint32_t v = sp[i];
        if ((v >= game + 0x1000 && v < game + 0x380000) || (v >= self + 0x1000 && v < self + 0x180000)) out[n++] = v;
    }
    while (n < CALLERS) out[n++] = 0;
    (void)game_end;
}

void format_callers(const Held& h, char* who, size_t cap) {
    const uint32_t self = (uint32_t)(uintptr_t)GetModuleHandleW(L"Netcode.dll");
    size_t n = 0;
    who[0] = 0;
    for (uint32_t c : h.callers) {
        if (!c || n + 12 > cap) break;
        const bool ours = c >= self && c < self + 0x180000;
        n += snprintf(who + n, cap - n, ours ? " N+%X" : " %X", ours ? c - self : c - (uint32_t)base_address);
    }
}

// Ownership table: which side allocated each process-heap block since the hooks
// went in, and who freed it last. Names a free of a block that is already free,
// and a game-side free of a block a driver or system DLL owns.
enum : uint8_t { UNKNOWN = 0, LIVE_GAME, LIVE_OURS, LIVE_FOREIGN, FREED };
struct Owner {
    uint32_t addr;
    int      frame;
    uint32_t callers[5];
    uint16_t rb;
    uint8_t  state, by_game;
};
constexpr uint32_t OWNERS = 1u << 20;
Owner*   g_owners = nullptr;
uint32_t g_nowners = 0;
SafetyHookInline g_h_alloc{};

uint8_t side_of(uint32_t ret) {
    static const uint32_t game = (uint32_t)base_address;
    static const uint32_t self = (uint32_t)(uintptr_t)GetModuleHandleW(L"Netcode.dll");
    if (ret >= game + 0x1000 && ret < game + 0x380000) return LIVE_GAME;
    if (ret >= self + 0x1000 && ret < self + 0x180000) return LIVE_OURS;
    return LIVE_FOREIGN;
}

Owner* owner_of(const void* p) {
    const uint32_t a = (uint32_t)(uintptr_t)p;
    for (uint32_t i = (a >> 3) * 2654435761u >> 12;; i = (i + 1) & (OWNERS - 1)) {
        Owner& o = g_owners[i];
        if (o.addr == a) return &o;
        if (!o.addr) {
            if (g_nowners > OWNERS - OWNERS / 8) return nullptr;
            ++g_nowners;
            o.addr = a;
            return &o;
        }
    }
}

void owner_note(Owner* o, uint8_t state, bool by_game, const uint32_t* callers) {
    o->state = state;
    o->by_game = by_game;
    o->frame = gekko_bridge::g_trace_frame;
    o->rb = (uint16_t)gekko_bridge::g_trace_rb;
    memcpy(o->callers, callers, sizeof o->callers);
}

// Lock held. Returns true if the block was intact.
bool check(Held& h, const char* phase) {
    for (uint32_t i = 0; i < h.words; ++i) {
        if (h.block[i] == FILL) continue;
        if (g_reports > 0) {
            --g_reports;
            char who[160]; format_callers(h, who, sizeof who);
            log_printf("[freeguard] !! block %p (%u bytes, freed f=%d rb=%d tid=%u) written after free: +%X = %08X, "
                       "found %s f=%d rb=%d; freed by%s\n",
                       h.block, h.words * 4, h.frame, h.rb, h.tid, i * 4, h.block[i], phase,
                       gekko_bridge::g_trace_frame, gekko_bridge::g_trace_rb, who);
        }
        h.block[i] = FILL;
        return false;
    }
    return true;
}

void* NTAPI hook_alloc(HANDLE heap, ULONG flags, SIZE_T size) {
    void* p = g_h_alloc.unsafe_stdcall<void*>(heap, flags, size);
    if (!p || !g_on || g_owner == GetCurrentThreadId() || heap != GetProcessHeap()) return p;
    const uint8_t side = side_of((uint32_t)(uintptr_t)_ReturnAddress());
    uint32_t callers[CALLERS];
    capture(callers);
    lock();
    if (Owner* o = owner_of(p)) owner_note(o, side, side == LIVE_GAME, callers);
    unlock();
    return p;
}

BOOLEAN NTAPI hook_free(HANDLE heap, ULONG flags, void* p) {
    if (!p || !g_on || g_owner == GetCurrentThreadId() || heap != GetProcessHeap()) return g_h_free.unsafe_stdcall<BOOLEAN>(heap, flags, p);
    const SIZE_T size = HeapSize(heap, 0, p);
    if (size == (SIZE_T)-1 || size < 4 || size > MAX_BLOCK)
        return g_h_free.unsafe_stdcall<BOOLEAN>(heap, flags, p);
    Held in = { heap, (uint32_t*)p, (uint32_t)(size / 4), GetCurrentThreadId(),
                gekko_bridge::g_trace_frame, gekko_bridge::g_trace_rb, {} };
    capture(in.callers);
    lock();
    bool by_game = false;
    // The one HeapFree call in the game's CRT (_free_base) returns here.
    const uint32_t* sp = (const uint32_t*)_AddressOfReturnAddress();
    for (int i = 0; i < 16 && !by_game; ++i) by_game = sp[i] == (uint32_t)(0x312363_R);
    if (Owner* o = owner_of(p)) {
        const bool twice = o->state == FREED, stolen = o->state == LIVE_FOREIGN && by_game;
        if (twice || stolen) {
            static int quota = 40;
            if (quota-- > 0) {
                char who[160], was[160];
                Held prev{};
                memcpy(prev.callers, o->callers, sizeof o->callers);
                format_callers(in, who, sizeof who);
                format_callers(prev, was, sizeof was);
                log_printf("[freeguard] !! %s %p (%u bytes) f=%d rb=%d tid=%u game=%d by%s; "
                           "last %s f=%d rb=%u game=%d by%s\n",
                           twice ? "DOUBLE FREE" : "GAME FREES FOREIGN BLOCK", p, (unsigned)size,
                           in.frame, in.rb, in.tid, by_game, who,
                           twice ? "freed" : "allocated", o->frame, o->rb, o->by_game, was);
            }
            unlock();
            return TRUE;
        }
        owner_note(o, FREED, by_game, in.callers);
    }
    // A second free of the same block, or a free of something already released.
    const Held* first = nullptr;
    if (in.block[0] == FILL)
        for (uint32_t i = g_tail; i != g_next && !first; ++i)
            if (g_held[i % SLOTS].block == in.block) first = &g_held[i % SLOTS];
    const bool held_twice = first != nullptr;
    // No heap call may run under g_lock: ntdll allocates with the heap lock held.
    if (held_twice) {
        static int quota = 40;
        if (quota-- > 0) {
            char who[160]; format_callers(in, who, sizeof who);
            log_printf("[freeguard] !! %s %p (%u bytes) f=%d rb=%d tid=%u by%s\n",
                       held_twice ? "SECOND FREE of held block" : "FREE of a released block", p,
                       (unsigned)size, in.frame, in.rb, in.tid, who);
            if (first) {
                format_callers(*first, who, sizeof who);
                log_printf("[freeguard]    first freed f=%d rb=%d tid=%u by%s\n", first->frame, first->rb, first->tid, who);
            }
        }
        unlock();
        return TRUE;   // leaked: releasing it again is what corrupts the heap
    }
    for (uint32_t i = 0; i < in.words; ++i) in.block[i] = FILL;
    Held out[8]; int n = 0;
    g_bytes += size;
    while (n < 8 && (g_bytes > MAX_HELD || g_next - g_tail >= SLOTS)) {
        Held& old = g_held[g_tail++ % SLOTS];
        check(old, "at release");
        g_bytes -= old.words * 4;
        out[n++] = old;
        old.block = nullptr;
    }
    g_held[g_next++ % SLOTS] = in;
    unlock();
    for (int i = 0; i < n; ++i) g_h_free.unsafe_stdcall<BOOLEAN>(out[i].heap, 0ul, (void*)out[i].block);
    return TRUE;
}

// A growing realloc frees the old block inside ntdll, past hook_free: a pointer
// kept from before the move is exactly the bug class looked for here.
void* NTAPI hook_realloc(HANDLE heap, ULONG flags, void* p, SIZE_T size) {
    auto original = [&](ULONG f) { return g_h_realloc.unsafe_stdcall<void*>(heap, f, p, size); };
    if (!p || !g_on || g_owner == GetCurrentThreadId() || heap != GetProcessHeap() ||
        (flags & HEAP_REALLOC_IN_PLACE_ONLY))
        return original(flags);
    const SIZE_T old = HeapSize(heap, 0, p);
    if (old == (SIZE_T)-1 || old > MAX_BLOCK) return original(flags);
    if (void* same = original(flags | HEAP_REALLOC_IN_PLACE_ONLY)) return same;
    void* moved = HeapAlloc(heap, flags & HEAP_ZERO_MEMORY, size);
    if (!moved) return nullptr;
    memcpy(moved, p, old < size ? old : size);
    const uint8_t side = side_of((uint32_t)(uintptr_t)_ReturnAddress());
    lock();
    if (Owner* o = owner_of(moved)) o->state = side;
    unlock();
    hook_free(heap, 0, p);
    return moved;
}

// Hooked on the first scan (the frame loop is up), not while the process loads.
void start() {
    void* fn = (void*)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlFreeHeap");
    if (fn) g_h_free = safetyhook::create_inline(fn, (void*)hook_free);
    fn = (void*)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlReAllocateHeap");
    if (fn) g_h_realloc = safetyhook::create_inline(fn, (void*)hook_realloc);
    g_owners = (Owner*)VirtualAlloc(nullptr, OWNERS * sizeof(Owner), MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    fn = (void*)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlAllocateHeap");
    if (fn && g_owners) g_h_alloc = safetyhook::create_inline(fn, (void*)hook_alloc);
    g_on = g_h_free && g_h_realloc && g_h_alloc;
    g_wanted = g_on;
    log_printf("[freeguard] %s\n", g_on ? "on" : "hook failed");
}

} // namespace

void scan(const char* phase) {
    if (!g_wanted) return;
    if (!g_on) start();
    lock();
    // Small blocks every time, large ones in turns: a full pass over them is ~30 ms.
    static uint32_t turn = 0;
    ++turn;
    for (uint32_t i = g_tail; i != g_next; ++i) {
        Held& h = g_held[i % SLOTS];
        if (h.block && (h.words <= 256 || ((i ^ turn) & 31) == 0)) check(h, phase);
    }
    unlock();
}

void install() {
    char v[4] = {};
    g_wanted = GetEnvironmentVariableA("SQUIROLL_FREEGUARD", v, sizeof v) && v[0] == '1';
}

} // namespace free_guard
