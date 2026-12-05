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
    w(L"fgmul", g.fgMul.load()); w(L"enabled", g.enabled.load() ? 1 : 0);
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
    float tt; int radius; int stride; int pad0;
    int4 mask;
    float2 invSize; float2 invBlk;
    int2 lowSize; int2 pad1;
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
float4 PSCursor(VO i) : SV_Target { return t1.Sample(smp, i.uv); }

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
    float tt; int radius; int stride; int pad0;
    int mask[4];
    float invSize[2]; float invBlk[2];
    int lowSize[2]; int pad1[2];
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
                     bLu = compile("PSLuma", "ps_4_0"), bMe = compile("PSME", "ps_4_0"), bIn = compile("PSInterp", "ps_4_0");
    if (!bVS || !bBl || !bCu || !bLu || !bMe || !bIn) { sc.Reset(); DestroyWindow(hw); return false; }
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> psBlend, psCur, psLuma, psME, psInterp;
    dev->CreateVertexShader(bVS->GetBufferPointer(), bVS->GetBufferSize(), nullptr, &vs);
    dev->CreatePixelShader(bBl->GetBufferPointer(), bBl->GetBufferSize(), nullptr, &psBlend);
    dev->CreatePixelShader(bCu->GetBufferPointer(), bCu->GetBufferSize(), nullptr, &psCur);
    dev->CreatePixelShader(bLu->GetBufferPointer(), bLu->GetBufferSize(), nullptr, &psLuma);
    dev->CreatePixelShader(bMe->GetBufferPointer(), bMe->GetBufferSize(), nullptr, &psME);
    dev->CreatePixelShader(bIn->GetBufferPointer(), bIn->GetBufferSize(), nullptr, &psInterp);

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
    auto presentBlend = [&](ID3D11ShaderResourceView* curSrv, UINT sync) -> bool {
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
        cbv.s = first ? 0.f : g.strength.load() / 100.f;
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
        if (!frames[0].tex || !frames[1].tex || !interp.tex || !luma[0].tex || !luma[1].tex || !mvt.tex ||
            !acc[0].tex || !acc[1].tex) { Sleep(200); dup.Reset(); continue; }

        const int fg = g.fgMul.load();
        if (fg <= 1) prevValid = false;

        // ---- capture: block until DWM delivers the next frame
        DXGI_OUTDUPL_FRAME_INFO fi = {};
        ComPtr<IDXGIResource> res;
        HRESULT hr = dup->AcquireNextFrame(idle > 30 ? 100 : 17, &fi, &res);
        bool newFrame = false; int prevIdx = idx;
        if (hr == S_OK) {
            idle = 0;
            bool content = fi.LastPresentTime.QuadPart != 0;       // false = only the mouse moved
            if (content && fg > 1) { prevIdx = idx; idx ^= 1; newFrame = true; }
            ComPtr<ID3D11Texture2D> t;
            if (SUCCEEDED(res.As(&t))) ctx->CopyResource(frames[idx].tex.Get(), t.Get());
            if (fi.LastMouseUpdateTime.QuadPart) { cpos = fi.PointerPosition.Position; cvis = fi.PointerPosition.Visible != 0; }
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

            // draw the cursor into the captured frame so it gets blurred as well
            if (cvis && curSRV2) {
                ctx->OMSetRenderTargets(1, frames[idx].rtv.GetAddressOf(), nullptr);
                D3D11_VIEWPORT vp = {(float)cpos.x, (float)cpos.y, (float)cw, (float)ch, 0.f, 1.f};
                ctx->RSSetViewports(1, &vp);
                ctx->PSSetShader(psCur.Get(), nullptr, 0);
                ctx->PSSetShaderResources(1, 1, curSRV2.GetAddressOf());
                ctx->OMSetBlendState(alphaBlend.Get(), nullptr, 0xFFFFFFFF);
                ctx->Draw(3, 0);
                ctx->PSSetShaderResources(0, 3, nullSRV);
                ctx->OMSetRenderTargets(0, nullptr, nullptr);
                ctx->OMSetBlendState(nullptr, nullptr, 0xFFFFFFFF);
            }
        } else if (hr == DXGI_ERROR_WAIT_TIMEOUT) {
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
            int meff = 1;
            if (prevValid && dt > 0.0 && dt <= 200.0)
                meff = std::min(fg, (int)std::floor(dt / vsyncMs + 0.3));

            if (meff >= 2) {
                int im[4] = {0, 0, W, H};
                if (g.focusOnly) { UpdateFocusRect(r, focus); memcpy(im, focus, sizeof(im)); }

                CB1Data c = {};
                c.radius = g.quality ? 8 : 6; c.stride = g.quality ? 1 : 2;
                c.lowSize[0] = (int)LW; c.lowSize[1] = (int)LH;
                c.invSize[0] = 1.f / (float)TW; c.invSize[1] = 1.f / (float)TH;
                c.invBlk[0] = 1.f / (float)(BW * 32); c.invBlk[1] = 1.f / (float)(BH * 32);
                memcpy(c.mask, im, sizeof(im));
                ctx->UpdateSubresource(cb1.Get(), 0, nullptr, &c, 0, 0);
                pass(mvt.rtv.Get(), BW, BH, psME.Get(), luma[lc ^ 1].srv.Get(), luma[lc].srv.Get(), nullptr);

                for (int k = 1; k < meff && !g_quit; ++k) {
                    c.tt = (float)k / (float)meff;
                    ctx->UpdateSubresource(cb1.Get(), 0, nullptr, &c, 0, 0);
                    pass(interp.rtv.Get(), TW, TH, psInterp.Get(),
                         frames[prevIdx].srv.Get(), frames[idx].srv.Get(), mvt.srv.Get());
                    if (!presentBlend(interp.srv.Get(), 1)) break;
                }
                if (restart) break;
            }
            prevValid = true;
        }

        // ---- the real frame (or the last one again while the screen is idle)
        if (!presentBlend(frames[idx].srv.Get(), fg > 1 ? 1u : (UINT)g.rate.load())) break;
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

// ------------------------------------------------------------------ main UI
enum { ID_ENABLE = 1, ID_STR, ID_QUAL, ID_RATE, ID_AUTO, ID_PAUSE, ID_FOCUS, ID_FG, IDM_SHOW = 100, IDM_TOGGLE, IDM_EXIT, HK_TOGGLE = 1 };
static const UINT WM_TRAY = WM_APP + 1;
static HWND hEnable, hStr, hStrLbl, hQual, hRate, hAuto, hPause, hFocus, hFg, hFgLbl;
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
    HWND h = CreateWindowExW(0, L"MBMain", L"Motion Blur + Frame Gen",
                             WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX,
                             CW_USEDEFAULT, CW_USEDEFAULT, 360, 420, nullptr, nullptr, inst, nullptr);
    ShowWindow(h, SW_SHOW);

    std::thread rt(RenderThread);
    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) { TranslateMessage(&m); DispatchMessageW(&m); }
    g_quit = true;
    rt.join();
    SaveCfg();
    if (mtx) CloseHandle(mtx);
    return 0;
}
