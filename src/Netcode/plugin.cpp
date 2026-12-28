#include "TF4.h"
#include <cstdarg>
#include <cstdint>
#if __INTELLISENSE__
#undef _HAS_CXX20
#define _HAS_CXX20 0
#endif

#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <squirrel.h>
#include <windows.h>
#include <filesystem>
namespace fs = std::filesystem;

#include <string>

#include "kite_api.h"
#include "patch_utils.h"

// #include "../shared/shared.h"
#include "util.h"
#include "log.h"
#include "netcode.h"
#include "config.h"
#include "file_replacement.h"
#include "alloc_man.h"
#include "lobby.h"
#include "room.h"
#include "sq_debug.h"
#include "gekko_bridge.h"
#include "hidden_run.h"
#include "sq_gc.h"
#include "render_arena.h"
#include "render_slot.h"
#include "discord.h"
#include "overlay.h"
#include "frame_data_display.h"
#include "rollback.h"

const KiteSquirrelAPI* KITE;

struct HostEnvironment;

typedef int thisfastcall get_value_t(
    const HostEnvironment* self,
    thisfastcall_edx(int dummy_edx,)
    const char* name,
    void** out
);

// size: 0x10
struct HostEnvironmentVftable {
    void *const __validate_environment; // 0x0
    void *const __method_4; // 0x4
    void *const __method_8; // 0x4
    get_value_t *const get_value; // 0xC
    // 0x10
};

// size: unknown
struct HostEnvironment {
    const HostEnvironmentVftable* vftable;

protected:
    template<typename T = void*>
    inline bool thiscall get_value(const char* name, T* out) const {
        return SUCCEEDED(this->vftable->get_value(
            this,
            thisfastcall_edx(0,)
            name,
            (void**)out
        ));
    }

public:

    inline bool get_hwnd(HWND& out) const {
        return this->get_value("HWND", &out);
    }

    inline bool get_hinstance(HINSTANCE& out) const {
        return this->get_value("HINSTANCE", &out);
    }

    // this just returns "Windows"
    inline bool get_platform(const char*& out) const {
        return this->get_value("PLATFORM", &out);
    }

    inline bool get_squirrel_vm(HSQUIRRELVM& out) const {
        return this->get_value("HSQUIRRELVM", &out);
    }

    inline bool get_kite_api(const KiteSquirrelAPI*& out) const {
        return this->get_value("Kite_SquirrelAPI", &out);
    }

    inline bool get_file_open_read_func(void*& out) const {
        return this->get_value("Function_FileOpenRead", &out);
    }

    inline bool get_file_open_write_func(void*& out) const {
        return this->get_value("Function_FileOpenWrite", &out);
    }

    inline bool get_interface_object_graphics(void*& out) const {
        return this->get_value("InterfaceObject_Graphics", &out);
    }

    inline bool get_interface_object_memory(void*& out) const {
        return this->get_value("InterfaceObject_Memory", &out);
    }
};

// SQInteger example_function(HSQUIRRELVM v) {
//     SQBool arg;
//     if (SQ_SUCCEEDED(sq_getbool(v, 2, &arg))) {
//         log_printf("function called from Squirrel with argument: %d\n", arg);
//         sq_pushbool(v, arg); // Return the argument
//     } else {
//         log_printf("function called from Squirrel with no arguments.\n");
//         return 0;
//     }
//     return 1; // Number of return values
// }

HSQUIRRELVM v;

bool sq_eval(HSQUIRRELVM v, const SQChar *code, bool get_result = false) {
    if (SQ_FAILED(sq_compilebuffer(v, code, -1, _SC("eval"), SQFalse)))return false;
    sq_pushroottable(v);
    if (SQ_FAILED(sq_call(v, 1, get_result, SQTrue)))return false;
    return true;
}

bool sq_eval(HSQUIRRELVM v, HSQOBJECT root, const SQChar *code, bool get_result = false) {
    if (SQ_FAILED(sq_compilebuffer(v, code, -1, _SC("eval"), SQFalse)))return false;
    sq_pushobject(v,root);
    if (SQ_FAILED(sq_call(v, 1, get_result, SQTrue)))return false;
    return true;
}

static inline void set_network_constants(HSQUIRRELVM v) {
    sq_setstring(v, _SC("config_section"),"network");
    sq_setbool(v, _SC("hide_opponent_name"), get_hide_name_enabled());
    sq_setbool(v,_SC("hide_ip"), get_hide_ip_enabled());
    sq_setbool(v, _SC("share_watch_ip"), get_share_watch_ip_enabled());
    sq_setbool(v, _SC("hide_profile_pictures"), get_hide_profile_pictures_enabled());
    // sq_setbool(v, _SC("auto_lobby_state_switch"), get_auto_switch());
    sq_setstring(v, _SC("blacklist"), get_network_blacklist());
    // Auto-connect (test-rig): if "host"/"client", boot.nut auto-pairs
    // two clients without going through the menu.
    sq_setstring(v, _SC("auto_connect"), get_auto_connect());
    // Stress-rig matchup: 4 character names pushed ready-resolved so boot.nut
    // does no string parsing. SQUIROLL_CHARS="m0,s0,m1,s1" (internal names)
    // overrides; otherwise the pair is derived DETERMINISTICALLY from
    // SQUIROLL_INPUT_SEED over the roster, so a seed reproduces its matchup
    // AND its inputs. Fixed reimu/marisa only exercised 2 of 19 characters'
    // scripts/effect pools — desync hunting needs the whole roster.
    {
        static const char* ROSTER[] = {
            "reimu","marisa","yukari","miko","mamizou","futo","udonge",
            "tenshi","nitori","jyoon","usami","doremy","kokoro","hijiri",
            "mokou","koishi","ichirin","sinmyoumaru","kasen" };
        constexpr int NR = sizeof(ROSTER) / sizeof(*ROSTER);
        const char* pick[4] = { "reimu", "marisa", "reimu", "marisa" };
        char cb[128] = {0};
        if (GetEnvironmentVariableA("SQUIROLL_CHARS", cb, sizeof cb) > 0) {
            // explicit "m0,s0,m1,s1" — validate each against the roster
            int n = 0;
            for (char* t = strtok(cb, ","); t && n < 4; t = strtok(nullptr, ",")) {
                for (int r = 0; r < NR; ++r)
                    if (_stricmp(t, ROSTER[r]) == 0) { pick[n] = ROSTER[r]; break; }
                ++n;
            }
            // Two-player test matches: both sides get the same values, so only
            // when set by hand. SQUIROLL_STAGE = background id, SQUIROLL_SPELL = 0..2.
            char num[8] = {0};
            sq_setbool(v, _SC("chars_fixed"), true);
            if (GetEnvironmentVariableA("SQUIROLL_STAGE", num, sizeof num) > 0) sq_setinteger(v, _SC("test_stage"), atoi(num));
            if (GetEnvironmentVariableA("SQUIROLL_SPELL", num, sizeof num) > 0) sq_setinteger(v, _SC("test_spell"), atoi(num));
        } else {
            char sb[24] = {0};
            if (GetEnvironmentVariableA("SQUIROLL_INPUT_SEED", sb, sizeof sb) > 0) {
                uint32_t x = (uint32_t)strtoul(sb, nullptr, 0);
                if (x) {
                    for (int i = 0; i < 4; ++i) {
                        x = x * 1664525u + 1013904223u;
                        pick[i] = ROSTER[(x >> 16) % NR];
                    }
                    // a team's master/slave must differ — bump the slave to the
                    // roster entry AFTER the master (the old "+1 on a fresh
                    // random index" could land back on the same name: miko/miko)
                    auto fix_dup = [&](int m, int s) {
                        if (pick[m] != pick[s]) return;
                        for (int r = 0; r < NR; ++r)
                            if (ROSTER[r] == pick[m]) { pick[s] = ROSTER[(r + 1) % NR]; return; }
                    };
                    fix_dup(0, 1);
                    fix_dup(2, 3);
                }
            }
        }
        log_printf("[squiroll] stress matchup: %s/%s vs %s/%s\n",
                   pick[0], pick[1], pick[2], pick[3]);
        sq_setstring(v, _SC("chars_m0"), pick[0]);
        sq_setstring(v, _SC("chars_s0"), pick[1]);
        sq_setstring(v, _SC("chars_m1"), pick[2]);
        sq_setstring(v, _SC("chars_s1"), pick[3]);
    }
    sq_setstring(v, _SC("peer_ip"), get_peer_ip());
    sq_setinteger(v, _SC("peer_port"), get_peer_port());
    sq_setinteger(v, _SC("device_id"), get_device_id());
    sq_setbool(v, _SC("gekko_enabled"), get_gekko_enabled());
    sq_setinteger(v, _SC("input_delay"), get_input_delay());
    sq_setbool(v, _SC("auto_accept"),get_auto_accept_enabled());
    sq_setbool(v, _SC("list_game"), get_room_listed());
    //only add to config file if needed
    //sq_setbool(v, _SC("hide_lobby"), false);//more useful once we get custom lobbies
}

SQInteger update_network_constants(HSQUIRRELVM v) {
    sq_pushroottable(v);

    sq_edit(v, _SC("setting"),[](HSQUIRRELVM v){
        sq_edit(v, _SC("network"),set_network_constants);
    });

    sq_pop(v, 1);
    return 0;
}

SQInteger start_direct_punch_wait(HSQUIRRELVM v) {
    send_lobby_punch_wait();
    return 0;
}

SQInteger start_direct_punch_connect(HSQUIRRELVM v) {
    const SQChar* ip;
    SQInteger port;
    if (
        sq_gettop(v) == 3 &&
        SQ_SUCCEEDED(sq_getstring(v, 2, &ip)) &&
        SQ_SUCCEEDED(sq_getinteger(v, 3, &port))
    ) {
        send_lobby_punch_connect(false, ip, port);
    }
    return 0;
}

SQInteger inc_users_in_room(HSQUIRRELVM v) {
    ++users_in_room;
    return 0;
}

SQInteger dec_users_in_room(HSQUIRRELVM v) {
    if (users_in_room) {
        --users_in_room;
    }
    return 0;
}

SQInteger get_punch_ip(HSQUIRRELVM v) {
    punch_ip_updated = false;
    sq_pushstring(v, punch_ip_buffer, -1);
    return 1;
}

SQInteger reset_punch_ip(HSQUIRRELVM v) {
    *punch_ip_buffer = '\0';
    punch_ip_len = 0;
    punch_ip_updated = false;
    return 0;
}

static void set_clipboard(const char* str, size_t length) {
    // Never replace what the user of this PC has copied.
    if (hidden_run::enabled()) return log_printf("[ui] clipboard: %s\n", str);
    OpenClipboard(NULL);
    EmptyClipboard();
    if (length) {
        ++length;
        HGLOBAL clip_mem = GlobalAlloc(GMEM_MOVEABLE, length);
        memcpy(GlobalLock(clip_mem), str, length);
        GlobalUnlock(clip_mem);
        SetClipboardData(CF_TEXT, clip_mem);
    }
    CloseClipboard();
}

SQInteger copy_punch_ip(HSQUIRRELVM v) {
    set_clipboard(punch_ip_buffer, punch_ip_len);
    return 0;
}

// ::room -- host codes and the games list, see room.h
static SQInteger room_host(HSQUIRRELVM v) {
    const SQChar* name;
    SQInteger port;
    SQBool listed, viewers;
    if (sq_gettop(v) != 5 || SQ_FAILED(sq_getstring(v, 2, &name)) || SQ_FAILED(sq_getinteger(v, 3, &port)) ||
        SQ_FAILED(sq_getbool(v, 4, &listed)) || SQ_FAILED(sq_getbool(v, 5, &viewers)))
        return sq_throwerror(v, _SC("Expected: <name> <port> <listed> <viewers>"));
    room::host(name, (uint16_t)port, listed, viewers);
    return 0;
}

static SQInteger room_join(HSQUIRRELVM v) {
    const SQChar *name, *code;
    if (sq_gettop(v) != 3 || SQ_FAILED(sq_getstring(v, 2, &name)) || SQ_FAILED(sq_getstring(v, 3, &code)))
        return sq_throwerror(v, _SC("Expected: <name> <code>"));
    room::join(name, code);
    return 0;
}

// games(): how many the list has, -1 until the server has answered.
// game(i): one of them as {code, name, playing, viewers}.
static std::vector<room::Game> room_list;

static SQInteger room_games(HSQUIRRELVM v) {
    sq_pushinteger(v, room::games(room_list) ? (SQInteger)room_list.size() : -1);
    return 1;
}

static SQInteger room_game(HSQUIRRELVM v) {
    SQInteger i;
    if (sq_gettop(v) != 2 || SQ_FAILED(sq_getinteger(v, 2, &i))) return sq_throwerror(v, _SC("Expected: <index>"));
    if (i < 0 || (size_t)i >= room_list.size()) return 0;
    const room::Game& g = room_list[i];
    sq_newtable(v);
    sq_setstring(v, _SC("code"), g.code.c_str());
    sq_setstring(v, _SC("name"), g.name.c_str());
    sq_setbool(v, _SC("playing"), g.playing);
    sq_setbool(v, _SC("viewers"), g.viewers);
    return 1;
}

SQInteger copy_to_clipboard(HSQUIRRELVM v) {
    const SQChar* str;
    if (
        sq_gettop(v) == 2 &&
        SQ_SUCCEEDED(sq_getstring(v, 2, &str))
    ) {
        set_clipboard(str, strlen(str));
    }
    return 0;
}

SQInteger update_delay(HSQUIRRELVM v){
    SQInteger delay;
    if (
        sq_gettop(v) == 2 &&
        SQ_SUCCEEDED(sq_getinteger(v, 2, &delay))
    ) {
      latency = delay;
    }
    return 0;
}

SQInteger ignore_lobby_punch_ping(HSQUIRRELVM v) {
    respond_to_punch_ping = false;
    return 0;
}

// ---------------------------------------------------------------------------
// [#30 native HUD] ::hud.* bindings -> the rollback-safe immediate-mode HUD in
// overlay.cpp. Colour convention = packed 0xAARRGGBB (the overlay's convention);
// the float forms take r,g,b,a in [0,1] and pack to that. Coords are 1280x720
// game-HUD space, origin top-left. See overlay.h.
static inline uint32_t hud_pack_rgba(float r, float g, float b, float a) {
    auto q = [](float f) -> uint32_t {
        int i = (int)(f * 255.0f + 0.5f);
        return (uint32_t)(i < 0 ? 0 : (i > 255 ? 255 : i));
    };
    return (q(a) << 24) | (q(r) << 16) | (q(g) << 8) | q(b);
}

// ::hud.text(x, y, str, <packed_int | r, g, b [, a]> [, scale])
//   arg5 integer  -> packed 0xAARRGGBB, optional scale at arg6.
//   arg5 float    -> r,g,b floats (args 5,6,7), optional a (arg8), scale (arg9).
// scale defaults to 2.0 (16x16 monospace glyphs).
static SQInteger hud_text_sq(HSQUIRRELVM v) {
    SQInteger top = sq_gettop(v);
    SQFloat x, y;
    const SQChar* str;
    if (top < 4 ||
        SQ_FAILED(sq_getfloat(v, 2, &x)) ||
        SQ_FAILED(sq_getfloat(v, 3, &y)) ||
        SQ_FAILED(sq_getstring(v, 4, &str))
    ) {
        return sq_throwerror(v, _SC("Expected: <x> <y> <str> <packed_int | r g b [a]> [scale]"));
    }
    uint32_t rgba;
    float scale = 2.0f;
    if (top >= 5 && sq_gettype(v, 5) == OT_INTEGER) {
        SQInteger packed = 0;
        sq_getinteger(v, 5, &packed);
        rgba = (uint32_t)packed;
        if (top >= 6) { SQFloat s; if (SQ_SUCCEEDED(sq_getfloat(v, 6, &s))) scale = (float)s; }
    } else {
        SQFloat r = 1.0f, g = 1.0f, b = 1.0f, a = 1.0f;
        if (top < 7 ||
            SQ_FAILED(sq_getfloat(v, 5, &r)) ||
            SQ_FAILED(sq_getfloat(v, 6, &g)) ||
            SQ_FAILED(sq_getfloat(v, 7, &b))
        ) {
            return sq_throwerror(v, _SC("Expected: <x> <y> <str> <r> <g> <b> [a] [scale]"));
        }
        if (top >= 8) sq_getfloat(v, 8, &a);
        if (top >= 9) { SQFloat s; if (SQ_SUCCEEDED(sq_getfloat(v, 9, &s))) scale = (float)s; }
        rgba = hud_pack_rgba((float)r, (float)g, (float)b, (float)a);
    }
    hud_text((float)x, (float)y, str, rgba, scale);
    return 0;
}

// ::hud.rect(x, y, w, h, r, g, b [, a])  — r,g,b,a floats in [0,1]; a default 1.
static SQInteger hud_rect_sq(HSQUIRRELVM v) {
    SQInteger top = sq_gettop(v);
    SQFloat x, y, w, h, r, g, b, a = 1.0f;
    if (top < 8 ||
        SQ_FAILED(sq_getfloat(v, 2, &x)) ||
        SQ_FAILED(sq_getfloat(v, 3, &y)) ||
        SQ_FAILED(sq_getfloat(v, 4, &w)) ||
        SQ_FAILED(sq_getfloat(v, 5, &h)) ||
        SQ_FAILED(sq_getfloat(v, 6, &r)) ||
        SQ_FAILED(sq_getfloat(v, 7, &g)) ||
        SQ_FAILED(sq_getfloat(v, 8, &b))
    ) {
        return sq_throwerror(v, _SC("Expected: <x> <y> <w> <h> <r> <g> <b> [a]"));
    }
    if (top >= 9) sq_getfloat(v, 9, &a);
    hud_rect((float)x, (float)y, (float)w, (float)h,
             hud_pack_rgba((float)r, (float)g, (float)b, (float)a));
    return 0;
}

// template<typename T>
// SQInteger ReceiveArray(HSQUIRRELVM v) {
//     if (sq_gettop(v) != 2 ||
//         sq_gettype(v, 2) != OT_ARRAY) {
//         return sq_throwerror(v, _SC("Expected one argument: array of MyClass instances"));
//     }

//     std::vector<T*> objects;

//     sq_push(v, 2);
//     sq_pushnull(v);
//     while (SQ_SUCCEEDED(sq_next(v, -2))) {
//         void* instance = nullptr;
//         sq_getinstanceup(v, -1, &instance, 0);
//         if (!instance) {
//             sq_pop(v, 4);
//             return sq_throwerror(v, _SC("Invalid MyClass instance in array"));
//         }
//         objects.emplace_back((T*)instance);
//         sq_pop(v, 2);
//     }
//     sq_pop(v, 1);
//     return 0;
// }


#define SQPUSH_BOOL_FUNC(val) [](HSQUIRRELVM v) -> SQInteger { sq_pushbool(v, (SQBool)(val)); return 1; }
#define SQPUSH_INT_FUNC(val) [](HSQUIRRELVM v) -> SQInteger { sq_pushinteger(v, (SQInteger)(val)); return 1; }
#define SQPUSH_FLOAT_FUNC(val) [](HSQUIRRELVM v) -> SQInteger { sq_pushfloat(v, (SQFloat)(val)); return 1; }

// gekko_bridge publishes the authoritative per-advance frame/rb/depth — the
// [nuttrace] native tags script-side trace values with these.
namespace gekko_bridge { extern int g_trace_frame; extern int g_trace_rb; extern int g_trace_depth; }
namespace actor2d_log { void watch_arm(uint32_t addr); }   // Dr0 write-watch (va.x)
namespace battle_pools { void set_va_probe(uint32_t addr); } // boostpool save/load va.x probe

extern "C" {
    dll_export int stdcall init_instance_v2(HostEnvironment* environment) {
        if (
            environment &&
            environment->get_squirrel_vm(v) &&
            environment->get_kite_api(KITE)
        ) {
            // put any important initialization stuff here,
            // like adding squirrel globals/funcs/etc.
            sq_pushroottable(v);

#if !DISABLE_ALL_LOGGING_FOR_BUILD
            // Route Squirrel print() / error() through tee_printf so output
            // appears in BOTH the debug console and the on-disk log file.
            // Without this, ::print() in .nut files goes only to the console
            // and is lost on crash.
            sq_setprintfunc(v,
                (SQPRINTFUNCTION)sq_print_tee,
                (SQPRINTFUNCTION)sq_error_tee);
#endif

            sq_setcompilererrorhandler(v, [](HSQUIRRELVM v, const SQChar* desc, const SQChar* src, SQInteger line, SQInteger col) {
#if !DISABLE_ALL_LOGGING_FOR_BUILD
                log_printf(
                    "Squirrel compiler exception: %s\n"
                    "<%d,%d> \"%s\"\n",
                    src,
                    line, col, desc
                );
#else
                mboxf("Squirrel Exception", MB_OK | MB_ICONERROR, [=](auto add_text) {
                    add_text(
                        "Squirrel compiler exception: %s\n"
                        "<%d,%d> \"%s\"\n",
                        src,
                        line, col, desc
                    );
                });
#endif
            });
            sq_newclosure(v, [](HSQUIRRELVM v) -> SQInteger {
                if (sq_gettop(v) > 0) {
                    const SQChar* error_msg;
                    if (SQ_SUCCEEDED(sq_getstring(v, 2, &error_msg))) {
#if !DISABLE_ALL_LOGGING_FOR_BUILD
                        log_printf("Squirrel runtime exception: \"%s\"\n", error_msg);
                        SQStackInfos sqstack;
                        for (
                            SQInteger i = 1;
                            SQ_SUCCEEDED(sq_stackinfos(v, i, &sqstack));
                            ++i
                        ) {
                            log_printf(
                                *sqstack.source ? " %d | %s (%s)\n" : " %d | %s\n"
                                , sqstack.line, sqstack.funcname ? sqstack.funcname : "Anonymous function", sqstack.source
                            );
                        }
#else
                        mboxf("Squirrel Exception", MB_OK | MB_ICONERROR, [=](auto add_text) {
                            add_text("Squirrel runtime exception: \"%s\"\n", error_msg);
                            SQStackInfos sqstack;
                            for (
                                SQInteger i = 1;
                                SQ_SUCCEEDED(sq_stackinfos(v, i, &sqstack));
                                ++i
                            ) {
                                add_text(
                                    *sqstack.source ? " %d | %s (%s)\n" : " %d | %s\n"
                                    , sqstack.line, sqstack.funcname ? sqstack.funcname : "Anonymous function", sqstack.source
                                );
                            }
                        });
#endif
                    }
                }
                return 0;
            }, 0);
            sq_seterrorhandler(v);

            sq_setfunc(v, _SC("print"), sq_print);
            sq_setfunc(v, _SC("fprint"), sq_fprint);

            // Rollback-safe plugins (M3): enter/leave the render_arena
            // "unsnapshotted" scope. Allocations made between enter and leave land
            // in a region the rollback NEVER rewinds, so a plugin's objects can't
            // be corrupted by a re-sim. This uses plugin_scope (BOTH the native
            // AND the Squirrel routing), so a plugin's native render side (String
            // /glyph/VB via cpp_arena) AND its Squirrel side (the Text wrapper +
            // its per-frame churn via sq_arena) all go off-snapshot and stay
            // mutually consistent. squiroll brackets plugin ctor + Update with
            // these (battle.nut _SetupModifiers); ::rollback.unsnapshotted(fn)
            // wraps them for hand-rolled render state. See render_arena.h.
            sq_setfunc(v, _SC("__collect_garbage"), [](HSQUIRRELVM v) -> SQInteger {
                sq_gc::collect(v);
                return 0;
            });
            sq_setfunc(v, _SC("__render_unsnap_enter"), [](HSQUIRRELVM) -> SQInteger {
                render_arena::plugin_scope_enter(); return 0; });
            sq_setfunc(v, _SC("__render_unsnap_leave"), [](HSQUIRRELVM) -> SQInteger {
                render_arena::plugin_scope_leave(); return 0; });

            // [nuttrace] -- .nut-side divergence tracer. ::__gekko_trace(tag, val)
            // logs the value (float bits, or int) tagged with the authoritative
            // C++ gekko frame/rb/depth, so script state can be diffed fwd-vs-
            // resim in ONE run. Gated by SQUIROLL_NUT_TRACE (off => the native
            // returns immediately, so the .nut call sites cost ~nothing).
            sq_setfunc(v, _SC("__gekko_trace"), [](HSQUIRRELVM v) -> SQInteger {
                static int on = -1;
                if (on < 0) {
                    char b[8] = {0};
                    on = (GetEnvironmentVariableA("SQUIROLL_NUT_TRACE", b, sizeof b) > 0
                          && b[0] != '0') ? 1 : 0;
                }
                if (!on) return 0;
                // Frame-window gate (the f=24 divergence) to bound the volume.
                int f = gekko_bridge::g_trace_frame;
                if (f < 18 || f > 32) return 0;
                const SQChar* tag = nullptr;
                sq_getstring(v, 2, &tag);
                // String value -> log as text (used for getstackinfos caller names);
                // otherwise float bits / int.
                if (sq_gettype(v, 3) == OT_STRING) {
                    const SQChar* sv = nullptr;
                    sq_getstring(v, 3, &sv);
                    log_printf("[nuttrace] f=%d rb=%d d=%d %s='%s'\n",
                               gekko_bridge::g_trace_frame, gekko_bridge::g_trace_rb,
                               gekko_bridge::g_trace_depth, tag ? tag : "?", sv ? sv : "?");
                    return 0;
                }
                if (sq_gettype(v, 3) == OT_INTEGER) {
                    SQInteger iv = 0; sq_getinteger(v, 3, &iv);
                    log_printf("[nuttrace] f=%d rb=%d d=%d %s=%08X\n",
                               gekko_bridge::g_trace_frame, gekko_bridge::g_trace_rb,
                               gekko_bridge::g_trace_depth, tag ? tag : "?", (uint32_t)iv);
                    return 0;
                }
                uint32_t vb = 0; SQFloat fv = 0; SQInteger iv = 0;
                if (SQ_SUCCEEDED(sq_getfloat(v, 3, &fv)))        __builtin_memcpy(&vb, &fv, 4);
                else if (SQ_SUCCEEDED(sq_getinteger(v, 3, &iv))) vb = (uint32_t)iv;
                log_printf("[nuttrace] f=%d rb=%d d=%d %s=%08X\n",
                           gekko_bridge::g_trace_frame, gekko_bridge::g_trace_rb,
                           gekko_bridge::g_trace_depth, tag ? tag : "?", vb);
                return 0;
            });

            // [nuttrace] __gekko_addr(instance) -> the instance's C++ userpointer as
            // an int. Lets .nut log the C++ address of a Sqrat-bound object (e.g.
            // the player's `va` SqVector3) so we can tell a pointer-not-restored bug
            // (address differs fwd vs resim) from a bytes-not-restored bug (same
            // address, value differs).
            sq_setfunc(v, _SC("__gekko_addr"), [](HSQUIRRELVM v) -> SQInteger {
                void* up = nullptr;
                if (SQ_FAILED(sq_getinstanceup(v, 2, &up, nullptr))) up = nullptr;
                sq_pushinteger(v, (SQInteger)(uintptr_t)up);
                return 1;
            });

            // [nuttrace] __gekko_watch_va(va_instance) -- arm a Dr0 hardware
            // write-watch on the player's va.x (the SqVector3 +0), so the C++
            // writer that sets va.x=5.0 (vs 10.0) at f=24 d=1 is named by EIP. Arms
            // ONCE, on the fast decelerating player (va.x>9.0) at f in [20,23],
            // before the f=24 divergence so the watch is live through it.
            sq_setfunc(v, _SC("__gekko_watch_va"), [](HSQUIRRELVM v) -> SQInteger {
                static bool armed = false;
                if (armed) return 0;
                int f = gekko_bridge::g_trace_frame;
                if (f < 20 || f > 23) return 0;
                void* up = nullptr;
                if (SQ_FAILED(sq_getinstanceup(v, 2, &up, nullptr)) || !up) return 0;
                float vax = *(float*)up;            // va.x at +0
                if (vax < 9.0f) return 0;
                armed = true;
                actor2d_log::watch_arm((uint32_t)(uintptr_t)up);
                battle_pools::set_va_probe((uint32_t)(uintptr_t)up);
                log_printf("[nuttrace] armed va.x Dr0 watch @ %08X (va.x=%.3f f=%d)\n",
                           (uint32_t)(uintptr_t)up, (double)vax, f);
                return 0;
            });

            sq_setfunc(v, _SC("system"),[](HSQUIRRELVM v) -> SQInteger {return 0;});
            sq_setfunc(v, _SC("mkdir"),[](HSQUIRRELVM v) -> SQInteger {
                const SQChar* path;
                if (sq_gettop(v) != 2 ||
                    SQ_FAILED(sq_getstring(v, 2, &path))
                ) {
                    return sq_throwerror(v, _SC("Invalid arguments, expected <path>"));
                }
                if(!CreateDirectory(path, NULL)) {
                    if(GetLastError() != ERROR_ALREADY_EXISTS) {
                        return sq_throwerror(v, _SC("Failed to create directory"));
                    }
                }
                sq_pushbool(v, SQTrue);
                return 1;
            });
            sq_setfunc(v, _SC("readfile"), [](HSQUIRRELVM v) -> SQInteger {
                const SQChar* path;
                if (sq_gettop(v) != 2 ||
                    SQ_FAILED(sq_getstring(v, 2, &path))
                ) {
                    return sq_throwerror(v, _SC("Invalid arguments, expected <path>"));
                }
                HANDLE hFile = CreateFile(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
                if (hFile == INVALID_HANDLE_VALUE) {
                    return sq_throwerror(v, _SC("Could not read file"));
                }

                DWORD fileSize = GetFileSize(hFile, NULL);
                if (fileSize == INVALID_FILE_SIZE) {
                    CloseHandle(hFile);
                    return sq_throwerror(v, _SC("Could not get file size"));
                }

                char *buffer = (char *)malloc(fileSize + 1);
                if (!buffer) {
                    CloseHandle(hFile);
                    return sq_throwerror(v, _SC("Memory allocation failed"));
                }

                DWORD bytesRead;
                if (!ReadFile(hFile, buffer, fileSize, &bytesRead, NULL) || bytesRead != fileSize) {
                    free(buffer);
                    CloseHandle(hFile);
                    return sq_throwerror(v, _SC("Could not read file"));
                }
                buffer[fileSize] = '\0';
                CloseHandle(hFile);

                sq_pushstring(v, buffer, fileSize);
                free(buffer);
                return 1;
            });
            sq_setfunc(v, _SC("writefile"), [](HSQUIRRELVM v) -> SQInteger {
                const SQChar* path;
                const SQChar* data;
                if (sq_gettop(v) != 3 ||
                    SQ_FAILED(sq_getstring(v, 2, &path)) ||
                    SQ_FAILED(sq_getstring(v, 3, &data))
                ) {
                    return sq_throwerror(v, _SC("Invalid arguments, expected <path> <data>"));
                }
                HANDLE hFile = CreateFile(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL);
                if (hFile == INVALID_HANDLE_VALUE) {
                    return sq_throwerror(v, _SC("Could not open file for writing"));
                }

                DWORD bytesWritten;
                DWORD dataLen = (DWORD)scstrlen(data);
                if (!WriteFile(hFile, data, dataLen, &bytesWritten, NULL) || bytesWritten != dataLen) {
                    CloseHandle(hFile);
                    return sq_throwerror(v, _SC("Could not write file"));
                }

                CloseHandle(hFile);
                sq_pushbool(v, SQTrue);
                return 1;
            });
            sq_setfunc(v, _SC("listfiles"), [](HSQUIRRELVM v) -> SQInteger {
                const SQChar* path;
                if (sq_gettop(v) != 2 ||
                    SQ_FAILED(sq_getstring(v, 2, &path))
                ) {
                    return sq_throwerror(v, _SC("Invalid arguments, expected <path>"));
                }
                try {
                    sq_newarray(v, 0);
                    for (const auto &entry : fs::directory_iterator(path)) {
                        if (fs::is_regular_file(entry.path())) {
                            std::string file = entry.path().filename().string();
                            sq_pushstring(v, file.c_str(), -1);
                            sq_arrayappend(v, -2);
                            // if (file.size() >= 4 && file.substr(file.size() - 4) == ".nut") {
                            // }
                        }
                    }
                    return 1;
                } catch (const std::exception &e) {
                    return sq_throwerror(v, e.what());
                }
            });
            sq_setfunc(v, _SC("deepcopy"), sq_deepcopy);

            // setting table setup
            sq_createtable(v, _SC("setting"), [](HSQUIRRELVM v) {
                sq_setinteger(v, _SC("version"), PLUGIN_VERSION);
                sq_setinteger(v, _SC("revision"), PLUGIN_REVISION);
                sq_setfunc(v,_SC("save"),[](HSQUIRRELVM v) -> SQInteger {
                    const char* section;
                    const char* key;
                    const char* value;
                    if (sq_gettop(v) != 4 ||
                        SQ_FAILED(sq_getstring(v, 2, &section)) ||
                        SQ_FAILED(sq_getstring(v, 3, &key)) ||
                        SQ_FAILED(sq_getstring(v, 4, &value))
                    ) {
                        return sq_throwerror(v, "Invalid arguments, expected: <section> <key> <value>");
                    }
                    set_config_string(section,key,value);
                    return 0;
                });
                sq_createtable(v, _SC("misc"), [](HSQUIRRELVM v){
                    sq_setbool(v, _SC("hide_wip"), get_hide_wip_enabled());
                    sq_setbool(v, _SC("skip_intro"), get_skip_intro_enabled()); // This isn't a function because it only runs once anyway
                    sq_setbool(v, _SC("skip_to_battle"), get_skip_to_battle_enabled());
                    sq_setbool(v, _SC("hidden_run"), hidden_run::enabled());
                });
                sq_createtable(v, _SC("network"),[](HSQUIRRELVM v){
                    sq_setfunc(v, _SC("update_consts"), update_network_constants);
                    set_network_constants(v);
                    // gekko_watch_for_fight_solo() — single-process stress
                    // session. boot.nut calls this AFTER vs.Initialize so
                    // the intro runs vanilla; the GekkoStressSession is
                    // created when battle.state hits Round_Fight.
                    sq_setfunc(v, _SC("gekko_watch_for_fight_solo"), [](HSQUIRRELVM v) -> SQInteger {
                        gekko_bridge::watch_for_fight_solo();
                        return 0;
                    });
                    // gekko_set_delays(own, opponent's) — input delay in frames for
                    // the next match, called before gekko_watch_for_fight_dual.
                    sq_setfunc(v, _SC("gekko_set_delays"), [](HSQUIRRELVM v) -> SQInteger {
                        SQInteger own, theirs;
                        if (sq_gettop(v) != 3 ||
                            SQ_FAILED(sq_getinteger(v, 2, &own)) ||
                            SQ_FAILED(sq_getinteger(v, 3, &theirs))
                        ) {
                            return sq_throwerror(v, "Invalid arguments, expected: <own:int> <opponent:int>");
                        }
                        gekko_bridge::set_delays((int)own, (int)theirs);
                        return 0;
                    });
                    // gekko_watch_for_fight_dual(local_idx) — netplay over the
                    // game's own connection. netplay_core.nut and boot.nut call
                    // this AFTER vs.Initialize; the GekkoGameSession is
                    // created when battle.state hits Round_Fight.
                    sq_setfunc(v, _SC("gekko_watch_for_fight_dual"), [](HSQUIRRELVM v) -> SQInteger {
                        SQInteger local_idx;
                        if (sq_gettop(v) != 2 ||
                            SQ_FAILED(sq_getinteger(v, 2, &local_idx)) ||
                            local_idx < 0 || local_idx > 1
                        ) {
                            return sq_throwerror(v,
                                "Invalid arguments, expected: <local_idx:int 0=host 1=client>");
                        }
                        gekko_bridge::watch_for_fight_dual((uint8_t)local_idx);
                        return 0;
                    });
                    sq_setfunc(v, _SC("gekko_shutdown"), [](HSQUIRRELVM v) -> SQInteger {
                        // [r2diag] who tears gekko down mid-match? dump the Squirrel call stack.
                        log_printf("[gekko_shutdown] called from Squirrel:\n");
                        SQStackInfos si;
                        for (SQInteger lvl = 1; lvl < 8 && SQ_SUCCEEDED(sq_stackinfos(v, lvl, &si)); ++lvl)
                            log_printf("[gekko_shutdown]   #%d %s (%s:%d)\n", (int)lvl,
                                       si.funcname ? si.funcname : "?", si.source ? si.source : "?", (int)si.line);
                        gekko_bridge::shutdown();
                        return 0;
                    });
                    sq_setfunc(v, _SC("gekko_is_active"), [](HSQUIRRELVM v) -> SQInteger {
                        sq_pushbool(v, gekko_bridge::is_active() ? SQTrue : SQFalse);
                        return 1;
                    });
                    // GekkoSessionStarted fires when both peers have
                    // completed the sync handshake. Boot.nut polls this
                    // before calling vs.Initialize so the engine's first
                    // battle frame happens under gekko ownership on both
                    // peers at the same wall-clock moment.
                    sq_setfunc(v, _SC("gekko_session_started"), [](HSQUIRRELVM v) -> SQInteger {
                        sq_pushbool(v, gekko_bridge::is_session_started() ? SQTrue : SQFalse);
                        return 1;
                    });
                });
                sq_createtable(v, _SC("frame_data"), [](HSQUIRRELVM v) {
                    sq_setfunc(v, _SC("IsFrameActive"), [](HSQUIRRELVM v) -> SQInteger {
                        void* inst;
                        if (sq_gettop(v) != 2 ||
                            SQ_FAILED(sq_getinstanceup(v, 2, &inst, nullptr))
                        ) {
                            return sq_throwerror(v, "Invalid arguments, expected: <player>");
                        }
                        sq_pushbool(v, IsFrameActive((ManbowActor2D*)inst));
                        return 1;
                    });
                    sq_setfunc(v, _SC("GetMetadata"), [](HSQUIRRELVM v)-> SQInteger {
                        void* player;
                        if (sq_gettop(v) != 2 ||
                            SQ_FAILED((sq_getinstanceup(v, 2, &player, nullptr)))
                        ) {
                            return sq_throwerror(v, "Invalid arguments, expected: <player>");
                        }
                        int16_t* metadata = GetMetadata((ManbowActor2D*)player);
                        sq_newarray(v, 0);
                        for(int i = 0; i <= 23; ++i){
                            sq_pushinteger(v, metadata[i]);
                            sq_arrayappend(v, -2);
                        }
                        return 1;
                    });
                    sq_setfunc(v, _SC("hasData"), [](HSQUIRRELVM v) -> SQInteger {
                        void* inst;
                        if (sq_gettop(v) != 2 ||
                            SQ_FAILED(sq_getinstanceup(v, 2, &inst, nullptr))
                        ) {
                            return sq_throwerror(v, "Invalid arguments, expected: <instance>");
                        }
                        sq_pushbool(v, hasData((ManbowActor2D*)inst));
                        return 1;
                    });
                    sq_setfunc(v, _SC("NewMove"), [](HSQUIRRELVM v) -> SQInteger {
                        void* inst;
                        if (sq_gettop(v) != 2 ||
                            SQ_FAILED(sq_getinstanceup(v, 2, &inst, nullptr))
                        ) {
                            return sq_throwerror(v, "Invalid arguments, expected: <instance>");
                        }
                        sq_pushbool(v, NewTake((ManbowActor2D*)inst));
                        return 1;
                    });
                });
            });

            sq_createtable(v, _SC("math"),[](HSQUIRRELVM v) {
                sq_setfunc(v,_SC("fclamp"),[](HSQUIRRELVM v) -> SQInteger {
                    SQFloat Val,minVal,maxVal;
                    if (sq_gettop(v) != 4 ||
                        SQ_FAILED(sq_getfloat(v, 2, &Val)) ||
                        SQ_FAILED(sq_getfloat(v, 3, &minVal)) ||
                        SQ_FAILED(sq_getfloat(v, 4, &maxVal))
                    ) {
                        return sq_throwerror(v, "Invalid arguments, expected: <Val> <minVal> <maxVal>");
                    }
                    SQFloat result = Val < minVal ? minVal : (Val > maxVal ? maxVal : Val);
                    sq_pushfloat(v, result);
                    return 1;
                });
                sq_setfunc(v, _SC("fmin"),[](HSQUIRRELVM v) -> SQInteger {
                    SQFloat a,b;
                    if (sq_gettop(v) != 3 ||
                        SQ_FAILED(sq_getfloat(v, 2, &a)) ||
                        SQ_FAILED(sq_getfloat(v, 3, &b))
                    ) {
                        return sq_throwerror(v, "Invalid arguments, expected: <a> <b>");
                    }
                    sq_getfloat(v, 2, &a);
                    sq_getfloat(v, 3, &b);

                    sq_pushfloat(v, a < b ? a : b);
                    return 1;
                });
                sq_setfunc(v, _SC("fmax"),[](HSQUIRRELVM v) -> SQInteger {
                    SQFloat a,b;
                    if (sq_gettop(v) != 3 ||
                        SQ_FAILED(sq_getfloat(v, 2, &a)) ||
                        SQ_FAILED(sq_getfloat(v, 3, &b))
                    ) {
                        return sq_throwerror(v, "Invalid arguments, expected: <a> <b>");
                    }
                    sq_getfloat(v, 2, &a);
                    sq_getfloat(v, 3, &b);

                    sq_pushfloat(v, a > b ? a : b);
                    return 1;
                });
                sq_setfunc(v,_SC("clamp"),[](HSQUIRRELVM v) -> SQInteger {
                    SQInteger Val,minVal,maxVal;
                    if (sq_gettop(v) != 4 ||
                        SQ_FAILED(sq_getinteger(v, 2, &Val)) ||
                        SQ_FAILED(sq_getinteger(v, 3, &minVal)) ||
                        SQ_FAILED(sq_getinteger(v, 4, &maxVal))
                    ) {
                        return sq_throwerror(v, "Invalid arguments, expected: <Val> <minVal> <maxVal>");
                    }
                    SQInteger result = Val < minVal ? minVal : (Val > maxVal ? maxVal : Val);
                    sq_pushinteger(v, result);
                    return 1;
                });
                sq_setfunc(v, _SC("min"),[](HSQUIRRELVM v) -> SQInteger {
                    SQInteger a,b;
                    if (sq_gettop(v) != 3 ||
                        SQ_FAILED(sq_getinteger(v, 2, &a)) ||
                        SQ_FAILED(sq_getinteger(v, 3, &b))
                    ) {
                        return sq_throwerror(v, "Invalid arguments, expected: <a> <b>");
                    }
                    sq_getinteger(v, 2, &a);
                    sq_getinteger(v, 3, &b);

                    sq_pushinteger(v, a < b ? a : b);
                    return 1;
                });
                sq_setfunc(v, _SC("max"),[](HSQUIRRELVM v) -> SQInteger {
                    SQInteger a,b;
                    if (sq_gettop(v) != 3 ||
                        SQ_FAILED(sq_getinteger(v, 2, &a)) ||
                        SQ_FAILED(sq_getinteger(v, 3, &b))
                    ) {
                        return sq_throwerror(v, "Invalid arguments, expected: <a> <b>");
                    }
                    sq_getinteger(v, 2, &a);
                    sq_getinteger(v, 3, &b);

                    sq_pushinteger(v, a > b ? a : b);
                    return 1;
                });
                sq_setfunc(v, _SC("rgbaToHex"), [](HSQUIRRELVM v) -> SQInteger {
                    SQFloat r, g, b, a;
                    if (sq_gettop(v) != 5 ||
                        SQ_FAILED(sq_getfloat(v, 2, &r)) ||
                        SQ_FAILED(sq_getfloat(v, 3, &g)) ||
                        SQ_FAILED(sq_getfloat(v, 4, &b)) ||
                        SQ_FAILED(sq_getfloat(v, 5, &a))
                    ) {
                        return sq_throwerror(v, _SC("Expected: <r> <g> <b> <a>"));
                    }
                    char hex[10];
                    snprintf(hex, sizeof(hex),"%02X%02X%02X%02X",
                        (int)(a * 255),(int)(r * 255), (int)(g * 255), (int)(b * 255));
                    sq_pushstring(v, hex, -1);
                    return 1;
                });
            });

            // rollback table setup
            sq_createtable(v, _SC("rollback"), [](HSQUIRRELVM v) {
				sq_setfunc(v, _SC("update_delay"), update_delay);
                sq_setfunc(v, _SC("resyncing"), SQPUSH_BOOL_FUNC(resyncing));
                sq_setfunc(v, _SC("get_buffered_frames"), SQPUSH_INT_FUNC(local_buffered_frames));
				sq_setfunc(v, _SC("start"), [](HSQUIRRELVM v) -> SQInteger {
                    rollback_start();
                    return 1;
                });
                sq_setfunc(v, _SC("stop"), [](HSQUIRRELVM v) -> SQInteger {
                    rollback_stop();
                    return 1;
                });
                sq_setfunc(v, _SC("preframe"), [](HSQUIRRELVM v) -> SQInteger {
                    rollback_preframe();
                    return 1;
                });
                sq_setfunc(v, _SC("postframe"), [](HSQUIRRELVM v) -> SQInteger {
                    rollback_postframe();
                    return 1;
                });
                sq_setfunc(v, _SC("rewind"), [](HSQUIRRELVM v) -> SQInteger {
                    SQInteger frames;
                    if (sq_gettop(v) != 2 ||
                        SQ_FAILED(sq_getinteger(v, 2, &frames))
                    ) {
                        return sq_throwerror(v, _SC("Invalid arguments, expected: <frames>"));
                    }
                    rollback_rewind(frames);
                    return 0;
                });
				sq_setfunc(v, _SC("rewindA"), [](HSQUIRRELVM v) -> SQInteger {
					SQInteger frames;
					if (sq_gettop(v) != 2 ||
						SQ_FAILED(sq_getinteger(v, 2, &frames))
					) {
						return sq_throwerror(v, _SC("SYNTAX_ERROR@::rollback.rewindA: <frames>"));
					}
					auto res = rollback_allocs(frames);
					sq_pushinteger(v,res);
					return 1;
				});
				sq_setfunc(v, _SC("getactors"), [](HSQUIRRELVM v) -> SQInteger {
						
					return 1;
				});
            });

            sq_createtable(v, _SC("punch"), [](HSQUIRRELVM v) {
                sq_setfunc(v, _SC("init_wait"), start_direct_punch_wait);
                sq_setfunc(v, _SC("init_connect"), start_direct_punch_connect);
                sq_setfunc(v, _SC("get_ip"), get_punch_ip);
                sq_setfunc(v, _SC("reset_ip"), reset_punch_ip);
                sq_setfunc(v, _SC("ip_available"), SQPUSH_BOOL_FUNC(punch_ip_updated));
                sq_setfunc(v, _SC("copy_ip_to_clipboard"), copy_punch_ip);
                sq_setfunc(v, _SC("ignore_ping"), ignore_lobby_punch_ping);
            });

            sq_createtable(v, _SC("room"), [](HSQUIRRELVM v) {
                sq_setfunc(v, _SC("host"), room_host);
                sq_setfunc(v, _SC("join"), room_join);
                sq_setfunc(v, _SC("games"), room_games);
                sq_setfunc(v, _SC("game"), room_game);
                sq_setfunc(v, _SC("state"), SQPUSH_INT_FUNC(room::state()));
                sq_setfunc(v, _SC("port"), SQPUSH_INT_FUNC(room::port()));
                sq_setfunc(v, _SC("playing"), SQPUSH_BOOL_FUNC(room::playing()));
                sq_setfunc(v, _SC("relayed"), SQPUSH_BOOL_FUNC(room::relayed()));
                sq_setfunc(v, _SC("browse_failed"), SQPUSH_BOOL_FUNC(room::browse_failed()));
                sq_setfunc(v, _SC("close"), [](HSQUIRRELVM v) -> SQInteger { room::close(); return 0; });
                sq_setfunc(v, _SC("set_playing"), [](HSQUIRRELVM v) -> SQInteger { room::set_playing(); return 0; });
                sq_setfunc(v, _SC("set_port"), [](HSQUIRRELVM v) -> SQInteger {
                    SQInteger port;
                    if (sq_gettop(v) == 2 && SQ_SUCCEEDED(sq_getinteger(v, 2, &port))) room::set_port((uint16_t)port);
                    return 0;
                });
                sq_setfunc(v, _SC("browse"), [](HSQUIRRELVM v) -> SQInteger { room::browse(); return 0; });
                sq_setfunc(v, _SC("stop_browsing"), [](HSQUIRRELVM v) -> SQInteger { room::stop_browsing(); return 0; });
                sq_setfunc(v, _SC("code"), [](HSQUIRRELVM v) -> SQInteger {
                    sq_pushstring(v, room::code().c_str(), -1);
                    return 1;
                });
                sq_setfunc(v, _SC("error"), [](HSQUIRRELVM v) -> SQInteger {
                    sq_pushstring(v, room::error(), -1);
                    return 1;
                });
            });

            // debug table setup
            sq_createtable(v, _SC("debug"), [](HSQUIRRELVM v) {
                sq_setfunc(v, _SC("print_value"), sq_print_value);
                sq_setfunc(v, _SC("fprint_value"), sq_fprint_value);
                sq_setfunc(v, _SC("dev"), SQPUSH_BOOL_FUNC(get_dev_mode_enabled()));
                sq_setfunc(v, _SC("hash"), [](HSQUIRRELVM v) -> SQInteger {
                    if (sq_gettop(v) != 2)
                        return sq_throwerror(v, _SC("Invalid arguments, expected: <object>"));

                    SQHash h = sq_gethash(v, 2);
                    sq_pushinteger(v, (SQInteger)h);
                    return 1;
                });
                sq_setfunc(v, _SC("test"), [](HSQUIRRELVM v) -> SQInteger {
                    void* player;
                    if (sq_gettop(v) != 2 ||
                        SQ_FAILED(sq_getinstanceup(v, 2, &player, nullptr))
                    ) {
                        return sq_throwerror(v, "Invalid arguments, expected: <player>");
                    }
                    debug((ManbowActor2D*)player);
                    return 0;
                });
            });

            // modifications to the manbow table
            sq_edit(v, _SC("manbow"), [](HSQUIRRELVM v) {
                HSQOBJECT CompileFile;

                sq_pushstring(v, _SC("CompileFile"), -1);
                sq_get(v, -2);
                sq_getstackobj(v, -1, &CompileFile);
                sq_pop(v, 1);

                sq_pushstring(v, _SC("orig_compilefile"), -1);
                sq_pushobject(v, CompileFile);
                sq_rawset(v, -3);

                sq_pushstring(v, _SC("CompileFile"), -1);
                sq_newclosure(v, [](HSQUIRRELVM v) -> SQInteger {
                    const SQChar* file;
                    HSQOBJECT root;

                    if (SQ_FAILED(sq_getstring(v, 2, &file))) return sq_throwerror(v, _SC("Invalid file path"));
                    if (SQ_FAILED(sq_getstackobj(v, 3, &root))) return sq_throwerror(v, _SC("Invalid root object"));
                    if (GetEnvironmentVariableA("SQUIROLL_NUT_TRACE", nullptr, 0))
                        log_printf("[cf] %s\n", file);   // TEMP: trace every CompileFile

                    if (EmbedData embed = get_embed_data(file)) {
                        // log_printf("found %s in buffer,compiling...\n",file);
                        if (SQ_SUCCEEDED(sq_compilebuffer(v, (const SQChar *)embed.data,embed.length, file, SQTrue))) {
                            sq_pushobject(v, root);
                            sq_call(v, 1, SQFalse, SQTrue);
                            goto apply_patches;
                        }
                    }

                    HSQOBJECT manbow;
                    sq_pushroottable(v);
                    sq_pushstring(v, _SC("manbow"), -1);
                    sq_get(v, -2);
                    sq_getstackobj(v, -1, &manbow);
                    sq_pushstring(v, _SC("orig_compilefile"), -1);
                    if (SQ_FAILED(sq_get(v, -2))) return sq_throwerror(v, _SC("orig_func not found"));

                    sq_pushobject(v, manbow);
                    sq_pushstring(v, file, -1);
                    sq_pushobject(v, root);
                    if (SQ_FAILED(sq_call(v, 3, SQFalse, SQTrue))) return sq_throwerror(v, _SC("call failed"));

                    apply_patches:
                        sq_pushroottable(v);
                        sq_pushstring(v, _SC("plugin"), -1);
                        sq_get(v, -2);
                        sq_pushstring(v, _SC("patches"), -1);
                        sq_get(v, -2);
                        sq_pushstring(v, file, -1);
                        if (SQ_SUCCEEDED(sq_get(v, -2))) {
                            log_printf("found patch for %s,applying...\n",file);
                            sq_pushobject(v, root);
                            if (SQ_FAILED(sq_call(v, 1, SQFalse, SQTrue)))return sq_throwerror(v, _SC("failed to apply patch"));
                        }

                    return 0;

                }, 0);
                sq_rawset(v, -3);

                sq_setfunc(v, _SC("SetClipboardString"), copy_to_clipboard);
            });

            // custom lobby table
            sq_createtable(v, _SC("lobby"), [](HSQUIRRELVM v) {
                sq_setfunc(v, _SC("user_count"), SQPUSH_INT_FUNC(users_in_room));
                sq_setfunc(v, _SC("inc_user_count"), inc_users_in_room);
                sq_setfunc(v, _SC("dec_user_count"), dec_users_in_room);
            });

            // discord rich presence

#if ENABLE_DISCORD_INTEGRATION
#define DISCORD_RPC_FUNC(field) \
[](HSQUIRRELVM v) -> SQInteger { \
    const SQChar* str; \
    if (sq_gettop(v) != 2 || SQ_FAILED(sq_getstring(v, 2, &str))) { \
        return sq_throwerror(v, "Invalid arguments, expected: <string>"); \
    } \
    MACRO_CAT(discord_rpc_set_,field)(str); \
    return 0; \
}
#else
#define DISCORD_RPC_FUNC(field) sq_dummy
#endif

            #define RPC_FIELD(field) \
                sq_setfunc(v, _SC("rpc_set_" MACRO_STR(field)), DISCORD_RPC_FUNC(field));

            sq_createtable(v, _SC("discord"), [](HSQUIRRELVM v) {
                RPC_FIELDS
                sq_setfunc(v, _SC("rpc_commit_details_and_state"),
#if ENABLE_DISCORD_INTEGRATION
                    [](HSQUIRRELVM v) -> SQInteger {
                        const SQChar* details;
                        const SQChar* state;
                        if (sq_gettop(v) != 3 || SQ_FAILED(sq_getstring(v, 2, &details)) || SQ_FAILED(sq_getstring(v, 3, &state))) {
                            return sq_throwerror(v, "Invalid arguments, expected: <string> <string>");
                        }
                        discord_rpc_set_details(details);
                        discord_rpc_set_state(state);
                        discord_rpc_commit();
                        return 0;
                    }
#else
                    sq_dummy
#endif
                );
                sq_setfunc(v, _SC("rpc_commit"),
#if ENABLE_DISCORD_INTEGRATION
                    [](HSQUIRRELVM v) -> SQInteger {
                        discord_rpc_commit();
                        return 0;
                    }
#else
                    sq_dummy
#endif
                );
                sq_setbool(v, _SC("enabled"), get_discord_enabled());
            });
            #undef RPC_FIELD

            // custom render overlays
            sq_createtable(v, _SC("overlay"), [](HSQUIRRELVM v) {
                sq_setbool(v, _SC("enabled"), get_hitbox_vis_enabled());
                sq_setfunc(v, _SC("set_hitboxes"), [](HSQUIRRELVM v) -> SQInteger {
                    void* inst;
                    SQInteger p1_flags;
                    SQInteger p2_flags;
                    if (sq_gettop(v) != 4 ||
                        SQ_FAILED(sq_getinstanceup(v, 2, &inst, nullptr)) ||
                        SQ_FAILED(sq_getinteger(v, 3, &p1_flags)) ||
                        SQ_FAILED(sq_getinteger(v, 4, &p2_flags))
                    ) {
                        return sq_throwerror(v, "Invalid arguments, expected: <instance> <integer> <integer>");
                    }
                    overlay_set_hitboxes((ManbowActor2DGroup*)inst, p1_flags, p2_flags);
                    return 0;
                });
                sq_setfunc(v, _SC("clear"), [](HSQUIRRELVM v) -> SQInteger {
                    overlay_clear();
                    return 0;
                });
            });
            overlay_init();

            // [#30 native HUD] Immediate-mode, rollback-safe plugin HUD. Renders
            // through squiroll's OWN D3D (overlay.cpp), never th155's
            // String/DrawCommandSlot render path -> nothing for a rollback to
            // rewind. The plugin calls ::hud.clear() at the top of its Update and
            // re-emits every frame (forward-only immediate mode).
            //   ::hud.clear()
            //   ::hud.text(x, y, str, r, g, b [, a] [, scale])  (or packed int)
            //   ::hud.rect(x, y, w, h, r, g, b [, a])
            // Colours: floats [0,1] (packed native as 0xAARRGGBB). Coords:
            // 1280x720 game-HUD space, origin top-left.
            // [plugins] ::__squiroll_env(name) -> string | null. Lets the Squirrel
            // side read per-instance SQUIROLL_* launch overrides (used by the
            // plugin-config override in plugin/core/cfg.nut) without adding a
            // config.cpp getter per key.
            // [plugins] ::__gekko_skip_key early binding (before scripts load) so
            // ::plugin.ExemptKey works at plugin load time.
            gekko_bridge::register_skip_key_native(v);

            sq_setfunc(v, _SC("__squiroll_env"), [](HSQUIRRELVM v) -> SQInteger {
                const SQChar* name = nullptr;
                if (sq_gettop(v) < 2 || SQ_FAILED(sq_getstring(v, 2, &name)) || !name)
                    return sq_throwerror(v, _SC("__squiroll_env: expected <string>"));
                char buf[512];
                DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
                if (n == 0 || n >= sizeof(buf)) { sq_pushnull(v); return 1; }
                sq_pushstring(v, buf, (SQInteger)n);
                return 1;
            });

            sq_createtable(v, _SC("hud"), [](HSQUIRRELVM v) {
                sq_setfunc(v, _SC("clear"), [](HSQUIRRELVM v) -> SQInteger {
                    hud_clear();
                    return 0;
                });
                sq_setfunc(v, _SC("text"), hud_text_sq);
                sq_setfunc(v, _SC("rect"), hud_rect_sq);
            });

            // [#30] Create the squiroll-owned plugin HUD DrawCommandSlot. Sim
            // thread, VM up, pre-arm -> the slot + its signal land in
            // render_arena. Idempotent + self-guarded; also retried from
            // update_frame() in case ::graphics.slot isn't up yet here.
            render_slot::init();

            //this changes the item array in the config menu :)
            //yes i know it's beautiful you don't have to tell me
            // sq_edit(v, _SC("menu"), [](HSQUIRRELVM v) {
            //     sq_edit(v, _SC("config"), [](HSQUIRRELVM v) {
            //         sq_edit(v, _SC("item"), [](HSQUIRRELVM v) {
            //             sq_pushstring(v, _SC("misc"), -1);
            //             if (SQ_SUCCEEDED(sq_arrayappend(v, -2))) {
            //                 log_printf("Succesfully added to array\n");
            //             }
            //         });
            //     });
            // });

            sq_pop(v, 1);
            return 1;
        }
        return -1;
    }

    dll_export int stdcall release_instance() {
        overlay_destroy();
        config_watcher_stop();
        return 1;
    }

    dll_export int stdcall update_frame() {
        // [#30] Ensure the plugin HUD slot exists (sim thread). No-ops after the
        // first success; retries each frame until ::graphics.slot is up.
        render_slot::init();

        /*
        sq_pushroottable(v);

        //saving ::network.IsPlaying to a variable
        sq_edit(v, _SC("network"), [](HSQUIRRELVM v) {
            SQBool is_playing_sq;
            if (sq_readbool(v, _SC("IsPlaying"), &is_playing_sq)) {
                isplaying = is_playing_sq;
            }
        });

        sq_pop(v, 1);
        */

#if ALLOCATION_PATCH_TYPE != PATCH_NO_ALLOCS
        update_allocs();
#endif

        config_watcher_check();

        return 1;
    }

    dll_export int stdcall render_preproc() {
        return 0;
    }

    dll_export int stdcall render(int, int) {
        overlay_draw();
        return 0;
    }
}
