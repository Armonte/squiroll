#include <windows.h>
#include <d3d11.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#include <safetyhook.hpp>

#include "ui_test.h"
#include "log.h"
#include "patch_utils.h"
#include "util.h"

namespace ui_test {

namespace {

constexpr int PRESS_FRAMES = 4;
constexpr int GAP_FRAMES = 8;

char folder[MAX_PATH] = {};
std::string pending;      // commands read and not yet done
long read_to = 0;
int key = 0, hold = 0, gap = 0;
char shot[64] = {};

SafetyHookInline poll_detour{};
typedef HRESULT stdcall present_t(IDXGISwapChain*, UINT, UINT);
present_t* present_orig = nullptr;

void read_commands() {
    char path[MAX_PATH + 16];
    snprintf(path, sizeof(path), "%s\\cmd.txt", folder);
    FILE* f = fopen(path, "rb");
    if (!f) return;
    char text[512];
    fseek(f, read_to, SEEK_SET);
    size_t n = fread(text, 1, sizeof(text), f);
    fclose(f);
    read_to += (long)n;
    pending.append(text, n);
}

// One step per frame: the next command starts when the last one is over.
void step() {
    if (hold > 0) { if (--hold == 0) gap = GAP_FRAMES; return; }
    if (gap > 0) { --gap; return; }
    if (shot[0]) return;
    read_commands();
    size_t end = pending.find('\n');
    if (end == std::string::npos) return;
    std::string line = pending.substr(0, end);
    pending.erase(0, end + 1);
    while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
    if (line.rfind("key ", 0) == 0) {
        int code = atoi(line.c_str() + 4);
        if (code > 0 && code < 256) { key = code; hold = PRESS_FRAMES; }
        if (code == 28) PostMessageA(*(HWND*)0x4DAD0C_R, WM_CHAR, VK_RETURN, 1);
        if (code == 1) PostMessageA(*(HWND*)0x4DAD0C_R, WM_CHAR, VK_ESCAPE, 1);
    } else if (line.rfind("hold ", 0) == 0) {
        int code = 0, frames = 0;
        if (sscanf(line.c_str() + 5, "%d %d", &code, &frames) == 2 && code > 0 && code < 256) { key = code; hold = frames; }
    } else if (line.rfind("wait ", 0) == 0) {
        gap = atoi(line.c_str() + 5);
    } else if (line.rfind("type ", 0) == 0) {
        // The text box reads window messages, not the key state.
        for (size_t i = 5; i < line.size(); ++i) PostMessageA(*(HWND*)0x4DAD0C_R, WM_CHAR, (unsigned char)line[i], 1);
        gap = GAP_FRAMES;
    } else if (line.rfind("shot ", 0) == 0) {
        snprintf(shot, sizeof(shot), "%s", line.c_str() + 5);
    }
    log_printf("[ui] %s\n", line.c_str());
}

void poll_hook() {
    poll_detour.call();
    step();
    if (hold > 0) ((uint8_t*)0x4DAF00_R)[key] = 0x80;
}

bool save_picture(IDXGISwapChain* chain, const char* path) {
    ID3D11Texture2D *back = nullptr, *copy = nullptr;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    bool ok = false;
    if (SUCCEEDED(chain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)&back))) {
        back->GetDevice(&dev);
        dev->GetImmediateContext(&ctx);
        D3D11_TEXTURE2D_DESC d;
        back->GetDesc(&d);
        bool bgra = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
        bool rgba = d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = 0;
        d.MiscFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        D3D11_MAPPED_SUBRESOURCE m;
        if ((bgra || rgba) && d.SampleDesc.Count == 1 && SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &copy))) {
            ctx->CopyResource(copy, back);
            if (SUCCEEDED(ctx->Map(copy, 0, D3D11_MAP_READ, 0, &m))) {
                if (FILE* f = fopen(path, "wb")) {
                    BITMAPFILEHEADER fh = {};
                    BITMAPINFOHEADER ih = {};
                    fh.bfType = 0x4D42;
                    fh.bfOffBits = sizeof(fh) + sizeof(ih);
                    fh.bfSize = fh.bfOffBits + d.Width * d.Height * 4;
                    ih.biSize = sizeof(ih);
                    ih.biWidth = (LONG)d.Width;
                    ih.biHeight = -(LONG)d.Height;
                    ih.biPlanes = 1;
                    ih.biBitCount = 32;
                    fwrite(&fh, sizeof(fh), 1, f);
                    fwrite(&ih, sizeof(ih), 1, f);
                    std::string row(d.Width * 4, '\0');
                    for (UINT y = 0; y < d.Height; ++y) {
                        memcpy(&row[0], (const char*)m.pData + y * m.RowPitch, row.size());
                        if (rgba) for (size_t x = 0; x < row.size(); x += 4) std::swap(row[x], row[x + 2]);
                        fwrite(row.data(), 1, row.size(), f);
                    }
                    ok = fclose(f) == 0;
                }
                ctx->Unmap(copy, 0);
            }
        } else log_printf("[ui] picture format %d samples %u not supported\n", (int)d.Format, d.SampleDesc.Count);
    }
    if (copy) copy->Release();
    if (ctx) ctx->Release();
    if (dev) dev->Release();
    if (back) back->Release();
    return ok;
}

HRESULT stdcall present_hook(IDXGISwapChain* chain, UINT interval, UINT flags) {
    if (shot[0]) {
        char path[MAX_PATH + 80];
        snprintf(path, sizeof(path), "%s\\%s.bmp", folder, shot);
        log_printf("[ui] picture %s %s\n", shot, save_picture(chain, path) ? "saved" : "FAILED");
        shot[0] = '\0';
    }
    return present_orig(chain, interval, flags);
}

// The swap chain exists by the first keyboard poll.
void first_poll() {
    if (present_orig) return;
    IDXGISwapChain* chain = *(IDXGISwapChain**)0x4DAEA0_R;
    if (!chain) return;
    void** slot = *(void***)chain + 8;   // IDXGISwapChain::Present
    DWORD old;
    if (!VirtualProtect(slot, sizeof(*slot), PAGE_READWRITE, &old)) return;
    present_orig = (present_t*)*slot;
    *slot = (void*)present_hook;
    VirtualProtect(slot, sizeof(*slot), old, &old);
}

void poll_entry() {
    first_poll();
    poll_hook();
}

} // namespace

void install() {
    if (!GetEnvironmentVariableA("SQUIROLL_UI_TEST", folder, sizeof(folder))) return;
    poll_detour = safetyhook::create_inline((void*)0x3B850_R, (void*)poll_entry);
    log_printf("[ui] test steps from %s: %s\n", folder, poll_detour ? "ready" : "hook FAILED");
}

} // namespace ui_test
