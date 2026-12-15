// boomer for Windows: zoom into a screenshot of the desktop, pixelated.
// Drag = pan, Alt+drag = draw, Ctrl+Z = undo, Ctrl+C = copy view, wheel = zoom,
// F = flashlight, Ctrl+wheel = flashlight size, 0 = reset, Q/Esc = quit.
// `boomer --daemon [--hotkey=Win+Shift+Z] [--gdi]` stays in the tray and pops up on the hotkey.
#define WIN32_LEAN_AND_MEAN
#define COBJMACROS
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_2.h>
#include <d3dcompiler.h>
#include <dwmapi.h>
#include <shlobj.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <shellapi.h>
#include <limits.h>
#include "version.h"
#include "update.h"
#include "resource.h"

static int sw, sh, sx, sy;           // virtual screen size/origin
static HDC hdcImg, hdcDim, hdcBack;  // screenshot, darkened screenshot, back buffer
static HDC hdcOrig;                  // unmarked screenshot, saved on the first stroke for undo
static DWORD *img, *dim, *back, *orig;
static int daemon;
static int force_gdi;               // --gdi forces the fast GDI renderer instead of D3D11
static int cpu_img_valid;           // 1 when `img` holds the current screenshot (+ marks)
static int dim_brightness = -1;     // integer multiplier used for the cached pixels
static double scale = 1;             // zoom
static double vx, vy;                // image point shown at window (0,0)
static int mx, my;                   // cursor in client coords
static int dragging, flashlight, closing; // closing = animating back to 1:1 before hiding
static int drawing;                 // gesture mode selected on button-down
static int repaint_pending;         // coalesce input updates until the next display frame
static double shade;                 // flashlight darkness, animated 0..1 towards `flashlight`
static double radius = 200;

#define INK_COLOR RGB(255, 64, 64)

// Undo history: every painted segment in image coordinates, grouped into strokes.
typedef struct { int x0, y0, x1, y1, width; } Seg;
static Seg *segs;
static int nsegs, segcap;
static int *strokes;                 // index of each stroke's first segment
static int nstrokes, strokecap;
static int new_stroke;               // the next recorded segment starts a stroke

// Tray icon and hotkey configuration (daemon mode).
#define WM_TRAY (WM_APP + 1)
#define IDM_ZOOM 1001
#define IDM_STARTUP 1002
#define IDM_UPDATE 1003
#define IDM_EXIT 1004
#define IDM_HOTKEY 1005
#define WM_UPDATE_REQUEST (WM_APP + 3)
#define SETTINGS_KEY L"Software\\Boomer"
#define DAEMON_CLASS L"boomer-daemon"
static UINT hotkey_mods = MOD_WIN | MOD_SHIFT;
static UINT hotkey_vk = 'Z';
static wchar_t hotkey_label[64] = L"Win+Shift+Z";
static int hotkey_override;
static int hotkey_id = 1;
static int update_busy;
static HICON tray_icon;
static int tray_added;
static UINT wm_taskbar_created;

// Transient HUD toast and shared UI GDI objects (reused across frames).
static HFONT hud_font;
static HBRUSH hud_bg_brush;
static HPEN hud_border_pen;
static wchar_t toast_text[64];
static ULONGLONG toast_until;
static int toast_dirty;

// Monitor layout snapshot collected per popup for targeted GDI fallback.
typedef struct { int x, y, w, h, captured; } MonRect;
static MonRect mons[16];
static int nmons;

// D3D11 zero-copy renderer state (shaders kept on daemon; frame resources freed on hide).
typedef struct {
    float screen_w, screen_h;
    float vx, vy;
    float mx, my;
    float inv_scale;
    float shade;
    float radius;
    float toast_on;
    float pad0, pad1;
    float toast_x, toast_y, toast_w, toast_h;
} GpuParams;
typedef char check_gpu_params_size[(sizeof(GpuParams) % 16 == 0) ? 1 : -1];

#define TOAST_MAX_W 512
#define TOAST_MAX_H 64
static ID3D11Device *gpu_dev;
static ID3D11DeviceContext *gpu_ctx;
static ID3D11VertexShader *gpu_vs;
static ID3D11PixelShader *gpu_ps;
static ID3D11Buffer *gpu_cb;
static ID3D11SamplerState *gpu_samp;
static ID3D11RasterizerState *gpu_rs;
static IDXGISwapChain1 *gpu_sc;
static ID3D11RenderTargetView *gpu_rtv;
static ID3D11Texture2D *gpu_tex;
static ID3D11RenderTargetView *gpu_tex_rtv;
static ID3D11ShaderResourceView *gpu_srv;
static ID3D11Texture2D *gpu_toast_tex;
static ID3D11ShaderResourceView *gpu_toast_srv;
static HDC hdcToast;
static DWORD *toast_bits;
static int toast_x, toast_y, toast_w, toast_h;
static int gpu_active;              // 1 while a popup renders through D3D11
static int gpu_ready;               // 1 once shaders + pipeline objects are compiled
static const char BOOMER_HLSL[] =
    "cbuffer P : register(b0) {\n"
    "    float2 screen_size; float2 view_origin;\n"
    "    float2 cursor; float inv_scale; float shade;\n"
    "    float radius; float toast_on; float2 pad0;\n"
    "    float4 toast_rect;\n"
    "};\n"
    "Texture2D img_tex : register(t0);\n"
    "Texture2D toast_tex : register(t1);\n"
    "SamplerState point_samp : register(s0);\n"
    "struct VsOut { float4 pos : SV_Position; };\n"
    "VsOut vs_main(uint id : SV_VertexID) {\n"
    "    VsOut o;\n"
    "    o.pos = float4((id == 2) ? 3.0 : -1.0, (id == 1) ? 3.0 : -1.0, 0.0, 1.0);\n"
    "    return o;\n"
    "}\n"
    "float4 ps_main(VsOut i) : SV_Target {\n"
    "    float2 px = i.pos.xy;\n"
    "    float2 xy = view_origin + px * inv_scale;\n"
    "    float3 col = float3(0.0, 0.0, 0.0);\n"
    "    if (xy.x >= 0.0 && xy.y >= 0.0 && xy.x < screen_size.x && xy.y < screen_size.y) {\n"
    "        col = img_tex.SampleLevel(point_samp, xy / screen_size, 0.0).rgb;\n"
    "        if (shade > 0.0) {\n"
    "            float2 d = px - cursor;\n"
    "            float dist = sqrt(dot(d, d));\n"
    "            float inside = 1.0 - smoothstep(max(radius - 1.0, 0.0), radius + 0.5, dist);\n"
    "            float dim_k = (256.0 - shade * 192.0) / 256.0;\n"
    "            col *= lerp(dim_k, 1.0, inside);\n"
    "        }\n"
    "    }\n"
    "    if (toast_on > 0.5) {\n"
    "        float2 rel = (px - toast_rect.xy) / toast_rect.zw;\n"
    "        if (rel.x >= 0.0 && rel.y >= 0.0 && rel.x <= 1.0 && rel.y <= 1.0) {\n"
    "            float4 t = toast_tex.SampleLevel(point_samp, rel, 0.0);\n"
    "            col = lerp(col, t.rgb, t.a);\n"
    "        }\n"
    "    }\n"
    "    return float4(col, 1.0);\n"
    "}\n";

static void gpu_shutdown(void);
static void gpu_release_frame(void);
static int ensure_cpu_img(void);
static void gpu_upload_rect(int x, int y, int w, int h);

// One Desktop Duplication per monitor; works for fullscreen games where GDI sees black.
typedef struct {
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    IDXGIOutputDuplication *dup;
    ID3D11Texture2D *stage;
    int x, y, fresh;
} Dup;
static Dup dups[16];
static int ndups;
// D3D device per GPU, kept across popups: creating one takes ~170ms, the rest ~10ms.
static struct { LUID luid; ID3D11Device *dev; ID3D11DeviceContext *ctx; int used; } devs[8];
static int ndevs;

static void drop_dev(int i) {
    if (gpu_dev && devs[i].dev == gpu_dev) gpu_shutdown();
    ID3D11DeviceContext_Release(devs[i].ctx);
    ID3D11Device_Release(devs[i].dev);
    devs[i] = devs[--ndevs];
}

static void drop_removed_devs(void) {
    for (int i = ndevs; i-- > 0;)
        if (ID3D11Device_GetDeviceRemovedReason(devs[i].dev) != S_OK) drop_dev(i);
}

static int get_device(IDXGIAdapter1 *a, ID3D11Device **dev, ID3D11DeviceContext **ctx) {
    DXGI_ADAPTER_DESC1 ad;
    int i;
    if (FAILED(IDXGIAdapter1_GetDesc1(a, &ad))) return 0;
    for (i = 0; i < ndevs; i++)
        if (!memcmp(&devs[i].luid, &ad.AdapterLuid, sizeof(LUID))) break;
    if (i < ndevs && ID3D11Device_GetDeviceRemovedReason(devs[i].dev) != S_OK) { // driver reset
        drop_dev(i);
        i = ndevs;
    }
    if (i == ndevs) {
        if (ndevs == 8 || FAILED(D3D11CreateDevice((IDXGIAdapter *)a, D3D_DRIVER_TYPE_UNKNOWN, NULL, 0, NULL, 0,
                                                   D3D11_SDK_VERSION, &devs[i].dev, NULL, &devs[i].ctx)))
            return 0;
        devs[i].luid = ad.AdapterLuid;
        ndevs++;
    }
    devs[i].used = 1;
    *dev = devs[i].dev;
    *ctx = devs[i].ctx;
    return 1;
}

static void discover_devices(void) {
    IDXGIFactory1 *factory;
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&factory))) return;
    for (UINT i = 0; ; i++) {
        IDXGIAdapter1 *adapter;
        if (FAILED(IDXGIFactory1_EnumAdapters1(factory, i, &adapter))) break;
        for (UINT j = 0; ; j++) {
            IDXGIOutput *output;
            if (FAILED(IDXGIAdapter1_EnumOutputs(adapter, j, &output))) break;
            DXGI_OUTPUT_DESC desc;
            if (SUCCEEDED(IDXGIOutput_GetDesc(output, &desc)) &&
                desc.AttachedToDesktop && desc.Rotation <= DXGI_MODE_ROTATION_IDENTITY) {
                ID3D11Device *dev;
                ID3D11DeviceContext *ctx;
                get_device(adapter, &dev, &ctx);
            }
            IDXGIOutput_Release(output);
        }
        IDXGIAdapter1_Release(adapter);
    }
    IDXGIFactory1_Release(factory);
}

static HDC make_dib(int w, int h, DWORD **bits) {
    if (w <= 0 || h <= 0) { *bits = NULL; return NULL; }
    BITMAPINFO bi = {{sizeof(BITMAPINFOHEADER), w, -h, 1, 32, BI_RGB}};
    HDC dc = CreateCompatibleDC(NULL);
    HBITMAP bitmap;
    HGDIOBJ old;
    *bits = NULL;
    if (!dc) return NULL;
    bitmap = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void **)bits, NULL, 0);
    old = bitmap ? SelectObject(dc, bitmap) : NULL;
    if (!old || old == HGDI_ERROR) {
        if (bitmap) DeleteObject(bitmap);
        DeleteDC(dc);
        *bits = NULL;
        return NULL;
    }
    return dc;
}

static void free_dib(HDC dc) {
    if (!dc) return;
    HGDIOBJ b = GetCurrentObject(dc, OBJ_BITMAP);
    DeleteDC(dc);
    DeleteObject(b);
}

static void free_bufs(void) {
    gpu_release_frame();
    free_dib(hdcImg); free_dib(hdcDim); free_dib(hdcBack); free_dib(hdcOrig);
    hdcImg = hdcDim = hdcBack = hdcOrig = NULL;
    img = dim = back = orig = NULL;
    cpu_img_valid = 0;
    sw = sh = 0;
    repaint_pending = 0;
    toast_until = 0;
    toast_dirty = 0;
    // Marks belong to one screenshot.
    free(segs); free(strokes);
    segs = NULL; strokes = NULL;
    nsegs = segcap = nstrokes = strokecap = new_stroke = 0;
}

static void open_dups(void);
static void close_dups(void);

static void gpu_release_frame(void) {
    if (gpu_ctx) {
        ID3D11ShaderResourceView *null_srvs[2] = {NULL, NULL};
        ID3D11RenderTargetView *null_rtv = NULL;
        ID3D11DeviceContext_PSSetShaderResources(gpu_ctx, 0, 2, null_srvs);
        ID3D11DeviceContext_OMSetRenderTargets(gpu_ctx, 1, &null_rtv, NULL);
    }
    if (gpu_toast_srv) { ID3D11ShaderResourceView_Release(gpu_toast_srv); gpu_toast_srv = NULL; }
    if (gpu_toast_tex) { ID3D11Texture2D_Release(gpu_toast_tex); gpu_toast_tex = NULL; }
    if (hdcToast) { free_dib(hdcToast); hdcToast = NULL; toast_bits = NULL; }
    toast_w = toast_h = 0;
    if (gpu_srv) { ID3D11ShaderResourceView_Release(gpu_srv); gpu_srv = NULL; }
    if (gpu_tex_rtv) { ID3D11RenderTargetView_Release(gpu_tex_rtv); gpu_tex_rtv = NULL; }
    if (gpu_tex) { ID3D11Texture2D_Release(gpu_tex); gpu_tex = NULL; }
    if (gpu_rtv) { ID3D11RenderTargetView_Release(gpu_rtv); gpu_rtv = NULL; }
    if (gpu_sc) { IDXGISwapChain1_Release(gpu_sc); gpu_sc = NULL; }
    if (gpu_ctx) ID3D11DeviceContext_Flush(gpu_ctx);
    gpu_active = 0;
}

static void gpu_shutdown(void) {
    gpu_release_frame();
    if (gpu_rs) { ID3D11RasterizerState_Release(gpu_rs); gpu_rs = NULL; }
    if (gpu_samp) { ID3D11SamplerState_Release(gpu_samp); gpu_samp = NULL; }
    if (gpu_cb) { ID3D11Buffer_Release(gpu_cb); gpu_cb = NULL; }
    if (gpu_ps) { ID3D11PixelShader_Release(gpu_ps); gpu_ps = NULL; }
    if (gpu_vs) { ID3D11VertexShader_Release(gpu_vs); gpu_vs = NULL; }
    if (gpu_ctx) { ID3D11DeviceContext_Release(gpu_ctx); gpu_ctx = NULL; }
    if (gpu_dev) { ID3D11Device_Release(gpu_dev); gpu_dev = NULL; }
    gpu_ready = 0;
}

static int gpu_ensure_device(void) {
    if (force_gdi) return 0;
    if (gpu_ready && gpu_dev && ID3D11Device_GetDeviceRemovedReason(gpu_dev) == S_OK) return 1;
    gpu_shutdown();
    drop_removed_devs();
    if (ndevs == 0) discover_devices();
    if (ndevs == 0) return 0;
    if (ID3D11Device_GetDeviceRemovedReason(devs[0].dev) != S_OK) return 0;

    ID3DBlob *vsb = NULL, *psb = NULL, *err = NULL;
    HRESULT hr = D3DCompile(BOOMER_HLSL, sizeof(BOOMER_HLSL) - 1, NULL, NULL, NULL,
                            "vs_main", "vs_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &vsb, &err);
    if (err) { ID3D10Blob_Release(err); err = NULL; }
    if (FAILED(hr) || !vsb) return 0;
    hr = D3DCompile(BOOMER_HLSL, sizeof(BOOMER_HLSL) - 1, NULL, NULL, NULL,
                    "ps_main", "ps_4_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &psb, &err);
    if (err) { ID3D10Blob_Release(err); err = NULL; }
    if (FAILED(hr) || !psb) { ID3D10Blob_Release(vsb); return 0; }

    gpu_dev = devs[0].dev; ID3D11Device_AddRef(gpu_dev);
    gpu_ctx = devs[0].ctx; ID3D11DeviceContext_AddRef(gpu_ctx);

    D3D11_BUFFER_DESC cbd = {0};
    cbd.ByteWidth = sizeof(GpuParams);
    cbd.Usage = D3D11_USAGE_DEFAULT;
    cbd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;

    D3D11_SAMPLER_DESC sd = {0};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;

    D3D11_RASTERIZER_DESC rd = {0};
    rd.FillMode = D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;

    int ok = SUCCEEDED(ID3D11Device_CreateVertexShader(gpu_dev, ID3D10Blob_GetBufferPointer(vsb), ID3D10Blob_GetBufferSize(vsb), NULL, &gpu_vs)) &&
             SUCCEEDED(ID3D11Device_CreatePixelShader(gpu_dev, ID3D10Blob_GetBufferPointer(psb), ID3D10Blob_GetBufferSize(psb), NULL, &gpu_ps)) &&
             SUCCEEDED(ID3D11Device_CreateBuffer(gpu_dev, &cbd, NULL, &gpu_cb)) &&
             SUCCEEDED(ID3D11Device_CreateSamplerState(gpu_dev, &sd, &gpu_samp)) &&
             SUCCEEDED(ID3D11Device_CreateRasterizerState(gpu_dev, &rd, &gpu_rs));
    ID3D10Blob_Release(vsb);
    ID3D10Blob_Release(psb);
    if (!ok) { gpu_shutdown(); return 0; }
    gpu_ready = 1;
    return 1;
}

static int gpu_init_frame(HWND w) {
    if (!gpu_ensure_device() || sw <= 0 || sh <= 0) return 0;
    IDXGIDevice *dxgi_dev = NULL;
    IDXGIAdapter *adapter = NULL;
    IDXGIFactory2 *factory2 = NULL;
    ID3D11Texture2D *back_tex = NULL;
    int ok = 0;

    if (FAILED(ID3D11Device_QueryInterface(gpu_dev, &IID_IDXGIDevice, (void **)&dxgi_dev))) goto done;
    if (FAILED(IDXGIDevice_GetAdapter(dxgi_dev, &adapter))) goto done;
    if (FAILED(IDXGIAdapter_GetParent(adapter, &IID_IDXGIFactory2, (void **)&factory2))) goto done;

    DXGI_SWAP_CHAIN_DESC1 scd = {0};
    scd.Width = (UINT)sw;
    scd.Height = (UINT)sh;
    scd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    scd.SampleDesc.Count = 1;
    scd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scd.BufferCount = 2;
    scd.Scaling = DXGI_SCALING_STRETCH;
    scd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    if (FAILED(IDXGIFactory2_CreateSwapChainForHwnd(factory2, (IUnknown *)gpu_dev, w, &scd, NULL, NULL, &gpu_sc))) goto done;
    factory2->lpVtbl->MakeWindowAssociation(factory2, w, DXGI_MWA_NO_ALT_ENTER);
    if (FAILED(IDXGISwapChain1_GetBuffer(gpu_sc, 0, &IID_ID3D11Texture2D, (void **)&back_tex))) goto done;
    if (FAILED(ID3D11Device_CreateRenderTargetView(gpu_dev, (ID3D11Resource *)back_tex, NULL, &gpu_rtv))) goto done;

    D3D11_TEXTURE2D_DESC td = {0};
    td.Width = (UINT)sw;
    td.Height = (UINT)sh;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    if (FAILED(ID3D11Device_CreateTexture2D(gpu_dev, &td, NULL, &gpu_tex))) goto done;
    if (FAILED(ID3D11Device_CreateShaderResourceView(gpu_dev, (ID3D11Resource *)gpu_tex, NULL, &gpu_srv))) goto done;
    if (FAILED(ID3D11Device_CreateRenderTargetView(gpu_dev, (ID3D11Resource *)gpu_tex, NULL, &gpu_tex_rtv))) goto done;
    gpu_active = 1;
    ok = 1;
done:
    if (back_tex) ID3D11Texture2D_Release(back_tex);
    if (factory2) IDXGIFactory2_Release(factory2);
    if (adapter) IDXGIAdapter_Release(adapter);
    if (dxgi_dev) IDXGIDevice_Release(dxgi_dev);
    if (!ok) gpu_release_frame();
    return ok;
}

static void gpu_unbind_srvs(void) {
    if (gpu_ctx) {
        ID3D11ShaderResourceView *null_srvs[2] = {NULL, NULL};
        ID3D11DeviceContext_PSSetShaderResources(gpu_ctx, 0, 2, null_srvs);
    }
}

static void gpu_upload_rect(int x, int y, int w, int h) {
    if (!gpu_active || !gpu_tex || !img) return;
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > sw) w = sw - x;
    if (y + h > sh) h = sh - y;
    if (w <= 0 || h <= 0) return;
    gpu_unbind_srvs();
    D3D11_BOX box = {(UINT)x, (UINT)y, 0, (UINT)(x + w), (UINT)(y + h), 1};
    ID3D11DeviceContext_UpdateSubresource(gpu_ctx, (ID3D11Resource *)gpu_tex, 0, &box,
                                          img + (size_t)y * (size_t)sw + (size_t)x, (UINT)sw * 4, 0);
}

static int ensure_cpu_img(void) {
    if (!hdcImg) {
        hdcImg = make_dib(sw, sh, &img);
        if (!hdcImg) return 0;
    }
    if (cpu_img_valid) return 1;
    if (!gpu_active || !gpu_tex) return 0;
    D3D11_TEXTURE2D_DESC td = {0};
    ID3D11Texture2D_GetDesc(gpu_tex, &td);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    td.MiscFlags = 0;
    ID3D11Texture2D *stage = NULL;
    if (FAILED(ID3D11Device_CreateTexture2D(gpu_dev, &td, NULL, &stage))) return 0;
    ID3D11DeviceContext_CopyResource(gpu_ctx, (ID3D11Resource *)stage, (ID3D11Resource *)gpu_tex);
    D3D11_MAPPED_SUBRESOURCE map;
    int ok = 0;
    if (SUCCEEDED(ID3D11DeviceContext_Map(gpu_ctx, (ID3D11Resource *)stage, 0, D3D11_MAP_READ, 0, &map))) {
        size_t row_bytes = (size_t)sw * 4;
        for (int y = 0; y < sh; y++) {
            memcpy(img + (size_t)y * (size_t)sw, (const BYTE *)map.pData + (size_t)y * map.RowPitch, row_bytes);
        }
        ID3D11DeviceContext_Unmap(gpu_ctx, (ID3D11Resource *)stage, 0);
        cpu_img_valid = 1;
        ok = 1;
    }
    ID3D11Texture2D_Release(stage);
    return ok;
}

static BOOL CALLBACK collect_monitor(HMONITOR mon, HDC dc, LPRECT rect, LPARAM data) {
    UNREFERENCED_PARAMETER(mon);
    UNREFERENCED_PARAMETER(dc);
    UNREFERENCED_PARAMETER(data);
    if (rect && nmons < (int)_countof(mons)) {
        MonRect *m = &mons[nmons++];
        m->x = rect->left;
        m->y = rect->top;
        m->w = rect->right - rect->left;
        m->h = rect->bottom - rect->top;
        m->captured = 0;
    }
    return TRUE;
}

static int monitors_cover_virtual(void) {
    size_t area = 0;
    size_t total = (size_t)sw * (size_t)sh;
    for (int i = 0; i < nmons; i++) {
        int x0 = mons[i].x - sx, y0 = mons[i].y - sy;
        if (x0 < 0 || y0 < 0 || x0 >= sw || y0 >= sh) continue;
        int cw = min(mons[i].w, sw - x0), ch = min(mons[i].h, sh - y0);
        if (cw > 0 && ch > 0) area += (size_t)cw * (size_t)ch;
    }
    return nmons > 0 && area >= total;
}

static void mark_monitor_captured(int x, int y, int w, int h) {
    for (int i = 0; i < nmons; i++) {
        if (mons[i].x == x && mons[i].y == y && mons[i].w == w && mons[i].h == h)
            mons[i].captured = 1;
    }
}

// Follow the current monitor layout: size the window to it and prepare GPU or GDI buffers.
// Buffers are always free here (hide frees them). Returns 0 if they could not be allocated.
static int fit_screen(HWND w) {
    sw = GetSystemMetrics(SM_CXVIRTUALSCREEN);
    sh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    sx = GetSystemMetrics(SM_XVIRTUALSCREEN);
    sy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    if (sw <= 0 || sh <= 0) return 0;
    nmons = 0;
    EnumDisplayMonitors(NULL, NULL, collect_monitor, 0);
    SetWindowPos(w, HWND_TOPMOST, sx, sy, sw, sh, SWP_NOACTIVATE);
    // Try D3D11 zero-copy path first; GDI DIBs are only allocated lazily if needed.
    if (!force_gdi) {
        if (gpu_init_frame(w)) return 1;
    }
    hdcImg = make_dib(sw, sh, &img);
    hdcBack = make_dib(sw, sh, &back);
    if (!hdcImg || !hdcBack) { free_bufs(); return 0; }
    SetStretchBltMode(hdcBack, COLORONCOLOR); // nearest neighbour = pixelated
    return 1;
}

static void close_dups(void) {
    for (int i = 0; i < ndups; i++) {
        if (dups[i].stage) ID3D11Texture2D_Release(dups[i].stage);
        IDXGIOutputDuplication_Release(dups[i].dup);
        ID3D11DeviceContext_Release(dups[i].ctx);
        ID3D11Device_Release(dups[i].dev);
    }
    ndups = 0;
}

static void open_dups(void) {
    IDXGIFactory1 *f;
    IDXGIAdapter1 *a;
    close_dups();
    if (FAILED(CreateDXGIFactory1(&IID_IDXGIFactory1, (void **)&f))) return;
    for (int i = 0; i < ndevs; i++) devs[i].used = 0;
    for (UINT i = 0; SUCCEEDED(IDXGIFactory1_EnumAdapters1(f, i, &a)); i++) {
        ID3D11Device *dev = NULL;
        ID3D11DeviceContext *ctx;
        IDXGIOutput *o;
        for (UINT j = 0; ndups < 16 && SUCCEEDED(IDXGIAdapter1_EnumOutputs(a, j, &o)); j++) {
            DXGI_OUTPUT_DESC od;
            IDXGIOutput1 *o1;
            if (FAILED(IDXGIOutput_GetDesc(o, &od))) { IDXGIOutput_Release(o); continue; }
            // shortcut: rotated monitors are left to the GDI capture; rotate the frame if anyone needs it.
            // Device only for GPUs with a monitor: one on a laptop's idle dGPU would keep it powered.
            if (od.AttachedToDesktop && od.Rotation <= DXGI_MODE_ROTATION_IDENTITY &&
                (dev || get_device(a, &dev, &ctx)) &&
                SUCCEEDED(IDXGIOutput_QueryInterface(o, &IID_IDXGIOutput1, (void **)&o1))) {
                Dup *d = &dups[ndups];
                HRESULT hr = IDXGIOutput1_DuplicateOutput(o1, (IUnknown *)dev, &d->dup);
                if (SUCCEEDED(hr)) {
                    d->dev = dev; ID3D11Device_AddRef(dev);
                    d->ctx = ctx; ID3D11DeviceContext_AddRef(ctx);
                    d->stage = NULL;
                    d->x = od.DesktopCoordinates.left;
                    d->y = od.DesktopCoordinates.top;
                    d->fresh = 1;
                    ndups++;
                }
                IDXGIOutput1_Release(o1);
            }
            IDXGIOutput_Release(o);
        }
        IDXGIAdapter1_Release(a);
    }
    IDXGIFactory1_Release(f);
    // GPU lost its monitors (unplugged): let it power down. Backwards, as drop_dev swaps in the last entry.
    for (int i = ndevs; i-- > 0;)
        if (!devs[i].used) drop_dev(i);
}

// Clamp a tw x th frame at (x0,y0) to a bw x bh buffer; returns 0 if nothing of it is inside.
// The frame can be a different size than the desktop mid mode-switch, or lie outside
// our buffer if a monitor was added while open (layout is re-read on next popup).
static int clip(int x0, int y0, int tw, int th, int bw, int bh, int *w, int *h) {
    *w = min(tw, bw - x0);
    *h = min(th, bh - y0);
    return x0 >= 0 && y0 >= 0 && *w > 0 && *h > 0;
}

// Copy one screenshot per output; uses VRAM->VRAM zero-copy on the active GPU device.
static int copy_frame(Dup *d, ID3D11Texture2D *tex) {
    D3D11_TEXTURE2D_DESC td;
    D3D11_MAPPED_SUBRESOURCE map;
    int x0 = d->x - sx, y0 = d->y - sy, w, h;
    ID3D11Texture2D_GetDesc(tex, &td);
    if (td.Format != DXGI_FORMAT_B8G8R8A8_UNORM || td.Width > (UINT)INT_MAX || td.Height > (UINT)INT_MAX ||
        !clip(x0, y0, (int)td.Width, (int)td.Height, sw, sh, &w, &h)) return 0;
    if (gpu_active && gpu_tex && d->dev == gpu_dev) {
        gpu_unbind_srvs();
        D3D11_BOX src_box = {0, 0, 0, (UINT)w, (UINT)h, 1};
        ID3D11DeviceContext_CopySubresourceRegion(gpu_ctx, (ID3D11Resource *)gpu_tex, 0,
                                                (UINT)x0, (UINT)y0, 0, (ID3D11Resource *)tex, 0, &src_box);
        mark_monitor_captured(d->x, d->y, (int)td.Width, (int)td.Height);
        return 1;
    }
    if (!hdcImg) {
        hdcImg = make_dib(sw, sh, &img);
        if (!hdcImg) return 0;
    }
    if (!d->stage) {
        td.Usage = D3D11_USAGE_STAGING;
        td.BindFlags = 0;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        td.MiscFlags = 0;
        if (FAILED(ID3D11Device_CreateTexture2D(d->dev, &td, NULL, &d->stage))) return 0;
    }
    ID3D11DeviceContext_CopyResource(d->ctx, (ID3D11Resource *)d->stage, (ID3D11Resource *)tex);
    if (FAILED(ID3D11DeviceContext_Map(d->ctx, (ID3D11Resource *)d->stage, 0, D3D11_MAP_READ, 0, &map))) return 0;
    for (int y = 0; y < h; y++) {
        DWORD *dst = img + (size_t)(y0 + y) * (size_t)sw + (size_t)x0;
        const BYTE *src = (const BYTE *)map.pData + (size_t)y * map.RowPitch;
        memcpy(dst, src, (size_t)w * 4);
    }
    ID3D11DeviceContext_Unmap(d->ctx, (ID3D11Resource *)d->stage, 0);
    if (gpu_active) gpu_upload_rect(x0, y0, w, h);
    mark_monitor_captured(d->x, d->y, (int)td.Width, (int)td.Height);
    return 1;
}

// Share a 60 ms frame-wait budget across all outputs, keeping GDI on timeout.
static int grab(ULONGLONG deadline) {
    int captured = 0;
    for (int i = 0; i < ndups; i++) {
        Dup *d = &dups[i];
        DXGI_OUTDUPL_FRAME_INFO fi;
        IDXGIResource *res;
        ID3D11Texture2D *tex;
        HRESULT hr;
        ULONGLONG now = GetTickCount64();
        UINT timeout = now < deadline ? (UINT)min(deadline - now, 25) : 0;
        if (!d->fresh) continue;
        hr = IDXGIOutputDuplication_AcquireNextFrame(d->dup, timeout, &fi, &res);
        if (hr == DXGI_ERROR_WAIT_TIMEOUT) continue;
        if (FAILED(hr)) { d->fresh = 0; continue; } // retain the GDI fallback
        // 0 = no new image (cursor-only update, or the black first frame of a new duplication)
        if (fi.LastPresentTime.QuadPart &&
            SUCCEEDED(IDXGIResource_QueryInterface(res, &IID_ID3D11Texture2D, (void **)&tex))) {
            GdiFlush();
            if (copy_frame(d, tex)) { d->fresh = 0; captured = 1; }
            ID3D11Texture2D_Release(tex);
        }
        IDXGIResource_Release(res);
        IDXGIOutputDuplication_ReleaseFrame(d->dup);
    }
    return captured;
}

static int waiting(void) {
    for (int i = 0; i < ndups; i++)
        if (dups[i].fresh) return 1;
    return 0;
}

// Map the visible part of the image to integer source/dest rects so pixels stay crisp.
static int view_rect(int imgw, int winw, double v, double s, int *src0, int *srcw, int *dst0, int *dstw) {
    // Clip in floating point first: prolonged panning can put v outside int range.
    if (!isfinite(v) || !isfinite(s) || s <= 0 || imgw <= 0 || winw <= 0) return 0;
    double left = max(floor(v), 0), right = min(ceil(v + winw / s), imgw);
    if (right <= left) return 0;
    int a = (int)left, b = (int)right;
    if (b <= a) return 0;
    *src0 = a; *srcw = b - a;
    *dst0 = (int)lround((a - v) * s);
    *dstw = (int)lround((b - v) * s) - *dst0;
    return 1;
}

static int covers_screen(int dx, int dy, int dw, int dh, int bw, int bh) {
    return dx <= 0 && dy <= 0 && dx + dw >= bw && dy + dh >= bh;
}

// Compute up to 4 non-overlapping black border strips around (dx,dy,dw,dh) inside (0,0,bw,bh).
static int border_rects(int dx, int dy, int dw, int dh, int bw, int bh, RECT out[4]) {
    int n = 0;
    int l = max(dx, 0), t = max(dy, 0);
    int r = min(dx + dw, bw), b = min(dy + dh, bh);
    if (r <= l || b <= t) {
        if (bw > 0 && bh > 0) { RECT full = {0, 0, bw, bh}; out[n++] = full; }
        return n;
    }
    if (t > 0) { RECT top = {0, 0, bw, t}; out[n++] = top; }
    if (b < bh) { RECT bot = {0, b, bw, bh}; out[n++] = bot; }
    if (l > 0) { RECT left = {0, t, l, b}; out[n++] = left; }
    if (r < bw) { RECT right = {r, t, bw, b}; out[n++] = right; }
    return n;
}

static void clear_borders(HDC dst) {
    int x, w, dx, dw, y, h, dy, dh;
    if (!view_rect(sw, sw, vx, scale, &x, &w, &dx, &dw) ||
        !view_rect(sh, sh, vy, scale, &y, &h, &dy, &dh)) {
        PatBlt(dst, 0, 0, sw, sh, BLACKNESS);
        return;
    }
    if (covers_screen(dx, dy, dw, dh, sw, sh)) return;
    RECT strips[4];
    int n = border_rects(dx, dy, dw, dh, sw, sh, strips);
    for (int i = 0; i < n; i++)
        PatBlt(dst, strips[i].left, strips[i].top, strips[i].right - strips[i].left, strips[i].bottom - strips[i].top, BLACKNESS);
}

static void blit(HDC dst, HDC src) {
    int x, w, dx, dw, y, h, dy, dh;
    if (view_rect(sw, sw, vx, scale, &x, &w, &dx, &dw) &&
        view_rect(sh, sh, vy, scale, &y, &h, &dy, &dh))
        StretchBlt(dst, dx, dy, dw, dh, src, x, y, w, h, SRCCOPY);
}

// Zoom to s keeping the image point under the cursor fixed.
static void zoom_to(double s) {
    double ix = vx + mx / scale, iy = vy + my / scale;
    scale = min(max(s, 0.1), 200);
    vx = ix - mx / scale;
    vy = iy - my / scale;
}

static DWORD darken(DWORD pixel, DWORD brightness) {
    return ((pixel & 0xff00ff) * brightness >> 8 & 0xff00ff) |
           ((pixel & 0x00ff00) * brightness >> 8 & 0x00ff00);
}

// Non-aliasing loop so MSVC /O2 /arch:AVX2 auto-vectorizes across full 4K rows.
static void darken_buf(DWORD *__restrict dst, const DWORD *__restrict src, size_t count, DWORD brightness) {
    for (size_t i = 0; i < count; i++)
        dst[i] = ((src[i] & 0xff00ffu) * brightness >> 8 & 0xff00ffu) |
                 ((src[i] & 0x00ff00u) * brightness >> 8 & 0x00ff00u);
}

static void seg_dirty_rect(const Seg *s, int bw, int bh, int *rx, int *ry, int *rw, int *rh) {
    int pad = s->width + 2;
    int x0 = max(min(s->x0, s->x1) - pad, 0);
    int y0 = max(min(s->y0, s->y1) - pad, 0);
    int x1 = min(max(s->x0, s->x1) + pad + 1, bw);
    int y1 = min(max(s->y0, s->y1) + pad + 1, bh);
    *rx = x0; *ry = y0;
    *rw = max(x1 - x0, 0);
    *rh = max(y1 - y0, 0);
}

// Paint segments [from, to) into the screenshot, reusing the pen while width stays the same.
static void paint_segs(int from, int to) {
    HPEN pen = NULL;
    HGDIOBJ old = NULL;
    int width = 0;
    for (int i = from; i < to; i++) {
        Seg *s = &segs[i];
        if (!pen || s->width != width) {
            HPEN p = CreatePen(PS_SOLID, s->width, INK_COLOR);
            if (!p) continue;
            HGDIOBJ prev = SelectObject(hdcImg, p);
            if (!prev || prev == HGDI_ERROR) { DeleteObject(p); continue; }
            if (pen) DeleteObject(pen); // prev was our previous pen
            else old = prev;
            pen = p;
            width = s->width;
        }
        MoveToEx(hdcImg, s->x0, s->y0, NULL);
        LineTo(hdcImg, s->x1, s->y1);
        // LineTo excludes its final pixel; also make a click without movement visible.
        SetPixelV(hdcImg, s->x1, s->y1, INK_COLOR);
    }
    if (pen) {
        SelectObject(hdcImg, old);
        DeleteObject(pen);
        dim_brightness = -1;
    }
}

static int grow(void **p, int *cap, size_t size, int need) {
    void *q;
    int n;
    if (need <= *cap) return 1;
    if (*cap > INT_MAX / 2) return 0;
    n = max(*cap * 2, 256);
    q = realloc(*p, (size_t)n * size);
    if (!q) return 0;
    *p = q;
    *cap = n;
    return 1;
}

// Start an undoable stroke. The first one saves the unmarked screenshot to restore from.
static int begin_stroke(void) {
    if (gpu_active && !ensure_cpu_img()) return 0;
    if (!hdcImg) return 0;
    if (!hdcOrig) {
        hdcOrig = make_dib(sw, sh, &orig);
        if (!hdcOrig) return 0;
        if (!BitBlt(hdcOrig, 0, 0, sw, sh, hdcImg, 0, 0, SRCCOPY)) {
            free_dib(hdcOrig);
            hdcOrig = NULL;
            orig = NULL;
            return 0;
        }
    }
    new_stroke = 1;
    return 1;
}

// Remove the latest stroke: restore the unmarked screenshot and replay the remaining strokes.
static int undo_stroke(void) {
    if (!nstrokes || !hdcOrig || !hdcImg) return 0;
    nsegs = strokes[--nstrokes];
    new_stroke = 0;
    BitBlt(hdcImg, 0, 0, sw, sh, hdcOrig, 0, 0, SRCCOPY);
    paint_segs(0, nsegs);
    if (gpu_active) { GdiFlush(); gpu_upload_rect(0, 0, sw, sh); }
    dim_brightness = -1;
    return 1;
}

// Paint into the screenshot so marks naturally follow zoom/pan and the flashlight.
// Segments are only drawn once recorded, so everything on screen can be undone.
static void draw_line(int x0, int y0, int x1, int y1) {
    double ax = vx + x0 / scale, ay = vy + y0 / scale;
    double bx = vx + x1 / scale, by = vy + y1 / scale;
    int width = max(1, (int)lround(3 / scale));
    if (!hdcImg || !hdcOrig || !isfinite(ax) || !isfinite(ay) || !isfinite(bx) || !isfinite(by)) return;
    if (max(ax, bx) < -width || min(ax, bx) > sw + width ||
        max(ay, by) < -width || min(ay, by) > sh + width) return;
    // Leave room for the rounded endpoints and pen width before converting to GDI coordinates.
    if (min(ax, bx) < INT_MIN / 2 || max(ax, bx) > INT_MAX / 2 ||
        min(ay, by) < INT_MIN / 2 || max(ay, by) > INT_MAX / 2) return;
    if (!grow((void **)&segs, &segcap, sizeof(*segs), nsegs + 1) ||
        (new_stroke && !grow((void **)&strokes, &strokecap, sizeof(*strokes), nstrokes + 1))) return;
    if (new_stroke) { strokes[nstrokes++] = nsegs; new_stroke = 0; }
    Seg s = {(int)lround(ax), (int)lround(ay), (int)lround(bx), (int)lround(by), width};
    segs[nsegs++] = s;
    paint_segs(nsegs - 1, nsegs);
    if (gpu_active) {
        int rx, ry, rw, rh;
        GdiFlush();
        seg_dirty_rect(&s, sw, sh, &rx, &ry, &rw, &rh);
        gpu_upload_rect(rx, ry, rw, rh);
    }
}

static void show_toast(const wchar_t *msg) {
    wcsncpy_s(toast_text, _countof(toast_text), msg, _TRUNCATE);
    toast_until = GetTickCount64() + 1200;
    toast_dirty = 1;
}

static void render_scene(void) {
    if (!hdcBack || !hdcImg) return;
    clear_borders(hdcBack);
    if (shade == 0) { blit(hdcBack, hdcImg); return; }
    if (!hdcDim) {
        hdcDim = make_dib(sw, sh, &dim);
        if (!hdcDim) { blit(hdcBack, hdcImg); return; }
    }
    DWORD k = (DWORD)(256 - shade * 192); // 256 = 100%, 64 = 25% brightness
    // Different animation values can produce the same integer pixels.
    if (dim_brightness != (int)k) {
        GdiFlush(); // finish GDI access before touching DIB memory
        darken_buf(dim, img, (size_t)sh * (size_t)sw, k);
        dim_brightness = (int)k;
    }
    blit(hdcBack, hdcDim);
    HRGN r = CreateEllipticRgn(mx - (int)radius, my - (int)radius, mx + (int)radius, my + (int)radius);
    if (r) {
        SelectClipRgn(hdcBack, r);
        blit(hdcBack, hdcImg);
        SelectClipRgn(hdcBack, NULL);
        DeleteObject(r);
    }
}

static int copy_view_to_clipboard(HWND w) {
    if (sw <= 0 || sh <= 0) return 0;
    if (gpu_active && !ensure_cpu_img()) return 0;
    if (!hdcBack) {
        hdcBack = make_dib(sw, sh, &back);
        if (!hdcBack) return 0;
        SetStretchBltMode(hdcBack, COLORONCOLOR);
    }
    if (!back || !hdcImg) return 0;
    size_t row_bytes = (size_t)sw * 4;
    if ((size_t)sh > ((size_t)UINT_MAX - sizeof(BITMAPINFOHEADER)) / row_bytes) return 0;
    size_t img_bytes = row_bytes * (size_t)sh;
    render_scene();
    GdiFlush();
    HGLOBAL hmem = GlobalAlloc(GMEM_MOVEABLE, sizeof(BITMAPINFOHEADER) + img_bytes);
    if (!hmem) return 0;
    BYTE *ptr = (BYTE *)GlobalLock(hmem);
    if (!ptr) { GlobalFree(hmem); return 0; }
    BITMAPINFOHEADER bi = {0};
    bi.biSize = sizeof(bi);
    bi.biWidth = sw;
    bi.biHeight = sh; // bottom-up DIB for maximum app compatibility
    bi.biPlanes = 1;
    bi.biBitCount = 32;
    bi.biCompression = BI_RGB;
    bi.biSizeImage = (DWORD)img_bytes;
    memcpy(ptr, &bi, sizeof(bi));
    BYTE *dst = ptr + sizeof(bi);
    for (int y = 0; y < sh; y++)
        memcpy(dst + (size_t)y * row_bytes, back + (size_t)(sh - 1 - y) * sw, row_bytes);
    GlobalUnlock(hmem);
    if (!OpenClipboard(w)) { GlobalFree(hmem); return 0; }
    EmptyClipboard();
    if (!SetClipboardData(CF_DIB, hmem)) {
        CloseClipboard();
        GlobalFree(hmem);
        return 0;
    }
    CloseClipboard();
    return 1;
}

static void ensure_hud_font(void) {
    if (!hud_font) {
        hud_font = CreateFontW(-15, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                               DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                               CLEARTYPE_QUALITY, FIXED_PITCH | FF_MODERN, L"Consolas");
    }
}

static void ensure_hud_objects(void) {
    if (!hud_bg_brush) hud_bg_brush = CreateSolidBrush(RGB(24, 24, 28));
    if (!hud_border_pen) hud_border_pen = CreatePen(PS_SOLID, 1, RGB(80, 80, 92));
}

static void free_hud_objects(void) {
    if (hud_border_pen) { DeleteObject(hud_border_pen); hud_border_pen = NULL; }
    if (hud_bg_brush) { DeleteObject(hud_bg_brush); hud_bg_brush = NULL; }
    if (hud_font) { DeleteObject(hud_font); hud_font = NULL; }
}

static void draw_pill(HDC dc, int x, int y, int w, int h) {
    ensure_hud_objects();
    HGDIOBJ ob = hud_bg_brush ? SelectObject(dc, hud_bg_brush) : NULL;
    HGDIOBJ op = hud_border_pen ? SelectObject(dc, hud_border_pen) : NULL;
    RoundRect(dc, x, y, x + w, y + h, 10, 10);
    if (op && op != HGDI_ERROR) SelectObject(dc, op);
    if (ob && ob != HGDI_ERROR) SelectObject(dc, ob);
}

static void gpu_update_toast(void) {
    if (!gpu_active || !toast_dirty) return;
    toast_dirty = 0;
    if (gpu_toast_srv) { ID3D11ShaderResourceView_Release(gpu_toast_srv); gpu_toast_srv = NULL; }
    if (gpu_toast_tex) { ID3D11Texture2D_Release(gpu_toast_tex); gpu_toast_tex = NULL; }
    if (hdcToast) { free_dib(hdcToast); hdcToast = NULL; toast_bits = NULL; }
    toast_w = toast_h = 0;
    size_t tlen = wcslen(toast_text);
    if (!tlen) return;

    ensure_hud_font();
    HDC measure = CreateCompatibleDC(NULL);
    if (!measure) return;
    HGDIOBJ old_f = hud_font ? SelectObject(measure, hud_font) : NULL;
    SIZE sz = {0};
    GetTextExtentPoint32W(measure, toast_text, (int)tlen, &sz);
    if (old_f && old_f != HGDI_ERROR) SelectObject(measure, old_f);
    DeleteDC(measure);

    int pad_x = 14, pad_y = 7;
    int bw = min(max(sz.cx + pad_x * 2, 1), TOAST_MAX_W);
    int bh = min(max(sz.cy + pad_y * 2, 1), TOAST_MAX_H);
    hdcToast = make_dib(bw, bh, &toast_bits);
    if (!hdcToast || !toast_bits) return;
    memset(toast_bits, 0, (size_t)bw * (size_t)bh * sizeof(DWORD));
    draw_pill(hdcToast, 0, 0, bw, bh);
    old_f = hud_font ? SelectObject(hdcToast, hud_font) : NULL;
    int old_bk = SetBkMode(hdcToast, TRANSPARENT);
    COLORREF old_tc = SetTextColor(hdcToast, RGB(240, 240, 245));
    TextOutW(hdcToast, pad_x, pad_y, toast_text, (int)tlen);
    SetTextColor(hdcToast, old_tc);
    SetBkMode(hdcToast, old_bk);
    if (old_f && old_f != HGDI_ERROR) SelectObject(hdcToast, old_f);
    GdiFlush();
    // GDI zeroes the alpha byte: restore opaque alpha inside the pill, keep corners transparent.
    size_t npx = (size_t)bw * (size_t)bh;
    for (size_t i = 0; i < npx; i++)
        if ((toast_bits[i] & 0x00FFFFFFu) != 0) toast_bits[i] |= 0xFF000000u;

    D3D11_TEXTURE2D_DESC td = {0};
    td.Width = (UINT)bw;
    td.Height = (UINT)bh;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init = {toast_bits, (UINT)bw * 4, 0};
    if (SUCCEEDED(ID3D11Device_CreateTexture2D(gpu_dev, &td, &init, &gpu_toast_tex)) &&
        SUCCEEDED(ID3D11Device_CreateShaderResourceView(gpu_dev, (ID3D11Resource *)gpu_toast_tex, NULL, &gpu_toast_srv))) {
        int prim_w = GetSystemMetrics(SM_CXSCREEN);
        toast_x = max(-sx + (prim_w - bw) / 2, 8);
        toast_y = max(-sy + 20, 8);
        toast_w = bw;
        toast_h = bh;
    } else {
        if (gpu_toast_srv) { ID3D11ShaderResourceView_Release(gpu_toast_srv); gpu_toast_srv = NULL; }
        if (gpu_toast_tex) { ID3D11Texture2D_Release(gpu_toast_tex); gpu_toast_tex = NULL; }
    }
    free_dib(hdcToast); hdcToast = NULL; toast_bits = NULL;
}

static int capture_desktop_without_overlay(HWND w) {
    if (!hdcImg) hdcImg = make_dib(sw, sh, &img);
    if (!hdcImg) return 0;
    ShowWindow(w, SW_HIDE);
    DwmFlush();
    HDC screen = GetDC(NULL);
    int ok = screen && BitBlt(hdcImg, 0, 0, sw, sh, screen, sx, sy, SRCCOPY | CAPTUREBLT);
    if (screen) ReleaseDC(NULL, screen);
    ShowWindow(w, SW_SHOWNOACTIVATE);
    if (ok) cpu_img_valid = 1;
    else if (img) memset(img, 0, (size_t)sw * (size_t)sh * sizeof(*img));
    return ok;
}

static int gpu_render_present(HWND w) {
    if (!gpu_active || !gpu_sc || !gpu_rtv || !gpu_srv) return 0;
    int toast_live = toast_until && GetTickCount64() < toast_until;
    if (toast_live) gpu_update_toast();

    GpuParams params = {0};
    params.screen_w = (float)sw;
    params.screen_h = (float)sh;
    params.vx = (float)vx;
    params.vy = (float)vy;
    params.mx = (float)mx;
    params.my = (float)my;
    params.inv_scale = (float)(1.0 / scale);
    params.shade = (float)shade;
    params.radius = (float)radius;
    if (toast_live && gpu_toast_srv && toast_w > 0 && toast_h > 0) {
        params.toast_on = 1.0f;
        params.toast_x = (float)toast_x;
        params.toast_y = (float)toast_y;
        params.toast_w = (float)toast_w;
        params.toast_h = (float)toast_h;
    }
    ID3D11DeviceContext_UpdateSubresource(gpu_ctx, (ID3D11Resource *)gpu_cb, 0, NULL, &params, 0, 0);

    D3D11_VIEWPORT vp = {0.0f, 0.0f, (float)sw, (float)sh, 0.0f, 1.0f};
    ID3D11ShaderResourceView *srvs[2] = {gpu_srv, toast_live ? gpu_toast_srv : NULL};
    ID3D11DeviceContext_OMSetRenderTargets(gpu_ctx, 1, &gpu_rtv, NULL);
    ID3D11DeviceContext_RSSetViewports(gpu_ctx, 1, &vp);
    ID3D11DeviceContext_RSSetState(gpu_ctx, gpu_rs);
    ID3D11DeviceContext_IASetInputLayout(gpu_ctx, NULL);
    ID3D11DeviceContext_IASetPrimitiveTopology(gpu_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_VSSetShader(gpu_ctx, gpu_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(gpu_ctx, gpu_ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(gpu_ctx, 0, 1, &gpu_cb);
    ID3D11DeviceContext_PSSetSamplers(gpu_ctx, 0, 1, &gpu_samp);
    ID3D11DeviceContext_PSSetShaderResources(gpu_ctx, 0, 2, srvs);
    ID3D11DeviceContext_Draw(gpu_ctx, 3, 0);
    gpu_unbind_srvs();

    HRESULT hr = IDXGISwapChain1_Present(gpu_sc, 0, 0);
    if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET) {
        gpu_shutdown();
        drop_removed_devs();
        if (!cpu_img_valid) capture_desktop_without_overlay(w);
        if (!hdcBack) {
            hdcBack = make_dib(sw, sh, &back);
            if (hdcBack) SetStretchBltMode(hdcBack, COLORONCOLOR);
        }
        return 0;
    }
    return 1;
}

static void draw_hud(HDC dc) {
    if (!toast_until || GetTickCount64() >= toast_until) return;
    ensure_hud_font();
    HGDIOBJ old_font = hud_font ? SelectObject(dc, hud_font) : NULL;
    int old_bk = SetBkMode(dc, TRANSPARENT);
    COLORREF old_tc = SetTextColor(dc, RGB(240, 240, 245));

    SIZE sz = {0};
    GetTextExtentPoint32W(dc, toast_text, (int)wcslen(toast_text), &sz);
    int pad_x = 14, pad_y = 7;
    int boxw = sz.cx + pad_x * 2;
    int boxh = sz.cy + pad_y * 2;
    int prim_w = GetSystemMetrics(SM_CXSCREEN);
    int bx = -sx + (prim_w - boxw) / 2;
    int by = -sy + 20;
    if (bx < 8) bx = 8;
    if (by < 8) by = 8;
    draw_pill(dc, bx, by, boxw, boxh);
    TextOutW(dc, bx + pad_x, by + pad_y, toast_text, (int)wcslen(toast_text));

    SetTextColor(dc, old_tc);
    SetBkMode(dc, old_bk);
    if (old_font && old_font != HGDI_ERROR) SelectObject(dc, old_font);
}

static HICON create_tray_icon(void) {
    BITMAPINFO bi = {{sizeof(BITMAPINFOHEADER), 16, -16, 1, 32, BI_RGB}};
    DWORD *bits = NULL;
    HBITMAP color_bmp = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, (void **)&bits, NULL, 0);
    if (!color_bmp || !bits) {
        if (color_bmp) DeleteObject(color_bmp);
        return LoadIcon(NULL, IDI_APPLICATION);
    }
    memset(bits, 0, 16 * 16 * sizeof(DWORD));
    // Draw a crisp 16x16 magnifying glass (BGRA with alpha).
    for (int y = 0; y < 16; y++) {
        for (int x = 0; x < 16; x++) {
            double dx = x - 6.0, dy = y - 6.0;
            double d = hypot(dx, dy);
            if (d >= 3.2 && d <= 5.2) bits[y * 16 + x] = 0xFFFFFFFF;
            else if (d < 3.2) bits[y * 16 + x] = 0x55409CFF;
            else if (x >= 9 && y >= 9 && abs(x - y) <= 1 && x <= 14 && y <= 14)
                bits[y * 16 + x] = 0xFFFF4040;
        }
    }
    HBITMAP mask_bmp = CreateBitmap(16, 16, 1, 1, NULL);
    ICONINFO ii = { TRUE, 0, 0, mask_bmp, color_bmp };
    HICON icon = mask_bmp ? CreateIconIndirect(&ii) : NULL;
    if (mask_bmp) DeleteObject(mask_bmp);
    DeleteObject(color_bmp);
    return icon ? icon : LoadIcon(NULL, IDI_APPLICATION);
}

static void set_tray_icon(HWND w, DWORD action) {
    if (!daemon) return;
    if (!tray_icon) tray_icon = create_tray_icon();
    NOTIFYICONDATAW nid = {0};
    nid.cbSize = sizeof(nid);
    nid.hWnd = w;
    nid.uID = 1;
    nid.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    nid.uCallbackMessage = WM_TRAY;
    nid.hIcon = tray_icon;
    swprintf(nid.szTip, _countof(nid.szTip), L"boomer (%ls)", hotkey_label);
    if (Shell_NotifyIconW(action, &nid)) tray_added = 1;
}

static void remove_tray_icon(HWND w) {
    if (!tray_added) return;
    NOTIFYICONDATAW nid = {0};
    nid.cbSize = sizeof(nid);
    nid.hWnd = w;
    nid.uID = 1;
    Shell_NotifyIconW(NIM_DELETE, &nid);
    tray_added = 0;
}

static int get_startup_shortcut_path(wchar_t *out, size_t cap) {
    wchar_t dir[MAX_PATH];
    if (FAILED(SHGetFolderPathW(NULL, CSIDL_STARTUP, NULL, 0, dir))) return 0;
    return swprintf(out, cap, L"%ls\\boomer.lnk", dir) > 0;
}

static int is_startup_enabled(void) {
    wchar_t path[MAX_PATH];
    if (!get_startup_shortcut_path(path, _countof(path))) return 0;
    DWORD attr = GetFileAttributesW(path);
    return attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY);
}

static int write_setting(const wchar_t *name, DWORD type, const void *value, DWORD size) {
    HKEY key;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, SETTINGS_KEY, 0, NULL, 0, KEY_SET_VALUE, NULL, &key, NULL)
        != ERROR_SUCCESS) return 0;
    LSTATUS result = RegSetValueExW(key, name, 0, type, value, size);
    RegCloseKey(key);
    return result == ERROR_SUCCESS;
}

static int set_startup_shortcut(int enable) {
    wchar_t shortcut_path[MAX_PATH];
    if (!get_startup_shortcut_path(shortcut_path, _countof(shortcut_path))) return 0;
    if (!enable) return DeleteFileW(shortcut_path) || GetLastError() == ERROR_FILE_NOT_FOUND;

    wchar_t exe_path[MAX_PATH];
    DWORD len = GetModuleFileNameW(NULL, exe_path, _countof(exe_path));
    if (!len || len >= _countof(exe_path)) return 0;
    wchar_t dir_path[MAX_PATH];
    wcscpy_s(dir_path, _countof(dir_path), exe_path);
    wchar_t *slash = wcsrchr(dir_path, L'\\');
    if (slash) *slash = L'\0';

    HRESULT hr = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    int need_uninit = SUCCEEDED(hr);
    int ok = 0;
    IShellLinkW *sl = NULL;
    if (SUCCEEDED(CoCreateInstance(&CLSID_ShellLink, NULL, CLSCTX_INPROC_SERVER, &IID_IShellLinkW, (void **)&sl))) {
        IPersistFile *pf = NULL;
        if (SUCCEEDED(IShellLinkW_SetPath(sl, exe_path)) &&
            SUCCEEDED(IShellLinkW_SetArguments(sl, L"--daemon")) &&
            SUCCEEDED(IShellLinkW_SetWorkingDirectory(sl, dir_path)) &&
            SUCCEEDED(IShellLinkW_SetDescription(sl, L"boomer screen zoom daemon")) &&
            SUCCEEDED(IShellLinkW_QueryInterface(sl, &IID_IPersistFile, (void **)&pf))) {
            ok = SUCCEEDED(IPersistFile_Save(pf, shortcut_path, TRUE));
            IPersistFile_Release(pf);
        }
        IShellLinkW_Release(sl);
    }
    if (need_uninit) CoUninitialize();
    return ok;
}

static int toggle_startup(void) {
    DWORD enabled = !is_startup_enabled();
    if (!set_startup_shortcut(enabled)) return 0;
    if (write_setting(L"StartupEnabled", REG_DWORD, &enabled, sizeof(enabled))) return 1;
    set_startup_shortcut(!enabled);
    return 0;
}

static int parse_hotkey(const wchar_t *spec, UINT *mods_out, UINT *vk_out, wchar_t *label_out, size_t label_cap) {
    if (!spec || !*spec) return 0;
    UINT mods = 0, vk = 0;
    wchar_t key_name[24] = L"";
    const wchar_t *p = spec;
    while (*p) {
        while (*p == L' ' || *p == L'\t') p++;
        const wchar_t *start = p;
        while (*p && *p != L'+') p++;
        const wchar_t *end = p;
        while (end > start && (end[-1] == L' ' || end[-1] == L'\t')) end--;
        size_t len = (size_t)(end - start);
        if (len == 0 || len >= 24) return 0;
        wchar_t tok[24];
        for (size_t i = 0; i < len; i++) {
            wchar_t c = start[i];
            tok[i] = (c >= L'a' && c <= L'z') ? (wchar_t)(c - L'a' + L'A') : c;
        }
        tok[len] = L'\0';
        if (!wcscmp(tok, L"WIN") || !wcscmp(tok, L"SUPER")) mods |= MOD_WIN;
        else if (!wcscmp(tok, L"CTRL") || !wcscmp(tok, L"CONTROL")) mods |= MOD_CONTROL;
        else if (!wcscmp(tok, L"SHIFT")) mods |= MOD_SHIFT;
        else if (!wcscmp(tok, L"ALT")) mods |= MOD_ALT;
        else {
            if (vk) return 0; // only one primary key allowed
            if (len == 1 && ((tok[0] >= L'A' && tok[0] <= L'Z') || (tok[0] >= L'0' && tok[0] <= L'9'))) {
                vk = (UINT)tok[0];
                key_name[0] = tok[0]; key_name[1] = L'\0';
            } else if (tok[0] == L'F' && len >= 2 && len <= 3) {
                int fn = 0;
                for (size_t i = 1; i < len; i++) {
                    if (tok[i] < L'0' || tok[i] > L'9') return 0;
                    fn = fn * 10 + (tok[i] - L'0');
                }
                if (fn < 1 || fn > 24) return 0;
                vk = (UINT)(VK_F1 + fn - 1);
                swprintf(key_name, _countof(key_name), L"F%d", fn);
            } else if (!wcscmp(tok, L"SPACE")) { vk = VK_SPACE; wcscpy_s(key_name, _countof(key_name), L"Space"); }
            else if (!wcscmp(tok, L"TAB")) { vk = VK_TAB; wcscpy_s(key_name, _countof(key_name), L"Tab"); }
            else if (!wcscmp(tok, L"INSERT")) { vk = VK_INSERT; wcscpy_s(key_name, _countof(key_name), L"Insert"); }
            else if (!wcscmp(tok, L"DELETE")) { vk = VK_DELETE; wcscpy_s(key_name, _countof(key_name), L"Delete"); }
            else if (!wcscmp(tok, L"HOME")) { vk = VK_HOME; wcscpy_s(key_name, _countof(key_name), L"Home"); }
            else if (!wcscmp(tok, L"END")) { vk = VK_END; wcscpy_s(key_name, _countof(key_name), L"End"); }
            else return 0;
        }
        if (*p == L'+') {
            p++;
            if (!*p) return 0; // trailing '+'
        }
    }
    if (!mods || !vk) return 0;
    if (mods_out) *mods_out = mods;
    if (vk_out) *vk_out = vk;
    if (label_out && label_cap) {
        label_out[0] = L'\0';
        if (mods & MOD_WIN) wcscat_s(label_out, label_cap, L"Win+");
        if (mods & MOD_CONTROL) wcscat_s(label_out, label_cap, L"Ctrl+");
        if (mods & MOD_SHIFT) wcscat_s(label_out, label_cap, L"Shift+");
        if (mods & MOD_ALT) wcscat_s(label_out, label_cap, L"Alt+");
        wcscat_s(label_out, label_cap, key_name);
    }
    return 1;
}

static void load_hotkey(void) {
    wchar_t saved[64];
    DWORD size = sizeof(saved);
    if (RegGetValueW(HKEY_CURRENT_USER, SETTINGS_KEY, L"Hotkey", RRF_RT_REG_SZ, NULL, saved, &size) == ERROR_SUCCESS)
        parse_hotkey(saved, &hotkey_mods, &hotkey_vk, hotkey_label, _countof(hotkey_label));
}

static INT_PTR CALLBACK hotkey_dialog(HWND dialog, UINT message, WPARAM wp, LPARAM lp) {
    if (message == WM_INITDIALOG) {
        SetWindowLongPtrW(dialog, DWLP_USER, lp);
        SendDlgItemMessageW(dialog, IDC_HOTKEY, EM_SETLIMITTEXT, _countof(hotkey_label) - 1, 0);
        SetDlgItemTextW(dialog, IDC_HOTKEY, hotkey_label);
        return TRUE;
    }
    if (message != WM_COMMAND) return FALSE;
    if (LOWORD(wp) == IDCANCEL) {
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    }
    if (LOWORD(wp) != IDOK) return FALSE;
    HWND owner = (HWND)GetWindowLongPtrW(dialog, DWLP_USER);
    wchar_t input[64], label[64];
    UINT mods, vk;
    GetDlgItemTextW(dialog, IDC_HOTKEY, input, _countof(input));
    if (!parse_hotkey(input, &mods, &vk, label, _countof(label))) {
        MessageBoxW(dialog, L"Enter a modifier and a key, for example Ctrl+Alt+Z.", L"boomer", MB_ICONERROR);
        return TRUE;
    }
    int changed = mods != hotkey_mods || vk != hotkey_vk;
    int next_id = hotkey_id == 1 ? 2 : 1;
    if (changed && !RegisterHotKey(owner, next_id, mods | MOD_NOREPEAT, vk)) {
        MessageBoxW(dialog, L"That shortcut is already taken. Choose another combination.", L"boomer", MB_ICONERROR);
        return TRUE;
    }
    DWORD size = (DWORD)((wcslen(label) + 1) * sizeof(*label));
    if (!write_setting(L"Hotkey", REG_SZ, label, size)) {
        if (changed) UnregisterHotKey(owner, next_id);
        MessageBoxW(dialog, L"Could not save the shortcut.", L"boomer", MB_ICONERROR);
        return TRUE;
    }
    if (changed) {
        UnregisterHotKey(owner, hotkey_id);
        hotkey_id = next_id;
    }
    hotkey_mods = mods;
    hotkey_vk = vk;
    wcscpy_s(hotkey_label, _countof(hotkey_label), label);
    hotkey_override = 0;
    set_tray_icon(owner, NIM_MODIFY);
    EndDialog(dialog, IDOK);
    return TRUE;
}

static int start_update_request(HWND w, const wchar_t *tag) {
    if (update_busy) return 0;
    update_busy = update_start(w, tag);
    if (!update_busy) MessageBoxW(w, L"Could not start the update check.", L"boomer", MB_ICONERROR);
    return update_busy;
}

static int confirm_update(HWND w, const wchar_t *tag) {
    wchar_t message[160];
    swprintf(message, _countof(message), L"Boomer %ls is available (installed: v%ls).\nUpdate and restart?",
             tag, BOOMER_VERSION);
    return MessageBoxW(w, message, L"boomer", MB_YESNO | MB_ICONQUESTION) == IDYES;
}

static int apply_download(HWND w, const UpdateReply *reply) {
    if (reply->result != UPDATE_STAGED) {
        MessageBoxW(w, L"Could not download and verify this release. The installed version is unchanged.",
                    L"boomer", MB_ICONERROR);
        return 0;
    }
    wchar_t arguments[128] = L"";
    if (daemon) {
        if (hotkey_override && force_gdi) swprintf(arguments, _countof(arguments), L"--daemon --gdi --hotkey=%ls", hotkey_label);
        else if (hotkey_override) swprintf(arguments, _countof(arguments), L"--daemon --hotkey=%ls", hotkey_label);
        else if (force_gdi) wcscpy_s(arguments, _countof(arguments), L"--daemon --gdi");
        else wcscpy_s(arguments, _countof(arguments), L"--daemon");
    } else if (force_gdi) {
        wcscpy_s(arguments, _countof(arguments), L"--gdi");
    }
    if (!update_launch(reply, arguments)) {
        MessageBoxW(w, L"Could not prepare the update. Check that the installation folder is writable.",
                    L"boomer", MB_ICONERROR);
        return 0;
    }
    return 1;
}

static void show_update_status(HWND w, enum UpdateResult result) {
    if (result == UPDATE_CURRENT)
        MessageBoxW(w, L"No newer release is available (installed: v" BOOMER_VERSION L").",
                    L"boomer", MB_ICONINFORMATION);
    else
        MessageBoxW(w, L"Could not check for updates.", L"boomer", MB_ICONERROR);
}

static int update_from_command_line(void) {
    wchar_t current[MAX_PATH];
    DWORD length = GetModuleFileNameW(NULL, current, _countof(current));
    if (length && length < _countof(current)) {
        HWND existing = NULL;
        while ((existing = FindWindowExW(NULL, existing, DAEMON_CLASS, NULL)) != NULL) {
            DWORD pid = 0;
            GetWindowThreadProcessId(existing, &pid);
            HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
            if (!process) continue;
            wchar_t path[MAX_PATH];
            DWORD size = _countof(path);
            int same = QueryFullProcessImageNameW(process, 0, path, &size) && !_wcsicmp(current, path);
            CloseHandle(process);
            if (same && PostMessageW(existing, WM_UPDATE_REQUEST, 0, 0)) return 0;
        }
    }
    UpdateReply reply;
    update_request(NULL, &reply);
    if (reply.result != UPDATE_AVAILABLE) {
        show_update_status(NULL, reply.result);
        return reply.result == UPDATE_CURRENT ? 0 : 1;
    }
    wchar_t tag[32];
    wcscpy_s(tag, _countof(tag), reply.tag);
    if (!confirm_update(NULL, tag)) return 0;
    update_request(tag, &reply);
    int ok = apply_download(NULL, &reply);
    free(reply.data);
    return ok ? 0 : 1;
}

static HANDLE make_frame_timer(void) {
    // High-resolution timers require Windows 10 1803; retain the standard fallback.
    HANDLE timer = CreateWaitableTimerExW(NULL, NULL, 0x00000002, TIMER_ALL_ACCESS);
    return timer ? timer : CreateWaitableTimerW(NULL, FALSE, NULL);
}

static void popup(HWND w) {
    HDC screen;
    POINT cursor;
    ULONGLONG deadline;
    int captured = 0;
    if (!fit_screen(w)) {
        MessageBoxW(NULL, L"Not enough memory for the screen buffers", L"boomer", MB_ICONERROR);
        if (!daemon) DestroyWindow(w);
        return;
    }
    // Clear the capture texture so a failed monitor can't show stale VRAM; GDI only zeros uncovered corners.
    if (gpu_active && gpu_tex_rtv) {
        static const float black[4] = {0.0f, 0.0f, 0.0f, 1.0f};
        gpu_unbind_srvs();
        ID3D11DeviceContext_ClearRenderTargetView(gpu_ctx, gpu_tex_rtv, black);
    } else if (!monitors_cover_virtual() && img) {
        memset(img, 0, (size_t)sw * (size_t)sh * sizeof(*img));
    }
    cpu_img_valid = !gpu_active;
    // DXGI first (zero-copy VRAM->VRAM in D3D11 mode); GDI only captures missed/rotated monitors.
    open_dups();
    deadline = GetTickCount64() + 60;
    do { captured |= grab(deadline); } while (waiting() && GetTickCount64() < deadline);
    close_dups();

    int need_gdi = 0;
    for (int i = 0; i < nmons; i++) if (!mons[i].captured) { need_gdi = 1; break; }
    if (nmons == 0 && !captured) need_gdi = 1;
    if (need_gdi) {
        if (!hdcImg) hdcImg = make_dib(sw, sh, &img);
        screen = hdcImg ? GetDC(NULL) : NULL;
        if (screen) {
            if (nmons == 0) {
                if (BitBlt(hdcImg, 0, 0, sw, sh, screen, sx, sy, SRCCOPY | CAPTUREBLT)) {
                    if (gpu_active) { GdiFlush(); gpu_upload_rect(0, 0, sw, sh); }
                    captured = 1;
                }
            } else {
                for (int i = 0; i < nmons; i++) {
                    if (mons[i].captured) continue;
                    int mx0 = mons[i].x - sx, my0 = mons[i].y - sy, mw, mh;
                    if (!clip(mx0, my0, mons[i].w, mons[i].h, sw, sh, &mw, &mh)) continue;
                    if (BitBlt(hdcImg, mx0, my0, mw, mh, screen, mons[i].x, mons[i].y, SRCCOPY | CAPTUREBLT)) {
                        if (gpu_active) { GdiFlush(); gpu_upload_rect(mx0, my0, mw, mh); }
                        mons[i].captured = 1;
                        captured = 1;
                    }
                }
            }
            ReleaseDC(NULL, screen);
        }
    }
    // If every monitor came through DXGI zero-copy, cpu_img_valid stays 0 until Alt+drag or Ctrl+C.
    if (gpu_active) cpu_img_valid = 0;
    if (!captured) {
        free_bufs();
        MessageBoxW(NULL, L"Could not capture the desktop. Try again after unlocking the screen.", L"boomer", MB_ICONERROR);
        if (!daemon) DestroyWindow(w);
        return;
    }
    flashlight = 0;
    shade = 0;
    dim_brightness = -1;
    scale = 1;
    vx = vy = 0;
    dragging = drawing = closing = 0;
    toast_until = 0;
    if (GetCursorPos(&cursor) && ScreenToClient(w, &cursor)) { mx = cursor.x; my = cursor.y; }
    repaint_pending = 1;
    ShowWindow(w, SW_SHOW);
    SetForegroundWindow(w);
}

static void hide(HWND w) {
    if (!daemon) { DestroyWindow(w); return; }
    ShowWindow(w, SW_HIDE);
    // Don't hold screen-sized buffers while idle; fit_screen reallocates on popup.
    free_bufs();
}

// Pure time step: -1 means close, 1 means pixels changed, 0 means idle.
static int animate(double seconds) {
    double t = seconds / 0.0156, k;
    int moving = 0;
    if (toast_until && GetTickCount64() >= toast_until) {
        toast_until = 0;
        moving = 1;
    }
    if (shade != flashlight) { // flashlight fade in/out
        shade += (flashlight - shade) * (1 - pow(0.75, t));
        if (fabs(flashlight - shade) <= 1e-3) shade = flashlight;
        moving = 1;
    }
    if (closing) { // ease view back to 1:1, then hide
        // Scale about the one screen point that is in the same place zoomed and at 1:1,
        // so the view shrinks back into place instead of sliding: vx = c * (1 - 1/scale).
        k = pow(0.7, t);
        double s = 1 + (scale - 1) * k;
        vx *= k * scale / s;
        vy *= k * scale / s;
        scale = s;
        if (fabs(scale - 1) < 5e-3 && fabs(vx) < 1 && fabs(vy) < 1 && shade < 0.02) return -1;
        return 1;
    }
    return moving;
}

static LRESULT CALLBACK wndproc(HWND w, UINT m, WPARAM wp, LPARAM lp) {
    if (wm_taskbar_created && m == wm_taskbar_created) {
        set_tray_icon(w, NIM_ADD);
        return 0;
    }
    switch (m) {
    case WM_HOTKEY:
        if ((int)wp == hotkey_id && !IsWindowVisible(w)) popup(w);
        return 0;
    case WM_UPDATE_REQUEST:
        if (daemon) start_update_request(w, NULL);
        return 0;
    case WM_UPDATE_RESULT: {
        UpdateReply *reply = update_take_reply();
        if (!reply) return 0;
        if (reply->result == UPDATE_AVAILABLE) {
            int accepted = confirm_update(w, reply->tag);
            update_busy = 0;
            if (accepted) start_update_request(w, reply->tag);
        } else if (reply->result == UPDATE_STAGED || reply->result == UPDATE_DOWNLOAD_FAILED) {
            if (apply_download(w, reply)) DestroyWindow(w);
            update_busy = 0;
        } else {
            show_update_status(w, reply->result);
            update_busy = 0;
        }
        free(reply->data);
        free(reply);
        return 0;
    }
    case WM_TRAY:
        if (lp == WM_LBUTTONUP || lp == WM_LBUTTONDBLCLK) {
            if (!IsWindowVisible(w)) popup(w);
        } else if (lp == WM_RBUTTONUP || lp == WM_CONTEXTMENU) {
            HMENU menu = CreatePopupMenu();
            if (menu) {
                POINT pt;
                wchar_t zoom_item[80];
                swprintf(zoom_item, _countof(zoom_item), L"Zoom (%ls)", hotkey_label);
                AppendMenuW(menu, MF_STRING, IDM_ZOOM, zoom_item);
                AppendMenuW(menu, MF_STRING, IDM_HOTKEY, L"Change hotkey...");
                AppendMenuW(menu, MF_STRING | (is_startup_enabled() ? MF_CHECKED : 0), IDM_STARTUP, L"Start with Windows");
                AppendMenuW(menu, MF_STRING | (update_busy ? MF_GRAYED : 0), IDM_UPDATE,
                            update_busy ? L"Checking or downloading update..." : L"Check for updates");
                AppendMenuW(menu, MF_SEPARATOR, 0, NULL);
                AppendMenuW(menu, MF_STRING, IDM_EXIT, L"Exit");
                GetCursorPos(&pt);
                SetForegroundWindow(w);
                TrackPopupMenu(menu, TPM_RIGHTBUTTON, pt.x, pt.y, 0, w, NULL);
                PostMessageW(w, WM_NULL, 0, 0);
                DestroyMenu(menu);
            }
        }
        return 0;
    case WM_COMMAND:
        if (LOWORD(wp) == IDM_ZOOM) {
            if (!IsWindowVisible(w)) popup(w);
        } else if (LOWORD(wp) == IDM_STARTUP) {
            if (!toggle_startup())
                MessageBoxW(w, L"Could not update startup shortcut.", L"boomer", MB_ICONERROR);
        } else if (LOWORD(wp) == IDM_HOTKEY) {
            if (DialogBoxParamW(GetModuleHandleW(NULL), MAKEINTRESOURCEW(IDD_HOTKEY), w, hotkey_dialog, (LPARAM)w) == -1)
                MessageBoxW(w, L"Could not open the hotkey settings.", L"boomer", MB_ICONERROR);
        } else if (LOWORD(wp) == IDM_UPDATE) {
            start_update_request(w, NULL);
        } else if (LOWORD(wp) == IDM_EXIT) {
            DestroyWindow(w);
        }
        return 0;
    case WM_MOUSEWHEEL: {
        if (closing || drawing) return 0;
        POINT p = {(short)LOWORD(lp), (short)HIWORD(lp)};
        double f = pow(1.1, (short)HIWORD(wp) / (double)WHEEL_DELTA);
        ScreenToClient(w, &p);
        mx = p.x; my = p.y;
        if (flashlight && (LOWORD(wp) & MK_CONTROL)) {
            radius *= f;
            if (radius < 10) radius = 10;
            if (radius > sw + sh) radius = sw + sh; // bigger covers the screen anyway; keeps (int)radius valid
        } else {
            zoom_to(scale * f);
        }
        repaint_pending = 1;
        return 0;
    }
    case WM_LBUTTONDOWN:
        if (closing) return 0;
        mx = (short)LOWORD(lp); my = (short)HIWORD(lp);
        drawing = (GetKeyState(VK_MENU) & 0x8000) != 0;
        if (drawing && !begin_stroke()) {
            drawing = 0;
            MessageBoxW(w, L"Not enough memory for drawing", L"boomer", MB_ICONERROR);
            return 0;
        }
        dragging = !drawing;
        SetCapture(w);
        if (drawing) {
            draw_line(mx, my, mx, my);
            repaint_pending = 1;
        }
        return 0;
    case WM_LBUTTONUP:
        if (drawing) {
            draw_line(mx, my, (short)LOWORD(lp), (short)HIWORD(lp));
            repaint_pending = 1;
        }
        dragging = drawing = 0;
        ReleaseCapture();
        return 0;
    case WM_CAPTURECHANGED:
        dragging = drawing = 0;
        return 0;
    case WM_MOUSEMOVE: {
        int x = (short)LOWORD(lp), y = (short)HIWORD(lp);
        if (!(wp & MK_LBUTTON)) dragging = drawing = 0; // released outside
        if (drawing) draw_line(mx, my, x, y);
        if (dragging) { vx -= (x - mx) / scale; vy -= (y - my) / scale; }
        mx = x; my = y;
        if (dragging || drawing || shade > 0) repaint_pending = 1;
        return 0;
    }
    case WM_KEYDOWN: {
        int ctrl = (GetKeyState(VK_CONTROL) & 0x8000) != 0;
        if (wp == 'Z' && ctrl) { // hold Ctrl+Z to keep undoing
            if (!closing && !drawing && undo_stroke()) repaint_pending = 1;
            return 0;
        }
        if (lp & 0x40000000) return 0; // auto-repeat of a held key
        if (wp == VK_ESCAPE || wp == 'Q') { // first press animates out, a second one skips it
            if (closing) { hide(w); return 0; }
            closing = 1;
            flashlight = dragging = drawing = 0;
            toast_until = 0;
            ReleaseCapture();
            repaint_pending = 1;
            return 0;
        }
        if (closing || drawing) return 0;
        if (wp == 'C' && ctrl) {
            if (copy_view_to_clipboard(w)) show_toast(L"Copied image");
            repaint_pending = 1;
            return 0;
        }
        if (wp == '0' || wp == VK_NUMPAD0) { scale = 1; vx = vy = 0; }
        if (wp == 'F') {
            if (!gpu_active && !hdcDim) {
                hdcDim = make_dib(sw, sh, &dim);
                if (!hdcDim) {
                    MessageBoxW(w, L"Not enough memory for the flashlight", L"boomer", MB_ICONERROR);
                    return 0;
                }
            }
            flashlight = !flashlight;
        }
        repaint_pending = 1;
        return 0;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps;
        HDC dc = BeginPaint(w, &ps);
        if (gpu_active && gpu_render_present(w)) { EndPaint(w, &ps); return 0; }
        if (!hdcBack) { EndPaint(w, &ps); return 0; }
        render_scene();
        draw_hud(hdcBack);
        BitBlt(dc, 0, 0, sw, sh, hdcBack, 0, 0, SRCCOPY);
        EndPaint(w, &ps);
        return 0;
    }
    case WM_DESTROY:
        if (daemon) UnregisterHotKey(w, hotkey_id);
        remove_tray_icon(w);
        if (tray_icon) { DestroyIcon(tray_icon); tray_icon = NULL; }
        free_hud_objects();
        close_dups();
        free_bufs();
        gpu_shutdown();
        while (ndevs) drop_dev(ndevs - 1);
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(w, m, wp, lp);
}

#define CHECK(condition) do { if (!(condition)) return __LINE__; } while (0)
static int self_test(void) {
    int s, sw_, d, dw;
    CHECK(view_rect(100, 100, 0, 1, &s, &sw_, &d, &dw) && s == 0 && sw_ == 100 && d == 0 && dw == 100);
    CHECK(view_rect(100, 100, 10.5, 2, &s, &sw_, &d, &dw) && s == 10 && sw_ == 51 && d == -1 && dw == 102);
    CHECK(view_rect(100, 100, -50, 1, &s, &sw_, &d, &dw) && s == 0 && sw_ == 50 && d == 50);
    CHECK(!view_rect(100, 100, 200, 1, &s, &sw_, &d, &dw));
    CHECK(!view_rect(100, 100, 1e30, 1, &s, &sw_, &d, &dw));
    CHECK(!view_rect(100, 100, -1e30, 1, &s, &sw_, &d, &dw));
    CHECK(!view_rect(100, 100, 0, 0, &s, &sw_, &d, &dw));
    // Compare packed-channel arithmetic with independent per-channel reference values.
    for (DWORD k = 64; k <= 256; k++) {
        for (DWORD value = 0; value < 256; value++) {
            DWORD r = value, g = 255 - value, b = (value * 73) & 255;
            DWORD pixel = 0xff000000 | (r << 16) | (g << 8) | b;
            DWORD expected = ((r * k / 256) << 16) | ((g * k / 256) << 8) | (b * k / 256);
            CHECK(darken(pixel, k) == expected);
        }
    }
    CHECK(clip(60, 10, 50, 50, 100, 100, &s, &d) && s == 40 && d == 50); // sticks out right
    CHECK(!clip(100, 0, 50, 50, 100, 100, &s, &d));                       // fully outside
    CHECK(!clip(-10, 0, 50, 50, 100, 100, &s, &d));                       // left of buffer
    scale = 2; vx = 10; vy = -20; mx = 200; my = 100;
    zoom_to(4);
    CHECK(fabs(vx + mx / scale - 110) < 1e-9);
    CHECK(fabs(vy + my / scale - 30) < 1e-9);
    zoom_to(1000);
    CHECK(scale == 200 && fabs(vx + mx / scale - 110) < 1e-9);
    zoom_to(0.001);
    CHECK(scale == 0.1 && fabs(vy + my / scale - 30) < 1e-9);
    // Equal elapsed time must produce the same fade at different frame rates.
    flashlight = 1; shade = 0; closing = 0;
    for (int i = 0; i < 12; i++) animate(1.0 / 60);
    double fade60 = shade;
    shade = 0;
    for (int i = 0; i < 48; i++) animate(1.0 / 240);
    CHECK(fabs(shade - fade60) < 1e-9);
    for (int rate = 30; rate <= 240; rate *= 2) {
        for (int zoomed_out = 0; zoomed_out < 2; zoomed_out++) {
            scale = zoomed_out ? 0.1 : 200; vx = 5000; vy = -3000;
            shade = 1; flashlight = 0; closing = 1;
            int result = 0;
            for (int i = 0; i < rate * 3 && result != -1; i++) result = animate(1.0 / rate);
            CHECK(result == -1 && fabs(scale - 1) < 0.005 && fabs(vx) < 1 && fabs(vy) < 1);
        }
    }
    closing = 0; shade = 0; flashlight = 0;
    CHECK(animate(1) == 0);
    // Drawing targets image coordinates, invalidates the dim cache, and clips safely.
    sw = sh = 32;
    hdcImg = make_dib(sw, sh, &img);
    CHECK(hdcImg && img);
    memset(img, 0, (size_t)sw * sh * sizeof(*img));
    scale = 2; vx = 4; vy = 6; dim_brightness = 64;
    CHECK(!undo_stroke()); // nothing to undo yet
    CHECK(begin_stroke() && hdcOrig);
    draw_line(4, 4, 20, 4); // image (6,8) through (14,8)
    GdiFlush();
    CHECK((img[8 * sw + 6] & 0xffffff) == 0xff4040);
    CHECK((img[8 * sw + 10] & 0xffffff) == 0xff4040);
    CHECK((img[8 * sw + 14] & 0xffffff) == 0xff4040);
    CHECK(img[0] == 0 && dim_brightness == -1);
    CHECK(begin_stroke());
    draw_line(8, 12, 8, 12); // click without movement: image (8,12)
    GdiFlush();
    CHECK((img[12 * sw + 8] & 0xffffff) == 0xff4040);
    vx = vy = -1e30; dim_brightness = 64;
    CHECK(begin_stroke());
    draw_line(0, 0, 100, 100);
    CHECK(dim_brightness == 64); // off-image strokes do not touch buffers
    CHECK(nstrokes == 2);        // ...and leave nothing to undo
    // A wider pen at another zoom: image (20,20) through (20,28), 3 pixels wide.
    scale = 1; vx = vy = 0;
    CHECK(begin_stroke());
    draw_line(20, 20, 20, 28);
    GdiFlush();
    CHECK((img[24 * sw + 19] & 0xffffff) == 0xff4040 && (img[24 * sw + 21] & 0xffffff) == 0xff4040);
    // Undo removes the latest stroke only, then each earlier one, back to the clean screenshot.
    dim_brightness = 64;
    CHECK(undo_stroke() && nstrokes == 2 && dim_brightness == -1);
    GdiFlush();
    CHECK(img[24 * sw + 19] == 0 && img[24 * sw + 20] == 0 && img[24 * sw + 21] == 0);
    CHECK((img[12 * sw + 8] & 0xffffff) == 0xff4040 && (img[8 * sw + 10] & 0xffffff) == 0xff4040);
    CHECK(undo_stroke());
    GdiFlush();
    CHECK(img[12 * sw + 8] == 0 && (img[8 * sw + 10] & 0xffffff) == 0xff4040);
    CHECK(undo_stroke() && nstrokes == 0 && nsegs == 0);
    GdiFlush();
    for (int i = 0; i < sw * sh; i++) CHECK(img[i] == 0);
    CHECK(!undo_stroke());
    free_bufs();
    CHECK(!hdcOrig && !orig && !segs && !strokes && !nstrokes && !nsegs);
    // Hotkey parser checks.
    UINT hm = 0, hv = 0;
    wchar_t hl[64] = L"";
    CHECK(parse_hotkey(L"Win+Shift+Z", &hm, &hv, hl, _countof(hl)) && hm == (MOD_WIN | MOD_SHIFT) && hv == 'Z' && !wcscmp(hl, L"Win+Shift+Z"));
    CHECK(parse_hotkey(L" ctrl + alt + f12 ", &hm, &hv, hl, _countof(hl)) && hm == (MOD_CONTROL | MOD_ALT) && hv == VK_F12 && !wcscmp(hl, L"Ctrl+Alt+F12"));
    CHECK(parse_hotkey(L"Alt+Space", &hm, &hv, hl, _countof(hl)) && hm == MOD_ALT && hv == VK_SPACE && !wcscmp(hl, L"Alt+Space"));
    CHECK(!parse_hotkey(L"Z", &hm, &hv, hl, _countof(hl)));
    CHECK(!parse_hotkey(L"Ctrl+", &hm, &hv, hl, _countof(hl)));
    CHECK(!parse_hotkey(L"Ctrl+Alt+Nope", &hm, &hv, hl, _countof(hl)));
    CHECK(!parse_hotkey(L"Ctrl+A+B", &hm, &hv, hl, _countof(hl)));
    // Verify vectorized darken_buf matches darken() on every brightness step.
    DWORD src_px[256], dst_px[256];
    for (DWORD i = 0; i < 256; i++) src_px[i] = 0xff000000u | (i << 16) | ((255 - i) << 8) | ((i * 73) & 255);
    for (DWORD k = 64; k <= 256; k += 16) {
        darken_buf(dst_px, src_px, 256, k);
        for (DWORD i = 0; i < 256; i++) CHECK(dst_px[i] == darken(src_px[i], k));
    }
    // Verify covers_screen & border_rects tile the uncovered area exactly without overlap.
    CHECK(covers_screen(0, 0, 100, 100, 100, 100));
    CHECK(covers_screen(-10, -5, 120, 120, 100, 100));
    CHECK(!covers_screen(1, 0, 100, 100, 100, 100));
    RECT br[4];
    int bn = border_rects(10, 20, 50, 40, 100, 100, br);
    CHECK(bn == 4);
    int border_area = 0;
    for (int i = 0; i < bn; i++) border_area += (br[i].right - br[i].left) * (br[i].bottom - br[i].top);
    CHECK(border_area == 100 * 100 - 50 * 40);
    CHECK(border_rects(200, 200, 10, 10, 100, 100, br) == 1 && br[0].right == 100 && br[0].bottom == 100);
    // Verify dirty-rect clamping for partial GPU uploads.
    Seg ds = {10, 12, 20, 15, 3};
    int rx, ry, rw, rh;
    seg_dirty_rect(&ds, 100, 100, &rx, &ry, &rw, &rh);
    CHECK(rx == 5 && ry == 7 && rw == 21 && rh == 14);
    // Verify cached HUD GDI objects reuse the same handles and do not leak over 100 cycles.
    ensure_hud_objects();
    CHECK(hud_bg_brush && hud_border_pen);
    HBRUSH hud_b0 = hud_bg_brush;
    HPEN hud_p0 = hud_border_pen;
    ensure_hud_objects();
    CHECK(hud_bg_brush == hud_b0 && hud_border_pen == hud_p0);
    free_hud_objects();
    CHECK(!hud_bg_brush && !hud_border_pen && !hud_font);
    GdiFlush();
    DWORD hud_before = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
    for (int pass = 0; pass < 100; pass++) {
        ensure_hud_objects();
        CHECK(hud_bg_brush && hud_border_pen);
        free_hud_objects();
    }
    GdiFlush();
    CHECK(GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS) <= hud_before + 2);
    int update_test = update_self_test();
    if (update_test) return 10000 + update_test;
    // Exercise both lazy allocation paths and repeated/partial cleanup.
    DWORD before = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
    for (int pass = 0; pass < 100; pass++) {
        sw = sh = 16;
        hdcImg = make_dib(sw, sh, &img);
        hdcBack = make_dib(sw, sh, &back);
        CHECK(hdcImg && hdcBack && !hdcDim && !dim);
        if (pass % 2) {
            hdcDim = make_dib(sw, sh, &dim);
            CHECK(hdcDim && dim);
        }
        free_bufs();
        free_bufs();
        CHECK(!hdcImg && !hdcDim && !hdcBack && !img && !dim && !back);
    }
    hdcDim = make_dib(16, 16, &dim);
    CHECK(hdcDim);
    free_bufs();
    CHECK(GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS) == before);
    // Warm up one icon (Windows may allocate a one-time GDI cache), then verify repeated create/destroy leaks nothing.
    HICON test_icon = create_tray_icon();
    CHECK(test_icon);
    DestroyIcon(test_icon);
    DWORD icon_gdi = GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS);
    DWORD icon_user = GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS);
    for (int pass = 0; pass < 10; pass++) {
        test_icon = create_tray_icon();
        CHECK(test_icon);
        DestroyIcon(test_icon);
    }
    CHECK(GetGuiResources(GetCurrentProcess(), GR_GDIOBJECTS) == icon_gdi);
    CHECK(GetGuiResources(GetCurrentProcess(), GR_USEROBJECTS) == icon_user);
    HANDLE timer = make_frame_timer();
    LARGE_INTEGER due;
    CHECK(timer);
    due.QuadPart = -100000; // 10 ms, one shot
    CHECK(SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE));
    CHECK(WaitForSingleObject(timer, 2000) == WAIT_OBJECT_0);
    CHECK(WaitForSingleObject(timer, 0) == WAIT_TIMEOUT); // automatically reset, not periodic
    due.QuadPart = -10000000; // enough time to cancel deterministically
    CHECK(SetWaitableTimer(timer, &due, 0, NULL, NULL, FALSE));
    CHECK(CancelWaitableTimer(timer));
    CHECK(WaitForSingleObject(timer, 30) == WAIT_TIMEOUT);
    CloseHandle(timer);
    return 0;
}

int WINAPI WinMain(_In_ HINSTANCE inst, _In_opt_ HINSTANCE prevInst, _In_ LPSTR cmd, _In_ int show) {
    MSG msg;
    WNDCLASSW wc = {0};
    HWND w;
    HANDLE frame_timer;
    LARGE_INTEGER frequency, last;
    int armed = 0, armed_for_toast = 0, animation_active = 0;
    double frame_seconds = 1.0 / 60;

    int argc, test = 0, do_update = 0;
    LPWSTR *argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    if (!argv) return 1;
    if (argc == 5 && !wcscmp(argv[1], L"--apply-update")) {
        int result = update_apply(argv[2], argv[3], argv[4]);
        LocalFree(argv);
        return result;
    }
    HANDLE update_ready = NULL;
    load_hotkey();
    for (int i = 1; i < argc; i++) {
        if (!wcscmp(argv[i], L"--daemon")) daemon = 1;
        else if (!wcscmp(argv[i], L"--self-test")) test = 1;
        else if (!wcscmp(argv[i], L"--update")) do_update = 1;
        else if (!wcscmp(argv[i], L"--gdi")) force_gdi = 1;
        else if (!wcsncmp(argv[i], L"--update-ready=", 15)) {
            update_ready = update_ready_handle(argv[i] + 15);
            if (!update_ready) { LocalFree(argv); return 1; }
        }
        else if (!wcsncmp(argv[i], L"--hotkey=", 9) || !wcscmp(argv[i], L"--hotkey")) {
            const wchar_t *spec = (argv[i][8] == L'=') ? argv[i] + 9 : (i + 1 < argc ? argv[++i] : NULL);
            if (!parse_hotkey(spec, &hotkey_mods, &hotkey_vk, hotkey_label, _countof(hotkey_label))) {
                LocalFree(argv);
                MessageBoxW(NULL, L"Invalid --hotkey value. Example: --hotkey=Ctrl+Alt+Z", L"boomer", MB_ICONERROR);
                return 1;
            }
            hotkey_override = 1;
        } else {
            LocalFree(argv);
            MessageBoxW(NULL, L"Usage: boomer.exe [--daemon] [--gdi] [--hotkey=Win+Shift+Z] [--update] [--self-test]", L"boomer", MB_ICONERROR);
            return 1;
        }
    }
    LocalFree(argv);
    if (test) return self_test();
    if (do_update) return update_from_command_line();
    frame_timer = make_frame_timer();
    if (!frame_timer) return 1;
    QueryPerformanceFrequency(&frequency);
    QueryPerformanceCounter(&last);
    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2); // capture real pixels, not scaled

    wm_taskbar_created = RegisterWindowMessageW(L"TaskbarCreated");
    wc.lpfnWndProc = wndproc;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(NULL, IDC_ARROW);
    wc.lpszClassName = daemon ? DAEMON_CLASS : L"boomer";
    RegisterClassW(&wc);
    w = CreateWindowExW(WS_EX_TOPMOST | WS_EX_TOOLWINDOW, wc.lpszClassName, L"boomer", WS_POPUP,
                        0, 0, 1, 1, NULL, NULL, inst, NULL);
    if (!w) { CloseHandle(frame_timer); return 1; }
    if (daemon) {
        if (!RegisterHotKey(w, hotkey_id, hotkey_mods | MOD_NOREPEAT, hotkey_vk)) {
            wchar_t err[128];
            swprintf(err, _countof(err), L"%ls is taken (boomer already running?)", hotkey_label);
            MessageBoxW(NULL, err, L"boomer", MB_ICONERROR);
            DestroyWindow(w);
            CloseHandle(frame_timer);
            return 1;
        }
        set_tray_icon(w, NIM_ADD);
        if (!force_gdi) gpu_ensure_device(); // discover devices and compile HLSL shaders once (~5 ms)
    } else {
        popup(w);
    }
    int started = daemon ? tray_added : IsWindowVisible(w);
    if (update_ready) {
        if (started) SetEvent(update_ready);
        CloseHandle(update_ready);
    } else if (started) {
        update_cleanup();
    }
    for (;;) {
        // Bound each batch so sustained mouse input cannot starve animation ticks.
        for (int count = 0; count < 64 && PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE); count++) {
            if (msg.message == WM_QUIT) { CloseHandle(frame_timer); return (int)msg.wParam; }
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }
        int animating = repaint_pending || closing || shade != flashlight;
        int moving = (gpu_active || hdcBack) && IsWindowVisible(w) && (animating || toast_until != 0);
        if (armed && (!moving || (animating && armed_for_toast))) {
            CancelWaitableTimer(frame_timer);
            armed = armed_for_toast = 0;
        }
        if (!animating) animation_active = 0;
        if (moving && !armed) {
            double remaining;
            if (animating) {
                if (!animation_active) {
                    DWM_TIMING_INFO timing = {sizeof(timing)};
                    if (SUCCEEDED(DwmGetCompositionTimingInfo(NULL, &timing)) && timing.qpcRefreshPeriod)
                        frame_seconds = (double)timing.qpcRefreshPeriod / frequency.QuadPart;
                    frame_seconds = min(max(frame_seconds, 1.0 / 360), 1.0 / 30);
                    QueryPerformanceCounter(&last);
                    animation_active = 1;
                }
                LARGE_INTEGER now;
                QueryPerformanceCounter(&now);
                // Include painting time in the frame interval; never busy-loop when behind.
                remaining = frame_seconds - (double)(now.QuadPart - last.QuadPart) / frequency.QuadPart;
                armed_for_toast = 0;
            } else {
                ULONGLONG now_ms = GetTickCount64();
                remaining = (toast_until > now_ms) ? (double)(toast_until - now_ms) / 1000.0 : 0.001;
                armed_for_toast = 1;
            }
            LARGE_INTEGER due;
            due.QuadPart = -(LONGLONG)(max(remaining, 0.001) * 10000000);
            if (!SetWaitableTimer(frame_timer, &due, 0, NULL, NULL, FALSE)) {
                MessageBoxW(w, L"Could not schedule animation frames", L"boomer", MB_ICONERROR);
                DestroyWindow(w);
                CloseHandle(frame_timer);
                return 1;
            }
            armed = 1;
        }
        DWORD result = MsgWaitForMultipleObjectsEx(armed ? 1 : 0, &frame_timer, INFINITE,
                                                   QS_ALLINPUT, MWMO_INPUTAVAILABLE);
        if (armed && result == WAIT_OBJECT_0) {
            LARGE_INTEGER now;
            QueryPerformanceCounter(&now);
            int changed = animate((double)(now.QuadPart - last.QuadPart) / frequency.QuadPart);
            last = now;
            armed = armed_for_toast = 0;
            if (changed < 0) hide(w);
            else if (changed || repaint_pending) {
                repaint_pending = 0;
                InvalidateRect(w, NULL, FALSE);
                UpdateWindow(w); // render once per tick, after coalescing input updates
            }
        } else if (result == WAIT_FAILED) {
            DestroyWindow(w);
            CloseHandle(frame_timer);
            return 1;
        }
    }
}
