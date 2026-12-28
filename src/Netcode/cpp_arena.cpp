// safetyhook MUST be included before any squiroll header — util.h #defines
// the calling-convention keywords as attribute macros and safetyhook uses
// those identifiers as method names. (Same ordering constraint as
// sq_arena.cpp.)
#include <safetyhook.hpp>

#include <windows.h>
#include <stdint.h>
#include <string.h>

#include "cpp_arena.h"
#include "crash_handler.h" // register_thread for the hardware watchpoint
#include "patch_utils.h"   // _R address literal
#include "util.h"
#include "log.h"
#include "sq_arena.h"      // sq_arena::base/capacity  (for the [arenas] dump)
#include "snapshot_ring.h" // snapshot_ring::gl_capture (game-loop render-dispatch pin)
#include "sync_pin.h"      // forget freed locks (never re-apply stale lock bytes)
#include "bullet_arena.h"  // bullet_arena::base/capacity
#include "render_arena.h"
#include "fx_buffers.h"
#include "sq_gc.h"
#include "text_vb_heal.h"  // NON-snapshotted region for plugin UI (unsnapshotted scope)

namespace actor2d_log { void watch_arm(uint32_t addr); }  // Dr0 write-watch (VEH logs writer rva)

// operator new(size_t) — th155.exe 0x2E15AB. The single scalar throwing
// operator new: std::vector / std::list (_Buynode0) / std::allocator and
// effectively every C++ heap object th155 allocates routes through it.
// Hooking it captures th155's whole C++ heap into a snapshot-able arena —
// the same model sq_arena uses for the Squirrel heap. (Hooking th155.exe's
// operator new does NOT touch squiroll/GekkoNet allocations: Netcode.dll
// has its own statically-linked CRT, so the arena stays battle-scoped.)
#define OPERATOR_NEW (0x2E15AB_R)
// _free_base — th155.exe 0x312347. The CRT free chokepoint (free / operator
// delete funnel here). Range-routed: an arena pointer goes to arena_free.
#define FREE_BASE    (0x312347_R)
// malloc — th155.exe 0x306FBC. The universal C/C++ heap chokepoint: operator
// new, operator new[] and direct malloc all funnel here. Hooked only to
// record call sites (DIAGNOSTIC) — not routed.
#define MALLOC_FN    (0x306FBC_R)
// _beginthreadex — th155.exe 0x3105AC. Every th155 worker thread (audio,
// loaders, ...) is spawned here. Hooked so each thread can be tagged by its
// start routine at creation: the audio thread is then excluded from the
// arena from boot, before it allocates anything.
#define BEGINTHREADEX (0x3105AC_R)

// Frame/rollback counters owned by gekko_bridge — used to tag connection-lifecycle
// trace lines so a forward save can be diffed against its rollback re-sim.
namespace gekko_bridge { extern int g_trace_frame; extern int g_trace_rb;     bool is_session_started(); bool is_active(); bool is_holding_transition(); void hide_unconfirmed_inputs(bool hide);
}

namespace cpp_arena {
namespace {
static void forget_fades_from(int frame);

// 128 MB. Holds th155's live C++ heap; the per-frame snapshot copies only
// [base, base+bump). Overflow falls back to the real allocator gracefully.
// Sized for the WHOLE process's C++ heap (arena armed for the process
// lifetime), not just the battle.
static constexpr uint32_t ARENA_SIZE = 128u * 1024 * 1024;
static constexpr int      CLS_MIN_SH = 4;    // 16-byte smallest block
static constexpr int      CLS_MAX_SH = 24;   // 16 MB largest block
static constexpr int      NCLS       = CLS_MAX_SH - CLS_MIN_SH + 1;
static constexpr uint32_t HDR_MAGIC  = 0x42504143;  // 'CAPB' — allocated block
static constexpr uint32_t META_MAGIC = 0x4D504143;  // 'CAPM'

static constexpr uint32_t PGSH = 12;
static constexpr uint32_t PGSZ = 1u << PGSH;
static constexpr uint32_t NPG  = ARENA_SIZE / PGSZ;   // 32768 pages

// 16-byte block header; keeps the payload 16-byte aligned.
struct Hdr {
    uint32_t cls;        // size-class shift, CLS_MIN_SH..CLS_MAX_SH
    uint32_t reqsize;    // allocated: requested payload size. FREED: the arena
                         // frame it was freed on (quarantine stamp).
    uint32_t link;       // free block: free-list link (arena offset of next).
                         // allocated block: caller RVA of the operator-new /
                         // raw_alloc site — DIAGNOSTIC, lets a rollback-
                         // divergent block be attributed to the code (battle
                         // vs audio vs ...) that allocated it.
    uint32_t magic;      // HDR_MAGIC while allocated, 0 while free
};
static_assert(sizeof(Hdr) == 16, "Hdr must be 16 bytes");

// Allocator metadata at arena offset 0 — a single memcpy of [base,bump)
// captures the allocator's own state AND the whole heap, so allocation is
// bit-reproducible across a rollback re-simulation.
struct Meta {
    uint32_t magic;
    uint32_t bump;             // offset of next fresh SIM block (high-water, grows up)
    uint32_t live_bytes;       // currently-handed-out payload bytes
    uint32_t free_off[NCLS];   // per-class free-list HEAD (oldest freed; 0 = empty)
    uint32_t render_bump;      // next fresh RENDER block (grows up from RENDER_BASE)
    uint32_t free_tail[NCLS];  // per-class free-list TAIL (newest freed; FIFO push here)
    uint32_t frame;            // arena frame counter (advance_frame); quarantine clock
    uint32_t reserved[6];
};

// The arena is split into a SIM region [Meta, RENDER_BASE) and a RENDER region
// [RENDER_BASE, ARENA_SIZE). Render allocs (DrawCommandSlot &c) are forward-only
// and alloc'd+freed every frame; keeping them in their OWN bump means that churn
// can NEVER move the sim's boost::signals2 connection nodes (the cpp-divergence
// root). Both regions are dirty-page captured+restored, so the sim's refs into the
// render region stay valid; cpp is excluded from the desync checksum so the render
// region diverging fwd-vs-resim is harmless. 16 MB is ample for per-frame render.
static constexpr uint32_t RENDER_BASE = 112u * 1024 * 1024;
// Frames a freed block must sit dead before arena_alloc may hand it out again.
static constexpr int32_t QUARANTINE_FRAMES = 90;

// WRITE-WATCH QUERY NARROWING: TRIED, MEASURED, REVERTED. GetWriteWatch is
// dominated by PER-CALL cost (~52 us/call) and not by the size of the range,
// so asking about less memory in more ranges is a large loss -- narrowing the
// cpp query from 91 MB in 1 range to 35 MB in 21 took getww from 380 us to
// 1344 us. The measurement, and what it means for the budget, is in
// docs/INSTRUMENTATION.md; SQUIROLL_ARENAMAP=1 below still reports coverage.

static uint8_t* g_base      = nullptr;
static Meta*    g_meta      = nullptr;
static bool     g_installed = false;


static bool     g_armed     = false;   // route operator new -> arena only while a match is armed
static bool     g_resim     = false;   // a rollback re-simulation advance is in progress
static uint32_t g_warn      = 8;
// Render-region dispatch-signal blocks (create_and_bind 0x56AB5) — payload
// offsets, registered at alloc; forward-state-pinned across every restore by
// snapshot_ring (see the note at the registration site in arena_alloc).
static uint32_t g_dispatch_sig[64];
static int      g_dispatch_sig_n = 0;
static uint32_t g_resim_skips = 0;     // real-heap frees suppressed during re-sim
static uint32_t g_xthr_skips  = 0;     // arena frees from a non-sim thread, leaked
static DWORD    g_sim_tid   = 0;       // simulation thread; once set, ONLY this
                                       // thread's operator new -> arena (keeps
                                       // the audio thread out of the snapshot)

// DIAGNOSTIC: caller of the in-flight operator new, + a quota for logging
// size-class-13 (8 KB) bump-allocations — the rollback re-sim does one extra,
// diverging cpp_arena (the DESYNC frame=11 root).
static uint32_t g_opnew_caller = 0;
static int      g_cls13_log    = 0;   // [cpp13] dump DISABLED (cpp excluded from checksum)

// DIAGNOSTIC (Phase 1, post-input-fix residual): per-advance count of the two
// divergent allocators — DrawCommandSlot reset (0x57DC0) and boost::signals2
// shared_count (0x31C00) — to test the forward-vs-re-sim asymmetry hypothesis.
static uint32_t g_diag_render = 0;
static uint32_t g_diag_signal = 0;
static uint32_t g_diag_signal_off = 0;   // signal-node allocs on a NON-sim thread

static SafetyHookInline g_h_opnew{};
static SafetyHookInline g_h_free{};
static SafetyHookInline g_h_malloc{};
static SafetyHookInline g_h_bthreadex{};
static SafetyHookInline g_h_throw{};

// _CxxThrowException(pObject, pThrowInfo) — the central MSVC C++ throw. Log every
// exception's TYPE NAME so the unhandled throw that aborts the re-sim (FASTFAIL via
// abort in RunOneFrame) is identifiable. The last [cxxthrow] before the abort is
// the culprit. 32-bit _ThrowInfo: +12 -> CatchableTypeArray; [+0]=count, [+4]=
// CatchableType*; CatchableType+4 -> TypeDescriptor; TypeDescriptor+8 -> name.
static void stdcall throw_log_hook(void* obj, void* ti) {
    static int g_throw_n = 0;
    if (ti && g_throw_n < 600) {
        const char* name = "?";
        uint32_t cta = *(uint32_t*)((char*)ti + 12);
        if (cta && *(const int*)cta > 0) {
            uint32_t ct = *(uint32_t*)(cta + 4);
            if (ct) {
                uint32_t td = *(uint32_t*)((char*)ct + 4);
                if (td) name = (const char*)(td + 8);
            }
        }
        ++g_throw_n;
        log_printf("[cxxthrow] #%d resim=%d type='%s'\n",
                   g_throw_n, (int)g_resim, name);
    }
    g_h_throw.unsafe_stdcall<void>(obj, ti);
}

// QUEUE-LEVEL FLATTEN (SQUIROLL_SYNC_WORKERS=1). Ew_sTask__SyncLayerWorkers(this,
// force_sync) dispatches the per-frame job queue. Its SYNCHRONOUS path (taken when
// force_sync!=0) calls DispatchWorkerTask() which DRAINS the global job queue INLINE
// on the calling thread, in atomic-index order — instead of SetEvent'ing the 8
// cJobThread workers to race it. Forcing force_sync=1 while armed makes every
// per-frame worker job run in a single DETERMINISTIC order, killing the broad cpp
// divergence from concurrent worker allocation interleave. Both the forward save and
// its re-sim take this path, so the dispatch is identical. (Wall-clock perf counters
// the sync path writes into sTask .data may then need an engine_snap exclusion.)
static SafetyHookInline g_h_synclayer{};
static bool g_sync_workers = false;
// Set true around render_one_frame() (the forward-only render pass — particle draws
// run SQVM scripts whose transient boost::signals2 connections leak in the arena;
// the headless re-sim skips render entirely). While set, arena allocs go to the
// RENDER region so that leak can't move the sim bump. Render pass is single-threaded
// on the main thread (and with SYNC_WORKERS the worker drain is inline too), so a
// plain global is race-free.
static bool g_render_pass = false;
// NOTE: routing the render-effect worker DISPATCH allocations to the render region
// (a g_render_depth set around SyncLayerWorkers calls from render_effect_*) made cpp
// WORSE (24->30 frames) and re-broke eng — those allocations include sim-referenced
// state, the same coupling that dangled the DrawCommandSlot refs. The render-effect
// connection nodes are forward-only render BUT live in the sim dispatch list; they
// can't be cleanly separated by alloc-site. Left out.
static thread_local int g_render_depth = 0;   // reserved; currently always 0
static void thiscall synclayer_hook(int task, int force_sync) {
    int fs = (g_sync_workers && g_armed) ? 1 : force_sync;
    g_h_synclayer.unsafe_thiscall<int>(task, fs);
}

// DIAG: Ew_draw_effect_instance (0x10A080) = the per-effect GPU draw, called inside
// the particle draw vtable[19] alongside SQVM__Call_3. Log frame/rb to settle whether
// the HEADLESS re-sim runs the effect draw at all (rb>0 = it does -> divergence is
// alloc churn; rb==0 only -> fwd/resim ASYMMETRY -> the draw's script side-effects
// must be replayed or excluded).
static SafetyHookInline g_h_draw{};
static int thiscall draw_eff_hook(int self, int fb) {
    // Log rb per call (forward nf<20, re-sim nr<200) to settle whether the re-sim
    // GPU-draws. rb>0 present => re-sim DOES draw (divergence is alloc churn, not
    // an asymmetry). rb==0 ONLY => re-sim skips the draw (asymmetry).
    static int nf = 0, nr = 0;
    int rb = gekko_bridge::g_trace_rb;
    if (rb == 0 ? (nf < 20 && ++nf) : (nr < 200 && ++nr))
        log_printf("[draweff] rb=%d\n", rb);
    static int chain = 0;
    if (chain == 0) {
        ++chain;
        volatile uint32_t marker = 0;
        const uint32_t* sp = (const uint32_t*)&marker;
        log_printf("[drawchain] (fresh) caller chain rva:\n");
        for (int k = 0, shown = 0; k < 90 && shown < 14; ++k) {
            uint32_t rva = sp[k] - (uint32_t)base_address;
            if (rva >= 0x1000 && rva < 0x300000) {
                log_printf("[drawchain]   stk[+0x%02X] rva=%08X\n", k * 4, rva);
                ++shown;
            }
        }
    }
    return g_h_draw.unsafe_thiscall<int>(self, fb);
}

// process_pending_script_frames (0x591D0) is th155's update_logic RunOneFrame path
// — the FORWARD-ONLY render/draw tick (squiroll's advance_one_frame deliberately
// skips it). Bracket it so the particle-draw allocations (the SQVM transient
// connection nodes that otherwise churn the sim bump) land in the arena's render
// region instead. This is the CORRECT bracket point (render_one_frame was not — the
// draws are slots under THIS RunOneFrame, not drawing_related).
// DISABLED bracket: routing process_pending_script_frames' allocs to the render
// region made cpp 24->38 (it allocates sim-referenced render-ScriptAPI state, not
// just the transient draw nodes). Routing is dead. Hook kept as a no-op anchor.
static SafetyHookInline g_h_pendframes{};
static void thiscall pendframes_hook(int self) {
    g_h_pendframes.unsafe_thiscall<int>(self);
}

// LOG: generate_trail_mesh (0x159320) writes the trail vertices into *(this+164).
// Confirm (a) does the re-sim call it (rb>0?), (b) is *(this+164) the diverging cpp
// region (~off 0x5B6C000 = the per-frame dynamic vertex-buffer ring), (c) the vec at
// +168 and the count at +160. This settles whether the divergence is the render
// dynamic-VB ring (per-frame scratch that the re-sim never writes) sitting in the snap.
// FIX: set_number_digit_display (0x158A40) rebuilds a TF4_Number's per-digit quad
// buffer (in the cpp arena = snapshotted) from the number's value field (in the object
// at 0x1AF0xxxx = real heap, NOT snapshotted / NOT rolled back). On a rollback re-sim
// the restored buffer is already the forward's frame-N digits, but the script (running
// in RunOneFrame) calls SetValue with the non-rolled-back, divergent value and rewrites
// the buffer -> the SOLE residual cpp divergence (a HUD number, not gameplay; sq/bt are
// clean). Suppress the rebuild during re-sim: the buffer stays consistent with the
// snapshot, and the next forward render rebuilds it for display. SQUIROLL_NUMDIG_FIX=0
// disables (default on).
// GetFPS (0xEA20) returns dword_4D9F0C[891] — a real-time FPS counter the render loop
// updates. The HUD FPS overlay (gauge_vs.nut: this.fps.SetValue(::GetFPS())) feeds it
// into a TF4_Number whose digit buffer IS in the snapshotted cpp arena, so the headless
// re-sim (reading the live, non-rolled-back counter at varying real-times) writes
// different digits -> the residual cpp divergence (proven via Dr0 -> set_number_digit_
// display -> gauge_vs.nut FPS). Force GetFPS deterministic; the overlay just freezes.
// HUD-number geometry exclusion. Every TF4_Number's per-digit quad buffer (this+84,
// up to this+108 digits * 80 bytes) is render-derived display geometry living in the
// cpp arena. The number OBJECT (incl. value/refcounts) lives in a non-rolled-back
// real-heap NetworkNode pool, so rolling back only the geometry makes them inconsistent
// -> residual cpp divergence (combo/damage at f=27+) + likely the shared_ptr-deleter
// crash. Record these pages here (set_number_digit_display sees every number each frame)
// and EXCLUDE them from snapshot capture/restore + the divergence diagnostic, so the
// numbers are fully out of rollback (re-rendered each frame from the live value).
static constexpr uint32_t ARENA_PAGES = ARENA_SIZE / 4096u;
static uint32_t g_num_pages[ARENA_PAGES / 32];   // bitset of excluded cpp pages
static SafetyHookInline g_h_numdigit{};
static void thiscall numdigit_hook(int self, int value) {
    uint32_t buf  = *(uint32_t*)(self + 84);
    uint32_t base = (uint32_t)(uintptr_t)g_base;
    if (base && buf >= base && buf < base + ARENA_SIZE) {
        uint32_t bytes = (*(uint32_t*)(self + 108) + 2u) * 80u;   // digits*80 + slack
        uint32_t p0 = (buf - base) / 4096u;
        uint32_t p1 = (buf - base + bytes) / 4096u;
        for (uint32_t pg = p0; pg <= p1 && pg < ARENA_PAGES; ++pg)
            g_num_pages[pg >> 5] |= (1u << (pg & 31));
    }
    g_h_numdigit.unsafe_thiscall<void>(self, value);
}

// Our own DLL's loaded [base, base+size) range. A ScriptAPI `this` can NEVER live
// inside Netcode.dll — if RunOneFrame is invoked with such a `this`, it is a
// corrupted boost::signals2 slot dispatch (a connection node whose bound target
// resolved to {0x2FAD0, &g_h_runone}). Computed once from an address known to be
// in our .text.
static uint32_t g_self_lo = 0, g_self_hi = 0;
static void compute_self_range() {
    if (g_self_hi) return;
    HMODULE h = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                           GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)&compute_self_range, &h) && h) {
        const uint8_t* b = (const uint8_t*)h;
        const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)b;
        const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(b + dos->e_lfanew);
        g_self_lo = (uint32_t)(uintptr_t)b;
        g_self_hi = g_self_lo + nt->OptionalHeader.SizeOfImage;
    }
}
static inline bool self_is_ours(uint32_t p) {
    return g_self_hi && p >= g_self_lo && p < g_self_hi;
}

// I2 PROBE: a ScriptAPI dispatched via a SCRIPT-HELD pointer must be sim state —
// if it lives in the RENDER bump region (which leaks forward and REWINDS on
// rollback), its memory gets reused by later render allocs and the dispatch
// crashes (the +0x305AE READ-of-0xFFFFFF08: first dword = an RGBA color).
// Log the block header (self-16) once per unique offset: link = the allocating
// caller RVA -> names the misrouted allocation site so its routing can be fixed.
static void probe_render_region_dispatch(int self, const char* who) {
    if (!g_base) return;
    uint32_t gb = (uint32_t)(uintptr_t)g_base;
    if ((uint32_t)self < gb + RENDER_BASE || (uint32_t)self >= gb + ARENA_SIZE) return;
    static uint32_t seen[24]; static int nseen = 0;
    uint32_t off = (uint32_t)self - gb;
    for (int k = 0; k < nseen; ++k) if (seen[k] == off) return;
    if (nseen >= 24) return;
    seen[nseen++] = off;
    const uint32_t* h = (const uint32_t*)(uintptr_t)((uint32_t)self - 16);
    log_printf("[rrdisp] %s on RENDER-REGION obj self=%08X off=0x%X "
               "hdr{cls=%u req=%u link_rva=%05X magic=%08X} [0]=%08X f=%d rb=%d\n",
               who, (uint32_t)self, off, h[0], h[1], h[2], h[3],
               *(const uint32_t*)(uintptr_t)self,
               gekko_bridge::g_trace_frame, gekko_bridge::g_trace_rb);
}

// DIAG: which Act::ScriptAPI::RunOneFrame (0x2FAD0) invokes the forward-only draw
// slots? Log `this` + rb. A `this` that appears with rb==0 ONLY is the draw/render
// ScriptAPI the re-sim skips (advance_one_frame's main+bg run on both rb=0 and rb>0).
// ROLLBACK SERIALIZATION LOCK. Held by the sim thread across a snapshot restore
// (and capture) and acquired by runone_hook around every RunOneFrame. th155 runs
// RunOneFrame on THREE ScriptAPIs from THREE threads — the sim advance
// (0x49B01C), the game-loop render dispatch (Manbow_main_game_loop ->
// g_gameloop_scriptapi 0x49AFBC, UNLOCKED), and the background ScriptAPI worker
// (bg_scriptapi_thread_loop -> g_bg_scriptapi 0x49AF9C). The last two walk
// boost::signals2 connection lists that live in the rolled-back cpp arena,
// concurrently with the sim thread's restore rewriting them -> corrupt walk ->
// the distance=10 game-loop dispatch abort + worker-hang classes. Serialize: no
// RunOneFrame runs while a restore is in flight, and vice-versa. Recursive (a
// CRITICAL_SECTION is) so the sim thread's own advance-RunOneFrame then
// capture/restore nest harmlessly on one thread.
static CRITICAL_SECTION g_rollback_cs;
static bool             g_rollback_cs_init = false;
// HANG DIAGNOSTIC: who currently holds g_rollback_cs (0 = free) + a label, and
// the game-loop thread id. The watchdog prints these so the all-thread hangdump
// can be read by tid: if the game-loop thread holds the lock and is parked in a
// WaitForSingleObject, that's the deadlock (it waits on something the blocked
// sim must produce).
static volatile DWORD       g_rbcs_owner_tid   = 0;
static const char* volatile g_rbcs_owner_label = "";
static volatile DWORD       g_gameloop_tid     = 0;
static volatile DWORD       g_bg_tid           = 0;

static SafetyHookInline g_h_runone{};
static void thiscall runone_hook(int self) {
    static int n = 0;
    // ROLLBACK CRASH GUARD: a corrupted boost::signals2 slot fires RunOneFrame with
    // this == &g_h_runone (our own SafetyHookInline, in Netcode.dll). The body then
    // walks our hook object as a ScriptAPI signal and does `lock inc` on a read-only
    // .text address (control-block field = &runone_hook) -> 0xC0000005. That `this`
    // is never a real ScriptAPI, so skip the call entirely (the corrupt dispatch is
    // a no-op instead of a crash; render self-corrects next forward frame).
    compute_self_range();
    if (self_is_ours((uint32_t)self) || (uint32_t)self < 0x10000) {
        static int badn = 0;
        if (badn < 40) { ++badn;
            log_printf("[runone] SKIP bad this=%08X rb=%d f=%d [0]=%08X [4]=%08X (in-our-dll=%d)\n",
                       (uint32_t)self, gekko_bridge::g_trace_rb, gekko_bridge::g_trace_frame,
                       (uint32_t)self >= 0x10000 ? *(uint32_t*)self : 0,
                       (uint32_t)self >= 0x10000 ? *(uint32_t*)(self + 4) : 0,
                       (int)self_is_ours((uint32_t)self)); }
        return;
    }
    probe_render_region_dispatch(self, "RunOneFrame");
    // One-shot: are the main game-loop ScriptAPI (g_gameloop_scriptapi @0x49AFBC) and
    // the sim ScriptAPI (advance_one_frame drives *0x49B01C) the SAME object? Decides
    // whether the crash's render-connection list can be excluded as a whole ScriptAPI.
    static bool dumped_api = false;
    if (!dumped_api) {
        dumped_api = true;
        log_printf("[api] gameloop_api=%08X sim_api=%08X this=%08X\n",
                   *(uint32_t*)(0x49AFBC_R), *(uint32_t*)(0x49B01C_R), (uint32_t)self);
    }
    // Log a few of EACH: forward (rb==0) and re-sim (rb>0). The ScriptAPI `this`
    // that appears under rb==0 but NEVER under rb>0 is the forward-only draw path.
    static int nf = 0, nr = 0;
    int rb = gekko_bridge::g_trace_rb;
    if (rb == 0 ? (nf < 40 && ++nf) : (nr < 200 && ++nr)) {
        if (log_trace_on()) log_printf("[runone] this=%08X rb=%d f=%d\n", (uint32_t)self, rb,
                   gekko_bridge::g_trace_frame);
    }
    (void)n;
    // NB: tried routing the game-loop ScriptAPI's (g_gameloop_scriptapi @0x49AFBC, the
    // FORWARD-ONLY render dispatch — separate from the re-sim's sim ScriptAPI @0x49B01C)
    // RunOneFrame allocations to the render region + skipping that region from the
    // snapshot, to take render-dispatch state out of rollback (the crash = its restored
    // connection list referencing freed objects). But the SIM references render objects,
    // so excluding the region broke sq/eng. Render/sim aren't page-separable. Reverted.
    // NB: routing the game-loop's whole RunOneFrame to the render region broke the SIM
    // (sqDIV) — it allocates sq-referenced state too, not just render-dispatch. Reverted.
    // Snapshot the render-dispatch graph at the stable RunOneFrame-end; the collision with
    // re-simmed sim objects is handled by an identity check in gl_pin_restore.
    // Serialize the NON-sim ScriptAPI walks (game-loop 0x49AFBC, bg 0x49AF9C —
    // other threads) against a concurrent restore. Do NOT lock the SIM advance's
    // RunOneFrame (g_sim_scriptapi 0x49B01C): it internally waits on the worker /
    // bg threads (SyncLayerWorkers, HasPendingFrame catch-up), and holding
    // g_rollback_cs while waiting for a thread that must ENTER g_rollback_cs
    // deadlocks (the 0xC0DE hang: game-loop+bg blocked in runone_hook's
    // EnterCriticalSection while the sim advance held it and waited). The sim
    // thread's serialization comes from capture()/restore() holding the lock —
    // NOT from its own advance — so excluding 0x49B01C is correct and safe.
    bool sim_api = ((uint32_t)self == *(uint32_t*)(0x49B01C_R));
    bool gl_api  = ((uint32_t)self == *(uint32_t*)(0x49AFBC_R));
    // [#28] g_render_front_scriptapi (0x49B02C) = th155's FRONT-render dispatch
    // (Manbow__RenderFrontPass_lookup @0x56710, fired from window_render). It is
    // RENDER-ONLY / forward-frame-only (skipped in re-sims), so everything it
    // allocates — every UI glyph/vertex buffer for th155's HUD AND any plugin
    // UI.Core.Text — is forward-only render output that must NOT be snapshotted:
    // the rollback rewinding it out from under the driver's async processing is
    // the nvwgf2um exec-at-heap crash. Route the whole front-render pass into the
    // non-snapshotted render_arena. (The plugin-connection half is handled by the
    // squiroll-owned slot; this fixes the glyph-churn half for ALL UI.)
    bool front_api = ((uint32_t)self == *(uint32_t*)(0x49B02C_R));
    DWORD tid = GetCurrentThreadId();
    if (gl_api) g_gameloop_tid = tid;
    else if (!sim_api) g_bg_tid = tid;   // background ScriptAPI thread
    // Lock by THREAD, not by ScriptAPI pointer: the lock's whole purpose is to
    // keep OTHER threads out of the arena while the SIM THREAD's restore
    // rewrites it — the sim thread can never race its own restore. Locking a
    // non-sim-pointer dispatch that happens to run ON the sim thread (round-2
    // setup runs other ScriptAPIs there, incl. render slots doing D3D uploads)
    // deadlocks: sim thread holds g_rollback_cs -> blocks in the NVIDIA driver
    // waiting on GPU work only the game-loop thread can complete -> game-loop
    // thread is parked HERE on EnterCriticalSection (fs_hang_0xEAC9, round-2
    // f=201: owner=sim tid labeled bg-runone, gl thread at ntdll+0x7B00C from
    // Netcode+0x17F50).
    bool on_sim_thread = (g_sim_tid != 0 && tid == g_sim_tid);
    bool take_lock = !sim_api && !on_sim_thread && g_rollback_cs_init;
    if (take_lock) {
        EnterCriticalSection(&g_rollback_cs);
        g_rbcs_owner_tid = tid;
        g_rbcs_owner_label = gl_api ? "gameloop-runone" : "bg-runone";
    }
    if (front_api) render_arena::enter();   // front-render allocs -> non-snapshotted
    if (sim_api && on_sim_thread && gekko_bridge::is_active())
        forget_fades_from(gekko_bridge::g_trace_frame);
    g_h_runone.unsafe_thiscall<int>(self);
    if (front_api) render_arena::leave();
    if (gl_api) snapshot_ring::gl_capture();
    if (take_lock) {
        g_rbcs_owner_tid = 0; g_rbcs_owner_label = "";
        LeaveCriticalSection(&g_rollback_cs);
    }
}

// DIAG (SQUIROLL_EFTTRACE): Ew_sEffect__CreateEffectGroup (0xEBEB0) — count
// effect-group spawns per forward/re-sim to decide if the f=165 spark spawn is
// render-only (fires rb==0 only -> route to render region) or a sim divergence
// (fires inconsistently across re-sims -> uncaptured state). Logs the immediate
// caller so the spawn SITE (script vs layer-task tick) is named.
static SafetyHookInline g_h_eftgroup{};
static uint32_t g_eft_fwd = 0, g_eft_resim = 0;
static int thiscall eftgroup_hook(int mgr, int* tmpl, int block) {
    uint32_t caller = (uint32_t)(uintptr_t)_ReturnAddress() - (uint32_t)base_address;
    int rb = gekko_bridge::g_trace_rb;
    if (rb) ++g_eft_resim; else ++g_eft_fwd;
    static int nlog = 0;
    if (nlog < 120) { ++nlog;
        log_printf("[efttrace] CreateEffectGroup f=%d rb=%d caller_rva=%05X (fwd=%u resim=%u)\n",
                   gekko_bridge::g_trace_frame, rb, caller, g_eft_fwd, g_eft_resim); }
    return g_h_eftgroup.unsafe_thiscall<int>(mgr, tmpl, block);
}

// DIAG: confirm the slot-list shared_count divergence. signal_lock_slot_list (0x304F0)
// reads the signal's slot-list shared_ptr from the ScriptAPI object: this+0 = list head,
// this+4 = shared_count control block (sc+4 = use_count, sc+8 = weak_count). The crash
// (HasPendingFrame 0x2FA7E) fires only if use_count is driven to 0 by the rollback. Log
// the game-loop ScriptAPI's signal state at HasPendingFrame entry, tagged frame/rb, to
// catch use_count dropping to 0 (and the exact sc address to decouple).
static SafetyHookInline g_h_haspend{};
static char thiscall haspend_hook(int self) {
    // Same corrupted-slot guard as runone_hook: a this inside our own DLL is not a
    // real ScriptAPI; calling the original would `lock inc` a read-only .text addr.
    compute_self_range();
    if (self_is_ours((uint32_t)self) || (uint32_t)self < 0x10000) {
        static int badn = 0;
        if (badn < 20) { ++badn;
            log_printf("[haspend] SKIP bad this=%08X rb=%d f=%d\n", (uint32_t)self,
                       gekko_bridge::g_trace_rb, gekko_bridge::g_trace_frame); }
        return 0;
    }
    probe_render_region_dispatch(self, "HasPendingFrame");
    uint32_t head = *(uint32_t*)(self + 0);
    uint32_t sc   = *(uint32_t*)(self + 4);
    uint32_t gb = (uint32_t)(uintptr_t)g_base;
    bool in_arena = (sc >= gb && sc < gb + ARENA_SIZE);
    int use = -2, weak = -2;
    if (in_arena) { use = *(int*)(sc + 4); weak = *(int*)(sc + 8); }
    bool gl = ((uint32_t)self == *(uint32_t*)(0x49AFBC_R));
    // PIN OUT-OF-ARENA SLOT-LIST CONTROL BLOCKS (2026-09-05). Symbolized crash
    // (240 s dual baseline, twice): abort <- __purecall <- RunOneFrame 0x2FD14
    // (the slot-list lock release, vtbl+4 _Destroy) during a RE-SIM. A control
    // block whose vtable is the abstract _Ref_count_base = one that was already
    // deleted. Chain: the ScriptAPI's slot-list sc lives OUTSIDE the arenas
    // (allocated pre-arm / off-thread), the list gets replaced (copy-on-write on
    // connect/disconnect) and the OUT block is deleted forward; a later rollback
    // rewinds the ScriptAPI's pointer to that OUT block, whose bytes were never
    // rewound -> dead vtable -> purecall. Fix: the first time we see an OUT sc
    // on any ScriptAPI, take one extra strong + weak ref so it can never be
    // deleted (a few dozen leaked bytes per distinct block). Arena blocks are
    // rewound consistently and need nothing.
    // Only the two REWOUND dispatchers matter (sim 0x49B01C, game-loop 0x49AFBC),
    // and only while a rollback session is LIVE: the round transition swaps the
    // game-loop dispatcher's list every frame (forward-only, never rewound) and
    // pinning those just leaks.
    bool rewound_api = gl || ((uint32_t)self == *(uint32_t*)(0x49B01C_R));
    if (rewound_api && gekko_bridge::is_session_started() && !in_arena && sc >= 0x10000) {
        static uint32_t pinned[32]; static int npin = 0;
        bool seen = false;
        for (int i = 0; i < npin; ++i) if (pinned[i] == sc) { seen = true; break; }
        if (!seen) {
            MEMORY_BASIC_INFORMATION mbi;
            bool ok = VirtualQuery((void*)(uintptr_t)sc, &mbi, sizeof mbi) == sizeof mbi &&
                      mbi.State == MEM_COMMIT && !(mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) &&
                      (uintptr_t)sc + 12 <= (uintptr_t)mbi.BaseAddress + mbi.RegionSize;
            uint32_t vt = ok ? *(uint32_t*)sc : 0;
            int u = ok ? *(int*)(sc + 4) : -1, w = ok ? *(int*)(sc + 8) : -1;
            const uint8_t* img = (const uint8_t*)base_address;
            uint32_t img_sz = ((const IMAGE_NT_HEADERS*)(img + ((const IMAGE_DOS_HEADER*)img)->e_lfanew))
                                  ->OptionalHeader.SizeOfImage;
            bool vt_in_img = vt >= (uint32_t)base_address && vt < (uint32_t)base_address + img_sz;
            if (ok && vt_in_img && u > 0 && w > 0 && u < 100000 && w < 100000) {
                InterlockedIncrement((volatile LONG*)(sc + 4));
                InterlockedIncrement((volatile LONG*)(sc + 8));
                if (npin < 32) pinned[npin++] = sc;
                log_printf("[haspend] PIN OUT sc=%08X self=%08X%s vt=%08X use %d->%d weak %d->%d f=%d rb=%d\n",
                           sc, (uint32_t)self, gl ? "*GL" : "", vt, u, u + 1, w, w + 1,
                           gekko_bridge::g_trace_frame, gekko_bridge::g_trace_rb);
            } else {
                static int nbad = 0;
                if (nbad < 10) { ++nbad;
                    log_printf("[haspend] OUT sc=%08X self=%08X%s NOT pinnable (ok=%d vt=%08X use=%d weak=%d) f=%d rb=%d\n",
                               sc, (uint32_t)self, gl ? "*GL" : "", (int)ok, vt, u, w,
                               gekko_bridge::g_trace_frame, gekko_bridge::g_trace_rb); }
            }
        }
    }
    // SELF-HEAL (2026-07-01): a dead control block (use<=0) on the PERSISTENT
    // game-loop signal is always corruption — entering the original would lock
    // (0->1), release (1->0) and dispose a live slot list, then spin forever in
    // the catch-up loop (the 5/10 hang). The signal's rest state is use=1
    // weak=1 by construction (it owns exactly one ref); restore it and let the
    // dispatch proceed. Loud log so occurrences stay visible; with the restore
    // step-0 fix + preservation removed this should fire rarely or never.
    if (gl && in_arena && use <= 0) {
        *(int*)(sc + 4) = 1;
        *(int*)(sc + 8) = 1;
        static int nheal = 0;
        if (nheal < 60) { ++nheal;
            log_printf("[haspend] SELF-HEAL gl sc=%08X use %d->1 weak %d->1 f=%d rb=%d\n",
                       sc, use, weak, gekko_bridge::g_trace_frame, gekko_bridge::g_trace_rb); }
        use = 1; weak = 1;
    }
    // DANGER = the release decrement will hit 0 (use<=0 going in) or sc is a bad ptr.
    // use==1 is HEALTHY (signal holds 1 ref). An OUT-of-arena sc that has been
    // OUT since before the fight (f=-1) is a ScriptAPI whose control block just
    // lives on the real heap (pre-arm/off-thread alloc) — benign; log each
    // distinct (self,sc) pair ONCE instead of 600 spam lines.
    bool danger = (!in_arena) || (use <= 0);
    static uint32_t seen_pairs[32][2]; static int nseen = 0;
    if (danger) {
        bool dup = false;
        for (int i = 0; i < nseen; ++i)
            if (seen_pairs[i][0] == (uint32_t)self && seen_pairs[i][1] == sc) { dup = true; break; }
        if (!dup) {
            if (nseen < 32) { seen_pairs[nseen][0] = (uint32_t)self; seen_pairs[nseen][1] = sc; ++nseen; }
            log_printf("[haspend] f=%d rb=%d self=%08X%s head=%08X sc=%08X(%s) use=%d weak=%d  <-DANGER\n",
                       gekko_bridge::g_trace_frame, gekko_bridge::g_trace_rb, (uint32_t)self,
                       gl ? "*GL" : "", head, sc, in_arena ? "arena" : "OUT", use, weak);
        }
    }
    (void)head;
    return g_h_haspend.unsafe_thiscall<char>(self);
}

// concurrent_list_erase_node (0x13D80) — __thiscall(container, out, key, node_ref).
// RunOneFrame calls this to erase a disconnected boost::signals2 connection from
// the ScriptAPI per-frame dispatch list. The list/cursor diverging across the
// rollback re-sim is the cpp root. Log every erase tagged with frame/rb/thread +
// the string key + node addr, so a forward run can be diffed against its re-sim to
// find the connection that erases on a DIFFERENT frame (and whether a worker thread
// is doing it).
static SafetyHookInline g_h_erase{};
static uint32_t* thiscall erase_log_hook(int* self, uint32_t* out, int* key, int** node) {
    void* nodeaddr = node ? (void*)*node : nullptr;
    // MSVC std::string key: size at +16; SSO buffer at +0, else heap ptr at +0.
    const char* ks = (const char*)key;
    if (key && ((const uint32_t*)key)[4] >= 16) ks = *(const char**)key;
    uint32_t* r = g_h_erase.unsafe_thiscall<uint32_t*>(self, out, key, node);
    static int n = 0;
    if (n < 40000) {
        ++n;
        log_printf("[erase] f=%d rb=%d tid=%u node=%p cnt=%d key='%.24s'\n",
                   gekko_bridge::g_trace_frame, gekko_bridge::g_trace_rb,
                   GetCurrentThreadId(), nodeaddr, self ? self[1] : -1,
                   ks ? ks : "?");
    }
    return r;
}

// Threads whose operator new must NEVER reach the arena — the audio thread
// above all. Populated by the _beginthreadex hook from each thread's start
// routine, so the exclusion is live from the thread's first instruction.
static DWORD    g_excl_tid[16] = {0};
static int      g_n_excl_tid   = 0;
// Start-routine RVA window that marks a thread as audio/non-sim. Filled in
// from the [thread] log; 0,0 = match nothing (log-only first pass).
static uint32_t g_audio_lo = 0;
static uint32_t g_audio_hi = 0;

// "Deterministic workers" — additional threads beyond g_sim_tid that ARE
// allowed to allocate into the arena. The Ew::cJobThread workers spawned
// via Manbow__EwCJobThread__StartAddress (RVA 0x1205A0) handle per-frame
// task dispatch and DO mutate game state (boost::signals2 grouped_list
// connection inserts, etc). Until 2026-05-27 these were locked out of the
// arena by the sim-only gate, so their allocations landed in the real
// Win32 heap which is NOT snapshotted — that's the source of the freeze-
// on-hit during rollback re-sim: re-sim's boost::signals2 mutations
// duplicated the forward-sim state, eventually corrupting the
// grouped_list trees with cycles.
//
// We identify these threads at _beginthreadex time by matching start
// against the cJobThread StartAddress thunk. Once added here, the same
// gate that admits the sim thread admits these too.
static DWORD    g_worker_tid[64] = {0};
static int      g_n_worker_tid   = 0;
// Start-routine RVA window for the cJobThread StartAddress thunk.
// 0x1205A0 is the single entry point (StartAddress in IDB) — we match
// it exactly. lo<=srva<hi range is left for any future cohort that needs
// wider matching.
static uint32_t g_worker_start_lo = 0x1205A0;
static uint32_t g_worker_start_hi = 0x1205A1;

static bool thread_excluded(DWORD tid) {
    for (int i = 0; i < g_n_excl_tid; ++i)
        if (g_excl_tid[i] == tid) return true;
    return false;
}

static bool thread_is_worker(DWORD tid) {
    for (int i = 0; i < g_n_worker_tid; ++i)
        if (g_worker_tid[i] == tid) return true;
    return false;
}

// The arena is armed for the whole process lifetime and th155 hits operator
// new / _free_base from MULTIPLE THREADS (background resource loading). The
// bump pointer and per-class free lists are not atomic, so arena_alloc and
// arena_free serialise on this lock. A Win32 CRITICAL_SECTION is recursive,
// so nested entry (any future arena_realloc -> arena_alloc) is safe.
// Initialised by install() before the hooks go live.
static CRITICAL_SECTION g_lock;

// DIAGNOSTIC: ring of recent th155 malloc() calls (caller RVA + size + ptr),
// recorded only while armed. trace_alloc() walks it to attribute a divergent
// pointer to the exact allocation call site.
struct MallocRec { uint32_t caller; uint32_t size; uint32_t ptr; };
static constexpr int MW_RING = 16384;
static MallocRec  g_mw[MW_RING];
static uint32_t   g_mw_idx = 0;

// DIAGNOSTIC: per-frame arena alloc/free sequence trace. Records every
// arena event of a chosen frame so the forward run and a rollback re-sim
// of that SAME frame can be diffed event-by-event — the first mismatch is
// the exact point the re-sim deviates. See trace_reset / trace_check.
struct TraceEv { uint8_t op; uint32_t size, caller, off; };  // op 1=alloc 2=free
static constexpr uint32_t TRACE_CAP   = 65536;
static TraceEv  g_tr[TRACE_CAP];          // the current advance's events
static uint32_t g_tr_n        = 0;
// Per-frame ring of forward alloc sequences: a re-sim of ANY frame diffs
// against that frame's forward sequence, so the divergence ONSET frame is
// found automatically (it is run-variable). RING > rollback window (8).
static constexpr uint32_t TR_RING     = 12;
static constexpr uint32_t TR_SLOT_CAP = 8192;
static TraceEv  g_tr_ring[TR_RING][TR_SLOT_CAP];
static uint32_t g_tr_ring_n[TR_RING]     = {0};
static int32_t  g_tr_ring_frame[TR_RING];          // frame in each slot (-1 = empty)
static bool     g_tr_ring_init = false;
static int      g_tr_div_log   = 8;                // log the first N divergent frames

static void trace_rec(uint8_t op, uint32_t size, uint32_t caller, uint32_t off) {
    if (g_tr_n < TRACE_CAP) {
        TraceEv& e = g_tr[g_tr_n++];
        e.op = op; e.size = size; e.caller = caller; e.off = off;
    }
}

// Smallest class shift whose block (1<<sh) holds sizeof(Hdr)+n.
static int class_for(size_t n) {
    size_t need = n + sizeof(Hdr);
    int sh = CLS_MIN_SH;
    while (((size_t)1 << sh) < need) {
        if (sh >= CLS_MAX_SH) return CLS_MAX_SH + 1;  // too big for the arena
        ++sh;
    }
    return sh;
}

static void* arena_alloc(size_t n, bool is_render) {
    int sh = class_for(n);
    if (sh > CLS_MAX_SH) return nullptr;
    int      ci  = sh - CLS_MIN_SH;
    uint32_t blk = 1u << sh;
    uint32_t off;
    // Lock spans every read/write of g_meta->bump and g_meta->free_off[].
    EnterCriticalSection(&g_lock);
    if (is_render && (uint64_t)g_meta->render_bump + blk <= ARENA_SIZE) {
        // RENDER region bump (separate from the sim — see RENDER_BASE). Leaks like
        // the sim (no recycle); 16 MB holds plenty of per-frame render churn.
        off = g_meta->render_bump;
        g_meta->render_bump += blk;
    } else if (g_meta->free_off[ci] &&
               (int32_t)(g_meta->frame - ((Hdr*)(g_base + g_meta->free_off[ci]))->reqsize)
                   >= QUARANTINE_FRAMES) {
        // QUARANTINED RECYCLE: the FIFO head is the OLDEST freed block of this
        // class; reuse it only once it has been dead for QUARANTINE_FRAMES
        // arena frames, so any stale reader (the "immediate recycle" UAF class
        // that made plain recycling crash 7/8 seeds) is long gone. Head/tail
        // and the stamps all live in the snapshot, so forward and re-sim pop
        // the same blocks in the same order.
        off = g_meta->free_off[ci];
        uint32_t nx = ((Hdr*)(g_base + off))->link;
        g_meta->free_off[ci] = nx;
        if (!nx) g_meta->free_tail[ci] = 0;
    } else {
        if ((uint64_t)g_meta->bump + blk > RENDER_BASE) {
            if (g_warn) {
                --g_warn;
                log_printf("[cpp_arena] !! SIM region FULL bump=%u +%u (cap=%u)\n",
                           g_meta->bump, blk, RENDER_BASE);
            }
            LeaveCriticalSection(&g_lock);
            return nullptr;
        }
        off = g_meta->bump;
        g_meta->bump += blk;
        // DIAGNOSTIC: cls-13 (8 KB) bump-grows are the cpp_arena divergence.
        // Scan the stack for th155 return addresses to get the call chain.
        if (sh == 13 && g_cls13_log > 0) {
            --g_cls13_log;
            log_printf("[cpp13] BUMP cls13 size=%u caller_rva=%08X bump->%u "
                       "chain:\n", (uint32_t)n,
                       g_opnew_caller - (uint32_t)base_address, g_meta->bump);
            const uint32_t* sp = (const uint32_t*)&blk;
            for (int k = 0; k < 110; ++k) {
                uint32_t rva = sp[k] - (uint32_t)base_address;
                if (rva >= 0x1000 && rva < 0x300000)
                    log_printf("[cpp13]   stack[+0x%02X] rva=%08X\n", k * 4, rva);
            }
        }
    }
    Hdr* h = (Hdr*)(g_base + off);
    h->cls       = (uint32_t)sh;
    h->reqsize   = (uint32_t)n;
    h->link      = g_opnew_caller
                 ? (uint32_t)(g_opnew_caller - (uint32_t)base_address) : 0;
    h->magic     = HDR_MAGIC;
    g_meta->live_bytes += (uint32_t)n;
    trace_rec(1, (uint32_t)n, h->link, off);
    // DISPATCH-SIGNAL REGISTRY: render-region signal objects created by
    // create_and_bind (0x56AB5 — the DrawCommandSlot render-dispatch signals,
    // e.g. 0x37000870/910/9B0, 0x14 bytes {slot-list head, shared_count, ...}).
    // They are FORWARD-ONLY (the headless re-sim never dispatches render), but
    // they live in the restored render region — a rollback rewinds their
    // head/sc pointers to control blocks the forward game-loop thread already
    // released during the per-frame reconnect churn at ROUND END -> double-
    // release / stale deref -> the 0xEAC9 f2233 crash. snapshot_ring::restore
    // forward-state-pins every registered block (save live bytes before the
    // rewind, re-apply after, identity-checked) — same pattern as gl_pin.
    if (h->link == 0x56AB5 && off + sizeof(Hdr) >= RENDER_BASE
        && g_dispatch_sig_n < (int)(sizeof(g_dispatch_sig) / sizeof(*g_dispatch_sig)))
        g_dispatch_sig[g_dispatch_sig_n++] = off + sizeof(Hdr);
    LeaveCriticalSection(&g_lock);
    return g_base + off + sizeof(Hdr);
}

static void arena_free(void* p) {
    Hdr* h = (Hdr*)((uint8_t*)p - sizeof(Hdr));
    // Lock spans every read/write of g_meta->free_off[] (and the header
    // mutation that links the block onto a free list).
    EnterCriticalSection(&g_lock);
    if (h->magic != HDR_MAGIC) {
        if (g_warn) {
            --g_warn;
            log_printf("[cpp_arena] !! free of bad/double block magic=%08x\n",
                       h->magic);
        }
        LeaveCriticalSection(&g_lock);
        return;
    }
    int ci = (int)h->cls - CLS_MIN_SH;
    if (ci < 0 || ci >= NCLS) {
        LeaveCriticalSection(&g_lock);
        return;
    }
    g_meta->live_bytes -= h->reqsize;
    uint32_t foff = (uint32_t)((uint8_t*)h - g_base);
    trace_rec(2, h->reqsize, 0, foff);
    // A freed block may have hosted pinned sync primitives (locks freed
    // WITHOUT DeleteCriticalSection/_Mtx_destroy) — drop those registry
    // entries so sync_pin never re-applies stale lock bytes over whatever
    // reuses this memory.
    sync_pin::forget_range((uint32_t)(uintptr_t)p,
                           (uint32_t)(uintptr_t)p + h->reqsize);
    // RECYCLE: push the block onto its size-class free-list so arena_alloc
    // reuses it instead of always bumping fresh memory.
    //
    // The old leak-everything mode (option ii — never link the free list) was a
    // probe for a use-after-free hypothesis, but the real hit-crash root turned
    // out to be the snapshot restore's post-capture window (restore step-0), NOT
    // the recycle. Leaking grew the arena on every alloc; the fight masked it
    // (the rollback restores g_meta->bump every frame) but the un-rolled-back
    // round transition did not, so the arena crept toward the 128 MB cap over a
    // match. Recycling bounds it: freed blocks are reused, so a full match — and
    // multiple matches in a session — fit.
    //
    // Rollback-consistent: g_meta->free_off[] (the free-list heads) lives in the
    // arena's Meta page, which the snapshot captures + restores, so the free-list
    // state rolls back with everything else and the forward pass and its re-sim
    // pop the SAME blocks in the SAME order (deterministic: the sim thread + its
    // inline workers are single-threaded; hook_free leaks true off-thread frees
    // during the fight so they can't perturb the list).
    //
    // Zero-fill the payload so any stale read of a recycled block sees null.
    memset(p, 0, h->reqsize);
    h->magic = 0;                          // freed; arena_alloc re-stamps on reuse
    // RECYCLE is OFF by default (SQUIROLL_RECYCLE=1 to enable). Re-enabling the
    // free-list push bounds the arena (94MB->56MB) but reintroduces a HIGH crash
    // rate (~7/8 seeds FASTFAIL): th155 reads through a just-freed block whose
    // memory a deterministic recycle immediately hands to a new owner -> the
    // stale walk sees foreign bytes. Leak-everything (orphan the block) is stable
    // (the zeroed block is never reused, so the stale read sees null). The
    // correct fix for the arena growth is a QUARANTINE (delay recycle N frames)
    // so the stale reference is gone before reuse — a follow-up.
    // [2026-09-05] QUARANTINED recycle is now the DEFAULT (SQUIROLL_RECYCLE=0
    // to leak-everything for A/B). FIFO per class: push the freed block at the
    // TAIL stamped with the arena frame; arena_alloc pops the HEAD only after
    // QUARANTINE_FRAMES (see arena_alloc). Leak-everything filled the 112 MB
    // sim region at ~f6650 of a single round (churn_report: effect particles,
    // CSV rows, strings, list nodes — ~5 KB/frame never reused).
    static int recycle = -1;
    if (recycle < 0) { char b[4] = {0};
        recycle = (GetEnvironmentVariableA("SQUIROLL_RECYCLE", b, sizeof b) > 0 && b[0] == '0') ? 0 : 1; }
    if (recycle) {
        h->link    = 0;                    // newest: no next-newer yet
        h->reqsize = g_meta->frame;        // quarantine stamp
        uint32_t t = g_meta->free_tail[ci];
        if (t) ((Hdr*)(g_base + t))->link = foff;
        else   g_meta->free_off[ci] = foff;
        g_meta->free_tail[ci] = foff;
    }
    // else: leak (orphan) — arena_alloc bumps fresh.
    LeaveCriticalSection(&g_lock);
}

static inline bool in_arena(const void* p) {
    return p && (const uint8_t*)p > g_base
             && (const uint8_t*)p < g_base + ARENA_SIZE;
}

// --- hooks --------------------------------------------------------------

// Caller RVA ranges whose operator-new allocations must NOT enter the arena.
// The arena is the rollback snapshot; an object a non-deterministic subsystem
// (the audio thread) mutates would make the snapshot diverge on a re-sim.
// These ranges are found with cpp_arena::attribute() — it names the caller of
// any block that diverges, so this list grows from evidence, not guesses.
struct ExclRange { uint32_t lo, hi; };   // RVA half-open [lo, hi)
static const ExclRange g_excl[] = {
    // tf4_ogg_alloc_shared — operator new shared_ptr<TF4::Ogg>, the Ogg/Vorbis
    // audio decoder object; the audio thread mutates it every frame.
    { 0x16B380u, 0x16B400u },
    // th155's network connection (TF4::UDP + boost.asio) is kept out of the
    // arena by call scope, not by caller range: see g_net_scope below.
    // NOTE (2026-07-02): do NOT exclude the g_gameloop_scriptapi lazy-init site
    // (0x5161, the 0x14-byte game-loop dispatch signal). Tried: moving the
    // signal OBJECT to the real heap while its connection-list NODES stay in
    // the arena splits one timeline-consistent structure across the rollback
    // boundary (reverted nodes + non-reverted head/cursor) -> torn walk ->
    // CRASHED EARLIER (f=90 vs ~1/4 at round ends). Same lesson as the
    // round-end disarm: keep linked structures on ONE side of the boundary.
    // NOTE: routing the RENDER allocators (DrawCommandSlot create_and_bind
    // 0x56A90-0x56AD0, reset 0x57DC0) to the real heap DID make f=2 deterministic
    // (the free-list churn that pushed the sim's connection nodes to different
    // slots — object B at re-sim offset 0x27FAA70 vs forward 0x5B5C670, [divword]),
    // and sq/bt stayed clean. BUT the arena's boost::signals2 connection nodes
    // REFERENCE those render objects, so excluding them leaves dangling refs: the
    // re-sim's RunOneFrame cleanup then frees the (real-heap) render objects, which
    // the re-sim free-suppressor swallows -> they leak (618k frees) -> OOM. So the
    // render objects MUST stay in the arena; the real fix is a SEPARATE arena
    // sub-region/free-list for render allocs so their churn can't move the sim's
    // nodes. Left out until that's built.
};
// NETWORK SCOPE. th155's connection is one linked structure (TF4::UDP, its
// boost.asio services, the socket, the child table and the pending-receive
// operation) that the IOCP threads change at any time. While it lived in the
// arena every rollback rewound it: the pending receive was lost, the game went
// deaf mid-match (both sides stalled, then timed out) and the IOCP thread could
// call through a rewound object (the __purecall at alloc_rva=00175E4B).
// Everything these calls allocate therefore goes to the real heap, as a unit.
static thread_local int g_net_scope = 0;
struct NetScope { NetScope() { ++g_net_scope; } ~NetScope() { --g_net_scope; } };

// LIST SCOPE. The simulation's callback list is copied whenever a slot is added
// while it runs. Rollback restores the pointer to the copy, so the copy must be
// in the arena whichever thread adds the slot, and also inside a network scope.
// On the real heap the restored pointer named a freed block (__purecall at
// 0x2FD11).
static thread_local int g_list_scope = 0;
struct ListScope { ListScope() { ++g_list_scope; } ~ListScope() { --g_list_scope; } };

// A signal's lock (operator new(24) in its constructor, 0x30083) belongs to the
// threads and not to the simulation. In the arena, a snapshot taken while a
// worker held it brought it back locked with nobody left to unlock it.
static bool is_boot_signal_lock(uint32_t caller, size_t size) {
    return g_sim_tid == 0 && size == 24 && caller - (uint32_t)base_address == 0x30088u;
}

static SafetyHookInline g_h_udp_create{};      // 0x174530 make_shared<TF4::UDP>
static SafetyHookInline g_h_udp_start{};       // 0x1725D0 vtable +0  (children, port, name)
static SafetyHookInline g_h_udp_connect{};     // 0x178590 vtable +8  (host, port, data, size)
static SafetyHookInline g_h_udp_reconnect{};   // 0x1789B0 vtable +C

static void* fastcall udp_create_hook(void* self, void*) {
    NetScope scope;
    return g_h_udp_create.unsafe_thiscall<void*>(self);
}
static char fastcall udp_start_hook(void* self, void*, uint32_t children, uint32_t port, const char* name) {
    NetScope scope;
    return g_h_udp_start.unsafe_thiscall<char>(self, children, port, name);
}
static char fastcall udp_connect_hook(void* self, void*, const char* host, uint32_t port, const void* data, uint32_t size) {
    NetScope scope;
    return g_h_udp_connect.unsafe_thiscall<char>(self, host, port, data, size);
}
static void fastcall udp_reconnect_hook(void* self, void*) {
    NetScope scope;
    g_h_udp_reconnect.unsafe_thiscall<void>(self);
}

// CALLBACKS FROM OTHER THREADS. th155's network, audio and file-watch threads
// hand work to the game thread by connecting a one-shot slot to the simulation
// ScriptAPI (Act::ScriptAPI::Post, 0x2F900), which runs it on its next frame.
// Rollback rewinds that list, so while a session runs a posted slot could be
// lost (a spectator's request never answered) or come back after it was freed.
// They go to a list of our own instead, which lives on the real heap and is run
// between frames.
struct ScriptApiRef { void* pad[2]; void* api; };   // Post reads its target at +8
static ScriptApiRef  g_posted{};
static volatile LONG g_posted_pending = 0;
static SafetyHookInline g_h_post{};


static bool rollback_owns_loop() {
    return gekko_bridge::is_active() || gekko_bridge::is_session_started()
        || gekko_bridge::is_holding_transition();
}

// PACKET HANDLERS. The network thread also handles the game's data packets (types
// 18 and 19) itself, using the input session, the recorder and the streaming
// session: all rollback memory. A restore in the middle rewound a reference count
// it had just raised and the session was destroyed while in use. During a
// session these packets wait here for the game thread.
constexpr size_t PACKET_SLOTS = 64;
constexpr size_t PACKET_BYTES = 1500;
enum PacketHandler : uint8_t { SERVER_19, CLIENT_19, CLIENT_18 };
struct HeldPacket {
    void*         node;
    uint32_t      child;
    uint16_t      size;
    PacketHandler handler;
    uint8_t       data[PACKET_BYTES];
};
static HeldPacket       g_held[PACKET_SLOTS];     // guarded by g_held_lock
static size_t           g_held_head = 0, g_held_count = 0;
static SRWLOCK          g_held_lock = SRWLOCK_INIT;
static uint32_t         g_held_dropped = 0;
static bool             g_handling_packets = false;   // game thread only
static SafetyHookInline g_h_server19{}, g_h_client19{}, g_h_client18{}, g_h_node_dtor{};

static bool hold_packet(PacketHandler handler, void* node, uint32_t child, const void* data, int size) {
    if (g_sim_tid == 0 || GetCurrentThreadId() == g_sim_tid) return false;
    AcquireSRWLockExclusive(&g_held_lock);
    // Once some are waiting the rest must wait too, or they would overtake them.
    const bool hold = rollback_owns_loop() || g_held_count != 0;
    if (hold) {
        // A lost packet is nothing new to these handlers: everything that has
        // to arrive is sent again.
        if (g_held_count == PACKET_SLOTS || size <= 0 || (size_t)size > PACKET_BYTES) {
            if ((g_held_dropped++ % 100) == 0)
                log_printf("[cpp_arena] game packet dropped (size %d, %zu waiting, %u so far)\n",
                           size, g_held_count, g_held_dropped);
        } else {
            HeldPacket& p = g_held[(g_held_head + g_held_count++) % PACKET_SLOTS];
            p.node = node; p.child = child; p.size = (uint16_t)size; p.handler = handler;
            memcpy(p.data, data, (size_t)size);
        }
    }
    ReleaseSRWLockExclusive(&g_held_lock);
    return hold;
}

static void fastcall server19_hook(void* self, void*, uint32_t child, uint8_t* data, int size) {
    if (!hold_packet(SERVER_19, self, child, data, size))
        g_h_server19.unsafe_thiscall<void>(self, child, data, size);
}
static void fastcall client19_hook(void* self, void*, uint32_t child, uint8_t* data, int size) {
    if (!hold_packet(CLIENT_19, self, child, data, size))
        g_h_client19.unsafe_thiscall<void>(self, child, data, size);
}
static void fastcall client18_hook(void* self, void*, uint8_t* data, int size) {
    if (!hold_packet(CLIENT_18, self, 0, data, size))
        g_h_client18.unsafe_thiscall<void>(self, data, size);
}
// ~NetworkNode: nothing may be handled for it any more.
static void fastcall node_dtor_hook(void* self, void*) {
    AcquireSRWLockExclusive(&g_held_lock);
    for (size_t i = 0; i < g_held_count; ++i) {
        HeldPacket& p = g_held[(g_held_head + i) % PACKET_SLOTS];
        if (p.node == self) p.node = nullptr;
    }
    ReleaseSRWLockExclusive(&g_held_lock);
    g_h_node_dtor.unsafe_thiscall<void>(self);
}

// MUSIC FADE. StreamingSoundPlayer.FadeBackground (0x75CC0) posts a task to the
// game-loop thread's ScriptAPI, which runs and releases it on its own time. The
// script calls it when a match ends, still under rollback: rewound and called
// again, both threads released the same slot (null vtable at 0x1B135), or the
// caller waited for ever on that list's lock. The fade waits until rollback has
// stopped, a few frames later. Simulation thread only.
//
// The script drops the player right after the call, so a held fade owns a
// reference to it. The count is in rollback memory (TF4's pool B): going back to
// before the call takes the reference back by itself.
struct PlayerRefs {                        // std::_Ref_count_base
    struct { void (thiscall* destroy)(void*); void (thiscall* delete_this)(void*); }* vtable;
    volatile LONG uses, weaks;
};
static PlayerRefs* player_refs(void* player) { return *(PlayerRefs**)((uint8_t*)player + 0x20); }
static void release_player(PlayerRefs* refs) {
    if (InterlockedDecrement(&refs->uses) != 0) return;
    refs->vtable->destroy(refs);
    if (InterlockedDecrement(&refs->weaks) == 0) refs->vtable->delete_this(refs);
}
struct HeldFade { void* player; uint32_t ms; float volume; int frame; };
static HeldFade         g_fades[8];
static int              g_fade_count = 0;
static SafetyHookInline g_h_fade{};

static void fastcall fade_hook(void* self, void*, uint32_t ms, float volume) {
    if (GetCurrentThreadId() != g_sim_tid || !rollback_owns_loop()) {
        g_h_fade.unsafe_thiscall<void>(self, ms, volume);
        return;
    }
    if (g_fade_count == (int)(sizeof(g_fades) / sizeof(*g_fades))) {
        log_printf("[cpp_arena] music fade dropped: %d already waiting\n", g_fade_count);
        return;
    }
    PlayerRefs* refs = player_refs(self);
    if (!refs || refs->uses <= 0) return;
    if ((uintptr_t)refs < 0x24000000u || (uintptr_t)refs >= 0x46000000u)
        log_printf("[cpp_arena] !! music player %p is outside rollback memory\n", self);
    InterlockedIncrement(&refs->uses);
    g_fades[g_fade_count++] = { self, ms, volume, gekko_bridge::g_trace_frame };
}
// Frame `frame` is about to be simulated (again): forget what it asked for before.
static void forget_fades_from(int frame) {
    while (g_fade_count && g_fades[g_fade_count - 1].frame >= frame) --g_fade_count;
}
static void run_held_fades() {
    if (!g_fade_count || rollback_owns_loop()) return;
    for (int i = 0; i < g_fade_count; ++i) {
        PlayerRefs* refs = player_refs(g_fades[i].player);
        g_h_fade.unsafe_thiscall<void>(g_fades[i].player, g_fades[i].ms, g_fades[i].volume);
        release_player(refs);
    }
    log_printf("[cpp_arena] %d music fade(s) run after rollback stopped\n", g_fade_count);
    g_fade_count = 0;
}

static void handle_held_packets() {
    static HeldPacket p;
    AcquireSRWLockShared(&g_held_lock);
    size_t left = g_held_count;
    ReleaseSRWLockShared(&g_held_lock);
    if (!left) return;

    NetScope scope;
    g_handling_packets = true;
    // Spectators read the recorder through these handlers. Show them only what
    // rollback can no longer change.
    gekko_bridge::hide_unconfirmed_inputs(true);
    while (left--) {
        AcquireSRWLockExclusive(&g_held_lock);
        p = g_held[g_held_head];
        g_held_head = (g_held_head + 1) % PACKET_SLOTS;
        --g_held_count;
        ReleaseSRWLockExclusive(&g_held_lock);
        if (!p.node) continue;
        switch (p.handler) {
        case SERVER_19: g_h_server19.unsafe_thiscall<void>(p.node, p.child, p.data, (int)p.size); break;
        case CLIENT_19: g_h_client19.unsafe_thiscall<void>(p.node, p.child, p.data, (int)p.size); break;
        case CLIENT_18: g_h_client18.unsafe_thiscall<void>(p.node, p.data, (int)p.size); break;
        }
    }
    gekko_bridge::hide_unconfirmed_inputs(false);
    g_handling_packets = false;
}

static void* fastcall post_hook(void* self, void*, void* connection, void* slot, uint32_t unused) {
    const DWORD tid = GetCurrentThreadId();
    const bool redirect = g_posted.api && g_sim_tid != 0 && (tid != g_sim_tid || g_handling_packets)
        && !thread_is_worker(tid)
        && ((ScriptApiRef*)self)->api == *(void**)(0x49B01C_R)
        && rollback_owns_loop();
    if (!redirect) {
        const bool sim_list = g_sim_tid != 0 && ((ScriptApiRef*)self)->api == *(void**)(0x49B01C_R);
        if (!sim_list) return g_h_post.unsafe_thiscall<void*>(self, connection, slot, unused);
        ListScope scope;
        return g_h_post.unsafe_thiscall<void*>(self, connection, slot, unused);
    }
    void* result = g_h_post.unsafe_thiscall<void*>(&g_posted, connection, slot, unused);
    InterlockedIncrement(&g_posted_pending);
    return result;
}

static void create_posted_list() {
    NetScope scope;
    typedef void* cdecl op_new_t(size_t);
    typedef void* thiscall signal_ctor_t(void*, int, int);
    void* mem = ((op_new_t*)OPERATOR_NEW)(0x14);
    if (mem) g_posted.api = ((signal_ctor_t*)(0x2FF80_R))(mem, 0, 0);
    if (!g_posted.api) log_printf("[cpp_arena] !! no list for callbacks from other threads\n");
}

// Said once per match if a part of the list is on the wrong side of the rollback.
static void check_sim_list() {
    static bool checked = false;
    if (!rollback_owns_loop()) { checked = false; return; }
    if (checked) return;
    checked = true;
    void** sim = *(void***)(0x49B01C_R);
    if (!sim) return;
    if (!in_arena(sim) || !in_arena(sim[0]) || !in_arena(sim[1]) || in_arena(sim[3]))
        log_printf("[cpp_arena] !! the simulation's callback list is split: list %p state %p refs %p lock %p\n",
                   sim, sim[0], sim[1], sim[3]);
}

static void run_posted() {
    check_sim_list();
    run_held_fades();
    handle_held_packets();
    if (!InterlockedExchange(&g_posted_pending, 0)) return;
    NetScope scope;
    typedef void thiscall run_one_frame_t(void*);
    ((run_one_frame_t*)(0x2FAD0_R))(g_posted.api);
}

static bool caller_excluded(uint32_t abs_caller) {
    uint32_t rva = abs_caller - (uint32_t)base_address;
    for (const ExclRange& e : g_excl)
        if (rva >= e.lo && rva < e.hi) return true;
    return false;
}

// True for the FORWARD-ONLY render allocators (DrawCommandSlot create_and_bind /
// reset). Their objects go to the arena's separate RENDER region so their per-frame
// alloc/free churn can't move the sim's connection nodes (the cpp-divergence root).
static bool is_render_caller(uint32_t abs_caller) {
    uint32_t rva = abs_caller - (uint32_t)base_address;
    return (rva >= 0x56A90u && rva < 0x56AD0u)    // Manbow::DrawCommandSlot::create_and_bind
        || (rva >= 0x57DC0u && rva < 0x57E00u);   // DrawCommandSlot reset
}

// operator new: while a rollback session is armed, serve from the arena so
// the battle's C++ heap is part of the snapshot. Outside a match (boot,
// menus) pass straight to the real allocator — that keeps the arena, hence
// the per-frame snapshot, bounded to battle-era allocations. A caller in the
// excluded set (audio) also passes through: its objects are non-deterministic
// and must stay out of the snapshot. On overflow likewise fall through.
static void* cdecl hook_op_new(size_t size) {
    // Unsnapshotted scope (render_arena): squiroll's UI layer brackets plugin
    // render-object creation/mutation with this scope so those allocations land
    // in a region the rollback NEVER rewinds. Highest priority + thread-local,
    // so only the thread inside the scope is affected. See render_arena.h.
    if (render_arena::in_scope()) {
        void* p = render_arena::alloc(size);
        if (p) return p;   // OOM -> fall through to the normal path
    }
    if (g_armed && g_meta && (g_net_scope == 0 || g_list_scope != 0)) {
        uint32_t caller = (uint32_t)(uintptr_t)_ReturnAddress();
        g_opnew_caller = caller;
        // DIAGNOSTIC: tally the residual render/signal allocators (Phase 1).
        uint32_t crva = caller - (uint32_t)base_address;
        // render = DrawCommandSlot create site (Manbow__DrawCommandSlot__create_and_bind);
        // signal = boost::signals2 grouped connection-list node alloc (_Buynode0 0x13F10).
        if (crva >= 0x56A90 && crva < 0x56AD0) ++g_diag_render;
        else if (crva >= 0x13F00 && crva < 0x13F40) {
            ++g_diag_signal;
            // Is this connection-list node allocated on the SIM thread or a
            // cJobThread WORKER? Worker-thread allocs at non-deterministic times
            // swap node addresses (same total bump) -> the residual swap.
            // (tid isn't computed until further down, so query directly here.)
            if (g_sim_tid && GetCurrentThreadId() != g_sim_tid) ++g_diag_signal_off;
            // One-shot caller-chain dump for the per-frame signals2 connection-
            // list node alloc (_Buynode0) — names the connect() SITE up the
            // stack so we can see what orders the 8-10 per-frame connections
            // (the swap source after the input fix).
            // Skip the f=0 setup burst (~1105 connections) so the chain we dump
            // is a PER-FRAME (battle) connect — the divergent kind (high-addr).
            static uint32_t sig_skip = 1150;
            static int sig_chain_log = 12;
            if (sig_skip) {
                --sig_skip;
            } else if (!g_resim && sig_chain_log > 0) {
                --sig_chain_log;
                volatile uint32_t marker = 0;
                const uint32_t* sp = (const uint32_t*)&marker;
                log_printf("[sigchain] connlist node alloc — caller chain:\n");
                for (int k = 0; k < 48; ++k) {
                    uint32_t r = sp[k] - (uint32_t)base_address;
                    if (r >= 0x1000 && r < 0x300000)
                        log_printf("[sigchain]   stk[+0x%02X] rva=%08X\n", k * 4, r);
                }
            }
        }
        // Thread gate: once the simulation thread is known, only IT may draw
        // from the arena. Background threads — the audio thread above all —
        // go to the real heap; their non-deterministic alloc/free would
        // otherwise churn the arena free-lists and shift where battle objects
        // land, diverging the rollback snapshot. A thread tagged at creation
        // (the _beginthreadex hook) is excluded even before the sim thread is
        // known, so audio objects never enter the baseline.
        // STRICT: only the simulation thread, and only once it is known.
        // Before that (boot / engine init) operator new goes to the real
        // heap — those objects are not battle state. better_game_loop sets
        // the sim thread very early, before menus / vs.Initialize.
        DWORD tid = GetCurrentThreadId();
        bool sim    = (g_sim_tid != 0) && (tid == g_sim_tid);
        bool worker = thread_is_worker(tid);
        // PRE-GATE window: between cpp_arena::install() and
        // set_sim_thread(), g_sim_tid is 0. Without this branch the
        // sim-only gate rejects EVERY allocation in that window, so
        // bootstrap objects (boost::signals2 signal owners, the
        // grouped_list_state structs the Actor2D render slots connect
        // INTO, font tables, etc.) land in the real Win32 heap and
        // permanently escape the rollback snapshot. That's the source
        // of the freeze-on-hit: re-sim mutates the in-arena connection
        // node list, but the signal owner that POINTS into that list
        // is at a fixed real-heap address holding stale forward-sim
        // pointers — eventually a cycle, then the walk loops forever.
        //
        // Pre-gate we admit ALL threads (still respecting excluded
        // sets / callers). The arena is 128 MB which comfortably
        // covers boot. Once sim_tid is set the gate narrows to
        // sim + workers + non-excluded — same as before.
        bool pre_gate = (g_sim_tid == 0);
        bool admitted = (sim || worker || pre_gate || g_list_scope != 0) && !is_boot_signal_lock(caller, size);
        if (admitted && (g_list_scope != 0 || !thread_excluded(tid)) && !caller_excluded(caller)) {
            void* p = arena_alloc(size, is_render_caller(caller) || g_render_depth > 0
                                        || (g_sync_workers && g_render_pass));
            if (p) return p;
        }
    }
    return g_h_opnew.unsafe_ccall<void*>(size);
}

// _free_base: an arena pointer is detected by address range — exact, no
// caller check, and arena_free IS rolled back with the snapshot.
//
// A NON-arena (real Win32 heap) pointer is the problem: the real heap is not
// part of the rollback snapshot. During a rollback re-simulation the forward
// run has ALREADY freed that block — re-freeing it is a double-free, which
// RtlFreeHeap turns into a STATUS_HEAP_CORRUPTION fastfail. So a real-heap
// free issued from inside a re-sim advance is suppressed (the block stays
// freed from the forward pass; the bounded leak is the transient buffers a
// growing std::vector sheds — they stop once capacity settles).
// REAL-HEAP FREE JOURNAL (rollback-safe deferred free). [2026-09-06]
// th155 keeps some buffers on the REAL heap (malloc chokepoint 0x306FBC: vector
// backing stores of InputSingle/InputRecorder u16 rings, string/file buffers)
// while the OBJECTS that point at them live in the cpp_arena snapshot. A forward
// frame that reallocates such a buffer frees the old block for real; a rollback
// then restores the arena object's pointer to that FREED block and the re-sim
// writes through it -> heap metadata corruption -> ntdll 0xC0000374 reported by
// whichever thread next touches the heap (run 53: an nvwgf2um driver thread at
// f=727; run 36/52: the InputSingle dtor's free). The input_vec 65536-rebase
// pinned ONE such vector; this closes the class: every real-heap free issued by
// the sim thread while armed is JOURNALED instead of executed, released only
// once FJ_QUARANTINE frames have passed (older than any restorable snapshot),
// and a snapshot load DROPS every journal entry newer than the restored frame —
// those blocks are live again in the restored timeline (a leak at worst, never a
// stale write into freed heap memory). Off-sim-thread frees pass straight
// through (not sim state).
// DEFAULT OFF (SQUIROLL_FREE_JOURNAL=1 enables). Measured over many dual runs it
// never once fired: `dup=0 undone=0` every time, i.e. no rollback ever spanned a
// real-heap free, because those frees cluster in asset/stream bursts rather than
// per-frame gameplay. It does hold ~16 MB at peak (the 64 KB stream buffers), and
// the 0xC0000374 deaths it was written for turned out to be the tapped-vtable bug
// (gekko_bridge g_tap_vt) instead. Kept as a diagnostic for a suspected rollback
// use-after-free on the real heap; not worth the memory by default.
static constexpr int     FJ_CAP        = 32768;
static constexpr int32_t FJ_QUARANTINE = 90;     // frames; 9x the 10-frame prediction window,
                                                 // and matches the arena block quarantine
struct FjEnt { void* p; int32_t frame; };
static FjEnt    g_fj[FJ_CAP];
static int      g_fj_n = 0;
static bool     g_fj_on = false;  // OPT-IN: SQUIROLL_FREE_JOURNAL=1 (see the note above)
static uint32_t g_fj_push = 0, g_fj_dup = 0, g_fj_dropped = 0, g_fj_freed = 0,
                g_fj_overflow = 0, g_fj_max = 0;
static uint64_t g_fj_bytes = 0, g_fj_bytes_max = 0;   // currently-deferred payload bytes
static int      g_fj_log = 48;                  // first-N free-site log quota
static void fj_journal(void* p, uint32_t caller_rva) {
    void* evict = nullptr;
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < g_fj_n; ++i)
        if (g_fj[i].p == p) { ++g_fj_dup; LeaveCriticalSection(&g_lock); return; }
    if (g_fj_n >= FJ_CAP) {                       // overflow: release the oldest now
        int oi = 0;
        for (int i = 1; i < g_fj_n; ++i) if (g_fj[i].frame < g_fj[oi].frame) oi = i;
        evict = g_fj[oi].p; g_fj[oi] = g_fj[--g_fj_n]; ++g_fj_overflow;
    }
    g_fj[g_fj_n++] = FjEnt{ p, (int32_t)g_meta->frame };
    ++g_fj_push;
    if ((uint32_t)g_fj_n > g_fj_max) g_fj_max = (uint32_t)g_fj_n;
    g_fj_bytes += (uint64_t)HeapSize(GetProcessHeap(), 0, p);
    if (g_fj_bytes > g_fj_bytes_max) g_fj_bytes_max = g_fj_bytes;
    LeaveCriticalSection(&g_lock);
    if (g_fj_log > 0) {
        --g_fj_log;
        SIZE_T sz = HeapSize(GetProcessHeap(), 0, p);
        log_printf("[fj] journaled real-heap free p=%p size=%u f=%d rb=%d caller=%05X\n",
                   p, (unsigned)sz, g_meta ? (int)g_meta->frame : -1, (int)g_resim, caller_rva);
    }
    if (evict) g_h_free.unsafe_ccall<void>(evict);
}
// Release every entry older than the quarantine. Sim thread, once per frame.
static void fj_release_expired() {
    if (!g_fj_n) return;
    static void* batch[512]; int nb = 0;
    EnterCriticalSection(&g_lock);
    const int32_t cur = (int32_t)g_meta->frame;
    for (int i = 0; i < g_fj_n && nb < 512; ) {
        if (cur - g_fj[i].frame >= FJ_QUARANTINE) {
            g_fj_bytes -= (uint64_t)HeapSize(GetProcessHeap(), 0, g_fj[i].p);
            batch[nb++] = g_fj[i].p; g_fj[i] = g_fj[--g_fj_n];
        }
        else ++i;
    }
    g_fj_freed += (uint32_t)nb;
    LeaveCriticalSection(&g_lock);
    for (int i = 0; i < nb; ++i) g_h_free.unsafe_ccall<void>(batch[i]);
}
// Disarm: execute every deferred free now (no older snapshot can be restored).
static void fj_flush_all() {
    static void* batch[FJ_CAP]; int nb = 0;
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < g_fj_n; ++i) batch[nb++] = g_fj[i].p;
    g_fj_n = 0; g_fj_bytes = 0; g_fj_freed += (uint32_t)nb;
    LeaveCriticalSection(&g_lock);
    for (int i = 0; i < nb; ++i) g_h_free.unsafe_ccall<void>(batch[i]);
    if (nb) log_printf("[fj] disarm: %d deferred real-heap frees released\n", nb);
}
// Snapshot restored to g_meta->frame: frees journaled AFTER it never happened.
static void fj_rollback_to(int32_t frame) {
    if (!g_fj_n) return;
    int dropped = 0;
    EnterCriticalSection(&g_lock);
    for (int i = 0; i < g_fj_n; ) {
        if (g_fj[i].frame > frame) {
            g_fj_bytes -= (uint64_t)HeapSize(GetProcessHeap(), 0, g_fj[i].p);
            g_fj[i] = g_fj[--g_fj_n]; ++dropped;
        }
        else ++i;
    }
    g_fj_dropped += (uint32_t)dropped;
    LeaveCriticalSection(&g_lock);
    static int q = 24;
    if (dropped && q > 0) { --q;
        log_printf("[fj] rollback to f=%d: %d journaled frees un-done (blocks live again)\n", frame, dropped); }
}

static void cdecl hook_free(void* block) {
    // render_arena pointers (plugin UI, unsnapshotted) route to its own free —
    // range-checked, so it's exact and cheap. Never rolled back, so freeing
    // from a re-sim is a non-issue (the UI layer only allocates forward anyway).
    if (render_arena::owns(block)) { render_arena::free(block); return; }
    if (in_arena(block)) {
        // Non-sim, non-worker threads (the audio thread) freeing an arena
        // block — necessarily a pre-gate baseline object — would push it
        // onto a free-list at a non-deterministic time, shifting where the
        // next simulation allocation lands and diverging the snapshot.
        // Leak it instead; the set of such blocks is bounded (pre-gate
        // only). Worker threads (Ew::cJobThread) ARE allowed to free —
        // their allocations come from the arena too and live in the
        // rollback snapshot just like the sim thread's.
        DWORD tid = GetCurrentThreadId();
        bool admitted = (g_sim_tid == 0)                       // pre-gate
                     || (g_sim_tid != 0 && tid == g_sim_tid)   // sim
                     || thread_is_worker(tid);                 // worker
        if (g_sim_tid != 0 && !admitted) {
            if (g_warn && (g_xthr_skips & 0xFF) == 0)
                log_printf("[cpp_arena] off-thread arena free leaked %p (#%u)\n",
                           block, g_xthr_skips);
            ++g_xthr_skips;
            return;
        }
        arena_free(block);
        return;
    }
    if (block && g_fj_on && g_armed && g_net_scope == 0 && g_sim_tid != 0 && GetCurrentThreadId() == g_sim_tid) {
        // Armed sim thread, real-heap block: defer (see the journal note).
        fj_journal(block, (uint32_t)(uintptr_t)_ReturnAddress() - (uint32_t)base_address);
        return;
    }
    if (g_resim) {
        // DIAGNOSTIC: identify re-sim-suppressed real-heap frees. NULL frees
        // are no-ops — don't log them at all (they were ~64/frame of pure
        // spam from 0x30473D). Real pointers log every 256th.
        if (block && (g_resim_skips & 0xFF) == 0) {
            uint32_t caller = (uint32_t)(uintptr_t)_ReturnAddress();
            log_printf("[cpp_arena] re-sim: suppressed real-heap free %p "
                       "(#%u) by rva=%08X\n", block, g_resim_skips,
                       caller - (uint32_t)base_address);
        }
        ++g_resim_skips;
        return;
    }
    g_h_free.unsafe_ccall<void>(block);
}

// malloc: pure diagnostic — call the original, then record {caller,size,ptr}
// in the ring while armed. The caller address is malloc's return address
// (safetyhook inline preserves the original call frame).
// MALLOC WATCH ring (SQUIROLL_MALLOCWATCH=1). Diagnostic backing for
// trace_alloc(): names the th155 malloc call site that produced a given block.
// th155 mallocs constantly, so leaving the record on adds work to every single
// allocation for a facility only used while chasing a specific pointer.
static bool g_mw_on = false;
static void* cdecl hook_malloc(size_t size) {
    void* p = g_h_malloc.unsafe_ccall<void*>(size);
    if (g_mw_on && g_armed) {
        uint32_t i = (g_mw_idx++) & (MW_RING - 1);
        g_mw[i].caller = (uint32_t)(uintptr_t)_ReturnAddress();
        g_mw[i].size   = (uint32_t)size;
        g_mw[i].ptr    = (uint32_t)(uintptr_t)p;
    }
    return p;
}

// FLATTEN (SQUIROLL_FLATTEN_JOBS=1): run each one-shot Ew::cJobThread job INLINE on
// the dispatching thread instead of on its own worker thread, so the per-frame jobs
// (which allocate boost::signals2 / sim objects into cpp_arena) run in a single
// DETERMINISTIC ORDER — killing the residual broad cpp divergence from concurrent
// worker allocation interleaving. A no-op thread is still spawned so the dispatcher
// gets a real, immediately-signaled handle to join/close.
static bool g_flatten_jobs = false;
static unsigned stdcall noop_thread_start(void*) { return 0; }

// _beginthreadex: tag every th155 worker thread by its start routine at
// creation. A thread whose start routine falls in the audio window is
// excluded from the arena before it runs a single instruction, so no audio
// object ever enters the rollback snapshot — not even in the baseline.
static uintptr_t cdecl hook_beginthreadex(void* sec, unsigned stk, void* start,
                                          void* arg, unsigned flag,
                                          unsigned* tidp) {
    uint32_t srva0 = (uint32_t)((uintptr_t)start - base_address);
    if (g_flatten_jobs && (g_worker_start_hi > g_worker_start_lo) &&
        srva0 >= g_worker_start_lo && srva0 < g_worker_start_hi &&
        !(flag & CREATE_SUSPENDED)) {
        // Run the job NOW, in dispatch order, on this thread.
        ((unsigned (stdcall*)(void*))start)(arg);
        // Hand back a real handle (no-op thread) so the dispatcher's wait/close works.
        return g_h_bthreadex.unsafe_ccall<uintptr_t>(sec, stk,
                   (void*)noop_thread_start, nullptr, flag, tidp);
    }
    uintptr_t h = g_h_bthreadex.unsafe_ccall<uintptr_t>(sec, stk, start, arg,
                                                        flag, tidp);
    if (h) {
        DWORD tid = (tidp && *tidp) ? (DWORD)*tidp
                                    : GetThreadId((HANDLE)h);
        uint32_t srva = (uint32_t)((uintptr_t)start - base_address);
        bool audio = (g_audio_hi > g_audio_lo) &&
                     (srva >= g_audio_lo && srva < g_audio_hi);
        // Ew::cJobThread workers spawn at Manbow__EwCJobThread__StartAddress
        // (0x1205A0). These are deterministic per-frame task workers and
        // their allocations MUST land in cpp_arena so the rollback snapshot
        // covers them (the freeze-on-hit issue was their boost::signals2
        // grouped_list inserts landing on the un-snapshotted real heap).
        bool worker = (g_worker_start_hi > g_worker_start_lo) &&
                      (srva >= g_worker_start_lo && srva < g_worker_start_hi);
        if (audio && g_n_excl_tid < 16) g_excl_tid[g_n_excl_tid++] = tid;
        if (worker && g_n_worker_tid <
                          (int)(sizeof(g_worker_tid) / sizeof(g_worker_tid[0])))
            g_worker_tid[g_n_worker_tid++] = tid;
        crash_handler::register_thread((uint32_t)tid);
        log_printf("[cpp_arena] thread spawned tid=%u start_rva=%08X%s%s\n",
                   tid, srva,
                   audio  ? "  [excluded from arena]" : "",
                   worker ? "  [WORKER: allocations -> cpp_arena]" : "");
    }
    return h;
}

// DETERMINISM: the render-only scripts (HUD/effect) that build the boost::signals2
// render-dispatch list read real-time via two Squirrel bindings — sq_push_current_time_ms
// (0x49450 -> timeGetTime) and script_get_async_key_state (0x129D40 -> GetAsyncKeyState).
// With identical inputs the SIM is deterministic, but these make the RENDER (and thus the
// dispatch list it builds/tears-down) vary with wall-clock, so the rollback corrupts a
// different list each run and the crash frame jumps f10..f70. Hook both to frame-deterministic
// values so the whole render is reproducible — required to debug the residual rollback crash.
static SafetyHookInline g_h_scripttime{};
static SafetyHookInline g_h_scriptkey{};
typedef void (cdecl* sq_pushint_t)(void* vm, int i);
// RENDER-CLOCK DETERMINISM (scoped). When a gekko session is LIVE, the render/
// effect layer must see a clock that advances with the LOGICAL frame
// (identical forward vs re-sim) and a stable RNG seed, or the Act/HUD Squirrel
// state written into sq_arena varies run-to-run and the raw snapshot hash
// diverges (solo f=8; the dual analog). Outside a battle the real clock/seed is
// kept, so lobby/CSS timing and cosmetic effect RNG are untouched. Gated by
// SQUIROLL_DET=0 to restore the pre-fix behaviour, and SQUIROLL_DET_CLOCKS=0 to
// scope it off. (IDA: sq_push_current_time_ms 0x49450 <- timeGetTime; Ew_sRandom__ctor
// 0xe95a0 <- GetLocalTime; effects also read GetTickCount.)
static bool det_clocks() {
    static int v = -1;
    if (v < 0) {
        char b[8] = {0};
        v = 1;
        if (GetEnvironmentVariableA("SQUIROLL_DET", b, sizeof b) > 0 && b[0] == '0') v = 0;
        if (GetEnvironmentVariableA("SQUIROLL_DET_CLOCKS", b, sizeof b) > 0 && b[0] == '0') v = 0;
    }
    return v != 0;
}
static int cdecl scripttime_hook(void* vm) {
    if (det_clocks() && gekko_bridge::is_session_started())
        ((sq_pushint_t)(0x184370_R))(vm, gekko_bridge::g_trace_frame * 16);
    else
        ((sq_pushint_t)(0x184370_R))(vm, (int)(unsigned long)timeGetTime());
    return 1;
}
static int cdecl scriptkey_hook(void* vm) {
    ((sq_pushint_t)(0x184370_R))(vm, 0);   // no key held — deterministic render input
    return 1;
}
// Neutralize GetAsyncKeyState process-wide (return 0 = no key). The harness drives inputs via
// the fake-input generator, NOT real keys, so this is safe and removes every real-time input
// read (PrtScn poll in update_logic, debug camera, movement, script_get_async_key_state).
static short __stdcall det_getasynckeystate(int /*vKey*/) { return 0; }
// Frame-deterministic clocks: th155's animation/timer reads of timeGetTime/GetTickCount must
// advance with the LOGICAL frame (identical forward vs re-sim), not wall-clock, or the render
// dispatch the rollback corrupts varies per run. squiroll's own perf/exit timing uses
// Netcode.dll's IAT (not patched), so the wall-clock harness exit still works.
static unsigned long __stdcall det_timegettime() {
    if (det_clocks() && gekko_bridge::is_session_started()) {
        int f = gekko_bridge::g_trace_frame; return (unsigned long)((f < 0 ? 0 : f) * 16);
    }
    return timeGetTime();
}
static unsigned long __stdcall det_gettickcount() {
    if (det_clocks() && gekko_bridge::is_session_started()) {
        int f = gekko_bridge::g_trace_frame; return (unsigned long)((f < 0 ? 0 : f) * 16);
    }
    return GetTickCount();
}
// The Ew::sTask scheduler AND every effect (Ew_tEftShine/Orb/Spark/Particle/...) time their
// animations off QueryPerformanceCounter — the dominant render-dispatch nondeterminism. Make
// QPC advance with the logical frame and pin the frequency so elapsed/frame == 1/60 s exactly,
// identical forward vs re-sim. (long long* = LARGE_INTEGER::QuadPart.)
static int __stdcall det_qpc(long long* p) {
    int f = gekko_bridge::g_trace_frame; if (p) *p = (long long)(f < 0 ? 0 : f) * 100000; return 1;
}
static int __stdcall det_qpf(long long* p) { if (p) *p = 6000000; return 1; }   // 100000*60
// *** THE DOMINANT NONDETERMINISM ***: Ew_sRandom__ctor (0xE95A0) seeds its SFMT19937 RNGs from
// GetLocalTime (wYear+wMonth+...+wMilliseconds). That RNG drives every effect's randomization
// (generate_random_unit_vector3 0x10A8C0, Ew_cEwEftPGeometry*, etc.), so the whole effect/render
// stream — and the dispatch list the rollback corrupts — differs EVERY launch. Pin GetLocalTime
// to a constant SYSTEMTIME so the seed (and thus the effect RNG sequence) is identical run-to-run.
// (Only other users are cosmetic timestamps.) 8 WORDs = SYSTEMTIME.
// *** COMPREHENSIVE ADDRESS DETERMINISM ***: the Windows heap grows by reserving segments via
// ntdll!NtAllocateVirtualMemory (NOT kernel32!VirtualAlloc, and not pinned by bottom-up-ASLR-off).
// So th155's heap pools (0x0C... region, 0x00B-0x00D heap) still land at run-varying addresses,
// and every pointer to a heap object in the rollback snapshot differs run-to-run. Hook the native
// allocator and assign a DETERMINISTIC base (bump allocator) to every OS-chosen reservation, so
// th155's entire dynamic address space is reproducible. Only touches *BaseAddress==NULL reserves;
// explicit-base calls (our fixed arenas) pass through. Falls back to OS choice if our slot is taken.
static SafetyHookInline g_h_ntalloc{};
static uintptr_t g_va_next = 0x50000000;   // deterministic bump region (above image+arenas, below DLLs)
typedef long (__stdcall* NtAllocVM_t)(void*, void**, unsigned long, size_t*, unsigned long, unsigned long);
static long __stdcall ntalloc_hook(void* proc, void** base, unsigned long zbits,
                                   size_t* size, unsigned long type, unsigned long prot) {
    if (base && *base == nullptr && size && *size && (type & MEM_RESERVE) && g_va_next < 0x70000000) {
        size_t rsz = (*size + 0xFFFF) & ~(size_t)0xFFFF;
        void* tryb = (void*)((g_va_next + 0xFFFF) & ~(uintptr_t)0xFFFF);
        size_t sz2 = *size;
        long st = g_h_ntalloc.unsafe_stdcall<long>(proc, &tryb, zbits, &sz2, type, prot);
        if (st >= 0) { g_va_next = (uintptr_t)tryb + rsz; *base = tryb; *size = sz2; return st; }
        // our address was unavailable — fall through to an OS-chosen reservation
    }
    return g_h_ntalloc.unsafe_stdcall<long>(proc, base, zbits, size, type, prot);
}
static void __stdcall det_getlocaltime(unsigned short* st) {
    static int n = 0;
    if (n < 6) { ++n;
        uint32_t ra = (uint32_t)((uintptr_t)__builtin_return_address(0) - base_address);
        // caller_rva ~0xE95FE => Ew_sRandom__ctor => the RNG SEED went through our hook (pinned).
        log_printf("[det] GetLocalTime caller_rva=%08X %s\n", ra,
                   (ra >= 0xE95A0 && ra <= 0xE9736) ? "<<< RNG SEED (Ew_sRandom__ctor)" : "(cosmetic)");
    }
    if (!st) return;
    // Scoped: during a live battle the effect RNG seed must be stable (identical
    // forward vs re-sim); outside battle the real local time is kept.
    if (det_clocks() && gekko_bridge::is_session_started()) {
        st[0]=2026; st[1]=1; st[2]=0; st[3]=1; st[4]=0; st[5]=0; st[6]=0; st[7]=0;
    } else {
        GetLocalTime((LPSYSTEMTIME)st);
    }
}

} // namespace

void install() {
    if (g_installed) return;

    render_arena::init();          // NON-snapshotted region for plugin UI (see render_arena.h)
    render_arena::install_ui_hooks();  // route th155 UI glyph/BFR allocs off the snapshot
    sq_gc::install();                  // script classes of earlier matches
    fx_buffers::install();             // rollback-safe immutable effect buffers
    text_vb_heal::install();           // rollback-safe String vertex streams (plugins)

    {   // SQUIROLL_FLATTEN_JOBS=1 -> run cJobThread jobs inline (deterministic order)
        char fb[8] = {0};
        DWORD fn = GetEnvironmentVariableA("SQUIROLL_FLATTEN_JOBS", fb, sizeof fb);
        g_flatten_jobs = (fn > 0 && fn < sizeof fb && atoi(fb) != 0);
        if (g_flatten_jobs)
            log_printf("[cpp_arena] SQUIROLL_FLATTEN_JOBS=1 — cJobThread jobs run INLINE\n");
        char sb[8] = {0};
        char mb[8] = {0};
        g_mw_on = (GetEnvironmentVariableA("SQUIROLL_MALLOCWATCH", mb, sizeof mb) > 0
                   && mb[0] == '1');
        DWORD sn = GetEnvironmentVariableA("SQUIROLL_SYNC_WORKERS", sb, sizeof sb);
        g_sync_workers = (sn > 0 && sn < sizeof sb && atoi(sb) != 0);
        if (g_sync_workers)
            log_printf("[cpp_arena] SQUIROLL_SYNC_WORKERS=1 — worker queue drained INLINE (force-sync)\n");
        char jb[8] = {0};
        DWORD jn = GetEnvironmentVariableA("SQUIROLL_FREE_JOURNAL", jb, sizeof jb);
        g_fj_on = (jn > 0 && jb[0] == '1');
        log_printf("[cpp_arena] real-heap free journal %s (quarantine=%d frames, cap=%d)\n",
                   g_fj_on ? "ON" : "OFF", (int)FJ_QUARANTINE, FJ_CAP);
    }

    // Serialises arena_alloc/arena_free across th155's threads. Created
    // before the hooks go live so the very first hooked call is already
    // protected.
    InitializeCriticalSection(&g_lock);
    InitializeCriticalSection(&g_rollback_cs);
    g_rollback_cs_init = true;

    // MEM_WRITE_WATCH: a snapshot module tracks which pages each frame
    // dirties (GetWriteWatch), so a rollback snapshot copies only what
    // changed, not the whole arena.
    // DETERMINISM: pin the arena to a FIXED base. With VirtualAlloc(nullptr) the OS picks the
    // address, so it varies every run — and every arena-internal pointer (boost::signals2 slot
    // node links, container layout in the render dispatch) varies with it. Anything that orders/
    // hashes by pointer value then behaves differently run-to-run, so the rollback corrupts the
    // dispatch list at a DIFFERENT frame each run (the crash-frame jitter). A fixed base makes the
    // whole arena layout reproducible run-to-run. Fall back to OS-chosen only if the slot is taken.
    g_base = (uint8_t*)VirtualAlloc((void*)0x30000000, ARENA_SIZE,
                                    MEM_COMMIT | MEM_RESERVE | MEM_WRITE_WATCH,
                                    PAGE_READWRITE);
    if (!g_base) {
        g_base = (uint8_t*)VirtualAlloc(nullptr, ARENA_SIZE,
                                        MEM_COMMIT | MEM_RESERVE | MEM_WRITE_WATCH,
                                        PAGE_READWRITE);
        log_printf("[cpp_arena] fixed base 0x30000000 unavailable -> OS-chosen %p "
                   "(run-to-run pointer determinism LOST)\n", (void*)g_base);
    }
    if (!g_base) {
        log_printf("[cpp_arena] !! VirtualAlloc(%u) failed — C++ heap stays "
                   "on the CRT heap\n", ARENA_SIZE);
        return;
    }
    log_printf("[cpp_arena] arena base = %p (fixed-base determinism %s)\n",
               (void*)g_base, ((uintptr_t)g_base == 0x30000000) ? "ON" : "OFF");
    g_meta = (Meta*)g_base;
    g_meta->magic      = META_MAGIC;
    g_meta->bump        = (sizeof(Meta) + 15u) & ~15u;  // first SIM block 16-aligned
    g_meta->render_bump = RENDER_BASE;                  // render region grows from here
    g_meta->live_bytes  = 0;
    for (int i = 0; i < NCLS; ++i) { g_meta->free_off[i] = 0; g_meta->free_tail[i] = 0; }
    g_meta->frame = 0;

    // Install the FREE hook first: the instant the operator-new hook goes
    // live it hands out arena pointers, and their frees must already be
    // range-routed — otherwise a real _free_base on an arena pointer in the
    // install window would corrupt the CRT heap.
    g_h_free   = safetyhook::create_inline((void*)FREE_BASE,    (void*)hook_free);
    g_h_opnew  = safetyhook::create_inline((void*)OPERATOR_NEW, (void*)hook_op_new);
    g_h_udp_create    = safetyhook::create_inline((void*)(0x174530_R), (void*)udp_create_hook);
    g_h_udp_start     = safetyhook::create_inline((void*)(0x1725D0_R), (void*)udp_start_hook);
    g_h_udp_connect   = safetyhook::create_inline((void*)(0x178590_R), (void*)udp_connect_hook);
    g_h_udp_reconnect = safetyhook::create_inline((void*)(0x1789B0_R), (void*)udp_reconnect_hook);
    g_h_post          = safetyhook::create_inline((void*)(0x2F900_R), (void*)post_hook);
    g_h_server19      = safetyhook::create_inline((void*)(0xD60B0_R), (void*)server19_hook);
    g_h_client19      = safetyhook::create_inline((void*)(0xDFD10_R), (void*)client19_hook);
    g_h_client18      = safetyhook::create_inline((void*)(0xDFDF0_R), (void*)client18_hook);
    g_h_node_dtor     = safetyhook::create_inline((void*)(0xDAF70_R), (void*)node_dtor_hook);
    if (!g_h_server19 || !g_h_client19 || !g_h_client18 || !g_h_node_dtor)
        log_printf("[cpp_arena] !! packet hooks failed: the network thread can touch rollback memory\n");
    g_h_fade          = safetyhook::create_inline((void*)(0x75CC0_R), (void*)fade_hook);
    if (!g_h_fade) log_printf("[cpp_arena] !! music fade hook failed: a match end can crash\n");
    if (!g_h_post) log_printf("[cpp_arena] !! post hook failed: rollback can lose network callbacks\n");
    if (!g_h_udp_create || !g_h_udp_start || !g_h_udp_connect || !g_h_udp_reconnect)
        log_printf("[cpp_arena] !! network scope hooks failed: rollback would rewind the connection\n");
    g_h_malloc = safetyhook::create_inline((void*)MALLOC_FN,    (void*)hook_malloc);
    g_h_bthreadex = safetyhook::create_inline((void*)BEGINTHREADEX,
                                              (void*)hook_beginthreadex);
    g_h_throw  = safetyhook::create_inline((void*)(0x2FB5DD_R), (void*)throw_log_hook);
    g_h_synclayer = safetyhook::create_inline((void*)(0xE5CD0_R), (void*)synclayer_hook);
    g_h_draw      = safetyhook::create_inline((void*)(0x10A080_R), (void*)draw_eff_hook);
    g_h_runone    = safetyhook::create_inline((void*)(0x2FAD0_R),  (void*)runone_hook);
    if (getenv("SQUIROLL_EFTTRACE"))
        g_h_eftgroup = safetyhook::create_inline((void*)(0xEBEB0_R), (void*)eftgroup_hook);
    g_h_pendframes= safetyhook::create_inline((void*)(0x591D0_R),  (void*)pendframes_hook);
    g_h_numdigit  = safetyhook::create_inline((void*)(0x158A40_R), (void*)numdigit_hook);
    (void)g_h_scripttime; (void)scripttime_hook; (void)g_h_scriptkey; (void)scriptkey_hook;
    (void)det_getasynckeystate; (void)det_timegettime; (void)det_gettickcount;
    // RENDER-CLOCK DETERMINISM (scoped, default ON). The render/effect layer reads
    // wall-clock (timeGetTime via sq_push_current_time_ms, GetTickCount, GetLocalTime
    // for the effect RNG seed) but the sim never does; during a LIVE battle those reads
    // must be frame-deterministic or the Squirrel render state written into sq_arena
    // varies forward vs re-sim and the raw snapshot hash diverges (solo f=8; the dual
    // analog). The stubs above keep the REAL clock/seed outside a battle, so lobby/CSS
    // timing and cosmetic effect RNG are untouched. IDA named the sources:
    //   sq_push_current_time_ms 0x49450 <- timeGetTime (Act HUD/effect binding)
    //   Ew_sRandom__ctor        0xe95a0 <- GetLocalTime (effect RNG seed)
    // SQUIROLL_DET=0 restores the old wall-clock behaviour; SQUIROLL_DET_CLOCKS=0 scopes
    // off the clock hooks; SQUIROLL_DET_KEY=1 adds the GetAsyncKeyState null (harness only,
    // NOT default — it blanks real input).
    auto on_ = [](const char* name) -> bool {
        char b[8] = {0};
        DWORD n = GetEnvironmentVariableA(name, b, sizeof b);
        return !(n > 0 && n < sizeof b && b[0] == '0');
    };
    const bool do_clocks = det_clocks();
    const bool do_key    = on_("SQUIROLL_DET_KEY") && getenv("SQUIROLL_DET_KEY") != nullptr;
    log_printf("[det] clocks=%d key=%d\n", (int)do_clocks, (int)do_key);
    // Optional deterministic address space (harness): only meaningful once the allocation
    // SEQUENCE is deterministic; gated behind SQUIROLL_VABUMP.
    if (getenv("SQUIROLL_VABUMP"))
    if (HMODULE nt = GetModuleHandleA("ntdll.dll")) {
        if (void* p = (void*)GetProcAddress(nt, "NtAllocateVirtualMemory")) {
            g_h_ntalloc = safetyhook::create_inline(p, (void*)ntalloc_hook);
            log_printf("[det] NtAllocateVirtualMemory hooked -> deterministic bases from 0x%08X\n",
                       (unsigned)g_va_next);
        }
    }
    if (do_clocks) g_h_scripttime = safetyhook::create_inline((void*)(0x49450_R), (void*)scripttime_hook);
    {
        // GetTickCount / timeGetTime are th155's PROFILING timers (IDA: update_profile_timers,
        // timer_get_elapsed_us, gProfileClock) and are called constantly in the sim -- hooking
        // them broadly nearly doubles advance. They are NOT the render-nondeterminism source,
        // so they are off by default; opt in only for a determinism experiment.
        char tb[8] = {0};
        bool do_tt = (GetEnvironmentVariableA("SQUIROLL_DET_TIMEGETTIME", tb, sizeof tb) > 0);
        struct { uint32_t iat; void* fn; const char* nm; bool en; } pat[] = {
            { 0x3883CC_R, (void*)&det_getasynckeystate, "GetAsyncKeyState",       do_key },
            { 0x3884BC_R, (void*)&det_timegettime,      "timeGetTime",           do_tt },
            { 0x3880A4_R, (void*)&det_gettickcount,     "GetTickCount",          do_tt },
            { 0x3880E0_R, (void*)&det_getlocaltime,     "GetLocalTime(RNG seed)", do_clocks },
        };
        (void)det_qpc; (void)det_qpf;
        for (auto& p : pat) {
            if (!p.en) continue;
            void** iat = (void**)(uintptr_t)p.iat;
            DWORD old = 0;
            if (VirtualProtect(iat, sizeof(void*), PAGE_READWRITE, &old)) {
                *iat = p.fn;
                VirtualProtect(iat, sizeof(void*), old, &old);
                log_printf("[det] %s IAT -> frame-deterministic\n", p.nm);
            }
        }
    }
    g_h_haspend   = safetyhook::create_inline((void*)(0x2FA00_R),  (void*)haspend_hook);
    // numdispose hook NOT installed: proven not the crash (0x64D80 Number-dispose is never
    // called during the rollback). The ~f60-70 abort is the game-loop ScriptAPI's slot-list
    // shared_count release in HasPendingFrame (0x2FA7E) / RunOneFrame, not a Number free.
    // GetFPS (0xEA20) is a display-only Squirrel binding (::GetFPS, used by the
    // gauge_vs.nut FPS overlay, gated by ::config.graphics.fps). It returns a live
    // real-time counter, so the headless re-sim reads a different value than the
    // forward and the FPS TF4_Number's digit buffer (in the snapshotted cpp arena)
    // diverges — the SOLE residual cpp divergence (proven: Dr0 write-watch ->
    // set_number_digit_display -> gauge_vs.nut FPS). Make it deterministic with a
    // direct 6-byte patch (mov eax,60; ret) — safetyhook's trampoline on a 6-byte
    // function broke startup, but it's not used for pacing so a flat patch is safe.
    {
        uint8_t code[6] = { 0xB8, 0x3C, 0x00, 0x00, 0x00, 0xC3 };  // mov eax,60 ; ret
        void* p = (void*)(0xEA20_R);
        DWORD old = 0;
        if (VirtualProtect(p, sizeof code, PAGE_EXECUTE_READWRITE, &old)) {
            memcpy(p, code, sizeof code);
            VirtualProtect(p, sizeof code, old, &old);
            log_printf("[getfps] patched GetFPS -> const 60 (FPS overlay determinism)\n");
        }
    }
    // [erase] connection-lifecycle trace — DISABLED again. Confirmed the slot-list count
    // diverges fwd-vs-resim, but the connection keys are blank (anonymous render slots) so
    // it can't name them; the crash is the slot-list shared_count release (HasPendingFrame
    // 0x2FA7E), not an individual erase. Re-enable only to re-trace list-length divergence.
    // g_h_erase  = safetyhook::create_inline((void*)(0x13D80_R),  (void*)erase_log_hook);

    int ok = g_h_free.enabled() + g_h_opnew.enabled();
    g_installed = (ok == 2);
    log_printf("[cpp_arena] install: arena=%p %uMB hooks=%d/2 mallocwatch=%d throwlog=%d\n",
               g_base, ARENA_SIZE / (1024u * 1024u), ok,
               (int)(g_h_malloc.enabled() && g_mw_on), (int)g_h_throw.enabled());
}

void trace_alloc(uint32_t addr) {
    const MallocRec* best = nullptr;
    for (int k = 0; k < MW_RING; ++k) {
        const MallocRec& r = g_mw[k];
        if (r.ptr && addr >= r.ptr && addr < r.ptr + r.size) {
            // Prefer the tightest enclosing block (the most recent reuse).
            if (!best || r.size < best->size) best = &r;
        }
    }
    if (best) {
        log_printf("[mallocwatch] %08X is inside malloc block [%08X+%X]  "
                   "caller=%08X  rva=%08X\n",
                   addr, best->ptr, best->size, best->caller,
                   (uint32_t)(best->caller - base_address));
    } else {
        log_printf("[mallocwatch] %08X not in malloc ring "
                   "(predates the ring, or not allocated via malloc)\n", addr);
    }
}

void     set_armed(bool on) {
    if (on && !g_armed) g_dispatch_sig_n = 0;   // fresh battle -> fresh registry
    bool was = g_armed;
    g_armed = on;
    // Disarm = no snapshot older than now can ever be restored again, so every
    // journaled real-heap free is safe to execute; un-armed frees pass straight
    // through in hook_free (menus/lobby free assets by the megabyte — never defer).
    if (was && !on && g_fj_on) fj_flush_all();
}

// Render-region dispatch-signal payload offsets (see g_dispatch_sig). Returns
// count; snapshot_ring forward-state-pins each across restore.
int dispatch_signal_offsets(uint32_t* out, int maxn) {
    int n = g_dispatch_sig_n < maxn ? g_dispatch_sig_n : maxn;
    for (int i = 0; i < n; ++i) out[i] = g_dispatch_sig[i];
    return n;
}
bool     is_armed()         { return g_armed; }
void     set_render_pass(bool on) { g_render_pass = on; }
bool     is_excluded_page(uint32_t pg) {           // TF4_Number HUD digit-geometry pages
    return pg < ARENA_PAGES && (g_num_pages[pg >> 5] & (1u << (pg & 31)));
}
uint32_t gameloop_addr() {                         // *0x49AFBC = game-loop render-dispatch ScriptAPI
    return *(uint32_t*)(0x49AFBC_R);
}

// Rollback serialization (see g_rollback_cs). snapshot_ring holds this across
// restore/capture so a concurrent game-loop/bg-thread RunOneFrame can't walk the
// arena connection lists mid-rewrite. Defined here (external linkage) —
// g_rollback_cs itself is anon-namespace but visible in this translation unit.
void rollback_lock() {
    if (!g_rollback_cs_init) return;
    EnterCriticalSection(&g_rollback_cs);
    g_rbcs_owner_tid = GetCurrentThreadId();
    g_rbcs_owner_label = "restore";
}
void rollback_unlock() {
    if (!g_rollback_cs_init) return;
    g_rbcs_owner_tid = 0; g_rbcs_owner_label = "";
    LeaveCriticalSection(&g_rollback_cs);
}
// Hang-diagnostic accessors (see g_rbcs_owner_*).
uint32_t    rollback_cs_owner_tid()   { return (uint32_t)g_rbcs_owner_tid; }
const char* rollback_cs_owner_label() { return g_rbcs_owner_label; }
uint32_t    gameloop_thread_id()      { return (uint32_t)g_gameloop_tid; }
uint32_t    bg_thread_id()            { return (uint32_t)g_bg_tid; }
uint32_t    sim_thread_id()           { return (uint32_t)g_sim_tid; }

bool describe_block(uint32_t addr, uint32_t* alloc_rva, uint32_t* reqsize,
                    uint32_t* payload) {
    uint8_t* B = g_base;
    if (!B || !g_meta) return false;
    uint32_t lo = (uint32_t)(uintptr_t)B, hi = lo + ARENA_SIZE;
    if (addr < lo + sizeof(Meta) || addr >= hi) return false;
    // Walk back at 16-byte steps looking for an allocated-block header whose
    // payload span covers addr. Bounded scan; false positives are unlikely
    // (magic + sane reqsize + span check) and harmless — this is crash-time
    // attribution, not memory management.
    uint32_t p = addr & ~15u;
    for (uint32_t back = 0; back < 0x20000 && p >= lo + sizeof(Meta); back += 16, p -= 16) {
        const Hdr* h = (const Hdr*)(uintptr_t)p;
        if (h->magic == HDR_MAGIC && h->reqsize > 0 && h->reqsize < ARENA_SIZE
            && p + sizeof(Hdr) + h->reqsize > addr) {
            if (alloc_rva) *alloc_rva = h->link;   // caller RVA while allocated
            if (reqsize)   *reqsize   = h->reqsize;
            if (payload)   *payload   = p + sizeof(Hdr);
            return true;
        }
    }
    return false;
}

// ------------------------------------------------------------ trail determinism --
// B1: the motion-trail (Manbow::TrailLayer) ribbon VERTEX BUFFER is the sole real
// residual cpp divergence + the ~f50 crash. It's built by generate_trail_mesh
// (0x159320, pure CPU/SIMD: U = +96 - i*(+100/(n-1))) only inside the trail DRAW
// (render-side, forward-only), so the headless re-sim never rebuilds it -> stale
// geometry + stale texture refcounts diverge. Fix: rebuild it from the
// (deterministic) circular-buffer positions in the SIM path on BOTH fwd & re-sim,
// writing into the PERSISTENT cpp-arena vertex vector (not the per-frame GPU map),
// so each side snapshots identical geometry.
static void build_one_trail(char* task) {
    char* trail = task + 4;                              // embedded TF4::Trail base
    if (*(uint32_t*)trail != (uint32_t)(0x44C0A4_R))     // sanity: must be a TF4::Trail
        return;
    uint32_t n   = *(uint32_t*)(trail + 128);
    uint32_t cap = *(uint32_t*)(trail + 84);
    if (cap < n) n = cap;
    *(uint32_t*)(trail + 160) = n;                       // active vertex count (draw sets this)
    if (n < 2) return;
    void* vbuf = *(void**)(trail + 168);                // persistent cpp-arena vertex vector data
    if (!vbuf) return;
    *(void**)(trail + 164) = vbuf;                       // redirect output GPU-map -> cpp buffer
    ((void(thiscall*)(int))(0x159320_R))((int)trail);    // generate_trail_mesh
}

// Walk a TF4 TPoolAllocator's used blocks (mirrors *_pool_free_all). idx = the
// dword_4D9F0C index of the free-list head; [+1]=chunk base, [+2]=chunk size off,
// [+3]=element size. Allocated (non-free-list) blocks are live trail tasks.
static void walk_trail_pool(int idx) {
    uint32_t* D = (uint32_t*)(uintptr_t)(0x4D9F0C_R);
    uint32_t chunk = D[idx + 1];
    if (!chunk) return;
    uint32_t coff    = D[idx + 2];
    char*    freeblk = (char*)(uintptr_t)D[idx + 0];
    uint32_t elsz    = D[idx + 3] >= 4u ? D[idx + 3] : *(uint32_t*)(uintptr_t)(0x442A60_R);
    if (elsz & 3) elsz += 4 - (elsz & 3);
    if (elsz < 8) return;
    for (int guard = 0; chunk && guard < 4096; ++guard) {
        char*    end  = (char*)(uintptr_t)(chunk + coff - 8);
        uint32_t next = *(uint32_t*)(uintptr_t)(chunk + coff - 8);
        uint32_t noff = *(uint32_t*)(uintptr_t)(chunk + coff - 4);
        for (char* blk = (char*)(uintptr_t)chunk; blk != end; blk += elsz) {
            if (blk == freeblk) { freeblk = *(char**)freeblk; continue; }
            build_one_trail(blk);
        }
        chunk = next; coff = noff;
    }
}

void rebuild_trail_meshes() {
    static int en = -1;
    if (en == -1) {
        char b[8] = {0};
        DWORD k = GetEnvironmentVariableA("SQUIROLL_TRAIL_REBUILD", b, sizeof b);
        en = (k > 0 && k < sizeof b && atoi(b) != 0) ? 1 : 0;   // default OFF
    }
    if (!en || !g_armed) return;
    // NOTE: the diverging trail is the AnimCtrlTrail (AnimationControllerTrail), NOT the
    // TrailLayer LayerTask/DynLayerTask pools below — and rebuilding the layer tasks
    // corrupts them (crash). Correct target TBD: walk the AnimCtrlTrail pool and rebuild
    // each controller's resource geometry. Left here gated-off pending that retarget.
    (void)build_one_trail;
    walk_trail_pool(2461);
    walk_trail_pool(2473);
}
void     set_resim(bool on) { g_resim = on; }
bool     is_resim()         { return g_resim; }

// DIAGNOSTIC (Phase 1): log + reset the per-advance render/signal alloc counts.
void diag_alloc_counts(int frame, int rb) {
    if (g_diag_render || g_diag_signal)
        log_printf("[allocdiag] f=%d rb=%d render=%u signal=%u signal_offthread=%u\n",
                   frame, rb, g_diag_render, g_diag_signal, g_diag_signal_off);
    g_diag_render = 0;
    g_diag_signal = 0;
    g_diag_signal_off = 0;
}

// Designate the simulation thread — call from the battle/game thread once,
// before snapshot_ring::arm() takes the baseline. From here on only this
// thread's operator new is routed into the arena.
void set_sim_thread(uint32_t tid) {
    if (g_sim_tid == 0 && tid != 0) {
        create_posted_list();    // not at install time: th155's runtime is not up yet
        g_sim_tid = (DWORD)tid;
        log_printf("[cpp_arena] sim thread = %u — arena now thread-gated\n", tid);
    }
}

void run_posted_callbacks() { run_posted(); }

bool is_sim_thread() {
    return g_sim_tid != 0 && GetCurrentThreadId() == g_sim_tid;
}

// Public raw allocation — hand a block straight out of the arena, bypassing
// the operator-new routing. Used to re-home th155's TF4 Squirrel-instance
// object pool (which would otherwise carve its slabs from the TF4-engine
// mspace, a heap that cannot be rollback-snapshotted because the audio
// thread keeps live decoder state there). Returns nullptr on overflow, so
// the caller can fall back. The block is range-routed back to arena_free
// like any other arena pointer, so a later free is handled.
void* raw_alloc(uint32_t n, uint32_t caller_abs) {
    if (!g_meta) return nullptr;
    // Tag the block with the real th155 call site (passed through by the
    // redirect shim) so attribute() names actual code, not the Netcode.dll
    // shim. See Hdr::link / attribute().
    g_opnew_caller = caller_abs ? caller_abs
                   : (uint32_t)(uintptr_t)_ReturnAddress();
    return arena_alloc(n, is_render_caller(g_opnew_caller) || g_render_depth > 0
                          || (g_sync_workers && g_render_pass));
}

// DIAGNOSTIC: attribute an arena byte offset to the block that owns it and
// log the allocating caller's RVA. Lets a rollback-divergent arena region
// be traced to the exact code — and subsystem (battle / audio / ...) — that
// allocated the object, instead of guessing. Walks the bump arena block by
// block (each block is 1<<cls bytes, contiguous, no gaps).
void attribute(uint32_t off) {
    if (!g_meta) return;
    uint32_t p    = (sizeof(Meta) + 15u) & ~15u;   // first block — see install()
    uint32_t bump = g_meta->bump;
    while (p < bump) {
        Hdr* h = (Hdr*)(g_base + p);
        if (h->cls < (uint32_t)CLS_MIN_SH || h->cls > (uint32_t)CLS_MAX_SH) {
            log_printf("[cpp_attr] off=0x%X: block walk lost at 0x%X\n", off, p);
            return;
        }
        uint32_t blk = 1u << h->cls;
        if (off >= p && off < p + blk) {
            bool live = (h->magic == HDR_MAGIC);
            log_printf("[cpp_attr] off=0x%X -> block@0x%X blk=%u reqsize=%u %s "
                       "caller_rva=%08X\n", off, p, blk, h->reqsize,
                       live ? "LIVE" : "free", live ? h->link : 0u);
            return;
        }
        p += blk;
    }
    log_printf("[cpp_attr] off=0x%X: not in any block (bump=0x%X)\n", off, bump);
}

// DIAGNOSTIC: clear the per-frame arena event trace (call when a frame's
// advance is about to begin recording).
void trace_reset() { g_tr_n = 0; }

// DIAGNOSTIC: at frame `frame`'s capture, if it is the traced frame, save
// the forward run's event sequence the first time and diff a later (re-sim)
// pass against it — the first differing event is where the re-sim deviates.
void trace_check(uint32_t frame, int rb) {
    if (!g_tr_ring_init) {
        for (uint32_t i = 0; i < TR_RING; ++i) g_tr_ring_frame[i] = -1;
        g_tr_ring_init = true;
    }
    uint32_t slot = frame % TR_RING;
    if (!rb) {   // forward (g_resim is already reset to 0 by this point — use rb)
        // Forward: stash this frame's alloc sequence for the later re-sim diff.
        uint32_t n = g_tr_n < TR_SLOT_CAP ? g_tr_n : TR_SLOT_CAP;
        memcpy(g_tr_ring[slot], g_tr, sizeof(TraceEv) * n);
        g_tr_ring_n[slot]     = n;
        g_tr_ring_frame[slot] = (int32_t)frame;
        return;
    }
    // Re-sim: diff against this frame's saved forward sequence; report the
    // first frame whose ALLOC ORDER diverges (the swap onset).
    if (g_tr_ring_frame[slot] != (int32_t)frame || g_tr_div_log <= 0) return;
    uint32_t rn  = g_tr_n < TR_SLOT_CAP ? g_tr_n : TR_SLOT_CAP;
    uint32_t sn  = g_tr_ring_n[slot];
    uint32_t lim = rn < sn ? rn : sn;
    uint32_t i = 0;
    for (; i < lim; ++i) {
        const TraceEv& a = g_tr_ring[slot][i];
        const TraceEv& b = g_tr[i];
        if (a.op != b.op || a.size != b.size || a.caller != b.caller || a.off != b.off)
            break;
    }
    if (i >= lim && rn == sn) return;     // identical — nothing to report
    --g_tr_div_log;
    log_printf("[cpptrace] f=%u FIRST DIVERGENT ALLOC @ event #%u (fwd %u events, "
               "resim %u)\n", frame, i, sn, rn);
    uint32_t lo = i >= 3 ? i - 3 : 0;
    uint32_t hi = (i + 4 < lim) ? i + 4 : lim;
    for (uint32_t k = lo; k < hi; ++k) {
        const TraceEv& a = g_tr_ring[slot][k];
        const TraceEv& b = g_tr[k];
        log_printf("[cpptrace]   #%u  FWD %s sz=%u caller=%08X off=%X  vs  RESIM %s "
                   "sz=%u caller=%08X off=%X %s\n", k,
                   a.op == 1 ? "alloc" : "free ", a.size, a.caller, a.off,
                   b.op == 1 ? "alloc" : "free ", b.size, b.caller, b.off,
                   k == i ? "<-- FIRST DIFF" : "");
    }
    // When one side simply did MORE work (count mismatch with a matching
    // prefix), the ±3 window above shows nothing past the shorter side —
    // print the longer side's tail: those callers NAME the skipped work
    // (e.g. re-sim f=165 ran 8 of forward's 24 events; forward's #8..#23
    // are the branch the re-sim never took).
    if (rn != sn) {
        bool fwd_longer = sn > rn;
        uint32_t  ln    = fwd_longer ? sn : rn;
        for (uint32_t k = i; k < ln && k < i + 12; ++k) {
            const TraceEv& e = fwd_longer ? g_tr_ring[slot][k] : g_tr[k];
            log_printf("[cpptrace]   %s-only #%u %s sz=%u caller=%08X off=%X\n",
                       fwd_longer ? "FWD" : "RESIM", k,
                       e.op == 1 ? "alloc" : "free ", e.size, e.caller, e.off);
        }
    }
}
uint8_t* base()      { return g_base; }
uint32_t used()      { return g_meta ? g_meta->bump : 0; }
bool owns(const void* p) { return in_arena(p); }   // public arena-membership query
void used_extents(uint32_t* sim_used, uint32_t* render_base_off, uint32_t* render_used) {
    if (sim_used)        *sim_used        = g_meta ? g_meta->bump : 0;
    if (render_base_off) *render_base_off = RENDER_BASE;
    if (render_used)     *render_used     = (g_meta && g_meta->render_bump > RENDER_BASE)
                                                ? (g_meta->render_bump - RENDER_BASE) : 0;
}

const char* region_of(const void* p) {
    if (!in_arena(p)) return "none";
    return ((const uint8_t*)p - g_base) >= RENDER_BASE ? "render" : "sim";
}
// MEASUREMENT (SQUIROLL_ARENAMAP=1, one shot): how much of the SIM bump could
// the dirty-page query actually skip?
//
// GetWriteWatch is charged per page of the range it is ASKED about, and
// snapshot_ring asks about [0, bump) -- 91 MB -- twice a frame, ~550 us, to
// find about 70 dirty pages. The arena reports live=16.6 MB against a 94 MB
// bump, so most of that range is dead setup allocation that can never be
// written again. Whether narrowing the query is worth building depends on
// whether the LIVE blocks are clustered or smeared across the whole bump, so
// walk the block chain once and count the pages that hold at least one live
// block, plus the coalesced range count at a few merge gaps.
void map_live_pages() {
    if (!g_meta) return;
    static constexpr uint32_t PG = 4096;
    const uint32_t bump = g_meta->bump;
    static uint8_t seen[(ARENA_SIZE / PG) / 8];
    memset(seen, 0, sizeof seen);
    uint32_t off = (sizeof(Meta) + 15u) & ~15u;   // first block — see install()
    uint32_t nblk = 0, nlive = 0, livebytes = 0, bad = 0;
    // Blocks are power-of-two sized and laid down contiguously from the bump,
    // so the region is walkable header to header.
    while (off + sizeof(Hdr) <= bump) {
        const Hdr* h = (const Hdr*)(g_base + off);
        if (h->cls < (uint32_t)CLS_MIN_SH || h->cls > (uint32_t)CLS_MAX_SH) {
            ++bad;
            log_printf("[arenamap] walk stopped at off=%u (cls=%u) after %u blocks\n",
                       off, h->cls, nblk);
            break;
        }
        const uint32_t blk = 1u << h->cls;
        ++nblk;
        if (h->magic == HDR_MAGIC) {
            ++nlive; livebytes += blk;
            for (uint32_t a = off & ~(PG - 1); a < off + blk; a += PG) {
                const uint32_t pg = a / PG;
                seen[pg >> 3] |= (uint8_t)(1u << (pg & 7));
            }
        }
        off += blk;
    }
    const uint32_t npg = (bump + PG - 1) / PG;
    uint32_t livepg = 0;
    for (uint32_t pg = 0; pg < npg; ++pg)
        if (seen[pg >> 3] & (1u << (pg & 7))) ++livepg;
    log_printf("[arenamap] bump=%uKB blocks=%u live=%u (%uKB) live_pages=%u/%u "
               "(%u%% of the query)\n", bump / 1024, nblk, nlive, livebytes / 1024,
               livepg, npg, npg ? livepg * 100 / npg : 0);
    for (uint32_t gap : { 1u, 8u, 64u, 512u }) {
        uint32_t ranges = 0, covered = 0, run = 0, hole = 0;
        bool in = false;
        for (uint32_t pg = 0; pg < npg; ++pg) {
            const bool live = (seen[pg >> 3] & (1u << (pg & 7))) != 0;
            if (live) {
                if (!in) { ++ranges; in = true; covered += hole; }
                ++run; covered += 1; hole = 0;
            } else if (in) {
                if (++hole > gap) { in = false; hole = 0; }
            }
        }
        log_printf("[arenamap]   merge_gap=%-4u ranges=%-5u queried=%uKB\n",
                   gap, ranges, covered * 4);
    }
}

void advance_frame() {
    if (!g_meta) return;
    ++g_meta->frame;
    if (g_fj_on) {
        fj_release_expired();
        if ((g_meta->frame % 1800u) == 0 && (g_fj_push || g_fj_dropped))
            log_printf("[fj] f=%d live=%d (%u KB, peak %u KB) max=%u pushed=%u dup=%u "
                       "undone=%u released=%u overflow=%u\n",
                       (int)g_meta->frame, g_fj_n,
                       (unsigned)(g_fj_bytes >> 10), (unsigned)(g_fj_bytes_max >> 10),
                       g_fj_max, g_fj_push, g_fj_dup,
                       g_fj_dropped, g_fj_freed, g_fj_overflow);
    }
}

// CHURN REPORT: walk every SIM block [first, bump) and rank by allocation site.
// A freed block keeps its Hdr.link = caller RVA (recycle off never rewrites
// it), so this names exactly WHO produced the leaked/free bytes vs the live
// ones. Top `top` sites by freed bytes, then by live bytes.
void churn_report(int top) {
    if (!g_meta || !g_base) return;
    struct Site { uint32_t rva, cls; uint32_t nlive, nfree; uint64_t blive, bfree; };
    static Site sites[4096]; int ns = 0;
    uint32_t off = (sizeof(Meta) + 15u) & ~15u, end = g_meta->bump;
    uint32_t nblk = 0, nbad = 0; uint64_t tot_live = 0, tot_free = 0;
    EnterCriticalSection(&g_lock);
    while (off + sizeof(Hdr) <= end) {
        const Hdr* h = (const Hdr*)(g_base + off);
        if (h->cls < (uint32_t)CLS_MIN_SH || h->cls > (uint32_t)CLS_MAX_SH) { ++nbad; break; }
        uint32_t blk = 1u << h->cls;
        bool live = h->magic == HDR_MAGIC;
        // freed blocks: link = FIFO next-offset, reqsize = free stamp -> the
        // caller is gone; bucket them per size class under rva 0.
        uint32_t rva = live ? h->link : 0;
        int i = 0;
        for (; i < ns; ++i) if (sites[i].rva == rva && sites[i].cls == h->cls) break;
        if (i == ns && ns < 4096) { sites[ns] = Site{rva, h->cls, 0, 0, 0, 0}; ++ns; }
        if (i < ns) {
            if (live) { sites[i].nlive++; sites[i].blive += blk; }
            else      { sites[i].nfree++; sites[i].bfree += blk; }
        }
        if (live) tot_live += blk; else tot_free += blk;
        ++nblk; off += blk;
    }
    LeaveCriticalSection(&g_lock);
    log_printf("[churn] blocks=%u live=%u KB freed(leaked)=%u KB bump=%u KB sites=%d bad=%u\n",
               nblk, (uint32_t)(tot_live / 1024), (uint32_t)(tot_free / 1024),
               g_meta->bump / 1024, ns, nbad);
    for (int pass = 0; pass < 2; ++pass) {
        log_printf("[churn] --- top %d sites by %s bytes ---\n", top, pass ? "LIVE" : "FREED");
        for (int k = 0; k < top; ++k) {
            int best = -1; uint64_t bb = 0;
            for (int i = 0; i < ns; ++i) {
                uint64_t v = pass ? sites[i].blive : sites[i].bfree;
                if (v > bb) { bb = v; best = i; }
            }
            if (best < 0 || bb == 0) break;
            Site& S = sites[best];
            log_printf("[churn]   rva=%08X cls=%2u (%7u B) freed n=%-7u %8u KB | live n=%-6u %7u KB\n",
                       S.rva, S.cls, 1u << S.cls, S.nfree, (uint32_t)(S.bfree / 1024),
                       S.nlive, (uint32_t)(S.blive / 1024));
            if (pass) S.blive = 0; else S.bfree = 0;   // consume for the next pick
        }
    }
}
uint32_t capacity()  { return ARENA_SIZE; }
size_t   live_bytes(){ return g_meta ? g_meta->live_bytes : 0; }

uint32_t save(uint8_t* out, uint32_t cap) {
    if (!g_meta) return 0;
    uint32_t n = g_meta->bump;
    if (n > cap) {
        log_printf("[cpp_arena] !! save OVERFLOW used=%u > cap=%u\n", n, cap);
        return 0;
    }
    memcpy(out, g_base, n);
    return n;
}

void load(const uint8_t* blob, uint32_t len) {
    if (!g_base || len < sizeof(Meta) || len > ARENA_SIZE) return;
    if (((const Meta*)blob)->magic != META_MAGIC) {
        log_printf("[cpp_arena] load: bad magic\n");
        return;
    }
    memcpy(g_base, blob, len);
    if (g_fj_on) fj_rollback_to((int32_t)g_meta->frame);
}

} // namespace cpp_arena
