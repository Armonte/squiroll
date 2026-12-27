#include <windows.h>
#include <atomic>
#include <string.h>
#include <safetyhook.hpp>

#include "fast_inflate.h"
#include "log.h"
#include "patch_utils.h"
#include "util.h"
#include "../../deps/libdeflate/libdeflate.h"

namespace fast_inflate {

namespace {

// uint32_t inflate(ecx = in, edx = in_size, out, out_size), the caller cleans
// the stack. Returns the size produced, 0 on an error or when `out` is too small.
constexpr uintptr_t GAME_INFLATE = 0x33060;
constexpr uint32_t  SMALL = 4096;   // not worth it, and some callers ignore the result

enum Mode { FAST, OLD, CHECK };
Mode g_mode = FAST;

SafetyHookInline g_hook;
void* g_original = nullptr;

// The game also loads on background threads that come and go, so the decoders
// belong to this list and not to a thread. None free: the game's code does it.
std::atomic<libdeflate_decompressor*> g_decoders[4];

std::atomic<uint32_t> g_calls, g_bytes;
std::atomic<uint64_t> g_ticks;

void* our_alloc(size_t n) { return HeapAlloc(GetProcessHeap(), 0, n); }
void  our_free(void* p)   { if (p) HeapFree(GetProcessHeap(), 0, p); }

naked uint32_t cdecl call_original(const void*, uint32_t, void*, uint32_t) {
    __asm {
        mov ecx, [esp+4]
        mov edx, [esp+8]
        push [esp+16]
        push [esp+16]
        call dword ptr [g_original]
        add esp, 8
        ret
    }
}

bool decode(const void* in, uint32_t in_size, void* out, uint32_t out_size, uint32_t* produced) {
    for (auto& slot : g_decoders) {
        libdeflate_decompressor* d = slot.exchange(nullptr);
        if (!d) continue;
        size_t n = 0;
        const libdeflate_result r = libdeflate_zlib_decompress(d, in, in_size, out, out_size, &n);
        slot.store(d);
        *produced = (uint32_t)n;
        return r == LIBDEFLATE_SUCCESS;
    }
    return false;
}

uint32_t check(const void* in, uint32_t in_size, void* out, uint32_t out_size) {
    static std::atomic<uint32_t> same, different, refused;
    uint8_t* copy = (uint8_t*)our_alloc(out_size);
    if (!copy) return call_original(in, in_size, out, out_size);
    memcpy(copy, out, out_size);   // so bytes after the end are compared as well
    uint32_t got = 0;
    const bool ok = decode(in, in_size, copy, out_size, &got);
    const uint32_t want = call_original(in, in_size, out, out_size);
    if (!ok) ++refused;            // falls back to the game's code: no difference
    else if (got == want && memcmp(copy, out, out_size) == 0) ++same;
    else {
        ++different;
        log_printf("!! [inflate] in=%u cap=%u: game %u bytes, ours %u\n", in_size, out_size, want, got);
    }
    our_free(copy);
    const uint32_t n = same + different + refused;
    if (n % 1000 == 0) log_printf("[inflate] check: %u same, %u different, %u left to the game\n",
                                  same.load(), different.load(), refused.load());
    return want;
}

uint32_t cdecl inflate(const void* in, uint32_t in_size, void* out, uint32_t out_size) {
    LARGE_INTEGER a, b;
    QueryPerformanceCounter(&a);
    uint32_t n = 0;
    if (out_size <= SMALL || g_mode == OLD) n = call_original(in, in_size, out, out_size);
    else if (g_mode == CHECK)               n = check(in, in_size, out, out_size);
    else if (!decode(in, in_size, out, out_size, &n))
        n = call_original(in, in_size, out, out_size);
    QueryPerformanceCounter(&b);
    ++g_calls;
    g_bytes += n;
    g_ticks += (uint64_t)(b.QuadPart - a.QuadPart);
    return n;
}

naked void entry() {
    __asm {
        push [esp+8]
        push [esp+8]
        push edx
        push ecx
        call inflate
        add esp, 16
        ret
    }
}

} // namespace

Work take_work() { return { g_calls.exchange(0), g_bytes.exchange(0), g_ticks.exchange(0) }; }

void install() {
    static const uint8_t expected[] = { 0x55, 0x8B, 0xEC, 0x83, 0xE4, 0xF8, 0x83, 0xEC, 0x38, 0x56, 0x57 };
    void* target = (void*)(base_address + GAME_INFLATE);
    if (memcmp(target, expected, sizeof expected) != 0) {
        log_printf("!! [inflate] unexpected code, the game keeps its own\n");
        return;
    }
    char b[8] = {0};
    if (GetEnvironmentVariableA("SQUIROLL_INFLATE", b, sizeof b) > 0)
        g_mode = b[0] == 'o' ? OLD : b[0] == 'c' ? CHECK : FAST;
    libdeflate_set_memory_allocator(our_alloc, our_free);
    for (auto& slot : g_decoders) slot = libdeflate_alloc_decompressor();
    g_hook = safetyhook::create_inline(target, (void*)&entry);
    if (!g_hook) { log_printf("!! [inflate] hook failed, the game keeps its own\n"); return; }
    g_original = (void*)g_hook.original<void*>();
    log_printf("[inflate] libdeflate in place (mode %d)\n", (int)g_mode);
}

} // namespace fast_inflate
