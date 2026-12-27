#include <windows.h>
#include <stdio.h>
#include <string.h>

#include "load_profile.h"
#include "log.h"
#include "util.h"

// SQUIROLL_LOADPROF=1: samples the main thread every millisecond while a frame
// takes longer than 30 ms, and writes one line per sample to aocf_loadprof_<pid>.txt:
// the frame, where it is, and the game's code addresses on its stack.
namespace load_profile {

namespace {
struct Sample { uint32_t frame, eip, ret[12]; };
constexpr uint32_t MAX_SAMPLES = 20000;
Sample* g_samples;
volatile LONG g_n;
volatile LONG g_frame;
volatile DWORD g_start;
HANDLE g_main;

bool is_call(uint32_t ret) {
    const uint8_t* p = (const uint8_t*)(uintptr_t)ret;
    return p[-5] == 0xE8 || (p[-6] == 0xFF && p[-5] == 0x15) || (p[-2] == 0xFF && (p[-1] & 0xF8) == 0xD0) ||
           (p[-3] == 0xFF && (p[-2] & 0xF8) == 0x50) || (p[-6] == 0xFF && (p[-5] & 0xF8) == 0x90);
}

DWORD WINAPI sampler(LPVOID) {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    const uint32_t lo = (uint32_t)base_address + 0x1000, hi = (uint32_t)base_address + 0x388000;
    for (;;) {
        Sleep(1);
        if (!g_start || GetTickCount() - g_start < 30 || g_n >= (LONG)MAX_SAMPLES) continue;
        Sample s = {};
        s.frame = g_frame;
        if (SuspendThread(g_main) == (DWORD)-1) continue;
        CONTEXT c; c.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(g_main, &c)) {
            s.eip = c.Eip;
            int k = 0;
            const uint32_t* sp = (const uint32_t*)c.Esp;
            SIZE_T got = 0; static uint32_t stack[1024];
            ReadProcessMemory(GetCurrentProcess(), sp, stack, sizeof stack, &got);
            for (uint32_t i = 0; i < got / 4 && k < 12; ++i)
                if (stack[i] >= lo && stack[i] < hi && is_call(stack[i]))
                    s.ret[k++] = stack[i] - (uint32_t)base_address;
        }
        ResumeThread(g_main);
        g_samples[g_n] = s;
        InterlockedIncrement(&g_n);
    }
}
}

void start() {
    char b[4];
    if (!GetEnvironmentVariableA("SQUIROLL_LOADPROF", b, sizeof b)) return;
    g_samples = (Sample*)VirtualAlloc(nullptr, sizeof(Sample) * MAX_SAMPLES, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_main, 0, FALSE, DUPLICATE_SAME_ACCESS);
    if (g_samples && g_main) CloseHandle(CreateThread(nullptr, 0, sampler, nullptr, 0, nullptr));
}

void frame(uint32_t n) {
    if (!g_samples) return;
    g_frame = n;
    g_start = GetTickCount() | 1;
}

void finish() {
    if (!g_samples) return;
    g_start = 0;
    char path[64];
    snprintf(path, sizeof path, "aocf_loadprof_%lu.txt", GetCurrentProcessId());
    FILE* f = fopen(path, "w");
    if (!f) return;
    for (LONG i = 0; i < g_n; ++i) {
        const Sample& s = g_samples[i];
        HMODULE m = nullptr; char name[64] = "?";
        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)s.eip, &m);
        if (m) { char p[MAX_PATH]; GetModuleFileNameA(m, p, MAX_PATH); const char* q = strrchr(p, '\\'); lstrcpynA(name, q ? q + 1 : p, sizeof name); }
        fprintf(f, "%u %s+%X", s.frame, name, s.eip - (uint32_t)(uintptr_t)m);
        for (uint32_t r : s.ret) if (r) fprintf(f, " %X", r);
        fputc('\n', f);
    }
    fclose(f);
}

}
