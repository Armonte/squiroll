#if __INTELLISENSE__
#undef _HAS_CXX20
#define _HAS_CXX20 0
#endif

#include <windows.h>
#include <dxgi.h>
#include <float.h>

#include "log.h"
#include "patch_utils.h"
#include "util.h"
#include "config.h"
#include "gekko_bridge.h"
#include "cpp_arena.h"
#include "render_arena.h"
#include "hidden_run.h"
#include "fast_inflate.h"
#include "net_tunnel.h"
#include "load_profile.h"

// Superluminal markers for debugging frametime spikes
#define PROFILING 0

typedef void stdcall window_update_frame_t();
typedef bool stdcall window_render_t();
typedef void fastcall run_update_list_t(void*);

#define game_loop_call_addr (0x1A22D_R)
#define wndproc_param_addr (0x23944_R)
#define set_window_mode_param_addr (0xEAB6_R)
#define no_gdi_compat_patch_addr (0xD687_R)
#define no_input_thread_patch_addr (0x3175C_R)

#define main_hwnd (*(HWND*)0x4DAD0C_R)
#define window_vsync ((bool*)0x49AF01_R)
#define window_present_interval ((bool*)0x4DAD2D_R)
#define dxgi_swapchain_desc ((DXGI_SWAP_CHAIN_DESC*)0x4DAE4C_R)
#define dxgi_swapchain ((IDXGISwapChain**)0x4DAEA0_R)
#define input_update_list ((void**)0x49AF8C_R)

#define window_update_frame ((window_update_frame_t*)0xE1A0_R)
#define window_render ((window_render_t*)0xE330_R)
#define WndProc_orig ((WNDPROC)0x23A70_R)
#define run_update_list ((run_update_list_t*)0x2FAD0_R)

#if PROFILING
typedef struct {
    int64_t SuppressTailCall[3];
} PerformanceAPI_SuppressTailCallOptimization;
typedef void (PerformanceAPI_BeginEvent_Func)(const char* inID, const char* inData, uint32_t inColor);
typedef PerformanceAPI_SuppressTailCallOptimization (PerformanceAPI_EndEvent_Func)();
typedef struct {
    uintptr_t pad0[2];
    PerformanceAPI_BeginEvent_Func* BeginEvent;
    uintptr_t padC[3];
    PerformanceAPI_EndEvent_Func* EndEvent;
    uintptr_t pad1C[4];
} PerformanceAPI_Functions;
typedef int (*PerformanceAPI_GetAPI_Func)(int inVersion, PerformanceAPI_Functions* outFunctions);
#endif

static void set_fullscreen(BOOL fullscreen) {
    if (fullscreen && hidden_run::enabled()) return;
    if (dxgi_swapchain_desc->Windowed == fullscreen) {
        dxgi_swapchain_desc->Windowed = !fullscreen;
        HRESULT res = (*dxgi_swapchain)->SetFullscreenState(fullscreen, nullptr);
        if (FAILED(res)) {
            log_printf("SetFullscreenState failed: 0x%X\n", res);
        }

        SetForegroundWindow(main_hwnd);
    }
}

static void cdecl set_window_mode_custom(int, int, bool fullscreen, bool vsync) {
    if (hidden_run::enabled()) {   // test runs can pick it: SQUIROLL_VSYNC=0/1
        char b[4] = {};
        if (GetEnvironmentVariableA("SQUIROLL_VSYNC", b, sizeof b) > 0) vsync = b[0] == '1';
        log_printf("[hidden] vsync %s\n", vsync ? "on" : "off");
    }
    set_fullscreen(fullscreen);
    *window_vsync = vsync;
    *window_present_interval = vsync;
}

static bool fullscreen_queued = false;
static bool exit_requested = false;

// Ends the frame loop cleanly (loop exits -> WM_DESTROY). Called when the
// remote peer drops (GekkoPlayerDisconnected): GekkoNet otherwise synthesizes
// the dead peer's inputs and the survivor plays on solo forever, hanging the
// window (and holding Netcode.dll open across a redeploy). v1 = close; a
// shipping build should instead unwind to the main menu with a "peer left"
// notice — see task #29.
void request_shutdown() { exit_requested = true; }
// GetFPS() (th155 0xEA21, patched below to read this) feeds a script-computed
// sim dt = 1/GetFPS(). It updates once/sec from the real frame count, so it
// drifts across a rollback burst -> a frame's forward pass and its re-sim read
// different fps -> different dt -> desync (round-transition sq 0x241FC8D0).
// advance_one_frame freezes it to 60 for the deterministic sim via these.
uint32_t current_fps = 60;   // what GetFPS() returns — pinned to 60 for determinism
uint32_t measured_fps = 0;   // real measured rate, for display/diagnostics only
uint32_t sim_get_fps() { return current_fps; }
void     sim_set_fps(uint32_t v) { current_fps = v; }
uint32_t render_fps()  { return measured_fps; }

// Monotonic real-frame counter, bumped once per better_game_loop iteration
// (i.e. once per real displayed frame, in EVERY branch incl. the vanilla
// transition). Used by the menu-mash keyboard hook to toggle the confirm key
// per real frame — GetTickCount can't be used (SQUIROLL_DET hooks it) and a
// per-poll-call counter is unreliable (the poll fires a variable number of
// times per frame).
uint32_t g_real_frame = 0;
uint32_t sim_real_frame() { return g_real_frame; }

// How evenly the fight's frames reach the screen: the time between two of them.
static void note_shown(uint64_t now) {
    static uint64_t last = 0;
    static uint32_t frames = 0, over4 = 0, over8 = 0, worst = 0, breaks = 0;
    const uint64_t gap = now - last;
    last = now;
    if (gap > qpc_second_frequency / 10) {   // the first one, a load, or a freeze
        ++breaks;
        return;
    }
    ++frames;
    const uint32_t us = (uint32_t)(gap * 1000000 / qpc_second_frequency);
    const uint32_t late = us > 16667 ? us - 16667 : 0;
    over4 += late > 4000;
    over8 += late > 8000;
    if (late > worst) worst = late;
    if (frames % 600) return;
    log_printf("[pace] %u fight frames shown: %u over 4 ms late, %u over 8 ms, worst %u us, %u breaks over 100 ms\n", frames, over4, over8, worst, breaks);
}

void stdcall better_game_loop() {
    // This is th155's game/simulation thread. Designate it to cpp_arena now
    // — far earlier than gekko_bridge::init — so the arena is thread-gated
    // before menus, vs.Initialize or audio do any allocating. From here on
    // ONLY this thread's operator new enters the rollback snapshot.
    cpp_arena::set_sim_thread(GetCurrentThreadId());

    // Disable DXGI's Alt+Enter handler because it's unreliable sometimes (handled in custom WndProc instead)
    size_t enter_held_frames = 0;
    IDXGIFactory* dxgi_factory = nullptr;
    (*dxgi_swapchain)->GetParent(__uuidof(IDXGIFactory), (void**)&dxgi_factory);
    dxgi_factory->MakeWindowAssociation(main_hwnd, DXGI_MWA_NO_ALT_ENTER);

    // Make the scheduler friendlier
    SetThreadPriority(CurrentThreadPseudoHandle(), THREAD_PRIORITY_HIGHEST);
    timeBeginPeriod(1);

    // The vanilla game loop does this for some reason, so this needs to do the same to not desync replays
    unsigned int fpu_state = 0;
    _clearfp();
    _controlfp_s(&fpu_state, _RC_NEAR | _PC_64, _MCW_RC | _MCW_PC);

#if PROFILING
    PerformanceAPI_Functions perf_api;
    HMODULE perf_dll = LoadLibraryW(L"C:\\Program Files\\Superluminal\\Performance\\API\\dll\\x86\\PerformanceAPI.dll");
    ((PerformanceAPI_GetAPI_Func)GetProcAddress(perf_dll, "PerformanceAPI_GetAPI"))(0x30000, &perf_api);
#endif

    // TODO: Investigate how precise this is without CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
    WaitableTimer timer;
    timer.initialize();
    uint64_t qpc_next_fps_update = current_qpc() + qpc_second_frequency;
    uint32_t frames_this_sec = 0;
    int64_t leniency = get_timer_leniency() * 10000;

    uint64_t lateness = 0;
    load_profile::start();
    const uint64_t max_recover = qpc_second_frequency / 250;

    while (expect(!exit_requested, true)) {
        ++g_real_frame;
        load_profile::frame(g_real_frame);   // one per real displayed frame (all branches)

        // Tick the cpp_arena quarantine clock outside a session too.
        //
        // Every other caller of advance_frame() is inside the armed gekko
        // session, so during menus, character select and stage load the clock
        // stood still -- which means NOTHING freed in all that time ever aged
        // out of quarantine, so arena_alloc could never recycle it and the bump
        // only ever grew. It reaches ~94 MB with 16-28 MB live, and the
        // snapshot pays for that every frame forever after: GetWriteWatch is
        // charged ~6 ns per page of the range it is asked about, and the range
        // is [0, bump). 94 MB is 23,493 pages, ~140 us per query, twice a frame.
        //
        // Ticking here does not weaken anything: QUARANTINE_FRAMES still holds,
        // so a block freed now is still untouchable for 90 ticks (~1.5 s at 60
        // fps). It just lets the clock run so setup garbage can actually be
        // reused, which is what the quarantine was designed to allow.
        // SQUIROLL_MENU_QUARANTINE=0 restores the old behaviour for A/B.
        if (!gekko_bridge::is_active()) {
            static const bool tick_idle = []{
                char b[8] = {0};
                return !(GetEnvironmentVariableA("SQUIROLL_MENU_QUARANTINE", b,
                                                 sizeof b) > 0 && b[0] == '0');
            }();
            if (tick_idle) cpp_arena::advance_frame();
        }
#if PROFILING
        perf_api.BeginEvent("Frame", nullptr, 0xFFFFFFFF);
#endif

        // TIME SYNC. GekkoNet reports how far ahead of the remote we are, and
        // the integration is expected to ACT on it: the peer that is ahead
        // stretches its frame period slightly until the two converge. We were
        // only ever displaying the number, and it showed: on the dual rig the
        // host took ~1,200 rollbacks a run against the client's ~400, at equal
        // ping. The peer that runs ahead predicts further, so it eats every
        // mispredict while the trailing peer never mispredicts at all.
        //
        // 1.6% longer, matching GekkoNet's own reference integration
        // (Examples/OnlineSession handle_frame_time). Small enough to be
        // invisible, and it only applies while genuinely ahead.
        // SQUIROLL_NO_TIMESYNC=1 disables it for A/B.
        uint64_t frame_period = qpc_frame_frequency;
        {
            static const bool timesync = []{
                char b[8] = {0};
                return GetEnvironmentVariableA("SQUIROLL_NO_TIMESYNC", b, sizeof b) == 0;
            }();
            static bool slowing = false;   // two thresholds, so it does not flicker
            const float ahead = timesync ? gekko_bridge::frames_ahead() : 0.0f;
            slowing = ahead > (slowing ? 0.25f : 0.75f);
            if (slowing)
                frame_period += (uint64_t)(qpc_frame_frequency * (ahead < 1.0f ? ahead : 1.0f) / 64);   // up to ~1.6%
        }
        // Time lost by a slightly late frame is made up over the next ones, at
        // most 4 ms each, so one late wake-up does not shift the match for good.
        const uint64_t qpc_start = current_qpc();
        const uint64_t recover = lateness < max_recover ? lateness : max_recover;
        lateness -= recover;
        const uint64_t qpc_target = qpc_start + frame_period - recover;
        const int64_t time_left = (int64_t)((qpc_target - qpc_start) * 10000000 / qpc_second_frequency) - leniency;
        if (time_left > 0) timer.set(time_left);

        // tick() pumps the UDP poll + session events whenever a session
        // exists. Pre-SessionStarted it does only that, so the vanilla
        // update path still drives the menu UI through the sync handshake.
        // Post-SessionStarted, tick() owns the frame loop (calls
        // advance_one_frame from gekko Advance events) and we skip the
        // vanilla run_update_list to avoid double-stepping the engine.
        uint64_t qpc_render = qpc_start;
        cpp_arena::run_posted_callbacks();
        if (gekko_bridge::is_session_started()) {
            // tick() IS the frame loop now — it steps the engine via
            // advance_one_frame() for every gekko Advance event (and
            // ticks the background ScriptAPI itself). We must NOT also
            // call window_update_frame() (== update_logic, 0xE1A0):
            // that runs another full RunOneFrame, double-stepping the
            // engine every real frame. The forward pass would advance
            // battle.count / the round timer twice per frame while a
            // rollback re-sim (entirely inside tick()) steps once — the
            // counters desync and the round machine races. Render only.
            // turbo_ticks() is 1 normally; >1 when a solo stress session
            // is fast-forwarding. Extra tick()s advance more logical
            // frames without an extra render — render stays once per
            // real frame so the window keeps repainting at full rate.
            for (int i = 0, n = gekko_bridge::turbo_ticks(); i < n; ++i) {
                gekko_bridge::tick();
            }
            if (gekko_bridge::catch_up_due((uint32_t)((current_qpc() - qpc_start) * 1000000 / qpc_second_frequency)))
                gekko_bridge::tick(true);
            gekko_bridge::heap_scan_phase("pre-render");
            qpc_render = current_qpc();
            frames_this_sec += window_render();
            note_shown(current_qpc());
            gekko_bridge::heap_scan_phase("post-render");
        } else if (gekko_bridge::is_active()) {
            // Dual handshake hold: the GekkoGameSession was created at
            // Round_Fight and its UDP handshake is in flight. Pump
            // tick() so the handshake completes and SessionStarted can
            // fire, but DO NOT advance the engine — the game holds on
            // fight-frame-0 until both peers are connected, so gekko
            // frame 0 is the identical Round_Fight state on both sides.
            // (Solo never reaches here — init_solo() sets is_active and
            // is_session_started together, so it goes straight to the
            // branch above.)
            gekko_bridge::hold_vanilla_feed();   // keep feeding the peer's delay netcode
            gekko_bridge::tick();
            gekko_bridge::heap_scan_phase("pre-render");
            qpc_render = current_qpc();
            frames_this_sec += window_render();
            gekko_bridge::heap_scan_phase("post-render");
        } else if (gekko_bridge::is_holding_transition()) {
            // Round-end TRANSITION HOLD: we latched first. Do NOT run the
            // vanilla update (its delay-netcode traffic derails the still-armed
            // peer); keep polling the gekko session (retransmits + acks) and
            // rendering until the remote has reached the latch frame too.
            gekko_bridge::hold_poll();
            gekko_bridge::heap_scan_phase("pre-render");
            qpc_render = current_qpc();
            frames_this_sec += window_render();
            gekko_bridge::heap_scan_phase("post-render");
        } else {
            // Pre-arm: the menu and the round-start intro run here under
            // the vanilla loop. pre_arm_poll() arms the gekko session
            // the instant battle.state hits Round_Fight, so gekko never
            // rolls back the intro.
            run_update_list(*input_update_list);
            window_update_frame();
            gekko_bridge::pre_arm_poll();
            // NOTE: Not handling "SkipRender" because that doesn't seem to be used in AoCF
            gekko_bridge::heap_scan_phase("pre-render");
            qpc_render = current_qpc();
            frames_this_sec += window_render();
            gekko_bridge::heap_scan_phase("post-render");
        }

#if PROFILING
        perf_api.EndEvent();
#endif

        // Drain the log buffers once per frame. The log file + console
        // are fully buffered (see open_log_file); flushing here keeps
        // them current without the per-line disk/console writes that
        // were stalling the frame.
        const uint64_t qpc_log = current_qpc();
        log_flush();

        uint64_t now = current_qpc();
        const uint64_t qpc_work_end = now;
        const auto us_left = [&] { return now < qpc_target ? (uint32_t)((qpc_target - now) * 1000000 / qpc_second_frequency) : 0u; };
        while (gekko_bridge::can_correct_early() && us_left() > 2000) {
            gekko_bridge::correct_early(us_left());
            now = current_qpc();
            if (us_left() <= 2000 || time_left <= 0) break;
            const HANDLE wake[] = { timer.os_handle, net_tunnel::arrival_event() };
            const DWORD r = WaitForMultipleObjects(2, wake, FALSE, gekko_bridge::network_is_simulated() ? 1 : INFINITE);
            now = current_qpc();
            if (r != WAIT_OBJECT_0 + 1 && r != WAIT_TIMEOUT) break;
        }
        if (now < qpc_target) {
            if (time_left > 0) timer.wait();
            now = current_qpc();
            if (now > qpc_target) {
                log_printf("Scheduler overshot frame deadline by %llu " SYNC_UNIT_STR "\n", qpc_to_sync_time(now - qpc_target));
            }
            else {
                while (now < qpc_target) {
                    _mm_pause();
                    now = current_qpc();
                }
            }
        }

        // A load or a dragged window is not made up: that would be a fast-forward.
        const uint64_t late = now > qpc_target ? now - qpc_target : 0;
        lateness = late > qpc_frame_frequency ? 0 : lateness + late;
        if (lateness > qpc_frame_frequency) lateness = qpc_frame_frequency;

        // Where a late frame spent its time: everything before the draw, the
        // draw (with present), the log and the wait for the next frame.
        const gekko_bridge::FrameWork fw = gekko_bridge::take_frame_work();
        const fast_inflate::Work iw = fast_inflate::take_work();
        if (now - qpc_start > frame_period + qpc_frame_frequency / 4) {
            const auto us = [](uint64_t t) { return (unsigned)(t * 1000000 / qpc_second_frequency); };
            log_printf("[slow] frame=%u late=%u us  update=%u (load %ux %u, save %ux %u, advance %ux %u) draw=%u log=%u wait=%u early=%u\n",
                       (unsigned)g_real_frame, us(now - qpc_start - frame_period), us(qpc_render - qpc_start),
                       fw.loads, us(fw.load), fw.saves, us(fw.save), fw.advances, us(fw.advance),
                       us(qpc_log - qpc_render), us(qpc_work_end - qpc_log), us(now - qpc_work_end), fw.early);
            if (iw.calls) log_printf("[slow] unpacked %u files, %u KB, in %u us\n", iw.calls, iw.bytes >> 10, us(iw.ticks));
        }

        if (expect_chance(now >= qpc_next_fps_update, true, FRAC_SECONDS_PER_FRAME)) {
            qpc_next_fps_update = now + qpc_second_frequency;
            measured_fps = frames_this_sec;
            // GetFPS() (which scripts read, incl. a per-frame dt = 1/GetFPS the
            // battle HUD stores in SIM-checksummed state) must be deterministic:
            // the measured value jitters 59/60/61 with real frame timing, so a
            // rollback re-sim of a frame reads a different fps than its forward
            // pass -> desync (round transition, sq 0x241FC8D0). The game is a
            // fixed 60 Hz sim, so pin GetFPS to 60. measured_fps keeps the real
            // value for anything that wants the true rate.
            current_fps = 60;
            frames_this_sec = 0;
        }

        if (expect(fullscreen_queued, false)) {
            fullscreen_queued = false;
            set_fullscreen(dxgi_swapchain_desc->Windowed);
        }
    }
    // [r2diag] a silent process exit (no crash, no watchdog) = the frame loop
    // returned; name why so a window close / quit message is distinguishable.
    load_profile::finish();
    log_printf("[loop] frame loop exited: exit_requested=%d real_frame=%u\n", (int)exit_requested, (unsigned)g_real_frame);
    // Tear the rollback stack down BEFORE handing control to th155's own
    // shutdown below. WM_DESTROY runs the engine's destructors, and until this
    // call the session is still live, cpp_arena is still armed, and the
    // RunOneFrame hook is still intercepting -- so the engine destroyed objects
    // while the game-loop and background ScriptAPI threads were still walking
    // arena state through our hooks. That is the crash every run of this rig
    // ended with: a __purecall a handful of frames past the last heartbeat,
    // i.e. during teardown, on whichever peer got there first. It looked like a
    // netcode failure class "past ~3100 frames" in every batch measured, and
    // ~3200 is just where a 60 s run lands.
    //
    // It matters beyond the harness: the same path runs when a peer drops
    // (PlayerDisconnected -> request_shutdown), so it is a real client crash on
    // the surviving side.
    gekko_bridge::shutdown();
    log_flush();


    _controlfp_s(&fpu_state, _CW_DEFAULT, 0xFFFFFFFF);
    timeEndPeriod(1);
    SendMessageA(main_hwnd, WM_DESTROY, 0, 0);
}

LRESULT stdcall WndProc_custom(HWND hWnd, UINT Msg, WPARAM wParam, LPARAM lParam) {
    if (Msg == WM_SYSKEYDOWN && (HIWORD(lParam) & KF_ALTDOWN) && wParam == VK_RETURN) {
        fullscreen_queued = true;
        return 0;
    }
    return WndProc_orig(hWnd, Msg, wParam, lParam);
}

// Windows 11 runs a process whose window is covered or minimized at a low CPU
// clock and with coarse timers. The other player waits for this one, so ask for
// full speed. Older versions do not know the call or the flags: nothing to do then.
static void keep_full_speed() {
    struct State { ULONG version, control, state; };   // PROCESS_POWER_THROTTLING_STATE
    using set_info_t = BOOL(WINAPI*)(HANDLE, int, LPVOID, DWORD);
    const auto set_info = (set_info_t)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetProcessInformation");
    if (!set_info) return;
    const int ProcessPowerThrottling_ = 4;
    State speed = {1, 0x1, 0}, timer = {1, 0x1 | 0x4, 0};   // EXECUTION_SPEED | IGNORE_TIMER_RESOLUTION
    if (!set_info(GetCurrentProcess(), ProcessPowerThrottling_, &timer, sizeof timer))
        set_info(GetCurrentProcess(), ProcessPowerThrottling_, &speed, sizeof speed);
}

void init_better_game_loop() {
    keep_full_speed();
    // After a Present that reports the window hidden, the game sleeps 16 ms on
    // top of the loop's own wait, which slows the opponent too. Skip the sleep.
    if (*(const uint8_t*)0xE529_R == 0x74 && *(const uint8_t*)0xE52A_R == 0x08)
        mem_write(0xE529_R, PATCH_BYTES<0xEB>);
    else
        log_printf("!! present sleep patch: unexpected bytes at 0xE529\n");

    hotpatch_rel32(game_loop_call_addr, better_game_loop);

    mem_write(0xEA21_R, &current_fps);
    mem_write(0xE0A7_R, &exit_requested);
    mem_write(0xE192_R, &exit_requested);

    mem_write(wndproc_param_addr, &WndProc_custom);
    mem_write(set_window_mode_param_addr, &set_window_mode_custom);
    mem_write(no_gdi_compat_patch_addr, PATCH_BYTES<0x00>); // Not used at all and it's probably better to turn it off
    mem_write(no_input_thread_patch_addr, NOP_BYTES(5));
}
