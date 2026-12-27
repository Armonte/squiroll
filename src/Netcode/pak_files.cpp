#include <windows.h>
#include <atomic>
#include <string.h>

#include "pak_files.h"
#include "log.h"
#include "patch_utils.h"
#include "util.h"

namespace pak_files {

namespace {

typedef HANDLE WINAPI CreateFileA_t(LPCSTR, DWORD, DWORD, LPSECURITY_ATTRIBUTES, DWORD, DWORD, HANDLE);
typedef BOOL   WINAPI ReadFile_t(HANDLE, LPVOID, DWORD, LPDWORD, LPOVERLAPPED);
typedef DWORD  WINAPI SetFilePointer_t(HANDLE, LONG, PLONG, DWORD);
typedef BOOL   WINAPI SetFilePointerEx_t(HANDLE, LARGE_INTEGER, PLARGE_INTEGER, DWORD);
typedef DWORD  WINAPI GetFileSize_t(HANDLE, LPDWORD);
typedef BOOL   WINAPI CloseHandle_t(HANDLE);

// What the game's imports pointed at before (another patch may sit there).
CreateFileA_t*      g_create;
ReadFile_t*         g_read;
SetFilePointer_t*   g_seek;
SetFilePointerEx_t* g_seek_ex;
GetFileSize_t*      g_size;
CloseHandle_t*      g_close;

bool g_check = false;

struct Pak {
    const char* name;
    HANDLE      file;    // opened once, never closed
    uint64_t    size;
    std::atomic<int> state;   // 0 = not opened yet, 1 = opening, 2 = open, 3 = not available
};
Pak g_paks[] = { { "th155.pak", INVALID_HANDLE_VALUE, 0, {0} }, { "th155b.pak", INVALID_HANDLE_VALUE, 0, {0} } };

// The game gets a number instead of a file handle. Windows' own handles are
// multiples of four, so these cannot be mistaken for one, and a number is not
// used twice: a rollback that brings back a reader with a closed handle finds it
// closed, like before, and not somebody else's file position.
struct Open {
    std::atomic<uint32_t> handle;   // 0 = free
    int      pak;
    uint64_t pos;
};
constexpr uint32_t NOPEN = 256;
Open g_open[NOPEN];
std::atomic<uint32_t> g_serial;

uint32_t make_handle(uint32_t slot, uint32_t serial) {
    return 0x40000003u | (slot << 2) | ((serial & 0xFFFFF) << 10);
}
bool is_ours(HANDLE h) {
    const uint32_t v = (uint32_t)(uintptr_t)h;
    return (v & 0xC0000003u) == 0x40000003u;
}
Open* find(HANDLE h) {
    const uint32_t v = (uint32_t)(uintptr_t)h;
    Open& o = g_open[(v >> 2) & (NOPEN - 1)];
    if (o.handle.load() == v) return &o;
    SetLastError(ERROR_INVALID_HANDLE);
    return nullptr;
}

// Files that belong together lie together in the pak, so a block read for one
// serves the next ones.
constexpr uint32_t BLOCK = 512 * 1024, NBLOCK = 16;
struct Block { int pak; uint64_t at; uint32_t len, used; };
Block    g_block[NBLOCK];
uint8_t* g_data;
uint32_t g_clock;
CRITICAL_SECTION g_lock;

bool read_at(const Pak& p, uint64_t at, void* to, uint32_t n, uint32_t* got) {
    OVERLAPPED ov = {};   // the position travels with the call: threads share the file
    ov.Offset = (DWORD)at;
    ov.OffsetHigh = (DWORD)(at >> 32);
    DWORD done = 0;
    if (!g_read(p.file, to, n, &done, &ov) && GetLastError() != ERROR_HANDLE_EOF) return false;
    *got = done;
    return true;
}

bool cached_read(int pak, uint64_t at, uint8_t* to, uint32_t n) {
    // Never wait for a thread that is reading from the disk.
    if (!TryEnterCriticalSection(&g_lock)) return false;
    bool ok = true;
    while (n && ok) {
        const uint64_t base = at / BLOCK * BLOCK;
        Block* b = nullptr;
        Block* oldest = &g_block[0];
        for (Block& c : g_block) {
            if (c.len && c.pak == pak && c.at == base) { b = &c; break; }
            if (c.used < oldest->used) oldest = &c;
        }
        if (!b) {
            b = oldest;
            b->len = 0;
            uint32_t got = 0;
            if (!read_at(g_paks[pak], base, g_data + (b - g_block) * BLOCK, BLOCK, &got) || !got) { ok = false; break; }
            b->pak = pak; b->at = base; b->len = got;
        }
        b->used = ++g_clock;
        const uint32_t off = (uint32_t)(at - base);
        if (off >= b->len) { ok = false; break; }
        const uint32_t k = n < b->len - off ? n : b->len - off;
        memcpy(to, g_data + (b - g_block) * BLOCK + off, k);
        to += k; at += k; n -= k;
    }
    LeaveCriticalSection(&g_lock);
    return ok;
}

bool ends_with(const char* path, const char* name) {
    const size_t a = strlen(path), b = strlen(name);
    return a >= b && _stricmp(path + a - b, name) == 0 && (a == b || path[a - b - 1] == '\\' || path[a - b - 1] == '/');
}

int open_pak(LPCSTR path) {
    for (int i = 0; i < 2; ++i) {
        Pak& p = g_paks[i];
        if (!ends_with(path, p.name)) continue;
        int expected = 0;
        if (p.state.compare_exchange_strong(expected, 1)) {
            p.file = g_create(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
            LARGE_INTEGER size = {};
            const bool ok = p.file != INVALID_HANDLE_VALUE && GetFileSizeEx(p.file, &size);
            p.size = (uint64_t)size.QuadPart;
            p.state = ok ? 2 : 3;
        }
        return p.state == 2 ? i : -1;
    }
    return -1;
}

HANDLE WINAPI create_file(LPCSTR path, DWORD access, DWORD share, LPSECURITY_ATTRIBUTES sa, DWORD how, DWORD flags, HANDLE templ) {
    const int pak = path && access == GENERIC_READ && how == OPEN_EXISTING && !(flags & FILE_FLAG_OVERLAPPED) ? open_pak(path) : -1;
    if (pak >= 0) {
        const uint32_t serial = ++g_serial;
        for (uint32_t k = 0; k < NOPEN; ++k) {
            const uint32_t i = (serial + k) & (NOPEN - 1);
            uint32_t expected = 0;
            // Taken with a value no handle has, so nobody sees it half filled in.
            if (!g_open[i].handle.compare_exchange_strong(expected, 1)) continue;
            g_open[i].pak = pak;
            g_open[i].pos = 0;
            const uint32_t h = make_handle(i, serial);
            g_open[i].handle = h;
            return (HANDLE)(uintptr_t)h;
        }
    }
    return g_create(path, access, share, sa, how, flags, templ);
}

BOOL WINAPI read_file(HANDLE h, LPVOID to, DWORD n, LPDWORD done, LPOVERLAPPED ov) {
    if (!is_ours(h)) return g_read(h, to, n, done, ov);
    if (done) *done = 0;
    Open* o = find(h);
    if (!o) return FALSE;
    const Pak& p = g_paks[o->pak];
    const uint64_t left = o->pos < p.size ? p.size - o->pos : 0;
    uint32_t got = n < left ? n : (uint32_t)left;
    if (got && (got > BLOCK || !cached_read(o->pak, o->pos, (uint8_t*)to, got)) && !read_at(p, o->pos, to, got, &got))
        return FALSE;
    if (g_check && got) {
        static std::atomic<uint32_t> reads, wrong;
        uint8_t* again = (uint8_t*)HeapAlloc(GetProcessHeap(), 0, got);
        uint32_t m = 0;
        if (again && (!read_at(p, o->pos, again, got, &m) || m != got || memcmp(again, to, got) != 0)) {
            ++wrong;
            log_printf("!! [pak] read of %u bytes at %llu differs\n", got, (unsigned long long)o->pos);
        }
        if (again) HeapFree(GetProcessHeap(), 0, again);
        if (++reads % 1000 == 0) log_printf("[pak] check: %u reads, %u different\n", reads.load(), wrong.load());
    }
    o->pos += got;
    if (done) *done = got;
    return TRUE;
}

bool seek(Open* o, int64_t by, DWORD from) {
    const int64_t base = from == FILE_BEGIN ? 0 : from == FILE_CURRENT ? (int64_t)o->pos : (int64_t)g_paks[o->pak].size;
    if (base + by < 0) { SetLastError(ERROR_NEGATIVE_SEEK); return false; }
    o->pos = (uint64_t)(base + by);
    return true;
}

DWORD WINAPI set_file_pointer(HANDLE h, LONG low, PLONG high, DWORD from) {
    if (!is_ours(h)) return g_seek(h, low, high, from);
    Open* o = find(h);
    const int64_t by = high ? (int64_t)(((uint64_t)(uint32_t)*high << 32) | (uint32_t)low) : (int64_t)low;
    if (!o || !seek(o, by, from)) return INVALID_SET_FILE_POINTER;
    if (high) *high = (LONG)(o->pos >> 32);
    SetLastError(NO_ERROR);
    return (DWORD)o->pos;
}

BOOL WINAPI set_file_pointer_ex(HANDLE h, LARGE_INTEGER by, PLARGE_INTEGER now, DWORD from) {
    if (!is_ours(h)) return g_seek_ex(h, by, now, from);
    Open* o = find(h);
    if (!o || !seek(o, by.QuadPart, from)) return FALSE;
    if (now) now->QuadPart = (LONGLONG)o->pos;
    return TRUE;
}

DWORD WINAPI get_file_size(HANDLE h, LPDWORD high) {
    if (!is_ours(h)) return g_size(h, high);
    Open* o = find(h);
    if (!o) return INVALID_FILE_SIZE;
    if (high) *high = (DWORD)(g_paks[o->pak].size >> 32);
    return (DWORD)g_paks[o->pak].size;
}

BOOL WINAPI close_handle(HANDLE h) {
    if (!is_ours(h)) return g_close(h);
    Open* o = find(h);
    if (!o) return FALSE;
    uint32_t v = (uint32_t)(uintptr_t)h;
    return o->handle.compare_exchange_strong(v, 0) ? TRUE : FALSE;
}

template <typename F>
void take_import(uintptr_t addr, F*& previous, F* ours) {
    previous = *(F**)addr;
    hotpatch_import(addr, ours);
}

} // namespace

void install() {
    char b[8] = {0};
    if (GetEnvironmentVariableA("SQUIROLL_PAK", b, sizeof b) > 0) {
        if (b[0] == 'o') return;
        g_check = b[0] == 'c';
    }
    g_data = (uint8_t*)VirtualAlloc(nullptr, BLOCK * NBLOCK, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!g_data) { log_printf("!! [pak] no memory, the game reads its files itself\n"); return; }
    InitializeCriticalSection(&g_lock);
    take_import(0x38814C_R, g_read, &read_file);
    take_import(0x3881EC_R, g_seek, &set_file_pointer);
    take_import(0x3882EC_R, g_seek_ex, &set_file_pointer_ex);
    take_import(0x388258_R, g_size, &get_file_size);
    take_import(0x3881DC_R, g_close, &close_handle);
    take_import(0x3881E0_R, g_create, &create_file);   // last: only now can the game get one of our handles
    log_printf("[pak] data files stay open%s\n", g_check ? " (checking every read)" : "");
}

} // namespace pak_files
