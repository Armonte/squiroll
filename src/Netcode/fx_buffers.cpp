// fx_buffers — see fx_buffers.h.
#include "fx_buffers.h"

#include <safetyhook.hpp>
#include <windows.h>
#include <stdint.h>
#include <string.h>
#include <unordered_map>
#include <vector>

#include "log.h"
#include "util.h"

namespace fx_buffers {

// std::_Ref_count_obj_alloc<TF4::D3D11*Buffer>: vtable, strong, weak, then the
// object itself (vtable, ID3D11Buffer*, stride for vertex buffers).
struct Node { uint32_t vtable; volatile long strong; volatile long weak; uint32_t object[3]; };

// NHWare::CImmutableBuffer (20 bytes). type: 0 vertex, 1 index, 2 constant.
struct ImmutableBuffer { uint32_t vtable; uint32_t type; void* object; Node* node; uint32_t bytes; };

struct Entry { uint32_t type; std::vector<uint8_t> data; Node* node; };

static constexpr long   PINNED    = 0x20000000;   // far from zero and from overflow
static constexpr size_t LOG_EVERY = 64;

static std::unordered_multimap<uint64_t, Entry> g_cache;
static SRWLOCK g_lock = SRWLOCK_INIT;
static uint32_t g_vtable = 0;
static uint32_t g_hits = 0;
static SafetyHookInline g_h_ctor{};

static uint64_t hash_bytes(const uint8_t* p, uint32_t n, uint32_t type) {
    uint64_t h = 0xCBF29CE484222325ull ^ ((uint64_t)type << 32 | n);
    for (; n >= 8; p += 8, n -= 8) {
        uint64_t w;
        memcpy(&w, p, 8);
        h = (h ^ w) * 0x9E3779B97F4A7C15ull;
        h ^= h >> 32;
    }
    for (; n; ++p, --n) h = (h ^ *p) * 0x100000001B3ull;
    return h;
}

// NHWare::CImmutableBuffer::CImmutableBuffer (0x1213C0)
static ImmutableBuffer* thiscall ctor_hook(ImmutableBuffer* self, uint32_t type, const uint8_t* data, uint32_t bytes) {
    if (type > 1 || !data || !bytes)
        return g_h_ctor.unsafe_thiscall<ImmutableBuffer*>(self, type, data, bytes);

    const uint64_t key = hash_bytes(data, bytes, type);
    AcquireSRWLockExclusive(&g_lock);
    auto range = g_cache.equal_range(key);
    for (auto it = range.first; it != range.second; ++it) {
        const Entry& e = it->second;
        if (e.type != type || e.data.size() != bytes || memcmp(e.data.data(), data, bytes)) continue;
        InterlockedIncrement(&e.node->strong);
        *self = ImmutableBuffer{ g_vtable, type, e.node->object, e.node, bytes };
        ++g_hits;
        ReleaseSRWLockExclusive(&g_lock);
        return self;
    }

    g_h_ctor.unsafe_thiscall<ImmutableBuffer*>(self, type, data, bytes);
    size_t count = g_cache.size();
    if (self->node) {
        // The pool slot may sit in memory a rollback rewinds, so the shared copy
        // gets its own. The slot keeps its one reference and is never reused.
        Node* node = new Node(*self->node);
        node->strong = PINNED;
        node->weak   = PINNED;
        self->node   = node;
        self->object = node->object;
        g_vtable     = self->vtable;
        g_cache.emplace(key, Entry{ type, std::vector<uint8_t>(data, data + bytes), node });
        ++count;
    }
    ReleaseSRWLockExclusive(&g_lock);
    if (!self->node)
        log_printf("[fxbuf] CreateBuffer failed: type=%u bytes=%u\n", type, bytes);
    else if (count % LOG_EVERY == 0)
        log_printf("[fxbuf] %u shared effect buffers\n", (unsigned)count);
    return self;
}

void install() {
    if (g_h_ctor) return;
    g_h_ctor = safetyhook::create_inline((void*)(0x1213C0_R), (void*)ctor_hook);
    log_printf("[fxbuf] shared effect buffers: hook=%d\n", (int)(bool)g_h_ctor);
}

void log_stats() {
    AcquireSRWLockShared(&g_lock);
    size_t count = g_cache.size(), bytes = 0;
    for (auto& e : g_cache) bytes += e.second.data.size();
    ReleaseSRWLockShared(&g_lock);
    log_printf("[fxbuf] shared=%u (%u KB), reused=%u\n", (unsigned)count, (unsigned)(bytes / 1024), g_hits);
}

} // namespace fx_buffers
