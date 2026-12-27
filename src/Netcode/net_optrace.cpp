#include <windows.h>
#include <safetyhook.hpp>

#include "net_optrace.h"
#include "log.h"
#include "util.h"

namespace gekko_bridge { extern int g_trace_frame, g_trace_rb; }

// boost.asio keeps one pending receive on the game's socket. Each operation holds
// a weak reference to the socket's cancel token (a 16-byte control block:
// vtable, uses, weaks, pointer), so weaks must be 1 when a receive is built and
// 2 when it completes. Anything else means someone else wrote to or released it.

namespace net_optrace {
namespace {

constexpr size_t RING = 64;
struct Entry { char kind; uint32_t op, ctrl, vtable, uses, weaks, tid, tick; int frame, rb; };
Entry g_ring[RING];
volatile LONG g_next = 0;
volatile LONG g_reports = 8;

SafetyHookInline g_h_build{};      // 0x177580
SafetyHookInline g_h_complete{};   // 0x177650

void print(const char* tag, const Entry& e) {
    log_printf("[optrace] %s %c op=%08X ctrl=%08X vt=%08X uses=%d weaks=%d tid=%u t=%u f=%d rb=%d\n",
               tag, e.kind, e.op, e.ctrl, e.vtable, (int)e.uses, (int)e.weaks, e.tid, e.tick, e.frame, e.rb);
}

void record(char kind, const void* op, const uint32_t* ctrl, uint32_t expected_weaks) {
    Entry e = { kind, (uint32_t)(uintptr_t)op, (uint32_t)(uintptr_t)ctrl, 0, 0, 0,
                GetCurrentThreadId(), GetTickCount(), gekko_bridge::g_trace_frame, gekko_bridge::g_trace_rb };
    if (ctrl) { e.vtable = ctrl[0]; e.uses = ctrl[1]; e.weaks = ctrl[2]; }
    g_ring[(uint32_t)InterlockedIncrement(&g_next) % RING] = e;
    if (ctrl && e.weaks != expected_weaks && InterlockedDecrement(&g_reports) >= 0) {
        print("!! wrong count", e);
        dump();
    }
}

void* fastcall build_hook(void* op, void*, void* addr, void* token, const uint32_t* ctrl, void* buf, void* handler) {
    record('B', op, ctrl, 2);   // the caller already took one reference for us
    return g_h_build.unsafe_thiscall<void*>(op, addr, token, ctrl, buf, handler);
}

void cdecl complete_hook(int dispatch, uint8_t* op, int* error, int bytes) {
    record('C', op, *(const uint32_t**)(op + 0x2C), 2);
    g_h_complete.unsafe_ccall<void>(dispatch, op, error, bytes);
}

} // namespace

void dump() {
    const uint32_t end = (uint32_t)g_next;
    for (uint32_t i = 0; i < 12; ++i) {
        const Entry& e = g_ring[(end - 11 + i) % RING];
        if (e.kind) print("  ", e);
    }
    log_flush();
}

void install() {
    char on[4] = {};
    if (!GetEnvironmentVariableA("SQUIROLL_NET_TRACE", on, sizeof(on)) || on[0] != '1') return;
    g_h_build    = safetyhook::create_inline((void*)(0x177580_R), (void*)build_hook);
    g_h_complete = safetyhook::create_inline((void*)(0x177650_R), (void*)complete_hook);
    log_printf("[optrace] %s\n", g_h_build && g_h_complete ? "tracing receives" : "!! hook failed");
}

} // namespace net_optrace
