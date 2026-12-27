#include <windows.h>

#include "hidden_run.h"
#include "log.h"
#include "patch_utils.h"
#include "util.h"

namespace hidden_run {

namespace {

constexpr int OFFSCREEN = -20000;

HWND WINAPI create_window(DWORD ex_style, LPCSTR class_name, LPCSTR title, DWORD style,
                          int, int, int width, int height,
                          HWND parent, HMENU menu, HINSTANCE instance, LPVOID param) {
    return CreateWindowExA(ex_style | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, class_name, title,
                           style & ~WS_VISIBLE, OFFSCREEN, OFFSCREEN, width, height,
                           parent, menu, instance, param);
}

BOOL WINAPI show_window(HWND hwnd, int cmd) {
    return ShowWindow(hwnd, cmd == SW_HIDE ? SW_HIDE : SW_SHOWNOACTIVATE);
}

} // namespace

bool enabled() {
    static const bool on = [] {
        char b[4] = {};
        return GetEnvironmentVariableA("SQUIROLL_HIDDEN", b, sizeof(b)) > 0 && b[0] != '0';
    }();
    return on;
}

void install() {
    if (!enabled()) return;
    hotpatch_import(0x388470_R, create_window);
    hotpatch_import(0x388460_R, show_window);
    log_printf("[hidden] window kept off-screen, sound and Discord off\n");
}

} // namespace hidden_run
