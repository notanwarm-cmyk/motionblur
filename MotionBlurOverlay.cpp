// =====================================================================
//  MotionBlurOverlay.cpp  -  Motion Blur + Frame Generation for Windows 10 (2004+)
//
//  Pipeline:
//   1) DXGI Desktop Duplication captures the screen (GPU only).
//   2) The mouse cursor is drawn into every captured frame.
//   3) FRAME GENERATION (optional): block-matching motion estimation on a
//      1/4-resolution luma image, then motion-compensated interpolation to
//      create in-between frames.  The multiplier is auto-fitted to the refresh
//      rate (e.g. 30 fps source on a 60 Hz screen -> x2, 20 fps -> x3),
//      capped by the multiplier you choose (up to x16).
//   4) MOTION BLUR: out = lerp(current, previous, strength), only inside the
//      active window + cursor path (or the whole screen).
//   5) Result is shown in a click-through topmost overlay that is excluded
//      from capture (WDA_EXCLUDEFROMCAPTURE).
//
//  Build (x64 Native Tools Command Prompt for VS):
//      cl /nologo /O2 /EHsc /std:c++17 MotionBlurOverlay.cpp /link /SUBSYSTEM:WINDOWS
//
//  Hotkey: Ctrl+Alt+M = toggle on/off.  Tray icon: double-click = settings.
// =====================================================================
#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shellapi.h>
#include <commctrl.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <dwmapi.h>
#include <commdlg.h>
#include <setupapi.h>
#include <hidsdi.h>
#include <hidpi.h>
#include <string>
#include <algorithm>
#include <wrl/client.h>
#include <atomic>
#include <thread>
#include <vector>
#include <cstdint>
#include <cstring>
#include <cwchar>
#include <cmath>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "comdlg32.lib")
#pragma comment(lib, "hid.lib")
#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "comctl32.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(linker, "/manifestdependency:\"type='win32' name='Microsoft.Windows.Common-Controls' version='6.0.0.0' processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")

using Microsoft::WRL::ComPtr;

#ifndef WDA_EXCLUDEFROMCAPTURE
#define WDA_EXCLUDEFROMCAPTURE 0x00000011
#endif

// ------------------------------------------------------------------ settings
struct Settings {
    std::atomic<int>  strength{60};    // 0..95  (% of the previous frame kept)
    std::atomic<int>  quality{1};      // 0 = fast, 1 = high
    std::atomic<int>  rate{1};         // present interval when frame-gen is off
    std::atomic<int>  fgMul{1};        // 1 = frame generation OFF, 2..16 = max multiplier
    std::atomic<int>  blurMode{0};     // 0 = motion vectors (instant, no lag), 1 = accumulation (ghost trails)
    std::atomic<bool> enabled{true};
    std::atomic<bool> autoPause{false};
    std::atomic<bool> focusOnly{true};
};
static Settings g;
static std::atomic<bool> g_quit{false};
static HINSTANCE g_inst;
static HWND g_main;
static wchar_t g_ini[MAX_PATH];

static void LoadCfg() {
    wchar_t d[MAX_PATH] = {};
    GetEnvironmentVariableW(L"APPDATA", d, MAX_PATH);
    swprintf(g_ini, MAX_PATH, L"%ls\\MotionBlurOverlay.ini", d);
    g.strength  = GetPrivateProfileIntW(L"mb", L"strength", 60, g_ini);
    g.quality   = GetPrivateProfileIntW(L"mb", L"quality", 1, g_ini);
    g.rate      = GetPrivateProfileIntW(L"mb", L"rate", 1, g_ini);
    g.fgMul     = GetPrivateProfileIntW(L"mb", L"fgmul", 1, g_ini);
    g.blurMode  = GetPrivateProfileIntW(L"mb", L"blurmode", 0, g_ini);
    if (g.blurMode < 0 || g.blurMode > 1) g.blurMode = 0;
    g.enabled   = GetPrivateProfileIntW(L"mb", L"enabled", 1, g_ini) != 0;
    g.autoPause = GetPrivateProfileIntW(L"mb", L"autopause", 0, g_ini) != 0;
    g.focusOnly = GetPrivateProfileIntW(L"mb", L"focusonly", 1, g_ini) != 0;
    if (g.strength < 0) g.strength = 0;
    if (g.strength > 95) g.strength = 95;
    if (g.quality < 0 || g.quality > 1) g.quality = 1;
    if (g.rate < 1 || g.rate > 3) g.rate = 1;
    if (g.fgMul < 1) g.fgMul = 1;
    if (g.fgMul > 16) g.fgMul = 16;
}
static void SaveCfg() {
    wchar_t b[16];
    auto w = [&](const wchar_t* k, int v) { swprintf(b, 16, L"%d", v); WritePrivateProfileStringW(L"mb", k, b, g_ini); };
    w(L"strength", g.strength.load()); w(L"quality", g.quality.load()); w(L"rate", g.rate.load());
    w(L"fgmul", g.fgMul.load()); w(L"blurmode", g.blurMode.load()); w(L"enabled", g.enabled.load() ? 1 : 0);
    w(L"autopause", g.autoPause.load() ? 1 : 0); w(L"focusonly", g.focusOnly.load() ? 1 : 0);
}

// --------------------------------------------------------------- autostart
static const wchar_t* RUNKEY = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
static bool GetAuto() {
    HKEY k; bool r = false;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUNKEY, 0, KEY_READ, &k) == ERROR_SUCCESS) {
        r = RegQueryValueExW(k, L"MotionBlurOverlay", nullptr, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
        RegCloseKey(k);
    }
    return r;
}
static void SetAuto(bool on) {
    HKEY k;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, RUNKEY, 0, KEY_WRITE, &k) != ERROR_SUCCESS) return;
    if (on) {
        wchar_t p[MAX_PATH], q[MAX_PATH + 4];
        GetModuleFileNameW(nullptr, p, MAX_PATH);
        swprintf(q, MAX_PATH + 4, L"\"%ls\"", p);
        RegSetValueExW(k, L"MotionBlurOverlay", 0, REG_SZ, (const BYTE*)q, (DWORD)((wcslen(q) + 1) * sizeof(wchar_t)));
    } else {
        RegDeleteValueW(k, L"MotionBlurOverlay");
    }
    RegCloseKey(k);
}

// ----------------------------------------------------------------- shaders
static const char* HLSL = R"(
cbuffer CB : register(b0) { float strength; float3 pad; int4 rA; int4 rB; };
cbuffer CB1 : register(b1) {
    float tt; int radius; int stride; int nsamp;
    int4 mask;
    float2 invSize; float2 invBlk;
    int2 lowSize; float shutter; int pad1;
};
Texture2D t0 : register(t0);
Texture2D t1 : register(t1);
Texture2D t2 : register(t2);
SamplerState smp : register(s0);   // point
SamplerState lin : register(s1);   // bilinear

struct VO { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VO VS(uint id : SV_VertexID) {
    VO o;
    float2 uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
    o.uv = uv;
    return o;
}

// ---- motion blur: t0 = previous accumulated, t1 = current
struct PO { float4 bb : SV_Target0; float4 acc : SV_Target1; };
PO PSBlend(VO i) {
    int3 p = int3((int2)i.pos.xy, 0);
    float3 prev = t0.Load(p).rgb;
    float3 cur  = t1.Load(p).rgb;
    bool inA = p.x >= rA.x && p.x < rA.z && p.y >= rA.y && p.y < rA.w;
    bool inB = p.x >= rB.x && p.x < rB.z && p.y >= rB.y && p.y < rB.w;
    float3 r = lerp(cur, prev, (inA || inB) ? strength : 0.0);
    PO o; o.bb = float4(r, 1); o.acc = float4(r, 1); return o;
}

// ---- cursor sprite
float4 PSCursor(VO i) : SV_Target { float4 c = t1.Sample(smp, i.uv); c.a *= tt; return c; }

// ---- motion-vector blur: samples the CURRENT frame (t1) along the motion vector (t2).
// No temporal lag: the image is never delayed, only smeared behind the motion.
float4 PSMBlur(VO i) : SV_Target {
    int2 p = (int2)i.pos.xy;
    float3 c0 = t1.Load(int3(p, 0)).rgb;
    if (p.x < mask.x || p.x >= mask.z || p.y < mask.y || p.y >= mask.w) return float4(c0, 1);
    float4 m = t2.SampleLevel(lin, i.pos.xy * invBlk, 0);
    float rel = saturate((0.14 - m.z) / 0.06);
    float2 v = m.xy * 4.0 * rel * shutter;               // blur vector in pixels
    if (dot(v, v) < 0.5) return float4(c0, 1);
    float2 uv = i.pos.xy * invSize;
    float3 s = float3(0, 0, 0);
    [loop] for (int k = 0; k < nsamp; ++k) {
        float u = (float)k / (float)(nsamp - 1);
        s += t1.SampleLevel(lin, uv - v * invSize * u, 0).rgb;
    }
    return float4(s / (float)nsamp, 1);
}

// ---- 1/4 resolution luma of a full-res frame (t1)
float PSLuma(VO i) : SV_Target {
    int2 b = (int2)i.pos.xy * 4;
    float s = 0;
    [unroll] for (int y = 0; y < 4; ++y)
    [unroll] for (int x = 0; x < 4; ++x)
        s += dot(t1.Load(int3(b + int2(x, y), 0)).rgb, float3(0.299, 0.587, 0.114));
    return s / 16.0;
}

// ---- block matching: t0 = previous luma, t1 = current luma. one output pixel per 8x8 block
float4 PSME(VO i) : SV_Target {
    int2 o = (int2)i.pos.xy * 8;
    int2 mx = lowSize - int2(1, 1);
    float bestC = 1e9; float bestM = 1.0; int2 bestD = int2(0, 0);
    [loop] for (int dy = -radius; dy <= radius; ++dy) {
        [loop] for (int dx = -radius; dx <= radius; ++dx) {
            float s = 0; float cnt = 0;
            [loop] for (int y = 0; y < 8; y += stride) {
                [loop] for (int x = 0; x < 8; x += stride) {
                    int2 q = o + int2(x, y);
                    if (q.x > mx.x || q.y > mx.y) continue;
                    float c = t1.Load(int3(q, 0)).r;
                    float p = t0.Load(int3(clamp(q + int2(dx, dy), int2(0, 0), mx), 0)).r;
                    s += abs(c - p); cnt += 1.0;
                }
            }
            float mad = (cnt > 0.0) ? s / cnt : 1.0;
            float cost = mad + 0.0015 * (abs(dx) + abs(dy));
            if (cost < bestC) { bestC = cost; bestM = mad; bestD = int2(dx, dy); }
        }
    }
    return float4(bestD.x, bestD.y, bestM, 0);
}

// ---- motion-compensated interpolation: t0 = prev frame, t1 = cur frame, t2 = motion vectors
float4 PSInterp(VO i) : SV_Target {
    int2 p = (int2)i.pos.xy;
    if (p.x < mask.x || p.x >= mask.z || p.y < mask.y || p.y >= mask.w) return t1.Load(int3(p, 0));
    float2 uv = i.pos.xy * invSize;
    float4 m = t2.SampleLevel(lin, i.pos.xy * invBlk, 0);
    float rel = saturate((0.14 - m.z) / 0.06);                 // 1 = reliable vector
    float2 o = m.xy * 4.0 * invSize * rel;                     // low-res -> full-res uv offset
    float3 a = t0.SampleLevel(lin, uv + o * tt, 0).rgb;
    float3 b = t1.SampleLevel(lin, uv - o * (1.0 - tt), 0).rgb;
    float3 r = lerp(a, b, tt);
    float3 nearc = (tt < 0.5) ? t0.Load(int3(p, 0)).rgb : t1.Load(int3(p, 0)).rgb;
    r = lerp(nearc, r, rel);                                   // unreliable -> no ghosting
    return float4(r, 1);
}
)";

struct CB1Data {
    float tt; int radius; int stride; int nsamp;
    int mask[4];
    float invSize[2]; float invBlk[2];
    int lowSize[2]; float shutter; int pad1;
};

struct Tex {
    ComPtr<ID3D11Texture2D> tex;
    ComPtr<ID3D11ShaderResourceView> srv;
    ComPtr<ID3D11RenderTargetView> rtv;
};
static void MakeTex(ID3D11Device* d, UINT w, UINT h, DXGI_FORMAT f, Tex& t) {
    t = Tex();
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1; td.Format = f;
    td.SampleDesc.Count = 1; td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    d->CreateTexture2D(&td, nullptr, &t.tex);
    if (!t.tex) return;
    d->CreateShaderResourceView(t.tex.Get(), nullptr, &t.srv);
    d->CreateRenderTargetView(t.tex.Get(), nullptr, &t.rtv);
}

// Convert the DXGI pointer shape into a BGRA bitmap
static bool BuildCursor(const DXGI_OUTDUPL_POINTER_SHAPE_INFO& si, const std::vector<BYTE>& b,
                        std::vector<uint32_t>& px, UINT& w, UINT& h) {
    w = si.Width;
    if (si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME) {
        h = si.Height / 2;
        if (!w || !h || b.size() < (size_t)si.Pitch * h * 2) return false;
        px.assign((size_t)w * h, 0);
        for (UINT y = 0; y < h; ++y)
            for (UINT x = 0; x < w; ++x) {
                BYTE bit = (BYTE)(0x80 >> (x & 7));
                bool a = (b[(size_t)y * si.Pitch + x / 8] & bit) != 0;
                bool o = (b[(size_t)(y + h) * si.Pitch + x / 8] & bit) != 0;
                px[(size_t)y * w + x] = !a ? (o ? 0xFFFFFFFFu : 0xFF000000u) : (o ? 0xFFFFFFFFu : 0u);
            }
    } else {
        h = si.Height;
        if (!w || !h || b.size() < (size_t)si.Pitch * h) return false;
        px.resize((size_t)w * h);
        for (UINT y = 0; y < h; ++y) memcpy(&px[(size_t)y * w], &b[(size_t)y * si.Pitch], (size_t)w * 4);
        if (si.Type == DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR)
            for (auto& p : px) p = (p >> 24) ? 0u : (p | 0xFF000000u);
    }
    return true;
}

// ------------------------------------------------------------ overlay window
static LRESULT CALLBACK OverlayProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    if (m == WM_NCHITTEST) return HTTRANSPARENT;
    if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
    return DefWindowProcW(h, m, w, l);
}

// a[] = {left, top, right, bottom} (monitor-relative) of the area to process:
// the active window, or the whole screen when the desktop itself is active.
static void UpdateFocusRect(const RECT& mon, int a[4]) {
    HWND fg = GetForegroundWindow();
    if (!fg) return;
    wchar_t cls[64] = {};
    GetClassNameW(fg, cls, 64);
    if (!wcscmp(cls, L"Shell_TrayWnd") || !wcscmp(cls, L"TopLevelWindowForOverflowXamlIsland") ||
        !wcscmp(cls, L"Windows.UI.Core.CoreWindow") || !wcscmp(cls, L"XamlExplorerHostIslandWindow")) return;
    int W = mon.right - mon.left, H = mon.bottom - mon.top;
    if (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW")) { a[0] = 0; a[1] = 0; a[2] = W; a[3] = H; return; }
    a[0] = a[1] = a[2] = a[3] = 0;
    if (IsIconic(fg)) return;
    RECT r = {};
    if (FAILED(DwmGetWindowAttribute(fg, DWMWA_EXTENDED_FRAME_BOUNDS, &r, sizeof(r)))) GetWindowRect(fg, &r);
    int l = (int)std::max<LONG>(r.left, mon.left) - mon.left,    t = (int)std::max<LONG>(r.top, mon.top) - mon.top;
    int rr = (int)std::min<LONG>(r.right, mon.right) - mon.left, bb = (int)std::min<LONG>(r.bottom, mon.bottom) - mon.top;
    if (l < rr && t < bb) { a[0] = l; a[1] = t; a[2] = rr; a[3] = bb; }
}

// True when a game / fullscreen app (not a browser or media player) covers the whole monitor
static bool IsGameFullscreen(HMONITOR mon) {
    HWND fg = GetForegroundWindow();
    if (!fg) return false;
    wchar_t cls[64] = {};
    GetClassNameW(fg, cls, 64);
    if (!wcscmp(cls, L"Progman") || !wcscmp(cls, L"WorkerW") || !wcscmp(cls, L"Shell_TrayWnd")) return false;
    if (MonitorFromWindow(fg, MONITOR_DEFAULTTONULL) != mon) return false;
    if ((GetWindowLongW(fg, GWL_STYLE) & WS_CAPTION) == WS_CAPTION) return false;
    MONITORINFO mi = {sizeof(mi)};
    GetMonitorInfoW(mon, &mi);
    RECT r;
    GetWindowRect(fg, &r);
    if (r.left > mi.rcMonitor.left || r.top > mi.rcMonitor.top ||
        r.right < mi.rcMonitor.right || r.bottom < mi.rcMonitor.bottom) return false;
    DWORD pid = 0;
    GetWindowThreadProcessId(fg, &pid);
    if (pid == GetCurrentProcessId()) return false;
    HANDLE p = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!p) return true;
    bool game = true;
    wchar_t path[MAX_PATH] = {}; DWORD n = MAX_PATH;
    if (QueryFullProcessImageNameW(p, 0, path, &n)) {
        const wchar_t* name = wcsrchr(path, L'\\');
        name = name ? name + 1 : path;
        static const wchar_t* skip[] = {L"chrome.exe", L"msedge.exe", L"firefox.exe", L"brave.exe", L"opera.exe",
                                        L"vivaldi.exe", L"vlc.exe", L"explorer.exe", L"mpc-hc64.exe", L"PotPlayerMini64.exe"};
        for (const wchar_t* s : skip) if (!_wcsicmp(name, s)) { game = false; break; }
    }
    CloseHandle(p);
    return game;
}

// Returns true if the session should be restarted (device lost etc.)
static bool RunSession() {
    ComPtr<IDXGIFactory1> fac;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&fac)))) return false;

    POINT zero = {0, 0};
    HMONITOR prim = MonitorFromPoint(zero, MONITOR_DEFAULTTOPRIMARY);
    ComPtr<IDXGIAdapter1> ad; ComPtr<IDXGIOutput> out; DXGI_OUTPUT_DESC od = {};
    for (UINT a = 0; !out && fac->EnumAdapters1(a, &ad) != DXGI_ERROR_NOT_FOUND; ++a) {
        ComPtr<IDXGIOutput> o;
        for (UINT i = 0; ad->EnumOutputs(i, &o) != DXGI_ERROR_NOT_FOUND; ++i) {
            o->GetDesc(&od);
            if (od.Monitor == prim) { out = o; break; }
            o.Reset();
        }
    }
    if (!out) return false;
    ComPtr<IDXGIOutput1> out1;
    if (FAILED(out.As(&out1))) return false;

    ComPtr<ID3D11Device> dev; ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    if (FAILED(D3D11CreateDevice(ad.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, fl, 3,
                                 D3D11_SDK_VERSION, &dev, nullptr, &ctx))) return false;
    {   // our GPU work gets the lowest priority so the game always wins
        ComPtr<IDXGIDevice> dd;
        if (SUCCEEDED(dev.As(&dd))) dd->SetGPUThreadPriority(-7);
        ComPtr<IDXGIDevice1> d1;
        if (SUCCEEDED(dev.As(&d1))) d1->SetMaximumFrameLatency(1);
    }

    // refresh rate of the monitor (used to auto-fit the frame-gen multiplier)
    double vsyncMs = 1000.0 / 60.0;
    {
        DEVMODEW dm = {}; dm.dmSize = sizeof(dm);
        if (EnumDisplaySettingsW(od.DeviceName, ENUM_CURRENT_SETTINGS, &dm) && dm.dmDisplayFrequency > 1)
            vsyncMs = 1000.0 / dm.dmDisplayFrequency;
    }
    LARGE_INTEGER qf; QueryPerformanceFrequency(&qf);

    // ---- overlay window (topmost, click-through, excluded from capture)
    RECT r = od.DesktopCoordinates;
    int W = r.right - r.left, H = r.bottom - r.top;
    HWND hw = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE | WS_EX_LAYERED | WS_EX_TRANSPARENT,
                              L"MBOverlay", L"MBOverlay", WS_POPUP, r.left, r.top, W, H,
                              nullptr, nullptr, g_inst, nullptr);
    if (!hw) return false;
    SetLayeredWindowAttributes(hw, 0, 255, LWA_ALPHA);
    if (!SetWindowDisplayAffinity(hw, WDA_EXCLUDEFROMCAPTURE)) {
        DestroyWindow(hw);
        MessageBoxW(nullptr, L"This program needs Windows 10 version 2004 (build 19041) or newer.\n"
                             L"Please update Windows.", L"Motion Blur", MB_ICONERROR);
        g.enabled = false;
        return false;
    }

    ComPtr<IDXGIFactory2> f2; ComPtr<IDXGISwapChain1> sc;
    ad->GetParent(IID_PPV_ARGS(&f2));
    DXGI_SWAP_CHAIN_DESC1 sd = {};
    sd.Width = W; sd.Height = H; sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1; sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2; sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD; sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    if (!f2 || FAILED(f2->CreateSwapChainForHwnd(dev.Get(), hw, &sd, nullptr, nullptr, &sc))) {
        DestroyWindow(hw); return false;
    }
    f2->MakeWindowAssociation(hw, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);

    ComPtr<ID3D11Texture2D> bb; ComPtr<ID3D11RenderTargetView> bbRTV;
    sc->GetBuffer(0, IID_PPV_ARGS(&bb));
    dev->CreateRenderTargetView(bb.Get(), nullptr, &bbRTV);

    // ---- pipeline objects
    auto compile = [&](const char* ep, const char* prof) {
        ComPtr<ID3DBlob> b, e;
        D3DCompile(HLSL, strlen(HLSL), nullptr, nullptr, nullptr, ep, prof, 0, 0, &b, &e);
        return b;
    };
    ComPtr<ID3DBlob> bVS = compile("VS", "vs_4_0"), bBl = compile("PSBlend", "ps_4_0"), bCu = compile("PSCursor", "ps_4_0"),
                     bLu = compile("PSLuma", "ps_4_0"), bMe = compile("PSME", "ps_4_0"), bIn = compile("PSInterp", "ps_4_0"),
                     bMB = compile("PSMBlur", "ps_4_0");
    if (!bVS || !bBl || !bCu || !bLu || !bMe || !bIn || !bMB) { sc.Reset(); DestroyWindow(hw); return false; }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> psBlend, psCur, psLuma, psME, psInterp, psMBlur;
    dev->CreateVertexShader(bVS->GetBufferPointer(), bVS->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(bBl->GetBufferPointer(), bBl->GetBufferSize(), nullptr, &psBlend);
    dev->CreatePixelShader(bCu->GetBufferPointer(), bCu->GetBufferSize(), nullptr, &psCur);
    dev->CreatePixelShader(bLu->GetBufferPointer(), bLu->GetBufferSize(), nullptr, &psLuma);
    dev->CreatePixelShader(bMe->GetBufferPointer(), bMe->GetBufferSize(), nullptr, &psME);
    dev->CreatePixelShader(bIn->GetBufferPointer(), bIn->GetBufferSize(), nullptr, &psInterp);
    dev->CreatePixelShader(bMB->GetBufferPointer(), bMB->GetBufferSize(), nullptr, &psMBlur);

    ComPtr<ID3D11Buffer> cb, cb1;
    { D3D11_BUFFER_DESC bd = {}; bd.ByteWidth = 48; bd.Usage = D3D11_USAGE_DEFAULT; bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
      dev->CreateBuffer(&bd, nullptr, &cb);
      bd.ByteWidth = 64; dev->CreateBuffer(&bd, nullptr, &cb1); }
    ComPtr<ID3D11SamplerState> smpPoint, smpLin;
    { D3D11_SAMPLER_DESC s = {}; s.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
      s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; s.MaxLOD = D3D11_FLOAT32_MAX;
      dev->CreateSamplerState(&s, &smpPoint);
      s.Filter = D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT;
      dev->CreateSamplerState(&s, &smpLin); }
    ComPtr<ID3D11BlendState> alphaBlend;
    { D3D11_BLEND_DESC b = {};
      auto& rt = b.RenderTarget[0];
      rt.BlendEnable = TRUE; rt.SrcBlend = D3D11_BLEND_SRC_ALPHA; rt.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
      rt.BlendOp = D3D11_BLEND_OP_ADD; rt.SrcBlendAlpha = D3D11_BLEND_ONE; rt.DestBlendAlpha = D3D11_BLEND_ZERO;
      rt.BlendOpAlpha = D3D11_BLEND_OP_ADD; rt.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
      dev->CreateBlendState(&b, &alphaBlend); }
    ComPtr<ID3D11RasterizerState> rs;
    { D3D11_RASTERIZER_DESC d = {}; d.FillMode = D3D11_FILL_SOLID; d.CullMode = D3D11_CULL_NONE; d.DepthClipEnable = TRUE;
      dev->CreateRasterizerState(&d, &rs); }

    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->RSSetState(rs.Get());
    ctx->VSSetShader(vs.Get(), nullptr, 0);
    { ID3D11SamplerState* ss[2] = {smpPoint.Get(), smpLin.Get()}; ctx->PSSetSamplers(0, 2, ss);
      ID3D11Buffer* cbs[2] = {cb.Get(), cb1.Get()}; ctx->PSSetConstantBuffers(0, 2, cbs); }

    // ---- runtime state
    ComPtr<IDXGIOutputDuplication> dup;
    Tex frames[2], interp, luma[2], mvt;              // full-res frames, interpolated frame, 1/4-res luma, motion vectors
    Tex comp;                                         // final composed image (blur + cursor) before presenting
    POINT cprev = {0, 0}; bool mvValid = false; CB1Data c1 = {};
    Tex acc[2];                                       // motion-blur accumulation
    int idx = 0, lc = 0; bool prevValid = false; LONGLONG lastPT = 0;
    UINT LW = 0, LH = 0, BW = 0, BH = 0;
    ComPtr<ID3D11Texture2D> curTex2; ComPtr<ID3D11ShaderResourceView> curSRV2;   // cursor bitmap
    UINT cw = 0, ch = 0; POINT cpos = {0, 0}; bool cvis = false;
    UINT TW = (UINT)W, TH = (UINT)H;
    int src = 0, quality = -1, idle = 0; bool first = true, visible = false, restart = false;
    ULONGLONG lastTop = 0, lastGame = 0, lastFg = 0;
    bool gameFs = false;
    int focus[4] = {0, 0, W, H};
    POINT hist[16] = {}; int hpos = 0; bool hinit = false;
    ID3D11ShaderResourceView* nullSRV[3] = {nullptr, nullptr, nullptr};
    ID3D11RenderTargetView* nullRTV[2] = {nullptr, nullptr};

    auto hide = [&]() { if (visible) { ShowWindow(hw, SW_HIDE); visible = false; } };

    // generic full-screen pass into one render target
    auto pass = [&](ID3D11RenderTargetView* rtv, UINT w, UINT h, ID3D11PixelShader* ps,
                    ID3D11ShaderResourceView* s0, ID3D11ShaderResourceView* s1, ID3D11ShaderResourceView* s2) {
        ctx->OMSetRenderTargets(1, &rtv, nullptr);
        D3D11_VIEWPORT vp = {0.f, 0.f, (float)w, (float)h, 0.f, 1.f};
        ctx->RSSetViewports(1, &vp);
        ID3D11ShaderResourceView* sv[3] = {s0, s1, s2};
        ctx->PSSetShaderResources(0, 3, sv);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->Draw(3, 0);
        ctx->PSSetShaderResources(0, 3, nullSRV);
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
    };

    // motion blur + present of one frame (real or generated)
    auto presentBlend = [&](ID3D11ShaderResourceView* curSrv, UINT sync, bool accumulate) -> bool {
        int ra[4] = {0, 0, W, H}, rb[4] = {0, 0, 0, 0};
        if (g.focusOnly) {
            ULONGLONG tf = GetTickCount64();
            if (tf - lastFg > 50) { UpdateFocusRect(r, focus); lastFg = tf; }
            memcpy(ra, focus, sizeof(ra));
            if (!hinit) { for (auto& p : hist) p = cpos; hinit = true; }
            hist[hpos] = cpos; hpos = (hpos + 1) % 16;
            if (cvis) {                                   // box around the recent cursor path
                int x0 = hist[0].x, x1 = hist[0].x, y0 = hist[0].y, y1 = hist[0].y;
                for (auto& p : hist) {
                    x0 = std::min<int>(x0, p.x); x1 = std::max<int>(x1, p.x);
                    y0 = std::min<int>(y0, p.y); y1 = std::max<int>(y1, p.y);
                }
                rb[0] = std::max(0, x0 - 64);               rb[1] = std::max(0, y0 - 64);
                rb[2] = std::min<int>(W, x1 + (int)cw + 64); rb[3] = std::min<int>(H, y1 + (int)ch + 64);
            }
        }
        struct { float s; float pad[3]; int a[4]; int b[4]; } cbv = {};
        cbv.s = (first || !accumulate) ? 0.f : g.strength.load() / 100.f;
        memcpy(cbv.a, ra, sizeof(ra)); memcpy(cbv.b, rb, sizeof(rb));
        ctx->UpdateSubresource(cb.Get(), 0, nullptr, &cbv, 0, 0);

        ID3D11RenderTargetView* rtvs[2] = {bbRTV.Get(), acc[1 - src].rtv.Get()};
        ctx->OMSetRenderTargets(2, rtvs, nullptr);
        D3D11_VIEWPORT vp = {0.f, 0.f, (float)W, (float)H, 0.f, 1.f};
        ctx->RSSetViewports(1, &vp);
        ID3D11ShaderResourceView* srvs[3] = {acc[src].srv.Get(), curSrv, nullptr};
        ctx->PSSetShaderResources(0, 3, srvs);
        ctx->PSSetShader(psBlend.Get(), nullptr, 0);
        ctx->Draw(3, 0);
        ctx->PSSetShaderResources(0, 3, nullSRV);
        ctx->OMSetRenderTargets(2, nullRTV, nullptr);
        src = 1 - src; first = false;

        HRESULT h2 = sc->Present(sync, 0);
        if (h2 == DXGI_ERROR_DEVICE_REMOVED || h2 == DXGI_ERROR_DEVICE_RESET) { restart = true; return false; }
        if (!visible) { ShowWindow(hw, SW_SHOWNOACTIVATE); visible = true; }
        ULONGLONG now = GetTickCount64();
        if (now - lastTop > 1000) {
            SetWindowPos(hw, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE);
            lastTop = now;
        }
        return true;
    };

    // upload the per-pass constants (tt = interpolation time / sprite alpha)
    auto upd = [&](float tt) { c1.tt = tt; ctx->UpdateSubresource(cb1.Get(), 0, nullptr, &c1, 0, 0); };

    // draw the cursor onto the composed image. In motion-vector mode it gets a trail behind it
    // while the newest copy stays fully opaque (no lag). tc = 0..1 position between the last two samples.
    auto drawCursor = [&](float tc) {
        if (!cvis || !curSRV2 || !comp.rtv) return;
        float vx = (float)(cpos.x - cprev.x), vy = (float)(cpos.y - cprev.y);
        float sh = (g.blurMode.load() == 0) ? g.strength.load() / 100.f : 0.f;
        float lx = cprev.x + vx * tc, ly = cprev.y + vy * tc;
        int n = std::min(16, (int)(std::sqrt(vx * vx + vy * vy) * sh / 3.f) + 1);
        ctx->OMSetRenderTargets(1, comp.rtv.GetAddressOf(), nullptr);
        ctx->PSSetShader(psCur.Get(), nullptr, 0);
        ctx->PSSetShaderResources(1, 1, curSRV2.GetAddressOf());
        ctx->OMSetBlendState(alphaBlend.Get(), nullptr, 0xFFFFFFFF);
        for (int k = 0; k < n; ++k) {
            float back = (n == 1) ? 0.f : sh * (1.f - (float)k / (float)(n - 1));
            D3D11_VIEWPORT vp = {lx - vx * back, ly - vy * back, (float)cw, (float)ch, 0.f, 1.f};
            ctx->RSSetViewports(1, &vp);
            upd(k == n - 1 ? 1.f : 0.35f);
            ctx->Draw(3, 0);
        }
        ctx->PSSetShaderResources(0, 3, nullSRV);
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
    };

    // build the final image of one frame: motion-vector blur (or plain copy) + cursor
    auto compose = [&](Tex& srcT, float tc) {
        if (mvValid && g.blurMode.load() == 0) {
            upd(1.f);
            pass(comp.rtv.Get(), TW, TH, psMBlur.Get(), nullptr, srcT.srv.Get(), mvt.srv.Get());
        } else {
            ctx->CopyResource(comp.tex.Get(), srcT.tex.Get());
        }
        drawCursor(tc);
    };

    while (!g_quit) {
        MSG m;
        while (PeekMessageW(&m, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&m); DispatchMessageW(&m); }

        if (!g.enabled) { dup.Reset(); hide(); Sleep(100); continue; }
        if (g.autoPause) {
            ULONGLONG t = GetTickCount64();
            if (t - lastGame > 250) { gameFs = IsGameFullscreen(prim); lastGame = t; }
            if (gameFs) { dup.Reset(); hide(); Sleep(150); continue; }
        }

        if (!dup) {
            if (FAILED(out1->DuplicateOutput(dev.Get(), &dup))) { hide(); Sleep(500); continue; }
            DXGI_OUTDUPL_DESC dd; dup->GetDesc(&dd);
            TW = dd.ModeDesc.Width; TH = dd.ModeDesc.Height;
            MakeTex(dev.Get(), TW, TH, dd.ModeDesc.Format, frames[0]);
            MakeTex(dev.Get(), TW, TH, dd.ModeDesc.Format, frames[1]);
            MakeTex(dev.Get(), TW, TH, dd.ModeDesc.Format, interp);
            MakeTex(dev.Get(), TW, TH, dd.ModeDesc.Format, comp);
            LW = (TW + 3) / 4; LH = (TH + 3) / 4; BW = (LW + 7) / 8; BH = (LH + 7) / 8;
            MakeTex(dev.Get(), LW, LH, DXGI_FORMAT_R8_UNORM, luma[0]);
            MakeTex(dev.Get(), LW, LH, DXGI_FORMAT_R8_UNORM, luma[1]);
            MakeTex(dev.Get(), BW, BH, DXGI_FORMAT_R16G16B16A16_FLOAT, mvt);
            idx = 0; lc = 0; prevValid = false;
            quality = -1; first = true; idle = 0;
        }
        if (quality != g.quality) {
            quality = g.quality;
            DXGI_FORMAT f = quality ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_B8G8R8A8_UNORM;
            MakeTex(dev.Get(), TW, TH, f, acc[0]);
            MakeTex(dev.Get(), TW, TH, f, acc[1]);
            first = true;
        }
        if (!frames[0].tex || !frames[1].tex || !interp.tex || !comp.tex || !luma[0].tex || !luma[1].tex || !mvt.tex ||
            !acc[0].tex || !acc[1].tex) { Sleep(200); dup.Reset(); continue; }

        const int fg = g.fgMul.load();
        const bool needMV = g.blurMode.load() == 0 && g.strength.load() > 0;   // motion-vector blur needs the motion search
        const bool needME = fg > 1 || needMV;
        if (!needME) prevValid = false;
        mvValid = false;

        c1.radius = g.quality ? 14 : 8; c1.stride = 2; c1.nsamp = g.quality ? 20 : 10;
        c1.lowSize[0] = (int)LW; c1.lowSize[1] = (int)LH;
        c1.invSize[0] = 1.f / (float)TW; c1.invSize[1] = 1.f / (float)TH;
        c1.invBlk[0] = 1.f / (float)(BW * 32); c1.invBlk[1] = 1.f / (float)(BH * 32);
        c1.shutter = g.strength.load() / 100.f;
        {
            int im[4] = {0, 0, W, H};
            if (g.focusOnly) {
                ULONGLONG tf = GetTickCount64();
                if (tf - lastFg > 50) { UpdateFocusRect(r, focus); lastFg = tf; }
                memcpy(im, focus, sizeof(im));
            }
            memcpy(c1.mask, im, sizeof(im));
        }

        // ---- capture: block until DWM delivers the next frame
        DXGI_OUTDUPL_FRAME_INFO fi = {};
        ComPtr<IDXGIResource> res;
        HRESULT hr = dup->AcquireNextFrame(idle > 30 ? 100 : 17, &fi, &res);
        bool newFrame = false; int prevIdx = idx;
        if (hr == S_OK) {
            idle = 0;
            bool content = fi.LastPresentTime.QuadPart != 0;       // false = only the mouse moved
            if (content && needME) { prevIdx = idx; idx ^= 1; newFrame = true; }
            ComPtr<ID3D11Texture2D> t;
            if (SUCCEEDED(res.As(&t))) ctx->CopyResource(frames[idx].tex.Get(), t.Get());
            {
                POINT old = cpos;
                if (fi.LastMouseUpdateTime.QuadPart) { cpos = fi.PointerPosition.Position; cvis = fi.PointerPosition.Visible != 0; }
                cprev = old;                       // velocity = cpos - cprev (zero when the mouse is still)
            }
            if (fi.PointerShapeBufferSize) {
                std::vector<BYTE> buf(fi.PointerShapeBufferSize); UINT req = 0;
                DXGI_OUTDUPL_POINTER_SHAPE_INFO si = {};
                if (SUCCEEDED(dup->GetFramePointerShape((UINT)buf.size(), buf.data(), &req, &si))) {
                    std::vector<uint32_t> px;
                    if (BuildCursor(si, buf, px, cw, ch)) {
                        curTex2.Reset(); curSRV2.Reset();
                        D3D11_TEXTURE2D_DESC td = {};
                        td.Width = cw; td.Height = ch; td.MipLevels = 1; td.ArraySize = 1;
                        td.Format = DXGI_FORMAT_B8G8R8A8_UNORM; td.SampleDesc.Count = 1;
                        td.Usage = D3D11_USAGE_DEFAULT; td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                        D3D11_SUBRESOURCE_DATA sr = {px.data(), cw * 4, 0};
                        if (SUCCEEDED(dev->CreateTexture2D(&td, &sr, &curTex2)))
                            dev->CreateShaderResourceView(curTex2.Get(), nullptr, &curSRV2);
                    }
                }
            }
            dup->ReleaseFrame();
        } else if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
            cprev = cpos;                 // nothing moved
            if (idle > 30) continue;      // static screen and trails faded: do nothing
            ++idle;
        } else {                          // ACCESS_LOST (resolution change, UAC, exclusive fullscreen...)
            dup.Reset(); hide(); Sleep(200); continue;
        }

        // ---- frame generation: create in-between frames for this new source frame
        if (newFrame) {
            double dt = prevValid ? (double)(fi.LastPresentTime.QuadPart - lastPT) * 1000.0 / (double)qf.QuadPart : 0.0;
            lastPT = fi.LastPresentTime.QuadPart;

            // 1/4-res luma of the new frame (written into the "other" slot, then it becomes current)
            pass(luma[lc ^ 1].rtv.Get(), LW, LH, psLuma.Get(), nullptr, frames[idx].srv.Get(), nullptr);
            lc ^= 1;

            // auto-fit the multiplier to the screen refresh: 33 ms gap on a 60 Hz screen -> x2, 50 ms -> x3 ...
            const bool dtOk = prevValid && dt > 0.0 && dt <= 200.0;
            int meff = 1;
            if (dtOk && fg > 1) meff = std::min(fg, (int)std::floor(dt / vsyncMs + 0.3));

            if (dtOk && (meff >= 2 || needMV)) {
                upd(0.f);
                pass(mvt.rtv.Get(), BW, BH, psME.Get(), luma[lc ^ 1].srv.Get(), luma[lc].srv.Get(), nullptr);
                mvValid = true;

                for (int k = 1; k < meff && !g_quit; ++k) {
                    float tk = (float)k / (float)meff;
                    upd(tk);
                    pass(interp.rtv.Get(), TW, TH, psInterp.Get(),
                         frames[prevIdx].srv.Get(), frames[idx].srv.Get(), mvt.srv.Get());
                    compose(interp, tk);
                    if (!presentBlend(comp.srv.Get(), 1, g.blurMode.load() == 1)) break;
                }
                if (restart) break;
            }
            prevValid = true;
        }

        // ---- the real frame (or the last one again while the screen is idle)
        compose(frames[idx], 1.f);
        if (!presentBlend(comp.srv.Get(), fg > 1 ? 1u : (UINT)g.rate.load(), g.blurMode.load() == 1)) break;
    }

    if (ctx) { ctx->ClearState(); ctx->Flush(); }
    sc.Reset(); bbRTV.Reset(); bb.Reset();
    DestroyWindow(hw);
    return restart;
}

static void RenderThread() {
    WNDCLASSW wc = {};
    wc.lpfnWndProc = OverlayProc; wc.hInstance = g_inst; wc.lpszClassName = L"MBOverlay";
    RegisterClassW(&wc);
    while (!g_quit) {
        if (!RunSession() && g_quit) break;
        if (g_quit) break;
        Sleep(500);
    }
}

// =====================================================================
//  RGB lighting (keyboard / mouse / any RGB device) through OpenRGB
//  OpenRGB (free, open source, openrgb.org) auto-detects hundreds of
//  devices from many brands. This program just drives it.
// =====================================================================
struct Dev { int idx = 0; std::wstring name, type, path; bool native = false; };
static wchar_t g_orgb[MAX_PATH] = L"";
static COLORREF g_rgb = RGB(255, 255, 255);
static bool g_rgbStartup = false;
static std::vector<Dev> g_devs;                      // UI thread only
static HWND g_rgbWnd, hrPath, hrList, hrSwatch, hrStatus, hrStartup;
static HBRUSH g_swatchBrush;
static const UINT WM_RGB_STATUS = WM_APP + 2, WM_RGB_DEVS = WM_APP + 3;
enum { RID_BROWSE = 200, RID_DETECT, RID_PICK, RID_WHITE, RID_RED, RID_GREEN, RID_BLUE, RID_PURPLE, RID_APPLY, RID_STARTUP };

static void FindOpenRgb() {
    const wchar_t* envs[] = {L"ProgramFiles", L"LOCALAPPDATA"};
    const wchar_t* subs[] = {L"\\OpenRGB\\OpenRGB.exe", L"\\Programs\\OpenRGB\\OpenRGB.exe"};
    wchar_t base[MAX_PATH];
    for (int i = 0; i < 2; ++i) {
        if (GetEnvironmentVariableW(envs[i], base, MAX_PATH)) {
            std::wstring p = std::wstring(base) + subs[i];
            if (GetFileAttributesW(p.c_str()) != INVALID_FILE_ATTRIBUTES) { wcscpy_s(g_orgb, p.c_str()); return; }
        }
    }
}
static void SaveRgbCfg() {
    wchar_t b[32];
    WritePrivateProfileStringW(L"rgb", L"openrgb", g_orgb, g_ini);
    swprintf(b, 32, L"%d", (int)g_rgb); WritePrivateProfileStringW(L"rgb", L"color", b, g_ini);
    swprintf(b, 32, L"%d", g_rgbStartup ? 1 : 0); WritePrivateProfileStringW(L"rgb", L"startup", b, g_ini);
}
static void LoadRgbCfg() {
    GetPrivateProfileStringW(L"rgb", L"openrgb", L"", g_orgb, MAX_PATH, g_ini);
    g_rgb = (COLORREF)GetPrivateProfileIntW(L"rgb", L"color", (int)RGB(255, 255, 255), g_ini);
    g_rgbStartup = GetPrivateProfileIntW(L"rgb", L"startup", 0, g_ini) != 0;
    if (!g_orgb[0]) FindOpenRgb();
}
static void SetRgbColor(COLORREF c) {
    g_rgb = c;
    if (g_swatchBrush) DeleteObject(g_swatchBrush);
    g_swatchBrush = CreateSolidBrush(c);
    if (hrSwatch) InvalidateRect(hrSwatch, nullptr, TRUE);
    SaveRgbCfg();
}

static std::wstring Widen(const std::string& s) {
    if (s.empty()) return L"";
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), nullptr, 0);
    std::wstring w((size_t)n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), (int)s.size(), &w[0], n);
    return w;
}
static std::wstring DirOf(const std::wstring& p) {
    size_t k = p.find_last_of(L"\\/");
    return k == std::wstring::npos ? L"" : p.substr(0, k);
}
static bool IsKbMouse(const std::wstring& type) {
    return type.find(L"Keyboard") != std::wstring::npos || type.find(L"Mouse") != std::wstring::npos;
}

// Runs a hidden console program, captures its output, kills it after timeoutMs
static bool RunProc(const std::wstring& cmd, const std::wstring& dir, std::string* out, DWORD timeoutMs, DWORD* code) {
    SECURITY_ATTRIBUTES sa = {sizeof(sa), nullptr, TRUE};
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 0)) return false;
    SetHandleInformation(rd, HANDLE_FLAG_INHERIT, 0);
    STARTUPINFOW si = {}; si.cb = sizeof(si);
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW; si.wShowWindow = SW_HIDE;
    si.hStdOutput = wr; si.hStdError = wr;
    PROCESS_INFORMATION pi = {};
    std::wstring c = cmd;
    BOOL ok = CreateProcessW(nullptr, &c[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr,
                             dir.empty() ? nullptr : dir.c_str(), &si, &pi);
    CloseHandle(wr);
    if (!ok) { CloseHandle(rd); return false; }
    char buf[4096];
    auto drain = [&]() {
        DWORD avail = 0;
        while (PeekNamedPipe(rd, nullptr, 0, nullptr, &avail, nullptr) && avail) {
            DWORD n = 0;
            if (!ReadFile(rd, buf, sizeof(buf), &n, nullptr) || !n) break;
            if (out) out->append(buf, n);
        }
    };
    DWORD t0 = GetTickCount();
    for (;;) {
        drain();
        if (WaitForSingleObject(pi.hProcess, 50) == WAIT_OBJECT_0) break;
        if (GetTickCount() - t0 > timeoutMs) { TerminateProcess(pi.hProcess, 1); break; }
    }
    drain();
    DWORD ec = 1; GetExitCodeProcess(pi.hProcess, &ec);
    if (code) *code = ec;
    CloseHandle(pi.hProcess); CloseHandle(pi.hThread); CloseHandle(rd);
    return true;
}

// Parses the text printed by "OpenRGB.exe --list-devices"
static std::vector<Dev> ParseDevs(const std::string& s) {
    std::vector<Dev> v;
    std::wstring w = Widen(s);
    size_t pos = 0; int cur = -1;
    while (pos < w.size()) {
        size_t e = w.find(L'\n', pos);
        if (e == std::wstring::npos) e = w.size();
        std::wstring line = w.substr(pos, e - pos);
        pos = e + 1;
        while (!line.empty() && (line.back() == L'\r' || line.back() == L' ')) line.pop_back();
        if (!line.empty() && iswdigit(line[0])) {
            size_t c = line.find(L": ");
            if (c != std::wstring::npos && line.find_first_not_of(L"0123456789") == c) {
                Dev d; d.idx = _wtoi(line.substr(0, c).c_str()); d.name = line.substr(c + 2);
                v.push_back(d); cur = (int)v.size() - 1;
                continue;
            }
        }
        if (cur >= 0) {
            size_t k = line.find_first_not_of(L" \t");
            if (k != std::wstring::npos && line.compare(k, 5, L"Type:") == 0) {
                size_t j = line.find_first_not_of(L" \t", k + 5);
                v[(size_t)cur].type = (j == std::wstring::npos) ? L"" : line.substr(j);
            }
        }
    }
    return v;
}

// ---------------------------------------------------------------------
//  Native support, no extra software: the HID "LampArray" standard
//  (the same one Windows Dynamic Lighting uses). Any keyboard / mouse /
//  light that follows the standard is found and controlled directly.
// ---------------------------------------------------------------------
struct NativeLamp { std::wstring path, name; };

static HANDLE OpenHidPath(const std::wstring& p) {
    HANDLE h = CreateFileW(p.c_str(), GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                           nullptr, OPEN_EXISTING, 0, nullptr);
    if (h == INVALID_HANDLE_VALUE)
        h = CreateFileW(p.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    return h;
}

// true if this HID interface is a LampArray (usage page 0x59, usage 0x01); returns the report ids to use
static bool LampInfo(HANDLE h, USHORT& featLen, int& ctrlId, int& rangeId, int& countId) {
    PHIDP_PREPARSED_DATA pd = nullptr;
    if (!HidD_GetPreparsedData(h, &pd)) return false;
    bool ok = false;
    HIDP_CAPS caps = {};
    if (HidP_GetCaps(pd, &caps) == HIDP_STATUS_SUCCESS && caps.UsagePage == 0x59 && caps.Usage == 0x01) {
        featLen = caps.FeatureReportByteLength;
        ctrlId = rangeId = countId = -1;
        USHORT n = caps.NumberFeatureValueCaps;
        std::vector<HIDP_VALUE_CAPS> vc(n ? n : 1);
        if (n && HidP_GetValueCaps(HidP_Feature, vc.data(), &n, pd) == HIDP_STATUS_SUCCESS) {
            for (USHORT i = 0; i < n; ++i) {
                if (vc[i].UsagePage != 0x59) continue;
                USHORT u = vc[i].IsRange ? vc[i].Range.UsageMin : vc[i].NotRange.Usage;
                if (u == 0x71) ctrlId = vc[i].ReportID;        // AutonomousMode
                else if (u == 0x61) rangeId = vc[i].ReportID;  // LampIdStart (LampRangeUpdateReport)
                else if (u == 0x03) countId = vc[i].ReportID;  // LampCount (LampArrayAttributesReport)
            }
        }
        ok = ctrlId >= 0 && rangeId >= 0 && featLen >= 10;
    }
    HidD_FreePreparsedData(pd);
    return ok;
}

static std::vector<NativeLamp> ScanNative() {
    std::vector<NativeLamp> out;
    GUID g; HidD_GetHidGuid(&g);
    HDEVINFO di = SetupDiGetClassDevsW(&g, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (di == INVALID_HANDLE_VALUE) return out;
    for (DWORD i = 0;; ++i) {
        SP_DEVICE_INTERFACE_DATA ifd = {}; ifd.cbSize = sizeof(ifd);
        if (!SetupDiEnumDeviceInterfaces(di, nullptr, &g, i, &ifd)) break;
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(di, &ifd, nullptr, 0, &need, nullptr);
        if (!need) continue;
        std::vector<BYTE> buf(need);
        auto* det = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buf.data();
        det->cbSize = sizeof(SP_DEVICE_INTERFACE_DETAIL_DATA_W);
        if (!SetupDiGetDeviceInterfaceDetailW(di, &ifd, det, need, nullptr, nullptr)) continue;
        HANDLE h = OpenHidPath(det->DevicePath);
        if (h == INVALID_HANDLE_VALUE) continue;
        USHORT fl = 0; int c = -1, r = -1, a = -1;
        if (LampInfo(h, fl, c, r, a)) {
            wchar_t nm[128] = {};
            if (!HidD_GetProductString(h, nm, sizeof(nm))) wcscpy_s(nm, L"Lighting device");
            NativeLamp nl; nl.path = det->DevicePath; nl.name = nm;
            out.push_back(nl);
        }
        CloseHandle(h);
    }
    SetupDiDestroyDeviceInfoList(di);
    return out;
}

static bool NativeApply(const std::wstring& path, COLORREF c) {
    HANDLE h = OpenHidPath(path);
    if (h == INVALID_HANDLE_VALUE) return false;
    USHORT fl = 0; int ci = -1, ri = -1, ni = -1;
    bool ok = false;
    if (LampInfo(h, fl, ci, ri, ni)) {
        std::vector<BYTE> b(fl, 0);
        b[0] = (BYTE)ci; b[1] = 0;                      // AutonomousMode = 0 -> the host (us) controls the lamps
        HidD_SetFeature(h, b.data(), fl);
        USHORT count = 0;
        if (ni >= 0) {
            std::vector<BYTE> q(fl, 0); q[0] = (BYTE)ni;
            if (HidD_GetFeature(h, q.data(), fl)) count = (USHORT)(q[1] | (q[2] << 8));
        }
        if (!count) count = 1024;
        std::fill(b.begin(), b.end(), (BYTE)0);
        b[0] = (BYTE)ri;
        b[1] = 1;                                       // LampUpdateComplete
        b[2] = 0; b[3] = 0;                             // LampIdStart = 0
        b[4] = (BYTE)((count - 1) & 0xFF); b[5] = (BYTE)((count - 1) >> 8);   // LampIdEnd
        b[6] = GetRValue(c); b[7] = GetGValue(c); b[8] = GetBValue(c); b[9] = 255;
        ok = HidD_SetFeature(h, b.data(), fl) != FALSE;
    }
    CloseHandle(h);
    return ok;
}

static std::wstring ApplyColorCmd(const std::wstring& exe, const std::vector<int>& idxs, COLORREF c) {
    wchar_t hex[8];
    swprintf(hex, 8, L"%02X%02X%02X", GetRValue(c), GetGValue(c), GetBValue(c));
    std::wstring dir = DirOf(exe);
    DWORD code = 1;
    for (int attempt = 0; attempt < 2; ++attempt) {       // 1st try: static mode; 2nd: keep the device's current mode
        std::wstring cmd = L"\"" + exe + L"\"";
        if (idxs.empty()) {
            if (attempt == 0) cmd += L" --mode static";
            cmd += L" --color "; cmd += hex;
        } else {
            for (int i : idxs) {
                cmd += L" --device " + std::to_wstring(i);
                if (attempt == 0) cmd += L" --mode static";
                cmd += L" --color "; cmd += hex;
            }
        }
        code = 1;
        if (!RunProc(cmd, dir, nullptr, 30000, &code)) return L"Could not start OpenRGB. Check the path.";
        if (code == 0) return L"Color command accepted by OpenRGB.";
    }
    return L"OpenRGB returned an error (code " + std::to_wstring(code) +
           L"). Check that the device is supported and not locked by another RGB program.";
}

static void PostStatus(HWND h, const std::wstring& s) {
    if (h) PostMessageW(h, WM_RGB_STATUS, 0, (LPARAM) new std::wstring(s));
}
static void DetectThread(HWND notify, std::wstring exe) {
    auto* devs = new std::vector<Dev>();
    for (auto& n : ScanNative()) {                         // 1) built-in standard, no extra software
        Dev d; d.idx = -1; d.native = true; d.path = n.path; d.name = n.name; d.type = L"Windows Lighting";
        devs->push_back(d);
    }
    int nativeCount = (int)devs->size();
    if (!exe.empty()) {                                    // 2) optional: everything OpenRGB knows
        std::string out; DWORD code = 0;
        RunProc(L"\"" + exe + L"\" --list-devices", DirOf(exe), &out, 40000, &code);
        for (auto& d : ParseDevs(out)) devs->push_back(d);
    }
    PostMessageW(notify, WM_RGB_DEVS, (WPARAM)nativeCount, (LPARAM)devs);
}
static void ApplyThread(HWND notify, std::wstring exe, std::vector<int> idxs, std::vector<std::wstring> natives,
                        bool allViaOrgb, COLORREF c) {
    std::wstring msg;
    if (!natives.empty()) {
        int okN = 0;
        for (auto& p : natives) if (NativeApply(p, c)) ++okN;
        msg += L"Windows Lighting devices updated: " + std::to_wstring(okN) + L"/" + std::to_wstring(natives.size()) + L". ";
    }
    if (!idxs.empty() || allViaOrgb) {
        if (exe.empty()) msg += L"OpenRGB.exe path is not set.";
        else msg += ApplyColorCmd(exe, idxs, c);
    }
    PostStatus(notify, msg);
}
static void StartupApplyThread(std::wstring exe, COLORREF c) {
    Sleep(8000);                                           // let the devices finish waking up after boot
    for (auto& n : ScanNative()) NativeApply(n.path, c);
    if (exe.empty()) return;
    std::string out; DWORD code = 0;
    if (!RunProc(L"\"" + exe + L"\" --list-devices", DirOf(exe), &out, 40000, &code)) return;
    std::vector<int> idxs;
    for (auto& d : ParseDevs(out)) if (IsKbMouse(d.type)) idxs.push_back(d.idx);
    if (!idxs.empty()) ApplyColorCmd(exe, idxs, c);
}

static HWND RCtl(HWND parent, const wchar_t* cls, const wchar_t* txt, DWORD style, int x, int y, int w, int h, int id, DWORD ex = 0) {
    HWND c = CreateWindowExW(ex, cls, txt, WS_CHILD | WS_VISIBLE | style, x, y, w, h, parent, (HMENU)(INT_PTR)id, g_inst, nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), TRUE);
    return c;
}
static bool ReadOrgbPath(std::wstring& exe) {
    wchar_t b[MAX_PATH] = {};
    GetWindowTextW(hrPath, b, MAX_PATH);
    wcscpy_s(g_orgb, b); SaveRgbCfg();
    exe = b;
    return !exe.empty() && GetFileAttributesW(b) != INVALID_FILE_ATTRIBUTES;
}

static LRESULT CALLBACK RgbProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CREATE: {
        g_rgbWnd = h;
        RCtl(h, L"STATIC", L"Devices that support the Windows lighting standard work directly. For other brands you can optionally use OpenRGB (free, openrgb.org).",
             0, 16, 10, 360, 34, 0);
        RCtl(h, L"STATIC", L"OpenRGB.exe location (optional):", 0, 16, 52, 300, 16, 0);
        hrPath = RCtl(h, L"EDIT", g_orgb, ES_AUTOHSCROLL, 16, 70, 270, 22, 0, WS_EX_CLIENTEDGE);
        RCtl(h, L"BUTTON", L"Browse...", BS_PUSHBUTTON, 294, 69, 82, 24, RID_BROWSE);
        RCtl(h, L"BUTTON", L"Detect devices", BS_PUSHBUTTON, 16, 104, 150, 28, RID_DETECT);
        hrList = RCtl(h, L"LISTBOX", L"", LBS_EXTENDEDSEL | LBS_NOTIFY | WS_VSCROLL, 16, 138, 360, 120, 0, WS_EX_CLIENTEDGE);
        RCtl(h, L"STATIC", L"Color:", 0, 16, 276, 50, 18, 0);
        hrSwatch = RCtl(h, L"STATIC", L"", WS_BORDER, 66, 270, 50, 26, 0);
        RCtl(h, L"BUTTON", L"Pick color...", BS_PUSHBUTTON, 126, 270, 110, 26, RID_PICK);
        RCtl(h, L"BUTTON", L"White",  BS_PUSHBUTTON, 16,  306, 66, 26, RID_WHITE);
        RCtl(h, L"BUTTON", L"Red",    BS_PUSHBUTTON, 88,  306, 66, 26, RID_RED);
        RCtl(h, L"BUTTON", L"Green",  BS_PUSHBUTTON, 160, 306, 66, 26, RID_GREEN);
        RCtl(h, L"BUTTON", L"Blue",   BS_PUSHBUTTON, 232, 306, 66, 26, RID_BLUE);
        RCtl(h, L"BUTTON", L"Purple", BS_PUSHBUTTON, 304, 306, 72, 26, RID_PURPLE);
        hrStartup = RCtl(h, L"BUTTON", L"Apply this color to keyboard + mouse when the program starts", BS_AUTOCHECKBOX, 16, 342, 360, 22, RID_STARTUP);
        SendMessageW(hrStartup, BM_SETCHECK, g_rgbStartup ? BST_CHECKED : BST_UNCHECKED, 0);
        RCtl(h, L"BUTTON", L"Apply color to selected devices", BS_PUSHBUTTON, 16, 372, 360, 34, RID_APPLY);
        hrStatus = RCtl(h, L"STATIC", L"Press \"Detect devices\" first. Keyboards and mice get selected automatically.", 0, 16, 414, 360, 48, 0);
        SetRgbColor(g_rgb);
        return 0;
    }
    case WM_CTLCOLORSTATIC:
        if ((HWND)l == hrSwatch && g_swatchBrush) return (LRESULT)g_swatchBrush;
        break;
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case RID_BROWSE: {
            wchar_t f[MAX_PATH] = {};
            OPENFILENAMEW o = {}; o.lStructSize = sizeof(o); o.hwndOwner = h;
            o.lpstrFilter = L"OpenRGB.exe\0OpenRGB.exe\0All files\0*.*\0";
            o.lpstrFile = f; o.nMaxFile = MAX_PATH; o.Flags = OFN_FILEMUSTEXIST | OFN_PATHMUSTEXIST;
            if (GetOpenFileNameW(&o)) { SetWindowTextW(hrPath, f); wcscpy_s(g_orgb, f); SaveRgbCfg(); }
            break;
        }
        case RID_DETECT: {
            std::wstring exe;
            bool haveExe = ReadOrgbPath(exe);
            SetWindowTextW(hrStatus, L"Detecting devices... (can take a few seconds)");
            std::thread(DetectThread, h, haveExe ? exe : std::wstring()).detach();
            break;
        }
        case RID_PICK: {
            static COLORREF custom[16] = {};
            CHOOSECOLORW cc = {}; cc.lStructSize = sizeof(cc); cc.hwndOwner = h;
            cc.rgbResult = g_rgb; cc.lpCustColors = custom; cc.Flags = CC_RGBINIT | CC_FULLOPEN;
            if (ChooseColorW(&cc)) SetRgbColor(cc.rgbResult);
            break;
        }
        case RID_WHITE:  SetRgbColor(RGB(255, 255, 255)); break;
        case RID_RED:    SetRgbColor(RGB(255, 0, 0)); break;
        case RID_GREEN:  SetRgbColor(RGB(0, 255, 0)); break;
        case RID_BLUE:   SetRgbColor(RGB(0, 0, 255)); break;
        case RID_PURPLE: SetRgbColor(RGB(160, 0, 255)); break;
        case RID_STARTUP: g_rgbStartup = SendMessageW(hrStartup, BM_GETCHECK, 0, 0) == BST_CHECKED; SaveRgbCfg(); break;
        case RID_APPLY: {
            std::wstring exe;
            bool haveExe = ReadOrgbPath(exe);
            std::vector<int> idxs; std::vector<std::wstring> natives; bool all = false;
            int cnt = (int)SendMessageW(hrList, LB_GETSELCOUNT, 0, 0);
            if (cnt > 0) {
                std::vector<int> sel((size_t)cnt);
                SendMessageW(hrList, LB_GETSELITEMS, (WPARAM)cnt, (LPARAM)sel.data());
                for (int s : sel) {
                    if (s < 0 || (size_t)s >= g_devs.size()) continue;
                    const Dev& d = g_devs[(size_t)s];
                    if (d.native) natives.push_back(d.path); else idxs.push_back(d.idx);
                }
            } else if (!g_devs.empty()) {
                SetWindowTextW(hrStatus, L"Select at least one device in the list.");
                break;
            } else if (haveExe) {
                all = true;                                // no list: send to every device OpenRGB sees
            } else {
                SetWindowTextW(hrStatus, L"Press \"Detect devices\" first.");
                break;
            }
            SetWindowTextW(hrStatus, L"Applying...");
            std::thread(ApplyThread, h, haveExe ? exe : std::wstring(), idxs, natives, all, g_rgb).detach();
            break;
        }
        }
        return 0;
    case WM_RGB_STATUS: {
        auto* s = (std::wstring*)l;
        SetWindowTextW(hrStatus, s->c_str());
        delete s;
        return 0;
    }
    case WM_RGB_DEVS: {
        auto* v = (std::vector<Dev>*)l;
        g_devs = *v; delete v;
        SendMessageW(hrList, LB_RESETCONTENT, 0, 0);
        for (size_t i = 0; i < g_devs.size(); ++i) {
            std::wstring t = std::to_wstring(g_devs[i].idx) + L" - " + g_devs[i].name;
            if (!g_devs[i].type.empty()) t += L"  (" + g_devs[i].type + L")";
            SendMessageW(hrList, LB_ADDSTRING, 0, (LPARAM)t.c_str());
            if (g_devs[i].native || IsKbMouse(g_devs[i].type)) SendMessageW(hrList, LB_SETSEL, TRUE, (LPARAM)i);
        }
        if (g_devs.empty())
            SetWindowTextW(hrStatus, L"No device found. Your keyboard/mouse does not use the Windows lighting standard, "
                                     L"and OpenRGB is not set up (or does not know it). Tell the developer the exact brand and model "
                                     L"to add direct support for it.");
        else
            SetWindowTextW(hrStatus, L"Devices found and selected. Pick a color, then press Apply.");
        return 0;
    }
    case WM_CLOSE: ShowWindow(h, SW_HIDE); return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

static void ShowRgbWindow() {
    if (g_rgbWnd) { ShowWindow(g_rgbWnd, SW_SHOW); SetForegroundWindow(g_rgbWnd); return; }
    HWND h = CreateWindowExW(0, L"MBRgb", L"RGB Lighting", WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                             CW_USEDEFAULT, CW_USEDEFAULT, 410, 520, nullptr, nullptr, g_inst, nullptr);
    if (h) { ShowWindow(h, SW_SHOW); SetForegroundWindow(h); }
}

// ------------------------------------------------------------------ main UI
enum { ID_ENABLE = 1, ID_STR, ID_QUAL, ID_RATE, ID_AUTO, ID_PAUSE, ID_FOCUS, ID_FG, ID_BTYPE, ID_RGB, IDM_SHOW = 100, IDM_TOGGLE, IDM_EXIT, HK_TOGGLE = 1 };
static const UINT WM_TRAY = WM_APP + 1;
static HWND hEnable, hStr, hStrLbl, hQual, hRate, hAuto, hPause, hFocus, hFg, hFgLbl, hBType;
static NOTIFYICONDATAW g_nid;

static HWND Ctl(const wchar_t* cls, const wchar_t* txt, DWORD style, int x, int y, int w, int h, int id, DWORD ex = 0) {
    HWND c = CreateWindowExW(ex, cls, txt, WS_CHILD | WS_VISIBLE | style, x, y, w, h, g_main, (HMENU)(INT_PTR)id, g_inst, nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)GetStockObject(DEFAULT_GUI_FONT), TRUE);
    return c;
}
static void UpdateStrLabel() {
    wchar_t b[64];
    swprintf(b, 64, L"Blur strength: %d%%", g.strength.load());
    SetWindowTextW(hStrLbl, b);
}
static void UpdateFgLabel() {
    wchar_t b[96];
    if (g.fgMul.load() <= 1) swprintf(b, 96, L"Frame generation: OFF");
    else swprintf(b, 96, L"Frame generation: up to x%d (auto-fit to refresh rate)", g.fgMul.load());
    SetWindowTextW(hFgLbl, b);
}
static void SyncUI() {
    SendMessageW(hEnable, BM_SETCHECK, g.enabled ? BST_CHECKED : BST_UNCHECKED, 0);
}
static void ToggleEnabled() { g.enabled = !g.enabled; SyncUI(); SaveCfg(); }

static LRESULT CALLBACK MainProc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CREATE: {
        g_main = h;
        hEnable = Ctl(L"BUTTON", L"Enable   (Ctrl+Alt+M)", BS_AUTOCHECKBOX, 16, 14, 300, 22, ID_ENABLE);
        hStrLbl = Ctl(L"STATIC", L"", 0, 16, 48, 300, 18, 0);
        hStr = Ctl(TRACKBAR_CLASSW, L"", TBS_AUTOTICKS | TBS_HORZ, 10, 68, 320, 32, ID_STR);
        SendMessageW(hStr, TBM_SETRANGE, TRUE, MAKELONG(0, 95));
        SendMessageW(hStr, TBM_SETTICFREQ, 10, 0);
        SendMessageW(hStr, TBM_SETPOS, TRUE, g.strength.load());
        Ctl(L"STATIC", L"Quality:", 0, 16, 112, 300, 18, 0);
        hQual = Ctl(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 16, 132, 314, 120, ID_QUAL);
        SendMessageW(hQual, CB_ADDSTRING, 0, (LPARAM)L"Fast - 8-bit blur, light motion search");
        SendMessageW(hQual, CB_ADDSTRING, 0, (LPARAM)L"High - 16-bit blur, wide motion search");
        SendMessageW(hQual, CB_SETCURSEL, g.quality.load(), 0);
        Ctl(L"STATIC", L"Performance (update rate, when frame-gen is off):", 0, 16, 166, 320, 18, 0);
        hRate = Ctl(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 16, 186, 314, 120, ID_RATE);
        SendMessageW(hRate, CB_ADDSTRING, 0, (LPARAM)L"Full - every refresh (best)");
        SendMessageW(hRate, CB_ADDSTRING, 0, (LPARAM)L"Half - 1/2 refresh (lighter)");
        SendMessageW(hRate, CB_ADDSTRING, 0, (LPARAM)L"Third - 1/3 refresh (lightest)");
        SendMessageW(hRate, CB_SETCURSEL, g.rate.load() - 1, 0);
        hFgLbl = Ctl(L"STATIC", L"", 0, 16, 222, 330, 18, 0);
        hFg = Ctl(TRACKBAR_CLASSW, L"", TBS_AUTOTICKS | TBS_HORZ, 10, 242, 320, 32, ID_FG);
        SendMessageW(hFg, TBM_SETRANGE, TRUE, MAKELONG(1, 16));
        SendMessageW(hFg, TBM_SETTICFREQ, 1, 0);
        SendMessageW(hFg, TBM_SETPOS, TRUE, g.fgMul.load());
        hAuto = Ctl(L"BUTTON", L"Start with Windows", BS_AUTOCHECKBOX, 16, 284, 300, 22, ID_AUTO);
        SendMessageW(hAuto, BM_SETCHECK, GetAuto() ? BST_CHECKED : BST_UNCHECKED, 0);
        hFocus = Ctl(L"BUTTON", L"Process only the active window + cursor", BS_AUTOCHECKBOX, 16, 310, 320, 22, ID_FOCUS);
        SendMessageW(hFocus, BM_SETCHECK, g.focusOnly ? BST_CHECKED : BST_UNCHECKED, 0);
        hPause = Ctl(L"BUTTON", L"Pause automatically in fullscreen games (zero cost)", BS_AUTOCHECKBOX, 16, 336, 320, 22, ID_PAUSE);
        SendMessageW(hPause, BM_SETCHECK, g.autoPause ? BST_CHECKED : BST_UNCHECKED, 0);
        Ctl(L"STATIC", L"Blur type:", 0, 16, 368, 300, 18, 0);
        hBType = Ctl(L"COMBOBOX", L"", CBS_DROPDOWNLIST | WS_VSCROLL, 16, 388, 314, 120, ID_BTYPE);
        SendMessageW(hBType, CB_ADDSTRING, 0, (LPARAM)L"Motion vectors - instant, no lag (recommended)");
        SendMessageW(hBType, CB_ADDSTRING, 0, (LPARAM)L"Accumulation - ghost trails (old, adds lag)");
        SendMessageW(hBType, CB_SETCURSEL, g.blurMode.load(), 0);
        Ctl(L"BUTTON", L"RGB lighting (keyboard / mouse)...", BS_PUSHBUTTON, 16, 424, 314, 30, ID_RGB);
        UpdateStrLabel(); UpdateFgLabel(); SyncUI();

        memset(&g_nid, 0, sizeof(g_nid));
        g_nid.cbSize = sizeof(g_nid); g_nid.hWnd = h; g_nid.uID = 1;
        g_nid.uFlags = NIF_ICON | NIF_MESSAGE | NIF_TIP;
        g_nid.uCallbackMessage = WM_TRAY;
        g_nid.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
        wcscpy_s(g_nid.szTip, L"Motion Blur Overlay");
        Shell_NotifyIconW(NIM_ADD, &g_nid);
        RegisterHotKey(h, HK_TOGGLE, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, 'M');
        return 0;
    }
    case WM_HSCROLL:
        if ((HWND)l == hStr) {
            g.strength = (int)SendMessageW(hStr, TBM_GETPOS, 0, 0);
            UpdateStrLabel(); SaveCfg();
        } else if ((HWND)l == hFg) {
            g.fgMul = (int)SendMessageW(hFg, TBM_GETPOS, 0, 0);
            UpdateFgLabel(); SaveCfg();
        }
        return 0;
    case WM_COMMAND:
        switch (LOWORD(w)) {
        case ID_ENABLE: g.enabled = SendMessageW(hEnable, BM_GETCHECK, 0, 0) == BST_CHECKED; SaveCfg(); break;
        case ID_QUAL:
            if (HIWORD(w) == CBN_SELCHANGE) { g.quality = (int)SendMessageW(hQual, CB_GETCURSEL, 0, 0); SaveCfg(); }
            break;
        case ID_RATE:
            if (HIWORD(w) == CBN_SELCHANGE) { g.rate = (int)SendMessageW(hRate, CB_GETCURSEL, 0, 0) + 1; SaveCfg(); }
            break;
        case ID_RGB: ShowRgbWindow(); break;
        case ID_BTYPE:
            if (HIWORD(w) == CBN_SELCHANGE) { g.blurMode = (int)SendMessageW(hBType, CB_GETCURSEL, 0, 0); SaveCfg(); }
            break;
        case ID_AUTO: SetAuto(SendMessageW(hAuto, BM_GETCHECK, 0, 0) == BST_CHECKED); break;
        case ID_FOCUS: g.focusOnly = SendMessageW(hFocus, BM_GETCHECK, 0, 0) == BST_CHECKED; SaveCfg(); break;
        case ID_PAUSE: g.autoPause = SendMessageW(hPause, BM_GETCHECK, 0, 0) == BST_CHECKED; SaveCfg(); break;
        case IDM_SHOW: ShowWindow(h, SW_SHOW); SetForegroundWindow(h); break;
        case IDM_TOGGLE: ToggleEnabled(); break;
        case IDM_EXIT: DestroyWindow(h); break;
        }
        return 0;
    case WM_HOTKEY:
        if (w == HK_TOGGLE) ToggleEnabled();
        return 0;
    case WM_TRAY:
        if (l == WM_LBUTTONDBLCLK) { ShowWindow(h, SW_SHOW); SetForegroundWindow(h); }
        else if (l == WM_RBUTTONUP) {
            HMENU menu = CreatePopupMenu();
            AppendMenuW(menu, MF_STRING, IDM_SHOW, L"Settings");
            AppendMenuW(menu, MF_STRING, IDM_TOGGLE, g.enabled ? L"Turn OFF" : L"Turn ON");
            AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
            AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Exit");
            POINT pt; GetCursorPos(&pt);
            SetForegroundWindow(h);
            TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, h, nullptr);
            DestroyMenu(menu);
        }
        return 0;
    case WM_CLOSE: ShowWindow(h, SW_HIDE); return 0;      // keep running in the tray
    case WM_DESTROY:
        UnregisterHotKey(h, HK_TOGGLE);
        Shell_NotifyIconW(NIM_DELETE, &g_nid);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(h, m, w, l);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int) {
    HANDLE mtx = CreateMutexW(nullptr, TRUE, L"MotionBlurOverlay_SingleInstance");
    if (GetLastError() == ERROR_ALREADY_EXISTS) return 0;
    SetProcessDPIAware();
    g_inst = inst;
    LoadCfg();
    INITCOMMONCONTROLSEX ic = {sizeof(ic), ICC_BAR_CLASSES};
    InitCommonControlsEx(&ic);

    WNDCLASSW wc = {};
    wc.lpfnWndProc = MainProc; wc.hInstance = inst; wc.lpszClassName = L"MBMain";
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    RegisterClassW(&wc);
    LoadRgbCfg();
    WNDCLASSW wr = wc;
    wr.lpfnWndProc = RgbProc; wr.lpszClassName = L"MBRgb";
    RegisterClassW(&wr);
    HWND h = CreateWindowExW(0, L"MBMain", L"Motion Blur + Frame Gen",
                             WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                             CW_USEDEFAULT, CW_USEDEFAULT, 360, 525, nullptr, nullptr, inst, nullptr);
    ShowWindow(h, SW_SHOW);
    if (g_rgbStartup) {
        bool haveExe = g_orgb[0] && GetFileAttributesW(g_orgb) != INVALID_FILE_ATTRIBUTES;
        std::thread(StartupApplyThread, haveExe ? std::wstring(g_orgb) : std::wstring(), g_rgb).detach();
    }

    std::thread rt(RenderThread);
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    g_quit = true;
    rt.join();
    SaveCfg();
    if (mtx) CloseHandle(mtx);
    return 0;
}
