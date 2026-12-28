// sq_gc — see sq_gc.h.
#include "sq_gc.h"

#include <safetyhook.hpp>
#include <windows.h>
#include <stdint.h>
#include <vector>

#include "gekko_bridge.h"
#include "log.h"
#include "render_arena.h"
#include "sq_arena.h"
#include "util.h"

namespace sq_gc {

// SQCollectable. The list of all of them starts at SQSharedState+0x44, the shared
// state is at SQVM+0x8C (sq_collectgarbage 0x182040, CollectGarbage 0x189FF0).
struct Collectable { void* vtable; uint32_t refs; void* weakref; Collectable* next; Collectable* prev; };
static constexpr uint32_t VM_SHARED_STATE = 0x8C;
static constexpr uint32_t SHARED_GC_CHAIN = 0x44;
static constexpr uint32_t MAX_OBJECTS     = 4u << 20;

// HSQOBJECT, returned in edx:eax
struct Object { uint32_t type; void* ptr; };
static_assert(sizeof(Object) == 8);

static std::vector<Object> g_pinned;   // classes that still carry the extra reference
static SafetyHookInline g_h_derived{};

// Sqrat::DerivedClass<Manbow::Actor2D>::DerivedClass (0x95D60, vm in ecx). The extra
// reference keeps the class alive until the script has it, so it is only given back
// in collect(). While a rollback session runs, the reference may be undone with
// everything else, so those are left alone; no character is loaded then.
static uint64_t thiscall derived_class_hook(void* vm) {
    const uint64_t r = g_h_derived.unsafe_thiscall<uint64_t>(vm);
    if (!gekko_bridge::is_session_started()) g_pinned.push_back({ (uint32_t)r, (void*)(uintptr_t)(r >> 32) });
    return r;
}

void install() {
    if (g_h_derived) return;
    g_h_derived = safetyhook::create_inline((void*)(0x95D60_R), (void*)derived_class_hook);
    log_printf("[gc] DerivedClass hook %s\n", g_h_derived ? "OK" : "FAILED");
}

static bool readable(const Collectable* c) {
    if ((uintptr_t)c & 3) return false;
    if (sq_arena::contains(c)) return sq_arena::is_live(c);
    if (render_arena::owns((void*)c)) return true;
    MEMORY_BASIC_INFORMATION mbi;
    return VirtualQuery(c, &mbi, sizeof mbi) && mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD));
}

// The collector follows this list blindly. Returns the number of objects, or -1 at
// the first link that does not hold.
static int check_chain(void* shared) {
    const Collectable* prev = nullptr;
    int count = 0;
    for (const Collectable* c = *(Collectable**)((uint8_t*)shared + SHARED_GC_CHAIN); c; prev = c, c = c->next) {
        const char* why = ++count > (int)MAX_OBJECTS ? "endless" : !readable(c) ? "freed" : c->prev != prev ? "wrong neighbor" : nullptr;
        if (why) {
            log_printf("[gc] object list broken at %p (number %d, %s), not collecting\n", c, count, why);
            return -1;
        }
    }
    return count;
}

// SQUIROLL_SQDUMP=<file prefix>: writes the script memory to <prefix><n>.bin, to
// find out what still refers to the objects of an earlier match.
static void dump(void* vm, void* shared) {
    char name[MAX_PATH];
    static int n = 0;
    const DWORD len = GetEnvironmentVariableA("SQUIROLL_SQDUMP", name, sizeof name - 8);
    if (!len || len >= sizeof name - 8 || n > 9) return;
    wsprintfA(name + len, "%d.bin", n++);
    HANDLE file = CreateFileA(name, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return;
    DWORD wrote;
    WriteFile(file, sq_arena::base(), sq_arena::used(), &wrote, nullptr);
    CloseHandle(file);
    log_printf("[gc] dump %s vm=%p shared=%p\n", name, vm, shared);
}

void collect(void* vm) {
    LARGE_INTEGER t0, t1, f;
    QueryPerformanceCounter(&t0);
    void* shared = *(void**)((uint8_t*)vm + VM_SHARED_STATE);
    const uint32_t live = (uint32_t)(sq_arena::live_bytes() / 1024);
    const int objects = check_chain(shared);
    if (objects < 0) return;
    const uint32_t classes = (uint32_t)g_pinned.size();
    for (Object& o : g_pinned) ((int(cdecl*)(void*, Object*))(0x184C60_R))(vm, &o);   // sq_release
    g_pinned.clear();
    const int freed = ((int(cdecl*)(void*))(0x182040_R))(vm);
    QueryPerformanceCounter(&t1);
    QueryPerformanceFrequency(&f);
    log_printf("[gc] %u classes released, %d of %d objects freed, %u -> %u KB in use (%u KB reserved), %u us\n", classes, freed, objects, live,
               (uint32_t)(sq_arena::live_bytes() / 1024), sq_arena::used() / 1024,
               (uint32_t)((t1.QuadPart - t0.QuadPart) * 1000000 / f.QuadPart));
    dump(vm, shared);
}

} // namespace sq_gc
