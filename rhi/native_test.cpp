// native_test.cpp: runs small rendering scenarios on a real Direct3D 11 device and on the n11 device (Direct3D 11
// interfaces on Direct3D 12, rhi\native\) and compares what they produce.
//
// Build (from the repository root, in a VS2022 x64 environment):
//   cl /nologo /std:c++17 /O2 /Zi /MT /EHsc /W3 rhi\native_test.cpp /Fo"rhi\out\\" /Fd"rhi\out\native_test_cl.pdb" /Fe"rhi\out\native_test.exe"
//      /link /DEBUG /PDB:"rhi\out\native_test.pdb" d3d12.lib dxgi.lib d3d11.lib d3dcompiler.lib dbghelp.lib user32.lib
// Run:  rhi\out\native_test.exe [name-substring ...] [--noself] [--list] [--overlays]
//   --overlays lets other programs' hooks into the test (see KeepHooksOut).
//   N11_DEBUG=1 turns on the Direct3D 12 debug layer (and the Direct3D 11 one when installed) and prints their messages.
//   N11_TEST_ADAPTER=<part of an adapter's name> makes both devices on that adapter (default: the system's first).
//   F4RHI_GEO_WORKERS=<n>, F4RHI_GEO_SPLIT=<n>, F4RHI_GEO_MINRUN=<n>, F4RHI_GEO_CHUNK=<n>: draw packets on worker threads in every scenario
//   that sends packets (the S21* scenarios use threads without it).
//
// n11.cpp is included, not linked, so the test can reach n11::DeviceCom (the Direct3D 12 device, for the info queue).
#include "native/n11.cpp"
#include <d3dcompiler.h>
#include <d3d12sdklayers.h>
#include <d3d11sdklayers.h>
#include <dbghelp.h>
#include <psapi.h>
#include <cfloat>
#include <cmath>
#include <cstdint>
#include <thread>
#include <functional>
#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")
#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "dbghelp.lib")
#pragma comment(lib, "user32.lib")

// Built with /DN11_AGILITY=<sdk version> the exe asks for the Agility SDK in .\D3D12\ beside it (D3D12Core.dll and
// d3d12SDKLayers.dll): a way to get the Direct3D 12 debug layer on a machine without the Graphics Tools feature.
#ifdef N11_AGILITY
extern "C" { __declspec(dllexport) extern const UINT D3D12SDKVersion = N11_AGILITY; __declspec(dllexport) extern const char* D3D12SDKPath = ".\\D3D12\\"; }
#endif

using Microsoft::WRL::ComPtr;
typedef ID3D11Device* D; typedef ID3D11DeviceContext* C;

// =====================================================================================================================
// captures: what a scenario produced, compared between the two devices
// =====================================================================================================================
static std::string Fmt(const char* f, ...) { char b[4096]; va_list a; va_start(a, f); vsnprintf(b, sizeof b, f, a); va_end(a); return b; }

struct Cap {
    std::string name; int kind = 0;   // 0 image, 1 bytes, 2 integer
    UINT w = 0, h = 0; DXGI_FORMAT fmt = DXGI_FORMAT_UNKNOWN; std::vector<double> px; double tol = 0;
    std::vector<unsigned char> bytes; long long v = 0;
};
struct RunOut { std::vector<Cap> caps; std::string error; std::vector<std::string> notes; bool ran = false, crashed = false, failed = false; };
static thread_local RunOut* t_out = nullptr;
static std::mutex g_noteLock; static RunOut* g_logTarget = nullptr;   // where n11 log lines go while a scenario runs
static std::mutex g_printLock;

struct TestFail {};
[[noreturn]] static void Fail(const char* f, ...)
{
    char b[2048]; va_list a; va_start(a, f); vsnprintf(b, sizeof b, f, a); va_end(a);
    if (t_out) { t_out->error = b; t_out->failed = true; }
    throw TestFail();
}
static HRESULT HrCheck(HRESULT hr, const char* what, int line) { if (FAILED(hr)) Fail("line %d: %s -> 0x%08lx", line, what, (unsigned long)hr); return hr; }
#define HR(x) HrCheck((x), #x, __LINE__)
static void Note(const char* f, ...)
{
    char b[2048]; va_list a; va_start(a, f); vsnprintf(b, sizeof b, f, a); va_end(a);
    std::lock_guard<std::mutex> hold(g_noteLock); if (t_out) t_out->notes.push_back(b);
}
static void CapI(const std::string& name, long long v) { Cap c; c.name = name; c.kind = 2; c.v = v; t_out->caps.push_back(std::move(c)); }
static void CapBytes(const std::string& name, const void* p, size_t n) { Cap c; c.name = name; c.kind = 1; c.bytes.assign((const unsigned char*)p, (const unsigned char*)p + n); t_out->caps.push_back(std::move(c)); }

static double HalfTo(UINT h) { UINT e = (h >> 10) & 31, m = h & 1023; double v = e == 0 ? ldexp((double)m, -24) : e == 31 ? (m ? NAN : INFINITY) : ldexp(1.0 + m / 1024.0, (int)e - 15); return (h & 0x8000) ? -v : v; }
static double UFloat(UINT v, int mbits) { UINT e = v >> mbits, m = v & ((1u << mbits) - 1); double f = m / (double)(1u << mbits); return e == 0 ? ldexp(f, -14) : e == 31 ? (m ? NAN : INFINITY) : ldexp(1.0 + f, (int)e - 15); }
// One pixel as four numbers, scaled so that 1/255 is one unit. Returns bytes per pixel, 0 for a format not handled.
static UINT Decode(DXGI_FORMAT f, const unsigned char* p, double o[4])
{
    o[0] = o[1] = o[2] = 0; o[3] = 255;
    switch (f) {
    case DXGI_FORMAT_R8G8B8A8_UNORM: case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB: case DXGI_FORMAT_R8G8B8A8_TYPELESS: o[0] = p[0]; o[1] = p[1]; o[2] = p[2]; o[3] = p[3]; return 4;
    case DXGI_FORMAT_B8G8R8A8_UNORM: case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB: case DXGI_FORMAT_B8G8R8A8_TYPELESS: o[0] = p[2]; o[1] = p[1]; o[2] = p[0]; o[3] = p[3]; return 4;
    case DXGI_FORMAT_R16G16B16A16_FLOAT: { const uint16_t* h = (const uint16_t*)p; for (int i = 0; i < 4; ++i) o[i] = HalfTo(h[i]) * 255; return 8; }
    case DXGI_FORMAT_R32G32B32A32_FLOAT: { const float* h = (const float*)p; for (int i = 0; i < 4; ++i) o[i] = h[i] * 255.0; return 16; }
    case DXGI_FORMAT_R11G11B10_FLOAT: { UINT v; memcpy(&v, p, 4); o[0] = UFloat(v & 0x7ff, 6) * 255; o[1] = UFloat((v >> 11) & 0x7ff, 6) * 255; o[2] = UFloat(v >> 22, 5) * 255; return 4; }
    case DXGI_FORMAT_R10G10B10A2_UNORM: { UINT v; memcpy(&v, p, 4); o[0] = (v & 1023) * 255.0 / 1023; o[1] = ((v >> 10) & 1023) * 255.0 / 1023; o[2] = ((v >> 20) & 1023) * 255.0 / 1023; o[3] = (v >> 30) * 85.0; return 4; }
    case DXGI_FORMAT_R32_FLOAT: { float v; memcpy(&v, p, 4); o[0] = v * 255.0; return 4; }
    case DXGI_FORMAT_R32_UINT: { UINT v; memcpy(&v, p, 4); o[0] = v; return 4; }
    case DXGI_FORMAT_R8_UNORM: o[0] = p[0]; return 1;
    default: return 0;
    }
}
// Reads one subresource of a texture back through a staging copy (CopyResource + Map(READ)).
static void CapTex(D dev, C ctx, const std::string& name, ID3D11Texture2D* tex, double tol = 0, UINT sub = 0)
{
    D3D11_TEXTURE2D_DESC d; tex->GetDesc(&d); d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0;
    if (d.SampleDesc.Count > 1) Fail("CapTex '%s': multisampled", name.c_str());
    ComPtr<ID3D11Texture2D> st; HR(dev->CreateTexture2D(&d, nullptr, &st));
    ctx->CopyResource(st.Get(), tex);
    D3D11_MAPPED_SUBRESOURCE m = {}; HR(ctx->Map(st.Get(), sub, D3D11_MAP_READ, 0, &m));
    UINT mip = d.MipLevels ? sub % d.MipLevels : 0; Cap c; c.name = name; c.kind = 0; c.fmt = d.Format; c.tol = tol;
    c.w = std::max(1u, d.Width >> mip); c.h = std::max(1u, d.Height >> mip); c.px.resize((size_t)c.w * c.h * 4);
    double probe[4]; unsigned char zero[16] = {}; UINT bpp = Decode(d.Format, zero, probe);
    if (!bpp) { ctx->Unmap(st.Get(), sub); Fail("CapTex '%s': format %d not handled by the test", name.c_str(), (int)d.Format); }
    for (UINT y = 0; y < c.h; ++y) for (UINT x = 0; x < c.w; ++x) Decode(d.Format, (const unsigned char*)m.pData + (size_t)y * m.RowPitch + (size_t)x * bpp, &c.px[((size_t)y * c.w + x) * 4]);
    ctx->Unmap(st.Get(), sub);
    t_out->caps.push_back(std::move(c));
}
static bool ChannelDiffers(double a, double b, double tol) { if (std::isnan(a) || std::isnan(b)) return std::isnan(a) != std::isnan(b); if (std::isinf(a) || std::isinf(b)) return a != b; return fabs(a - b) > tol; }
// Empty when the two runs agree; otherwise the first difference (and the names of the other captures that differ).
static std::string Compare(const RunOut& a, const RunOut& b, const char* an, const char* bn)
{
    std::string first; std::vector<std::string> others;
    auto add = [&](const std::string& name, const std::string& text) { if (first.empty()) first = text; else others.push_back(name); };
    size_t n = std::min(a.caps.size(), b.caps.size());
    for (size_t i = 0; i < n; ++i) {
        const Cap& x = a.caps[i]; const Cap& y = b.caps[i];
        if (x.name != y.name || x.kind != y.kind) { add(x.name, Fmt("capture %zu is '%s' on %s but '%s' on %s", i, x.name.c_str(), an, y.name.c_str(), bn)); break; }
        if (x.kind == 2) { if (x.v != y.v) add(x.name, Fmt("'%s': %s=%lld (0x%llx) %s=%lld (0x%llx)", x.name.c_str(), an, x.v, x.v, bn, y.v, y.v)); }
        else if (x.kind == 1) {
            if (x.bytes.size() != y.bytes.size()) { add(x.name, Fmt("'%s': %zu bytes on %s, %zu on %s", x.name.c_str(), x.bytes.size(), an, y.bytes.size(), bn)); continue; }
            size_t at = ~(size_t)0, count = 0; for (size_t k = 0; k < x.bytes.size(); ++k) if (x.bytes[k] != y.bytes[k]) { if (!count) at = k; ++count; }
            if (count) add(x.name, Fmt("'%s': byte %zu: %s=0x%02x %s=0x%02x (%zu of %zu bytes differ)", x.name.c_str(), at, an, x.bytes[at], bn, y.bytes[at], count, x.bytes.size()));
        } else {
            if (x.w != y.w || x.h != y.h || x.fmt != y.fmt) { add(x.name, Fmt("'%s': %ux%u format %d on %s, %ux%u format %d on %s", x.name.c_str(), x.w, x.h, (int)x.fmt, an, y.w, y.h, (int)y.fmt, bn)); continue; }
            size_t at = ~(size_t)0, count = 0; double worst = 0;
            for (size_t p = 0; p < (size_t)x.w * x.h; ++p) {
                bool diff = false;
                for (int ch = 0; ch < 4; ++ch) { double u = x.px[p * 4 + ch], v = y.px[p * 4 + ch]; if (ChannelDiffers(u, v, x.tol)) { diff = true; double e = (std::isfinite(u) && std::isfinite(v)) ? fabs(u - v) : 1e9; if (e > worst) worst = e; } }
                if (diff) { if (!count) at = p; ++count; }
            }
            if (count) { const double* u = &x.px[at * 4]; const double* v = &y.px[at * 4];
                add(x.name, Fmt("'%s' (%ux%u fmt %d): pixel (%zu,%zu): %s=(%.4g, %.4g, %.4g, %.4g) %s=(%.4g, %.4g, %.4g, %.4g) /255; %zu of %u pixels differ, worst channel difference %.4g (tolerance %.3g)",
                                x.name.c_str(), x.w, x.h, (int)x.fmt, at % x.w, at / x.w, an, u[0], u[1], u[2], u[3], bn, v[0], v[1], v[2], v[3], count, x.w * x.h, worst, x.tol)); }
        }
    }
    if (first.empty() && a.caps.size() != b.caps.size()) first = Fmt("%zu captures on %s, %zu on %s", a.caps.size(), an, b.caps.size(), bn);
    if (!others.empty()) { first += "; also differ:"; for (size_t i = 0; i < others.size() && i < 12; ++i) first += " '" + others[i] + "'"; if (others.size() > 12) first += Fmt(" (+%zu more)", others.size() - 12); }
    return first;
}

// =====================================================================================================================
// helpers written against Direct3D 11 only
// =====================================================================================================================
static const char* kCommon = R"(
struct VO { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VO VSFull(uint id : SV_VertexID) { VO o; o.uv = float2((id << 1) & 2, id & 2); o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1); return o; }
struct VC { float4 pos : SV_Position; float4 col : COLOR0; };
VC VSColor(float3 pos : POSITION, float4 col : COLOR0) { VC o; o.pos = float4(pos, 1); o.col = col; return o; }
float4 PSColor(VC i) : SV_Target { return i.col; }
)";
static ID3DBlob* Compile(const char* src, const char* entry, const char* target)
{
    static std::mutex lock; static std::map<std::string, ComPtr<ID3DBlob>> cache;
    std::string key = Fmt("%p|%s|%s", (const void*)src, entry, target);
    std::lock_guard<std::mutex> hold(lock);
    auto it = cache.find(key); if (it != cache.end()) return it->second.Get();
    std::string all = std::string(kCommon) + (src ? src : "");
    ComPtr<ID3DBlob> code, err;
    HRESULT hr = D3DCompile(all.data(), all.size(), entry, nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &code, &err);
    if (FAILED(hr)) Fail("shader %s (%s) does not compile: %s", entry, target, err ? (const char*)err->GetBufferPointer() : "?");
    cache[key] = code; return code.Get();
}
static ComPtr<ID3D11VertexShader> VS(D dev, const char* src, const char* entry) { ID3DBlob* b = Compile(src, entry, "vs_5_0"); ComPtr<ID3D11VertexShader> s; HR(dev->CreateVertexShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &s)); return s; }
static ComPtr<ID3D11PixelShader> PS(D dev, const char* src, const char* entry) { ID3DBlob* b = Compile(src, entry, "ps_5_0"); ComPtr<ID3D11PixelShader> s; HR(dev->CreatePixelShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &s)); return s; }
static ComPtr<ID3D11ComputeShader> CS(D dev, const char* src, const char* entry) { ID3DBlob* b = Compile(src, entry, "cs_5_0"); ComPtr<ID3D11ComputeShader> s; HR(dev->CreateComputeShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &s)); return s; }
static ComPtr<ID3D11InputLayout> Layout(D dev, const D3D11_INPUT_ELEMENT_DESC* e, UINT n, const char* src, const char* vsEntry)
{ ID3DBlob* b = Compile(src, vsEntry, "vs_5_0"); ComPtr<ID3D11InputLayout> l; HR(dev->CreateInputLayout(e, n, b->GetBufferPointer(), b->GetBufferSize(), &l)); return l; }

static ComPtr<ID3D11Texture2D> Tex2D(D dev, UINT w, UINT h, DXGI_FORMAT f, UINT bind, UINT mips = 1, UINT arr = 1, const D3D11_SUBRESOURCE_DATA* init = nullptr,
                                     D3D11_USAGE usage = D3D11_USAGE_DEFAULT, UINT cpu = 0, UINT misc = 0, UINT samples = 1)
{
    D3D11_TEXTURE2D_DESC d = {}; d.Width = w; d.Height = h; d.MipLevels = mips; d.ArraySize = arr; d.Format = f; d.SampleDesc.Count = samples; d.Usage = usage; d.BindFlags = bind; d.CPUAccessFlags = cpu; d.MiscFlags = misc;
    ComPtr<ID3D11Texture2D> t; HR(dev->CreateTexture2D(&d, init, &t)); return t;
}
static ComPtr<ID3D11ShaderResourceView> SRV(D dev, ID3D11Resource* r, const D3D11_SHADER_RESOURCE_VIEW_DESC* d = nullptr) { ComPtr<ID3D11ShaderResourceView> v; HR(dev->CreateShaderResourceView(r, d, &v)); return v; }
static ComPtr<ID3D11RenderTargetView> RTV(D dev, ID3D11Resource* r, const D3D11_RENDER_TARGET_VIEW_DESC* d = nullptr) { ComPtr<ID3D11RenderTargetView> v; HR(dev->CreateRenderTargetView(r, d, &v)); return v; }
static ComPtr<ID3D11UnorderedAccessView> UAV(D dev, ID3D11Resource* r, const D3D11_UNORDERED_ACCESS_VIEW_DESC* d = nullptr) { ComPtr<ID3D11UnorderedAccessView> v; HR(dev->CreateUnorderedAccessView(r, d, &v)); return v; }
struct Target { ComPtr<ID3D11Texture2D> tex; ComPtr<ID3D11RenderTargetView> rtv; ComPtr<ID3D11ShaderResourceView> srv; };
static Target MakeTarget(D dev, UINT w, UINT h, DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM, UINT samples = 1)
{ Target t; t.tex = Tex2D(dev, w, h, f, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 1, 1, nullptr, D3D11_USAGE_DEFAULT, 0, 0, samples); t.rtv = RTV(dev, t.tex.Get()); t.srv = SRV(dev, t.tex.Get()); return t; }
struct DepthT { ComPtr<ID3D11Texture2D> tex; ComPtr<ID3D11DepthStencilView> dsv, ro; ComPtr<ID3D11ShaderResourceView> srv, stencil; };
// typeless: R24G8_TYPELESS (the game's), R32_TYPELESS or R16_TYPELESS
static DepthT MakeDepth(D dev, UINT w, UINT h, DXGI_FORMAT typeless = DXGI_FORMAT_R24G8_TYPELESS)
{
    DXGI_FORMAT dsvF = typeless == DXGI_FORMAT_R24G8_TYPELESS ? DXGI_FORMAT_D24_UNORM_S8_UINT : typeless == DXGI_FORMAT_R32_TYPELESS ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_D16_UNORM;
    DXGI_FORMAT srvF = typeless == DXGI_FORMAT_R24G8_TYPELESS ? DXGI_FORMAT_R24_UNORM_X8_TYPELESS : typeless == DXGI_FORMAT_R32_TYPELESS ? DXGI_FORMAT_R32_FLOAT : DXGI_FORMAT_R16_UNORM;
    DepthT t; t.tex = Tex2D(dev, w, h, typeless, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
    D3D11_DEPTH_STENCIL_VIEW_DESC dd = {}; dd.Format = dsvF; dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
    HR(dev->CreateDepthStencilView(t.tex.Get(), &dd, &t.dsv));
    dd.Flags = D3D11_DSV_READ_ONLY_DEPTH | (typeless == DXGI_FORMAT_R24G8_TYPELESS ? D3D11_DSV_READ_ONLY_STENCIL : 0); HR(dev->CreateDepthStencilView(t.tex.Get(), &dd, &t.ro));
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {}; sd.Format = srvF; sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1; t.srv = SRV(dev, t.tex.Get(), &sd);
    if (typeless == DXGI_FORMAT_R24G8_TYPELESS) { sd.Format = DXGI_FORMAT_X24_TYPELESS_G8_UINT; t.stencil = SRV(dev, t.tex.Get(), &sd); }
    return t;
}
static void Viewport(C ctx, float w, float h, float minz = 0, float maxz = 1, float x = 0, float y = 0) { D3D11_VIEWPORT v = { x, y, w, h, minz, maxz }; ctx->RSSetViewports(1, &v); }
static void SetRT(C ctx, ID3D11RenderTargetView* r, ID3D11DepthStencilView* d = nullptr) { ctx->OMSetRenderTargets(r ? 1 : 0, r ? &r : nullptr, d); }
static void Clear(C ctx, ID3D11RenderTargetView* r, float R = 0, float G = 0, float B = 0, float A = 0) { float c[4] = { R, G, B, A }; ctx->ClearRenderTargetView(r, c); }
static ComPtr<ID3D11Buffer> Buf(D dev, UINT bytes, D3D11_USAGE usage, UINT bind, UINT cpu = 0, const void* init = nullptr, UINT misc = 0, UINT stride = 0)
{
    D3D11_BUFFER_DESC d = { bytes, usage, bind, cpu, misc, stride }; D3D11_SUBRESOURCE_DATA s = { init, 0, 0 };
    ComPtr<ID3D11Buffer> b; HR(dev->CreateBuffer(&d, init ? &s : nullptr, &b)); return b;
}
static ComPtr<ID3D11Buffer> DynCB(D dev, UINT bytes) { return Buf(dev, bytes, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE); }
static void* MapW(C ctx, ID3D11Resource* r, D3D11_MAP type, UINT sub = 0, UINT* pitch = nullptr)
{ D3D11_MAPPED_SUBRESOURCE m = {}; HR(ctx->Map(r, sub, type, 0, &m)); if (!m.pData) Fail("Map returned a null pointer"); if (pitch) *pitch = m.RowPitch; return m.pData; }
static void Discard(C ctx, ID3D11Buffer* b, const void* data, size_t n) { memcpy(MapW(ctx, b, D3D11_MAP_WRITE_DISCARD), data, n); ctx->Unmap(b, 0); }
static void Discard4(C ctx, ID3D11Buffer* b, float x, float y = 0, float z = 0, float w = 0) { float v[4] = { x, y, z, w }; Discard(ctx, b, v, sizeof v); }
static ComPtr<ID3D11SamplerState> Samp(D dev, D3D11_FILTER f, D3D11_TEXTURE_ADDRESS_MODE a, float minLod = -FLT_MAX, float maxLod = FLT_MAX, float bias = 0, D3D11_COMPARISON_FUNC cmp = D3D11_COMPARISON_NEVER, UINT aniso = 1)
{
    D3D11_SAMPLER_DESC d = {}; d.Filter = f; d.AddressU = d.AddressV = d.AddressW = a; d.MipLODBias = bias; d.MaxAnisotropy = aniso; d.ComparisonFunc = cmp;
    d.BorderColor[0] = 1; d.BorderColor[1] = 0; d.BorderColor[2] = 1; d.BorderColor[3] = 0.5f; d.MinLOD = minLod; d.MaxLOD = maxLod;
    ComPtr<ID3D11SamplerState> s; HR(dev->CreateSamplerState(&d, &s)); return s;
}
static D3D11_DEPTH_STENCIL_DESC DSDesc(BOOL depth = TRUE, D3D11_DEPTH_WRITE_MASK write = D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_FUNC func = D3D11_COMPARISON_LESS)
{
    D3D11_DEPTH_STENCIL_DESC d = {}; d.DepthEnable = depth; d.DepthWriteMask = write; d.DepthFunc = func; d.StencilReadMask = d.StencilWriteMask = 0xff;
    d.FrontFace.StencilFailOp = d.FrontFace.StencilDepthFailOp = d.FrontFace.StencilPassOp = D3D11_STENCIL_OP_KEEP; d.FrontFace.StencilFunc = D3D11_COMPARISON_ALWAYS; d.BackFace = d.FrontFace; return d;
}
static ComPtr<ID3D11DepthStencilState> DS(D dev, const D3D11_DEPTH_STENCIL_DESC& d) { ComPtr<ID3D11DepthStencilState> s; HR(dev->CreateDepthStencilState(&d, &s)); return s; }
static D3D11_RASTERIZER_DESC RSDesc(D3D11_CULL_MODE cull = D3D11_CULL_BACK, BOOL ccw = FALSE) { D3D11_RASTERIZER_DESC d = {}; d.FillMode = D3D11_FILL_SOLID; d.CullMode = cull; d.FrontCounterClockwise = ccw; d.DepthClipEnable = TRUE; return d; }
static ComPtr<ID3D11RasterizerState> RS(D dev, const D3D11_RASTERIZER_DESC& d) { ComPtr<ID3D11RasterizerState> s; HR(dev->CreateRasterizerState(&d, &s)); return s; }
static D3D11_BLEND_DESC BlendDesc()
{
    D3D11_BLEND_DESC d = {}; for (auto& t : d.RenderTarget) { t.SrcBlend = t.SrcBlendAlpha = D3D11_BLEND_ONE; t.DestBlend = t.DestBlendAlpha = D3D11_BLEND_ZERO; t.BlendOp = t.BlendOpAlpha = D3D11_BLEND_OP_ADD; t.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL; }
    return d;
}
static ComPtr<ID3D11BlendState> BS(D dev, const D3D11_BLEND_DESC& d) { ComPtr<ID3D11BlendState> s; HR(dev->CreateBlendState(&d, &s)); return s; }
static ULONG RefCount(IUnknown* p) { p->AddRef(); return p->Release(); }

// position + colour vertices
struct V { float x, y, z, r, g, b, a; };
static void Quad(std::vector<V>& v, float x0, float y0, float x1, float y1, float z, float r, float g, float b, float a = 1, bool ccw = false)
{
    V q[6] = { { x0, y1, z, r, g, b, a }, { x1, y1, z, r, g, b, a }, { x0, y0, z, r, g, b, a }, { x0, y0, z, r, g, b, a }, { x1, y1, z, r, g, b, a }, { x1, y0, z, r, g, b, a } };
    if (ccw) { std::swap(q[1], q[2]); std::swap(q[4], q[5]); }
    v.insert(v.end(), q, q + 6);
}
static const D3D11_INPUT_ELEMENT_DESC kColorLayout[2] = { { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 }, { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 } };
struct ColorPipe {
    ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11PixelShader> ps; ComPtr<ID3D11InputLayout> il;
    explicit ColorPipe(D dev) { vs = VS(dev, nullptr, "VSColor"); ps = PS(dev, nullptr, "PSColor"); il = Layout(dev, kColorLayout, 2, nullptr, "VSColor"); }
    void Bind(C ctx) { ctx->IASetInputLayout(il.Get()); ctx->VSSetShader(vs.Get(), nullptr, 0); ctx->PSSetShader(ps.Get(), nullptr, 0); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); }
    // a DEFAULT vertex buffer with initial data, bound at slot 0 and drawn
    static void Draw(D dev, C ctx, const std::vector<V>& v)
    { ComPtr<ID3D11Buffer> vb = Buf(dev, (UINT)(v.size() * sizeof(V)), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, v.data()); UINT stride = sizeof(V), off = 0; ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &off); ctx->Draw((UINT)v.size(), 0); }
    static void DrawQuad(D dev, C ctx, float x0, float y0, float x1, float y1, float z, float r, float g, float b, float a = 1, bool ccw = false) { std::vector<V> v; Quad(v, x0, y0, x1, y1, z, r, g, b, a, ccw); Draw(dev, ctx, v); }
};

static const char* kShowSrc = R"(
Texture2D<float> tD : register(t0); Texture2D<uint2> tS : register(t1);
float4 PSDepthShow(VO i) : SV_Target { return tD.Load(int3(i.pos.xy, 0)).xxxx; }
float4 PSStencilShow(VO i) : SV_Target { float s = tS.Load(int3(i.pos.xy, 0)).g / 255.0; return float4(s, s, s, 1); }
)";
static void ResetDrawState(C ctx) { ctx->RSSetState(nullptr); ctx->OMSetDepthStencilState(nullptr, 0); ctx->OMSetBlendState(nullptr, nullptr, 0xffffffffu); ctx->IASetInputLayout(nullptr); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); }
// Draws a depth (or stencil) view into a colour target and captures that. Leaves the pipeline state changed.
static void CapDepth(D dev, C ctx, const std::string& name, ID3D11ShaderResourceView* srv, UINT w, UINT h, bool stencil = false)
{
    Target t = MakeTarget(dev, w, h, stencil ? DXGI_FORMAT_R8G8B8A8_UNORM : DXGI_FORMAT_R32_FLOAT);
    ResetDrawState(ctx); SetRT(ctx, t.rtv.Get()); Viewport(ctx, (float)w, (float)h);
    ctx->VSSetShader(VS(dev, nullptr, "VSFull").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, kShowSrc, stencil ? "PSStencilShow" : "PSDepthShow").Get(), nullptr, 0);
    ctx->PSSetShaderResources(stencil ? 1 : 0, 1, &srv); ctx->Draw(3, 0);
    ID3D11ShaderResourceView* none = nullptr; ctx->PSSetShaderResources(stencil ? 1 : 0, 1, &none); SetRT(ctx, nullptr);
    CapTex(dev, ctx, name, t.tex.Get(), stencil ? 0 : 0.01);
}

// texel patterns and mip chains
static uint32_t Px(UINT x, UINT y, UINT seed) { UINT r = (x * 29 + seed * 53 + 7) & 255, g = (y * 37 + seed * 91 + 3) & 255, b = ((x ^ y) * 13 + seed * 17) & 255, a = 255 - (((x + y + seed) * 5) & 127); return r | g << 8 | b << 16 | a << 24; }
struct MipData {
    std::vector<std::vector<uint32_t>> levels; std::vector<UINT> pitch; std::vector<D3D11_SUBRESOURCE_DATA> init;
    void Add(UINT w, UINT h, UINT seed, UINT pad = 0) { std::vector<uint32_t> l((size_t)(w + pad) * h, 0xdeadbeef); for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) l[(size_t)y * (w + pad) + x] = Px(x, y, seed); levels.push_back(std::move(l)); pitch.push_back((w + pad) * 4); }
    const D3D11_SUBRESOURCE_DATA* Finish() { init.resize(levels.size()); for (size_t i = 0; i < levels.size(); ++i) { init[i].pSysMem = levels[i].data(); init[i].SysMemPitch = pitch[i]; init[i].SysMemSlicePitch = (UINT)(levels[i].size() * 4); } return init.data(); }
};
// slices x mips, subresource order (mip + slice * mips); seed of a level = seed0 + slice * 16 + mip
static void Chain(MipData& m, UINT w, UINT h, UINT mips, UINT slices, UINT seed0, UINT pad = 0)
{ for (UINT s = 0; s < slices; ++s) for (UINT i = 0; i < mips; ++i) m.Add(std::max(1u, w >> i), std::max(1u, h >> i), seed0 + s * 16 + i, pad); }

static const char* kTexSrc = R"(
cbuffer P : register(b0) { float4 prm; }   // x: lod or compare value, y: slice / w coordinate / face, z: uv scale, w: uv offset
Texture2D t2 : register(t0); Texture2DArray tA : register(t1); Texture3D t3 : register(t2); TextureCube tC : register(t3);
SamplerState s0 : register(s0); SamplerComparisonState sc : register(s1);
float2 UV(VO i) { return i.uv * prm.z + prm.w; }
float4 PS2D(VO i) : SV_Target { return t2.SampleLevel(s0, UV(i), prm.x); }
float4 PS2DAuto(VO i) : SV_Target { return t2.Sample(s0, UV(i)); }
float4 PSArr(VO i) : SV_Target { return tA.SampleLevel(s0, float3(UV(i), prm.y), prm.x); }
float4 PS3D(VO i) : SV_Target { return t3.SampleLevel(s0, float3(UV(i), prm.y), prm.x); }
float4 PSCube(VO i) : SV_Target
{
    float2 p = i.uv * 2 - 1; float3 d; int f = (int)prm.y;
    if (f == 0) d = float3(1, -p.y, -p.x); else if (f == 1) d = float3(-1, -p.y, p.x); else if (f == 2) d = float3(p.x, 1, p.y);
    else if (f == 3) d = float3(p.x, -1, -p.y); else if (f == 4) d = float3(p.x, -p.y, 1); else d = float3(-p.x, -p.y, -1);
    return tC.SampleLevel(s0, d, prm.x);
}
float4 PSShadow(VO i) : SV_Target { float s = t2.SampleCmpLevelZero(sc, UV(i), prm.x); return float4(s, s, s, 1); }
)";
// Full-target pass with one of the kTexSrc pixel shaders into a viewport cell. The caller binds views and samplers.
struct TexDraw {
    D dev; C ctx; ComPtr<ID3D11VertexShader> vs; ComPtr<ID3D11Buffer> cb; std::map<std::string, ComPtr<ID3D11PixelShader>> ps;
    TexDraw(D d, C c) : dev(d), ctx(c) { vs = VS(dev, nullptr, "VSFull"); cb = DynCB(dev, 16); }
    void Draw(const char* entry, float lod, float slice, float x, float y, float w, float h, float scale = 1, float offset = 0)
    {
        auto& p = ps[entry]; if (!p) p = PS(dev, kTexSrc, entry);
        ctx->IASetInputLayout(nullptr); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->VSSetShader(vs.Get(), nullptr, 0); ctx->PSSetShader(p.Get(), nullptr, 0);
        Discard4(ctx, cb.Get(), lod, slice, scale, offset); ctx->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
        Viewport(ctx, w, h, 0, 1, x, y); ctx->Draw(3, 0);
    }
};

// =====================================================================================================================
// 1. clears and read-back
// =====================================================================================================================
static void S01a_ClearRtvCopyToStaging(D dev, C ctx)
{
    const DXGI_FORMAT f[] = { DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R10G10B10A2_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_R32_FLOAT };
    for (DXGI_FORMAT fmt : f) { Target t = MakeTarget(dev, 37, 21, fmt); Clear(ctx, t.rtv.Get(), 0.25f, 0.5f, 0.75f, 1); CapTex(dev, ctx, Fmt("clear fmt %d", (int)fmt), t.tex.Get()); }
    // two clears in a row, and a clear after the first read-back
    Target t = MakeTarget(dev, 64, 64); Clear(ctx, t.rtv.Get(), 1, 0, 0, 1); Clear(ctx, t.rtv.Get(), 0, 1, 0, 0.5f); CapTex(dev, ctx, "second clear wins", t.tex.Get());
    Clear(ctx, t.rtv.Get(), 0, 0, 1, 1); CapTex(dev, ctx, "clear after read-back", t.tex.Get());
}
static void S01b_ClearDepthSampleSrv(D dev, C ctx)
{
    DepthT d = MakeDepth(dev, 64, 48);
    ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.375f, 0x5a); CapDepth(dev, ctx, "depth 0.375", d.srv.Get(), 64, 48);
    ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH, 1.0f, 0); CapDepth(dev, ctx, "depth 1", d.srv.Get(), 64, 48);
    ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH, 0.0f, 0); CapDepth(dev, ctx, "depth 0", d.srv.Get(), 64, 48);
}
static void S01c_ClearStencilPartial(D dev, C ctx)
{
    DepthT d = MakeDepth(dev, 32, 32);
    ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.25f, 0x5a); CapDepth(dev, ctx, "stencil 0x5a", d.stencil.Get(), 32, 32, true);
    ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH, 0.75f, 0x11); CapDepth(dev, ctx, "stencil kept by a depth-only clear", d.stencil.Get(), 32, 32, true); CapDepth(dev, ctx, "depth 0.75", d.srv.Get(), 32, 32);
    ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_STENCIL, 0.1f, 0x33); CapDepth(dev, ctx, "stencil 0x33", d.stencil.Get(), 32, 32, true); CapDepth(dev, ctx, "depth kept by a stencil-only clear", d.srv.Get(), 32, 32);
    ctx->ClearDepthStencilView(d.ro.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.5f, 0x77); CapDepth(dev, ctx, "depth after a clear through the read-only view", d.srv.Get(), 32, 32);
}

// =====================================================================================================================
// 2. dynamic vertex buffers
// =====================================================================================================================
static void S02a_DynamicVbDiscard(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); Viewport(ctx, 64, 64);
    ColorPipe p(dev); p.Bind(ctx);
    ComPtr<ID3D11Buffer> vb = Buf(dev, 3 * sizeof(V), D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE);
    UINT stride = sizeof(V), off = 0; ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &off);
    V a[3] = { { -0.9f, 0.9f, 0, 1, 0, 0, 1 }, { -0.1f, 0.9f, 0, 0, 1, 0, 1 }, { -0.9f, -0.9f, 0, 0, 0, 1, 1 } }; Discard(ctx, vb.Get(), a, sizeof a); ctx->Draw(3, 0);
    V b[3] = { { 0.1f, 0.9f, 0, 1, 1, 0, 1 }, { 0.9f, -0.9f, 0, 0, 1, 1, 1 }, { 0.1f, -0.9f, 0, 1, 0, 1, 1 } }; Discard(ctx, vb.Get(), b, sizeof b); ctx->Draw(3, 0);   // not bound again
    CapTex(dev, ctx, "two triangles", t.tex.Get(), 1);
}
static void S02b_DynamicVbRingNoOverwrite(D dev, C ctx)
{
    Target t = MakeTarget(dev, 80, 32); Clear(ctx, t.rtv.Get(), 0.1f, 0.1f, 0.1f, 1); SetRT(ctx, t.rtv.Get()); Viewport(ctx, 80, 32);
    ColorPipe p(dev); p.Bind(ctx);
    ComPtr<ID3D11Buffer> vb = Buf(dev, 65536, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE);
    UINT stride = sizeof(V), zero = 0, offset = 0; ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &zero);
    for (int i = 0; i < 10; ++i) {
        std::vector<V> q; float x0 = -1 + (i % 5) * 0.4f, y0 = i < 5 ? 0.0f : -1.0f; Quad(q, x0 + 0.05f, y0 + 0.1f, x0 + 0.35f, y0 + 0.9f, 0, (i & 1) ? 1.0f : 0.3f, (i & 2) ? 1.0f : 0.2f, (i & 4) ? 1.0f : 0.4f);
        bool wrap = i == 0 || i == 6; if (wrap) offset = 0;
        unsigned char* m = (unsigned char*)MapW(ctx, vb.Get(), wrap ? D3D11_MAP_WRITE_DISCARD : D3D11_MAP_WRITE_NO_OVERWRITE); memcpy(m + offset, q.data(), q.size() * sizeof(V)); ctx->Unmap(vb.Get(), 0);
        if (i & 1) { ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &offset); ctx->Draw(6, 0); }
        else { ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &zero); ctx->Draw(6, offset / sizeof(V)); }
        offset += (UINT)(q.size() * sizeof(V));
    }
    CapTex(dev, ctx, "ten quads from one ring", t.tex.Get());
}
// Scaleform: dynamic vertex AND index buffers, only ever WRITE_NO_OVERWRITE, meshes kept across flushes.
static void S02c_DynamicVbIbNoOverwriteOnly(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 32); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); Viewport(ctx, 64, 32);
    ColorPipe p(dev); p.Bind(ctx);
    ComPtr<ID3D11Buffer> vb = Buf(dev, 16384, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE), ib = Buf(dev, 4096, D3D11_USAGE_DYNAMIC, D3D11_BIND_INDEX_BUFFER, D3D11_CPU_ACCESS_WRITE);
    UINT stride = sizeof(V);
    for (int i = 0; i < 4; ++i) {
        float x0 = -1 + i * 0.5f; V q[4] = { { x0 + 0.05f, 0.8f, 0, 1, i * 0.3f, 0, 1 }, { x0 + 0.45f, 0.8f, 0, 0, 1, i * 0.3f, 1 }, { x0 + 0.05f, -0.8f, 0, 0, 0, 1, 1 }, { x0 + 0.45f, -0.8f, 0, 1, 1, 1, 1 } }; uint16_t idx[6] = { 0, 1, 2, 2, 1, 3 };
        UINT vOff = i * 512, iOff = i * 64;
        unsigned char* m = (unsigned char*)MapW(ctx, vb.Get(), D3D11_MAP_WRITE_NO_OVERWRITE); memcpy(m + vOff, q, sizeof q);
        unsigned char* n = (unsigned char*)MapW(ctx, ib.Get(), D3D11_MAP_WRITE_NO_OVERWRITE); memcpy(n + iOff, idx, sizeof idx);
        ctx->Unmap(vb.Get(), 0); ctx->Unmap(ib.Get(), 0);
        ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &vOff); ctx->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0); ctx->DrawIndexed(6, iOff / 2, 0);
        if (i == 1) ctx->Flush();
    }
    // meshes written earlier are drawn again after a flush
    UINT vOff = 0; Viewport(ctx, 64, 16, 0, 1, 0, 16); ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &vOff); ctx->DrawIndexed(6, 0, 0);
    CapTex(dev, ctx, "four meshes", t.tex.Get());
}

// =====================================================================================================================
// 3. one DEFAULT buffer holding vertices and indices, filled through a dynamic ring + CopySubresourceRegion
// =====================================================================================================================
static n11::DeviceCom* AsN11(D dev) { void* p = nullptr; if (SUCCEEDED(dev->QueryInterface(n11::IID_Native11, &p)) && p) { dev->Release(); return static_cast<n11::DeviceCom*>(dev); } return nullptr; }
// Blocks of many sizes filled with 0xCC, allocated right after objects are released: memory a dangling pointer would now hit.
struct Groom {
    std::vector<std::pair<unsigned char*, size_t>> blocks;
    Groom() { for (size_t size = 32; size <= 1536; size += 16) for (int k = 0; k < 40; ++k) { unsigned char* p = (unsigned char*)malloc(size); if (!p) continue; memset(p, 0xcc, size); blocks.push_back({ p, size }); } }
    long long Damaged() const { long long n = 0; for (auto& b : blocks) for (size_t i = 0; i < b.second; ++i) if (b.first[i] != 0xcc) { ++n; break; } return n; }
    ~Groom() { for (auto& b : blocks) free(b.first); }
};
static void S03_SharedBufferVbIbCopyRegion(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); Viewport(ctx, 64, 64);
    ColorPipe p(dev); p.Bind(ctx);
    ComPtr<ID3D11Buffer> big = Buf(dev, 65536, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER | D3D11_BIND_INDEX_BUFFER | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, nullptr, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS);
    ComPtr<ID3D11Buffer> ring = Buf(dev, 8192, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE);
    const UINT vAt[2] = { 4096, 8192 }, iAt[2] = { 32768, 33024 }; UINT ringAt = 0;
    for (int k = 0; k < 2; ++k) {
        float x0 = k ? 0.1f : -0.9f; V q[4] = { { x0, 0.9f, 0, 1, 0, 0, 1 }, { x0 + 0.8f, 0.9f, 0, 0, 1, 0, 1 }, { x0, -0.9f, 0, 0, 0, 1, 1 }, { x0 + 0.8f, -0.9f, 0, 1, 1, k ? 0.0f : 1.0f, 1 } }; uint16_t idx[6] = { 0, 1, 2, 2, 1, 3 };
        unsigned char* m = (unsigned char*)MapW(ctx, ring.Get(), k ? D3D11_MAP_WRITE_NO_OVERWRITE : D3D11_MAP_WRITE_DISCARD);
        memcpy(m + ringAt, q, sizeof q); memcpy(m + ringAt + 256, idx, sizeof idx); ctx->Unmap(ring.Get(), 0);
        D3D11_BOX vb = { ringAt, 0, 0, ringAt + (UINT)sizeof q, 1, 1 }, ib = { ringAt + 256, 0, 0, ringAt + 256 + (UINT)sizeof idx, 1, 1 };
        ctx->CopySubresourceRegion(big.Get(), 0, vAt[k], 0, 0, ring.Get(), 0, &vb); ctx->CopySubresourceRegion(big.Get(), 0, iAt[k], 0, 0, ring.Get(), 0, &ib);
        ringAt += 512;
    }
    UINT stride = sizeof(V);
    for (int k = 0; k < 2; ++k) { ctx->IASetVertexBuffers(0, 1, big.GetAddressOf(), &stride, &vAt[k]); ctx->IASetIndexBuffer(big.Get(), DXGI_FORMAT_R16_UINT, iAt[k]); ctx->DrawIndexed(6, 0, 0); }
    CapTex(dev, ctx, "two indexed quads", t.tex.Get());
    ComPtr<ID3D11Buffer> st = Buf(dev, 65536, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ); ctx->CopyResource(st.Get(), big.Get());
    D3D11_MAPPED_SUBRESOURCE m = {}; HR(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m));
    CapBytes("vertices 0 read back", (unsigned char*)m.pData + vAt[0], 4 * sizeof(V)); CapBytes("vertices 1 read back", (unsigned char*)m.pData + vAt[1], 4 * sizeof(V));
    CapBytes("indices 0 read back", (unsigned char*)m.pData + iAt[0], 12); CapBytes("indices 1 read back", (unsigned char*)m.pData + iAt[1], 12); ctx->Unmap(st.Get(), 0);
    // the same buffer as vertex and index buffer for many draws in a row (the game's static geometry lives in such heaps)
    n11::DeviceCom* n = AsN11(dev); UINT64 barriers = n ? n->immediate->statBarriers : 0;
    Clear(ctx, t.rtv.Get(), 0, 0, 0, 1);
    for (int i = 0; i < 100; ++i) { int k = i & 1; Viewport(ctx, 6, 6, 0, 1, (float)(i % 10) * 6, (float)(i / 10) * 6); ctx->IASetVertexBuffers(0, 1, big.GetAddressOf(), &stride, &vAt[k]); ctx->IASetIndexBuffer(big.Get(), DXGI_FORMAT_R16_UINT, iAt[k]); ctx->DrawIndexed(6, 0, 0); }
    if (n) Note("n11 recorded %llu resource-state transitions for 100 indexed draws out of one shared vertex+index buffer", n->immediate->statBarriers - barriers);
    CapTex(dev, ctx, "100 draws from the shared buffer", t.tex.Get());
}

// =====================================================================================================================
// 4. constant buffers
// =====================================================================================================================
static const char* kCbSrc = R"(
cbuffer A : register(b0) { float4 a; } cbuffer B : register(b1) { float4 b; } cbuffer Cc : register(b2) { float4 c; } cbuffer Dd : register(b12) { float4 d; }
float4 PSCb(VO i) : SV_Target { return a; }
float4 PSCbPlusUnbound(VO i) : SV_Target { return a + b; }
VC VSSlots(uint id : SV_VertexID) { VC o; float2 uv = float2((id << 1) & 2, id & 2); o.pos = float4((uv * float2(2, -2) + float2(-1, 1)) * d.w, 0, 1); o.col = a + b + c + float4(d.xyz, 0); return o; }
float4 PSSlots(VC i) : SV_Target { return float4(a.x, b.y, c.z, 1) * d.w + i.col; }
cbuffer Big : register(b3) { float4 arr[4095]; } cbuffer Idx : register(b4) { uint idx; }
float4 PSBig(VO i) : SV_Target { return arr[idx]; }
)";
static void S04a_CbDiscardBetweenDrawsNoRebind(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get());
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->VSSetShader(VS(dev, nullptr, "VSFull").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, kCbSrc, "PSCb").Get(), nullptr, 0);
    ComPtr<ID3D11Buffer> cb = DynCB(dev, 16); ctx->PSSetConstantBuffers(0, 1, cb.GetAddressOf());   // bound once
    for (int i = 0; i < 4; ++i) { Discard4(ctx, cb.Get(), i == 0 || i == 3, i == 1 || i == 3, i == 2 ? 1.0f : 0.25f, 1); Viewport(ctx, 32, 32, 0, 1, (float)(i % 2) * 32, (float)(i / 2) * 32); ctx->Draw(3, 0); }
    CapTex(dev, ctx, "four quadrants", t.tex.Get());
}
static void S04b_CbSlots0_1_2_12VsPs(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); Viewport(ctx, 64, 64);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->VSSetShader(VS(dev, kCbSrc, "VSSlots").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, kCbSrc, "PSSlots").Get(), nullptr, 0);
    ComPtr<ID3D11Buffer> v[4], p[4]; const UINT slot[4] = { 0, 1, 2, 12 };
    const float vv[4][4] = { { 0.1f, 0, 0, 0 }, { 0, 0.2f, 0, 0 }, { 0, 0, 0.05f, 0 }, { 0.3f, 0, 0, 0.5f } }, pv[4][4] = { { 0.2f, 9, 9, 9 }, { 9, 0.4f, 9, 9 }, { 9, 9, 0.6f, 9 }, { 9, 9, 9, 1 } };
    for (int i = 0; i < 4; ++i) { v[i] = DynCB(dev, 16); p[i] = DynCB(dev, 16); Discard(ctx, v[i].Get(), vv[i], 16); Discard(ctx, p[i].Get(), pv[i], 16); ctx->VSSetConstantBuffers(slot[i], 1, v[i].GetAddressOf()); ctx->PSSetConstantBuffers(slot[i], 1, p[i].GetAddressOf()); }
    ctx->Draw(3, 0); CapTex(dev, ctx, "slots", t.tex.Get(), 1);
}
static void S04c_Cb65520Bytes(D dev, C ctx)
{
    Target t = MakeTarget(dev, 96, 32); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get());
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->VSSetShader(VS(dev, nullptr, "VSFull").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, kCbSrc, "PSBig").Get(), nullptr, 0);
    ComPtr<ID3D11Buffer> big = DynCB(dev, 65520), idx = DynCB(dev, 16);
    std::vector<float> data(4095 * 4); for (int i = 0; i < 4095; ++i) { data[i * 4] = (i % 256) / 255.0f; data[i * 4 + 1] = (i / 256) / 16.0f; data[i * 4 + 2] = 0.5f; data[i * 4 + 3] = 1; }
    Discard(ctx, big.Get(), data.data(), 65520); ctx->PSSetConstantBuffers(3, 1, big.GetAddressOf()); ctx->PSSetConstantBuffers(4, 1, idx.GetAddressOf());
    const UINT which[3] = { 0, 2000, 4094 };
    for (int i = 0; i < 3; ++i) { UINT v[4] = { which[i], 0, 0, 0 }; Discard(ctx, idx.Get(), v, 16); Viewport(ctx, 32, 32, 0, 1, (float)i * 32, 0); ctx->Draw(3, 0); }
    CapTex(dev, ctx, "elements 0, 2000, 4094", t.tex.Get());
}
static void S04d_CbDefaultUpdateSubresource(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 32); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get());
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->VSSetShader(VS(dev, nullptr, "VSFull").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, kCbSrc, "PSCb").Get(), nullptr, 0);
    float first[4] = { 1, 0.5f, 0, 1 }; ComPtr<ID3D11Buffer> cb = Buf(dev, 16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, first); ctx->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
    Viewport(ctx, 32, 32); ctx->Draw(3, 0);
    float second[4] = { 0, 0.25f, 1, 1 }; ctx->UpdateSubresource(cb.Get(), 0, nullptr, second, 0, 0); Viewport(ctx, 32, 32, 0, 1, 32, 0); ctx->Draw(3, 0);
    CapTex(dev, ctx, "initial data, then UpdateSubresource", t.tex.Get());
}
static void S04e_CbUnboundReadsZero(D dev, C ctx)
{
    Target t = MakeTarget(dev, 32, 32); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); Viewport(ctx, 32, 32);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->VSSetShader(VS(dev, nullptr, "VSFull").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, kCbSrc, "PSCbPlusUnbound").Get(), nullptr, 0);
    ComPtr<ID3D11Buffer> cb = DynCB(dev, 16); Discard4(ctx, cb.Get(), 0.25f, 0.5f, 0.75f, 1); ctx->PSSetConstantBuffers(0, 1, cb.GetAddressOf()); ctx->Draw(3, 0);
    CapTex(dev, ctx, "b0 + unbound b1", t.tex.Get());
}

// =====================================================================================================================
// 5. render targets, blend, depth, stencil, rasterizer
// =====================================================================================================================
static const char* kMrtSrc = R"(
struct O4 { float4 a : SV_Target0; float4 b : SV_Target1; float4 c : SV_Target2; float4 d : SV_Target3; };
O4 PSMrt(VC i) { O4 o; o.a = i.col; o.b = i.col.bgra * 2; o.c = float4(i.col.rg * 4, -1, 0.5); o.d = float4(i.col.rgb * 0.5, 1); return o; }
struct O2 { float4 a : SV_Target0; float4 b : SV_Target1; };
O2 PSMrt2(VC i) { O2 o; o.a = i.col; o.b = i.col; return o; }
)";
static void S05a_Mrt4FormatsDepth(D dev, C ctx)
{
    const DXGI_FORMAT f[4] = { DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R10G10B10A2_UNORM };
    Target t[4]; ID3D11RenderTargetView* r[4]; DepthT d = MakeDepth(dev, 64, 64);
    for (int i = 0; i < 4; ++i) { t[i] = MakeTarget(dev, 64, 64, f[i]); r[i] = t[i].rtv.Get(); Clear(ctx, r[i], 0.1f * i, 0.2f, 0.3f, 1); }
    ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 0);
    ctx->OMSetRenderTargets(4, r, d.dsv.Get()); Viewport(ctx, 64, 64);
    ColorPipe p(dev); p.Bind(ctx); ctx->PSSetShader(PS(dev, kMrtSrc, "PSMrt").Get(), nullptr, 0);
    std::vector<V> v; Quad(v, -0.5f, -1, 1, 0.5f, 0.4f, 0.2f, 0.6f, 0.9f, 0.7f); V tri[3] = { { -1, 1, 0.2f, 1, 0, 0, 1 }, { 0, 1, 0.2f, 0, 1, 0, 1 }, { -1, 0, 0.2f, 0, 0, 1, 1 } }; v.insert(v.end(), tri, tri + 3);
    ColorPipe::Draw(dev, ctx, v);
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    for (int i = 0; i < 4; ++i) CapTex(dev, ctx, Fmt("target %d", i), t[i].tex.Get(), 1);
    CapDepth(dev, ctx, "depth", d.srv.Get(), 64, 64);
}
static void S05b_BlendStates(D dev, C ctx)
{
    Target t0 = MakeTarget(dev, 64, 64), t1 = MakeTarget(dev, 64, 64); Clear(ctx, t0.rtv.Get(), 0.2f, 0.3f, 0.4f, 1); Clear(ctx, t1.rtv.Get(), 0.2f, 0.3f, 0.4f, 1);
    ID3D11RenderTargetView* r[2] = { t0.rtv.Get(), t1.rtv.Get() }; ctx->OMSetRenderTargets(2, r, nullptr); Viewport(ctx, 64, 64);
    ColorPipe p(dev); p.Bind(ctx); ctx->PSSetShader(PS(dev, kMrtSrc, "PSMrt2").Get(), nullptr, 0);
    D3D11_BLEND_DESC alpha = BlendDesc(); alpha.RenderTarget[0].BlendEnable = TRUE; alpha.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA; alpha.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA; alpha.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE; alpha.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_INV_SRC_ALPHA;
    D3D11_BLEND_DESC add = BlendDesc(); add.RenderTarget[0].BlendEnable = TRUE; add.RenderTarget[0].SrcBlend = add.RenderTarget[0].DestBlend = add.RenderTarget[0].SrcBlendAlpha = add.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    D3D11_BLEND_DESC mask0 = BlendDesc(); mask0.RenderTarget[0].RenderTargetWriteMask = 0;
    D3D11_BLEND_DESC ind = alpha; ind.IndependentBlendEnable = TRUE; ind.RenderTarget[1] = BlendDesc().RenderTarget[0]; ind.RenderTarget[1].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_ALPHA;
    D3D11_BLEND_DESC fac = BlendDesc(); fac.RenderTarget[0].BlendEnable = TRUE; fac.RenderTarget[0].SrcBlend = D3D11_BLEND_BLEND_FACTOR; fac.RenderTarget[0].DestBlend = D3D11_BLEND_INV_BLEND_FACTOR; fac.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_BLEND_FACTOR; fac.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ZERO;
    D3D11_BLEND_DESC sub = BlendDesc(); sub.RenderTarget[0].BlendEnable = TRUE; sub.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE; sub.RenderTarget[0].DestBlend = D3D11_BLEND_ONE; sub.RenderTarget[0].BlendOp = D3D11_BLEND_OP_REV_SUBTRACT; sub.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO; sub.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
    const D3D11_BLEND_DESC* all[7] = { &alpha, &add, &mask0, &ind, &fac, &sub, nullptr }; const float factor[4] = { 0.5f, 0.25f, 1, 1 };
    for (int i = 0; i < 7; ++i) {
        ComPtr<ID3D11BlendState> s; if (all[i]) s = BS(dev, *all[i]);
        ctx->OMSetBlendState(s.Get(), i == 4 ? factor : nullptr, 0xffffffffu);
        float y1 = 1 - i * (2.0f / 7), y0 = y1 - 2.0f / 7 + 0.04f; ColorPipe::DrawQuad(dev, ctx, -0.9f, y0, 0.9f, y1, 0, 1, 0.5f, 0.25f, 0.5f);
    }
    // sample mask 0 draws nothing
    ctx->OMSetBlendState(nullptr, nullptr, 0); ColorPipe::DrawQuad(dev, ctx, -1, -1, -0.95f, 1, 0, 1, 1, 1, 1);
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    CapTex(dev, ctx, "target 0", t0.tex.Get(), 1); CapTex(dev, ctx, "target 1", t1.tex.Get(), 1);
}
static void S05c_DepthStates(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 64); DepthT d = MakeDepth(dev, 64, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 0);
    SetRT(ctx, t.rtv.Get(), d.dsv.Get()); Viewport(ctx, 64, 64); ColorPipe p(dev); p.Bind(ctx);
    auto lessEq = DS(dev, DSDesc(TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_LESS_EQUAL)), lessEqNoWrite = DS(dev, DSDesc(TRUE, D3D11_DEPTH_WRITE_MASK_ZERO, D3D11_COMPARISON_LESS_EQUAL));
    auto off = DS(dev, DSDesc(FALSE)), greater = DS(dev, DSDesc(TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_GREATER)), never = DS(dev, DSDesc(TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_NEVER));
    ColorPipe::DrawQuad(dev, ctx, -1, -1, 1, 1, 0.5f, 1, 0, 0);                                                              // default state: red at 0.5
    ColorPipe::DrawQuad(dev, ctx, -1, -1, -0.33f, 1, 0.5f, 0, 1, 0);                                                         // LESS at the same depth: fails
    ctx->OMSetDepthStencilState(lessEq.Get(), 0); ColorPipe::DrawQuad(dev, ctx, -0.33f, -1, 0.33f, 1, 0.5f, 0, 0, 1);        // LESS_EQUAL: passes
    ctx->OMSetDepthStencilState(lessEqNoWrite.Get(), 0); ColorPipe::DrawQuad(dev, ctx, 0.33f, -1, 1, 1, 0.2f, 1, 1, 1);      // passes, depth stays 0.5
    ctx->OMSetDepthStencilState(nullptr, 0); ColorPipe::DrawQuad(dev, ctx, 0.5f, 0, 1, 1, 0.3f, 1, 1, 0);                    // passes only if depth was not written
    ctx->OMSetDepthStencilState(off.Get(), 0); ColorPipe::DrawQuad(dev, ctx, -1, -1, 1, -0.8f, 0.9f, 1, 0, 1);               // depth off: drawn, not written
    ctx->OMSetDepthStencilState(greater.Get(), 0); ColorPipe::DrawQuad(dev, ctx, -1, -0.8f, 1, -0.6f, 0.7f, 0, 1, 1);        // GREATER: passes, writes 0.7
    ctx->OMSetDepthStencilState(never.Get(), 0); ColorPipe::DrawQuad(dev, ctx, -1, -0.6f, 1, -0.4f, 0.0f, 0.5f, 0.5f, 0.5f); // NEVER
    SetRT(ctx, nullptr); CapTex(dev, ctx, "colour", t.tex.Get()); CapDepth(dev, ctx, "depth", d.srv.Get(), 64, 64);
}
static void S05d_StencilStates(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 64); DepthT d = MakeDepth(dev, 64, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 0);
    SetRT(ctx, t.rtv.Get(), d.dsv.Get()); Viewport(ctx, 64, 64); ColorPipe p(dev); p.Bind(ctx);
    D3D11_DEPTH_STENCIL_DESC a = DSDesc(FALSE); a.StencilEnable = TRUE; a.StencilWriteMask = 0x0f; a.FrontFace.StencilPassOp = a.BackFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE;
    ctx->OMSetDepthStencilState(DS(dev, a).Get(), 0x85); ColorPipe::DrawQuad(dev, ctx, -1, -1, 0, 1, 0.5f, 1, 0, 0);                    // left half: stencil 0x05
    D3D11_DEPTH_STENCIL_DESC b = DSDesc(FALSE); b.StencilEnable = TRUE; b.StencilReadMask = 0x0f; b.StencilWriteMask = 0; b.FrontFace.StencilFunc = b.BackFace.StencilFunc = D3D11_COMPARISON_EQUAL;
    ctx->OMSetDepthStencilState(DS(dev, b).Get(), 0xf5); ColorPipe::DrawQuad(dev, ctx, -1, 0.2f, 1, 1, 0.5f, 0, 1, 0);                  // EQUAL under the read mask: left only
    D3D11_DEPTH_STENCIL_DESC c = DSDesc(FALSE); c.StencilEnable = TRUE; c.StencilWriteMask = 0; c.FrontFace.StencilFunc = c.BackFace.StencilFunc = D3D11_COMPARISON_NOT_EQUAL;
    ctx->OMSetDepthStencilState(DS(dev, c).Get(), 0x05); ColorPipe::DrawQuad(dev, ctx, -1, -1, 1, -0.2f, 0.5f, 0, 0, 1);                // NOT_EQUAL: right only
    ctx->OMSetDepthStencilState(DS(dev, c).Get(), 0x00); ColorPipe::DrawQuad(dev, ctx, -1, -0.2f, 1, 0.0f, 0.5f, 1, 1, 0);              // same state, another reference: left only
    D3D11_DEPTH_STENCIL_DESC two = DSDesc(FALSE); two.StencilEnable = TRUE; two.FrontFace.StencilPassOp = D3D11_STENCIL_OP_INCR_SAT; two.BackFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE;
    ComPtr<ID3D11RasterizerState> none = RS(dev, RSDesc(D3D11_CULL_NONE)); ctx->RSSetState(none.Get()); ctx->OMSetDepthStencilState(DS(dev, two).Get(), 0x40);
    ColorPipe::DrawQuad(dev, ctx, -1, 0.6f, 1, 1, 0.5f, 0.3f, 0.3f, 0.3f); ColorPipe::DrawQuad(dev, ctx, -1, 0.2f, 1, 0.6f, 0.5f, 0.6f, 0.6f, 0.6f, 1, true);   // front: +1, back: 0x40
    D3D11_DEPTH_STENCIL_DESC df = DSDesc(TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_LESS); df.StencilEnable = TRUE; df.FrontFace.StencilDepthFailOp = df.BackFace.StencilDepthFailOp = D3D11_STENCIL_OP_INVERT;
    ctx->OMSetDepthStencilState(DS(dev, df).Get(), 0); ColorPipe::DrawQuad(dev, ctx, -1, -0.7f, 1, -0.4f, 1.0f, 1, 1, 1);               // depth fails: stencil inverted
    SetRT(ctx, nullptr); CapTex(dev, ctx, "colour", t.tex.Get()); CapDepth(dev, ctx, "stencil", d.stencil.Get(), 64, 64, true);
}
static void S05e_RasterCullFrontCcw(D dev, C ctx)
{
    Target t = MakeTarget(dev, 96, 32); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); ColorPipe p(dev); p.Bind(ctx);
    const D3D11_CULL_MODE cull[3] = { D3D11_CULL_BACK, D3D11_CULL_FRONT, D3D11_CULL_NONE };
    for (int ccw = 0; ccw < 2; ++ccw) for (int k = 0; k < 3; ++k) for (int row = 0; row < 2; ++row) {
        ctx->RSSetState(RS(dev, RSDesc(cull[k], ccw ? FALSE : TRUE)).Get()); Viewport(ctx, 16, 16, 0, 1, (float)(ccw * 3 + k) * 16, (float)row * 16);
        V tri[3] = { { -0.8f, 0.8f, 0, 1, row ? 0.0f : 1.0f, 0, 1 }, { 0.8f, 0.8f, 0, 1, row ? 0.0f : 1.0f, 0, 1 }, { -0.8f, -0.8f, 0, 1, row ? 0.0f : 1.0f, 0, 1 } }; if (row) std::swap(tri[1], tri[2]);
        ColorPipe::Draw(dev, ctx, std::vector<V>(tri, tri + 3));
    }
    CapTex(dev, ctx, "cull grid", t.tex.Get());
}
static void S05f_DepthBiasAndClip(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 64); DepthT d = MakeDepth(dev, 64, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 0);
    SetRT(ctx, t.rtv.Get(), d.dsv.Get()); Viewport(ctx, 64, 64); ColorPipe p(dev); p.Bind(ctx);
    ColorPipe::DrawQuad(dev, ctx, -1, -1, 1, 1, 0.5f, 1, 0, 0);
    D3D11_RASTERIZER_DESC r = RSDesc(); r.DepthBias = -100; ctx->RSSetState(RS(dev, r).Get()); ColorPipe::DrawQuad(dev, ctx, -1, 0, 0, 1, 0.5f, 0, 1, 0);                      // pulled nearer: passes LESS
    r.DepthBias = 100; ctx->RSSetState(RS(dev, r).Get()); ctx->OMSetDepthStencilState(DS(dev, DSDesc(TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_LESS_EQUAL)).Get(), 0);
    ColorPipe::DrawQuad(dev, ctx, 0, 0, 1, 1, 0.5f, 0, 0, 1);                                                                                                               // pushed away: fails LESS_EQUAL
    r = RSDesc(); r.SlopeScaledDepthBias = -2; r.DepthBiasClamp = -0.01f; ctx->RSSetState(RS(dev, r).Get()); ctx->OMSetDepthStencilState(nullptr, 0);
    V s[6] = { { -1, 0, 0.45f, 1, 1, 0, 1 }, { 0, 0, 0.55f, 1, 1, 0, 1 }, { -1, -1, 0.45f, 1, 1, 0, 1 }, { -1, -1, 0.45f, 1, 1, 0, 1 }, { 0, 0, 0.55f, 1, 1, 0, 1 }, { 0, -1, 0.55f, 1, 1, 0, 1 } };
    ColorPipe::Draw(dev, ctx, std::vector<V>(s, s + 6));                                                                                                                    // sloped against the plane at 0.5
    r = RSDesc(); r.DepthClipEnable = FALSE; ctx->RSSetState(RS(dev, r).Get()); ctx->OMSetDepthStencilState(DS(dev, DSDesc(TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_ALWAYS)).Get(), 0);
    ColorPipe::DrawQuad(dev, ctx, 0, -1, 0.5f, 0, 1.5f, 0, 1, 1);                                                                                                           // beyond the far plane, clip off: drawn
    ctx->RSSetState(nullptr); ColorPipe::DrawQuad(dev, ctx, 0.5f, -1, 1, 0, 1.5f, 1, 0, 1);                                                                                 // clip on: not drawn
    SetRT(ctx, nullptr); CapTex(dev, ctx, "colour", t.tex.Get()); CapDepth(dev, ctx, "depth", d.srv.Get(), 64, 64);
}
static void S05g_ScissorRects(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); ColorPipe p(dev); p.Bind(ctx);
    D3D11_RASTERIZER_DESC on = RSDesc(); on.ScissorEnable = TRUE; ComPtr<ID3D11RasterizerState> sOn = RS(dev, on);
    D3D11_RECT a = { 10, 10, 30, 40 }, b = { 35, 5, 60, 20 }, c = { 0, 44, 64, 50 };
    ctx->RSSetScissorRects(1, &a); Viewport(ctx, 64, 64); ctx->RSSetState(sOn.Get()); ColorPipe::DrawQuad(dev, ctx, -1, -1, 1, 1, 0, 1, 0, 0);
    ctx->RSSetScissorRects(1, &b); ColorPipe::DrawQuad(dev, ctx, -1, -1, 1, 1, 0, 0, 1, 0);                              // new rectangle, same state object
    ctx->RSSetState(nullptr); ColorPipe::DrawQuad(dev, ctx, -0.2f, -0.9f, 0.2f, -0.7f, 0, 0, 0, 1);                      // scissor off: the rectangle no longer applies
    ctx->RSSetState(sOn.Get()); ctx->RSSetScissorRects(1, &c); Viewport(ctx, 32, 64, 0, 1, 32, 0); ColorPipe::DrawQuad(dev, ctx, -1, -1, 1, 1, 0, 1, 1, 0);   // rectangle set before a viewport change
    CapTex(dev, ctx, "scissored quads", t.tex.Get());
}

// =====================================================================================================================
// 6. read-only depth, and views that collide with the outputs
// =====================================================================================================================
static const char* kHazardSrc = R"(
Texture2D<float> tD : register(t0); Texture2D tC : register(t0);
float4 PSReadDepth(VC i) : SV_Target { float d = tD.Load(int3(i.pos.xy, 0)); return float4(d, i.col.g, i.col.b, 1); }
float4 PSReadColor(VO i) : SV_Target { float4 c = tC.Load(int3(i.pos.xy, 0)); return float4(c.r * 0.5, 0.5 + c.g * 0.25, c.b, 1); }
)";
static void S06a_ReadOnlyDsvWithDepthSrv(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 64); DepthT d = MakeDepth(dev, 64, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 0);
    SetRT(ctx, t.rtv.Get(), d.dsv.Get()); Viewport(ctx, 64, 64); ColorPipe p(dev); p.Bind(ctx);
    ColorPipe::DrawQuad(dev, ctx, -1, -1, 0, 1, 0.3f, 0.2f, 0.2f, 0.2f);                                   // left half: depth 0.3
    SetRT(ctx, t.rtv.Get(), d.ro.Get()); ctx->PSSetShaderResources(0, 1, d.srv.GetAddressOf());
    ID3D11ShaderResourceView* got = nullptr; ctx->PSGetShaderResources(0, 1, &got); CapI("the depth view stays bound beside a read-only depth-stencil view", got != nullptr); if (got) got->Release();
    ctx->PSSetShader(PS(dev, kHazardSrc, "PSReadDepth").Get(), nullptr, 0);
    ctx->OMSetDepthStencilState(DS(dev, DSDesc(TRUE, D3D11_DEPTH_WRITE_MASK_ZERO, D3D11_COMPARISON_LESS_EQUAL)).Get(), 0);
    ColorPipe::DrawQuad(dev, ctx, -1, -1, 1, 1, 0.5f, 0, 1, 0.5f);                                         // tested against depth, writes what it reads
    ID3D11ShaderResourceView* none = nullptr; ctx->PSSetShaderResources(0, 1, &none); SetRT(ctx, nullptr);
    CapTex(dev, ctx, "colour", t.tex.Get(), 1); CapDepth(dev, ctx, "depth unchanged", d.srv.Get(), 64, 64);
}
// The same shaders and states first with a writable depth view, then with the read-only view: nothing may be written.
static void S06b_ReadOnlyDsvAfterWritableSameStates(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 64); DepthT d = MakeDepth(dev, 64, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 0);
    ColorPipe p(dev); p.Bind(ctx); ctx->PSSetShader(PS(dev, kHazardSrc, "PSReadDepth").Get(), nullptr, 0); Viewport(ctx, 64, 64);
    D3D11_DEPTH_STENCIL_DESC s = DSDesc(TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_LESS); s.StencilEnable = TRUE; s.FrontFace.StencilPassOp = s.BackFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE;
    ctx->OMSetDepthStencilState(DS(dev, s).Get(), 7);
    SetRT(ctx, t.rtv.Get(), d.dsv.Get()); ColorPipe::DrawQuad(dev, ctx, -1, -1, 0, 1, 0.6f, 0.2f, 0.2f, 0.2f);          // writable: left half depth 0.6, stencil 7
    SetRT(ctx, t.rtv.Get(), d.ro.Get()); ctx->PSSetShaderResources(0, 1, d.srv.GetAddressOf());
    ctx->OMSetDepthStencilState(DS(dev, s).Get(), 9); ColorPipe::DrawQuad(dev, ctx, -1, -1, 1, 0, 0.4f, 0, 1, 0.5f);   // read-only: passes, must not write depth 0.4 or stencil 9
    ID3D11ShaderResourceView* none = nullptr; ctx->PSSetShaderResources(0, 1, &none); SetRT(ctx, nullptr);
    CapTex(dev, ctx, "colour", t.tex.Get(), 1); CapDepth(dev, ctx, "depth not written through the read-only view", d.srv.Get(), 64, 64); CapDepth(dev, ctx, "stencil not written through the read-only view", d.stencil.Get(), 64, 64, true);
}
static void S06c_SrvThenBoundAsRenderTargetReadsZero(D dev, C ctx)
{
    Target a = MakeTarget(dev, 32, 32); Clear(ctx, a.rtv.Get(), 1, 0.4f, 0.8f, 1);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->VSSetShader(VS(dev, nullptr, "VSFull").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, kHazardSrc, "PSReadColor").Get(), nullptr, 0);
    ctx->PSSetShaderResources(0, 1, a.srv.GetAddressOf()); SetRT(ctx, a.rtv.Get()); Viewport(ctx, 32, 32);
    ctx->Draw(3, 0); SetRT(ctx, nullptr);
    CapTex(dev, ctx, "the target, drawn while it was also bound as a view", a.tex.Get(), 1);
}
static void S06d_HazardUnbindsPersistently(D dev, C ctx)
{
    Target a = MakeTarget(dev, 32, 32), b = MakeTarget(dev, 32, 32); DepthT d = MakeDepth(dev, 32, 32); Clear(ctx, a.rtv.Get(), 1, 0.4f, 0.8f, 1); Clear(ctx, b.rtv.Get(), 0, 0, 0, 0);
    ID3D11ShaderResourceView* got = nullptr; ID3D11ShaderResourceView* none = nullptr;
    ctx->PSSetShaderResources(0, 1, a.srv.GetAddressOf()); SetRT(ctx, a.rtv.Get());
    ctx->PSGetShaderResources(0, 1, &got); CapI("PSGetShaderResources is null after the view's texture became the render target", got == nullptr); if (got) got->Release();
    ctx->PSSetShaderResources(0, 1, a.srv.GetAddressOf());
    ctx->PSGetShaderResources(0, 1, &got); CapI("PSSetShaderResources of the bound render target's view binds null", got == nullptr); if (got) got->Release();
    ctx->PSSetShaderResources(0, 1, &none); SetRT(ctx, b.rtv.Get(), d.dsv.Get()); ctx->PSSetShaderResources(1, 1, d.srv.GetAddressOf());
    ctx->PSGetShaderResources(1, 1, &got); CapI("a depth view binds null while its texture is the writable depth-stencil", got == nullptr); if (got) got->Release();
    ctx->PSSetShaderResources(1, 1, &none);
    // the view is bound, its texture becomes the target (unbinding it), then another target is bound: the slot stays empty
    ctx->PSSetShaderResources(0, 1, a.srv.GetAddressOf()); SetRT(ctx, a.rtv.Get()); SetRT(ctx, b.rtv.Get());
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->VSSetShader(VS(dev, nullptr, "VSFull").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, kHazardSrc, "PSReadColor").Get(), nullptr, 0);
    Viewport(ctx, 32, 32); ctx->Draw(3, 0); SetRT(ctx, nullptr);
    CapTex(dev, ctx, "drawn to another target after the view was unbound by the hazard", b.tex.Get(), 1);
}

// One level of a texture read while the next two are written, all in one dispatch: how the game builds the depth pyramid of its ambient
// obscurance (SAOMipsZCS). Direct3D 11 tells the levels apart. The second half keeps the input and changes only the outputs.
static const char* kMipChainSrc = R"(
Texture2D<float> tIn : register(t0); RWTexture2D<float> o1 : register(u0); RWTexture2D<float> o2 : register(u1);
[numthreads(4, 4, 1)] void CSTop(uint3 id : SV_DispatchThreadID) { o1[id.xy] = 1 + id.x + id.y * 64.0; }
[numthreads(4, 4, 1)] void CSDown(uint3 id : SV_DispatchThreadID) { float v = tIn.Load(int3(id.xy * 2, 0)); o1[id.xy] = v; if (!(id.x & 1) && !(id.y & 1)) o2[id.xy / 2] = v + 0.5; }
)";
static void S06e_ComputeReadsOneMipWritesTheNext(D dev, C ctx)
{
    auto tex = Tex2D(dev, 64, 64, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, 5), other = Tex2D(dev, 64, 64, DXGI_FORMAT_R32_FLOAT, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, 5);
    auto level = [&](ID3D11Texture2D* t, UINT mip) { D3D11_UNORDERED_ACCESS_VIEW_DESC d = {}; d.Format = DXGI_FORMAT_R32_FLOAT; d.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D; d.Texture2D.MipSlice = mip; return UAV(dev, t, &d); };
    auto read = [&](ID3D11Texture2D* t, UINT mip) { D3D11_SHADER_RESOURCE_VIEW_DESC d = {}; d.Format = DXGI_FORMAT_R32_FLOAT; d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; d.Texture2D.MostDetailedMip = mip; d.Texture2D.MipLevels = 1; return SRV(dev, t, &d); };
    ID3D11UnorderedAccessView* none[2] = {}; ID3D11ShaderResourceView* noSrv = nullptr;
    auto top = level(tex.Get(), 0); ctx->CSSetShader(CS(dev, kMipChainSrc, "CSTop").Get(), nullptr, 0); ctx->CSSetUnorderedAccessViews(0, 1, top.GetAddressOf(), nullptr); ctx->Dispatch(16, 16, 1);
    ctx->CSSetShader(CS(dev, kMipChainSrc, "CSDown").Get(), nullptr, 0);
    for (UINT m = 0; m < 4; m += 2) {   // reads level 0 and writes 1 and 2, then reads 2 and writes 3 and 4
        auto a = level(tex.Get(), m + 1), b = level(tex.Get(), m + 2); auto in = read(tex.Get(), m); ID3D11UnorderedAccessView* out[2] = { a.Get(), b.Get() };
        ctx->CSSetUnorderedAccessViews(0, 2, out, nullptr); ctx->CSSetShaderResources(0, 1, in.GetAddressOf()); ctx->Dispatch((32 >> m) / 4, (32 >> m) / 4, 1);
        if (!m) { auto c = level(other.Get(), 1), d = level(other.Get(), 2); ID3D11UnorderedAccessView* o[2] = { c.Get(), d.Get() }; ctx->CSSetUnorderedAccessViews(0, 2, o, nullptr); ctx->Dispatch(8, 8, 1); }   // the same input, other outputs
        ctx->CSSetShaderResources(0, 1, &noSrv); ctx->CSSetUnorderedAccessViews(0, 2, none, nullptr);
    }
    for (UINT m = 0; m < 5; ++m) CapTex(dev, ctx, "level " + std::to_string(m), tex.Get(), 0, m);
    CapTex(dev, ctx, "the same input into another texture, level 1", other.Get(), 0, 1); CapTex(dev, ctx, "the same input into another texture, level 2", other.Get(), 0, 2);
}

// =====================================================================================================================
// 7. textures
// =====================================================================================================================
static void S07a_InitDataFullMipChain(D dev, C ctx)
{
    MipData m; Chain(m, 32, 32, 6, 1, 3, 5); ComPtr<ID3D11Texture2D> tex = Tex2D(dev, 32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 6, 1, m.Finish());
    MipData n; Chain(n, 40, 12, 6, 1, 9); ComPtr<ID3D11Texture2D> odd = Tex2D(dev, 40, 12, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 6, 1, n.Finish());
    Target t = MakeTarget(dev, 192, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get());
    auto srv = SRV(dev, tex.Get()), srv2 = SRV(dev, odd.Get()); auto point = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP); ctx->PSSetSamplers(0, 1, point.GetAddressOf());
    TexDraw td(dev, ctx);
    ctx->PSSetShaderResources(0, 1, srv.GetAddressOf()); for (int i = 0; i < 6; ++i) td.Draw("PS2D", (float)i, 0, (float)i * 32, 0, 32, 32);
    ctx->PSSetShaderResources(0, 1, srv2.GetAddressOf()); for (int i = 0; i < 6; ++i) td.Draw("PS2D", (float)i, 0, (float)i * 32, 32, 32, 32);
    CapTex(dev, ctx, "six mips of two textures", t.tex.Get());
}
static void PutBits(unsigned char* blk, int& pos, UINT v, int n) { for (int i = 0; i < n; ++i, ++pos) if (v >> i & 1) blk[pos >> 3] |= (unsigned char)(1 << (pos & 7)); }
static std::vector<unsigned char> BcLevel(DXGI_FORMAT f, UINT w, UINT h, UINT seed, UINT& pitch)
{
    UINT bw = std::max(1u, (w + 3) / 4), bh = std::max(1u, (h + 3) / 4), bs = f == DXGI_FORMAT_BC1_UNORM ? 8u : 16u; pitch = bw * bs; std::vector<unsigned char> data((size_t)bw * bh * bs, 0);
    for (UINT by = 0; by < bh; ++by) for (UINT bx = 0; bx < bw; ++bx) {
        unsigned char* p = &data[((size_t)by * bw + bx) * bs]; UINT r = (bx * 61 + seed * 37 + 20) & 255, g = (by * 83 + seed * 59 + 40) & 255, b = ((bx + by) * 47 + seed * 101) & 255, a = (200 - bx * 30 - seed * 20) & 255;
        if (f == DXGI_FORMAT_BC7_UNORM) { int pos = 0; PutBits(p, pos, 0x40, 7); PutBits(p, pos, r >> 1, 7); PutBits(p, pos, r >> 1, 7); PutBits(p, pos, g >> 1, 7); PutBits(p, pos, g >> 1, 7); PutBits(p, pos, b >> 1, 7); PutBits(p, pos, b >> 1, 7); PutBits(p, pos, a >> 1, 7); PutBits(p, pos, a >> 1, 7); PutBits(p, pos, seed & 1, 1); PutBits(p, pos, seed & 1, 1); }
        else { if (f == DXGI_FORMAT_BC3_UNORM) { p[0] = p[1] = (unsigned char)a; p += 8; } UINT c = (r >> 3) << 11 | (g >> 2) << 5 | (b >> 3); p[0] = p[2] = (unsigned char)(c & 255); p[1] = p[3] = (unsigned char)(c >> 8); }
    }
    return data;
}
static void S07b_BlockCompressedMipChains(D dev, C ctx)
{
    Target t = MakeTarget(dev, 96, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get());
    auto point = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP); ctx->PSSetSamplers(0, 1, point.GetAddressOf()); TexDraw td(dev, ctx);
    const DXGI_FORMAT f[4] = { DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC3_UNORM, DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC1_UNORM }; const UINT w[4] = { 16, 16, 16, 32 }, h[4] = { 16, 16, 16, 8 }, mips[4] = { 5, 5, 5, 6 };
    for (int k = 0; k < 4; ++k) {
        std::vector<std::vector<unsigned char>> levels; std::vector<D3D11_SUBRESOURCE_DATA> init(mips[k]);
        for (UINT i = 0; i < mips[k]; ++i) { UINT pitch; levels.push_back(BcLevel(f[k], std::max(1u, w[k] >> i), std::max(1u, h[k] >> i), k * 7 + i, pitch)); init[i].SysMemPitch = pitch; init[i].SysMemSlicePitch = (UINT)levels.back().size(); }
        for (UINT i = 0; i < mips[k]; ++i) init[i].pSysMem = levels[i].data();
        ComPtr<ID3D11Texture2D> tex = Tex2D(dev, w[k], h[k], f[k], D3D11_BIND_SHADER_RESOURCE, mips[k], 1, init.data()); auto srv = SRV(dev, tex.Get()); ctx->PSSetShaderResources(0, 1, srv.GetAddressOf());
        for (UINT i = 0; i < mips[k]; ++i) td.Draw("PS2D", (float)i, 0, (float)i * 16, (float)k * 16, 16, 16);
    }
    CapTex(dev, ctx, "BC1, BC3, BC7, BC1 32x8: every mip", t.tex.Get());
}
static void S07c_CubeMap(D dev, C ctx)
{
    MipData m; Chain(m, 8, 8, 4, 6, 1); ComPtr<ID3D11Texture2D> tex = Tex2D(dev, 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 4, 6, m.Finish(), D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_TEXTURECUBE);
    auto srv = SRV(dev, tex.Get()); Target t = MakeTarget(dev, 96, 48); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get());
    auto point = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP), linear = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_CLAMP);
    ctx->PSSetShaderResources(3, 1, srv.GetAddressOf()); TexDraw td(dev, ctx);
    ctx->PSSetSamplers(0, 1, point.GetAddressOf()); for (int f = 0; f < 6; ++f) { td.Draw("PSCube", 0, (float)f, (float)f * 16, 0, 16, 16); td.Draw("PSCube", 1, (float)f, (float)f * 16, 16, 16, 16); }
    ctx->PSSetSamplers(0, 1, linear.GetAddressOf()); for (int f = 0; f < 6; ++f) td.Draw("PSCube", 0.5f, (float)f, (float)f * 16, 32, 16, 16);
    CapTex(dev, ctx, "six faces: mip 0, mip 1, filtered", t.tex.Get(), 2);
}
static void S07d_ArrayUpdateSubresource(D dev, C ctx)
{
    ComPtr<ID3D11Texture2D> tex = Tex2D(dev, 16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 2, 4);
    for (UINT s = 0; s < 4; ++s) for (UINT mip = 0; mip < 2; ++mip) { MipData m; m.Add(16 >> mip, 16 >> mip, 40 + s * 4 + mip, 3); ctx->UpdateSubresource(tex.Get(), D3D11CalcSubresource(mip, s, 2), nullptr, m.levels[0].data(), m.pitch[0], 0); }
    { MipData m; m.Add(8, 6, 77, 1); D3D11_BOX box = { 4, 4, 0, 12, 10, 1 }; ctx->UpdateSubresource(tex.Get(), D3D11CalcSubresource(0, 2, 2), &box, m.levels[0].data(), m.pitch[0], 0); }
    Target t = MakeTarget(dev, 80, 32); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get());
    auto srv = SRV(dev, tex.Get()); D3D11_SHADER_RESOURCE_VIEW_DESC one = {}; one.Format = DXGI_FORMAT_R8G8B8A8_UNORM; one.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY; one.Texture2DArray.MipLevels = 2; one.Texture2DArray.FirstArraySlice = 3; one.Texture2DArray.ArraySize = 1;
    auto srvOne = SRV(dev, tex.Get(), &one); auto point = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP); ctx->PSSetSamplers(0, 1, point.GetAddressOf()); TexDraw td(dev, ctx);
    ctx->PSSetShaderResources(1, 1, srv.GetAddressOf()); for (int s = 0; s < 4; ++s) { td.Draw("PSArr", 0, (float)s, (float)s * 16, 0, 16, 16); td.Draw("PSArr", 1, (float)s, (float)s * 16, 16, 16, 16); }
    ctx->PSSetShaderResources(1, 1, srvOne.GetAddressOf()); td.Draw("PSArr", 0, 0, 64, 0, 16, 16); td.Draw("PSArr", 1, 0, 64, 16, 16, 16);
    CapTex(dev, ctx, "four slices, two mips, and a one-slice view", t.tex.Get());
}
static void S07e_Texture3DInitData(D dev, C ctx)
{
    D3D11_TEXTURE3D_DESC d = {}; d.Width = 8; d.Height = 8; d.Depth = 4; d.MipLevels = 2; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.Usage = D3D11_USAGE_DEFAULT; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    std::vector<uint32_t> l0(10 * 9 * 4, 0xdeadbeef), l1(4 * 4 * 2); for (UINT z = 0; z < 4; ++z) for (UINT y = 0; y < 8; ++y) for (UINT x = 0; x < 8; ++x) l0[(z * 9 + y) * 10 + x] = Px(x, y, 100 + z * 3);
    for (UINT z = 0; z < 2; ++z) for (UINT y = 0; y < 4; ++y) for (UINT x = 0; x < 4; ++x) l1[(z * 4 + y) * 4 + x] = Px(x, y, 150 + z * 5);
    D3D11_SUBRESOURCE_DATA init[2] = { { l0.data(), 40, 360 }, { l1.data(), 16, 64 } };
    ComPtr<ID3D11Texture3D> tex; HR(dev->CreateTexture3D(&d, init, &tex)); auto srv = SRV(dev, tex.Get());
    Target t = MakeTarget(dev, 64, 32); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get());
    auto point = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP); ctx->PSSetSamplers(0, 1, point.GetAddressOf()); ctx->PSSetShaderResources(2, 1, srv.GetAddressOf()); TexDraw td(dev, ctx);
    for (int z = 0; z < 4; ++z) td.Draw("PS3D", 0, (z + 0.5f) / 4, (float)z * 16, 0, 16, 16);
    for (int z = 0; z < 2; ++z) td.Draw("PS3D", 1, (z + 0.5f) / 2, (float)z * 16, 16, 16, 16);
    CapTex(dev, ctx, "depth slices of two mips", t.tex.Get());
}
static void FillDynamic(C ctx, ID3D11Texture2D* tex, UINT w, UINT h, UINT seed)
{ UINT pitch = 0; unsigned char* p = (unsigned char*)MapW(ctx, tex, D3D11_MAP_WRITE_DISCARD, 0, &pitch); for (UINT y = 0; y < h; ++y) { uint32_t* row = (uint32_t*)(p + (size_t)y * pitch); for (UINT x = 0; x < w; ++x) row[x] = Px(x, y, seed); } ctx->Unmap(tex, 0); }
static void S07f_DynamicTextureMapDiscard(D dev, C ctx)
{
    ComPtr<ID3D11Texture2D> tex = Tex2D(dev, 256, 256, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 1, 1, nullptr, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
    ComPtr<ID3D11Texture2D> odd = Tex2D(dev, 100, 50, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 1, 1, nullptr, D3D11_USAGE_DYNAMIC, D3D11_CPU_ACCESS_WRITE);
    auto srv = SRV(dev, tex.Get()), srvOdd = SRV(dev, odd.Get()); Target t = MakeTarget(dev, 512, 256), t2 = MakeTarget(dev, 100, 50); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1);
    auto point = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP); ctx->PSSetSamplers(0, 1, point.GetAddressOf()); TexDraw td(dev, ctx);
    SetRT(ctx, t.rtv.Get()); ctx->PSSetShaderResources(0, 1, srv.GetAddressOf());
    FillDynamic(ctx, tex.Get(), 256, 256, 1); td.Draw("PS2D", 0, 0, 0, 0, 256, 256);
    FillDynamic(ctx, tex.Get(), 256, 256, 2); td.Draw("PS2D", 0, 0, 256, 0, 256, 256);     // mapped again in the same frame: the first draw keeps the first contents
    CapTex(dev, ctx, "256x256 mapped twice", t.tex.Get());
    SetRT(ctx, t2.rtv.Get()); ctx->PSSetShaderResources(0, 1, srvOdd.GetAddressOf()); FillDynamic(ctx, odd.Get(), 100, 50, 3); td.Draw("PS2D", 0, 0, 0, 0, 100, 50);
    CapTex(dev, ctx, "100x50", t2.tex.Get());
}
static void FillStaging(C ctx, ID3D11Texture2D* st, UINT sub, UINT w, UINT h, UINT seed)
{ D3D11_MAPPED_SUBRESOURCE m = {}; HR(ctx->Map(st, sub, D3D11_MAP_WRITE, 0, &m)); for (UINT y = 0; y < h; ++y) { uint32_t* row = (uint32_t*)((unsigned char*)m.pData + (size_t)y * m.RowPitch); for (UINT x = 0; x < w; ++x) row[x] = Px(x, y, seed); } ctx->Unmap(st, sub); }
static void S07g_StagingMapWriteCopyRegion(D dev, C ctx)
{
    ComPtr<ID3D11Texture2D> st = Tex2D(dev, 60, 36, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 3, 1, nullptr, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_WRITE);
    ComPtr<ID3D11Texture2D> tex = Tex2D(dev, 60, 36, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 3, 1);
    for (UINT mip = 0; mip < 3; ++mip) { FillStaging(ctx, st.Get(), mip, 60 >> mip, 36 >> mip, 20 + mip); ctx->CopySubresourceRegion(tex.Get(), mip, 0, 0, 0, st.Get(), mip, nullptr); }
    for (UINT mip = 0; mip < 3; ++mip) CapTex(dev, ctx, Fmt("mip %u", mip), tex.Get(), 0, mip);
}
// Scaleform keeps one staging twin per texture and reuses it: write, copy, write again, copy again, all in one frame.
static void S07h_StagingReusedBetweenCopies(D dev, C ctx)
{
    ComPtr<ID3D11Texture2D> st = Tex2D(dev, 32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 1, 1, nullptr, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_WRITE);
    ComPtr<ID3D11Texture2D> a = Tex2D(dev, 32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE), b = Tex2D(dev, 32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE);
    FillStaging(ctx, st.Get(), 0, 32, 32, 61); ctx->CopySubresourceRegion(a.Get(), 0, 0, 0, 0, st.Get(), 0, nullptr);
    FillStaging(ctx, st.Get(), 0, 32, 32, 62); ctx->CopySubresourceRegion(b.Get(), 0, 0, 0, 0, st.Get(), 0, nullptr);
    CapTex(dev, ctx, "first texture has the first contents", a.Get()); CapTex(dev, ctx, "second texture has the second contents", b.Get());
}
static void S07i_CopySubresourceRegionBox(D dev, C ctx)
{
    MipData s; Chain(s, 32, 32, 2, 2, 5); ComPtr<ID3D11Texture2D> src = Tex2D(dev, 32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 2, 2, s.Finish());
    MipData d; Chain(d, 32, 32, 1, 1, 90); ComPtr<ID3D11Texture2D> dst = Tex2D(dev, 32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 1, 1, d.Finish());
    D3D11_BOX b0 = { 8, 4, 0, 24, 20, 1 }; ctx->CopySubresourceRegion(dst.Get(), 0, 5, 7, 0, src.Get(), 0, &b0);                                    // mip 0 slice 0
    D3D11_BOX b1 = { 2, 2, 0, 10, 10, 1 }; ctx->CopySubresourceRegion(dst.Get(), 0, 22, 0, 0, src.Get(), D3D11CalcSubresource(1, 0, 2), &b1);       // mip 1 slice 0
    D3D11_BOX b2 = { 0, 0, 0, 5, 8, 1 }; ctx->CopySubresourceRegion(dst.Get(), 0, 0, 24, 0, src.Get(), D3D11CalcSubresource(0, 1, 2), &b2);         // mip 0 slice 1
    Target rt = MakeTarget(dev, 16, 16); Clear(ctx, rt.rtv.Get(), 0.5f, 1, 0.25f, 1); D3D11_BOX b3 = { 0, 0, 0, 6, 6, 1 }; ctx->CopySubresourceRegion(dst.Get(), 0, 26, 26, 0, rt.tex.Get(), 0, &b3);   // from a render target
    CapTex(dev, ctx, "destination", dst.Get());
    MipData e; Chain(e, 16, 16, 5, 1, 30); ComPtr<ID3D11Texture2D> full = Tex2D(dev, 16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 5, 1, e.Finish()), copy = Tex2D(dev, 16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 5, 1);
    ctx->CopyResource(copy.Get(), full.Get()); for (UINT mip = 0; mip < 5; ++mip) CapTex(dev, ctx, Fmt("CopyResource of a mip chain, mip %u", mip), copy.Get(), 0, mip);
}
static void S07j_ResolveMsaa4x(D dev, C ctx)
{
    UINT q = 0; dev->CheckMultisampleQualityLevels(DXGI_FORMAT_R8G8B8A8_UNORM, 4, &q); CapI("4x quality levels available", q > 0); if (!q) return;
    Target ms = MakeTarget(dev, 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, 4), out = MakeTarget(dev, 64, 64); Clear(ctx, ms.rtv.Get(), 0, 0, 0.5f, 1); SetRT(ctx, ms.rtv.Get()); Viewport(ctx, 64, 64);
    ColorPipe p(dev); p.Bind(ctx); V tri[3] = { { -0.8f, 0.9f, 0, 1, 0, 0, 1 }, { 0.9f, 0.3f, 0, 0, 1, 0, 1 }, { -0.3f, -0.9f, 0, 1, 1, 1, 1 } }; ColorPipe::Draw(dev, ctx, std::vector<V>(tri, tri + 3));
    SetRT(ctx, nullptr); ctx->ResolveSubresource(out.tex.Get(), 0, ms.tex.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    CapTex(dev, ctx, "resolved", out.tex.Get(), 2);
}
static void S07k_GenerateMips(D dev, C ctx)
{
    D3D11_TEXTURE2D_DESC d = {}; d.Width = d.Height = 32; d.MipLevels = 0; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1; d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE; d.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    ComPtr<ID3D11Texture2D> tex; HR(dev->CreateTexture2D(&d, nullptr, &tex)); auto srv = SRV(dev, tex.Get());
    D3D11_RENDER_TARGET_VIEW_DESC rd = {}; rd.Format = d.Format; rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D; auto rtv = RTV(dev, tex.Get(), &rd);
    MipData m; m.Add(32, 32, 12); ctx->UpdateSubresource(tex.Get(), 0, nullptr, m.levels[0].data(), m.pitch[0], 0);
    Clear(ctx, rtv.Get(), 0, 0, 0, 1); SetRT(ctx, rtv.Get()); Viewport(ctx, 32, 32); ColorPipe p(dev); p.Bind(ctx);
    std::vector<V> v; Quad(v, -1, -1, 0, 1, 0, 1, 0, 0); Quad(v, 0, 0, 1, 1, 0, 0, 1, 0); Quad(v, 0.5f, -1, 1, -0.5f, 0, 1, 1, 1); ColorPipe::Draw(dev, ctx, v); SetRT(ctx, nullptr);
    ctx->GenerateMips(srv.Get());
    for (UINT mip = 0; mip < 6; ++mip) CapTex(dev, ctx, Fmt("mip %u", mip), tex.Get(), 3, mip);
}
static void S07m_SrgbViews(D dev, C ctx)
{
    MipData m; m.Add(16, 16, 8); ComPtr<ID3D11Texture2D> tex = Tex2D(dev, 16, 16, DXGI_FORMAT_R8G8B8A8_TYPELESS, D3D11_BIND_SHADER_RESOURCE, 1, 1, m.Finish());
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {}; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MipLevels = 1; auto srgb = SRV(dev, tex.Get(), &sd); sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; auto lin = SRV(dev, tex.Get(), &sd);
    ComPtr<ID3D11Texture2D> out = Tex2D(dev, 48, 16, DXGI_FORMAT_R8G8B8A8_TYPELESS, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE);
    D3D11_RENDER_TARGET_VIEW_DESC rd = {}; rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D; rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; auto rLin = RTV(dev, out.Get(), &rd); rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; auto rSrgb = RTV(dev, out.Get(), &rd);
    Clear(ctx, rLin.Get(), 0, 0, 0, 1); auto point = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP); ctx->PSSetSamplers(0, 1, point.GetAddressOf()); TexDraw td(dev, ctx);
    SetRT(ctx, rLin.Get()); ctx->PSSetShaderResources(0, 1, srgb.GetAddressOf()); td.Draw("PS2D", 0, 0, 0, 0, 16, 16);        // sRGB read, linear write
    ctx->PSSetShaderResources(0, 1, lin.GetAddressOf()); td.Draw("PS2D", 0, 0, 16, 0, 16, 16);                                 // plain
    SetRT(ctx, rSrgb.Get()); td.Draw("PS2D", 0, 0, 32, 0, 16, 16);                                                             // linear read, sRGB write
    SetRT(ctx, nullptr); CapTex(dev, ctx, "sRGB read / plain / sRGB write", out.Get(), 1);
}

// =====================================================================================================================
// 8. samplers
// =====================================================================================================================
static void S08a_FilterAndAddressModes(D dev, C ctx)
{
    MipData m; Chain(m, 4, 4, 3, 1, 21); ComPtr<ID3D11Texture2D> tex = Tex2D(dev, 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 3, 1, m.Finish()); auto srv = SRV(dev, tex.Get());
    MipData n; Chain(n, 32, 32, 6, 1, 50); ComPtr<ID3D11Texture2D> tex2 = Tex2D(dev, 32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 6, 1, n.Finish()); auto srv2 = SRV(dev, tex2.Get());
    Target t = MakeTarget(dev, 240, 144), t2 = MakeTarget(dev, 80, 48); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); Clear(ctx, t2.rtv.Get(), 0, 0, 0, 1); TexDraw td(dev, ctx);
    const D3D11_FILTER f[3] = { D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_FILTER_ANISOTROPIC };
    const D3D11_TEXTURE_ADDRESS_MODE a[5] = { D3D11_TEXTURE_ADDRESS_WRAP, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_MIRROR, D3D11_TEXTURE_ADDRESS_BORDER, D3D11_TEXTURE_ADDRESS_MIRROR_ONCE };
    for (int fi = 0; fi < 3; ++fi) for (int ai = 0; ai < 5; ++ai) {
        auto s = Samp(dev, f[fi], a[ai], -FLT_MAX, FLT_MAX, 0, D3D11_COMPARISON_NEVER, fi == 2 ? 8 : 1); ctx->PSSetSamplers(0, 1, s.GetAddressOf());
        SetRT(ctx, t.rtv.Get()); ctx->PSSetShaderResources(0, 1, srv.GetAddressOf()); td.Draw("PS2DAuto", 0, 0, (float)ai * 48, (float)fi * 48, 48, 48, 3, -1);        // magnified, uv -1..2
        SetRT(ctx, t2.rtv.Get()); ctx->PSSetShaderResources(0, 1, srv2.GetAddressOf()); td.Draw("PS2DAuto", 0, 0, (float)ai * 16, (float)fi * 16, 16, 16, 3, -1);     // minified: mips chosen by derivatives
    }
    SetRT(ctx, nullptr); CapTex(dev, ctx, "magnified: point / linear / anisotropic x wrap / clamp / mirror / border / mirror once", t.tex.Get(), 2);
    CapTex(dev, ctx, "minified", t2.tex.Get(), 3);
}
static void S08b_LodClampAndBias(D dev, C ctx)
{
    MipData m; Chain(m, 16, 16, 5, 1, 70); ComPtr<ID3D11Texture2D> tex = Tex2D(dev, 16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 5, 1, m.Finish()); auto srv = SRV(dev, tex.Get());
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {}; sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM; sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; sd.Texture2D.MostDetailedMip = 1; sd.Texture2D.MipLevels = 2; auto sub = SRV(dev, tex.Get(), &sd);
    Target t = MakeTarget(dev, 128, 16); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); TexDraw td(dev, ctx); ctx->PSSetShaderResources(0, 1, srv.GetAddressOf());
    struct { float minLod, maxLod, bias, lod; D3D11_FILTER f; } k[8] = { { 2, FLT_MAX, 0, 0, D3D11_FILTER_MIN_MAG_MIP_POINT }, { 0, 1, 0, 4, D3D11_FILTER_MIN_MAG_MIP_POINT }, { 0, FLT_MAX, 2, 1, D3D11_FILTER_MIN_MAG_MIP_POINT }, { 0, 0, 0, 3, D3D11_FILTER_MIN_MAG_MIP_LINEAR },
                                                                           { 0, FLT_MAX, 0, 1.5f, D3D11_FILTER_MIN_MAG_MIP_LINEAR }, { 1.5f, 2.5f, 0, 0, D3D11_FILTER_MIN_MAG_MIP_LINEAR }, { 0, FLT_MAX, -1, 3, D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT }, { 0, FLT_MAX, 0, 9, D3D11_FILTER_MIN_MAG_MIP_POINT } };
    for (int i = 0; i < 8; ++i) {
        auto s = Samp(dev, k[i].f, D3D11_TEXTURE_ADDRESS_CLAMP, k[i].minLod, k[i].maxLod, k[i].bias); ctx->PSSetSamplers(0, 1, s.GetAddressOf());
        if (i == 7) ctx->PSSetShaderResources(0, 1, sub.GetAddressOf());   // a view of mips 1-2: any level beyond reads its last
        td.Draw("PS2D", k[i].lod, 0, (float)i * 16, 0, 16, 16);
    }
    CapTex(dev, ctx, "eight clamps", t.tex.Get(), 2);
}
static void S08c_ComparisonSampler(D dev, C ctx)
{
    Target t = MakeTarget(dev, 192, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); ColorPipe p(dev);
    const DXGI_FORMAT f[3] = { DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R16_TYPELESS };
    D3D11_SAMPLER_DESC sd = {}; sd.Filter = D3D11_FILTER_COMPARISON_MIN_MAG_LINEAR_MIP_POINT; sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; sd.ComparisonFunc = D3D11_COMPARISON_LESS_EQUAL; sd.MaxLOD = FLT_MAX; sd.MaxAnisotropy = 1;
    ComPtr<ID3D11SamplerState> cmp; HR(dev->CreateSamplerState(&sd, &cmp));
    for (int k = 0; k < 3; ++k) {
        DepthT d = MakeDepth(dev, 16, 16, f[k]); ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.5f, 0);
        ResetDrawState(ctx); SetRT(ctx, nullptr, nullptr); ctx->OMSetRenderTargets(0, nullptr, d.dsv.Get()); Viewport(ctx, 16, 16); p.Bind(ctx); ctx->PSSetShader(nullptr, nullptr, 0);
        V tri[3] = { { -1, 1, 0.25f, 0, 0, 0, 1 }, { 0.6f, 1, 0.25f, 0, 0, 0, 1 }, { -1, -0.8f, 0.25f, 0, 0, 0, 1 } }; ColorPipe::Draw(dev, ctx, std::vector<V>(tri, tri + 3));   // depth only, no pixel shader
        SetRT(ctx, t.rtv.Get()); ctx->PSSetShaderResources(0, 1, d.srv.GetAddressOf()); ctx->PSSetSamplers(1, 1, cmp.GetAddressOf()); TexDraw td(dev, ctx);
        td.Draw("PSShadow", 0.4f, 0, (float)k * 64, 0, 32, 32); td.Draw("PSShadow", 0.2f, 0, (float)k * 64 + 32, 0, 32, 32); td.Draw("PSShadow", 0.5f, 0, (float)k * 64, 32, 32, 32); td.Draw("PSShadow", 0.25f, 0, (float)k * 64 + 32, 32, 32, 32);
        ID3D11ShaderResourceView* none = nullptr; ctx->PSSetShaderResources(0, 1, &none);
    }
    SetRT(ctx, nullptr); CapTex(dev, ctx, "D24 / D32F / D16 compared against 0.4, 0.2, 0.5, 0.25", t.tex.Get(), 2);
}
static const char* kSampSrc = R"(
Texture2D t2 : register(t0); SamplerState sA : register(s0); SamplerState sB : register(s5); SamplerState sC : register(s15);
float4 PSSlots(VO i) : SV_Target { float2 uv = i.uv * 3 - 1; return float4(t2.Sample(sA, uv).r, t2.Sample(sB, uv).g, t2.Sample(sC, uv).b, 1); }
float4 PSBorders(VO i) : SV_Target { return float4(t2.Sample(sA, float2(3, 3)).r, t2.Sample(sB, float2(3, 3)).g, t2.Sample(sC, float2(0.5, 0.5)).b, 1); }
)";
static void S08d_DefaultSamplerAndHighSlots(D dev, C ctx)
{
    MipData m; Chain(m, 4, 4, 1, 1, 33); ComPtr<ID3D11Texture2D> tex = Tex2D(dev, 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 1, 1, m.Finish()); auto srv = SRV(dev, tex.Get());
    Target t = MakeTarget(dev, 48, 48); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); Viewport(ctx, 48, 48);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->VSSetShader(VS(dev, nullptr, "VSFull").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, kSampSrc, "PSSlots").Get(), nullptr, 0);
    auto wrap = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_WRAP), mirror = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_MIRROR);
    ctx->PSSetShaderResources(0, 1, srv.GetAddressOf()); ctx->PSSetSamplers(5, 1, wrap.GetAddressOf()); ctx->PSSetSamplers(15, 1, mirror.GetAddressOf());   // s0 left unbound: linear, clamp
    ctx->Draw(3, 0); CapTex(dev, ctx, "s0 unbound, s5 point wrap, s15 linear mirror", t.tex.Get(), 2);
}

// Many different sampler combinations in one frame (every material of the game has its own; n11 builds a table per combination).
static void S08e_ManySamplerCombinations(D dev, C ctx)
{
    MipData m; Chain(m, 4, 4, 1, 1, 34); ComPtr<ID3D11Texture2D> tex = Tex2D(dev, 4, 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 1, 1, m.Finish()); auto srv = SRV(dev, tex.Get());
    Target t = MakeTarget(dev, 100, 40); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get());
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->VSSetShader(VS(dev, nullptr, "VSFull").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, kSampSrc, "PSBorders").Get(), nullptr, 0);
    ctx->PSSetShaderResources(0, 1, srv.GetAddressOf()); auto point = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP); ctx->PSSetSamplers(15, 1, point.GetAddressOf());
    std::vector<ComPtr<ID3D11SamplerState>> border;
    for (int i = 0; i < 25; ++i) { D3D11_SAMPLER_DESC d = {}; d.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT; d.AddressU = d.AddressV = d.AddressW = D3D11_TEXTURE_ADDRESS_BORDER; d.MaxAnisotropy = 1; d.ComparisonFunc = D3D11_COMPARISON_NEVER; d.MaxLOD = D3D11_FLOAT32_MAX;
                                   d.BorderColor[0] = d.BorderColor[1] = (i + 1) / 25.0f; d.BorderColor[2] = 0; d.BorderColor[3] = 1; ComPtr<ID3D11SamplerState> s; HR(dev->CreateSamplerState(&d, s.GetAddressOf())); border.push_back(s); }
    for (int pass = 0; pass < 2; ++pass)   // the second pass uses the same 250 combinations again
        for (int i = 0; i < 250; ++i) { ctx->PSSetSamplers(0, 1, border[i % 25].GetAddressOf()); ctx->PSSetSamplers(5, 1, border[(i / 25 + i) % 25].GetAddressOf()); Viewport(ctx, 4, 4, 0, 1, (float)(i % 25) * 4, (float)(i / 25) * 4); ctx->Draw(3, 0);
                                        if (pass == 0 && i == 99) CapTex(dev, ctx, "the first 100 combinations", t.tex.Get(), 1); }
    CapTex(dev, ctx, "250 sampler combinations, drawn twice", t.tex.Get(), 1);
}

// =====================================================================================================================
// 9. input assembly: instancing, streams, vertex-shader resources, topologies
// =====================================================================================================================
static const char* kInstSrc = R"(
VC VSInst(float2 pos : POSITION, float2 off : IOFFSET, float4 col : ICOLOR) { VC o; o.pos = float4(pos + off, 0, 1); o.col = col; return o; }
VC VSInstId(float2 pos : POSITION, float4 col : ICOLOR, uint inst : SV_InstanceID) { VC o; o.pos = float4(pos + float2(inst * 0.3, 0), 0, 1); o.col = col; return o; }
VC VSNoInst(float2 pos : POSITION, uint inst : SV_InstanceID) { VC o; o.pos = float4(pos + float2(inst * 0.6, 0), 0, 1); o.col = float4(inst == 0, inst == 1, inst == 2, 1); return o; }
VC VSStreams(float3 pos : POSITION, float4 nrm : NORMAL, float2 tex : TEXCOORD0, float4 col : COLOR0, float w : WEIGHT) { VC o; o.pos = float4(pos, 1); o.col = float4(col.rgb * w + float3(tex, nrm.x * 0.5 + 0.5) * 0.25, 1); return o; }
ByteAddressBuffer raw : register(t0); Buffer<float4> typed : register(t1); Texture2D vt : register(t2); StructuredBuffer<float4> sb : register(t3);
VC VSSrv(uint id : SV_VertexID) { VC o; o.pos = float4(asfloat(raw.Load2(id * 8)), 0, 1); o.col = typed[id] * vt.Load(int3(id % 4, 0, 0)); return o; }
VC VSSb(uint id : SV_VertexID) { VC o; float4 v = sb[id]; o.pos = float4(v.xy, 0, 1); o.col = float4(v.zw, 0.5, 1); return o; }
)";
static void S09a_InstancedIndexed(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); Viewport(ctx, 64, 64);
    const D3D11_INPUT_ELEMENT_DESC e[3] = { { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 }, { "IOFFSET", 0, DXGI_FORMAT_R32G32_FLOAT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 1 }, { "ICOLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 1, D3D11_APPEND_ALIGNED_ELEMENT, D3D11_INPUT_PER_INSTANCE_DATA, 1 } };
    ctx->IASetInputLayout(Layout(dev, e, 3, kInstSrc, "VSInst").Get()); ctx->VSSetShader(VS(dev, kInstSrc, "VSInst").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, nullptr, "PSColor").Get(), nullptr, 0); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const float verts[16] = { 0, 0, 0.2f, 0, 0, -0.2f, 0.2f, -0.2f,   0, 0, 0.1f, 0, 0, -0.3f, 0.1f, -0.3f }; const uint16_t idx[6] = { 0, 1, 2, 2, 1, 3 };
    struct I { float x, y; uint32_t c; } inst[8]; for (int i = 0; i < 8; ++i) { inst[i].x = -0.95f + (i % 4) * 0.45f; inst[i].y = 0.9f - (i / 4) * 0.5f; inst[i].c = Px(i, 3, 5) | 0xff000000; }
    auto vb = Buf(dev, sizeof verts, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, verts), ib = Buf(dev, sizeof idx, D3D11_USAGE_DEFAULT, D3D11_BIND_INDEX_BUFFER, 0, idx), ibuf = Buf(dev, sizeof inst, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, inst);
    ID3D11Buffer* b[2] = { vb.Get(), ibuf.Get() }; UINT stride[2] = { 8, 12 }, off[2] = { 0, 0 }; ctx->IASetVertexBuffers(0, 2, b, stride, off); ctx->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
    ctx->DrawIndexedInstanced(6, 5, 0, 0, 2);            // instances 2..6
    Viewport(ctx, 64, 32, 0, 1, 0, 32); ctx->DrawIndexedInstanced(6, 2, 0, 4, 0);   // base vertex 4: the second shape, instances 0..1
    CapTex(dev, ctx, "instances", t.tex.Get());
}
static void S09b_DrawInstancedStepRate(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 32); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); Viewport(ctx, 64, 32);
    const D3D11_INPUT_ELEMENT_DESC e[2] = { { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 }, { "ICOLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, D3D11_INPUT_PER_INSTANCE_DATA, 2 } };
    ctx->IASetInputLayout(Layout(dev, e, 2, kInstSrc, "VSInstId").Get()); ctx->VSSetShader(VS(dev, kInstSrc, "VSInstId").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, nullptr, "PSColor").Get(), nullptr, 0); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const float verts[24] = { -0.95f, 0.9f, -0.75f, 0.9f, -0.95f, 0.1f,   -0.95f, -0.1f, -0.75f, -0.9f, -0.95f, -0.9f,   0, 0, 0, 0, 0, 0 };
    const float cols[16] = { 1, 0, 0, 1,  0, 1, 0, 1,  0, 0, 1, 1,  1, 1, 0, 1 };
    auto vb = Buf(dev, sizeof verts, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, verts), ibuf = Buf(dev, sizeof cols, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, cols);
    ID3D11Buffer* b[2] = { vb.Get(), ibuf.Get() }; UINT stride[2] = { 8, 16 }, off[2] = { 0, 0 }; ctx->IASetVertexBuffers(0, 2, b, stride, off);
    ctx->DrawInstanced(3, 6, 0, 0);       // step rate 2: colours change every second instance
    ctx->DrawInstanced(3, 4, 3, 2);       // start vertex 3, start instance 2
    CapTex(dev, ctx, "instances", t.tex.Get());
}
static void S09c_TwoStreamsAppendAligned(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); Viewport(ctx, 64, 64);
    const D3D11_INPUT_ELEMENT_DESC e[5] = { { "POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 }, { "NORMAL", 0, DXGI_FORMAT_R8G8B8A8_SNORM, 0, D3D11_APPEND_ALIGNED_ELEMENT, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 0, DXGI_FORMAT_R16G16_UNORM, 0, D3D11_APPEND_ALIGNED_ELEMENT, D3D11_INPUT_PER_VERTEX_DATA, 0 }, { "COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 1, D3D11_APPEND_ALIGNED_ELEMENT, D3D11_INPUT_PER_VERTEX_DATA, 0 }, { "WEIGHT", 0, DXGI_FORMAT_R32_FLOAT, 1, D3D11_APPEND_ALIGNED_ELEMENT, D3D11_INPUT_PER_VERTEX_DATA, 0 } };
    ctx->IASetInputLayout(Layout(dev, e, 5, kInstSrc, "VSStreams").Get()); ctx->VSSetShader(VS(dev, kInstSrc, "VSStreams").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, nullptr, "PSColor").Get(), nullptr, 0); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
#pragma pack(push, 1)
    struct A { float x, y, z; int8_t n[4]; uint16_t u, v; }; struct B { uint32_t c; float w; };
#pragma pack(pop)
    A a[4] = { { -0.8f, 0.8f, 0, { 127, 0, 0, 0 }, 0, 0 }, { 0.8f, 0.8f, 0, { -127, 0, 0, 0 }, 65535, 0 }, { -0.8f, -0.8f, 0, { 0, 0, 0, 0 }, 0, 65535 }, { 0.8f, -0.8f, 0, { 64, 0, 0, 0 }, 65535, 65535 } };
    B b[5] = { { 0x12345678, 9 }, { 0xff0000ff, 0.5f }, { 0xff00ff00, 0.75f }, { 0xffff0000, 1.0f }, { 0xffffffff, 0.25f } };   // the first element is skipped by the stream offset
    auto va = Buf(dev, sizeof a, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, a), vb = Buf(dev, sizeof b, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, b);
    ID3D11Buffer* bufs[2] = { va.Get(), vb.Get() }; UINT stride[2] = { sizeof(A), sizeof(B) }, off[2] = { 0, sizeof(B) }; ctx->IASetVertexBuffers(0, 2, bufs, stride, off);
    ctx->Draw(4, 0); CapTex(dev, ctx, "strip from two streams", t.tex.Get(), 1);
}
static void S09d_IndexedInstancedPerVertexLayout(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 32); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); Viewport(ctx, 64, 32);
    const D3D11_INPUT_ELEMENT_DESC e[1] = { { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 } };
    ctx->IASetInputLayout(Layout(dev, e, 1, kInstSrc, "VSNoInst").Get()); ctx->VSSetShader(VS(dev, kInstSrc, "VSNoInst").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, nullptr, "PSColor").Get(), nullptr, 0); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    const float verts[8] = { -0.9f, 0.8f, -0.5f, 0.8f, -0.9f, -0.8f, -0.5f, -0.8f }; const uint16_t idx[6] = { 0, 1, 2, 2, 1, 3 };
    auto vb = Buf(dev, sizeof verts, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, verts), ib = Buf(dev, sizeof idx, D3D11_USAGE_DEFAULT, D3D11_BIND_INDEX_BUFFER, 0, idx);
    UINT stride = 8, off = 0; ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &off); ctx->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
    ctx->DrawIndexedInstanced(6, 3, 0, 0, 0); CapTex(dev, ctx, "three instances", t.tex.Get());
}
static void S09e_VertexShaderReadsBuffersAndTexture(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); Viewport(ctx, 64, 64);
    ctx->IASetInputLayout(nullptr); ctx->VSSetShader(VS(dev, kInstSrc, "VSSrv").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, nullptr, "PSColor").Get(), nullptr, 0); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    float rawData[16] = { 99, 99, 99, 99,   -0.9f, 0.9f, 0.9f, 0.9f, -0.9f, -0.9f,   0.9f, -0.5f, 0.2f, -0.9f, -0.5f, -0.9f };
    float typedData[28] = { 9, 9, 9, 9,   1, 0, 0, 1,  0, 1, 0, 1,  0, 0, 1, 1,  1, 1, 0, 1,  0, 1, 1, 1,  1, 0, 1, 1 };
    auto rawBuf = Buf(dev, sizeof rawData, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, rawData, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS), typedBuf = Buf(dev, sizeof typedData, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, typedData);
    D3D11_SHADER_RESOURCE_VIEW_DESC rd = {}; rd.Format = DXGI_FORMAT_R32_TYPELESS; rd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX; rd.BufferEx.FirstElement = 4; rd.BufferEx.NumElements = 12; rd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW;
    D3D11_SHADER_RESOURCE_VIEW_DESC td = {}; td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; td.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; td.Buffer.FirstElement = 1; td.Buffer.NumElements = 6;
    const uint32_t texels[4] = { 0xffffffff, 0xff8080ff, 0xff80ff80, 0xffff8080 }; D3D11_SUBRESOURCE_DATA ti = { texels, 16, 16 }; auto tex = Tex2D(dev, 4, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 1, 1, &ti);
    ID3D11ShaderResourceView* v[3]; auto s0 = SRV(dev, rawBuf.Get(), &rd), s1 = SRV(dev, typedBuf.Get(), &td), s2 = SRV(dev, tex.Get()); v[0] = s0.Get(); v[1] = s1.Get(); v[2] = s2.Get();
    ctx->VSSetShaderResources(0, 3, v); ctx->Draw(6, 0); CapTex(dev, ctx, "two triangles from buffer views", t.tex.Get(), 1);
}
// Tiled lighting's light list: a structured buffer, dynamic, rewritten with WRITE_DISCARD.
static void S09f_DynamicStructuredBufferSrv(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 32); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get());
    ctx->IASetInputLayout(nullptr); ctx->VSSetShader(VS(dev, kInstSrc, "VSSb").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, nullptr, "PSColor").Get(), nullptr, 0); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    auto sbuf = Buf(dev, 16 * 16, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE, nullptr, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 16);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {}; sd.Format = DXGI_FORMAT_UNKNOWN; sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; sd.Buffer.NumElements = 16; auto srv = SRV(dev, sbuf.Get(), &sd);
    ctx->VSSetShaderResources(3, 1, srv.GetAddressOf());
    for (int k = 0; k < 2; ++k) {
        float d[16 * 4] = {}; const float tri[3][2] = { { -0.8f, 0.8f }, { 0.8f, 0.8f }, { -0.8f, -0.8f } }; for (int i = 0; i < 3; ++i) { d[i * 4] = k ? -tri[i][0] : tri[i][0]; d[i * 4 + 1] = k ? -tri[i][1] : tri[i][1]; d[i * 4 + 2] = k ? 1.0f : 0.25f; d[i * 4 + 3] = i * 0.5f; }
        if (k) std::swap_ranges(d + 4, d + 8, d + 8);   // keep the winding clockwise
        Discard(ctx, sbuf.Get(), d, sizeof d); Viewport(ctx, 32, 32, 0, 1, (float)k * 32, 0); ctx->Draw(3, 0);
    }
    CapTex(dev, ctx, "a triangle per map", t.tex.Get(), 1);
}
static void S09g_Topologies(D dev, C ctx)
{
    Target t = MakeTarget(dev, 192, 32); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); ColorPipe p(dev); p.Bind(ctx);
    auto px = [](float v) { return (v + 0.5f) / 16 - 1; }; auto py = [](float v) { return 1 - (v + 0.5f) / 16; };
    V list[6] = { { -0.9f, 0.9f, 0, 1, 0, 0, 1 }, { -0.1f, 0.9f, 0, 1, 0, 0, 1 }, { -0.9f, 0.1f, 0, 1, 0, 0, 1 }, { 0.1f, -0.1f, 0, 0, 1, 0, 1 }, { 0.9f, -0.1f, 0, 0, 1, 0, 1 }, { 0.9f, -0.9f, 0, 0, 1, 0, 1 } };
    V strip[4] = { { -0.8f, 0.8f, 0, 1, 1, 0, 1 }, { 0.8f, 0.8f, 0, 1, 0, 1, 1 }, { -0.8f, -0.8f, 0, 0, 1, 1, 1 }, { 0.8f, -0.4f, 0, 1, 1, 1, 1 } };
    V lines[6] = { { px(4), py(8), 0, 1, 0, 0, 1 }, { px(28), py(8), 0, 1, 0, 0, 1 }, { px(6), py(12), 0, 0, 1, 0, 1 }, { px(6), py(28), 0, 0, 1, 0, 1 }, { px(10), py(12), 0, 0, 0, 1, 1 }, { px(26), py(28), 0, 0, 0, 1, 1 } };
    V lstrip[4] = { { px(3), py(3), 0, 1, 1, 1, 1 }, { px(28), py(3), 0, 1, 1, 1, 1 }, { px(28), py(28), 0, 1, 1, 0, 1 }, { px(3), py(28), 0, 0, 1, 1, 1 } };
    V points[5] = { { px(2), py(2), 0, 1, 0, 0, 1 }, { px(29), py(2), 0, 0, 1, 0, 1 }, { px(16), py(16), 0, 1, 1, 1, 1 }, { px(2), py(29), 0, 0, 0, 1, 1 }, { px(29), py(29), 0, 1, 1, 0, 1 } };
    struct { D3D11_PRIMITIVE_TOPOLOGY top; const V* v; UINT n; } k[5] = { { D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST, list, 6 }, { D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP, strip, 4 }, { D3D11_PRIMITIVE_TOPOLOGY_LINELIST, lines, 6 }, { D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP, lstrip, 4 }, { D3D11_PRIMITIVE_TOPOLOGY_POINTLIST, points, 5 } };
    for (int i = 0; i < 5; ++i) { ctx->IASetPrimitiveTopology(k[i].top); Viewport(ctx, 32, 32, 0, 1, (float)i * 32, 0); ColorPipe::Draw(dev, ctx, std::vector<V>(k[i].v, k[i].v + k[i].n)); }
    // an indexed strip with the 0xFFFF cut, then 32-bit indices with a negative base vertex
    V two[8] = { { -0.9f, 0.9f, 0, 1, 0, 0, 1 }, { -0.1f, 0.9f, 0, 1, 0, 0, 1 }, { -0.9f, 0.1f, 0, 1, 0, 0, 1 }, { -0.1f, 0.1f, 0, 1, 0, 0, 1 }, { 0.1f, -0.1f, 0, 0, 0, 1, 1 }, { 0.9f, -0.1f, 0, 0, 0, 1, 1 }, { 0.1f, -0.9f, 0, 0, 0, 1, 1 }, { 0.9f, -0.9f, 0, 0, 0, 1, 1 } };
    const uint16_t cut[9] = { 0, 1, 2, 3, 0xffff, 4, 5, 6, 7 }; const uint32_t wide[6] = { 104, 105, 106, 106, 105, 107 };
    auto vb = Buf(dev, sizeof two, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, two), ib = Buf(dev, sizeof cut, D3D11_USAGE_DEFAULT, D3D11_BIND_INDEX_BUFFER, 0, cut), ib32 = Buf(dev, sizeof wide, D3D11_USAGE_DEFAULT, D3D11_BIND_INDEX_BUFFER, 0, wide);
    UINT stride = sizeof(V), off = 0; ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &off);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP); ctx->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0); Viewport(ctx, 32, 32, 0, 1, 160, 0); ctx->DrawIndexed(9, 0, 0);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->IASetIndexBuffer(ib32.Get(), DXGI_FORMAT_R32_UINT, 0); Viewport(ctx, 16, 16, 0, 1, 160, 16); ctx->DrawIndexed(6, 0, -100);
    CapTex(dev, ctx, "list, strip, lines, line strip, points, cut strip", t.tex.Get());
}

// =====================================================================================================================
// 10. compute
// =====================================================================================================================
static const char* kComputeSrc = R"(
cbuffer K : register(b0) { float4 k; uint4 ku; }
RWTexture2D<float4> o0 : register(u0); RWByteAddressBuffer o1 : register(u1); RWStructuredBuffer<float4> o2 : register(u0);
Texture2D src : register(t0); SamplerState s0 : register(s0); ByteAddressBuffer rb : register(t0); StructuredBuffer<float4> rs : register(t1);
[numthreads(8, 8, 1)] void CSFill(uint3 id : SV_DispatchThreadID) { o0[id.xy] = float4(id.x / 63.0, id.y / 63.0, k.x, k.y); }
[numthreads(64, 1, 1)] void CSRaw(uint3 id : SV_DispatchThreadID) { o1.Store(id.x * 4, id.x * 2654435761u + ku.x); }
[numthreads(8, 8, 1)] void CSChain(uint3 id : SV_DispatchThreadID) { o0[id.xy] = src.SampleLevel(s0, (id.xy + 0.5) / 64.0 * k.z, 0) * k.x + k.w; }
[numthreads(16, 1, 1)] void CSStruct(uint3 id : SV_DispatchThreadID) { o2[id.x] = float4(id.x / 16.0, k.x, k.y, 1); }
float4 PSRaw(VO i) : SV_Target { uint v = rb.Load(((uint)i.pos.y * 32 + (uint)i.pos.x) * 4); return float4((v & 255) / 255.0, ((v >> 8) & 255) / 255.0, ((v >> 16) & 255) / 255.0, 1); }
float4 PSStruct(VO i) : SV_Target { return rs[(uint)i.pos.x / 4]; }
)";
struct KBlock { float k[4]; UINT ku[4]; };
static void S10a_ComputeWritesTexturePixelReads(D dev, C ctx)
{
    ComPtr<ID3D11Texture2D> tex = Tex2D(dev, 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE); auto uav = UAV(dev, tex.Get()); auto srv = SRV(dev, tex.Get());
    auto cb = DynCB(dev, sizeof(KBlock)); KBlock kb = { { 0.5f, 0.75f, 0, 0 }, { 0, 0, 0, 0 } }; Discard(ctx, cb.Get(), &kb, sizeof kb);
    ctx->CSSetShader(CS(dev, kComputeSrc, "CSFill").Get(), nullptr, 0); ctx->CSSetConstantBuffers(0, 1, cb.GetAddressOf()); ctx->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr);
    ctx->Dispatch(8, 8, 1); ID3D11UnorderedAccessView* none = nullptr; ctx->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
    Target t = MakeTarget(dev, 64, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get());
    auto point = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP); ctx->PSSetSamplers(0, 1, point.GetAddressOf()); ctx->PSSetShaderResources(0, 1, srv.GetAddressOf()); TexDraw td(dev, ctx); td.Draw("PS2D", 0, 0, 0, 0, 64, 64);
    CapTex(dev, ctx, "the pixel shader's copy", t.tex.Get(), 1); CapTex(dev, ctx, "the texture itself", tex.Get(), 1);
}
static void S10b_ComputeWritesRawBuffer(D dev, C ctx)
{
    auto buf = Buf(dev, 4096, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, 0, nullptr, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS);
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {}; ud.Format = DXGI_FORMAT_R32_TYPELESS; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = 1024; ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW; auto uav = UAV(dev, buf.Get(), &ud);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {}; sd.Format = DXGI_FORMAT_R32_TYPELESS; sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX; sd.BufferEx.NumElements = 1024; sd.BufferEx.Flags = D3D11_BUFFEREX_SRV_FLAG_RAW; auto srv = SRV(dev, buf.Get(), &sd);
    auto cb = DynCB(dev, sizeof(KBlock)); KBlock kb = { { 0, 0, 0, 0 }, { 12345, 0, 0, 0 } }; Discard(ctx, cb.Get(), &kb, sizeof kb);
    ctx->CSSetShader(CS(dev, kComputeSrc, "CSRaw").Get(), nullptr, 0); ctx->CSSetConstantBuffers(0, 1, cb.GetAddressOf()); ctx->CSSetUnorderedAccessViews(1, 1, uav.GetAddressOf(), nullptr);
    ctx->Dispatch(16, 1, 1); ID3D11UnorderedAccessView* none = nullptr; ctx->CSSetUnorderedAccessViews(1, 1, &none, nullptr);
    auto st = Buf(dev, 4096, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ); ctx->CopyResource(st.Get(), buf.Get());
    D3D11_MAPPED_SUBRESOURCE m = {}; HR(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m)); CapBytes("buffer read back", m.pData, 4096); ctx->Unmap(st.Get(), 0);
    Target t = MakeTarget(dev, 32, 32); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); Viewport(ctx, 32, 32);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->VSSetShader(VS(dev, nullptr, "VSFull").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, kComputeSrc, "PSRaw").Get(), nullptr, 0);
    ctx->PSSetShaderResources(0, 1, srv.GetAddressOf()); ctx->Draw(3, 0); CapTex(dev, ctx, "the pixel shader's view of the buffer", t.tex.Get());
}
static void S10c_ComputeChainSrvSamplerFloatTarget(D dev, C ctx)
{
    ComPtr<ID3D11Texture2D> a = Tex2D(dev, 64, 64, DXGI_FORMAT_R16G16B16A16_FLOAT, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE), b = Tex2D(dev, 64, 64, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE);
    auto ua = UAV(dev, a.Get()), ub = UAV(dev, b.Get()); auto sa = SRV(dev, a.Get()); auto cb = DynCB(dev, sizeof(KBlock)); auto lin = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_WRAP);
    KBlock kb = { { 2.0f, 0.25f, 0, 0 }, {} }; Discard(ctx, cb.Get(), &kb, sizeof kb); ctx->CSSetConstantBuffers(0, 1, cb.GetAddressOf());
    ctx->CSSetShader(CS(dev, kComputeSrc, "CSFill").Get(), nullptr, 0); ctx->CSSetUnorderedAccessViews(0, 1, ua.GetAddressOf(), nullptr); ctx->Dispatch(8, 8, 1);
    KBlock kc = { { 0.5f, 0, 2.0f, 0.1f }, {} }; Discard(ctx, cb.Get(), &kc, sizeof kc);
    ctx->CSSetShader(CS(dev, kComputeSrc, "CSChain").Get(), nullptr, 0); ctx->CSSetUnorderedAccessViews(0, 1, ub.GetAddressOf(), nullptr); ctx->CSSetShaderResources(0, 1, sa.GetAddressOf()); ctx->CSSetSamplers(0, 1, lin.GetAddressOf()); ctx->Dispatch(8, 8, 1);
    ID3D11UnorderedAccessView* none = nullptr; ctx->CSSetUnorderedAccessViews(0, 1, &none, nullptr); ID3D11ShaderResourceView* noSrv = nullptr; ctx->CSSetShaderResources(0, 1, &noSrv);
    CapTex(dev, ctx, "first pass (float)", a.Get(), 1); CapTex(dev, ctx, "second pass", b.Get(), 2);
}
// Structured buffers: compute writes, the pixel shader reads, read-back through a staging twin polled with an event query
// (GetData with DONOTFLUSH after a Flush), and a write through Map(staging, WRITE) + CopyResource.
static void S10d_StructuredBufferUavReadbackAndStagingWrite(D dev, C ctx)
{
    auto buf = Buf(dev, 16 * 16, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, 0, nullptr, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 16);
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {}; ud.Format = DXGI_FORMAT_UNKNOWN; ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ud.Buffer.NumElements = 16; auto uav = UAV(dev, buf.Get(), &ud);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {}; sd.Format = DXGI_FORMAT_UNKNOWN; sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; sd.Buffer.NumElements = 16; auto srv = SRV(dev, buf.Get(), &sd);
    auto cb = DynCB(dev, sizeof(KBlock)); KBlock kb = { { 0.25f, 0.5f, 0, 0 }, {} }; Discard(ctx, cb.Get(), &kb, sizeof kb);
    ctx->CSSetShader(CS(dev, kComputeSrc, "CSStruct").Get(), nullptr, 0); ctx->CSSetConstantBuffers(0, 1, cb.GetAddressOf()); ctx->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr);
    ctx->Dispatch(1, 1, 1); ID3D11UnorderedAccessView* none = nullptr; ctx->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
    auto st = Buf(dev, 16 * 16, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, nullptr, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 16); ctx->CopyResource(st.Get(), buf.Get());
    D3D11_QUERY_DESC qd = { D3D11_QUERY_EVENT, 0 }; ComPtr<ID3D11Query> q; HR(dev->CreateQuery(&qd, &q)); ctx->End(q.Get()); ctx->Flush();
    BOOL done = FALSE; HRESULT hr = S_FALSE; for (int i = 0; i < 3000 && hr == S_FALSE; ++i) { hr = ctx->GetData(q.Get(), &done, sizeof done, D3D11_ASYNC_GETDATA_DONOTFLUSH); if (hr == S_FALSE) Sleep(1); }
    CapI("the event query polled without flushing reached S_OK after a Flush", hr == S_OK);
    D3D11_MAPPED_SUBRESOURCE m = {}; HR(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m)); CapBytes("structured buffer read back", m.pData, 256); ctx->Unmap(st.Get(), 0);
    Target t = MakeTarget(dev, 64, 16); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get());
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->VSSetShader(VS(dev, nullptr, "VSFull").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, kComputeSrc, "PSStruct").Get(), nullptr, 0);
    ctx->PSSetShaderResources(1, 1, srv.GetAddressOf()); Viewport(ctx, 64, 8); ctx->Draw(3, 0);
    HR(ctx->Map(st.Get(), 0, D3D11_MAP_WRITE, 0, &m)); for (int i = 0; i < 16; ++i) { float* f = (float*)m.pData + i * 4; f[0] = 1 - i / 16.0f; f[1] = i / 32.0f; f[2] = 0.75f; f[3] = 1; } ctx->Unmap(st.Get(), 0);
    ctx->CopyResource(buf.Get(), st.Get()); Viewport(ctx, 64, 8, 0, 1, 0, 8); ctx->Draw(3, 0);
    CapTex(dev, ctx, "compute-written row, then staging-written row", t.tex.Get(), 1);
}

// =====================================================================================================================
// 11. tessellation
// =====================================================================================================================
static const char* kTessSrc = R"(
struct HI { float3 pos : POSITION; float4 col : COLOR0; };
HI VSPass(float3 pos : POSITION, float4 col : COLOR0) { HI o; o.pos = pos; o.col = col; return o; }
cbuffer H : register(b0) { float4 tess; } cbuffer Dm : register(b1) { float4 bulge; }
struct PC { float e[3] : SV_TessFactor; float i : SV_InsideTessFactor; };
PC HSConst(InputPatch<HI, 3> p) { PC o; o.e[0] = o.e[1] = o.e[2] = tess.x; o.i = tess.y; return o; }
[domain("tri")] [partitioning("integer")] [outputtopology("triangle_cw")] [outputcontrolpoints(3)] [patchconstantfunc("HSConst")]
HI HSMain(InputPatch<HI, 3> p, uint id : SV_OutputControlPointID) { return p[id]; }
[domain("tri")] VC DSMain(PC pc, float3 b : SV_DomainLocation, const OutputPatch<HI, 3> p)
{ VC o; float3 pos = p[0].pos * b.x + p[1].pos * b.y + p[2].pos * b.z; pos.xy += bulge.xy * (b.x * b.y * b.z * 27); o.pos = float4(pos, 1); o.col = float4(b * b * (3 - 2 * b), 1) * bulge.z + p[0].col * bulge.w; return o; }
)";
static void S11_TessellationHullDomain(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); Viewport(ctx, 64, 64);
    ID3DBlob* hb = Compile(kTessSrc, "HSMain", "hs_5_0"); ID3DBlob* db = Compile(kTessSrc, "DSMain", "ds_5_0"); ComPtr<ID3D11HullShader> hs; ComPtr<ID3D11DomainShader> ds;
    HR(dev->CreateHullShader(hb->GetBufferPointer(), hb->GetBufferSize(), nullptr, &hs)); HR(dev->CreateDomainShader(db->GetBufferPointer(), db->GetBufferSize(), nullptr, &ds));
    ctx->IASetInputLayout(Layout(dev, kColorLayout, 2, kTessSrc, "VSPass").Get()); ctx->VSSetShader(VS(dev, kTessSrc, "VSPass").Get(), nullptr, 0); ctx->HSSetShader(hs.Get(), nullptr, 0); ctx->DSSetShader(ds.Get(), nullptr, 0); ctx->PSSetShader(PS(dev, nullptr, "PSColor").Get(), nullptr, 0);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST); ctx->RSSetState(RS(dev, RSDesc(D3D11_CULL_NONE)).Get());
    auto hcb = DynCB(dev, 16), dcb = DynCB(dev, 16); Discard4(ctx, hcb.Get(), 3, 3); Discard4(ctx, dcb.Get(), 0.15f, -0.1f, 1, 0.25f); ctx->HSSetConstantBuffers(0, 1, hcb.GetAddressOf()); ctx->DSSetConstantBuffers(1, 1, dcb.GetAddressOf());
    V tri[3] = { { -0.8f, 0.8f, 0, 1, 0, 0, 1 }, { 0.8f, 0.6f, 0, 0, 1, 0, 1 }, { -0.2f, -0.8f, 0, 0, 0, 1, 1 } }; ColorPipe::Draw(dev, ctx, std::vector<V>(tri, tri + 3));
    ctx->HSSetShader(nullptr, nullptr, 0); ctx->DSSetShader(nullptr, nullptr, 0);
    // and an ordinary draw right after, with the hull and domain stages off again
    ColorPipe p(dev); p.Bind(ctx); ColorPipe::DrawQuad(dev, ctx, 0.5f, -0.9f, 0.9f, -0.5f, 0, 1, 1, 1);
    CapTex(dev, ctx, "tessellated patch", t.tex.Get(), 2);
}

// =====================================================================================================================
// 12. queries
// =====================================================================================================================
static HRESULT Poll(C ctx, ID3D11Query* q, void* data, UINT size, UINT flags = 0, int tries = 3000) { HRESULT hr = S_FALSE; for (int i = 0; i < tries; ++i) { hr = ctx->GetData(q, data, size, flags); if (hr != S_FALSE) break; Sleep(1); } return hr; }
static void S12a_EventQueryGetDataFlushes(D dev, C ctx)
{
    Target t = MakeTarget(dev, 32, 32); D3D11_QUERY_DESC qd = { D3D11_QUERY_EVENT, 0 }; ComPtr<ID3D11Query> q; HR(dev->CreateQuery(&qd, &q)); CapI("GetDataSize", q->GetDataSize());
    for (int round = 0; round < 3; ++round) {
        Clear(ctx, t.rtv.Get(), 1, 0, 0, 1); ctx->End(q.Get());
        BOOL done = FALSE; HRESULT first = ctx->GetData(q.Get(), &done, sizeof done, 0); HRESULT hr = first == S_FALSE ? Poll(ctx, q.Get(), &done, sizeof done, 0) : first;   // flag 0: GetData itself must flush
        CapI(Fmt("round %d: first GetData is S_OK or S_FALSE", round), first == S_OK || first == S_FALSE); CapI(Fmt("round %d: reached S_OK without an explicit Flush", round), hr == S_OK); CapI(Fmt("round %d: value", round), done);
    }
    ctx->End(q.Get()); HRESULT hr = ctx->GetData(q.Get(), nullptr, 0, 0); if (hr == S_FALSE) hr = Poll(ctx, q.Get(), nullptr, 0, 0); CapI("GetData with a null buffer reaches S_OK", hr == S_OK);
}
static void S12b_OcclusionQueryCounts(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 64); DepthT d = MakeDepth(dev, 64, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.4f, 0);
    SetRT(ctx, t.rtv.Get(), d.dsv.Get()); Viewport(ctx, 64, 64); ColorPipe p(dev); p.Bind(ctx);
    D3D11_QUERY_DESC qd = { D3D11_QUERY_OCCLUSION, 0 }; ComPtr<ID3D11Query> q1, q2; HR(dev->CreateQuery(&qd, &q1)); HR(dev->CreateQuery(&qd, &q2)); CapI("GetDataSize", q1->GetDataSize());
    ctx->Begin(q1.Get()); ColorPipe::DrawQuad(dev, ctx, -1, 0.5f, -0.5f, 1, 0.2f, 1, 1, 1); ctx->End(q1.Get());       // 16x16 pixels in front
    ctx->Begin(q2.Get()); ColorPipe::DrawQuad(dev, ctx, 0, -1, 1, 0, 0.9f, 1, 0, 0); ctx->End(q2.Get());              // behind: nothing passes
    UINT64 n1 = ~0ull, n2 = ~0ull; HRESULT h1 = Poll(ctx, q1.Get(), &n1, sizeof n1), h2 = Poll(ctx, q2.Get(), &n2, sizeof n2);
    CapI("visible: reached S_OK", h1 == S_OK); CapI("visible: samples passed", (long long)n1); CapI("hidden: reached S_OK", h2 == S_OK); CapI("hidden: samples passed", (long long)n2);
}
static void S12c_TimestampQueries(D dev, C ctx)
{
    Target t = MakeTarget(dev, 32, 32); D3D11_QUERY_DESC dj = { D3D11_QUERY_TIMESTAMP_DISJOINT, 0 }, ts = { D3D11_QUERY_TIMESTAMP, 0 }; ComPtr<ID3D11Query> qd, q1, q2;
    HRESULT c0 = dev->CreateQuery(&dj, &qd), c1 = dev->CreateQuery(&ts, &q1), c2 = dev->CreateQuery(&ts, &q2); CapI("queries created", SUCCEEDED(c0) && SUCCEEDED(c1) && SUCCEEDED(c2)); if (FAILED(c0) || FAILED(c1) || FAILED(c2)) return;
    CapI("disjoint GetDataSize", qd->GetDataSize()); CapI("timestamp GetDataSize", q1->GetDataSize());
    ctx->Begin(qd.Get()); ctx->End(q1.Get()); Clear(ctx, t.rtv.Get(), 1, 1, 1, 1); ctx->End(q2.Get()); ctx->End(qd.Get());
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dd; memset(&dd, 0xcc, sizeof dd); UINT64 a = 0, b = 0;
    HRESULT h0 = Poll(ctx, qd.Get(), &dd, sizeof dd), h1 = Poll(ctx, q1.Get(), &a, sizeof a), h2 = Poll(ctx, q2.Get(), &b, sizeof b);
    CapI("disjoint: reached S_OK", h0 == S_OK); CapI("timestamps: reached S_OK", h1 == S_OK && h2 == S_OK); CapI("disjoint flag is 0 or 1", dd.Disjoint == 0 || dd.Disjoint == 1); CapI("frequency is not zero", dd.Frequency != 0 && dd.Frequency != 0xccccccccccccccccull);
    CapI("timestamps are not zero and do not go backwards", a != 0 && b >= a);
}

// =====================================================================================================================
// 13. state getters, identities, descriptions
// =====================================================================================================================
static void S13a_StateGettersRoundTrip(D dev, C ctx)
{
    Target t0 = MakeTarget(dev, 32, 32), t1 = MakeTarget(dev, 32, 32); DepthT d = MakeDepth(dev, 32, 32); ColorPipe p(dev);
    auto same = [&](const char* what, IUnknown* got, IUnknown* set, ULONG before) { CapI(Fmt("%s: same pointer", what), got == set); if (got) { CapI(Fmt("%s: the getter added one reference", what), (long long)RefCount(set) - (long long)before); got->Release(); } };
    { ID3D11RenderTargetView* r[2] = { t0.rtv.Get(), t1.rtv.Get() }; ctx->OMSetRenderTargets(2, r, d.dsv.Get()); ULONG b0 = RefCount(r[0]), b1 = RefCount(r[1]), bd = RefCount(d.dsv.Get());
      ID3D11RenderTargetView* g[3] = {}; ID3D11DepthStencilView* gd = nullptr; ctx->OMGetRenderTargets(3, g, &gd); same("OMGetRenderTargets 0", g[0], r[0], b0); same("OMGetRenderTargets 1", g[1], r[1], b1); CapI("OMGetRenderTargets 2 is null", g[2] == nullptr); same("OMGetRenderTargets depth", gd, d.dsv.Get(), bd); }
    { D3D11_VIEWPORT v[2] = { { 1, 2, 30, 20, 0.25f, 0.75f }, { 4, 5, 6, 7, 0, 1 } }; ctx->RSSetViewports(2, v); D3D11_VIEWPORT g[4] = {}; UINT n = 4; ctx->RSGetViewports(&n, g); CapI("RSGetViewports count", n); CapBytes("RSGetViewports values", g, 2 * sizeof(D3D11_VIEWPORT));
      UINT only = 0; ctx->RSGetViewports(&only, nullptr); CapI("RSGetViewports count with a null array", only);
      D3D11_RECT r[2] = { { 1, 2, 3, 4 }, { 5, 6, 7, 8 } }; ctx->RSSetScissorRects(2, r); D3D11_RECT gr[4] = {}; n = 4; ctx->RSGetScissorRects(&n, gr); CapI("RSGetScissorRects count", n); CapBytes("RSGetScissorRects values", gr, 2 * sizeof(D3D11_RECT)); }
    { auto vb = Buf(dev, 256, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER), ib = Buf(dev, 256, D3D11_USAGE_DEFAULT, D3D11_BIND_INDEX_BUFFER); UINT stride = 28, off = 56; ctx->IASetVertexBuffers(3, 1, vb.GetAddressOf(), &stride, &off); ctx->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R32_UINT, 8);
      ULONG bv = RefCount(vb.Get()), bi = RefCount(ib.Get()); ID3D11Buffer* g[2] = {}; UINT gs[2] = { 9, 9 }, go[2] = { 9, 9 }; ctx->IAGetVertexBuffers(2, 2, g, gs, go); CapI("IAGetVertexBuffers slot 2 is null", g[0] == nullptr); same("IAGetVertexBuffers slot 3", g[1], vb.Get(), bv); CapI("IAGetVertexBuffers stride", gs[1]); CapI("IAGetVertexBuffers offset", go[1]);
      ID3D11Buffer* gi = nullptr; DXGI_FORMAT gf = DXGI_FORMAT_UNKNOWN; UINT gio = 9; ctx->IAGetIndexBuffer(&gi, &gf, &gio); same("IAGetIndexBuffer", gi, ib.Get(), bi); CapI("IAGetIndexBuffer format", gf); CapI("IAGetIndexBuffer offset", gio); }
    { ctx->IASetInputLayout(p.il.Get()); ULONG b = RefCount(p.il.Get()); ID3D11InputLayout* g = nullptr; ctx->IAGetInputLayout(&g); same("IAGetInputLayout", g, p.il.Get(), b);
      ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_LINESTRIP); D3D11_PRIMITIVE_TOPOLOGY top; ctx->IAGetPrimitiveTopology(&top); CapI("IAGetPrimitiveTopology", top); }
    { ctx->VSSetShader(p.vs.Get(), nullptr, 0); ctx->PSSetShader(p.ps.Get(), nullptr, 0); ULONG bv = RefCount(p.vs.Get()), bp = RefCount(p.ps.Get()); ID3D11VertexShader* gv = nullptr; ID3D11PixelShader* gp = nullptr; UINT n = 0;
      ctx->VSGetShader(&gv, nullptr, &n); ctx->PSGetShader(&gp, nullptr, nullptr); same("VSGetShader", gv, p.vs.Get(), bv); same("PSGetShader", gp, p.ps.Get(), bp);
      auto cs = CS(dev, kComputeSrc, "CSFill"); ctx->CSSetShader(cs.Get(), nullptr, 0); ULONG bc = RefCount(cs.Get()); ID3D11ComputeShader* gc = nullptr; ctx->CSGetShader(&gc, nullptr, nullptr); same("CSGetShader", gc, cs.Get(), bc); }
    { SetRT(ctx, nullptr); ctx->PSSetShaderResources(3, 1, t0.srv.GetAddressOf()); ULONG b = RefCount(t0.srv.Get()); ID3D11ShaderResourceView* g[2] = {}; ctx->PSGetShaderResources(2, 2, g); CapI("PSGetShaderResources slot 2 is null", g[0] == nullptr); same("PSGetShaderResources slot 3", g[1], t0.srv.Get(), b);
      auto s = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_MIRROR); ctx->PSSetSamplers(7, 1, s.GetAddressOf()); ULONG bs = RefCount(s.Get()); ID3D11SamplerState* gs = nullptr; ctx->PSGetSamplers(7, 1, &gs); same("PSGetSamplers slot 7", gs, s.Get(), bs);
      auto cb = DynCB(dev, 64); ctx->VSSetConstantBuffers(2, 1, cb.GetAddressOf()); ULONG bc = RefCount(cb.Get()); ID3D11Buffer* gc = nullptr; ctx->VSGetConstantBuffers(2, 1, &gc); same("VSGetConstantBuffers slot 2", gc, cb.Get(), bc);
      ctx->VSSetShaderResources(1, 1, t1.srv.GetAddressOf()); ULONG bv = RefCount(t1.srv.Get()); ID3D11ShaderResourceView* gv = nullptr; ctx->VSGetShaderResources(1, 1, &gv); same("VSGetShaderResources slot 1", gv, t1.srv.Get(), bv); }
    { D3D11_BLEND_DESC bd = BlendDesc(); bd.RenderTarget[0].BlendEnable = TRUE; auto bs = BS(dev, bd); const float f[4] = { 0.1f, 0.2f, 0.3f, 0.4f }; ctx->OMSetBlendState(bs.Get(), f, 0x0f0f0f0f); ULONG b = RefCount(bs.Get());
      ID3D11BlendState* g = nullptr; float gf[4] = {}; UINT gm = 0; ctx->OMGetBlendState(&g, gf, &gm); same("OMGetBlendState", g, bs.Get(), b); CapBytes("OMGetBlendState factor", gf, sizeof gf); CapI("OMGetBlendState sample mask", gm);
      ctx->OMSetBlendState(bs.Get(), nullptr, 0xffffffffu); ctx->OMGetBlendState(nullptr, gf, nullptr); CapBytes("blend factor after a null factor", gf, sizeof gf);
      auto ds = DS(dev, DSDesc(TRUE, D3D11_DEPTH_WRITE_MASK_ZERO, D3D11_COMPARISON_GREATER)); ctx->OMSetDepthStencilState(ds.Get(), 0x42); ULONG bds = RefCount(ds.Get()); ID3D11DepthStencilState* gd = nullptr; UINT ref = 0; ctx->OMGetDepthStencilState(&gd, &ref); same("OMGetDepthStencilState", gd, ds.Get(), bds); CapI("stencil reference", ref);
      auto rs = RS(dev, RSDesc(D3D11_CULL_FRONT, TRUE)); ctx->RSSetState(rs.Get()); ULONG br = RefCount(rs.Get()); ID3D11RasterizerState* gr = nullptr; ctx->RSGetState(&gr); same("RSGetState", gr, rs.Get(), br); }
    { auto tex = Tex2D(dev, 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_UNORDERED_ACCESS); auto u = UAV(dev, tex.Get()); ctx->CSSetUnorderedAccessViews(2, 1, u.GetAddressOf(), nullptr); ULONG b = RefCount(u.Get()); ID3D11UnorderedAccessView* g = nullptr; ctx->CSGetUnorderedAccessViews(2, 1, &g); same("CSGetUnorderedAccessViews slot 2", g, u.Get(), b); }
}
static void S13b_ViewResourceIdentityAndDescs(D dev, C ctx)
{
    D3D11_TEXTURE2D_DESC td = {}; td.Width = 64; td.Height = 32; td.MipLevels = 0; td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ComPtr<ID3D11Texture2D> tex; HR(dev->CreateTexture2D(&td, nullptr, &tex)); auto srv = SRV(dev, tex.Get()); auto rtv = RTV(dev, tex.Get()); DepthT d = MakeDepth(dev, 16, 16);
    D3D11_TEXTURE2D_DESC got; tex->GetDesc(&got); CapI("texture MipLevels after asking for 0", got.MipLevels); CapI("texture width", got.Width); CapI("texture bind flags", got.BindFlags); CapI("texture usage", got.Usage);
    ID3D11Resource* r = nullptr; srv->GetResource(&r); CapI("SRV GetResource is the texture pointer", r == static_cast<ID3D11Resource*>(tex.Get()));
    if (r) { D3D11_TEXTURE2D_DESC viaCast; static_cast<ID3D11Texture2D*>(r)->GetDesc(&viaCast); CapI("GetDesc through the cast pointer: width", viaCast.Width); D3D11_RESOURCE_DIMENSION dim; r->GetType(&dim); CapI("GetType", dim); r->Release(); }
    rtv->GetResource(&r); CapI("RTV GetResource is the texture pointer", r == static_cast<ID3D11Resource*>(tex.Get())); if (r) r->Release();
    d.dsv->GetResource(&r); CapI("DSV GetResource is the texture pointer", r == static_cast<ID3D11Resource*>(d.tex.Get())); if (r) r->Release();
    ComPtr<ID3D11Texture2D> qi; ComPtr<ID3D11Resource> res; CapI("texture answers ID3D11Resource", SUCCEEDED(tex.As(&res))); CapI("resource answers ID3D11Texture2D with the same pointer", res && SUCCEEDED(res.As(&qi)) && qi.Get() == tex.Get());
    ComPtr<ID3D11View> view; CapI("SRV answers ID3D11View", SUCCEEDED(srv.As(&view))); ComPtr<ID3D11DeviceChild> child; CapI("texture answers ID3D11DeviceChild", SUCCEEDED(tex.As(&child)));
    ComPtr<ID3D11Device> owner; tex->GetDevice(&owner); CapI("GetDevice of a texture is the device", owner.Get() == dev);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd; srv->GetDesc(&sd); CapI("default SRV format", sd.Format); CapI("default SRV dimension", sd.ViewDimension); CapI("default SRV MostDetailedMip", sd.Texture2D.MostDetailedMip); CapI("default SRV MipLevels", sd.Texture2D.MipLevels);
    D3D11_SHADER_RESOURCE_VIEW_DESC all = {}; all.Format = DXGI_FORMAT_R8G8B8A8_UNORM; all.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; all.Texture2D.MostDetailedMip = 2; all.Texture2D.MipLevels = ~0u; auto srvAll = SRV(dev, tex.Get(), &all); srvAll->GetDesc(&sd); CapI("SRV MipLevels after asking for -1 from mip 2", sd.Texture2D.MipLevels);
    D3D11_RENDER_TARGET_VIEW_DESC rd; rtv->GetDesc(&rd); CapI("default RTV format", rd.Format); CapI("default RTV dimension", rd.ViewDimension); CapI("default RTV mip", rd.Texture2D.MipSlice);
    D3D11_DEPTH_STENCIL_VIEW_DESC dd; d.ro->GetDesc(&dd); CapI("DSV format", dd.Format); CapI("DSV flags", dd.Flags); CapI("DSV dimension", dd.ViewDimension);
    d.srv->GetDesc(&sd); CapI("depth SRV format", sd.Format); CapI("depth SRV MipLevels", sd.Texture2D.MipLevels);
    MipData m; Chain(m, 8, 8, 4, 6, 1); auto cube = Tex2D(dev, 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 4, 6, m.Finish(), D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_TEXTURECUBE); SRV(dev, cube.Get())->GetDesc(&sd); CapI("default cube SRV dimension", sd.ViewDimension); CapI("default cube SRV MipLevels", sd.TextureCube.MipLevels);
    auto arr = Tex2D(dev, 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET, 2, 5); SRV(dev, arr.Get())->GetDesc(&sd); CapI("default array SRV dimension", sd.ViewDimension); CapI("default array SRV ArraySize", sd.Texture2DArray.ArraySize); CapI("default array SRV MipLevels", sd.Texture2DArray.MipLevels);
    RTV(dev, arr.Get())->GetDesc(&rd); CapI("default array RTV dimension", rd.ViewDimension); CapI("default array RTV ArraySize", rd.Texture2DArray.ArraySize);
    auto ut = Tex2D(dev, 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_UNORDERED_ACCESS); D3D11_UNORDERED_ACCESS_VIEW_DESC ud; UAV(dev, ut.Get())->GetDesc(&ud); CapI("default UAV format", ud.Format); CapI("default UAV dimension", ud.ViewDimension);
    auto buf = Buf(dev, 1024, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE); D3D11_BUFFER_DESC bd; buf->GetDesc(&bd); CapI("buffer ByteWidth", bd.ByteWidth); CapI("buffer usage", bd.Usage); CapI("buffer bind", bd.BindFlags); CapI("buffer CPU access", bd.CPUAccessFlags);
    D3D11_RESOURCE_DIMENSION dim; buf->GetType(&dim); CapI("buffer GetType", dim);
    static const GUID name = { 0x429b8c22, 0x9188, 0x4b0c, { 0x87, 0x42, 0xac, 0xb0, 0xbf, 0x85, 0xc2, 0x00 } };   // WKPDID_D3DDebugObjectName
    CapI("SetPrivateData succeeds", SUCCEEDED(tex->SetPrivateData(name, 4, "name"))); char back[8] = {}; UINT n = sizeof back; CapI("GetPrivateData succeeds", SUCCEEDED(tex->GetPrivateData(name, &n, back))); CapI("GetPrivateData size", n); CapBytes("GetPrivateData bytes", back, 4);
}
// A structured buffer's view made with a null description (allowed in Direct3D 11: the whole buffer).
static void S13c_NullDescBufferViews(D dev, C ctx)
{
    float data[16 * 4]; for (int i = 0; i < 64; ++i) data[i] = (i % 4 == 3) ? 1.0f : (i / 4) / 16.0f + (i % 4) * 0.1f;
    auto buf = Buf(dev, sizeof data, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0, data, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 16);
    ComPtr<ID3D11ShaderResourceView> srv; HRESULT hs = dev->CreateShaderResourceView(buf.Get(), nullptr, &srv); CapI("SRV of a structured buffer with a null description succeeds", SUCCEEDED(hs));
    ComPtr<ID3D11UnorderedAccessView> uav; HRESULT hu = dev->CreateUnorderedAccessView(buf.Get(), nullptr, &uav); CapI("UAV of a structured buffer with a null description succeeds", SUCCEEDED(hu));
    if (srv) { D3D11_SHADER_RESOURCE_VIEW_DESC sd; srv->GetDesc(&sd); CapI("SRV dimension", sd.ViewDimension); CapI("SRV NumElements", sd.Buffer.NumElements); }
    if (uav) { D3D11_UNORDERED_ACCESS_VIEW_DESC ud; uav->GetDesc(&ud); CapI("UAV NumElements", ud.Buffer.NumElements); }
    // Levels a texture does not have: refused, no view handed out, and the device lives on (the game's streaming asks for 0 levels now and then).
    MipData m; Chain(m, 16, 8, 4, 1, 1); auto tex = Tex2D(dev, 16, 8, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 4, 1, m.Finish());
    static const UINT asked[][2] = { { 0, 0 }, { 0, 4 }, { 0, 5 }, { 0, ~0u }, { 3, 1 }, { 3, 2 }, { 4, 1 }, { 4, ~0u }, { 2, 0 } };
    for (auto& q : asked) {
        D3D11_SHADER_RESOURCE_VIEW_DESC d = {}; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; d.Texture2D.MostDetailedMip = q[0]; d.Texture2D.MipLevels = q[1];
        ID3D11ShaderResourceView* got = nullptr; char what[80]; sprintf_s(what, "view of levels %u + %d: result", q[0], (int)q[1]); CapI(what, (long long)(unsigned)dev->CreateShaderResourceView(tex.Get(), &d, &got)); CapI("a view was handed out", got != nullptr); if (got) got->Release();
    }
    CapI("the device lives on", (long long)(unsigned)dev->GetDeviceRemovedReason());
    Target t = MakeTarget(dev, 64, 8); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); Viewport(ctx, 64, 8);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->VSSetShader(VS(dev, nullptr, "VSFull").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, kComputeSrc, "PSStruct").Get(), nullptr, 0);
    if (srv) ctx->PSSetShaderResources(1, 1, srv.GetAddressOf()); ctx->Draw(3, 0); CapTex(dev, ctx, "the buffer through the view", t.tex.Get(), 1);
}
static void S13d_ClearStateThenDraw(D dev, C ctx)
{
    Target t = MakeTarget(dev, 32, 32), other = MakeTarget(dev, 32, 32); DepthT d = MakeDepth(dev, 32, 32); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); ColorPipe p(dev);
    // state that would spoil the draw if ClearState left any of it behind
    D3D11_RASTERIZER_DESC rd = RSDesc(D3D11_CULL_FRONT); rd.ScissorEnable = TRUE; D3D11_RECT tiny = { 0, 0, 2, 2 }; D3D11_BLEND_DESC bd = BlendDesc(); bd.RenderTarget[0].RenderTargetWriteMask = 0; const float f[4] = { 0, 0, 0, 0 };
    SetRT(ctx, other.rtv.Get(), d.dsv.Get()); ctx->RSSetState(RS(dev, rd).Get()); ctx->RSSetScissorRects(1, &tiny); ctx->OMSetBlendState(BS(dev, bd).Get(), f, 0); ctx->OMSetDepthStencilState(DS(dev, DSDesc(TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_NEVER)).Get(), 3);
    p.Bind(ctx); Viewport(ctx, 4, 4); ColorPipe::DrawQuad(dev, ctx, -1, -1, 1, 1, 0, 1, 1, 1);
    ctx->ClearState();
    UINT n = 4; D3D11_VIEWPORT vp[4]; ctx->RSGetViewports(&n, vp); CapI("viewports after ClearState", n); D3D11_PRIMITIVE_TOPOLOGY top; ctx->IAGetPrimitiveTopology(&top); CapI("topology after ClearState", top);
    ID3D11RenderTargetView* gr = nullptr; ID3D11DepthStencilView* gd = nullptr; ctx->OMGetRenderTargets(1, &gr, &gd); CapI("targets after ClearState are null", !gr && !gd); if (gr) gr->Release(); if (gd) gd->Release();
    ID3D11BlendState* gb = nullptr; float gf[4]; UINT gm = 0; ctx->OMGetBlendState(&gb, gf, &gm); CapI("blend state after ClearState is null", gb == nullptr); CapBytes("blend factor after ClearState", gf, sizeof gf); CapI("sample mask after ClearState", gm); if (gb) gb->Release();
    SetRT(ctx, t.rtv.Get()); Viewport(ctx, 32, 32); p.Bind(ctx); ColorPipe::DrawQuad(dev, ctx, -0.5f, -0.5f, 1, 1, 0, 0.2f, 0.9f, 0.4f);
    CapTex(dev, ctx, "drawn with default states", t.tex.Get());
}
static void S13e_SameStateDescriptionSamePointer(D dev, C)
{
    { D3D11_BLEND_DESC a = BlendDesc(); a.RenderTarget[0].BlendEnable = TRUE; a.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA; auto x = BS(dev, a), y = BS(dev, a); CapI("blend: same pointer", x.Get() == y.Get());
      D3D11_BLEND_DESC b; memset(&b, 0xcd, sizeof b); b.AlphaToCoverageEnable = a.AlphaToCoverageEnable; b.IndependentBlendEnable = a.IndependentBlendEnable;
      for (int i = 0; i < 8; ++i) { auto& s = a.RenderTarget[i]; auto& t = b.RenderTarget[i]; t.BlendEnable = s.BlendEnable; t.SrcBlend = s.SrcBlend; t.DestBlend = s.DestBlend; t.BlendOp = s.BlendOp; t.SrcBlendAlpha = s.SrcBlendAlpha; t.DestBlendAlpha = s.DestBlendAlpha; t.BlendOpAlpha = s.BlendOpAlpha; t.RenderTargetWriteMask = s.RenderTargetWriteMask; }
      auto z = BS(dev, b); CapI("blend: same pointer when the structure's padding bytes differ", x.Get() == z.Get()); }
    { D3D11_DEPTH_STENCIL_DESC a = DSDesc(TRUE, D3D11_DEPTH_WRITE_MASK_ZERO, D3D11_COMPARISON_GREATER_EQUAL); auto x = DS(dev, a), y = DS(dev, a); CapI("depth-stencil: same pointer", x.Get() == y.Get());
      D3D11_DEPTH_STENCIL_DESC b; memset(&b, 0xcd, sizeof b); b.DepthEnable = a.DepthEnable; b.DepthWriteMask = a.DepthWriteMask; b.DepthFunc = a.DepthFunc; b.StencilEnable = a.StencilEnable; b.StencilReadMask = a.StencilReadMask; b.StencilWriteMask = a.StencilWriteMask; b.FrontFace = a.FrontFace; b.BackFace = a.BackFace;
      auto z = DS(dev, b); CapI("depth-stencil: same pointer when the structure's padding bytes differ", x.Get() == z.Get()); }
    { D3D11_RASTERIZER_DESC a = RSDesc(D3D11_CULL_FRONT, TRUE); a.DepthBias = 7; auto x = RS(dev, a), y = RS(dev, a); CapI("rasterizer: same pointer", x.Get() == y.Get()); auto other = RS(dev, RSDesc(D3D11_CULL_FRONT, FALSE)); CapI("rasterizer: another description, another pointer", other.Get() != x.Get()); }
    { auto x = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_WRAP, 0, 5), y = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_WRAP, 0, 5); CapI("sampler: same pointer", x.Get() == y.Get());
      D3D11_SAMPLER_DESC sd; x->GetDesc(&sd); CapI("sampler GetDesc filter", sd.Filter); CapI("sampler GetDesc address", sd.AddressU); }
}
static void S13f_DeviceAndContextIdentity(D dev, C ctx)
{
    ComPtr<ID3D11DeviceContext> c2; dev->GetImmediateContext(&c2); CapI("GetImmediateContext is the context", c2.Get() == ctx); ComPtr<ID3D11Device> d2; ctx->GetDevice(&d2); CapI("the context's device is the device", d2.Get() == dev);
    CapI("context type", ctx->GetType()); CapI("feature level is at least 11.0", dev->GetFeatureLevel() >= D3D_FEATURE_LEVEL_11_0); CapI("GetDeviceRemovedReason", dev->GetDeviceRemovedReason());
    const DXGI_FORMAT f[6] = { DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_D24_UNORM_S8_UINT, DXGI_FORMAT_R11G11B10_FLOAT, DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R24_UNORM_X8_TYPELESS };
    const UINT bits = D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_RENDER_TARGET | D3D11_FORMAT_SUPPORT_DEPTH_STENCIL | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE | D3D11_FORMAT_SUPPORT_BLENDABLE | D3D11_FORMAT_SUPPORT_MIP_AUTOGEN | D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE_COMPARISON;
    for (DXGI_FORMAT x : f) { UINT s = 0; HRESULT hr = dev->CheckFormatSupport(x, &s); CapI(Fmt("CheckFormatSupport(%d) succeeds", (int)x), SUCCEEDED(hr)); CapI(Fmt("CheckFormatSupport(%d) bits", (int)x), s & bits); }
    UINT q = 0; CapI("CheckMultisampleQualityLevels succeeds", SUCCEEDED(dev->CheckMultisampleQualityLevels(DXGI_FORMAT_R8G8B8A8_UNORM, 4, &q))); CapI("4x has quality levels", q > 0);
    D3D11_FEATURE_DATA_THREADING th = {}; CapI("CheckFeatureSupport(THREADING) succeeds", SUCCEEDED(dev->CheckFeatureSupport(D3D11_FEATURE_THREADING, &th, sizeof th)));
    ComPtr<IDXGIDevice> dx; HRESULT hr = dev->QueryInterface(IID_PPV_ARGS(&dx)); CapI("the device answers IDXGIDevice", SUCCEEDED(hr));
    if (dx) { ComPtr<IDXGIAdapter> ad; CapI("GetAdapter succeeds", SUCCEEDED(dx->GetAdapter(&ad))); if (ad) { DXGI_ADAPTER_DESC d; ad->GetDesc(&d); CapI("adapter vendor", d.VendorId); CapI("adapter device", d.DeviceId); ComPtr<IDXGIFactory> fac; CapI("the adapter's parent is a factory", SUCCEEDED(ad->GetParent(IID_PPV_ARGS(&fac)))); } }
}
// What Release returns: Direct3D 11 does not count the pipeline's or a view's hold on an object in the count the caller sees.
static void S13g_ReferenceCountsSeenByTheCaller(D dev, C ctx)
{
    auto tex = Tex2D(dev, 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET); CapI("a new texture has one reference", RefCount(tex.Get()));
    auto srv = SRV(dev, tex.Get()); CapI("texture references after creating a view of it", RefCount(tex.Get())); CapI("a new view has one reference", RefCount(srv.Get()));
    ctx->PSSetShaderResources(0, 1, srv.GetAddressOf()); CapI("view references while bound", RefCount(srv.Get())); ID3D11ShaderResourceView* none = nullptr; ctx->PSSetShaderResources(0, 1, &none);
    auto vb = Buf(dev, 64, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER); UINT stride = 4, off = 0; ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &off); CapI("buffer references while bound", RefCount(vb.Get()));
    D3D11_RASTERIZER_DESC rd = RSDesc(D3D11_CULL_NONE, TRUE); rd.DepthBias = 12345; auto a = RS(dev, rd); CapI("a new state object has one reference", RefCount(a.Get())); auto b = RS(dev, rd); CapI("state references after creating it twice", RefCount(a.Get()));
    ULONG before = RefCount(dev); { auto t2 = Tex2D(dev, 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE); CapI("creating a texture does not change the device's count", (long long)RefCount(dev) - (long long)before); }
}

// Objects the caller has let go of while the context still uses them, fetched back through the getters.
static void S13h_ReferenceCountsOfBoundAndReleasedObjects(D dev, C ctx)
{
    Target t = MakeTarget(dev, 16, 16); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); Viewport(ctx, 16, 16);
    auto vs = VS(dev, nullptr, "VSFull"); auto ps = PS(dev, kTexSrc, "PS2D"); auto smp = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP); auto cb = DynCB(dev, 16); Discard4(ctx, cb.Get(), 0, 0, 1, 0);
    ctx->IASetInputLayout(nullptr); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->VSSetShader(vs.Get(), nullptr, 0); ctx->PSSetShader(ps.Get(), nullptr, 0); ctx->PSSetSamplers(0, 1, smp.GetAddressOf()); ctx->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
    CapI("shader references while bound", RefCount(vs.Get())); CapI("sampler references while bound", RefCount(smp.Get())); CapI("constant buffer references while bound", RefCount(cb.Get())); CapI("target view references while bound", RefCount(t.rtv.Get()));
    const ULONG before = RefCount(dev);
    MipData m; m.Add(16, 16, 77); ID3D11Texture2D* tex = nullptr; D3D11_TEXTURE2D_DESC td = { 16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, { 1, 0 }, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0 }; HR(dev->CreateTexture2D(&td, m.Finish(), &tex));
    ID3D11ShaderResourceView* srv = nullptr; HR(dev->CreateShaderResourceView(tex, nullptr, &srv)); CapI("device references added by a texture and a view", (long long)RefCount(dev) - (long long)before);
    ctx->PSSetShaderResources(0, 1, &srv);
    CapI("Release of the texture, its view alive", tex->Release()); CapI("Release of the view, bound", srv->Release()); CapI("device references once both are released", (long long)RefCount(dev) - (long long)before);
    ctx->Flush(); ctx->Draw(3, 0); CapTex(dev, ctx, "drawn with a view and a texture the caller released", t.tex.Get());
    SetRT(ctx, t.rtv.Get()); ID3D11ShaderResourceView* got = nullptr; ctx->PSGetShaderResources(0, 1, &got); CapI("the getter still returns the view", got != nullptr); if (!got) return;
    CapI("view references after the getter", RefCount(got)); ID3D11Resource* res = nullptr; got->GetResource(&res); CapI("texture references after GetResource", RefCount(res)); CapI("device references with both held again", (long long)RefCount(dev) - (long long)before);
    Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); ctx->Draw(3, 0); res->Release(); got->Release(); ID3D11ShaderResourceView* none = nullptr; ctx->PSSetShaderResources(0, 1, &none);
    CapTex(dev, ctx, "drawn again", t.tex.Get()); CapI("device references at the end", (long long)RefCount(dev) - (long long)before);
    // a query the caller releases while it is open
    D3D11_QUERY_DESC qd = { D3D11_QUERY_OCCLUSION, 0 }; ID3D11Query* q = nullptr; HR(dev->CreateQuery(&qd, &q)); ctx->Begin(q); CapI("query references while open", RefCount(q)); ctx->Draw(3, 0); ctx->End(q); CapI("query references once ended", RefCount(q)); q->Release(); ctx->Flush();
    auto rs = RS(dev, RSDesc(D3D11_CULL_FRONT, TRUE)); ctx->RSSetState(rs.Get()); CapI("state references while bound", RefCount(rs.Get())); ctx->RSSetState(nullptr);
}

// =====================================================================================================================
// 14. deferred context
// =====================================================================================================================
static void S14_DeferredContext(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 64); ComPtr<ID3D11DeviceContext> dc; HR(dev->CreateDeferredContext(0, &dc)); CapI("deferred context type", dc->GetType());
    ColorPipe p(dev); auto cb = DynCB(dev, 16); auto ps = PS(dev, kCbSrc, "PSCb"); auto vsFull = VS(dev, nullptr, "VSFull");
    C d = dc.Get(); Clear(d, t.rtv.Get(), 0, 0, 0.5f, 1); SetRT(d, t.rtv.Get()); Viewport(d, 64, 64); p.Bind(d); ColorPipe::DrawQuad(dev, d, -0.8f, -0.8f, 0.2f, 0.8f, 0, 1, 0, 0);
    d->IASetInputLayout(nullptr); d->VSSetShader(vsFull.Get(), nullptr, 0); d->PSSetShader(ps.Get(), nullptr, 0); d->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
    Discard4(d, cb.Get(), 0, 1, 0, 1); Viewport(d, 16, 16, 0, 1, 40, 8); d->Draw(3, 0); Discard4(d, cb.Get(), 1, 1, 0, 1); Viewport(d, 16, 16, 0, 1, 40, 40); d->Draw(3, 0);
    ComPtr<ID3D11CommandList> list; HR(d->FinishCommandList(FALSE, &list));
    Clear(ctx, t.rtv.Get(), 1, 1, 1, 1);   // recorded on the immediate context before the list runs: the list's clear comes after
    ctx->ExecuteCommandList(list.Get(), FALSE);
    CapTex(dev, ctx, "drawn by the command list", t.tex.Get());
    // a second list from the same context, executed twice in a row is not done here: a list is executed once
    Clear(d, t.rtv.Get(), 0.5f, 0, 0, 1); ComPtr<ID3D11CommandList> list2; HR(d->FinishCommandList(FALSE, &list2)); ctx->ExecuteCommandList(list2.Get(), TRUE);
    CapTex(dev, ctx, "second list", t.tex.Get());
}

// =====================================================================================================================
// 15. odd viewports, many draws, churn, lifetimes
// =====================================================================================================================
static void S15a_ViewportDepthRangeZero(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 64); DepthT d = MakeDepth(dev, 64, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 0);
    SetRT(ctx, t.rtv.Get(), d.dsv.Get()); ColorPipe p(dev); p.Bind(ctx);
    Viewport(ctx, 32, 32, 0, 0); ColorPipe::DrawQuad(dev, ctx, -1, -1, 1, 1, 0.7f, 1, 0, 0);                    // MinDepth = MaxDepth = 0: depth 0 is written
    Viewport(ctx, 32, 32, 0, 0); ColorPipe::DrawQuad(dev, ctx, -0.5f, -0.5f, 0.5f, 0.5f, 0.1f, 0, 1, 0);        // also depth 0: LESS fails
    Viewport(ctx, 32, 32, 1, 1, 32, 0); ColorPipe::DrawQuad(dev, ctx, -1, -1, 1, 1, 0.2f, 0, 0, 1);             // MinDepth = MaxDepth = 1: LESS against 1 fails
    Viewport(ctx, 32, 32, 0.5f, 0.6f, 0, 32); ColorPipe::DrawQuad(dev, ctx, -1, -1, 1, 1, 0.5f, 1, 1, 0);       // 0.55
    Viewport(ctx, 20.5f, 20.25f, 0, 1, 36.5f, 38.75f); ColorPipe::DrawQuad(dev, ctx, -1, -1, 1, 1, 0.5f, 0, 1, 1);   // fractional origin and size
    SetRT(ctx, nullptr); CapTex(dev, ctx, "colour", t.tex.Get()); CapDepth(dev, ctx, "depth", d.srv.Get(), 64, 64);
}
static const char* kManySrc = R"(
cbuffer K : register(b0) { float4 col; } Texture2D t2 : register(t0); SamplerState s0 : register(s0);
float4 PSManyTex(VO i) : SV_Target { return t2.SampleLevel(s0, i.uv * 2, 0) * col; }
float4 PSManyFlat(VO i) : SV_Target { return col; }
)";
static void S15b_ManySmallDrawsWithStateChanges(D dev, C ctx)
{
    Target t = MakeTarget(dev, 320, 256); DepthT d = MakeDepth(dev, 320, 256); Clear(ctx, t.rtv.Get(), 0.1f, 0.1f, 0.1f, 1); ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 0); SetRT(ctx, t.rtv.Get(), d.dsv.Get());
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->VSSetShader(VS(dev, nullptr, "VSFull").Get(), nullptr, 0); auto psTex = PS(dev, kManySrc, "PSManyTex"), psFlat = PS(dev, kManySrc, "PSManyFlat");
    D3D11_BLEND_DESC alpha = BlendDesc(); alpha.RenderTarget[0].BlendEnable = TRUE; alpha.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA; alpha.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA; D3D11_BLEND_DESC add = BlendDesc(); add.RenderTarget[0].BlendEnable = TRUE; add.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
    ComPtr<ID3D11BlendState> blend[3] = { nullptr, BS(dev, alpha), BS(dev, add) }; ComPtr<ID3D11RasterizerState> raster[2] = { RS(dev, RSDesc(D3D11_CULL_NONE)), RS(dev, RSDesc(D3D11_CULL_BACK)) };
    ComPtr<ID3D11DepthStencilState> depth[2] = { DS(dev, DSDesc(TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_LESS_EQUAL)), DS(dev, DSDesc(TRUE, D3D11_DEPTH_WRITE_MASK_ZERO, D3D11_COMPARISON_ALWAYS)) };
    ComPtr<ID3D11SamplerState> samp[3] = { Samp(dev, D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_WRAP), Samp(dev, D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_CLAMP), Samp(dev, D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_MIRROR) };
    ComPtr<ID3D11ShaderResourceView> srv[4]; for (int i = 0; i < 4; ++i) { MipData m; Chain(m, 8, 8, 1, 1, 200 + i * 7); srv[i] = SRV(dev, Tex2D(dev, 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 1, 1, m.Finish()).Get()); }
    ComPtr<ID3D11Buffer> cb = DynCB(dev, 16); ctx->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
    for (int pass = 0; pass < 2; ++pass) for (int i = 0; i < 320; ++i) {
        int k = i + pass * 3;
        ctx->OMSetBlendState(blend[k % 3].Get(), nullptr, 0xffffffffu); ctx->RSSetState(raster[k % 2].Get()); ctx->OMSetDepthStencilState(depth[(k / 2) % 2].Get(), 0);
        ctx->PSSetShader(k % 5 == 0 ? psFlat.Get() : psTex.Get(), nullptr, 0); ctx->PSSetShaderResources(0, 1, srv[k % 4].GetAddressOf()); ctx->PSSetSamplers(0, 1, samp[k % 3].GetAddressOf());
        Discard4(ctx, cb.Get(), 0.3f + (i % 7) * 0.1f, 0.2f + (i % 5) * 0.15f, 0.25f + (pass ? 0.5f : 0.0f), pass ? 0.5f : 1.0f);
        Viewport(ctx, 16, 16, 0, 1, (float)(i % 20) * 16, (float)(i / 20) * 16); ctx->Draw(3, 0);
    }
    SetRT(ctx, nullptr); CapTex(dev, ctx, "640 draws", t.tex.Get(), 1);
}
static SIZE_T PrivateBytes() { PROCESS_MEMORY_COUNTERS_EX pm = {}; pm.cb = sizeof pm; K32GetProcessMemoryInfo(GetCurrentProcess(), (PROCESS_MEMORY_COUNTERS*)&pm, sizeof pm); return pm.PrivateUsage; }
static void NoteN11Memory(D dev, const char* when)
{
    if (n11::DeviceCom* n = AsN11(dev)) Note("n11 %s: upload pool %.1f MB in %zu pages, %zu retired chunks waiting, graveyard %zu objects, %zu spare allocators, fence %llu (completed, as n11 last saw it: %llu)",
        when, n->core.upload.bytes / 1048576.0, n->core.upload.pages.size(), n->core.upload.retired.size(), n->core.graveyard.size(), n->immediate->spares.size(), n->core.fenceValue, (UINT64)n->core.completed);
}
// One frame of create / use / release. present: null (the frame ends with Flush) or a swap chain (it ends with Present).
static void ChurnFrame(D dev, C ctx, ID3D11RenderTargetView* target, int frame, ColorPipe& p, ID3D11VertexShader* vs, ID3D11PixelShader* ps, ID3D11SamplerState* point)
{
        SetRT(ctx, target);
        { // a textured cell from a texture, a view and a constant buffer that live for this frame only
            MipData m; Chain(m, 16, 16, 3, 1, frame); auto tex = Tex2D(dev, 16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 3, 1, m.Finish()); auto srv = SRV(dev, tex.Get()); auto cb = DynCB(dev, 16);
            Discard4(ctx, cb.Get(), 1, 1, 1, 1); ctx->IASetInputLayout(nullptr); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->VSSetShader(vs, nullptr, 0); ctx->PSSetShader(ps, nullptr, 0);
            ctx->PSSetConstantBuffers(0, 1, cb.GetAddressOf()); ctx->PSSetShaderResources(0, 1, srv.GetAddressOf()); ctx->PSSetSamplers(0, 1, &point);
            Viewport(ctx, 8, 8, 0, 1, (float)(frame % 32) * 8, (float)((frame / 32) % 8) * 8); ctx->Draw(3, 0);
            ID3D11ShaderResourceView* none = nullptr; ctx->PSSetShaderResources(0, 1, &none); ID3D11Buffer* noCb = nullptr; ctx->PSSetConstantBuffers(0, 1, &noCb);
        }
        { // a quad from a dynamic vertex buffer and an index buffer that live for this frame only
            auto vb = Buf(dev, 4 * sizeof(V), D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE); const uint16_t idx[6] = { 0, 1, 2, 2, 1, 3 }; auto ib = Buf(dev, sizeof idx, D3D11_USAGE_DEFAULT, D3D11_BIND_INDEX_BUFFER, 0, idx);
            float c = (frame % 16) / 15.0f; V q[4] = { { -1, 1, 0, c, 1 - c, 0.5f, 1 }, { 1, 1, 0, c, 1 - c, 0.5f, 1 }, { -1, -1, 0, c, 1 - c, 0.5f, 1 }, { 1, -1, 0, c, 1 - c, 0.5f, 1 } }; Discard(ctx, vb.Get(), q, sizeof q);
            p.Bind(ctx); UINT stride = sizeof(V), off = 0; ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &off); ctx->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
            Viewport(ctx, 8, 8, 0, 1, (float)(frame % 32) * 8, 64 + (float)((frame / 32) % 8) * 8); ctx->DrawIndexed(6, 0, 0);
            ID3D11Buffer* none = nullptr; ctx->IASetVertexBuffers(0, 1, &none, &stride, &off); ctx->IASetIndexBuffer(nullptr, DXGI_FORMAT_R16_UINT, 0);
        }
        if (frame % 10 == 0) { Target tmp = MakeTarget(dev, 32, 32); DepthT d = MakeDepth(dev, 32, 32); Clear(ctx, tmp.rtv.Get(), 1, 0, 0, 1); ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH, 1, 0);
                               auto st = Tex2D(dev, 32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 1, 1, nullptr, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ); ctx->CopyResource(st.Get(), tmp.tex.Get()); ctx->Flush(); }   // flushed while alive
}
static void S15c_Churn2000Frames(D dev, C ctx)
{
    Target t = MakeTarget(dev, 256, 128); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1);
    auto vs = VS(dev, nullptr, "VSFull"); auto ps = PS(dev, kManySrc, "PSManyTex"); auto point = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_WRAP); ColorPipe p(dev);
    SIZE_T before = PrivateBytes();
    for (int frame = 0; frame < 2000; ++frame) {
        ChurnFrame(dev, ctx, t.rtv.Get(), frame, p, vs.Get(), ps.Get(), point.Get());
        ctx->Flush();
        if (frame == 999) CapTex(dev, ctx, "after 1000 frames", t.tex.Get());
    }
    CapTex(dev, ctx, "after 2000 frames", t.tex.Get());
    Note("process private bytes grew by %.1f MB over the 2000 frames (each ended by Flush, no Present)", ((double)PrivateBytes() - (double)before) / 1048576.0);
    NoteN11Memory(dev, "after the 2000 frames");
}
// Objects used by commands that have not been flushed yet are released: the commands must still run.
static void S15d_ReleaseBeforeFlush(D dev, C ctx)
{
    ctx->Flush();
    auto st = Tex2D(dev, 32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 1, 1, nullptr, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ);
    { Target tmp = MakeTarget(dev, 32, 32); Clear(ctx, tmp.rtv.Get(), 0.25f, 1, 0.5f, 1); ctx->CopyResource(st.Get(), tmp.tex.Get()); }   // the target and its views die here, before any flush
    { Groom g; ctx->Flush(); CapI("memory blocks allocated after the release and damaged by the flush (render target)", g.Damaged()); }
    D3D11_MAPPED_SUBRESOURCE m = {}; HR(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m)); CapBytes("copy of a render target released before the flush (first row)", m.pData, 128); ctx->Unmap(st.Get(), 0);
    Target t = MakeTarget(dev, 32, 32); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get());
    { MipData md; md.Add(16, 16, 5); auto tex = Tex2D(dev, 16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE); ctx->UpdateSubresource(tex.Get(), 0, nullptr, md.levels[0].data(), md.pitch[0], 0); auto srv = SRV(dev, tex.Get());
      auto point = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP); ctx->PSSetSamplers(0, 1, point.GetAddressOf()); ctx->PSSetShaderResources(0, 1, srv.GetAddressOf()); TexDraw td(dev, ctx); td.Draw("PS2D", 0, 0, 0, 0, 32, 32);
      ID3D11ShaderResourceView* none = nullptr; ctx->PSSetShaderResources(0, 1, &none); ID3D11Buffer* noCb = nullptr; ctx->PSSetConstantBuffers(0, 1, &noCb); }   // texture, view and constant buffer die here
    { Groom g; ctx->Flush(); CapI("memory blocks allocated after the release and damaged by the flush (texture, view, constant buffer)", g.Damaged()); }
    CapTex(dev, ctx, "drawn from a texture released before the flush", t.tex.Get());
}
static void S15e_StagingReleasedBeforeFlush(D dev, C ctx)
{
    ctx->Flush(); Target t = MakeTarget(dev, 32, 32); Clear(ctx, t.rtv.Get(), 0.5f, 0.25f, 1, 1);
    for (int i = 0; i < 64; ++i) { auto st = Tex2D(dev, 32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 1, 1, nullptr, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ); ctx->CopyResource(st.Get(), t.tex.Get());
                                   auto sb = Buf(dev, 256, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ); auto src = Buf(dev, 256, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER); ctx->CopyResource(sb.Get(), src.Get()); }   // copy destinations die unflushed
    std::vector<std::vector<int>> churn; for (int i = 0; i < 64; ++i) churn.emplace_back(200, i);   // reuse the freed memory
    { Groom g; ctx->Flush(); CapI("memory blocks allocated after the release and damaged by the flush (staging destinations)", g.Damaged()); }
    CapTex(dev, ctx, "the source is intact", t.tex.Get()); CapI("heap still valid", HeapValidate(GetProcessHeap(), 0, nullptr) != 0);
}

// =====================================================================================================================
// 16. a second thread creates textures while the main thread draws
// =====================================================================================================================
struct ThreadShared { D dev; enum { N = 48 }; ID3D11ShaderResourceView* srv[N] = {}; std::atomic<bool> done{ false }; std::atomic<int> failed{ 0 }; };
static void S16_SecondThreadCreatesTextures(D dev, C ctx)
{
    ThreadShared* sh = new ThreadShared; sh->dev = dev;   // on the heap: the thread may outlive a crash of this function
    std::thread th([sh] {
        for (int i = 0; i < ThreadShared::N; ++i) {
            MipData m; Chain(m, 32, 32, 6, 1, 300 + i * 3); D3D11_TEXTURE2D_DESC d = {}; d.Width = d.Height = 32; d.MipLevels = 6; d.ArraySize = 1; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.SampleDesc.Count = 1; d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            ID3D11Texture2D* tex = nullptr; if (FAILED(sh->dev->CreateTexture2D(&d, m.Finish(), &tex)) || !tex) { ++sh->failed; continue; }
            if (FAILED(sh->dev->CreateShaderResourceView(tex, nullptr, &sh->srv[i]))) ++sh->failed; tex->Release(); Sleep(1);
        }
        sh->done = true; });
    Target t = MakeTarget(dev, 64, 64); ColorPipe p(dev); int frames = 0; auto vb = Buf(dev, 6 * sizeof(V), D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE);
    while (!sh->done) {
        Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); Viewport(ctx, 64, 64); p.Bind(ctx); std::vector<V> q; Quad(q, -0.5f, -0.5f, 0.5f, 0.5f, 0, 1, 0, 0); Discard(ctx, vb.Get(), q.data(), q.size() * sizeof(V));
        UINT stride = sizeof(V), off = 0; ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &off); ctx->Draw(6, 0); MipData m; m.Add(8, 8, frames); auto own = Tex2D(dev, 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 1, 1, m.Finish()); ctx->Flush(); ++frames;
    }
    th.join(); int failed = sh->failed; if (failed) { delete sh; Fail("%d texture or view creations failed on the second thread", failed); }
    Target out = MakeTarget(dev, 128, 96); Clear(ctx, out.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, out.rtv.Get()); auto point = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP); ctx->PSSetSamplers(0, 1, point.GetAddressOf()); TexDraw td(dev, ctx);
    for (int i = 0; i < ThreadShared::N; ++i) { ctx->PSSetShaderResources(0, 1, &sh->srv[i]); td.Draw("PS2D", (float)(i % 3), 0, (float)(i % 8) * 16, (float)(i / 8) * 16, 16, 16); }
    ID3D11ShaderResourceView* none = nullptr; ctx->PSSetShaderResources(0, 1, &none); for (auto* s : sh->srv) if (s) s->Release(); delete sh;
    CapTex(dev, ctx, "48 textures made on another thread", out.tex.Get()); CapTex(dev, ctx, "the main thread's last frame", t.tex.Get());
}

// =====================================================================================================================
// 17. swap chain: GetBuffer(0), render, Present, several frames (the harness creates the device with a window)
// =====================================================================================================================
static thread_local IDXGISwapChain* t_swap = nullptr;
static const char* kSwapSrc = R"(
RWTexture2D<float4> o0 : register(u0);
[numthreads(8, 8, 1)] void CSMark(uint3 id : SV_DispatchThreadID) { o0[id.xy + uint2(8, 8)] = float4(1, 0.5, 0.25, 1); }
)";
static void S17_SwapChainFrames(D dev, C ctx)
{
    IDXGISwapChain* sc = t_swap; if (!sc) Fail("no swap chain");
    DXGI_SWAP_CHAIN_DESC sd = {}; HR(sc->GetDesc(&sd)); CapI("swap chain width", sd.BufferDesc.Width); CapI("swap chain height", sd.BufferDesc.Height); CapI("swap chain format", sd.BufferDesc.Format); CapI("windowed", sd.Windowed);
    ColorPipe p(dev); auto vb = Buf(dev, 3 * sizeof(V), D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE); Target copy = MakeTarget(dev, 64, 64);
    for (int frame = 0; frame < 5; ++frame) {
        ComPtr<ID3D11Texture2D> bb; HR(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)bb.GetAddressOf())); D3D11_TEXTURE2D_DESC bd; bb->GetDesc(&bd);
        if (frame == 0) { CapI("back buffer width", bd.Width); CapI("back buffer height", bd.Height); CapI("back buffer format", bd.Format); CapI("back buffer is a render target", (bd.BindFlags & D3D11_BIND_RENDER_TARGET) != 0); CapI("back buffer is a shader resource", (bd.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0); }
        auto rtv = RTV(dev, bb.Get()); Clear(ctx, rtv.Get(), 0.1f * frame, 0.2f, 0.3f, 1); SetRT(ctx, rtv.Get()); Viewport(ctx, (float)bd.Width, (float)bd.Height); p.Bind(ctx);
        float s = 0.3f + frame * 0.15f; V tri[3] = { { -s, s, 0, 1, 0, 0, 1 }, { s, s, 0, 0, 1, 0, 1 }, { -s, -s, 0, 0, 0, 1, 1 } }; Discard(ctx, vb.Get(), tri, sizeof tri);
        UINT stride = sizeof(V), off = 0; ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &off); ctx->Draw(3, 0);
        if (frame == 3) {   // the game reads the back buffer as a shader resource and writes it through an unordered-access view
            SetRT(ctx, nullptr); auto uav = UAV(dev, bb.Get()); ctx->CSSetShader(CS(dev, kSwapSrc, "CSMark").Get(), nullptr, 0); ctx->CSSetUnorderedAccessViews(0, 1, uav.GetAddressOf(), nullptr); ctx->Dispatch(2, 2, 1);
            ID3D11UnorderedAccessView* none = nullptr; ctx->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
            auto srv = SRV(dev, bb.Get()); auto lin = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_CLAMP); SetRT(ctx, copy.rtv.Get()); ctx->PSSetSamplers(0, 1, lin.GetAddressOf()); ctx->PSSetShaderResources(0, 1, srv.GetAddressOf());
            TexDraw td(dev, ctx); td.Draw("PS2D", 0, 0, 0, 0, 64, 64); ID3D11ShaderResourceView* noSrv = nullptr; ctx->PSSetShaderResources(0, 1, &noSrv); SetRT(ctx, nullptr); CapTex(dev, ctx, "the back buffer sampled into another target", copy.tex.Get(), 2);
        }
        CapTex(dev, ctx, Fmt("frame %d before Present", frame), bb.Get(), 1);
        SetRT(ctx, nullptr); HRESULT hr = sc->Present(0, 0); CapI(Fmt("frame %d Present succeeds", frame), SUCCEEDED(hr));
        MSG msg; while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageA(&msg);
    }
    ComPtr<ID3D11Texture2D> a, b; sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)a.GetAddressOf()); sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)b.GetAddressOf()); CapI("GetBuffer(0) twice is the same texture", a.Get() == b.Get());
}
// The churn of S15c, but each frame goes to the back buffer and ends with Present, as in the game.
static void S17b_SwapChainChurn600Frames(D dev, C ctx)
{
    IDXGISwapChain* sc = t_swap; if (!sc) Fail("no swap chain");
    auto vs = VS(dev, nullptr, "VSFull"); auto ps = PS(dev, kManySrc, "PSManyTex"); auto point = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_WRAP); ColorPipe p(dev);
    ComPtr<ID3D11Texture2D> bb; HR(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)bb.GetAddressOf())); auto rtv = RTV(dev, bb.Get());
    SIZE_T before = 0; int presentFailed = 0;
    for (int frame = 0; frame < 600; ++frame) {
        if (frame == 100) before = PrivateBytes();   // after the warm-up
        Clear(ctx, rtv.Get(), 0, 0, 0.25f, 1);
        for (int k = 0; k < 4; ++k) ChurnFrame(dev, ctx, rtv.Get(), frame + k * 37, p, vs.Get(), ps.Get(), point.Get());
        if (frame == 599) CapTex(dev, ctx, "frame 599 before Present", bb.Get(), 1);
        SetRT(ctx, nullptr); if (FAILED(sc->Present(0, 0))) ++presentFailed;
        MSG msg; while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageA(&msg);
    }
    CapI("Present calls that failed", presentFailed);
    Note("process private bytes grew by %.1f MB over frames 100..599 (each ended by Present)", ((double)PrivateBytes() - (double)before) / 1048576.0);
    NoteN11Memory(dev, "after the 600 presented frames");
}
// ResizeBuffers as the game calls it, then a different size; the back buffer must be recreated and usable.
static void S17c_ResizeBuffers(D dev, C ctx)
{
    IDXGISwapChain* sc = t_swap; if (!sc) Fail("no swap chain");
    ColorPipe p(dev); auto vb = Buf(dev, 3 * sizeof(V), D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE);
    for (int step = 0; step < 3; ++step) {
        { ComPtr<ID3D11Texture2D> bb; HR(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)bb.GetAddressOf())); D3D11_TEXTURE2D_DESC bd; bb->GetDesc(&bd); CapI(Fmt("step %d back buffer width", step), bd.Width); CapI(Fmt("step %d back buffer height", step), bd.Height); CapI(Fmt("step %d back buffer format", step), bd.Format);
          auto rtv = RTV(dev, bb.Get()); Clear(ctx, rtv.Get(), 0.2f, 0.1f * step, 0.3f, 1); SetRT(ctx, rtv.Get()); Viewport(ctx, (float)bd.Width, (float)bd.Height); p.Bind(ctx);
          V tri[3] = { { -0.5f, 0.5f, 0, 1, 0, 0, 1 }, { 0.5f, 0.5f, 0, 0, 1, 0, 1 }, { -0.5f, -0.5f, 0, 0, 0, 1, 1 } }; Discard(ctx, vb.Get(), tri, sizeof tri); UINT stride = sizeof(V), off = 0; ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &off); ctx->Draw(3, 0);
          CapTex(dev, ctx, Fmt("step %d before Present", step), bb.Get(), 1); SetRT(ctx, nullptr); CapI(Fmt("step %d Present succeeds", step), SUCCEEDED(sc->Present(0, 0))); }
        if (step == 2) break;
        ctx->ClearState(); ctx->Flush();   // every reference to the back buffer is gone
        HRESULT hr = step == 0 ? sc->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH) : sc->ResizeBuffers(2, 400, 300, DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH);
        CapI(Fmt("step %d ResizeBuffers result", step), (long long)(unsigned)hr);
    }
    DXGI_SWAP_CHAIN_DESC sd = {}; HR(sc->GetDesc(&sd)); CapI("width after the resizes", sd.BufferDesc.Width); CapI("height after the resizes", sd.BufferDesc.Height);
}

// =====================================================================================================================
// 18. more of the pipeline: geometry shaders, 1D textures, deferred contexts, slices and faces as targets, multisampling,
//     stencil operations beside a sampled depth buffer
// =====================================================================================================================
static ComPtr<ID3D11GeometryShader> GS(D dev, const char* src, const char* entry) { ID3DBlob* b = Compile(src, entry, "gs_5_0"); ComPtr<ID3D11GeometryShader> s; HR(dev->CreateGeometryShader(b->GetBufferPointer(), b->GetBufferSize(), nullptr, &s)); return s; }
static ComPtr<ID3D11Texture1D> Tex1D(D dev, UINT w, DXGI_FORMAT f, UINT bind, UINT mips = 1, UINT arr = 1, const D3D11_SUBRESOURCE_DATA* init = nullptr, D3D11_USAGE usage = D3D11_USAGE_DEFAULT, UINT cpu = 0)
{ D3D11_TEXTURE1D_DESC d = { w, mips, arr, f, usage, bind, cpu, 0 }; ComPtr<ID3D11Texture1D> t; HR(dev->CreateTexture1D(&d, init, &t)); return t; }
static ComPtr<ID3D11Texture3D> Tex3D(D dev, UINT w, UINT h, UINT dp, DXGI_FORMAT f, UINT bind, UINT mips = 1, const D3D11_SUBRESOURCE_DATA* init = nullptr, D3D11_USAGE usage = D3D11_USAGE_DEFAULT, UINT cpu = 0)
{ D3D11_TEXTURE3D_DESC d = { w, h, dp, mips, f, usage, bind, cpu, 0 }; ComPtr<ID3D11Texture3D> t; HR(dev->CreateTexture3D(&d, init, &t)); return t; }
// A buffer's bytes, through a staging copy.
static std::vector<unsigned char> ReadBuf(D dev, C ctx, ID3D11Buffer* b)
{
    D3D11_BUFFER_DESC d; b->GetDesc(&d); const bool structured = (d.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) != 0;
    ComPtr<ID3D11Buffer> st = Buf(dev, d.ByteWidth, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, nullptr, structured ? D3D11_RESOURCE_MISC_BUFFER_STRUCTURED : 0, structured ? d.StructureByteStride : 0);
    ctx->CopyResource(st.Get(), b); D3D11_MAPPED_SUBRESOURCE m = {}; HR(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m));
    std::vector<unsigned char> out((const unsigned char*)m.pData, (const unsigned char*)m.pData + d.ByteWidth); ctx->Unmap(st.Get(), 0); return out;
}
static void CapBuf(D dev, C ctx, const std::string& name, ID3D11Buffer* b) { std::vector<unsigned char> v = ReadBuf(dev, ctx, b); CapBytes(name, v.data(), v.size()); }
// The bytes of one subresource of any texture, rows without their padding, through a staging copy. rowBytes: the bytes
// of a row (a row of blocks for a block-compressed format); rows: how many; slices: depth slices of a 3D texture.
static void CapRaw(D dev, C ctx, const std::string& name, ID3D11Resource* tex, UINT sub, UINT rowBytes, UINT rows, UINT slices = 1)
{
    D3D11_RESOURCE_DIMENSION dim; tex->GetType(&dim); ComPtr<ID3D11Resource> st;
    if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE1D) { D3D11_TEXTURE1D_DESC d; static_cast<ID3D11Texture1D*>(tex)->GetDesc(&d); d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0; ComPtr<ID3D11Texture1D> t; HR(dev->CreateTexture1D(&d, nullptr, &t)); st = t; }
    else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE2D) { D3D11_TEXTURE2D_DESC d; static_cast<ID3D11Texture2D*>(tex)->GetDesc(&d); d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0; ComPtr<ID3D11Texture2D> t; HR(dev->CreateTexture2D(&d, nullptr, &t)); st = t; }
    else if (dim == D3D11_RESOURCE_DIMENSION_TEXTURE3D) { D3D11_TEXTURE3D_DESC d; static_cast<ID3D11Texture3D*>(tex)->GetDesc(&d); d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0; ComPtr<ID3D11Texture3D> t; HR(dev->CreateTexture3D(&d, nullptr, &t)); st = t; }
    else Fail("CapRaw '%s': not a texture", name.c_str());
    ctx->CopyResource(st.Get(), tex); D3D11_MAPPED_SUBRESOURCE m = {}; HR(ctx->Map(st.Get(), sub, D3D11_MAP_READ, 0, &m));
    std::vector<unsigned char> out; for (UINT z = 0; z < slices; ++z) for (UINT r = 0; r < rows; ++r) { const unsigned char* p = (const unsigned char*)m.pData + (size_t)z * m.DepthPitch + (size_t)r * m.RowPitch; out.insert(out.end(), p, p + rowBytes); }
    ctx->Unmap(st.Get(), sub); CapBytes(name, out.data(), out.size());
}
static bool VsSet(C c) { ID3D11VertexShader* v = nullptr; c->VSGetShader(&v, nullptr, nullptr); bool set = v != nullptr; if (v) v->Release(); return set; }
static bool TargetSet(C c) { ID3D11RenderTargetView* v = nullptr; c->OMGetRenderTargets(1, &v, nullptr); bool set = v != nullptr; if (v) v->Release(); return set; }

static const char* kGsSrc = R"(
cbuffer G : register(b0) { float4 gp; }   // xy: half the size of a quad, z: weight of the vertex colour, w: weight of the texel
Texture2D tG : register(t0);
struct GI { float4 pos : SV_Position; float4 col : COLOR0; };
GI VSPoint(float3 pos : POSITION, float4 col : COLOR0) { GI o; o.pos = float4(pos, 1); o.col = col; return o; }
[maxvertexcount(4)] void GSQuad(point GI i[1], uint prim : SV_PrimitiveID, inout TriangleStream<VC> s)
{
    float4 tint = tG.Load(int3(prim & 3, 0, 0));
    for (int k = 0; k < 4; ++k) { VC o; float2 c = float2((k & 1) ? 1 : -1, (k & 2) ? -1 : 1); o.pos = i[0].pos + float4(c * gp.xy, 0, 0); o.col = i[0].col * gp.z + tint * gp.w; s.Append(o); }
}
)";
static void S18a_GeometryShaderPointsToQuads(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); Viewport(ctx, 64, 64);
    const uint32_t texels[4] = { 0xff0000ff, 0xff00ff00, 0xffff0000, 0xffffffff }; D3D11_SUBRESOURCE_DATA ti = { texels, 16, 16 }; auto tex = Tex2D(dev, 4, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 1, 1, &ti); auto srv = SRV(dev, tex.Get());
    auto gs = GS(dev, kGsSrc, "GSQuad"); auto cb = DynCB(dev, 16);
    ctx->IASetInputLayout(Layout(dev, kColorLayout, 2, kGsSrc, "VSPoint").Get()); ctx->VSSetShader(VS(dev, kGsSrc, "VSPoint").Get(), nullptr, 0); ctx->GSSetShader(gs.Get(), nullptr, 0); ctx->PSSetShader(PS(dev, nullptr, "PSColor").Get(), nullptr, 0);
    ctx->GSSetConstantBuffers(0, 1, cb.GetAddressOf()); ctx->GSSetShaderResources(0, 1, srv.GetAddressOf()); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
    const V pts[5] = { { -0.6f, 0.6f, 0, 1, 0, 0, 1 }, { 0.5f, 0.5f, 0, 0, 1, 0, 1 }, { -0.5f, -0.5f, 0, 0, 0, 1, 1 }, { 0.6f, -0.6f, 0, 1, 1, 0, 1 }, { 0, 0, 0, 1, 1, 1, 1 } }; const std::vector<V> v(pts, pts + 5);
    Discard4(ctx, cb.Get(), 0.25f, 0.125f, 1, 0); ColorPipe::Draw(dev, ctx, v); CapTex(dev, ctx, "five points as quads", t.tex.Get(), 1);
    Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); Discard4(ctx, cb.Get(), 0.125f, 0.25f, 0.5f, 0.5f); ColorPipe::Draw(dev, ctx, v); CapTex(dev, ctx, "tinted by the texture the geometry shader reads", t.tex.Get(), 1);
    ID3D11GeometryShader* got = nullptr; ctx->GSGetShader(&got, nullptr, nullptr); CapI("GSGetShader returns the shader", got == gs.Get()); if (got) got->Release();
    ctx->GSSetShader(nullptr, nullptr, 0); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); ColorPipe::Draw(dev, ctx, v); CapTex(dev, ctx, "the geometry shader off again: points", t.tex.Get());
}

static const char* k1DSrc = R"(
cbuffer P : register(b0) { float4 prm; } Texture1D t1 : register(t0); Texture1DArray t1a : register(t1); SamplerState s0 : register(s0);
float4 PS1D(VO i) : SV_Target { return t1.SampleLevel(s0, i.uv.x, prm.x); }
float4 PS1DArr(VO i) : SV_Target { return t1a.SampleLevel(s0, float2(i.uv.x, prm.y), prm.x); }
)";
static void S18b_Texture1DTargetAndViews(D dev, C ctx)
{
    const DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM;
    auto tex = Tex1D(dev, 64, f, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 3); auto rtv = RTV(dev, tex.Get()); auto srv = SRV(dev, tex.Get());
    D3D11_RENDER_TARGET_VIEW_DESC rd; rtv->GetDesc(&rd); CapI("default RTV dimension", rd.ViewDimension); CapI("default RTV format", rd.Format); CapI("default RTV mip", rd.Texture1D.MipSlice);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd; srv->GetDesc(&sd); CapI("default SRV dimension", sd.ViewDimension); CapI("default SRV format", sd.Format); CapI("default SRV MipLevels", sd.Texture1D.MipLevels);
    D3D11_TEXTURE1D_DESC td; tex->GetDesc(&td); CapI("width", td.Width); CapI("mips", td.MipLevels); D3D11_RESOURCE_DIMENSION dim; tex->GetType(&dim); CapI("GetType", dim);
    ColorPipe p(dev); p.Bind(ctx);
    Clear(ctx, rtv.Get(), 0.25f, 0.5f, 0.75f, 1); SetRT(ctx, rtv.Get()); Viewport(ctx, 64, 1); ColorPipe::DrawQuad(dev, ctx, -0.5f, -1, 0.25f, 1, 0, 1, 0, 0);   // texels 16..39
    D3D11_RENDER_TARGET_VIEW_DESC m1 = {}; m1.Format = f; m1.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE1D; m1.Texture1D.MipSlice = 1; auto rtv1 = RTV(dev, tex.Get(), &m1);
    Clear(ctx, rtv1.Get(), 0, 1, 0, 1); SetRT(ctx, rtv1.Get()); Viewport(ctx, 32, 1); ColorPipe::DrawQuad(dev, ctx, -1, -1, 0, 1, 0, 0, 0, 1); SetRT(ctx, nullptr);
    // level 2 by UpdateSubresource, a box of level 0 by UpdateSubresource, another box copied from a second 1D texture
    uint32_t row[16]; for (UINT i = 0; i < 16; ++i) row[i] = Px(i, 0, 5); ctx->UpdateSubresource(tex.Get(), 2, nullptr, row, 64, 64);
    uint32_t part[8]; for (UINT i = 0; i < 8; ++i) part[i] = Px(i, 0, 9); D3D11_BOX ub = { 44, 0, 0, 52, 1, 1 }; ctx->UpdateSubresource(tex.Get(), 0, &ub, part, 32, 32);
    uint32_t other[64]; for (UINT i = 0; i < 64; ++i) other[i] = Px(i, 3, 21); D3D11_SUBRESOURCE_DATA oi = { other, 256, 256 }; auto src = Tex1D(dev, 64, f, D3D11_BIND_SHADER_RESOURCE, 1, 1, &oi);
    D3D11_BOX cb = { 10, 0, 0, 18, 1, 1 }; ctx->CopySubresourceRegion(tex.Get(), 0, 56, 0, 0, src.Get(), 0, &cb);
    for (UINT mip = 0; mip < 3; ++mip) CapRaw(dev, ctx, Fmt("level %u read back", mip), tex.Get(), mip, (64u >> mip) * 4, 1);
    // sampled by a pixel shader
    Target t = MakeTarget(dev, 64, 12); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); auto point = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP); auto prm = DynCB(dev, 16);
    ctx->IASetInputLayout(nullptr); ctx->VSSetShader(VS(dev, nullptr, "VSFull").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, k1DSrc, "PS1D").Get(), nullptr, 0); ctx->PSSetSamplers(0, 1, point.GetAddressOf()); ctx->PSSetConstantBuffers(0, 1, prm.GetAddressOf()); ctx->PSSetShaderResources(0, 1, srv.GetAddressOf());
    for (UINT mip = 0; mip < 3; ++mip) { Discard4(ctx, prm.Get(), (float)mip); Viewport(ctx, 64, 4, 0, 1, 0, (float)mip * 4); ctx->Draw(3, 0); }
    CapTex(dev, ctx, "three levels sampled", t.tex.Get());
    // an array of two: default views, a view of one slice as the target
    auto arr = Tex1D(dev, 16, f, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 1, 2); auto asrv = SRV(dev, arr.Get()); auto artv = RTV(dev, arr.Get());
    asrv->GetDesc(&sd); CapI("array: default SRV dimension", sd.ViewDimension); CapI("array: default SRV ArraySize", sd.Texture1DArray.ArraySize); artv->GetDesc(&rd); CapI("array: default RTV dimension", rd.ViewDimension); CapI("array: default RTV ArraySize", rd.Texture1DArray.ArraySize);
    D3D11_RENDER_TARGET_VIEW_DESC s1 = {}; s1.Format = f; s1.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE1DARRAY; s1.Texture1DArray.FirstArraySlice = 1; s1.Texture1DArray.ArraySize = 1; auto rtvS1 = RTV(dev, arr.Get(), &s1);
    Clear(ctx, artv.Get(), 0.5f, 0, 0.5f, 1); Clear(ctx, rtvS1.Get(), 1, 1, 0, 1); p.Bind(ctx); SetRT(ctx, rtvS1.Get()); Viewport(ctx, 16, 1); ColorPipe::DrawQuad(dev, ctx, 0, -1, 1, 1, 0, 0, 1, 1);
    Target t2 = MakeTarget(dev, 16, 8); Clear(ctx, t2.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t2.rtv.Get());
    ctx->IASetInputLayout(nullptr); ctx->VSSetShader(VS(dev, nullptr, "VSFull").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, k1DSrc, "PS1DArr").Get(), nullptr, 0); ctx->PSSetShaderResources(1, 1, asrv.GetAddressOf());
    for (UINT s = 0; s < 2; ++s) { Discard4(ctx, prm.Get(), 0, (float)s); Viewport(ctx, 16, 4, 0, 1, 0, (float)s * 4); ctx->Draw(3, 0); }
    CapTex(dev, ctx, "array: two slices sampled", t2.tex.Get());
}

static void S18c_DeferredContextsStateCarriedOrCleared(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 64), t2 = MakeTarget(dev, 32, 32); ComPtr<ID3D11DeviceContext> dc1, dc2; HR(dev->CreateDeferredContext(0, &dc1)); HR(dev->CreateDeferredContext(0, &dc2));
    ColorPipe p(dev); C a = dc1.Get(), b = dc2.Get(); auto cb = DynCB(dev, 16); auto ps = PS(dev, kCbSrc, "PSCb"); auto vsFull = VS(dev, nullptr, "VSFull"); ComPtr<ID3D11CommandList> l1, l2, l3;
    // list 1: a clear and a red quad; the context is asked to keep its state
    Clear(a, t.rtv.Get(), 0, 0, 0.5f, 1); SetRT(a, t.rtv.Get()); Viewport(a, 64, 64); p.Bind(a); ColorPipe::DrawQuad(dev, a, -0.9f, -0.9f, -0.1f, 0.9f, 0, 1, 0, 0);
    HR(a->FinishCommandList(TRUE, &l1));
    CapI("deferred: the shader is still set after FinishCommandList(TRUE)", VsSet(a)); CapI("deferred: the target is still set after FinishCommandList(TRUE)", TargetSet(a));
    // list 2: drawn with the carried state, then a constant buffer mapped on the deferred context; the context is asked to clear its state
    ColorPipe::DrawQuad(dev, a, -0.2f, -0.2f, 0.2f, 0.2f, 0, 0, 1, 0);
    a->IASetInputLayout(nullptr); a->VSSetShader(vsFull.Get(), nullptr, 0); a->PSSetShader(ps.Get(), nullptr, 0); a->PSSetConstantBuffers(0, 1, cb.GetAddressOf()); Discard4(a, cb.Get(), 1, 0, 1, 1); Viewport(a, 8, 8, 0, 1, 4, 52); a->Draw(3, 0);
    HR(a->FinishCommandList(FALSE, &l2));
    CapI("deferred: the shader is cleared by FinishCommandList(FALSE)", VsSet(a)); CapI("deferred: the target is cleared by FinishCommandList(FALSE)", TargetSet(a));
    { D3D11_PRIMITIVE_TOPOLOGY top; a->IAGetPrimitiveTopology(&top); CapI("deferred: topology after FinishCommandList(FALSE)", top); UINT n = 4; D3D11_VIEWPORT vp[4]; a->RSGetViewports(&n, vp); CapI("deferred: viewports after FinishCommandList(FALSE)", n); }
    // list 3, on a second context: a dynamic vertex buffer mapped twice on the deferred context
    auto dvb = Buf(dev, 6 * sizeof(V), D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE); std::vector<V> q; Quad(q, 0.1f, 0.1f, 0.9f, 0.9f, 0, 1, 1, 0);
    memcpy(MapW(b, dvb.Get(), D3D11_MAP_WRITE_DISCARD), q.data(), 6 * sizeof(V)); b->Unmap(dvb.Get(), 0);
    SetRT(b, t.rtv.Get()); Viewport(b, 64, 64); p.Bind(b); UINT stride = sizeof(V), off = 0; b->IASetVertexBuffers(0, 1, dvb.GetAddressOf(), &stride, &off); b->Draw(6, 0);
    q.clear(); Quad(q, 0.1f, -0.9f, 0.9f, -0.1f, 0, 0, 1, 1); memcpy(MapW(b, dvb.Get(), D3D11_MAP_WRITE_DISCARD), q.data(), 6 * sizeof(V)); b->Unmap(dvb.Get(), 0); b->Draw(6, 0);
    HR(b->FinishCommandList(FALSE, &l3));
    // the immediate context: its own state survives ExecuteCommandList(TRUE) and is cleared by ExecuteCommandList(FALSE)
    Clear(ctx, t2.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t2.rtv.Get()); Viewport(ctx, 32, 32); p.Bind(ctx);
    ctx->ExecuteCommandList(l1.Get(), TRUE);
    CapI("immediate: the shader is still set after ExecuteCommandList(TRUE)", VsSet(ctx)); CapI("immediate: the target is still set after ExecuteCommandList(TRUE)", TargetSet(ctx));
    ColorPipe::DrawQuad(dev, ctx, -0.5f, -0.5f, 0.5f, 0.5f, 0, 1, 0.5f, 0);   // lands in the immediate context's own target
    ctx->ExecuteCommandList(l3.Get(), TRUE); ctx->ExecuteCommandList(l2.Get(), FALSE);
    CapI("immediate: the shader is cleared by ExecuteCommandList(FALSE)", VsSet(ctx)); CapI("immediate: the target is cleared by ExecuteCommandList(FALSE)", TargetSet(ctx));
    CapTex(dev, ctx, "three lists from two deferred contexts", t.tex.Get()); CapTex(dev, ctx, "the immediate context's own target", t2.tex.Get());
}

// A dynamic buffer that shaders read through a view, written a few elements at a time with NO_OVERWRITE.
static void S18d_DynamicSrvBufferNoOverwritePartial(D dev, C ctx)
{
    Target t = MakeTarget(dev, 96, 32); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get());
    ctx->IASetInputLayout(nullptr); ctx->VSSetShader(VS(dev, kInstSrc, "VSSb").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, nullptr, "PSColor").Get(), nullptr, 0); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    auto sbuf = Buf(dev, 16 * 16, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE, nullptr, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 16);
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {}; sd.Format = DXGI_FORMAT_UNKNOWN; sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; sd.Buffer.NumElements = 16; auto srv = SRV(dev, sbuf.Get(), &sd); ctx->VSSetShaderResources(3, 1, srv.GetAddressOf());
    const float triA[12] = { -0.9f, 0.9f, 1, 0,   0, 0.9f, 1, 0,   -0.9f, 0, 1, 0 }, triB[12] = { 0, 0, 0, 1,   0.9f, 0, 0, 1,   0, -0.9f, 0, 1 }, triC[12] = { 0.2f, 0.9f, 1, 1,   0.9f, 0.9f, 1, 1,   0.2f, 0.2f, 1, 1 };
    float all[16 * 4] = {}; memcpy(all, triA, sizeof triA); Discard(ctx, sbuf.Get(), all, sizeof all); Viewport(ctx, 32, 32, 0, 1, 0, 0); ctx->Draw(3, 0);
    D3D11_MAPPED_SUBRESOURCE m = {}; HRESULT hr = ctx->Map(sbuf.Get(), 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m); CapI("Map(NO_OVERWRITE) of a dynamic buffer with a shader view succeeds", SUCCEEDED(hr)); if (FAILED(hr)) return;
    memcpy((float*)m.pData + 12, triB, sizeof triB); ctx->Unmap(sbuf.Get(), 0); Viewport(ctx, 32, 32, 0, 1, 32, 0); ctx->Draw(6, 0);    // elements 0..2 keep what the first map wrote
    HR(ctx->Map(sbuf.Get(), 0, D3D11_MAP_WRITE_NO_OVERWRITE, 0, &m)); memcpy((float*)m.pData + 24, triC, sizeof triC); ctx->Unmap(sbuf.Get(), 0); Viewport(ctx, 32, 32, 0, 1, 64, 0); ctx->Draw(9, 0);
    CapTex(dev, ctx, "one, two, three triangles as the buffer fills", t.tex.Get(), 1);
}

static void S18e_RenderToArraySlicesAndCubeFaces(D dev, C ctx)
{
    const DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM; ColorPipe p(dev); TexDraw td(dev, ctx); auto point = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_CLAMP); ctx->PSSetSamplers(0, 1, point.GetAddressOf());
    auto sliceRtv = [&](ID3D11Texture2D* tex, UINT slice, UINT mip, UINT count = 1) { D3D11_RENDER_TARGET_VIEW_DESC d = {}; d.Format = f; d.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY; d.Texture2DArray.MipSlice = mip; d.Texture2DArray.FirstArraySlice = slice; d.Texture2DArray.ArraySize = count; return RTV(dev, tex, &d); };
    ID3D11ShaderResourceView* none = nullptr;
    auto arr = Tex2D(dev, 16, 16, f, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 2, 4); auto all = SRV(dev, arr.Get());
    Clear(ctx, RTV(dev, arr.Get()).Get(), 0.1f, 0.1f, 0.1f, 1); Clear(ctx, sliceRtv(arr.Get(), 0, 1, 4).Get(), 0.2f, 0.2f, 0.2f, 1);   // the default view: level 0 of every slice; then level 1 of every slice
    for (UINT s = 0; s < 4; ++s) { auto r = sliceRtv(arr.Get(), s, 0); if (s != 3) Clear(ctx, r.Get(), s == 0, s == 1, s == 2, 1); SetRT(ctx, r.Get()); Viewport(ctx, 16, 16); p.Bind(ctx); ColorPipe::DrawQuad(dev, ctx, -0.5f + s * 0.25f, -0.5f, 0.5f, 0.5f, 0, 1, 1, s * 0.3f); }
    { auto r = sliceRtv(arr.Get(), 2, 1); Clear(ctx, r.Get(), 0.5f, 0, 0.5f, 1); SetRT(ctx, r.Get()); Viewport(ctx, 8, 8); p.Bind(ctx); ColorPipe::DrawQuad(dev, ctx, -1, -1, 0, 0, 0, 0, 1, 1); }
    // slice 1 drawn from slice 0, which is read through a view of that slice alone while slice 1 is the target
    D3D11_SHADER_RESOURCE_VIEW_DESC one = {}; one.Format = f; one.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY; one.Texture2DArray.MipLevels = 1; one.Texture2DArray.FirstArraySlice = 0; one.Texture2DArray.ArraySize = 1; auto slice0 = SRV(dev, arr.Get(), &one);
    { auto r = sliceRtv(arr.Get(), 1, 0); SetRT(ctx, r.Get()); ctx->PSSetShaderResources(1, 1, slice0.GetAddressOf());
      ID3D11ShaderResourceView* got = nullptr; ctx->PSGetShaderResources(1, 1, &got); CapI("a view of slice 0 stays bound while slice 1 is the target", got != nullptr); if (got) got->Release();
      td.Draw("PSArr", 0, 0, 8, 8, 8, 8); ctx->PSSetShaderResources(1, 1, &none); }
    Target t = MakeTarget(dev, 64, 32); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); ctx->PSSetShaderResources(1, 1, all.GetAddressOf());
    for (int s = 0; s < 4; ++s) { td.Draw("PSArr", 0, (float)s, (float)s * 16, 0, 16, 16); td.Draw("PSArr", 1, (float)s, (float)s * 16, 16, 16, 16); }
    ctx->PSSetShaderResources(1, 1, &none); CapTex(dev, ctx, "four slices, two levels", t.tex.Get());
    // the faces of a cube map, each through a view of its own
    auto cube = Tex2D(dev, 16, 16, f, D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 1, 6, nullptr, D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_TEXTURECUBE); auto cubeSrv = SRV(dev, cube.Get());
    for (UINT face = 0; face < 6; ++face) { auto r = sliceRtv(cube.Get(), face, 0); UINT c = face + 1; Clear(ctx, r.Get(), (float)(c & 1), (float)((c >> 1) & 1), (float)((c >> 2) & 1), 1); SetRT(ctx, r.Get()); Viewport(ctx, 16, 16); p.Bind(ctx); ColorPipe::DrawQuad(dev, ctx, -1, -1, 0, 0, 0, 0.5f, 0.5f, 0.5f); }
    Target tc = MakeTarget(dev, 96, 16); Clear(ctx, tc.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, tc.rtv.Get()); ctx->PSSetShaderResources(3, 1, cubeSrv.GetAddressOf());
    for (int face = 0; face < 6; ++face) td.Draw("PSCube", 0, (float)face, (float)face * 16, 0, 16, 16);
    ctx->PSSetShaderResources(3, 1, &none); CapTex(dev, ctx, "six faces", tc.tex.Get(), 1);
    // depth: two slices cleared to different depths, each tested through a view of its own
    auto dz = Tex2D(dev, 16, 16, DXGI_FORMAT_R32_TYPELESS, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE, 1, 2);
    auto sliceDsv = [&](UINT s) { D3D11_DEPTH_STENCIL_VIEW_DESC d = {}; d.Format = DXGI_FORMAT_D32_FLOAT; d.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2DARRAY; d.Texture2DArray.FirstArraySlice = s; d.Texture2DArray.ArraySize = 1; ComPtr<ID3D11DepthStencilView> v; HR(dev->CreateDepthStencilView(dz.Get(), &d, &v)); return v; };
    auto d0 = sliceDsv(0), d1 = sliceDsv(1); ctx->ClearDepthStencilView(d0.Get(), D3D11_CLEAR_DEPTH, 0.25f, 0); ctx->ClearDepthStencilView(d1.Get(), D3D11_CLEAR_DEPTH, 0.75f, 0);
    Target ta = MakeTarget(dev, 16, 16), tb = MakeTarget(dev, 16, 16); Clear(ctx, ta.rtv.Get(), 0, 0, 0, 1); Clear(ctx, tb.rtv.Get(), 0, 0, 0, 1); p.Bind(ctx); Viewport(ctx, 16, 16);
    SetRT(ctx, ta.rtv.Get(), d0.Get()); ColorPipe::DrawQuad(dev, ctx, -1, -1, 0.5f, 1, 0.5f, 1, 0, 0);   // behind slice 0's depth: nothing drawn
    SetRT(ctx, tb.rtv.Get(), d1.Get()); ColorPipe::DrawQuad(dev, ctx, -1, -1, 0.5f, 1, 0.5f, 0, 1, 0);   // in front of slice 1's
    SetRT(ctx, nullptr); CapTex(dev, ctx, "tested against depth slice 0", ta.tex.Get()); CapTex(dev, ctx, "tested against depth slice 1", tb.tex.Get());
    D3D11_SHADER_RESOURCE_VIEW_DESC ds = {}; ds.Format = DXGI_FORMAT_R32_FLOAT; ds.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY; ds.Texture2DArray.MipLevels = 1; ds.Texture2DArray.ArraySize = 2; auto dsrv = SRV(dev, dz.Get(), &ds);
    Target tz = MakeTarget(dev, 32, 16, DXGI_FORMAT_R32_FLOAT); Clear(ctx, tz.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, tz.rtv.Get()); ctx->PSSetShaderResources(1, 1, dsrv.GetAddressOf());
    td.Draw("PSArr", 0, 0, 0, 0, 16, 16); td.Draw("PSArr", 0, 1, 16, 0, 16, 16); ctx->PSSetShaderResources(1, 1, &none); CapTex(dev, ctx, "the two depth slices after the draws", tz.tex.Get(), 0.01);
}

static const char* kMsSrc = R"(
Texture2DMS<float4> tM : register(t0);
float4 PSMsAverage(VO i) : SV_Target { float4 c = 0; for (int s = 0; s < 4; ++s) c += tM.Load(int2(i.pos.xy), s); return c * 0.25; }
)";
static void S18f_MsaaDepthResolveIntoSliceAndSampleLoad(D dev, C ctx)
{
    const DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM; UINT q = 0; dev->CheckMultisampleQualityLevels(f, 4, &q); CapI("4x quality levels available", q > 0); if (!q) return;
    Target ms = MakeTarget(dev, 32, 32, f, 4); auto dtex = Tex2D(dev, 32, 32, DXGI_FORMAT_D24_UNORM_S8_UINT, D3D11_BIND_DEPTH_STENCIL, 1, 1, nullptr, D3D11_USAGE_DEFAULT, 0, 0, 4);
    ComPtr<ID3D11DepthStencilView> dsv; HR(dev->CreateDepthStencilView(dtex.Get(), nullptr, &dsv));
    D3D11_DEPTH_STENCIL_VIEW_DESC dd; dsv->GetDesc(&dd); CapI("default DSV dimension of a multisampled texture", dd.ViewDimension); D3D11_SHADER_RESOURCE_VIEW_DESC sd; ms.srv->GetDesc(&sd); CapI("default SRV dimension of a multisampled texture", sd.ViewDimension);
    D3D11_RENDER_TARGET_VIEW_DESC rd; ms.rtv->GetDesc(&rd); CapI("default RTV dimension of a multisampled texture", rd.ViewDimension);
    Clear(ctx, ms.rtv.Get(), 0, 0, 0.5f, 1); ctx->ClearDepthStencilView(dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 0); SetRT(ctx, ms.rtv.Get(), dsv.Get()); Viewport(ctx, 32, 32); ColorPipe p(dev); p.Bind(ctx);
    const V tris[6] = { { -0.8f, 0.9f, 0.3f, 1, 0, 0, 1 }, { 0.9f, 0.3f, 0.3f, 1, 0, 0, 1 }, { -0.3f, -0.9f, 0.3f, 1, 0, 0, 1 },   { -0.9f, -0.2f, 0.6f, 0, 1, 0, 1 }, { 0.2f, 0.8f, 0.6f, 0, 1, 0, 1 }, { 0.8f, -0.7f, 0.6f, 0, 1, 0, 1 } };
    ColorPipe::Draw(dev, ctx, std::vector<V>(tris, tris + 6)); SetRT(ctx, nullptr);
    auto out = Tex2D(dev, 32, 32, f, D3D11_BIND_SHADER_RESOURCE, 1, 2); ctx->ResolveSubresource(out.Get(), 1, ms.tex.Get(), 0, f); CapTex(dev, ctx, "two triangles, depth tested, resolved into slice 1 of an array", out.Get(), 2, 1);
    Target avg = MakeTarget(dev, 32, 32); SetRT(ctx, avg.rtv.Get()); ctx->IASetInputLayout(nullptr); ctx->VSSetShader(VS(dev, nullptr, "VSFull").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, kMsSrc, "PSMsAverage").Get(), nullptr, 0);
    ctx->PSSetShaderResources(0, 1, ms.srv.GetAddressOf()); ctx->Draw(3, 0); ID3D11ShaderResourceView* none = nullptr; ctx->PSSetShaderResources(0, 1, &none); SetRT(ctx, nullptr);
    CapTex(dev, ctx, "the four samples averaged by a pixel shader", avg.tex.Get(), 2);
    // a typeless multisampled texture drawn and resolved as sRGB
    auto mst = Tex2D(dev, 32, 32, DXGI_FORMAT_R8G8B8A8_TYPELESS, D3D11_BIND_RENDER_TARGET, 1, 1, nullptr, D3D11_USAGE_DEFAULT, 0, 0, 4);
    D3D11_RENDER_TARGET_VIEW_DESC md = {}; md.Format = DXGI_FORMAT_R8G8B8A8_UNORM_SRGB; md.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DMS; auto mrtv = RTV(dev, mst.Get(), &md);
    Clear(ctx, mrtv.Get(), 0.2f, 0.2f, 0.2f, 1); SetRT(ctx, mrtv.Get()); p.Bind(ctx); ColorPipe::Draw(dev, ctx, std::vector<V>(tris, tris + 3)); SetRT(ctx, nullptr);
    auto outT = Tex2D(dev, 32, 32, DXGI_FORMAT_R8G8B8A8_TYPELESS, D3D11_BIND_SHADER_RESOURCE); ctx->ResolveSubresource(outT.Get(), 0, mst.Get(), 0, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB); CapTex(dev, ctx, "typeless, resolved as sRGB", outT.Get(), 3);
}

static const char* kStSrc = R"(
Texture2D<float> tD : register(t0); Texture2D<uint2> tS : register(t1);
float4 PSDepthTint(VC i) : SV_Target { float d = tD.Load(int3(i.pos.xy, 0)); return float4(d, i.col.g, i.col.b, 1); }
float4 PSStencilTint(VC i) : SV_Target { float s = tS.Load(int3(i.pos.xy, 0)).g / 64.0; return float4(i.col.r, s, i.col.b, 1); }
)";
static void S18g_StencilOpsWithReadOnlyDepthSampled(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 64); DepthT d = MakeDepth(dev, 64, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 4);
    D3D11_DEPTH_STENCIL_VIEW_DESC dd = {}; dd.Format = DXGI_FORMAT_D24_UNORM_S8_UINT; dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D; ComPtr<ID3D11DepthStencilView> roDepth, roStencil;
    dd.Flags = D3D11_DSV_READ_ONLY_DEPTH; HR(dev->CreateDepthStencilView(d.tex.Get(), &dd, &roDepth)); dd.Flags = D3D11_DSV_READ_ONLY_STENCIL; HR(dev->CreateDepthStencilView(d.tex.Get(), &dd, &roStencil));
    ColorPipe p(dev); p.Bind(ctx); Viewport(ctx, 64, 64); ID3D11ShaderResourceView* none = nullptr; ID3D11ShaderResourceView* got = nullptr;
    SetRT(ctx, t.rtv.Get(), d.dsv.Get()); ColorPipe::DrawQuad(dev, ctx, -1, -1, 0, 1, 0.3f, 0.1f, 0.1f, 0.1f); ColorPipe::DrawQuad(dev, ctx, 0, -1, 1, 1, 0.7f, 0.2f, 0.2f, 0.2f);   // depth: left half 0.3, right half 0.7
    // depth read-only and sampled, stencil written: front faces count up where the depth test passes and down where it fails; back faces replace or invert
    SetRT(ctx, t.rtv.Get(), roDepth.Get()); ctx->PSSetShaderResources(0, 1, d.srv.GetAddressOf());
    ctx->PSGetShaderResources(0, 1, &got); CapI("the depth view stays bound beside a depth-stencil view that only writes stencil", got != nullptr); if (got) { got->Release(); got = nullptr; }
    ctx->PSSetShader(PS(dev, kStSrc, "PSDepthTint").Get(), nullptr, 0); ctx->RSSetState(RS(dev, RSDesc(D3D11_CULL_NONE)).Get());
    D3D11_DEPTH_STENCIL_DESC s = DSDesc(TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_LESS); s.StencilEnable = TRUE; s.StencilReadMask = 0xff; s.StencilWriteMask = 0x3f;
    s.FrontFace.StencilFailOp = D3D11_STENCIL_OP_KEEP; s.FrontFace.StencilDepthFailOp = D3D11_STENCIL_OP_DECR; s.FrontFace.StencilPassOp = D3D11_STENCIL_OP_INCR; s.FrontFace.StencilFunc = D3D11_COMPARISON_ALWAYS;
    s.BackFace.StencilFailOp = D3D11_STENCIL_OP_ZERO; s.BackFace.StencilDepthFailOp = D3D11_STENCIL_OP_INVERT; s.BackFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE; s.BackFace.StencilFunc = D3D11_COMPARISON_NOT_EQUAL;
    ctx->OMSetDepthStencilState(DS(dev, s).Get(), 0x15);
    ColorPipe::DrawQuad(dev, ctx, -0.8f, -0.8f, 0.8f, 0.2f, 0.5f, 0, 1, 0);                  // front
    ColorPipe::DrawQuad(dev, ctx, -0.5f, -0.2f, 0.5f, 0.9f, 0.5f, 0, 0.5f, 1, 1, true);      // back
    ColorPipe::DrawQuad(dev, ctx, -0.9f, -0.5f, 0.9f, 0.0f, 0.5f, 0, 0.25f, 0.5f);           // front again, over both
    ctx->PSSetShaderResources(0, 1, &none); SetRT(ctx, nullptr);
    CapTex(dev, ctx, "colour, tinted by the depth read", t.tex.Get(), 1); CapDepth(dev, ctx, "depth not written through the read-only-depth view", d.srv.Get(), 64, 64); CapDepth(dev, ctx, "stencil after the operations", d.stencil.Get(), 64, 64, true);
    // stencil read-only and sampled, depth written
    p.Bind(ctx); Viewport(ctx, 64, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get(), roStencil.Get()); ctx->PSSetShaderResources(1, 1, d.stencil.GetAddressOf());
    ctx->PSGetShaderResources(1, 1, &got); CapI("the stencil view stays bound beside a depth-stencil view that only writes depth", got != nullptr); if (got) { got->Release(); got = nullptr; }
    ctx->PSSetShader(PS(dev, kStSrc, "PSStencilTint").Get(), nullptr, 0);
    D3D11_DEPTH_STENCIL_DESC s2 = DSDesc(TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_LESS_EQUAL); s2.StencilEnable = TRUE; s2.FrontFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE; s2.FrontFace.StencilFunc = D3D11_COMPARISON_LESS; s2.BackFace = s2.FrontFace;
    ctx->OMSetDepthStencilState(DS(dev, s2).Get(), 4); ColorPipe::DrawQuad(dev, ctx, -1, -1, 1, 1, 0.1f, 1, 0, 1);   // passes where the stencil is above 4; must not replace it
    ctx->PSSetShaderResources(1, 1, &none); SetRT(ctx, nullptr);
    CapTex(dev, ctx, "colour, tinted by the stencil read", t.tex.Get(), 1); CapDepth(dev, ctx, "depth written where the stencil test passed", d.srv.Get(), 64, 64); CapDepth(dev, ctx, "stencil not written through the read-only-stencil view", d.stencil.Get(), 64, 64, true);
}

// =====================================================================================================================
// 19. the rest of the context: unordered-access views (clears, at the output merger, append / consume / counters),
//     indirect arguments, predicates, queries across a Flush, saving and restoring state, writes and copies of every kind
// =====================================================================================================================
static void S19a_ClearUnorderedAccessViews(D dev, C ctx)
{
    const UINT ui[4] = { 7, 0x12345678, 0xffffffffu, 3 }; const float fl[4] = { 0.25f, 0.5f, 2.0f, 1.0f }; const UINT U = D3D11_BIND_UNORDERED_ACCESS;
    { auto t = Tex2D(dev, 16, 16, DXGI_FORMAT_R32_UINT, U); auto v = UAV(dev, t.Get()); ctx->ClearUnorderedAccessViewUint(v.Get(), ui); CapTex(dev, ctx, "R32_UINT cleared with integers", t.Get()); }
    { auto t = Tex2D(dev, 16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, U); auto v = UAV(dev, t.Get()); ctx->ClearUnorderedAccessViewFloat(v.Get(), fl); CapTex(dev, ctx, "R8G8B8A8_UNORM cleared with floats", t.Get(), 1); }
    { auto t = Tex2D(dev, 16, 16, DXGI_FORMAT_R16G16B16A16_FLOAT, U); auto v = UAV(dev, t.Get()); ctx->ClearUnorderedAccessViewFloat(v.Get(), fl); CapTex(dev, ctx, "R16G16B16A16_FLOAT cleared with floats", t.Get()); }
    { auto t = Tex2D(dev, 16, 16, DXGI_FORMAT_R32_FLOAT, U); auto v = UAV(dev, t.Get()); ctx->ClearUnorderedAccessViewFloat(v.Get(), fl); CapTex(dev, ctx, "R32_FLOAT cleared with floats", t.Get()); }
    {   // one level, then one slice
        auto t = Tex2D(dev, 16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, U, 2, 3); const float a[4] = { 1, 0, 0, 1 }, b[4] = { 0, 1, 0, 1 }, c[4] = { 0, 0, 1, 1 };
        D3D11_UNORDERED_ACCESS_VIEW_DESC d = {}; d.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY; d.Texture2DArray.ArraySize = 3; auto l0 = UAV(dev, t.Get(), &d); d.Texture2DArray.MipSlice = 1; auto l1 = UAV(dev, t.Get(), &d);
        d.Texture2DArray.MipSlice = 0; d.Texture2DArray.FirstArraySlice = 1; d.Texture2DArray.ArraySize = 1; auto s1 = UAV(dev, t.Get(), &d);
        ctx->ClearUnorderedAccessViewFloat(l0.Get(), a); ctx->ClearUnorderedAccessViewFloat(l1.Get(), b); ctx->ClearUnorderedAccessViewFloat(s1.Get(), c);
        for (UINT s = 0; s < 3; ++s) for (UINT mip = 0; mip < 2; ++mip) CapTex(dev, ctx, Fmt("slice %u level %u", s, mip), t.Get(), 0, D3D11CalcSubresource(mip, s, 2));
    }
    {   // a raw buffer: the whole of it, then a view of some of its words
        unsigned char init[256]; for (int i = 0; i < 256; ++i) init[i] = (unsigned char)i; auto b = Buf(dev, 256, D3D11_USAGE_DEFAULT, U, 0, init, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS);
        D3D11_UNORDERED_ACCESS_VIEW_DESC d = {}; d.Format = DXGI_FORMAT_R32_TYPELESS; d.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; d.Buffer.FirstElement = 16; d.Buffer.NumElements = 16; d.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW; auto part = UAV(dev, b.Get(), &d);
        const UINT x[4] = { 0x11111111, 2, 3, 4 }; ctx->ClearUnorderedAccessViewUint(part.Get(), x); CapBuf(dev, ctx, "raw buffer: words 16..31 cleared", b.Get());
        d.Buffer.FirstElement = 0; d.Buffer.NumElements = 64; auto whole = UAV(dev, b.Get(), &d); const UINT y[4] = { 0xdeadbeef, 0, 0, 0 }; ctx->ClearUnorderedAccessViewUint(whole.Get(), y); CapBuf(dev, ctx, "raw buffer: all cleared", b.Get());
    }
    {   // a structured buffer: a view of elements 2..5
        unsigned char init[128]; for (int i = 0; i < 128; ++i) init[i] = (unsigned char)(i + 1); auto b = Buf(dev, 128, D3D11_USAGE_DEFAULT, U, 0, init, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 16);
        D3D11_UNORDERED_ACCESS_VIEW_DESC d = {}; d.Format = DXGI_FORMAT_UNKNOWN; d.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; d.Buffer.FirstElement = 2; d.Buffer.NumElements = 4; auto part = UAV(dev, b.Get(), &d);
        const UINT x[4] = { 5, 6, 7, 8 }; ctx->ClearUnorderedAccessViewUint(part.Get(), x); CapBuf(dev, ctx, "structured buffer: elements 2..5 cleared", b.Get());
    }
    {   // a typed buffer
        auto b = Buf(dev, 128, D3D11_USAGE_DEFAULT, U); D3D11_UNORDERED_ACCESS_VIEW_DESC d = {}; d.Format = DXGI_FORMAT_R32_FLOAT; d.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; d.Buffer.NumElements = 32; auto asFloat = UAV(dev, b.Get(), &d);
        const float x[4] = { 1.5f, 0, 0, 0 }; ctx->ClearUnorderedAccessViewFloat(asFloat.Get(), x); CapBuf(dev, ctx, "typed buffer cleared with a float", b.Get());
        d.Format = DXGI_FORMAT_R32_UINT; d.Buffer.FirstElement = 8; d.Buffer.NumElements = 8; auto asUint = UAV(dev, b.Get(), &d); const UINT y[4] = { 0xabcdef01, 0, 0, 0 }; ctx->ClearUnorderedAccessViewUint(asUint.Get(), y); CapBuf(dev, ctx, "typed buffer: elements 8..15 cleared with an integer", b.Get());
    }
}

static const char* kOmUavSrc = R"(
RWTexture2D<float4> oT : register(u1); RWStructuredBuffer<uint> oC : register(u2); RWTexture2D<float4> oOnly : register(u0);
float4 PSWithUav(VO i) : SV_Target { oT[uint2(i.pos.xy)] = float4(i.uv, 0.25, 1); oC.IncrementCounter(); return float4(1 - i.uv.x, 0.5, i.uv.y, 1); }
void PSOnlyUav(VO i) { oOnly[uint2(i.pos.xy)] = float4(i.uv.y, i.uv.x, 0.75, 1); }
)";
static void S19b_OutputMergerUnorderedAccessViews(D dev, C ctx)
{
    const DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM; const UINT U = D3D11_BIND_UNORDERED_ACCESS; const float zero[4] = {};
    Target t = MakeTarget(dev, 16, 16), t2 = MakeTarget(dev, 16, 16); auto ut = Tex2D(dev, 16, 16, f, U), ut2 = Tex2D(dev, 16, 16, f, U), ut3 = Tex2D(dev, 16, 16, f, U); auto uv = UAV(dev, ut.Get()), uv2 = UAV(dev, ut2.Get()), uv3 = UAV(dev, ut3.Get());
    auto cbuf = Buf(dev, 64, D3D11_USAGE_DEFAULT, U, 0, nullptr, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4);
    D3D11_UNORDERED_ACCESS_VIEW_DESC cd = {}; cd.Format = DXGI_FORMAT_UNKNOWN; cd.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; cd.Buffer.NumElements = 16; cd.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_COUNTER; auto cv = UAV(dev, cbuf.Get(), &cd);
    auto st = Buf(dev, 16, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ);
    auto count = [&]() -> long long { ctx->CopyStructureCount(st.Get(), 4, cv.Get()); D3D11_MAPPED_SUBRESOURCE m = {}; HR(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m)); UINT n; memcpy(&n, (unsigned char*)m.pData + 4, 4); ctx->Unmap(st.Get(), 0); return n; };
    ctx->ClearUnorderedAccessViewFloat(uv.Get(), zero); ctx->ClearUnorderedAccessViewFloat(uv2.Get(), zero); ctx->ClearUnorderedAccessViewFloat(uv3.Get(), zero); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); Clear(ctx, t2.rtv.Get(), 0, 0, 0, 1);
    ID3D11UnorderedAccessView* two[2] = { uv.Get(), cv.Get() }; const UINT counts[2] = { ~0u, 5 }; ID3D11RenderTargetView* rt = t.rtv.Get(); ID3D11RenderTargetView* rt2 = t2.rtv.Get();
    ctx->OMSetRenderTargetsAndUnorderedAccessViews(1, &rt, nullptr, 1, 2, two, counts);
    { ID3D11RenderTargetView* gr = nullptr; ID3D11UnorderedAccessView* gu[3] = {}; ctx->OMGetRenderTargetsAndUnorderedAccessViews(1, &gr, nullptr, 1, 3, gu);
      CapI("getter: the target", gr == rt); CapI("getter: the view at slot 1", gu[0] == two[0]); CapI("getter: the view at slot 2", gu[1] == two[1]); CapI("getter: slot 3 is null", gu[2] == nullptr); if (gr) gr->Release(); for (auto* x : gu) if (x) x->Release(); }
    Viewport(ctx, 16, 16); ctx->IASetInputLayout(nullptr); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->VSSetShader(VS(dev, nullptr, "VSFull").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, kOmUavSrc, "PSWithUav").Get(), nullptr, 0);
    ctx->Draw(3, 0); CapI("the counter: 5 and one for each of 256 pixels", count());
    // the target changes and the views are kept; then the views change and the target is kept
    ctx->OMSetRenderTargetsAndUnorderedAccessViews(1, &rt2, nullptr, 0, D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr, nullptr);
    { ID3D11UnorderedAccessView* gu[2] = {}; ctx->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 1, 2, gu); CapI("the views are kept when only the target is set", gu[0] == two[0] && gu[1] == two[1]); for (auto* x : gu) if (x) x->Release(); }
    ctx->Draw(3, 0); CapI("the counter after a second draw", count());
    ID3D11UnorderedAccessView* next[2] = { uv2.Get(), cv.Get() }; const UINT keep[2] = { ~0u, ~0u };
    ctx->OMSetRenderTargetsAndUnorderedAccessViews(D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL, nullptr, nullptr, 1, 2, next, keep);
    { ID3D11RenderTargetView* gr = nullptr; ctx->OMGetRenderTargets(1, &gr, nullptr); CapI("the target is kept when only the views are set", gr == rt2); if (gr) gr->Release(); }
    ctx->Draw(3, 0); CapI("the counter after a third draw", count());
    // OMSetRenderTargets alone
    SetRT(ctx, t.rtv.Get()); { ID3D11UnorderedAccessView* gu[2] = {}; ctx->OMGetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 1, 2, gu); CapI("views bound after a plain OMSetRenderTargets", (gu[0] != nullptr) + (gu[1] != nullptr)); for (auto* x : gu) if (x) x->Release(); }
    // no target at all: one view at slot 0
    ID3D11UnorderedAccessView* only = uv3.Get(); ctx->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, 1, &only, nullptr); ctx->PSSetShader(PS(dev, kOmUavSrc, "PSOnlyUav").Get(), nullptr, 0); ctx->Draw(3, 0);
    SetRT(ctx, nullptr);
    CapTex(dev, ctx, "target of the first draw", t.tex.Get(), 1); CapTex(dev, ctx, "view written by the first two draws", ut.Get(), 1); CapTex(dev, ctx, "target of the second and third draws", t2.tex.Get(), 1);
    CapTex(dev, ctx, "view written by the third draw", ut2.Get(), 1); CapTex(dev, ctx, "view written with no target bound", ut3.Get(), 1);
}

static const char* kIndSrc = R"(
cbuffer K : register(b0) { float4 k; }
RWTexture2D<float4> o0 : register(u0); RWByteAddressBuffer args : register(u1);
[numthreads(8, 8, 1)] void CSGrid(uint3 id : SV_DispatchThreadID) { o0[id.xy] = float4(id.x / 31.0, id.y / 31.0, k.x, 1); }
[numthreads(1, 1, 1)] void CSArgs(uint3 id : SV_DispatchThreadID) { args.Store(0, 3); args.Store(16, 3); }
VC VSInd(float3 pos : POSITION, float4 col : COLOR0, uint inst : SV_InstanceID) { VC o; o.pos = float4(pos.x * 0.4 - 0.5 + inst, pos.y, pos.z, 1); o.col = col * (inst ? 0.5 : 1); return o; }
)";
static void S19c_IndirectDrawsAndDispatch(D dev, C ctx)
{
    // one buffer: draw arguments at byte 0, indexed-draw arguments at 16, dispatch arguments at 36
    const UINT a[12] = { 6, 1, 0, 0,   6, 2, 0, 0, 0,   4, 4, 1 };
    auto args = Buf(dev, sizeof a, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, a, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS | D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS);
    Target t = MakeTarget(dev, 64, 32); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); ColorPipe p(dev);
    std::vector<V> q; Quad(q, -0.9f, -0.9f, 0.9f, 0.9f, 0, 1, 0.5f, 0); auto vb = Buf(dev, 6 * sizeof(V), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, q.data()); const uint16_t idx[6] = { 0, 1, 2, 3, 4, 5 }; auto ib = Buf(dev, sizeof idx, D3D11_USAGE_DEFAULT, D3D11_BIND_INDEX_BUFFER, 0, idx);
    auto vsInd = VS(dev, kIndSrc, "VSInd"); auto ilInd = Layout(dev, kColorLayout, 2, kIndSrc, "VSInd"); UINT stride = sizeof(V), off = 0;
    auto draws = [&](float y) {
        p.Bind(ctx); ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &off); ctx->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 0);
        Viewport(ctx, 16, 16, 0, 1, 0, y); ctx->DrawInstancedIndirect(args.Get(), 0);
        ctx->VSSetShader(vsInd.Get(), nullptr, 0); ctx->IASetInputLayout(ilInd.Get()); Viewport(ctx, 32, 16, 0, 1, 16, y); ctx->DrawIndexedInstancedIndirect(args.Get(), 16);
    };
    draws(0);
    // 4 x 4 groups of 8 x 8 threads fill a 32 x 32 texture
    auto ut = Tex2D(dev, 32, 32, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_UNORDERED_ACCESS); auto uv = UAV(dev, ut.Get()); const float zero[4] = {}; ctx->ClearUnorderedAccessViewFloat(uv.Get(), zero);
    auto cb = DynCB(dev, 16); Discard4(ctx, cb.Get(), 0.5f); ctx->CSSetShader(CS(dev, kIndSrc, "CSGrid").Get(), nullptr, 0); ctx->CSSetConstantBuffers(0, 1, cb.GetAddressOf()); ctx->CSSetUnorderedAccessViews(0, 1, uv.GetAddressOf(), nullptr);
    ctx->DispatchIndirect(args.Get(), 36);
    // compute rewrites both vertex counts to 3: the same indirect draws now make one triangle each
    D3D11_UNORDERED_ACCESS_VIEW_DESC ad = {}; ad.Format = DXGI_FORMAT_R32_TYPELESS; ad.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ad.Buffer.NumElements = 12; ad.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW; auto av = UAV(dev, args.Get(), &ad);
    ID3D11UnorderedAccessView* two[2] = { nullptr, av.Get() }; ID3D11UnorderedAccessView* none[2] = {}; ctx->CSSetShader(CS(dev, kIndSrc, "CSArgs").Get(), nullptr, 0); ctx->CSSetUnorderedAccessViews(0, 2, two, nullptr); ctx->Dispatch(1, 1, 1); ctx->CSSetUnorderedAccessViews(0, 2, none, nullptr);
    draws(16);
    CapTex(dev, ctx, "indirect draws before and after compute changed the arguments", t.tex.Get()); CapTex(dev, ctx, "filled by the indirect dispatch", ut.Get(), 1); CapBuf(dev, ctx, "the arguments at the end", args.Get());
}

static const char* kAppendSrc = R"(
AppendStructuredBuffer<uint> ap : register(u0); ConsumeStructuredBuffer<uint> co : register(u0); RWStructuredBuffer<uint> cnt : register(u0); RWStructuredBuffer<uint> outB : register(u1);
cbuffer Cn : register(b0) { uint4 n; }
[numthreads(16, 1, 1)] void CSAppend(uint3 id : SV_DispatchThreadID) { if (id.x % 3 == 0) ap.Append(id.x + n.x); }
[numthreads(16, 1, 1)] void CSConsume(uint3 id : SV_DispatchThreadID) { outB[id.x] = co.Consume(); }
[numthreads(16, 1, 1)] void CSInc(uint3 id : SV_DispatchThreadID) { cnt.IncrementCounter(); }
[numthreads(16, 1, 1)] void CSDec(uint3 id : SV_DispatchThreadID) { cnt.DecrementCounter(); }
float4 PSCount(VO i) : SV_Target { return float4(n.x / 255.0, n.y / 255.0, 0.5, 1); }
)";
static void S19d_AppendConsumeCounterAndCopyStructureCount(D dev, C ctx)
{
    const UINT U = D3D11_BIND_UNORDERED_ACCESS, S = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    auto buf = Buf(dev, 64 * 4, D3D11_USAGE_DEFAULT, U | D3D11_BIND_SHADER_RESOURCE, 0, nullptr, S, 4); D3D11_UNORDERED_ACCESS_VIEW_DESC ad = {}; ad.Format = DXGI_FORMAT_UNKNOWN; ad.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; ad.Buffer.NumElements = 64; ad.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_APPEND; auto av = UAV(dev, buf.Get(), &ad);
    auto outB = Buf(dev, 16 * 4, D3D11_USAGE_DEFAULT, U, 0, nullptr, S, 4); auto ov = UAV(dev, outB.Get());
    auto cb = DynCB(dev, 16); UINT base[4] = { 100, 0, 0, 0 }; Discard(ctx, cb.Get(), base, 16); ctx->CSSetConstantBuffers(0, 1, cb.GetAddressOf()); auto st = Buf(dev, 32, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ);
    auto count = [&](ID3D11UnorderedAccessView* v, UINT at) -> long long { ctx->CopyStructureCount(st.Get(), at, v); D3D11_MAPPED_SUBRESOURCE m = {}; HR(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m)); UINT n; memcpy(&n, (unsigned char*)m.pData + at, 4); ctx->Unmap(st.Get(), 0); return n; };
    auto sorted = [&](const char* name, std::vector<uint32_t> v) { std::sort(v.begin(), v.end()); CapBytes(name, v.data(), v.size() * 4); };
    const UINT zero = 0, keep = ~0u, three = 3, hundred = 100; ID3D11UnorderedAccessView* none[2] = {};
    ctx->CSSetShader(CS(dev, kAppendSrc, "CSAppend").Get(), nullptr, 0); ctx->CSSetUnorderedAccessViews(0, 1, av.GetAddressOf(), &zero); ctx->Dispatch(2, 1, 1);   // thread ids 0..31: every third appends
    CapI("count after the first dispatch", count(av.Get(), 0));
    base[0] = 200; Discard(ctx, cb.Get(), base, 16); ctx->CSSetUnorderedAccessViews(0, 1, av.GetAddressOf(), &keep); ctx->Dispatch(2, 1, 1); ctx->CSSetUnorderedAccessViews(0, 1, none, nullptr);
    const long long n2 = count(av.Get(), 4); CapI("count after appending again without resetting it", n2);
    std::vector<unsigned char> raw = ReadBuf(dev, ctx, buf.Get()); std::vector<uint32_t> vals(64); memcpy(vals.data(), raw.data(), 256); const size_t have = (size_t)std::min<long long>(std::max<long long>(n2, 0), 64);
    sorted("the values appended, sorted", std::vector<uint32_t>(vals.begin(), vals.begin() + have));
    // 16 of them consumed
    ID3D11UnorderedAccessView* two[2] = { av.Get(), ov.Get() }; const UINT keeps[2] = { ~0u, ~0u }; ctx->CSSetShader(CS(dev, kAppendSrc, "CSConsume").Get(), nullptr, 0); ctx->CSSetUnorderedAccessViews(0, 2, two, keeps); ctx->Dispatch(1, 1, 1); ctx->CSSetUnorderedAccessViews(0, 2, none, nullptr);
    const long long n3 = count(av.Get(), 8); CapI("count after consuming 16", n3);
    { std::vector<unsigned char> o = ReadBuf(dev, ctx, outB.Get()); std::vector<uint32_t> got(16); memcpy(got.data(), o.data(), 64); const size_t left = (size_t)std::min<long long>(std::max<long long>(n3, 0), 64); got.insert(got.end(), vals.begin(), vals.begin() + left); sorted("the consumed values and those left, sorted", got); }
    ctx->CSSetUnorderedAccessViews(0, 1, av.GetAddressOf(), &three); ctx->CSSetUnorderedAccessViews(0, 1, none, nullptr); CapI("count set when the view is bound", count(av.Get(), 12));
    // a counter that only counts
    auto cbuf = Buf(dev, 64, D3D11_USAGE_DEFAULT, U, 0, nullptr, S, 4); D3D11_UNORDERED_ACCESS_VIEW_DESC cd = ad; cd.Buffer.NumElements = 16; cd.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_COUNTER; auto cv = UAV(dev, cbuf.Get(), &cd);
    ctx->CSSetShader(CS(dev, kAppendSrc, "CSInc").Get(), nullptr, 0); ctx->CSSetUnorderedAccessViews(0, 1, cv.GetAddressOf(), &hundred); ctx->Dispatch(2, 1, 1);
    ctx->CSSetShader(CS(dev, kAppendSrc, "CSDec").Get(), nullptr, 0); ctx->CSSetUnorderedAccessViews(0, 1, cv.GetAddressOf(), &keep); ctx->Dispatch(1, 1, 1); ctx->CSSetUnorderedAccessViews(0, 1, none, nullptr);
    CapI("counter: 100, 32 up, 16 down", count(cv.Get(), 16));
    // the count copied into a DEFAULT constant buffer that a pixel shader reads; then a region of a GPU buffer copied into it; then UpdateSubresource
    const UINT cinit[4] = { 1, 2, 3, 4 }; auto dcb = Buf(dev, 16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, cinit);
    Target t = MakeTarget(dev, 32, 8); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get());
    ctx->IASetInputLayout(nullptr); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->VSSetShader(VS(dev, nullptr, "VSFull").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, kAppendSrc, "PSCount").Get(), nullptr, 0); ctx->PSSetConstantBuffers(0, 1, dcb.GetAddressOf());
    Viewport(ctx, 8, 8, 0, 1, 0, 0); ctx->Draw(3, 0);
    ctx->CopyStructureCount(dcb.Get(), 0, cv.Get()); Viewport(ctx, 8, 8, 0, 1, 8, 0); ctx->Draw(3, 0);
    const UINT src[8] = { 9, 9, 9, 9, 40, 80, 0, 0 }; auto gb = Buf(dev, 32, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, src); D3D11_BOX box = { 16, 0, 0, 32, 1, 1 };
    ctx->CopySubresourceRegion(dcb.Get(), 0, 0, 0, 0, gb.Get(), 0, &box); Viewport(ctx, 8, 8, 0, 1, 16, 0); ctx->Draw(3, 0);
    const UINT upd[4] = { 200, 150, 0, 0 }; ctx->UpdateSubresource(dcb.Get(), 0, nullptr, upd, 0, 0); Viewport(ctx, 8, 8, 0, 1, 24, 0); ctx->Draw(3, 0);
    CapTex(dev, ctx, "the constant buffer as drawn: initial, structure count, copied region, updated", t.tex.Get());
}

static void S19e_PredicatedDraws(D dev, C ctx)
{
    Target t = MakeTarget(dev, 80, 16), t2 = MakeTarget(dev, 16, 16); DepthT d = MakeDepth(dev, 80, 16); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); Clear(ctx, t2.rtv.Get(), 0.5f, 0.5f, 0.5f, 1); ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.5f, 0);
    SetRT(ctx, t.rtv.Get(), d.dsv.Get()); Viewport(ctx, 80, 16); ColorPipe p(dev); p.Bind(ctx);
    D3D11_QUERY_DESC qd = { D3D11_QUERY_OCCLUSION_PREDICATE, 0 }; ComPtr<ID3D11Predicate> seen, hidden; HR(dev->CreatePredicate(&qd, &seen)); HR(dev->CreatePredicate(&qd, &hidden)); CapI("GetDataSize", seen->GetDataSize());
    auto cell = [&](int i, float z, float r, float g, float b) { float x0 = -1 + i * 0.4f; ColorPipe::DrawQuad(dev, ctx, x0 + 0.05f, -0.75f, x0 + 0.35f, 0.75f, z, r, g, b); };
    ctx->Begin(seen.Get()); cell(0, 0.2f, 0.3f, 0.3f, 0.3f); ctx->End(seen.Get());      // passes the depth test
    ctx->Begin(hidden.Get()); cell(0, 0.9f, 1, 0, 0); ctx->End(hidden.Get());           // fails it
    ctx->OMSetDepthStencilState(DS(dev, DSDesc(FALSE)).Get(), 0);
    ctx->SetPredication(seen.Get(), FALSE); cell(1, 0, 1, 0, 0);
    { ID3D11Predicate* g = nullptr; BOOL v = TRUE; ctx->GetPredication(&g, &v); CapI("GetPredication returns the predicate", g == seen.Get()); CapI("GetPredication returns the value", v); if (g) g->Release(); }
    ctx->SetPredication(seen.Get(), TRUE); cell(2, 0, 0, 1, 0);
    ctx->SetPredication(hidden.Get(), FALSE); cell(3, 0, 0, 0, 1);
    ctx->SetPredication(hidden.Get(), TRUE); cell(4, 0, 1, 1, 0);
    // what else a predicate that says "skip" skips: a clear, a texture update, a copy
    auto tex = Tex2D(dev, 16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE), tex2 = Tex2D(dev, 16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE); MipData m0, m1; m0.Add(16, 16, 60); m1.Add(16, 16, 61);
    ctx->SetPredication(nullptr, FALSE); ctx->UpdateSubresource(tex.Get(), 0, nullptr, m0.levels[0].data(), m0.pitch[0], 0); ctx->UpdateSubresource(tex2.Get(), 0, nullptr, m0.levels[0].data(), m0.pitch[0], 0);
    ctx->SetPredication(hidden.Get(), FALSE);
    Clear(ctx, t2.rtv.Get(), 1, 1, 1, 1); ctx->UpdateSubresource(tex.Get(), 0, nullptr, m1.levels[0].data(), m1.pitch[0], 0); ctx->CopyResource(tex2.Get(), t2.tex.Get());
    ctx->SetPredication(nullptr, FALSE);
    { ID3D11Predicate* g = nullptr; BOOL v = TRUE; ctx->GetPredication(&g, &v); CapI("GetPredication after SetPredication(null) is null", g == nullptr); if (g) g->Release(); }
    CapTex(dev, ctx, "cells drawn or skipped by the predicates", t.tex.Get()); CapTex(dev, ctx, "a clear under a predicate that skips", t2.tex.Get()); CapTex(dev, ctx, "UpdateSubresource under a predicate that skips", tex.Get()); CapTex(dev, ctx, "CopyResource under a predicate that skips", tex2.Get());
    BOOL a = 2, b = 2; HRESULT h1 = Poll(ctx, seen.Get(), &a, sizeof a), h2 = Poll(ctx, hidden.Get(), &b, sizeof b); CapI("GetData of the predicates reached S_OK", h1 == S_OK && h2 == S_OK); CapI("the visible one", a); CapI("the hidden one", b);
}

static void S19f_OcclusionQueryAcrossFlush(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); Viewport(ctx, 64, 64); ColorPipe p(dev); p.Bind(ctx);
    D3D11_QUERY_DESC qd = { D3D11_QUERY_OCCLUSION, 0 }, ed = { D3D11_QUERY_EVENT, 0 }, bd = { D3D11_QUERY_OCCLUSION_PREDICATE, 0 }; ComPtr<ID3D11Query> q, q2, e, b; HR(dev->CreateQuery(&qd, &q)); HR(dev->CreateQuery(&qd, &q2)); HR(dev->CreateQuery(&ed, &e)); HR(dev->CreateQuery(&bd, &b));
    auto big = [&] { ColorPipe::DrawQuad(dev, ctx, -1, 0.5f, -0.5f, 1, 0, 1, 1, 1); };            // 16 x 16 pixels
    auto mid = [&] { ColorPipe::DrawQuad(dev, ctx, 0, 0, 0.25f, 0.25f, 0, 1, 0, 0); };             // 8 x 8
    auto little = [&] { ColorPipe::DrawQuad(dev, ctx, 0.5f, 0.5f, 0.625f, 0.625f, 0, 0, 1, 0); };   // 4 x 4
    auto tiny = [&] { ColorPipe::DrawQuad(dev, ctx, -0.5f, -0.5f, -0.4375f, -0.4375f, 0, 0, 0, 1); };   // 2 x 2
    auto answer = [&](ID3D11Query* x, const char* name) { UINT64 n = ~0ull; HRESULT h = Poll(ctx, x, &n, sizeof n); CapI(Fmt("%s: reached S_OK", name), h == S_OK); CapI(Fmt("%s: samples", name), (long long)n); };
    ctx->Begin(q.Get()); big(); ctx->Flush(); mid(); ctx->End(q.Get()); answer(q.Get(), "one Flush inside");
    ctx->Begin(q.Get()); big(); ctx->Flush(); mid(); ctx->End(e.Get()); BOOL done = FALSE; Poll(ctx, e.Get(), &done, sizeof done); little(); ctx->End(q.Get()); answer(q.Get(), "a Flush and a GetData of another query inside");
    ctx->Begin(q.Get()); mid(); ctx->End(q.Get()); answer(q.Get(), "the same query again, in one piece");
    ctx->Begin(b.Get()); little(); ctx->Flush(); ctx->End(b.Get()); BOOL any = 2; HRESULT hb = Poll(ctx, b.Get(), &any, sizeof any); CapI("boolean query: reached S_OK", hb == S_OK); CapI("boolean query: what it saw came before the Flush", any);
    ctx->Begin(q.Get()); big(); ctx->Begin(q2.Get()); mid(); ctx->Flush(); little(); ctx->End(q.Get()); tiny(); ctx->End(q2.Get()); answer(q.Get(), "two open at once: the first"); answer(q2.Get(), "two open at once: the second");
}

// What a middleware pass does around its own draws: reads every piece of state back, clears, draws, and puts it all back.
static void S19g_SaveClearRestoreStateThroughGetters(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 64), other = MakeTarget(dev, 16, 16); DepthT d = MakeDepth(dev, 64, 64); Clear(ctx, t.rtv.Get(), 0, 0, 0.25f, 1); Clear(ctx, other.rtv.Get(), 0, 0, 0, 1); ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 0);
    const uint32_t texels[4] = { 0xff0000ff, 0xff00ff00, 0xffff0000, 0xffffffff }; D3D11_SUBRESOURCE_DATA ti = { texels, 16, 16 }; auto tex = Tex2D(dev, 4, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 1, 1, &ti); auto srv = SRV(dev, tex.Get());
    auto gs = GS(dev, kGsSrc, "GSQuad"); auto vs = VS(dev, kGsSrc, "VSPoint"); auto ps = PS(dev, nullptr, "PSColor"); auto il = Layout(dev, kColorLayout, 2, kGsSrc, "VSPoint");
    auto gcb = DynCB(dev, 16), vcb = DynCB(dev, 16), pcb = DynCB(dev, 16); Discard4(ctx, gcb.Get(), 0.25f, 0.25f, 0.5f, 0.5f);
    auto s0 = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_WRAP), s1 = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_MIRROR), s2 = Samp(dev, D3D11_FILTER_ANISOTROPIC, D3D11_TEXTURE_ADDRESS_CLAMP, 0, 4, 0, D3D11_COMPARISON_NEVER, 4);
    const V pts[5] = { { -0.6f, 0.6f, 0.5f, 1, 0, 0, 1 }, { 0.5f, 0.5f, 0.5f, 0, 1, 0, 1 }, { -0.5f, -0.5f, 0.5f, 0, 0, 1, 1 }, { 0.6f, -0.6f, 0.5f, 1, 1, 0, 1 }, { 0, 0, 0.5f, 1, 1, 1, 1 } };
    auto vb = Buf(dev, sizeof pts, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, pts); const uint16_t idx[4] = { 0, 1, 2, 3 }; auto ib = Buf(dev, sizeof idx, D3D11_USAGE_DEFAULT, D3D11_BIND_INDEX_BUFFER, 0, idx);
    D3D11_BLEND_DESC bd = BlendDesc(); bd.RenderTarget[0].BlendEnable = TRUE; bd.RenderTarget[0].SrcBlend = D3D11_BLEND_BLEND_FACTOR; bd.RenderTarget[0].DestBlend = D3D11_BLEND_INV_BLEND_FACTOR; auto bs = BS(dev, bd);
    D3D11_DEPTH_STENCIL_DESC dsd = DSDesc(TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_LESS_EQUAL); dsd.StencilEnable = TRUE; dsd.FrontFace.StencilPassOp = dsd.BackFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE; auto dss = DS(dev, dsd);
    D3D11_RASTERIZER_DESC rsd = RSDesc(D3D11_CULL_NONE); rsd.ScissorEnable = TRUE; auto rs = RS(dev, rsd);
    // the state
    UINT stride = sizeof(V), off = 0; ctx->IASetInputLayout(il.Get()); ctx->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &off); ctx->IASetIndexBuffer(ib.Get(), DXGI_FORMAT_R16_UINT, 2); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_POINTLIST);
    ctx->VSSetShader(vs.Get(), nullptr, 0); ctx->GSSetShader(gs.Get(), nullptr, 0); ctx->PSSetShader(ps.Get(), nullptr, 0);
    ctx->VSSetConstantBuffers(1, 1, vcb.GetAddressOf()); ctx->GSSetConstantBuffers(0, 1, gcb.GetAddressOf()); ctx->PSSetConstantBuffers(3, 1, pcb.GetAddressOf());
    ctx->VSSetShaderResources(2, 1, srv.GetAddressOf()); ctx->GSSetShaderResources(0, 1, srv.GetAddressOf()); ctx->PSSetShaderResources(5, 1, srv.GetAddressOf());
    ctx->VSSetSamplers(1, 1, s1.GetAddressOf()); ctx->GSSetSamplers(0, 1, s0.GetAddressOf()); ctx->PSSetSamplers(2, 1, s2.GetAddressOf());
    const float factor[4] = { 0.75f, 0.5f, 0.25f, 1 }; ctx->OMSetBlendState(bs.Get(), factor, 0xffffffffu); ctx->OMSetDepthStencilState(dss.Get(), 0x2a); ctx->RSSetState(rs.Get());
    const D3D11_VIEWPORT vps[2] = { { 0, 0, 64, 64, 0, 1 }, { 3, 4, 5, 6, 0.25f, 0.5f } }; ctx->RSSetViewports(2, vps); const D3D11_RECT scs[2] = { { 8, 8, 56, 52 }, { 1, 2, 3, 4 } }; ctx->RSSetScissorRects(2, scs);
    SetRT(ctx, t.rtv.Get(), d.dsv.Get());
    // read back
    struct Saved {
        ID3D11InputLayout* il = nullptr; ID3D11Buffer* vb[2] = {}; UINT stride[2] = {}, offset[2] = {}; ID3D11Buffer* ib = nullptr; DXGI_FORMAT ibFormat = DXGI_FORMAT_UNKNOWN; UINT ibOffset = 0; D3D11_PRIMITIVE_TOPOLOGY top = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
        ID3D11VertexShader* vs = nullptr; ID3D11GeometryShader* gs = nullptr; ID3D11PixelShader* ps = nullptr; ID3D11HullShader* hs = nullptr; ID3D11DomainShader* ds = nullptr;
        ID3D11Buffer* vcb[4] = {}; ID3D11Buffer* gcb[4] = {}; ID3D11Buffer* pcb[4] = {}; ID3D11ShaderResourceView* vsrv[4] = {}; ID3D11ShaderResourceView* gsrv[4] = {}; ID3D11ShaderResourceView* psrv[8] = {};
        ID3D11SamplerState* vsm[4] = {}; ID3D11SamplerState* gsm[4] = {}; ID3D11SamplerState* psm[4] = {};
        ID3D11RenderTargetView* rtv[2] = {}; ID3D11DepthStencilView* dsv = nullptr; ID3D11BlendState* bs = nullptr; float factor[4] = {}; UINT mask = 0; ID3D11DepthStencilState* dss = nullptr; UINT ref = 0; ID3D11RasterizerState* rs = nullptr;
        D3D11_VIEWPORT vp[16]; UINT vpCount = 16; D3D11_RECT sc[16]; UINT scCount = 16;
    } s;
    ctx->IAGetInputLayout(&s.il); ctx->IAGetVertexBuffers(0, 2, s.vb, s.stride, s.offset); ctx->IAGetIndexBuffer(&s.ib, &s.ibFormat, &s.ibOffset); ctx->IAGetPrimitiveTopology(&s.top);
    ctx->VSGetShader(&s.vs, nullptr, nullptr); ctx->GSGetShader(&s.gs, nullptr, nullptr); ctx->PSGetShader(&s.ps, nullptr, nullptr); ctx->HSGetShader(&s.hs, nullptr, nullptr); ctx->DSGetShader(&s.ds, nullptr, nullptr);
    ctx->VSGetConstantBuffers(0, 4, s.vcb); ctx->GSGetConstantBuffers(0, 4, s.gcb); ctx->PSGetConstantBuffers(0, 4, s.pcb); ctx->VSGetShaderResources(0, 4, s.vsrv); ctx->GSGetShaderResources(0, 4, s.gsrv); ctx->PSGetShaderResources(0, 8, s.psrv);
    ctx->VSGetSamplers(0, 4, s.vsm); ctx->GSGetSamplers(0, 4, s.gsm); ctx->PSGetSamplers(0, 4, s.psm);
    ctx->OMGetRenderTargets(2, s.rtv, &s.dsv); ctx->OMGetBlendState(&s.bs, s.factor, &s.mask); ctx->OMGetDepthStencilState(&s.dss, &s.ref); ctx->RSGetState(&s.rs); ctx->RSGetViewports(&s.vpCount, s.vp); ctx->RSGetScissorRects(&s.scCount, s.sc);
    CapI("geometry shader", s.gs == gs.Get()); CapI("geometry shader's constant buffer 0", s.gcb[0] == gcb.Get()); CapI("geometry shader's view 0", s.gsrv[0] == srv.Get()); CapI("geometry shader's sampler 0", s.gsm[0] == s0.Get());
    CapI("vertex shader's constant buffer 1", s.vcb[1] == vcb.Get() && !s.vcb[0]); CapI("vertex shader's view 2", s.vsrv[2] == srv.Get()); CapI("vertex shader's sampler 1", s.vsm[1] == s1.Get());
    CapI("pixel shader's constant buffer 3", s.pcb[3] == pcb.Get()); CapI("pixel shader's view 5", s.psrv[5] == srv.Get() && !s.psrv[4]); CapI("pixel shader's sampler 2", s.psm[2] == s2.Get());
    CapI("hull and domain shaders are null", !s.hs && !s.ds); CapI("second vertex buffer is null", !s.vb[1]); CapI("index buffer", s.ib == ib.Get()); CapI("index buffer offset", s.ibOffset); CapI("second target is null", !s.rtv[1]); CapI("depth-stencil view", s.dsv == d.dsv.Get());
    CapI("viewports", s.vpCount); CapBytes("viewport values", s.vp, 2 * sizeof(D3D11_VIEWPORT)); CapI("scissor rectangles", s.scCount); CapBytes("scissor values", s.sc, 2 * sizeof(D3D11_RECT)); CapI("stencil reference", s.ref); CapBytes("blend factor", s.factor, sizeof s.factor);
    { UINT one = 1; D3D11_VIEWPORT v1[1]; ctx->RSGetViewports(&one, v1); CapI("RSGetViewports asked for one of two: count returned", one); CapBytes("RSGetViewports asked for one of two: the first", v1, sizeof v1); }
    // the pass in between
    ctx->ClearState();
    { ID3D11GeometryShader* g = nullptr; ctx->GSGetShader(&g, nullptr, nullptr); ID3D11Buffer* c = nullptr; ctx->GSGetConstantBuffers(0, 1, &c); ID3D11SamplerState* sm = nullptr; ctx->PSGetSamplers(2, 1, &sm); CapI("after ClearState: geometry shader, its constant buffer and a sampler are null", !g && !c && !sm); if (g) g->Release(); if (c) c->Release(); if (sm) sm->Release(); }
    { ColorPipe p(dev); p.Bind(ctx); SetRT(ctx, other.rtv.Get()); Viewport(ctx, 16, 16); ColorPipe::DrawQuad(dev, ctx, -1, -1, 1, 1, 0, 0.5f, 0.25f, 1); }
    // put back
    ctx->IASetInputLayout(s.il); ctx->IASetVertexBuffers(0, 2, s.vb, s.stride, s.offset); ctx->IASetIndexBuffer(s.ib, s.ibFormat, s.ibOffset); ctx->IASetPrimitiveTopology(s.top);
    ctx->VSSetShader(s.vs, nullptr, 0); ctx->GSSetShader(s.gs, nullptr, 0); ctx->PSSetShader(s.ps, nullptr, 0); ctx->HSSetShader(s.hs, nullptr, 0); ctx->DSSetShader(s.ds, nullptr, 0);
    ctx->VSSetConstantBuffers(0, 4, s.vcb); ctx->GSSetConstantBuffers(0, 4, s.gcb); ctx->PSSetConstantBuffers(0, 4, s.pcb); ctx->VSSetShaderResources(0, 4, s.vsrv); ctx->GSSetShaderResources(0, 4, s.gsrv); ctx->PSSetShaderResources(0, 8, s.psrv);
    ctx->VSSetSamplers(0, 4, s.vsm); ctx->GSSetSamplers(0, 4, s.gsm); ctx->PSSetSamplers(0, 4, s.psm);
    ctx->OMSetRenderTargets(2, s.rtv, s.dsv); ctx->OMSetBlendState(s.bs, s.factor, s.mask); ctx->OMSetDepthStencilState(s.dss, s.ref); ctx->RSSetState(s.rs); ctx->RSSetViewports(s.vpCount, s.vp); ctx->RSSetScissorRects(s.scCount, s.sc);
    IUnknown* held[] = { s.il, s.vb[0], s.vb[1], s.ib, s.vs, s.gs, s.ps, s.hs, s.ds, s.rtv[0], s.rtv[1], s.dsv, s.bs, s.dss, s.rs }; for (IUnknown* x : held) if (x) x->Release();
    for (auto* x : s.vcb) if (x) x->Release(); for (auto* x : s.gcb) if (x) x->Release(); for (auto* x : s.pcb) if (x) x->Release(); for (auto* x : s.vsrv) if (x) x->Release(); for (auto* x : s.gsrv) if (x) x->Release(); for (auto* x : s.psrv) if (x) x->Release();
    for (auto* x : s.vsm) if (x) x->Release(); for (auto* x : s.gsm) if (x) x->Release(); for (auto* x : s.psm) if (x) x->Release();
    ctx->Draw(5, 0); SetRT(ctx, nullptr); ctx->GSSetShader(nullptr, nullptr, 0);
    { UINT nv = 7, ns = 7; ctx->RSGetViewports(&nv, nullptr); ctx->RSGetScissorRects(&ns, nullptr); CapI("RSGetViewports without an array: count", nv); CapI("RSGetScissorRects without an array: count", ns); UINT one = 1; D3D11_RECT r1[1]; ctx->RSGetScissorRects(&one, r1); CapI("RSGetScissorRects asked for one of two: count returned", one); }
    CapTex(dev, ctx, "drawn with the state put back", t.tex.Get(), 1); CapTex(dev, ctx, "the pass in between", other.tex.Get()); CapDepth(dev, ctx, "stencil written with the reference put back", d.stencil.Get(), 64, 64, true);
}

static ComPtr<ID3D11Texture2D> BcTex(D dev, DXGI_FORMAT f, UINT w, UINT h, UINT mips, UINT seed, D3D11_USAGE usage = D3D11_USAGE_DEFAULT, UINT cpu = 0)
{
    std::vector<std::vector<unsigned char>> levels; std::vector<D3D11_SUBRESOURCE_DATA> init(mips);
    for (UINT i = 0; i < mips; ++i) { UINT pitch; levels.push_back(BcLevel(f, std::max(1u, w >> i), std::max(1u, h >> i), seed + i, pitch)); init[i].SysMemPitch = pitch; init[i].SysMemSlicePitch = (UINT)levels.back().size(); }
    for (UINT i = 0; i < mips; ++i) init[i].pSysMem = levels[i].data();
    return Tex2D(dev, w, h, f, usage == D3D11_USAGE_STAGING ? 0 : D3D11_BIND_SHADER_RESOURCE, mips, 1, init.data(), usage, cpu);
}
static std::vector<uint32_t> Volume(UINT w, UINT h, UINT dp, UINT seed) { std::vector<uint32_t> v((size_t)w * h * dp); for (UINT z = 0; z < dp; ++z) for (UINT y = 0; y < h; ++y) for (UINT x = 0; x < w; ++x) v[((size_t)z * h + y) * w + x] = Px(x, y, seed + z * 7); return v; }
static void S19h_UpdateSubresourceEveryKindWithBoxes(D dev, C ctx)
{
    const DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM;
    {   // 3D: whole levels, then a box of two depth slices from memory with wider pitches
        auto tex = Tex3D(dev, 8, 8, 4, f, D3D11_BIND_SHADER_RESOURCE, 2); auto l0 = Volume(8, 8, 4, 1), l1 = Volume(4, 4, 2, 50);
        ctx->UpdateSubresource(tex.Get(), 0, nullptr, l0.data(), 32, 256); ctx->UpdateSubresource(tex.Get(), 1, nullptr, l1.data(), 16, 64);
        auto part = Volume(6, 4, 2, 90); D3D11_BOX b = { 2, 3, 1, 7, 6, 3 }; ctx->UpdateSubresource(tex.Get(), 0, &b, part.data(), 24, 96);   // 5 x 3 x 2 out of rows of 6 and slices of 4 rows
        CapRaw(dev, ctx, "3D level 0", tex.Get(), 0, 32, 8, 4); CapRaw(dev, ctx, "3D level 1", tex.Get(), 1, 16, 4, 2);
    }
    for (int k = 0; k < 2; ++k) {   // block-compressed: whole levels and a box of whole blocks
        const DXGI_FORMAT bf = k ? DXGI_FORMAT_BC3_UNORM : DXGI_FORMAT_BC1_UNORM; const UINT bs = k ? 16u : 8u; auto tex = Tex2D(dev, 16, 16, bf, D3D11_BIND_SHADER_RESOURCE, 3);
        for (UINT mip = 0; mip < 3; ++mip) { UINT pitch; auto lv = BcLevel(bf, 16u >> mip, 16u >> mip, 3 + mip + k * 10, pitch); ctx->UpdateSubresource(tex.Get(), mip, nullptr, lv.data(), pitch, 0); }
        UINT pitch; auto part = BcLevel(bf, 8, 4, 9 + k, pitch); D3D11_BOX b = { 4, 8, 0, 12, 12, 1 }; ctx->UpdateSubresource(tex.Get(), 0, &b, part.data(), pitch, 0);
        for (UINT mip = 0; mip < 3; ++mip) CapRaw(dev, ctx, Fmt("%s level %u", k ? "BC3" : "BC1", mip), tex.Get(), mip, std::max(1u, 4u >> mip) * bs, std::max(1u, 4u >> mip));
    }
    {   // one face of a cube map, its second level
        MipData m; Chain(m, 8, 8, 2, 6, 20); auto cube = Tex2D(dev, 8, 8, f, D3D11_BIND_SHADER_RESOURCE, 2, 6, m.Finish(), D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_TEXTURECUBE);
        MipData u; u.Add(2, 3, 99, 2); D3D11_BOX b = { 1, 0, 0, 3, 3, 1 }; ctx->UpdateSubresource(cube.Get(), D3D11CalcSubresource(1, 3, 2), &b, u.levels[0].data(), u.pitch[0], 0);
        CapTex(dev, ctx, "cube face 3 level 1", cube.Get(), 0, D3D11CalcSubresource(1, 3, 2)); CapTex(dev, ctx, "cube face 2 level 1 (untouched)", cube.Get(), 0, D3D11CalcSubresource(1, 2, 2));
    }
    {   // a staging texture: Direct3D 11 leaves it as it was
        MipData si; Chain(si, 16, 8, 2, 1, 44); auto st = Tex2D(dev, 16, 8, f, 0, 2, 1, si.Finish(), D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE); MipData m0, m1, pt; m0.Add(16, 8, 31, 2); m1.Add(8, 4, 32); pt.Add(6, 3, 33, 1);
        ctx->UpdateSubresource(st.Get(), 0, nullptr, m0.levels[0].data(), m0.pitch[0], 0); ctx->UpdateSubresource(st.Get(), 1, nullptr, m1.levels[0].data(), m1.pitch[0], 0);
        D3D11_BOX b = { 5, 2, 0, 11, 5, 1 }; ctx->UpdateSubresource(st.Get(), 0, &b, pt.levels[0].data(), pt.pitch[0], 0);
        CapRaw(dev, ctx, "staging texture level 0", st.Get(), 0, 64, 8); CapRaw(dev, ctx, "staging texture level 1", st.Get(), 1, 32, 4);
    }
    {   // buffers
        unsigned char init[64], patch[16], whole[64]; for (int i = 0; i < 64; ++i) { init[i] = (unsigned char)i; whole[i] = (unsigned char)(200 - i); } for (int i = 0; i < 16; ++i) patch[i] = (unsigned char)(0xa0 + i);
        auto vb = Buf(dev, 64, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, init); D3D11_BOX b0 = { 20, 0, 0, 36, 1, 1 }; ctx->UpdateSubresource(vb.Get(), 0, &b0, patch, 0, 0); CapBuf(dev, ctx, "vertex buffer, bytes 20..35 written", vb.Get());
        auto ub = Buf(dev, 64, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE, 0, init, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS); D3D11_BOX b1 = { 8, 0, 0, 24, 1, 1 }; ctx->UpdateSubresource(ub.Get(), 0, &b1, patch, 0, 0); CapBuf(dev, ctx, "buffer with views, bytes 8..23 written", ub.Get());
        auto sb = Buf(dev, 64, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, init); D3D11_BOX b2 = { 40, 0, 0, 56, 1, 1 }; ctx->UpdateSubresource(sb.Get(), 0, &b2, patch, 0, 0); CapBuf(dev, ctx, "staging buffer: not written by UpdateSubresource", sb.Get());
        auto cb = Buf(dev, 64, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, init); ctx->UpdateSubresource(cb.Get(), 0, nullptr, whole, 0, 0); CapBuf(dev, ctx, "constant buffer, all written", cb.Get());
    }
}

static void S19i_CopySubresourceRegionEveryKindWithBoxes(D dev, C ctx)
{
    const DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM; const UINT RW = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
    auto staging2D = [&](UINT w, UINT h, UINT seed) { MipData m; m.Add(w, h, seed); return Tex2D(dev, w, h, f, 0, 1, 1, m.Finish(), D3D11_USAGE_STAGING, RW); };
    auto vol = [&](UINT seed, D3D11_USAGE usage) { auto v = Volume(8, 8, 4, seed); D3D11_SUBRESOURCE_DATA i = { v.data(), 32, 256 }; return Tex3D(dev, 8, 8, 4, f, usage == D3D11_USAGE_STAGING ? 0 : D3D11_BIND_SHADER_RESOURCE, 1, &i, usage, usage == D3D11_USAGE_STAGING ? RW : 0); };
    {   // 3D to 3D: a box of two depth slices
        auto src = vol(1, D3D11_USAGE_DEFAULT), dst = vol(100, D3D11_USAGE_DEFAULT); D3D11_BOX b = { 1, 2, 1, 6, 7, 3 }; ctx->CopySubresourceRegion(dst.Get(), 0, 2, 0, 2, src.Get(), 0, &b); CapRaw(dev, ctx, "3D to 3D", dst.Get(), 0, 32, 8, 4);
    }
    {   // a level of an array slice into a cube face; and within one texture, from one subresource to another
        MipData s; Chain(s, 16, 16, 2, 3, 50); auto src = Tex2D(dev, 16, 16, f, D3D11_BIND_SHADER_RESOURCE, 2, 3, s.Finish()); MipData c; Chain(c, 8, 8, 1, 6, 70); auto cube = Tex2D(dev, 8, 8, f, D3D11_BIND_SHADER_RESOURCE, 1, 6, c.Finish(), D3D11_USAGE_DEFAULT, 0, D3D11_RESOURCE_MISC_TEXTURECUBE);
        D3D11_BOX b = { 2, 2, 0, 8, 6, 1 }; ctx->CopySubresourceRegion(cube.Get(), 4, 1, 3, 0, src.Get(), D3D11CalcSubresource(1, 2, 2), &b);
        D3D11_BOX b2 = { 8, 8, 0, 16, 16, 1 }; ctx->CopySubresourceRegion(src.Get(), D3D11CalcSubresource(1, 0, 2), 0, 0, 0, src.Get(), D3D11CalcSubresource(0, 1, 2), &b2);
        CapTex(dev, ctx, "cube face 4", cube.Get(), 0, 4); CapTex(dev, ctx, "cube face 3 (untouched)", cube.Get(), 0, 3); CapTex(dev, ctx, "slice 0 level 1, copied from slice 1 level 0 of the same texture", src.Get(), 0, 1);
    }
    for (int k = 0; k < 2; ++k) {   // block-compressed: a box of blocks, a whole small level, and into and out of staging
        const DXGI_FORMAT bf = k ? DXGI_FORMAT_BC3_UNORM : DXGI_FORMAT_BC1_UNORM; const UINT bs = k ? 16u : 8u; const char* n = k ? "BC3" : "BC1";
        auto src = BcTex(dev, bf, 16, 16, 3, 5 + k * 20), dst = BcTex(dev, bf, 16, 16, 3, 60 + k * 20);
        D3D11_BOX b = { 4, 4, 0, 12, 12, 1 }; ctx->CopySubresourceRegion(dst.Get(), 0, 8, 0, 0, src.Get(), 0, &b); ctx->CopySubresourceRegion(dst.Get(), 2, 0, 0, 0, src.Get(), 2, nullptr); ctx->CopySubresourceRegion(dst.Get(), 1, 4, 4, 0, src.Get(), 2, nullptr);
        for (UINT mip = 0; mip < 3; ++mip) CapRaw(dev, ctx, Fmt("%s level %u", n, mip), dst.Get(), mip, std::max(1u, 4u >> mip) * bs, std::max(1u, 4u >> mip));
        auto st = BcTex(dev, bf, 16, 16, 1, 90 + k, D3D11_USAGE_STAGING, RW), st2 = BcTex(dev, bf, 16, 16, 1, 95 + k, D3D11_USAGE_STAGING, RW); D3D11_BOX b3 = { 0, 0, 0, 8, 4, 1 }, b4 = { 8, 0, 0, 16, 8, 1 };
        ctx->CopySubresourceRegion(st.Get(), 0, 4, 8, 0, src.Get(), 0, &b3); ctx->CopySubresourceRegion(st2.Get(), 0, 0, 8, 0, st.Get(), 0, &b4); ctx->CopySubresourceRegion(dst.Get(), 0, 0, 12, 0, st2.Get(), 0, &b3);
        CapRaw(dev, ctx, Fmt("%s staging, written from the GPU texture", n), st.Get(), 0, 4 * bs, 4); CapRaw(dev, ctx, Fmt("%s staging, written from the other staging texture", n), st2.Get(), 0, 4 * bs, 4); CapRaw(dev, ctx, Fmt("%s level 0 after the copy from staging", n), dst.Get(), 0, 4 * bs, 4);
    }
    {   // typeless to typed of the same family
        MipData a, b; a.Add(8, 8, 11); b.Add(8, 8, 12); auto src = Tex2D(dev, 8, 8, DXGI_FORMAT_R8G8B8A8_TYPELESS, D3D11_BIND_SHADER_RESOURCE, 1, 1, a.Finish()), dst = Tex2D(dev, 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, D3D11_BIND_SHADER_RESOURCE, 1, 1, b.Finish());
        D3D11_BOX box = { 1, 1, 0, 6, 5, 1 }; ctx->CopySubresourceRegion(dst.Get(), 0, 3, 2, 0, src.Get(), 0, &box); CapTex(dev, ctx, "typeless into sRGB", dst.Get());
    }
    {   // staging on either side and on both, each with a box
        MipData a, g; a.Add(16, 16, 90); g.Add(16, 16, 93); auto gpu = Tex2D(dev, 16, 16, f, D3D11_BIND_SHADER_RESOURCE, 1, 1, a.Finish()), gpu2 = Tex2D(dev, 16, 16, f, D3D11_BIND_SHADER_RESOURCE, 1, 1, g.Finish()); auto st1 = staging2D(16, 16, 91), st2 = staging2D(16, 16, 92);
        D3D11_BOX b = { 2, 3, 0, 10, 9, 1 }, b2 = { 0, 6, 0, 8, 12, 1 };
        ctx->CopySubresourceRegion(st1.Get(), 0, 4, 1, 0, gpu.Get(), 0, &b); ctx->CopySubresourceRegion(st2.Get(), 0, 0, 6, 0, st1.Get(), 0, &b); ctx->CopySubresourceRegion(gpu2.Get(), 0, 8, 8, 0, st2.Get(), 0, &b2);
        CapRaw(dev, ctx, "staging written from the GPU texture", st1.Get(), 0, 64, 16); CapRaw(dev, ctx, "staging written from the other staging texture", st2.Get(), 0, 64, 16); CapTex(dev, ctx, "GPU texture written from staging", gpu2.Get());
    }
    {   // 3D staging to 3D staging, and to the GPU
        auto a = vol(30, D3D11_USAGE_STAGING), b = vol(130, D3D11_USAGE_STAGING), g = vol(160, D3D11_USAGE_DEFAULT); D3D11_BOX box = { 0, 0, 1, 4, 4, 3 };
        ctx->CopySubresourceRegion(b.Get(), 0, 4, 4, 0, a.Get(), 0, &box); ctx->CopySubresourceRegion(g.Get(), 0, 1, 1, 2, b.Get(), 0, &box);
        CapRaw(dev, ctx, "3D staging to 3D staging", b.Get(), 0, 32, 8, 4); CapRaw(dev, ctx, "3D staging to the GPU", g.Get(), 0, 32, 8, 4);
    }
    {   // buffers: a region between GPU buffers, then through a staging buffer both ways
        unsigned char ia[64], ib[64], ic[64]; for (int i = 0; i < 64; ++i) { ia[i] = (unsigned char)i; ib[i] = (unsigned char)(0x80 + i); ic[i] = (unsigned char)(0x40 + i); }
        auto A = Buf(dev, 64, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, ia), B = Buf(dev, 64, D3D11_USAGE_DEFAULT, D3D11_BIND_INDEX_BUFFER, 0, ib), Sb = Buf(dev, 64, D3D11_USAGE_STAGING, 0, RW, ic);
        D3D11_BOX box = { 8, 0, 0, 24, 1, 1 }, head = { 0, 0, 0, 16, 1, 1 }; ctx->CopySubresourceRegion(B.Get(), 0, 40, 0, 0, A.Get(), 0, &box); ctx->CopySubresourceRegion(Sb.Get(), 0, 4, 0, 0, A.Get(), 0, &box); ctx->CopySubresourceRegion(B.Get(), 0, 0, 0, 0, Sb.Get(), 0, &head);
        CapBuf(dev, ctx, "GPU buffer after the copies", B.Get()); CapBuf(dev, ctx, "staging buffer after the copy", Sb.Get());
    }
}

static void S19j_StagingMapReadWriteAndDoNotWait(D dev, C ctx)
{
    const DXGI_FORMAT f = DXGI_FORMAT_R8G8B8A8_UNORM; const UINT RW = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
    auto st = Tex2D(dev, 32, 16, f, 0, 2, 1, nullptr, D3D11_USAGE_STAGING, RW), back = Tex2D(dev, 32, 16, f, 0, 2, 1, nullptr, D3D11_USAGE_STAGING, RW); auto gpu = Tex2D(dev, 32, 16, f, D3D11_BIND_SHADER_RESOURCE, 2);
    auto rows = [](const D3D11_MAPPED_SUBRESOURCE& m, UINT w, UINT h) { std::vector<unsigned char> px; for (UINT y = 0; y < h; ++y) { const unsigned char* p = (const unsigned char*)m.pData + (size_t)y * m.RowPitch; px.insert(px.end(), p, p + (size_t)w * 4); } return px; };
    auto read = [&](const char* name, ID3D11Texture2D* tex, UINT sub, UINT w, UINT h) { D3D11_MAPPED_SUBRESOURCE m = {}; HR(ctx->Map(tex, sub, D3D11_MAP_READ, 0, &m)); auto px = rows(m, w, h); ctx->Unmap(tex, sub); CapBytes(name, px.data(), px.size()); };
    FillStaging(ctx, st.Get(), 0, 32, 16, 3); FillStaging(ctx, st.Get(), 1, 16, 8, 4); read("written with Map(WRITE): level 0", st.Get(), 0, 32, 16); read("written with Map(WRITE): level 1", st.Get(), 1, 16, 8);
    { D3D11_MAPPED_SUBRESOURCE m = {}; HR(ctx->Map(st.Get(), 0, D3D11_MAP_READ_WRITE, 0, &m)); for (UINT y = 0; y < 16; ++y) { uint32_t* row = (uint32_t*)((unsigned char*)m.pData + (size_t)y * m.RowPitch); for (UINT x = 0; x < 32; ++x) row[x] = ~row[x]; } ctx->Unmap(st.Get(), 0); }
    read("every texel inverted through Map(READ_WRITE)", st.Get(), 0, 32, 16);
    // to the GPU and back into another staging texture, which is then asked for without waiting
    ctx->CopyResource(gpu.Get(), st.Get()); ctx->CopyResource(back.Get(), gpu.Get());
    { D3D11_MAPPED_SUBRESOURCE m = {}; HRESULT hr = DXGI_ERROR_WAS_STILL_DRAWING; int tries = 0; for (; tries < 5000 && hr == DXGI_ERROR_WAS_STILL_DRAWING; ++tries) { hr = ctx->Map(back.Get(), 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m); if (hr == DXGI_ERROR_WAS_STILL_DRAWING) Sleep(1); }
      Note("Map(DO_NOT_WAIT) answered 0x%08lx after %d calls", (unsigned long)hr, tries); CapI("Map(READ, DO_NOT_WAIT) reaches S_OK", hr == S_OK); if (hr == S_OK) { auto px = rows(m, 32, 16); ctx->Unmap(back.Get(), 0); CapBytes("read after the round trip through the GPU", px.data(), px.size()); } }
    read("level 1 after the round trip", back.Get(), 1, 16, 8);
    // a write right after the GPU copied into the texture: the rows not written keep what the GPU copied
    FillStaging(ctx, st.Get(), 0, 32, 16, 9); ctx->CopyResource(gpu.Get(), st.Get()); ctx->CopyResource(back.Get(), gpu.Get());
    { D3D11_MAPPED_SUBRESOURCE m = {}; HR(ctx->Map(back.Get(), 0, D3D11_MAP_WRITE, 0, &m)); for (UINT y = 0; y < 4; ++y) { uint32_t* row = (uint32_t*)((unsigned char*)m.pData + (size_t)y * m.RowPitch); for (UINT x = 0; x < 32; ++x) row[x] = 0x11223344; } ctx->Unmap(back.Get(), 0); }
    read("a GPU copy, then four rows written through Map(WRITE)", back.Get(), 0, 32, 16);
    {   // a staging buffer
        unsigned char init[64]; for (int i = 0; i < 64; ++i) init[i] = (unsigned char)(i * 3); auto sb = Buf(dev, 64, D3D11_USAGE_STAGING, 0, RW, init); D3D11_MAPPED_SUBRESOURCE m = {};
        HR(ctx->Map(sb.Get(), 0, D3D11_MAP_READ_WRITE, 0, &m)); for (int i = 0; i < 64; ++i) ((unsigned char*)m.pData)[i] ^= 0x5a; ctx->Unmap(sb.Get(), 0);
        HR(ctx->Map(sb.Get(), 0, D3D11_MAP_READ, 0, &m)); CapBytes("staging buffer after Map(READ_WRITE)", m.pData, 64); ctx->Unmap(sb.Get(), 0);
    }
    {   // a 3D staging texture
        auto s3 = Tex3D(dev, 4, 4, 3, f, 0, 1, nullptr, D3D11_USAGE_STAGING, RW); D3D11_MAPPED_SUBRESOURCE m = {}; HR(ctx->Map(s3.Get(), 0, D3D11_MAP_WRITE, 0, &m));
        for (UINT z = 0; z < 3; ++z) for (UINT y = 0; y < 4; ++y) for (UINT x = 0; x < 4; ++x) *(uint32_t*)((unsigned char*)m.pData + (size_t)z * m.DepthPitch + (size_t)y * m.RowPitch + x * 4) = Px(x, y, 40 + z);
        ctx->Unmap(s3.Get(), 0); CapRaw(dev, ctx, "3D staging written with Map(WRITE), copied and read", s3.Get(), 0, 16, 4, 3);
    }
}

// =====================================================================================================================
// draw packets (rhi\native\f4geo.h, n11_geo.h): the game's command-buffer replay, issued as Direct3D 11 calls on
// Direct3D 11 and as packets on n11. Around each run there are ordinary draws that use the state the run left.
// =====================================================================================================================
static const char* kGeoSrc = R"(
cbuffer Frame : register(b0) { float4 frameScale; };
cbuffer Geom : register(b2) { float4 rect; float4 tintV; };
cbuffer BonesPrev : register(b9) { float4 bonePrev[2]; };
cbuffer Bones : register(b10) { float4 boneCur[2]; };
struct GV { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 col : COLOR0; };
float4 Place(float2 p) { return float4((rect.xy + p * rect.zw) * frameScale.xy + frameScale.zw, 0.5, 1); }
GV VSGeo(float2 p : POSITION, float2 uv : TEXCOORD0) { GV o; o.pos = Place(p); o.uv = uv; o.col = tintV; return o; }
GV VSGeoSkin(float2 p : POSITION, float2 uv : TEXCOORD0) { GV o; o.pos = Place(p * boneCur[0].xy); o.uv = uv; o.col = tintV * boneCur[1] + bonePrev[1]; return o; }
GV VSGeoDyn(float2 p : POSITION, float2 uv : TEXCOORD0, float4 c : COLOR0) { GV o; o.pos = Place(p); o.uv = uv; o.col = tintV * c; return o; }
Buffer<float4> vsColours : register(t4);
GV VSGeoId(uint id : SV_VertexID) { GV o; float2 p = float2(id == 1 || id == 4 || id == 5, id == 2 || id == 3 || id == 5); o.pos = Place(p); o.uv = p; o.col = tintV * vsColours.Load(id % 4); return o; }
cbuffer Mat : register(b2) { float4 matTint; };
cbuffer PFrame : register(b12) { float4 frameAdd; };
Texture2D t0 : register(t0); Texture2D t1 : register(t1); Texture2D t5 : register(t5);
SamplerState s0 : register(s0); SamplerState s1 : register(s1);
float4 PSGeo(GV i) : SV_Target { float4 c = t0.Sample(s0, i.uv) * 0.6 + t1.Sample(s1, i.uv * 3) * 0.4; return float4((c * matTint * i.col + frameAdd + t5.Sample(s0, i.uv) * 0.1).rgb, 0.7); }
)";
// One object of a run: what a command of the game's command buffer holds.
struct GeoObj {
    float vs[8] = {}; ID3D11Buffer* psCb = nullptr;
    UINT texCount = 0, texSlot[4] = {}; ID3D11ShaderResourceView* tex[4] = {}; ID3D11SamplerState* samp[4] = {};
    UINT resCount = 0, resStage[2] = {}, resSlot[2] = {}; ID3D11ShaderResourceView* res[2] = {};
    ID3D11InputLayout* layout = nullptr; ID3D11BlendState* blend = nullptr; int raster = 0, depth = 0; UINT stencilRef = 0;
    ID3D11Buffer* vb = nullptr; UINT vbOffset = 0, vbStride = 16; ID3D11Buffer* vb1 = nullptr; UINT vb1Offset = 0, vb1Stride = 16; ID3D11Buffer* ib = nullptr; UINT ibOffset = 0;
    UINT drawCount = 1, count[10] = { 6 }, start[10] = {};
    float bones[16] = {}; UINT boneBytes = 0;   // boneBytes for each half: current, then previous
};
struct GeoScene {
    C ctx = nullptr; bool packets = false, indexed = true; ID3D11Buffer* vsPool = nullptr; ID3D11Buffer* bonePool = nullptr; ID3D11Buffer* bonePrevPool[2] = {};
    ID3D11RasterizerState* raster[4] = {}; ID3D11DepthStencilState* depth[4] = {}; int rasterNow = -1, depthNow = -1; UINT refNow = 0;
};
static const float kGeoBlendFactor[4] = { 0.5f, 0.25f, 0.75f, 1 };
// The loop of Renderer::ProcessCommandBuffer (src\f4staging\f4blk_141d10000_3_o2.cpp): the same calls in the same order
// with the same filters, or one packet per object. `before` runs ahead of each object (things the game does inside the
// loop that are not bindings: waits that copy, maps).
static void GeoReplay(GeoScene& s, std::vector<GeoObj>& objs, const std::function<void(size_t)>& before = nullptr)
{
    C ctx = s.ctx; const bool bones = !objs.empty() && objs[0].boneBytes;
    if (bones) ctx->VSSetConstantBuffers(10, 1, &s.bonePool);
    ctx->VSSetConstantBuffers(2, 1, &s.vsPool);
    ID3D11SamplerState* lastSampler[16] = {}; ID3D11InputLayout* lastLayout = nullptr; ID3D11BlendState* lastBlend = nullptr; int raster = s.rasterNow, depth = s.depthNow; UINT ref = s.refNow;
    if (s.packets) { F4GeoRun run = { 1, s.indexed ? 1u : 0u, ctx, kGeoBlendFactor }; if (!N11_GeoBegin(&run)) Fail("N11_GeoBegin answered 0"); }
    for (size_t k = 0; k < objs.size(); ++k) {
        if (before) before(k);
        const GeoObj& o = objs[k];
        if (s.packets) {
            F4GeoDraw p; memset(&p, 0, offsetof(F4GeoDraw, res));
            if (bones) { p.bonesCur = o.bones; p.bonesPrev = (const char*)o.bones + o.boneBytes; p.boneBytes = o.boneBytes; p.bonesPrevBuffer = s.bonePrevPool[k & 1]; }
            p.vsGeom = o.vs; p.vsGeomBytes = sizeof o.vs; if (o.psCb) { p.psGeom = o.psCb; p.set |= F4GEO_SET_PS_B2; }
            for (UINT i = 0; i < o.texCount; ++i) { p.tex[i].srv = o.tex[i]; p.tex[i].sampler = o.samp[i]; p.tex[i].slot = o.texSlot[i]; } p.texCount = o.texCount;
            for (UINT i = 0; i < o.resCount; ++i) { p.res[i].srv = o.res[i]; p.res[i].stage = o.resStage[i]; p.res[i].slot = o.resSlot[i]; } p.resCount = o.resCount;
            if (o.blend != lastBlend) { lastBlend = o.blend; p.blend = o.blend; p.set |= F4GEO_SET_BLEND; }
            if (o.raster != raster) { raster = o.raster; p.raster = s.raster[raster]; p.set |= F4GEO_SET_RASTER; }
            if (o.depth != depth || o.stencilRef != ref) { depth = o.depth; ref = o.stencilRef; p.depthStencil = s.depth[depth]; p.stencilRef = ref; p.set |= F4GEO_SET_DEPTH; }
            if (o.vb1) { p.vb0 = o.vb; p.vbOffset0 = o.vbOffset; p.vbStride0 = o.vbStride; p.vb1 = o.vb1; p.vbOffset1 = o.vb1Offset; p.vbStride1 = o.vb1Stride; }
            else if (s.indexed) { p.vb0 = o.vb; p.vbOffset0 = o.vbOffset; p.vbStride0 = o.vbStride; }
            if (s.indexed) { if (o.layout != lastLayout) { lastLayout = o.layout; p.inputLayout = o.layout; p.set |= F4GEO_SET_LAYOUT; } p.ib = o.ib; p.ibFormat = DXGI_FORMAT_R16_UINT; p.ibOffset = o.ibOffset; p.set |= F4GEO_SET_IB; p.startIndex = o.start; }
            else { lastLayout = nullptr; p.set |= F4GEO_SET_LAYOUT | F4GEO_SET_IB; }
            p.drawCount = o.drawCount; p.indexCount = o.count;
            N11_GeoDraw(&p);
            continue;
        }
        if (bones) {
            ID3D11Buffer* prev = s.bonePrevPool[k & 1]; Discard(ctx, prev, (const char*)o.bones + o.boneBytes, o.boneBytes); ctx->VSSetConstantBuffers(9, 1, &prev);
            Discard(ctx, s.bonePool, o.bones, o.boneBytes);
        }
        Discard(ctx, s.vsPool, o.vs, sizeof o.vs);
        if (o.psCb) ctx->PSSetConstantBuffers(2, 1, &o.psCb);
        for (UINT i = 0; i < o.texCount; ++i) { ctx->PSSetShaderResources(o.texSlot[i], 1, &o.tex[i]); if (lastSampler[o.texSlot[i]] != o.samp[i]) { lastSampler[o.texSlot[i]] = o.samp[i]; ctx->PSSetSamplers(o.texSlot[i], 1, &o.samp[i]); } }
        for (UINT i = 0; i < o.resCount; ++i) { if (o.resStage[i] == 0) ctx->VSSetShaderResources(o.resSlot[i], 1, &o.res[i]); else if (o.resStage[i] == 1) ctx->PSSetShaderResources(o.resSlot[i], 1, &o.res[i]); }
        if (o.blend != lastBlend) { lastBlend = o.blend; ctx->OMSetBlendState(o.blend, kGeoBlendFactor, 0xffffffffu); }
        if (o.raster != raster) { raster = o.raster; ctx->RSSetState(s.raster[raster]); }
        if (o.depth != depth || o.stencilRef != ref) { depth = o.depth; ref = o.stencilRef; ctx->OMSetDepthStencilState(s.depth[depth], ref); }
        if (o.vb1) { ID3D11Buffer* b[2] = { o.vb, o.vb1 }; UINT st[2] = { o.vbStride, o.vb1Stride }, off[2] = { o.vbOffset, o.vb1Offset }; ctx->IASetVertexBuffers(0, 2, b, st, off); }
        else if (s.indexed) ctx->IASetVertexBuffers(0, 1, &o.vb, &o.vbStride, &o.vbOffset);
        else ctx->IASetVertexBuffers(0, 0, nullptr, nullptr, nullptr);
        if (s.indexed) {
            if (o.layout != lastLayout) { lastLayout = o.layout; ctx->IASetInputLayout(o.layout); }
            ctx->IASetIndexBuffer(o.ib, DXGI_FORMAT_R16_UINT, o.ibOffset);
            for (UINT i = 0; i < o.drawCount; ++i) if (o.count[i]) ctx->DrawIndexed(o.count[i], o.start[i], 0);
        } else {
            lastLayout = nullptr; ctx->IASetIndexBuffer(nullptr, DXGI_FORMAT_UNKNOWN, 0); ctx->IASetInputLayout(nullptr);
            for (UINT i = 0; i < o.drawCount; ++i) if (o.count[i]) ctx->Draw(o.count[i], 0);
        }
    }
    if (s.packets) N11_GeoEnd();
    s.rasterNow = raster; s.depthNow = depth; s.refNow = ref;
}
// What the context answers about its state, as positions in a list of known objects (so both devices can be compared).
static void GeoStateCaps(C ctx, const char* when, const std::vector<void*>& known)
{
    auto at = [&](IUnknown* p) -> long long { if (!p) return -2; long long r = -1; for (size_t i = 0; i < known.size(); ++i) if (known[i] == (void*)p) r = (long long)i; p->Release(); return r; };
    ID3D11ShaderResourceView* v[6] = {}; ctx->PSGetShaderResources(0, 6, v); for (int i = 0; i < 6; ++i) CapI(Fmt("%s: pixel t%d", when, i), at(v[i]));
    ID3D11ShaderResourceView* vv = nullptr; ctx->VSGetShaderResources(4, 1, &vv); CapI(Fmt("%s: vertex t4", when), at(vv));
    ID3D11SamplerState* sm[2] = {}; ctx->PSGetSamplers(0, 2, sm); CapI(Fmt("%s: sampler 0", when), at(sm[0])); CapI(Fmt("%s: sampler 1", when), at(sm[1]));
    ID3D11Buffer* b = nullptr; ctx->PSGetConstantBuffers(2, 1, &b); CapI(Fmt("%s: pixel b2", when), at(b));
    const UINT reg[3] = { 2, 9, 10 }; for (UINT r : reg) { b = nullptr; ctx->VSGetConstantBuffers(r, 1, &b); CapI(Fmt("%s: vertex b%u", when, r), at(b)); }
    ID3D11Buffer* vb[2] = {}; UINT st[2] = {}, off[2] = {}; ctx->IAGetVertexBuffers(0, 2, vb, st, off);
    for (int i = 0; i < 2; ++i) { const bool bound = vb[i] != nullptr; CapI(Fmt("%s: vertex buffer %d", when, i), at(vb[i])); if (bound) { CapI(Fmt("%s: stride %d", when, i), st[i]); CapI(Fmt("%s: offset %d", when, i), off[i]); } }
    DXGI_FORMAT f = DXGI_FORMAT_UNKNOWN; UINT ioff = 0; b = nullptr; ctx->IAGetIndexBuffer(&b, &f, &ioff); const bool hasIb = b != nullptr; CapI(Fmt("%s: index buffer", when), at(b)); if (hasIb) { CapI(Fmt("%s: index format", when), f); CapI(Fmt("%s: index offset", when), ioff); }
    ID3D11InputLayout* l = nullptr; ctx->IAGetInputLayout(&l); CapI(Fmt("%s: layout", when), at(l));
    ID3D11BlendState* bs = nullptr; float bf[4] = {}; UINT mask = 0; ctx->OMGetBlendState(&bs, bf, &mask); CapI(Fmt("%s: blend", when), at(bs)); CapBytes(Fmt("%s: blend factor", when), bf, sizeof bf); CapI(Fmt("%s: sample mask", when), mask);
    ID3D11DepthStencilState* ds = nullptr; UINT ref = 0; ctx->OMGetDepthStencilState(&ds, &ref); CapI(Fmt("%s: depth-stencil", when), at(ds)); CapI(Fmt("%s: stencil reference", when), ref);
    ID3D11RasterizerState* rs = nullptr; ctx->RSGetState(&rs); CapI(Fmt("%s: rasterizer", when), at(rs));
}
// Everything the three scenarios share: shaders, layouts, buffers, textures, states, targets.
struct GeoKit {
    Target t; DepthT d; ComPtr<ID3D11VertexShader> vs, vsSkin, vsDyn, vsId; ComPtr<ID3D11PixelShader> ps; ComPtr<ID3D11InputLayout> layout, layoutDyn;
    ComPtr<ID3D11Buffer> vbA, vbB, ib, vsPool, bonePool, bonePrev[2], frame, pframe, mat[5]; ComPtr<ID3D11ShaderResourceView> tex[7]; ComPtr<ID3D11SamplerState> samp[3];
    ComPtr<ID3D11BlendState> blend[3]; ComPtr<ID3D11RasterizerState> raster[3]; ComPtr<ID3D11DepthStencilState> depth[3]; ComPtr<ID3D11Texture2D> texRes[7];
    std::vector<void*> known; GeoScene s;
    GeoKit(D dev, C ctx, UINT w = 256, UINT h = 256)
    {
        t = MakeTarget(dev, w, h); d = MakeDepth(dev, w, h);
        vs = VS(dev, kGeoSrc, "VSGeo"); vsSkin = VS(dev, kGeoSrc, "VSGeoSkin"); vsDyn = VS(dev, kGeoSrc, "VSGeoDyn"); vsId = VS(dev, kGeoSrc, "VSGeoId"); ps = PS(dev, kGeoSrc, "PSGeo");
        const D3D11_INPUT_ELEMENT_DESC e[3] = { { "POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 }, { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0 }, { "COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 1, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 } };
        layout = Layout(dev, e, 2, kGeoSrc, "VSGeo"); layoutDyn = Layout(dev, e, 3, kGeoSrc, "VSGeoDyn");
        // vertices: three quads (unit square; uv scale 1, 2, 0.5) one after the other in each buffer; buffer B is mirrored in u
        float va[3][4][4], vbm[3][4][4]; const float sc[3] = { 1, 2, 0.5f };
        for (int q = 0; q < 3; ++q) for (int c = 0; c < 4; ++c) { float x = (float)(c & 1), y = (float)(c >> 1); float a[4] = { x, y, x * sc[q], y * sc[q] }, m[4] = { x, y, (1 - x) * sc[q], y * sc[q] }; memcpy(va[q][c], a, 16); memcpy(vbm[q][c], m, 16); }
        vbA = Buf(dev, sizeof va, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, va); vbB = Buf(dev, sizeof vbm, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, vbm);
        // indices: a quad, the same with the other winding, one triangle
        const uint16_t idx[18] = { 0, 1, 2, 2, 1, 3, 0, 2, 1, 2, 3, 1, 0, 1, 3, 0, 0, 0 }; ib = Buf(dev, sizeof idx, D3D11_USAGE_DEFAULT, D3D11_BIND_INDEX_BUFFER, 0, idx);
        vsPool = DynCB(dev, 32); bonePool = DynCB(dev, 32); bonePrev[0] = DynCB(dev, 32); bonePrev[1] = DynCB(dev, 32); frame = DynCB(dev, 16); pframe = DynCB(dev, 16);
        for (int i = 0; i < 5; ++i) { const float tint[4] = { 0.5f + 0.1f * i, 1.0f - 0.15f * i, 0.4f + 0.12f * i, 1 }; mat[i] = Buf(dev, 16, D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, tint); }
        for (int i = 0; i < 7; ++i) { MipData m; Chain(m, 8, 8, 1, 1, 300 + i * 11); texRes[i] = Tex2D(dev, 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 1, 1, m.Finish()); tex[i] = SRV(dev, texRes[i].Get()); }
        samp[0] = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_POINT, D3D11_TEXTURE_ADDRESS_WRAP); samp[1] = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_CLAMP); samp[2] = Samp(dev, D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_MIRROR);
        D3D11_BLEND_DESC alpha = BlendDesc(); alpha.RenderTarget[0].BlendEnable = TRUE; alpha.RenderTarget[0].SrcBlend = D3D11_BLEND_SRC_ALPHA; alpha.RenderTarget[0].DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        D3D11_BLEND_DESC fac = BlendDesc(); fac.RenderTarget[0].BlendEnable = TRUE; fac.RenderTarget[0].SrcBlend = D3D11_BLEND_BLEND_FACTOR; fac.RenderTarget[0].DestBlend = D3D11_BLEND_INV_BLEND_FACTOR;
        blend[1] = BS(dev, alpha); blend[2] = BS(dev, fac);
        D3D11_RASTERIZER_DESC sci = RSDesc(D3D11_CULL_NONE); sci.ScissorEnable = TRUE; raster[0] = RS(dev, RSDesc(D3D11_CULL_NONE)); raster[1] = RS(dev, RSDesc(D3D11_CULL_BACK)); raster[2] = RS(dev, sci);
        D3D11_DEPTH_STENCIL_DESC st = DSDesc(TRUE, D3D11_DEPTH_WRITE_MASK_ZERO, D3D11_COMPARISON_ALWAYS); st.StencilEnable = TRUE; st.FrontFace.StencilFunc = st.BackFace.StencilFunc = D3D11_COMPARISON_EQUAL;
        depth[0] = DS(dev, DSDesc(TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_LESS_EQUAL)); depth[1] = DS(dev, DSDesc(TRUE, D3D11_DEPTH_WRITE_MASK_ZERO, D3D11_COMPARISON_ALWAYS)); depth[2] = DS(dev, st);
        s.ctx = ctx; s.packets = AsN11(dev) != nullptr; s.vsPool = vsPool.Get(); s.bonePool = bonePool.Get(); s.bonePrevPool[0] = bonePrev[0].Get(); s.bonePrevPool[1] = bonePrev[1].Get();
        for (int i = 0; i < 3; ++i) { s.raster[i] = raster[i].Get(); s.depth[i] = depth[i].Get(); }
        IUnknown* all[] = { vbA.Get(), vbB.Get(), ib.Get(), vsPool.Get(), bonePool.Get(), bonePrev[0].Get(), bonePrev[1].Get(), frame.Get(), pframe.Get(), mat[0].Get(), mat[1].Get(), mat[2].Get(), mat[3].Get(), mat[4].Get(),
                            tex[0].Get(), tex[1].Get(), tex[2].Get(), tex[3].Get(), tex[4].Get(), tex[5].Get(), tex[6].Get(), samp[0].Get(), samp[1].Get(), samp[2].Get(), blend[1].Get(), blend[2].Get(),
                            raster[0].Get(), raster[1].Get(), raster[2].Get(), depth[0].Get(), depth[1].Get(), depth[2].Get(), layout.Get(), layoutDyn.Get() };
        for (IUnknown* u : all) known.push_back(u);
        // the technique's own state, set with Direct3D 11 calls as the game's SetupTechnique does
        Clear(ctx, t.rtv.Get(), 0.05f, 0.05f, 0.1f, 1); ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 3); SetRT(ctx, t.rtv.Get(), d.dsv.Get()); Viewport(ctx, (float)w, (float)h);
        D3D11_RECT sr = { 0, 0, 100, 90 }; ctx->RSSetScissorRects(1, &sr);
        ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->VSSetShader(vs.Get(), nullptr, 0); ctx->PSSetShader(ps.Get(), nullptr, 0);
        Frame(1, 1, 0, 0); Discard4(ctx, pframe.Get(), 0.02f, 0.03f, 0.04f, 0); ctx->VSSetConstantBuffers(0, 1, frame.GetAddressOf()); ctx->PSSetConstantBuffers(12, 1, pframe.GetAddressOf());
        ctx->PSSetShaderResources(5, 1, tex[6].GetAddressOf());
    }
    // where the unit square lands: scale and offset in units of the whole target
    void Frame(float sx, float sy, float ox, float oy) { Discard4(s.ctx, frame.Get(), 2 * sx, -2 * sy, -1 + 2 * ox, 1 - 2 * oy); }
    GeoObj Obj(int k, int cols, int rows)
    {
        GeoObj o; const float cw = 1.0f / cols, ch = 1.0f / rows; o.vs[0] = (k % cols) * cw + cw * 0.05f; o.vs[1] = (k / cols % rows) * ch + ch * 0.05f; o.vs[2] = cw * 0.9f; o.vs[3] = ch * 0.9f;
        o.vs[4] = 0.5f + 0.5f * ((k * 7) % 5) / 4.0f; o.vs[5] = 0.5f + 0.5f * ((k * 3) % 4) / 3.0f; o.vs[6] = 0.6f + 0.4f * (k % 3) / 2.0f; o.vs[7] = 1;
        o.psCb = mat[k % 5].Get(); o.texCount = 2; o.texSlot[0] = 0; o.texSlot[1] = 1; o.tex[0] = tex[k % 6].Get(); o.tex[1] = tex[(k / 2 + 3) % 6].Get(); o.samp[0] = samp[k % 3].Get(); o.samp[1] = samp[(k / 4) % 3].Get();
        o.layout = layout.Get(); o.vb = (k % 7 == 3) ? vbB.Get() : vbA.Get(); o.vbOffset = (k % 3) * 64; o.ib = ib.Get();
        return o;
    }
};

static void S20a_GeoPacketsMatchCalls(D dev, C ctx)
{
    GeoKit g(dev, ctx); std::vector<GeoObj> objs;
    for (int k = 0; k < 60; ++k) {
        GeoObj o = g.Obj(k, 10, 6);
        o.blend = g.blend[(k / 5) % 3].Get(); o.raster = (k / 3) % 3; o.depth = (k / 7) % 3; o.stencilRef = (k % 4 == 1) ? 2 : 3;   // stencil is 3 everywhere: reference 2 hides the object under depth state 2
        if (k % 6 == 2) o.ibOffset = 12;                                                                                           // the other winding: hidden where the rasterizer culls back faces
        if (k % 9 == 4) { o.drawCount = 3; o.count[0] = 3; o.start[0] = 0; o.count[1] = 0; o.start[1] = 0; o.count[2] = 3; o.start[2] = 3; }   // ranges, one of them empty
        if (k % 11 == 5) o.psCb = nullptr;                                                                                         // no constant buffer of its own: the one before stays
        if (k % 13 == 6) { o.texCount = 1; }                                                                                       // one texture: t1 stays
        if (k == 20) { o.drawCount = 1; o.count[0] = 0; }                                                                          // nothing to draw (the game sends no such command; the layer copes)
        objs.push_back(o);
    }
    // an ordinary draw first, which also leaves a state behind for the run to start from
    g.Frame(0.5f, 0.5f, 0, 0);
    { GeoObj o = g.Obj(0, 1, 1); ctx->IASetInputLayout(o.layout); ctx->IASetVertexBuffers(0, 1, &o.vb, &o.vbStride, &o.vbOffset); ctx->IASetIndexBuffer(o.ib, DXGI_FORMAT_R16_UINT, 0); ctx->RSSetState(g.raster[0].Get()); ctx->OMSetDepthStencilState(g.depth[1].Get(), 0);
      ctx->PSSetShaderResources(0, 1, g.tex[4].GetAddressOf()); ctx->PSSetShaderResources(1, 1, g.tex[5].GetAddressOf()); ctx->PSSetSamplers(0, 1, g.samp[1].GetAddressOf()); ctx->PSSetConstantBuffers(2, 1, g.mat[3].GetAddressOf());
      ctx->VSSetConstantBuffers(2, 1, g.vsPool.GetAddressOf()); Discard(ctx, g.vsPool.Get(), o.vs, sizeof o.vs); ctx->DrawIndexed(6, 0, 0); g.s.rasterNow = 0; g.s.depthNow = 1; g.s.refNow = 0; }
    GeoReplay(g.s, objs);
    GeoStateCaps(ctx, "after the first run", g.known);
    CapTex(dev, ctx, "background and the first run (top left)", g.t.tex.Get(), 1);
    // ordinary draws that take everything from what the run left: first nothing changed but where the frame puts it
    g.Frame(0.5f, 0.5f, 0.5f, 0); ctx->DrawIndexed(6, 0, 0);
    g.Frame(0.25f, 0.25f, 0.5f, 0.5f); ctx->PSSetShaderResources(1, 1, g.tex[2].GetAddressOf()); ctx->DrawIndexed(3, 0, 0);                 // one texture changed
    { float v[8] = { 0.1f, 0.1f, 0.8f, 0.8f, 1, 0.5f, 0.25f, 1 }; Discard(ctx, g.vsPool.Get(), v, sizeof v); g.Frame(0.25f, 0.25f, 0.75f, 0.5f); ctx->DrawIndexed(6, 0, 0); }   // new vertex constants
    CapTex(dev, ctx, "three ordinary draws after the run (right half)", g.t.tex.Get(), 1);
    // the same objects again, backwards, in a second run (the tables the list has are found again)
    std::vector<GeoObj> back(objs.rbegin(), objs.rend()); g.Frame(0.5f, 0.5f, 0, 0.5f);
    GeoReplay(g.s, back); GeoStateCaps(ctx, "after the second run", g.known);
    SetRT(ctx, nullptr); CapTex(dev, ctx, "second run (bottom left)", g.t.tex.Get(), 1);
}

static void S20b_GeoPacketsSkinnedDynamicNonIndexed(D dev, C ctx)
{
    GeoKit g(dev, ctx); ctx->RSSetState(g.raster[0].Get()); ctx->OMSetDepthStencilState(g.depth[1].Get(), 0); g.s.rasterNow = 0; g.s.depthNow = 1;
    // run 1: skinned (current bones to b10, previous bones to b9, whose buffer changes from object to object)
    std::vector<GeoObj> skinned;
    for (int k = 0; k < 12; ++k) { GeoObj o = g.Obj(k, 6, 2); o.depth = 1; o.boneBytes = 32; float b[16] = { 0.6f + 0.03f * k, 1.0f - 0.04f * k, 0, 0, 1, 0.9f, 0.8f, 1, 9, 9, 9, 9, 0.02f * k, 0.01f * k, 0.1f, 0 }; memcpy(o.bones, b, sizeof b); skinned.push_back(o); }
    ctx->VSSetShader(g.vsSkin.Get(), nullptr, 0); g.Frame(1, 0.25f, 0, 0); GeoReplay(g.s, skinned);
    GeoStateCaps(ctx, "after the skinned run", g.known);
    g.Frame(0.25f, 0.25f, 0.75f, 0.25f); ctx->DrawIndexed(6, 0, 0);   // an ordinary draw with the bones the run left in the two buffers
    CapTex(dev, ctx, "skinned run and a draw after it", g.t.tex.Get(), 1);
    // run 2: a second vertex stream from a dynamic buffer the game maps before each such object; every third object has one stream only
    auto dyn = Buf(dev, 64, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE); std::vector<GeoObj> two;
    for (int k = 0; k < 12; ++k) { GeoObj o = g.Obj(k + 5, 6, 2); o.depth = 1; o.layout = g.layoutDyn.Get(); if (k % 3 != 2) { o.vb1 = dyn.Get(); } two.push_back(o); }
    ctx->VSSetShader(g.vsDyn.Get(), nullptr, 0); g.Frame(1, 0.25f, 0, 0.25f);
    GeoReplay(g.s, two, [&](size_t k) { if (!two[k].vb1) return; float c[16]; for (int i = 0; i < 16; ++i) c[i] = 0.3f + 0.7f * (float)((k * 5 + i * 3) % 8) / 7.0f; Discard(ctx, dyn.Get(), c, sizeof c); });
    GeoStateCaps(ctx, "after the two-stream run", g.known);
    g.Frame(0.25f, 0.25f, 0.75f, 0.5f); ctx->DrawIndexed(6, 0, 0);
    CapTex(dev, ctx, "two-stream run and a draw after it", g.t.tex.Get(), 1);
    // run 3: not indexed, no vertex buffers, a buffer view for the vertex shader that changes between objects
    ComPtr<ID3D11ShaderResourceView> colours[2];
    for (int i = 0; i < 2; ++i) { float c[16]; for (int j = 0; j < 16; ++j) c[j] = i ? 0.4f + 0.6f * (float)(j % 5) / 4.0f : 1.0f - 0.5f * (float)(j % 3) / 2.0f; auto b = Buf(dev, sizeof c, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, c);
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {}; sd.Format = DXGI_FORMAT_R32G32B32A32_FLOAT; sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; sd.Buffer.NumElements = 4; colours[i] = SRV(dev, b.Get(), &sd); g.known.push_back(colours[i].Get()); }
    std::vector<GeoObj> plain;
    for (int k = 0; k < 12; ++k) { GeoObj o = g.Obj(k + 2, 6, 2); o.depth = 1; o.resCount = 1; o.resStage[0] = 0; o.resSlot[0] = 4; o.res[0] = colours[(k / 2) % 2].Get(); if (k == 7) { o.resCount = 2; o.resStage[1] = 1; o.resSlot[1] = 5; o.res[1] = g.tex[0].Get(); } plain.push_back(o); }
    ctx->VSSetShader(g.vsId.Get(), nullptr, 0); g.s.indexed = false; g.Frame(1, 0.25f, 0, 0.5f); GeoReplay(g.s, plain);
    GeoStateCaps(ctx, "after the run without indices", g.known);
    g.Frame(0.25f, 0.25f, 0.75f, 0.75f); ctx->Draw(6, 0);
    SetRT(ctx, nullptr); CapTex(dev, ctx, "run without indices and a draw after it", g.t.tex.Get(), 1);
}

// Inside a run the game may wait for an upload (which copies on this context), map a buffer, and the list may be submitted.
static void S20c_GeoPacketsInterruptedRuns(D dev, C ctx)
{
    GeoKit g(dev, ctx); ctx->RSSetState(g.raster[0].Get()); ctx->OMSetDepthStencilState(g.depth[1].Get(), 0); g.s.rasterNow = 0; g.s.depthNow = 1;
    std::vector<GeoObj> objs; for (int k = 0; k < 1500; ++k) { GeoObj o = g.Obj(k, 50, 30); o.depth = 1; o.blend = (k / 100) % 2 ? g.blend[1].Get() : nullptr; objs.push_back(o); }
    ComPtr<ID3D11Texture2D> tempTex; ComPtr<ID3D11ShaderResourceView> temp; auto stage = Tex2D(dev, 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 1, 1, nullptr, D3D11_USAGE_STAGING, D3D11_CPU_ACCESS_WRITE);
    auto vbCopy = Buf(dev, 192, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER); ctx->CopyResource(vbCopy.Get(), g.vbA.Get());
    GeoReplay(g.s, objs, [&](size_t k) {
        if (k == 100) ctx->Flush();                                                                                                     // the list is submitted in the middle of the run
        if (k == 200) { uint32_t px[64]; for (int i = 0; i < 64; ++i) px[i] = Px(i % 8, i / 8, 777); ctx->UpdateSubresource(g.texRes[2].Get(), 0, nullptr, px, 32, 256); }   // a texture later packets use gets new contents
        if (k == 300) { MipData m; Chain(m, 8, 8, 1, 1, 901); tempTex = Tex2D(dev, 8, 8, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_BIND_SHADER_RESOURCE, 1, 1, m.Finish()); temp = SRV(dev, tempTex.Get()); objs[300].tex[0] = temp.Get(); }
        if (k == 301) { temp.Reset(); tempTex.Reset(); }                                                                                 // a texture only one packet named, released before the list is submitted
        if (k == 400) ctx->CopyResource(g.vbA.Get(), vbCopy.Get());                                                                      // the bound vertex buffer is copied into (the same bytes)
        if (k == 600) CapTex(dev, ctx, "600 objects, read back in the middle of the run", g.t.tex.Get(), 1);                              // a copy out of the target, a submit and a wait
        if (k == 900) { UINT pitch = 0; unsigned char* p = (unsigned char*)MapW(ctx, stage.Get(), D3D11_MAP_WRITE, 0, &pitch); for (int i = 0; i < 64; ++i) ((uint32_t*)(p + (size_t)(i / 8) * pitch))[i % 8] = Px(i % 8, i / 8, 555); ctx->Unmap(stage.Get(), 0); ctx->CopyResource(g.texRes[4].Get(), stage.Get()); }
    });
    GeoStateCaps(ctx, "after the interrupted run", g.known);
    g.Frame(0.1f, 0.1f, 0.9f, 0.9f); ctx->DrawIndexed(6, 0, 0);
    SetRT(ctx, nullptr); CapTex(dev, ctx, "1500 objects and a draw after them", g.t.tex.Get(), 1);
    if (n11::DeviceCom* n = AsN11(dev)) Note("n11: %llu runs, %llu packets, %llu draws through packets of %llu", n->immediate->statGeoRuns, n->immediate->statGeoPackets, n->immediate->statGeoDraws, n->immediate->statDraws);
}

// ---- draw packets recorded on worker threads (F4RHI_GEO_WORKERS; n11_geo.h, docs\port\native_threads.md) ----
// On Direct3D 11 these are Direct3D 11 calls, as in S20*. On n11 the packets go to chunks that worker threads record
// into command lists of their own. The scenario sets from which packet of a run on, and how many packets a chunk
// holds; the number of threads is F4RHI_GEO_WORKERS when that is set, three otherwise.
struct GeoThreads {
    n11::Context* c = nullptr; UINT workers = 0, split = 0, chunk = 0, minRun = 0; UINT64 was[4] = {};
    GeoThreads(D dev, UINT fromPacket, UINT perChunk, UINT wholeRunFrom = ~0u)   // wholeRunFrom: a run goes to the threads from its first packet when its last time had that many packets (default: never)
    {
        n11::DeviceCom* n = AsN11(dev); if (!n) return;
        c = n->immediate; c->Flush(); if (!c->geoInit) c->GeoSetup();
        workers = c->geoWorkers; split = c->geoSplit; chunk = c->geoChunkPackets; minRun = c->geoMinRun; if (!c->geoWorkers) c->geoWorkers = 3; c->geoSplit = fromPacket; c->geoChunkPackets = perChunk; c->geoMinRun = wholeRunFrom;
        was[0] = c->statGeoCaptured; was[1] = c->statGeoChunks; was[2] = c->statGeoSegments; was[3] = c->statGeoInterrupts;
    }
    ~GeoThreads() { if (c) { c->Flush(); c->geoWorkers = workers; c->geoSplit = split; c->geoChunkPackets = chunk; c->geoMinRun = minRun; } }
    // The scenario is void if nothing went through the threads.
    void Check(UINT64 leastPackets, UINT64 leastChunks)
    {
        if (!c) return; const UINT64 packets = c->statGeoCaptured - was[0], chunks = c->statGeoChunks - was[1];
        Note("n11: %llu packets in %llu chunks went to %u worker threads (%llu segments, %llu interruptions)", packets, chunks, c->geoWorkers, c->statGeoSegments - was[2], c->statGeoInterrupts - was[3]);
        if (packets < leastPackets || chunks < leastChunks) Fail("only %llu packets in %llu chunks went through the worker threads (at least %llu in %llu expected)", packets, chunks, leastPackets, leastChunks);
    }
};
static void S21a_GeoWorkersMatchCalls(D dev, C ctx) { GeoThreads w(dev, 0, 7); S20a_GeoPacketsMatchCalls(dev, ctx); w.Check(120, 16); }
static void S21b_GeoWorkersSkinnedDynamicNonIndexed(D dev, C ctx) { GeoThreads w(dev, 3, 5); S20b_GeoPacketsSkinnedDynamicNonIndexed(dev, ctx); w.Check(27, 6); }
// The run of S20c: a flush, uploads, a released texture, a copy into the bound vertex buffer and a read-back inside it.
static void S21c_GeoWorkersInterruptedRuns(D dev, C ctx) { GeoThreads w(dev, 10, 64); S20c_GeoPacketsInterruptedRuns(dev, ctx); w.Check(1400, 20); }
// Occlusion queries: a run inside an open query is recorded on the calling thread; a query begun inside a run takes the
// rest of the run back to it until the query ends; a query after a run counts what follows the chunks.
static void S21d_GeoWorkersOcclusionQueries(D dev, C ctx)
{
    GeoThreads w(dev, 0, 16); GeoKit g(dev, ctx); ctx->RSSetState(g.raster[0].Get()); ctx->OMSetDepthStencilState(g.depth[1].Get(), 0); g.s.rasterNow = 0; g.s.depthNow = 1;
    D3D11_QUERY_DESC qd = { D3D11_QUERY_OCCLUSION, 0 }; ComPtr<ID3D11Query> q[4]; for (auto& x : q) HR(dev->CreateQuery(&qd, &x));
    std::vector<GeoObj> objs; for (int k = 0; k < 200; ++k) { GeoObj o = g.Obj(k, 20, 10); o.depth = 1; objs.push_back(o); }
    g.Frame(0.5f, 0.5f, 0, 0); ctx->Begin(q[0].Get()); GeoReplay(g.s, objs); ctx->End(q[0].Get());                                          // the whole run counted
    g.Frame(0.5f, 0.5f, 0.5f, 0); GeoReplay(g.s, objs, [&](size_t k) { if (k == 60) ctx->Begin(q[1].Get()); if (k == 140) ctx->End(q[1].Get()); });   // objects 60 to 139 counted
    g.Frame(0.5f, 0.5f, 0, 0.5f); GeoReplay(g.s, objs);
    ctx->Begin(q[2].Get()); g.Frame(0.25f, 0.25f, 0.6f, 0.6f); ctx->DrawIndexed(6, 0, 0); ctx->End(q[2].Get());                              // an ordinary draw after the chunks
    g.Frame(0.5f, 0.5f, 0.5f, 0.5f); ctx->Begin(q[3].Get()); GeoReplay(g.s, objs, [&](size_t k) { if (k == 100) ctx->Flush(); }); ctx->End(q[3].Get());   // counted across a submit
    for (int i = 0; i < 4; ++i) { UINT64 n = ~0ull; HRESULT hr = Poll(ctx, q[i].Get(), &n, sizeof n); CapI(Fmt("query %d: reached S_OK", i), hr == S_OK); CapI(Fmt("query %d: samples passed", i), (long long)n); }
    GeoStateCaps(ctx, "after the runs", g.known);
    SetRT(ctx, nullptr); CapTex(dev, ctx, "four runs of 200 objects", g.t.tex.Get(), 1);
    w.Check(260, 12);
}
// Three frames of: a run of 5,000 objects whose states change along the way, a run into a second target that samples
// the first, and a run back into the first that samples the second (and, in some objects, the first itself, which
// Direct3D 11 does not bind). Ordinary draws between the runs. The lists, allocators and chunks of a frame are used
// again by the next. In the first frame the runs go to the threads from packet 65 on, in the next two from their first
// packet (their length is known by then).
static void S21e_GeoWorkersThousandsOfPackets(D dev, C ctx)
{
    char grid[8] = ""; GetEnvironmentVariableA("N11_TEST_S21E_GRID", grid, sizeof grid);   // 1: geometry on the pixel grid (below); 2: that, and nothing goes to the threads; 3: that, as Direct3D 11 calls
    GeoThreads w(dev, grid[0] == '2' ? ~0u : 64, 256, grid[0] == '2' ? ~0u : 128); GeoKit g(dev, ctx, 400, 400); if (grid[0] == '3') g.s.packets = false; Target t2 = MakeTarget(dev, 400, 400); g.known.push_back(g.t.srv.Get()); g.known.push_back(t2.srv.Get());
    std::vector<GeoObj> big, second, third;
    // Everything is placed a fraction of a pixel off the grid. Without that, pixel centres of these quads fall exactly on texel
    // edges of the point-sampled textures, and which texel such a pixel takes is the driver's choice: the AMD integrated
    // adapter chooses differently, for every later draw of the device, once many command lists were recorded in a frame.
    // (N11_TEST_S21E_GRID puts them on the grid again, to look at that effect: docs\port\native_threads.md 8.5)
    const float off = grid[0] >= '1' && grid[0] <= '3' ? 0.0f : 0.137f / 400;
    for (int k = 0; k < 5000; ++k) {
        GeoObj o = g.Obj(k, 100, 50); o.blend = g.blend[(k / 40) % 3].Get(); o.raster = (k / 90) % 3; o.depth = (k / 130) % 3; o.stencilRef = (k % 4 == 1) ? 2 : 3;
        if (k % 6 == 2) o.ibOffset = 12; if (k % 9 == 4) { o.drawCount = 3; o.count[0] = 3; o.start[0] = 0; o.count[1] = 0; o.start[1] = 0; o.count[2] = 3; o.start[2] = 3; } if (k % 11 == 5) o.psCb = nullptr; if (k % 13 == 6) o.texCount = 1;
        big.push_back(o);
    }
    for (int k = 0; k < 600; ++k) { GeoObj o = g.Obj(k, 30, 20); o.depth = 1; if (k % 2) o.tex[0] = g.t.srv.Get(); second.push_back(o); }
    for (int k = 0; k < 600; ++k) { GeoObj o = g.Obj(k + 3, 30, 20); o.depth = 1; o.tex[1] = t2.srv.Get(); if (k % 10 == 0) o.tex[0] = g.t.srv.Get(); third.push_back(o); }
    for (int frame = 0; frame < 3; ++frame) {
        Clear(ctx, g.t.rtv.Get(), 0.05f, 0.05f + 0.1f * frame, 0.1f, 1); ctx->ClearDepthStencilView(g.d.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 3); SetRT(ctx, g.t.rtv.Get(), g.d.dsv.Get());
        ctx->PSSetShaderResources(5, 1, g.tex[6].GetAddressOf()); ctx->RSSetState(g.raster[0].Get()); ctx->OMSetDepthStencilState(g.depth[1].Get(), 0); ctx->OMSetBlendState(nullptr, nullptr, 0xffffffffu); g.s.rasterNow = 0; g.s.depthNow = 1; g.s.refNow = 0;
        g.Frame(1, 1, off, off); GeoReplay(g.s, big);
        g.Frame(0.1f, 0.1f, 0.45f + off, 0.45f + off); ctx->DrawIndexed(6, 0, 0);                                                    // an ordinary draw with what the run left
        if (frame == 2) { GeoStateCaps(ctx, "after the run of 5000", g.known); CapTex(dev, ctx, "5000 objects and a draw after them", g.t.tex.Get(), 1); }
        Clear(ctx, t2.rtv.Get(), 0.2f, 0.1f, 0.1f, 1); SetRT(ctx, t2.rtv.Get(), g.d.dsv.Get()); ctx->PSSetShaderResources(5, 1, g.tex[6].GetAddressOf());
        g.Frame(1, 1, off, off); GeoReplay(g.s, second);
        SetRT(ctx, g.t.rtv.Get(), g.d.dsv.Get()); ctx->PSSetShaderResources(5, 1, g.tex[6].GetAddressOf());
        g.Frame(0.5f, 0.5f, 0.25f + off, 0.25f + off); GeoReplay(g.s, third);
        if (frame == 2) GeoStateCaps(ctx, "after the third run", g.known);
        g.Frame(0.1f, 0.1f, 0.05f + off, 0.85f + off); ctx->DrawIndexed(6, 0, 0);
        if (frame < 2) ctx->Flush();
    }
    SetRT(ctx, nullptr); CapTex(dev, ctx, "the second target", t2.tex.Get(), 1); CapTex(dev, ctx, "the first target after three frames", g.t.tex.Get(), 1);
    if (grid[0] != '2' && grid[0] != '3') w.Check(3 * (5000 - 64 + 2 * (600 - 64)), 3 * 22);
}

// =====================================================================================================================
// 22. what was open in the layer: constant buffers smaller than the shader's, depth uploads, predicates across submits and
//     on deferred contexts, GPU copies into dynamic buffers, nested command lists, lists never executed; then (n11 only,
//     on devices the scenario makes itself) pipelines made ahead from the cache file, device loss, and teardown
// =====================================================================================================================
static IDXGIAdapter* TestAdapter(); static HWND MakeWindow(const char* title, int x); static DXGI_SWAP_CHAIN_DESC GameSwapDesc(HWND h);
static std::atomic<int> g_lossLines{ 0 };      // n11 log lines that report a lost device
static std::atomic<bool> g_abandoned{ false }; // the harness gave up an n11 device without releasing it (after a crash)
static const char* kSmallCbSrc = R"(
cbuffer A : register(b0) { float4 a0, a1, a2, a3; }
cbuffer T : register(b4) { float4 t0_, t1_, t2_; }
cbuffer VB : register(b1) { float4 v0, v1; }
struct VX { float4 pos : SV_Position; float4 col : COLOR0; };
VX VSRows(uint id : SV_VertexID) { VX o; float2 uv = float2((id << 1) & 2, id & 2); o.pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1); o.col = v0 + v1; return o; }
float4 PSRows(VX i) : SV_Target { int c = (int)i.pos.x / 8; return c == 0 ? a0 : c == 1 ? a1 : c == 2 ? a2 : c == 3 ? a3 : c == 4 ? t0_ + t2_ : i.col; }
)";
static const char* kSmallCbCs = R"(
RWStructuredBuffer<uint> o0 : register(u0);
cbuffer C : register(b0) { uint4 c0, c1, c2; }
[numthreads(1, 1, 1)] void CSRows(uint3 id : SV_DispatchThreadID) { o0[0] = c0.x; o0[1] = c0.w; o0[2] = c1.x; o0[3] = c1.w; o0[4] = c2.x; o0[5] = c2.w; o0[6] = 7; }
)";
static ComPtr<ID3D11UnorderedAccessView> WordsUav(D dev, ID3D11Buffer* b, UINT words, UINT flags = 0)
{ D3D11_UNORDERED_ACCESS_VIEW_DESC d = {}; d.Format = DXGI_FORMAT_UNKNOWN; d.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; d.Buffer.NumElements = words; d.Buffer.Flags = flags; return UAV(dev, b, &d); }
// A constant buffer smaller than the cbuffer the shader declares: what lies past its end reads as zero.
static void S22a_ConstantBufferSmallerThanTheShaderDeclares(D dev, C ctx)
{
    Target t = MakeTarget(dev, 48, 40); Clear(ctx, t.rtv.Get(), 0.5f, 0.5f, 0.5f, 0.5f); SetRT(ctx, t.rtv.Get());
    ctx->IASetInputLayout(nullptr); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->VSSetShader(VS(dev, kSmallCbSrc, "VSRows").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, kSmallCbSrc, "PSRows").Get(), nullptr, 0);
    int row = 0; auto draw = [&] { Viewport(ctx, 48, 8, 0, 1, 0, (float)(row++ * 8)); ctx->Draw(3, 0); };
    auto a16 = DynCB(dev, 16), t32 = DynCB(dev, 32), v16 = DynCB(dev, 16), a64 = DynCB(dev, 64), t48 = DynCB(dev, 48), v32 = DynCB(dev, 32);
    auto bindSmall = [&] { ctx->PSSetConstantBuffers(0, 1, a16.GetAddressOf()); ctx->PSSetConstantBuffers(4, 1, t32.GetAddressOf()); ctx->VSSetConstantBuffers(1, 1, v16.GetAddressOf()); };
    const float tv[8] = { 0.1f, 0.2f, 0.3f, 0.4f, 0.9f, 0.9f, 0.9f, 0.9f }, tv2[8] = { 0.4f, 0.3f, 0.2f, 0.1f, 0.8f, 0.8f, 0.8f, 0.8f };
    Discard4(ctx, a16.Get(), 0.2f, 0.4f, 0.6f, 0.8f); Discard(ctx, t32.Get(), tv, sizeof tv); Discard4(ctx, v16.Get(), 0.3f, 0.1f, 0.2f, 1);
    bindSmall(); draw();                                                                                                   // row 0: a0, 0, 0, 0, t0, v0
    Discard4(ctx, a16.Get(), 0.7f, 0.5f, 0.3f, 0.1f); Discard(ctx, t32.Get(), tv2, sizeof tv2); Discard4(ctx, v16.Get(), 0.1f, 0.6f, 0.4f, 1); draw();   // row 1: new contents, not bound again
    // buffers as large as the shader's, then the small ones again
    float full[16]; for (int i = 0; i < 16; ++i) full[i] = 0.05f * (float)(i + 1); Discard(ctx, a64.Get(), full, 64); Discard(ctx, t48.Get(), full + 2, 48); Discard(ctx, v32.Get(), full + 4, 32);
    ctx->PSSetConstantBuffers(0, 1, a64.GetAddressOf()); ctx->PSSetConstantBuffers(4, 1, t48.GetAddressOf()); ctx->VSSetConstantBuffers(1, 1, v32.GetAddressOf()); draw();   // row 2
    bindSmall(); draw();                                                                                                   // row 3: as row 1
    // a DEFAULT buffer of 32 bytes for the 64-byte cbuffer, written by UpdateSubresource
    const float init[8] = { 0.9f, 0.1f, 0.9f, 1, 0.2f, 0.8f, 0.2f, 1 }, upd[8] = { 0.25f, 0.5f, 0.75f, 1, 0.6f, 0.3f, 0.6f, 1 };
    auto d32 = Buf(dev, 32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, init); ctx->UpdateSubresource(d32.Get(), 0, nullptr, upd, 0, 0); ctx->PSSetConstantBuffers(0, 1, d32.GetAddressOf()); draw();   // row 4
    CapTex(dev, ctx, "rows: small, small rewritten, full size, small again, DEFAULT of 32 bytes", t.tex.Get(), 1);
    // compute
    const UINT zero[16] = {}; auto ob = Buf(dev, 64, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, zero, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4); auto ov = WordsUav(dev, ob.Get(), 16);
    const UINT c16v[4] = { 11, 12, 13, 14 }, c32v[8] = { 21, 22, 23, 24, 25, 26, 27, 28 }; auto c16 = DynCB(dev, 16); Discard(ctx, c16.Get(), c16v, 16); auto c32 = Buf(dev, 32, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, c32v);
    ID3D11UnorderedAccessView* none = nullptr; ctx->CSSetShader(CS(dev, kSmallCbCs, "CSRows").Get(), nullptr, 0);
    ctx->CSSetConstantBuffers(0, 1, c16.GetAddressOf()); ctx->CSSetUnorderedAccessViews(0, 1, ov.GetAddressOf(), nullptr); ctx->Dispatch(1, 1, 1); ctx->CSSetUnorderedAccessViews(0, 1, &none, nullptr); CapBuf(dev, ctx, "compute: 16 bytes for a 48-byte cbuffer", ob.Get());
    ctx->CSSetConstantBuffers(0, 1, c32.GetAddressOf()); ctx->CSSetUnorderedAccessViews(0, 1, ov.GetAddressOf(), nullptr); ctx->Dispatch(1, 1, 1); ctx->CSSetUnorderedAccessViews(0, 1, &none, nullptr); CapBuf(dev, ctx, "compute: a DEFAULT buffer of 32 bytes", ob.Get());
}

// UpdateSubresource into depth textures of the three kinds, rows padded; the depth is then tested against and written again.
static void S22b_UpdateSubresourceOnDepthTextures(D dev, C ctx)
{
    const DXGI_FORMAT kinds[3] = { DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R16_TYPELESS, DXGI_FORMAT_R24G8_TYPELESS }; const UINT W = 16, H = 8;
    for (DXGI_FORMAT kind : kinds) {
        DepthT d = MakeDepth(dev, W, H, kind); ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 0);
        const UINT bpp = kind == DXGI_FORMAT_R16_TYPELESS ? 2 : 4, pitch = W * bpp + 12; std::vector<unsigned char> data((size_t)pitch * H, 0xcd);
        auto fill = [&](bool reversed) {
            for (UINT y = 0; y < H; ++y) for (UINT x = 0; x < W; ++x) {
                const UINT at = reversed ? W * H - 1 - (x + y * W) : x + y * W; const double v = (at + 0.5) / 128.0; unsigned char* p = data.data() + (size_t)y * pitch + (size_t)x * bpp;
                if (kind == DXGI_FORMAT_R32_TYPELESS) { float f = (float)v; memcpy(p, &f, 4); }
                else if (kind == DXGI_FORMAT_R16_TYPELESS) { uint16_t u = (uint16_t)(v * 65535.0 + 0.5); memcpy(p, &u, 2); }
                else { uint32_t u = (uint32_t)(v * 16777215.0 + 0.5) | ((uint32_t)((x * 16 + y) ^ (reversed ? 0xff : 0)) << 24); memcpy(p, &u, 4); }
            }
        };
        fill(false); ctx->UpdateSubresource(d.tex.Get(), 0, nullptr, data.data(), pitch, pitch * H);
        CapDepth(dev, ctx, Fmt("kind %d: depth after UpdateSubresource", (int)kind), d.srv.Get(), W, H); if (d.stencil) CapDepth(dev, ctx, Fmt("kind %d: stencil after UpdateSubresource", (int)kind), d.stencil.Get(), W, H, true);
        // A quad at 0.5 passes where the uploaded depth is larger. Checked against the uploaded values, not against Direct3D 11:
        // its NVIDIA driver tests such a quad against what it remembers of the cleared buffer (whole tiles pass along the
        // triangle's edge) while the view of the same texture shows the uploaded values.
        Target t = MakeTarget(dev, W, H); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); ResetDrawState(ctx); SetRT(ctx, t.rtv.Get(), d.dsv.Get()); Viewport(ctx, (float)W, (float)H); ColorPipe p(dev); p.Bind(ctx);
        ColorPipe::DrawQuad(dev, ctx, -1, -1, 1, 1, 0.5f, 1, 0.5f, 0.25f); SetRT(ctx, nullptr);
        CapTex(dev, ctx, "quad", t.tex.Get()); Cap drawn = std::move(t_out->caps.back()); t_out->caps.pop_back(); int wrong = 0;
        for (UINT i = 0; i < W * H; ++i) if ((drawn.px[i * 4] > 0) != (i >= 64)) ++wrong;
        if (wrong && AsN11(dev)) Fail("kind %d: a quad at 0.5 tested against the uploaded depth is wrong in %d of %u pixels", (int)kind, wrong, W * H);
        if (wrong) Note("kind %d: Direct3D 11 on this adapter tests a quad against the uploaded depth wrongly in %d of %u pixels (not compared)", (int)kind, wrong, W * H);
        // and again, over a depth buffer that has been drawn to
        fill(true); ctx->UpdateSubresource(d.tex.Get(), 0, nullptr, data.data(), pitch, pitch * H);
        CapDepth(dev, ctx, Fmt("kind %d: depth after a second UpdateSubresource", (int)kind), d.srv.Get(), W, H); if (d.stencil) CapDepth(dev, ctx, Fmt("kind %d: stencil after a second UpdateSubresource", (int)kind), d.stencil.Get(), W, H, true);
    }
}

// Predicates whose Begin..End spans one or more Flush calls; predication left set across a Flush; predication recorded on
// a deferred context; a predicate counted on a deferred context.
static void S22c_PredicatesAcrossFlushAndOnDeferredContexts(D dev, C ctx)
{
    Target t = MakeTarget(dev, 96, 16); DepthT d = MakeDepth(dev, 96, 16); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.5f, 0);
    ColorPipe p(dev); std::vector<ComPtr<ID3D11Buffer>> keep;   // (vertex buffers a deferred list names stay alive until it has run)
    auto setup = [&](C c) { SetRT(c, t.rtv.Get(), d.dsv.Get()); Viewport(c, 96, 16); p.Bind(c); };
    auto cell = [&](C c, int i, float z, float r, float g, float b) {
        std::vector<V> v; float x0 = -1 + i * (2.0f / 12); Quad(v, x0 + 0.02f, -0.75f, x0 + 0.14f, 0.75f, z, r, g, b);
        auto vb = Buf(dev, (UINT)(v.size() * sizeof(V)), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, v.data()); keep.push_back(vb); UINT stride = sizeof(V), off = 0; c->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &off); c->Draw(6, 0);
    };
    auto vis = [&](C c, float z) { cell(c, 11, z, 0.3f, 0.3f, 0.3f); }; auto hid = [&](C c) { cell(c, 11, 0.9f, 1, 0, 1); };
    D3D11_QUERY_DESC qd = { D3D11_QUERY_OCCLUSION_PREDICATE, 0 }; ComPtr<ID3D11Predicate> seen, hidden, late, mid, onDeferred;
    HR(dev->CreatePredicate(&qd, &seen)); HR(dev->CreatePredicate(&qd, &hidden)); HR(dev->CreatePredicate(&qd, &late)); HR(dev->CreatePredicate(&qd, &mid)); HR(dev->CreatePredicate(&qd, &onDeferred));
    setup(ctx);
    ctx->Begin(seen.Get()); vis(ctx, 0.4f); ctx->Flush(); hid(ctx); ctx->End(seen.Get());                                  // true: in the first part
    ctx->Begin(hidden.Get()); hid(ctx); ctx->Flush(); hid(ctx); ctx->Flush(); hid(ctx); ctx->End(hidden.Get());            // false in all three parts
    ctx->Begin(late.Get()); hid(ctx); ctx->Flush(); vis(ctx, 0.3f); ctx->End(late.Get());                                  // true: in the last part
    ctx->Begin(mid.Get()); hid(ctx); ctx->Flush(); vis(ctx, 0.2f); ctx->Flush(); hid(ctx); ctx->End(mid.Get());            // true: in the middle part
    auto off = DS(dev, DSDesc(FALSE)); ctx->OMSetDepthStencilState(off.Get(), 0);
    ctx->SetPredication(seen.Get(), FALSE); cell(ctx, 0, 0, 1, 0, 0);       // drawn
    ctx->SetPredication(seen.Get(), TRUE); cell(ctx, 1, 0, 0, 1, 0);        // not
    ctx->SetPredication(hidden.Get(), FALSE); cell(ctx, 2, 0, 0, 0, 1);     // not
    ctx->SetPredication(hidden.Get(), TRUE); cell(ctx, 3, 0, 1, 1, 0);      // drawn
    ctx->SetPredication(late.Get(), FALSE); cell(ctx, 4, 0, 0, 1, 1);       // drawn
    ctx->SetPredication(mid.Get(), FALSE); cell(ctx, 5, 0, 1, 0, 1);        // drawn
    ctx->SetPredication(mid.Get(), TRUE); cell(ctx, 6, 0, 1, 1, 1);         // not
    // predication stays set across a Flush
    ctx->SetPredication(hidden.Get(), FALSE); ctx->Flush(); cell(ctx, 7, 0, 1, 0.5f, 0);   // not
    ctx->SetPredication(hidden.Get(), TRUE); ctx->Flush(); cell(ctx, 8, 0, 0.5f, 1, 0);    // drawn
    ctx->SetPredication(nullptr, FALSE);
    CapTex(dev, ctx, "cells 0..8 on the immediate context", t.tex.Get());
    // a deferred context: predication recorded there, with predicates the immediate context counted
    ComPtr<ID3D11DeviceContext> a; HR(dev->CreateDeferredContext(0, &a)); ComPtr<ID3D11CommandList> list;
    setup(a.Get()); a->OMSetDepthStencilState(off.Get(), 0);
    a->SetPredication(mid.Get(), FALSE); cell(a.Get(), 9, 0, 0.25f, 0.75f, 1);     // drawn
    a->SetPredication(hidden.Get(), FALSE); cell(a.Get(), 10, 0, 1, 1, 1);         // not
    { ID3D11Predicate* g = nullptr; BOOL v = TRUE; a->GetPredication(&g, &v); CapI("deferred: GetPredication returns the predicate", g == hidden.Get()); CapI("deferred: GetPredication returns the value", v); if (g) g->Release(); }
    a->SetPredication(nullptr, FALSE);
    HR(a->FinishCommandList(FALSE, &list)); ctx->ExecuteCommandList(list.Get(), FALSE); list.Reset();
    CapTex(dev, ctx, "cells 9 and 10 from a deferred context", t.tex.Get());
    // a predicate counted on the deferred context, used on the immediate one after the list ran
    setup(a.Get()); a->Begin(onDeferred.Get()); vis(a.Get(), 0.1f); a->End(onDeferred.Get());
    HR(a->FinishCommandList(FALSE, &list)); ctx->ExecuteCommandList(list.Get(), FALSE); list.Reset();
    setup(ctx); ctx->OMSetDepthStencilState(off.Get(), 0); ctx->SetPredication(onDeferred.Get(), FALSE); cell(ctx, 10, 0, 0.5f, 0.25f, 1); ctx->SetPredication(onDeferred.Get(), TRUE); cell(ctx, 1, 0, 1, 1, 1); ctx->SetPredication(nullptr, FALSE);
    CapTex(dev, ctx, "cell 10 through a predicate counted on the deferred context", t.tex.Get());
}

// CopySubresourceRegion, CopyResource and CopyStructureCount into DYNAMIC buffers, from buffers that live on the GPU.
static void S22d_GpuCopiesIntoDynamicBuffers(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 16); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); Viewport(ctx, 64, 16); ColorPipe p(dev); p.Bind(ctx);
    const UINT q = 6 * sizeof(V); UINT stride = sizeof(V), off = 0;
    auto quads = [](int cellA, int cellB, float r, float g, float b) { std::vector<V> v; for (int k = 0; k < 2; ++k) { float x0 = -1 + (k ? cellB : cellA) * 0.25f; Quad(v, x0 + 0.03f, -0.75f, x0 + 0.22f, 0.75f, 0, k ? b : r, g, k ? r : b); } return v; };
    // a region of a DEFAULT buffer into a larger dynamic one that holds other data; then a third quad written beside it without overwriting
    std::vector<V> two = quads(0, 1, 1, 0.2f, 0);
    auto src = Buf(dev, 2 * q, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, two.data());
    auto dvb = Buf(dev, 3 * q, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE);
    { std::vector<V> junk(18, V{ 0, 0, 0, 1, 1, 1, 1 }); Discard(ctx, dvb.Get(), junk.data(), junk.size() * sizeof(V)); }
    D3D11_BOX box = { 0, 0, 0, 2 * q, 1, 1 }; ctx->CopySubresourceRegion(dvb.Get(), 0, 0, 0, 0, src.Get(), 0, &box);
    { std::vector<V> third = quads(2, 2, 0, 0.4f, 1); unsigned char* m = (unsigned char*)MapW(ctx, dvb.Get(), D3D11_MAP_WRITE_NO_OVERWRITE); memcpy(m + 2 * q, third.data(), q); ctx->Unmap(dvb.Get(), 0); }
    ctx->IASetVertexBuffers(0, 1, dvb.GetAddressOf(), &stride, &off); ctx->Draw(18, 0);
    // the source gets new contents just before a whole-buffer copy; the destination is bound while it is copied into
    auto dvb2 = Buf(dev, 2 * q, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE); ctx->IASetVertexBuffers(0, 1, dvb2.GetAddressOf(), &stride, &off);
    std::vector<V> moved = quads(3, 4, 1, 1, 0); ctx->UpdateSubresource(src.Get(), 0, nullptr, moved.data(), 0, 0);
    ctx->CopyResource(dvb2.Get(), src.Get()); ctx->Draw(12, 0);
    // from a staging buffer
    auto st = Buf(dev, 2 * q, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_WRITE | D3D11_CPU_ACCESS_READ); { std::vector<V> s = quads(5, 6, 0.5f, 1, 0.5f); memcpy(MapW(ctx, st.Get(), D3D11_MAP_WRITE), s.data(), 2 * q); ctx->Unmap(st.Get(), 0); }
    ctx->CopyResource(dvb2.Get(), st.Get()); ctx->Draw(12, 0);
    CapTex(dev, ctx, "seven quads from dynamic vertex buffers filled by copies", t.tex.Get());
    // a dynamic constant buffer: its first contents, a region of a GPU buffer, then a structure count over its first word
    const UINT cinit[4] = { 1, 2, 3, 4 }; auto dcb = DynCB(dev, 16); Discard(ctx, dcb.Get(), cinit, 16);
    Target t2 = MakeTarget(dev, 24, 8); Clear(ctx, t2.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t2.rtv.Get());
    ctx->IASetInputLayout(nullptr); ctx->VSSetShader(VS(dev, nullptr, "VSFull").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, kAppendSrc, "PSCount").Get(), nullptr, 0); ctx->PSSetConstantBuffers(0, 1, dcb.GetAddressOf());
    Viewport(ctx, 8, 8, 0, 1, 0, 0); ctx->Draw(3, 0);
    const UINT words[8] = { 9, 9, 9, 9, 40, 80, 0, 0 }; auto gb = Buf(dev, 32, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, words); D3D11_BOX wb = { 16, 0, 0, 32, 1, 1 };
    ctx->CopySubresourceRegion(dcb.Get(), 0, 0, 0, 0, gb.Get(), 0, &wb); Viewport(ctx, 8, 8, 0, 1, 8, 0); ctx->Draw(3, 0);
    auto counted = Buf(dev, 64, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, nullptr, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4); auto cv = WordsUav(dev, counted.Get(), 16, D3D11_BUFFER_UAV_FLAG_COUNTER);
    const UINT count = 77; ID3D11UnorderedAccessView* none = nullptr; ctx->CSSetUnorderedAccessViews(0, 1, cv.GetAddressOf(), &count); ctx->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
    ctx->CopyStructureCount(dcb.Get(), 0, cv.Get()); Viewport(ctx, 8, 8, 0, 1, 16, 0); ctx->Draw(3, 0);
    CapTex(dev, ctx, "the dynamic constant buffer as drawn: first contents, copied region, structure count", t2.tex.Get());
}

// A deferred context executes another context's command list, with and without its own state restored; lists three deep.
static void S22e_ExecuteCommandListOnADeferredContext(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 16); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); ColorPipe p(dev); std::vector<ComPtr<ID3D11Buffer>> keep;
    ComPtr<ID3D11DeviceContext> a, b; HR(dev->CreateDeferredContext(0, &a)); HR(dev->CreateDeferredContext(0, &b));
    auto dvb = Buf(dev, 6 * sizeof(V), D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE); UINT stride = sizeof(V), off = 0;
    auto setup = [&](C c) { SetRT(c, t.rtv.Get()); Viewport(c, 64, 16); p.Bind(c); };
    auto quad = [](int i, float r, float g, float bl) { std::vector<V> v; float x0 = -1 + i * 0.25f; Quad(v, x0 + 0.03f, -0.75f, x0 + 0.22f, 0.75f, 0, r, g, bl); return v; };
    auto cell = [&](C c, int i, float r, float g, float bl) { std::vector<V> v = quad(i, r, g, bl); auto vb = Buf(dev, (UINT)(v.size() * sizeof(V)), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, v.data()); keep.push_back(vb); c->IASetVertexBuffers(0, 1, vb.GetAddressOf(), &stride, &off); c->Draw(6, 0); };
    // an inner list, on a: a cell from a dynamic buffer mapped on that context, and one from a DEFAULT buffer. (Every list
    // here is executed once: n11 runs a command list once.)
    auto record = [&](int first, int second, float r, ComPtr<ID3D11CommandList>& out) {
        setup(a.Get()); { std::vector<V> v = quad(first, r, 1, 0); memcpy(MapW(a.Get(), dvb.Get(), D3D11_MAP_WRITE_DISCARD), v.data(), v.size() * sizeof(V)); a->Unmap(dvb.Get(), 0); a->IASetVertexBuffers(0, 1, dvb.GetAddressOf(), &stride, &off); a->Draw(6, 0); }
        cell(a.Get(), second, r, 0, 1); HR(a->FinishCommandList(FALSE, &out));
    };
    ComPtr<ID3D11CommandList> inner, inner2; record(1, 2, 0, inner); record(5, 6, 1, inner2);
    // the outer list, on b
    setup(b.Get()); cell(b.Get(), 0, 1, 0, 0);
    b->ExecuteCommandList(inner.Get(), TRUE);       // b's state comes back: the next draw needs no setup
    CapI("deferred: shader set after ExecuteCommandList(TRUE) on it", VsSet(b.Get())); CapI("deferred: target set after ExecuteCommandList(TRUE) on it", TargetSet(b.Get()));
    cell(b.Get(), 3, 1, 1, 0);
    b->ExecuteCommandList(inner2.Get(), FALSE);     // b's state is cleared
    CapI("deferred: shader set after ExecuteCommandList(FALSE) on it", VsSet(b.Get())); CapI("deferred: target set after ExecuteCommandList(FALSE) on it", TargetSet(b.Get()));
    setup(b.Get()); cell(b.Get(), 4, 0, 1, 1);
    ComPtr<ID3D11CommandList> outer; HR(b->FinishCommandList(FALSE, &outer)); inner.Reset(); inner2.Reset();   // the outer list keeps the inner ones
    // three deep: the dynamic buffer gets other contents on the immediate context first (the lists draw what was mapped while
    // they were recorded), and after the lists ran it holds what the last of them mapped
    { std::vector<V> v = quad(7, 1, 1, 1); Discard(ctx, dvb.Get(), v.data(), v.size() * sizeof(V)); }
    setup(a.Get()); cell(a.Get(), 7, 1, 0, 1); a->ExecuteCommandList(outer.Get(), FALSE); setup(a.Get()); cell(a.Get(), 3, 0.5f, 0.5f, 0.5f);   // (cell 3 again, over the outer list's)
    ComPtr<ID3D11CommandList> third; HR(a->FinishCommandList(TRUE, &third)); outer.Reset();
    ctx->ExecuteCommandList(third.Get(), FALSE); CapTex(dev, ctx, "three lists deep", t.tex.Get());
    Clear(ctx, t.rtv.Get(), 0.25f, 0, 0, 1); setup(ctx); ctx->IASetVertexBuffers(0, 1, dvb.GetAddressOf(), &stride, &off); ctx->Draw(6, 0); CapTex(dev, ctx, "the dynamic buffer after the lists ran", t.tex.Get());
}

// Command lists that are finished and never executed, lists nested in such lists, and deferred contexts released with
// commands recorded: nothing they held stays held (n11: the dynamic buffer's internal pins and the upload memory are checked).
static void S22f_CommandListsNeverExecuted(D dev, C ctx)
{
    Target t = MakeTarget(dev, 64, 16); ColorPipe p(dev); auto dvb = Buf(dev, 6 * sizeof(V), D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE); UINT stride = sizeof(V), off = 0;
    auto cb = DynCB(dev, 16); D3D11_QUERY_DESC qd = { D3D11_QUERY_OCCLUSION, 0 }; ComPtr<ID3D11Query> query; HR(dev->CreateQuery(&qd, &query));
    n11::DeviceCom* n = AsN11(dev);
    auto pins = [&] { return n ? (long long)(static_cast<n11::Buffer*>(dvb.Get())->count.load() >> 32) : 0; };
    auto frame = [&](int i, const char* name) {   // one quad from the dynamic buffer on the immediate context, read back
        std::vector<V> v; float x0 = -1 + i * 0.25f; Quad(v, x0 + 0.03f, -0.75f, x0 + 0.22f, 0.75f, 0, 1, 0.5f, 0.25f * i);
        Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, t.rtv.Get()); Viewport(ctx, 64, 16); p.Bind(ctx); Discard(ctx, dvb.Get(), v.data(), v.size() * sizeof(V)); ctx->IASetVertexBuffers(0, 1, dvb.GetAddressOf(), &stride, &off); ctx->Draw(6, 0);
        ctx->ClearState(); ctx->Flush(); CapTex(dev, ctx, name, t.tex.Get());
    };
    frame(0, "before"); const long long pins0 = pins(); const double upload0 = n ? (double)n->core.upload.bytes : 0;
    for (int round = 0; round < 60; ++round) {
        ComPtr<ID3D11DeviceContext> a; HR(dev->CreateDeferredContext(0, &a));
        SetRT(a.Get(), t.rtv.Get()); Viewport(a.Get(), 64, 16); p.Bind(a.Get()); a->PSSetConstantBuffers(0, 1, cb.GetAddressOf()); Discard4(a.Get(), cb.Get(), 1, 1, 1, 1);
        std::vector<V> v; Quad(v, -1, -1, 1, 1, 0, 1, 1, 1); memcpy(MapW(a.Get(), dvb.Get(), D3D11_MAP_WRITE_DISCARD), v.data(), v.size() * sizeof(V)); a->Unmap(dvb.Get(), 0);
        a->IASetVertexBuffers(0, 1, dvb.GetAddressOf(), &stride, &off); a->Begin(query.Get()); a->Draw(6, 0); a->End(query.Get());
        if (round % 3 == 0) { ComPtr<ID3D11CommandList> l; HR(a->FinishCommandList(FALSE, &l)); }                                                     // finished, released, never executed
        else if (round % 3 == 1) { ComPtr<ID3D11CommandList> l, l2; HR(a->FinishCommandList(FALSE, &l)); a->ExecuteCommandList(l.Get(), FALSE); SetRT(a.Get(), t.rtv.Get()); p.Bind(a.Get()); a->IASetVertexBuffers(0, 1, dvb.GetAddressOf(), &stride, &off); a->Draw(6, 0); HR(a->FinishCommandList(FALSE, &l2)); }   // nested in a list that is never executed
        // else: the context is released with commands recorded
    }
    frame(1, "after 60 lists that never ran"); for (int i = 0; i < 24; ++i) { Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); ctx->Flush(); } frame(2, "and some submits later");   // (n11 destroys released objects a few submits later)
    if (n) {
        const long long now = pins(); const double grew = ((double)n->core.upload.bytes - upload0) / 1048576.0; Note("n11: internal pins on the dynamic buffer %lld before and %lld after; upload memory grew by %.1f MB", pins0, now, grew);
        if (now != pins0) Fail("n11: the dynamic buffer has %lld internal pins after the lists that never ran, %lld before", now, pins0);
        if (grew > 16) Fail("n11: upload memory grew by %.1f MB over lists that never ran", grew);
    }
}

// ---- n11 only, on devices of the scenario's own ----
#include <tlhelp32.h>
static DWORD ThreadCount() { DWORD n = 0, pid = GetCurrentProcessId(); HANDLE s = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0); if (s == INVALID_HANDLE_VALUE) return 0; THREADENTRY32 e = {}; e.dwSize = sizeof e; if (Thread32First(s, &e)) do { if (e.th32OwnerProcessID == pid) ++n; } while (Thread32Next(s, &e)); CloseHandle(s); return n; }
static void PumpMessages() { MSG msg; while (PeekMessageA(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageA(&msg); }
struct OwnN11 {
    ID3D11Device* dev = nullptr; ID3D11DeviceContext* ctx = nullptr; IDXGISwapChain* swap = nullptr;
    bool Make(HWND w = nullptr) { DXGI_SWAP_CHAIN_DESC sd = {}; if (w) sd = GameSwapDesc(w); D3D_FEATURE_LEVEL got; HRESULT hr = N11_Create(TestAdapter(), 0, w ? &sd : nullptr, w ? &swap : nullptr, &dev, &got, &ctx); return SUCCEEDED(hr) && dev && ctx; }
    n11::DeviceCom* N() { return static_cast<n11::DeviceCom*>(dev); }
    // Releases everything; returns the references left on the Direct3D 12 device (0: nothing of it is alive any more).
    ULONG Destroy() { if (!dev) return 0; ID3D12Device* d12 = N()->core.d12.Get(); d12->AddRef(); if (swap) swap->Release(); ctx->ClearState(); ctx->Flush(); ctx->Release(); dev->Release(); dev = nullptr; ctx = nullptr; swap = nullptr; return d12->Release(); }
    ~OwnN11() { Destroy(); }
};
static std::vector<uint32_t> ReadPixels(D dev, C ctx, ID3D11Texture2D* tex)
{
    D3D11_TEXTURE2D_DESC d; tex->GetDesc(&d); d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ; d.MiscFlags = 0; ComPtr<ID3D11Texture2D> st; HR(dev->CreateTexture2D(&d, nullptr, &st));
    ctx->CopyResource(st.Get(), tex); D3D11_MAPPED_SUBRESOURCE m = {}; HR(ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m)); std::vector<uint32_t> px((size_t)d.Width * d.Height);
    for (UINT y = 0; y < d.Height; ++y) memcpy(&px[(size_t)y * d.Width], (const unsigned char*)m.pData + (size_t)y * m.RowPitch, (size_t)d.Width * 4); ctx->Unmap(st.Get(), 0); return px;
}
// A frame that needs 17 pipelines (12 blend states, 3 depth states, another shader pair and target format, one compute
// shader), a query and a command list. Returns what it drew and computed.
static std::vector<uint32_t> BusyFrame(D dev, C ctx)
{
    Target t = MakeTarget(dev, 96, 16); DepthT d = MakeDepth(dev, 96, 16); Clear(ctx, t.rtv.Get(), 0, 0, 0, 1); ctx->ClearDepthStencilView(d.dsv.Get(), D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 0.5f, 0);
    SetRT(ctx, t.rtv.Get(), d.dsv.Get()); Viewport(ctx, 96, 16); ColorPipe p(dev); p.Bind(ctx);
    auto cell = [&](int i, float y0, float y1, float z) { float x0 = -1 + i * (2.0f / 12); ColorPipe::DrawQuad(dev, ctx, x0 + 0.02f, y0, x0 + 0.14f, y1, z, 1, 0.5f, 0.25f); };
    for (int i = 0; i < 12; ++i) { D3D11_BLEND_DESC b = BlendDesc(); b.RenderTarget[0].RenderTargetWriteMask = (UINT8)(i + 1); ctx->OMSetBlendState(BS(dev, b).Get(), nullptr, 0xffffffffu); cell(i, 0, 0.9f, 0.25f); }
    ctx->OMSetBlendState(nullptr, nullptr, 0xffffffffu);
    D3D11_QUERY_DESC qd = { D3D11_QUERY_OCCLUSION, 0 }; ComPtr<ID3D11Query> query; HR(dev->CreateQuery(&qd, &query)); ctx->Begin(query.Get());
    for (int k = 0; k < 3; ++k) { ctx->OMSetDepthStencilState(DS(dev, DSDesc(TRUE, D3D11_DEPTH_WRITE_MASK_ZERO, k == 0 ? D3D11_COMPARISON_GREATER : k == 1 ? D3D11_COMPARISON_ALWAYS : D3D11_COMPARISON_EQUAL)).Get(), 0); cell(k * 4, -0.9f, 0, 0.75f); }
    ctx->End(query.Get()); ctx->OMSetDepthStencilState(nullptr, 0);
    ComPtr<ID3D11DeviceContext> a; HR(dev->CreateDeferredContext(0, &a)); ComPtr<ID3D11CommandList> list; auto dvb = Buf(dev, 6 * sizeof(V), D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE); UINT stride = sizeof(V), off = 0;
    SetRT(a.Get(), t.rtv.Get()); Viewport(a.Get(), 96, 16); p.Bind(a.Get()); { std::vector<V> v; Quad(v, 0.7f, -0.9f, 0.8f, 0, 0, 0, 1, 1); memcpy(MapW(a.Get(), dvb.Get(), D3D11_MAP_WRITE_DISCARD), v.data(), v.size() * sizeof(V)); a->Unmap(dvb.Get(), 0); }
    a->IASetVertexBuffers(0, 1, dvb.GetAddressOf(), &stride, &off); a->Draw(6, 0); HR(a->FinishCommandList(FALSE, &list)); ctx->ExecuteCommandList(list.Get(), FALSE);
    Target f = MakeTarget(dev, 16, 16, DXGI_FORMAT_R16G16B16A16_FLOAT); const UINT cv[4] = { 100, 200, 0, 0 }; auto cb = DynCB(dev, 16); Discard(ctx, cb.Get(), cv, 16);
    SetRT(ctx, f.rtv.Get()); Viewport(ctx, 16, 16); ctx->IASetInputLayout(nullptr); ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST); ctx->VSSetShader(VS(dev, nullptr, "VSFull").Get(), nullptr, 0); ctx->PSSetShader(PS(dev, kAppendSrc, "PSCount").Get(), nullptr, 0); ctx->PSSetConstantBuffers(0, 1, cb.GetAddressOf()); ctx->Draw(3, 0);
    const UINT zero[16] = {}; auto ob = Buf(dev, 64, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, zero, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4); auto ov = WordsUav(dev, ob.Get(), 16); ID3D11UnorderedAccessView* none = nullptr;
    ctx->CSSetShader(CS(dev, kSmallCbCs, "CSRows").Get(), nullptr, 0); ctx->CSSetConstantBuffers(0, 1, cb.GetAddressOf()); ctx->CSSetUnorderedAccessViews(0, 1, ov.GetAddressOf(), nullptr); ctx->Dispatch(1, 1, 1); ctx->CSSetUnorderedAccessViews(0, 1, &none, nullptr);
    SetRT(ctx, nullptr); std::vector<uint32_t> out = ReadPixels(dev, ctx, t.tex.Get()); std::vector<unsigned char> words = ReadBuf(dev, ctx, ob.Get()); for (size_t i = 0; i + 4 <= words.size(); i += 4) { uint32_t w; memcpy(&w, &words[i], 4); out.push_back(w); }
    UINT64 passed = 0; if (Poll(ctx, query.Get(), &passed, sizeof passed) == S_OK) out.push_back((uint32_t)passed); else out.push_back(~0u);
    ctx->ClearState(); ctx->Flush(); return out;
}
// The pipeline cache file: a first device writes it; a second finds every pipeline made ahead by the cache's threads and
// creates none itself; a third draws at once, while those threads are still at work; a fourth has them switched off.
static void S22g_PipelinesMadeAheadFromTheCacheFile(D dev, C)
{
    if (dev) return;   // (Direct3D 11 has nothing to compare)
    wchar_t dir[MAX_PATH], path[MAX_PATH]; GetTempPathW(MAX_PATH, dir); swprintf(path, MAX_PATH, L"%sn11_s22g_%lu.cache", dir, GetCurrentProcessId()); DeleteFileW(path);
    struct Restore { std::wstring was = n11::g_pipelineCachePath; bool set = n11::g_pipelineCacheSet; std::wstring mine; ~Restore() { n11::g_pipelineCachePath = was; n11::g_pipelineCacheSet = set; DeleteFileW(mine.c_str()); DeleteFileW((mine + L".dxil").c_str()); SetEnvironmentVariableA("N11_PREBUILD", nullptr); } } restore; restore.mine = path;
    N11_SetPipelineCache(path);
    std::vector<uint32_t> first; long made1 = 0; bool replaced = false;   // replaced: a shader package is active on the device (F4RHI_DXIL_PACKAGE): the layer then keeps its cache in <path>.dxil (n11_device.h, OpenPipelineCache)
    { OwnN11 o; if (!o.Make()) Fail("N11_Create failed (first device)"); first = BusyFrame(o.dev, o.ctx); made1 = o.N()->core.psoCreated; replaced = o.N()->core.dxil; ULONG left = o.Destroy(); if (left && !g_abandoned) Fail("first device: %lu references left on the Direct3D 12 device", left); }
    const std::wstring written = replaced ? std::wstring(path) + L".dxil" : std::wstring(path);
    WIN32_FILE_ATTRIBUTE_DATA fa = {}; if (!GetFileAttributesExW(written.c_str(), GetFileExInfoStandard, &fa) || !fa.nFileSizeLow) Fail("the first device wrote no cache file (%ls)", written.c_str());
    if (made1 < 17) Fail("the frame made %ld pipelines; 17 or more were expected", made1);
    {   // second device: waits for the cache's threads, then draws
        OwnN11 o; if (!o.Make()) Fail("N11_Create failed (second device)"); n11::PipelineCache& c = o.N()->core.psoCache;
        for (int i = 0; i < 20000 && c.aheadRunning.load(); ++i) Sleep(1); if (c.aheadRunning.load()) Fail("the cache's threads did not finish in 20 s");
        std::vector<uint32_t> again = BusyFrame(o.dev, o.ctx); long made, used, failed, ahead; { std::lock_guard<std::mutex> hold(c.aheadLock); used = c.aheadUsed; failed = c.aheadFailed; ahead = c.aheadMade; } made = o.N()->core.psoCreated;
        Note("n11: cache file %lu bytes for %ld pipelines; second device: %ld made ahead, %ld of them used, %ld made when first drawn, %ld could not be made ahead", fa.nFileSizeLow, made1, ahead, used, made, failed);
        if (again != first) Fail("the frame drawn with pipelines made ahead differs from the first device's");
        if (made != 0 || used != made1 || failed != 0) Fail("second device: %ld pipelines made when first drawn (0 expected), %ld made ahead were used (%ld expected), %ld could not be made ahead", made, used, made1, failed);
        o.Destroy();
    }
    {   // third device: draws at once
        OwnN11 o; if (!o.Make()) Fail("N11_Create failed (third device)"); n11::PipelineCache& c = o.N()->core.psoCache;
        std::vector<uint32_t> again = BusyFrame(o.dev, o.ctx); long used; { std::lock_guard<std::mutex> hold(c.aheadLock); used = c.aheadUsed; } const long made = o.N()->core.psoCreated;
        Note("n11: third device, drawing while the cache's threads work: %ld made ahead were used, %ld made when first drawn", used, made);
        if (again != first) Fail("the frame drawn while the cache's threads were at work differs from the first device's");
        if (used + made != made1) Fail("third device: %ld made ahead used + %ld made when first drawn is not the %ld pipelines of the frame", used, made, made1);
        ULONG left = o.Destroy(); if (left && !g_abandoned) Fail("third device: %lu references left on the Direct3D 12 device (the cache's threads?)", left);
    }
    {   // fourth device: N11_PREBUILD=0
        SetEnvironmentVariableA("N11_PREBUILD", "0"); OwnN11 o; if (!o.Make()) Fail("N11_Create failed (fourth device)"); SetEnvironmentVariableA("N11_PREBUILD", nullptr); n11::PipelineCache& c = o.N()->core.psoCache;
        std::vector<uint32_t> again = BusyFrame(o.dev, o.ctx); const long made = o.N()->core.psoCreated; Note("n11: fourth device, N11_PREBUILD=0: %ld pipelines made when first drawn, %ld of them from the file, in %.2f ms", made, (long)c.loaded, o.N()->core.psoMs);
        if (again != first) Fail("the frame drawn with N11_PREBUILD=0 differs from the first device's"); if (made != made1) Fail("fourth device: %ld pipelines made when first drawn, %ld expected", made, made1);
        o.Destroy();
    }
}

// The device is created and destroyed 40 times (N11_TEST_DEVICES=<n> for more), each time with a swap chain on the same window and a frame drawn and
// presented. Nothing of Direct3D 12 may outlive a device, and the process may not grow.
static void S22i_DeviceCreatedAndDestroyed40Times(D dev, C)
{
    if (dev) return;
    HWND w = MakeWindow("native_test: n11, created and destroyed", 780); struct Sample { DWORD handles, threads; SIZE_T bytes; ULONG left; }; std::vector<uint32_t> first;
    char env[16] = ""; int count = 40; if (GetEnvironmentVariableA("N11_TEST_DEVICES", env, sizeof env) && atoi(env) > 40) count = atoi(env);   // (more of them, to tell a leak from memory that levels off)
    std::vector<Sample> s((size_t)count);
    for (int i = 0; i < count; ++i) {
        OwnN11 o; if (!o.Make(w)) Fail("iteration %d: N11_Create with a swap chain on the window the last device used failed", i);
        std::vector<uint32_t> out = BusyFrame(o.dev, o.ctx); if (i == 0) first = out; else if (out != first) Fail("iteration %d: the frame differs from the first device's", i);
        for (int f = 0; f < 2; ++f) {
            ComPtr<ID3D11Texture2D> bb; HR(o.swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)bb.GetAddressOf())); auto rtv = RTV(o.dev, bb.Get()); Clear(o.ctx, rtv.Get(), 0.1f, 0.2f, 0.3f, 1); SetRT(o.ctx, rtv.Get()); Viewport(o.ctx, 320, 240); ColorPipe p(o.dev); p.Bind(o.ctx); ColorPipe::DrawQuad(o.dev, o.ctx, -0.5f, -0.5f, 0.5f, 0.5f, 0, 1, 0, 0);
            SetRT(o.ctx, nullptr); HR(o.swap->Present(0, 0)); rtv.Reset(); bb.Reset(); o.ctx->ClearState();
            if (f == 0 && (i & 1)) HR(o.swap->ResizeBuffers(0, 300, 200, DXGI_FORMAT_UNKNOWN, DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH));
        }
        s[i].left = o.Destroy(); PumpMessages();
        GetProcessHandleCount(GetCurrentProcess(), &s[i].handles); s[i].threads = ThreadCount(); s[i].bytes = PrivateBytes();
    }
    DestroyWindow(w); PumpMessages();
    for (int i = 0; i < count; i += (i == 0 ? 4 : 5)) Note("n11: after device %2d: %lu handles, %lu threads, %.1f MB private, %lu references left on the Direct3D 12 device", i + 1, s[i].handles, s[i].threads, s[i].bytes / 1048576.0, s[i].left);
    for (int i = 0; i < count; ++i) if (s[i].left && !g_abandoned) Fail("device %d: %lu references were left on the Direct3D 12 device after everything was released", i + 1, s[i].left);
    const int last = count - 1; if (s[last].left != s[4].left) Fail("references left on the Direct3D 12 device grow: %lu after device 5, %lu after device %d", s[4].left, s[last].left, count);
    // The first dozen devices fill caches of the process (heap, driver, thread pool); after that the counts move by a few
    // either way and private bytes by tens of MB, without a direction (seen over 80 devices). Compared: device 15 or the
    // middle value of devices 16..20 against the last.
    if (s[last].handles > s[14].handles + 64) Fail("handles grow: %lu after device 15, %lu after device %d", s[14].handles, s[last].handles, count);
    if (s[last].threads > s[14].threads + 6) Fail("threads grow: %lu after device 15, %lu after device %d", s[14].threads, s[last].threads, count);
    // (a leak of one 8 MB upload page per device would show as 160 MB; one of less than 2 MB per device is not seen this way)
    auto middle = [&](int from) { SIZE_T v[5]; for (int i = 0; i < 5; ++i) v[i] = s[from + i].bytes; std::sort(v, v + 5); return v[2]; }; double early = middle(15) / 1048576.0; const double late = middle(count - 5) / 1048576.0;
    // (on the AMD adapter private bytes wander by 200 MB over the first twenty devices, 520..760 MB seen in one run, so the highest of them is the
    // level compared against; eight MB leaked per device still shows as 140 MB over it)
    double top = 0; for (int i = 0; i < 20; ++i) top = (std::max)(top, s[i].bytes / 1048576.0);
    Note("n11: private bytes, middle value: %.1f MB over devices 16..20, %.1f MB over the last five; highest of the first twenty %.1f MB", early, late, top);
    if (late > top + 48) Fail("private bytes grow: highest of the first twenty devices %.1f MB, middle value %.1f MB over the last five", top, late);
}

// The Direct3D 12 device is removed under the layer (ID3D12Device5::RemoveDevice): one report in the log, the removed
// reason on the Direct3D 11 device, no crash or hang in anything a frame does afterwards, and a release so complete that
// the next device is a new, working one.
static void S22h_DeviceRemoved(D dev, C)
{
    if (dev) return;
    SetEnvironmentVariableA("N11_DRED", "1"); OwnN11 o; const bool ok = o.Make(); SetEnvironmentVariableA("N11_DRED", nullptr); if (!ok) Fail("N11_Create failed");
    {
        D d = o.dev; C c = o.ctx; Target t = MakeTarget(d, 32, 32); ColorPipe p(d); auto dvb = Buf(d, 6 * sizeof(V), D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE); auto cb = DynCB(d, 16); UINT stride = sizeof(V), off = 0;
        D3D11_TEXTURE2D_DESC sd; t.tex->GetDesc(&sd); sd.Usage = D3D11_USAGE_STAGING; sd.BindFlags = 0; sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ; ComPtr<ID3D11Texture2D> staging; HR(d->CreateTexture2D(&sd, nullptr, &staging));
        D3D11_QUERY_DESC qd = { D3D11_QUERY_OCCLUSION, 0 }, ed = { D3D11_QUERY_EVENT, 0 }; ComPtr<ID3D11Query> query, event; HR(d->CreateQuery(&qd, &query)); HR(d->CreateQuery(&ed, &event));
        ComPtr<ID3D11DeviceContext> a; HR(d->CreateDeferredContext(0, &a));
        auto frame = [&] {   // what a frame does; results are not looked at
            float col[4] = { 0, 0, 0, 1 }; c->ClearRenderTargetView(t.rtv.Get(), col); SetRT(c, t.rtv.Get()); Viewport(c, 32, 32); p.Bind(c);
            D3D11_MAPPED_SUBRESOURCE m = {}; if (SUCCEEDED(c->Map(dvb.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m)) && m.pData) { std::vector<V> v; Quad(v, -1, -1, 1, 1, 0, 1, 0, 0); memcpy(m.pData, v.data(), v.size() * sizeof(V)); c->Unmap(dvb.Get(), 0); }
            c->IASetVertexBuffers(0, 1, dvb.GetAddressOf(), &stride, &off); c->Begin(query.Get()); c->Draw(6, 0); c->End(query.Get()); c->End(event.Get());
            const float four[4] = { 1, 2, 3, 4 }; ComPtr<ID3D11Buffer> made; D3D11_BUFFER_DESC bd = { 16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 }; D3D11_SUBRESOURCE_DATA init = { four, 0, 0 }; d->CreateBuffer(&bd, &init, &made); if (made) c->UpdateSubresource(made.Get(), 0, nullptr, four, 0, 0);
            ComPtr<ID3D11Texture2D> tex; D3D11_TEXTURE2D_DESC td = {}; td.Width = td.Height = 8; td.MipLevels = td.ArraySize = 1; td.Format = DXGI_FORMAT_R8G8B8A8_UNORM; td.SampleDesc.Count = 1; td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET; d->CreateTexture2D(&td, nullptr, &tex); if (tex) { ComPtr<ID3D11RenderTargetView> rv; d->CreateRenderTargetView(tex.Get(), nullptr, &rv); if (rv) c->ClearRenderTargetView(rv.Get(), col); }
            SetRT(a.Get(), t.rtv.Get()); Viewport(a.Get(), 32, 32); p.Bind(a.Get()); a->IASetVertexBuffers(0, 1, dvb.GetAddressOf(), &stride, &off); a->Draw(6, 0); ComPtr<ID3D11CommandList> l; a->FinishCommandList(FALSE, &l); if (l) c->ExecuteCommandList(l.Get(), FALSE);
            c->Flush(); UINT64 n = 0; BOOL done = FALSE; for (int i = 0; i < 200 && c->GetData(query.Get(), &n, sizeof n, 0) == S_FALSE; ++i) Sleep(1); for (int i = 0; i < 200 && c->GetData(event.Get(), &done, sizeof done, 0) == S_FALSE; ++i) Sleep(1);
            c->CopyResource(staging.Get(), t.tex.Get()); uint32_t px = 0; if (SUCCEEDED(c->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &m)) && m.pData) { memcpy(&px, m.pData, 4); c->Unmap(staging.Get(), 0); } c->ClearState(); return px;
        };
        const uint32_t before = frame(); if (before != 0xff0000ffu) Fail("before the removal the frame's first pixel is 0x%08x, not red", before);
        if (d->GetDeviceRemovedReason() != S_OK) Fail("GetDeviceRemovedReason is 0x%08lx before the removal", (unsigned long)d->GetDeviceRemovedReason());
        ComPtr<ID3D12Device5> d5; if (FAILED(o.N()->core.d12.As(&d5))) { Note("n11: skipped: this Direct3D 12 has no ID3D12Device5::RemoveDevice"); return; }
        const int lines0 = g_lossLines; d5->RemoveDevice(); d5.Reset();
        for (int i = 0; i < 3; ++i) frame();
        const HRESULT reason = d->GetDeviceRemovedReason(); const int lines = g_lossLines - lines0; Note("n11: after RemoveDevice: GetDeviceRemovedReason 0x%08lx, %d report(s) in the log", (unsigned long)reason, lines);
        if (reason != DXGI_ERROR_DEVICE_REMOVED && reason != DXGI_ERROR_DEVICE_HUNG && reason != DXGI_ERROR_DEVICE_RESET && reason != DXGI_ERROR_DRIVER_INTERNAL_ERROR) Fail("GetDeviceRemovedReason is 0x%08lx after the removal", (unsigned long)reason);
        if (lines != 1) Fail("the loss was reported %d times in the log (once expected)", lines);
    }
    const ULONG left = o.Destroy(); if (left && !g_abandoned) Fail("%lu references were left on the removed Direct3D 12 device after everything was released", left);
    OwnN11 o2; if (!o2.Make()) Fail("N11_Create failed after the removed device was released (a Direct3D 12 device that is still alive stays removed)");
    if (o2.dev->GetDeviceRemovedReason() != S_OK) Fail("the device made after the removed one reports 0x%08lx", (unsigned long)o2.dev->GetDeviceRemovedReason());
    { Target t = MakeTarget(o2.dev, 16, 16); Clear(o2.ctx, t.rtv.Get(), 0, 1, 0, 1); std::vector<uint32_t> px = ReadPixels(o2.dev, o2.ctx, t.tex.Get()); if (px[0] != 0xff00ff00u) Fail("the device made after the removed one cleared a target to 0x%08x", px[0]); }
    o2.Destroy();
}
// N11_StandIns: views named in one place meet others in theirs, what is bound already included; N11_ViewOpaque: the fourth channel reads 1. Direct3D 11 is told the other views outright.
static void S22k_ViewsStoodIn(D dev, C ctx)
{
    const bool ours = AsN11(dev) != nullptr; const UINT w = 32, h = 16; Target a[2], b[2]; ComPtr<ID3D11UnorderedAccessView> au, bu;
    const UINT bind = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
    for (int i = 0; i < 2; ++i) for (Target* t : { &a[i], &b[i] }) { t->tex = Tex2D(dev, w, h, t == &a[i] ? DXGI_FORMAT_R11G11B10_FLOAT : DXGI_FORMAT_R16G16B16A16_FLOAT, bind); t->rtv = RTV(dev, t->tex.Get()); t->srv = SRV(dev, t->tex.Get()); }
    HR(dev->CreateUnorderedAccessView(a[1].tex.Get(), nullptr, &au)); HR(dev->CreateUnorderedAccessView(b[1].tex.Get(), nullptr, &bu));
    for (int i = 0; i < 2; ++i) { Clear(ctx, a[i].rtv.Get(), 0.25f, 0.5f, 0.125f, 1); Clear(ctx, b[i].rtv.Get(), 2, 3, 4, 1); }
    Target out[3] = { MakeTarget(dev, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT), MakeTarget(dev, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT), MakeTarget(dev, w, h, DXGI_FORMAT_R16G16B16A16_FLOAT) };
    ID3D11ShaderResourceView* none = nullptr; const auto show = [&](Target& to) { ResetDrawState(ctx); SetRT(ctx, to.rtv.Get()); Viewport(ctx, (float)w, (float)h); ctx->VSSetShader(VS(dev, nullptr, "VSFull").Get(), nullptr, 0);
        ctx->PSSetShader(PS(dev, "Texture2D<float4> t : register(t0); float4 PSLook(VO i) : SV_Target { return t.Load(int3(i.pos.xy, 0)); }", "PSLook").Get(), nullptr, 0); ctx->Draw(3, 0); };
    ColorPipe pipe(dev); ResetDrawState(ctx); pipe.Bind(ctx); Viewport(ctx, (float)w, (float)h);
    SetRT(ctx, a[0].rtv.Get()); pipe.DrawQuad(dev, ctx, -1, -1, 0, 1, 0.5f, 0.75f, 0.5f, 0.25f);   // the left half, into the texture that is named
    Target* const m = ours ? a : b;   // what the calls name from here on
    if (ours) { IUnknown* was[5] = { a[0].rtv.Get(), a[0].srv.Get(), a[1].rtv.Get(), a[1].srv.Get(), au.Get() }, *now[5] = { b[0].rtv.Get(), b[0].srv.Get(), b[1].rtv.Get(), b[1].srv.Get(), bu.Get() }; N11_StandIns(ctx, 5, was, now); }
    else SetRT(ctx, b[0].rtv.Get());
    pipe.DrawQuad(dev, ctx, -1, 0, 1, 1, 0.5f, 5, 6, 7);   // nothing bound anew: the bound target has changed
    { const FLOAT c[4] = { 0.5f, 9, 0.5f, 1 }; ctx->ClearRenderTargetView(m[1].rtv.Get(), c); }
    SetRT(ctx, m[1].rtv.Get()); pipe.Bind(ctx); pipe.DrawQuad(dev, ctx, 0, -1, 1, 0, 0.5f, 8, 0.0625f, 3);
    SetRT(ctx, nullptr); ctx->PSSetShaderResources(0, 1, m[1].srv.GetAddressOf()); show(out[0]);
    ctx->PSSetShaderResources(0, 1, &none); SetRT(ctx, nullptr); { const FLOAT c[4] = { 11, 0.5f, 2, 1 }; ctx->ClearUnorderedAccessViewFloat((ours ? au : bu).Get(), c); } ctx->PSSetShaderResources(0, 1, m[1].srv.GetAddressOf()); show(out[1]);
    if (ours) N11_StandIns(ctx, 0, nullptr, nullptr); else ctx->PSSetShaderResources(0, 1, a[1].srv.GetAddressOf());
    show(out[2]);   // the texture that is named is read again, without being bound anew
    ctx->PSSetShaderResources(0, 1, &none); SetRT(ctx, nullptr);
    for (int i = 0; i < 2; ++i) { CapTex(dev, ctx, Fmt("the named texture %d", i), a[i].tex.Get(), 1e-6); CapTex(dev, ctx, Fmt("the one in its place %d", i), b[i].tex.Get(), 1e-6); } for (int i = 0; i < 3; ++i) CapTex(dev, ctx, Fmt("what was read %d", i), out[i].tex.Get(), 1e-6);
    Clear(ctx, b[0].rtv.Get(), 2, 3, 4, ours ? 0.25f : 1.0f); if (ours) N11_ViewOpaque(b[0].srv.Get()); ctx->PSSetShaderResources(0, 1, b[0].srv.GetAddressOf()); show(out[0]); ctx->PSSetShaderResources(0, 1, &none); SetRT(ctx, nullptr);
    CapTex(dev, ctx, "an opaque view", out[0].tex.Get(), 1e-6);
}

// ResizeTarget in a window, ResizeBuffers(0, 0) to the window's new size, another size and format; then (n11 only, and only
// with a display attached) the borderless "fullscreen" of the layer and back.
static void S22j_SwapChainResizeTargetAndFullscreen(D dev, C ctx)
{
    IDXGISwapChain* sc = t_swap; if (!sc) Fail("no swap chain");
    DXGI_SWAP_CHAIN_DESC sd = {}; HR(sc->GetDesc(&sd)); HWND w = sd.OutputWindow; const UINT flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
    auto frame = [&](const char* what, bool capture = true) {
        ComPtr<ID3D11Texture2D> bb; HR(sc->GetBuffer(0, __uuidof(ID3D11Texture2D), (void**)bb.GetAddressOf())); D3D11_TEXTURE2D_DESC bd; bb->GetDesc(&bd);
        if (capture) { CapI(Fmt("%s: back buffer width", what), bd.Width); CapI(Fmt("%s: back buffer height", what), bd.Height); CapI(Fmt("%s: back buffer format", what), bd.Format); }
        { auto rtv = RTV(dev, bb.Get()); Clear(ctx, rtv.Get(), 0.2f, 0.3f, 0.4f, 1); SetRT(ctx, rtv.Get()); Viewport(ctx, (float)bd.Width, (float)bd.Height); ColorPipe p(dev); p.Bind(ctx); ColorPipe::DrawQuad(dev, ctx, -0.5f, -0.5f, 0.5f, 0.5f, 0, 1, 0.5f, 0.25f); }
        if (capture) CapTex(dev, ctx, Fmt("%s: before Present", what), bb.Get(), 1);
        SetRT(ctx, nullptr); const HRESULT hr = sc->Present(0, 0); if (capture) CapI(Fmt("%s: Present succeeds", what), SUCCEEDED(hr)); else if (FAILED(hr)) Fail("%s: Present -> 0x%08lx", what, (unsigned long)hr);
        bb.Reset(); ctx->ClearState(); ctx->Flush(); PumpMessages(); return std::pair<UINT, UINT>(bd.Width, bd.Height);
    };
    auto client = [&](const char* what) { RECT r = {}; GetClientRect(w, &r); CapI(Fmt("%s: client width", what), r.right); CapI(Fmt("%s: client height", what), r.bottom); };
    frame("as created");
    DXGI_MODE_DESC md = {}; md.Width = 400; md.Height = 300; md.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    CapI("ResizeTarget(400x300) in a window", (long long)(unsigned)sc->ResizeTarget(&md)); PumpMessages(); client("after ResizeTarget");
    { DXGI_SWAP_CHAIN_DESC now = {}; HR(sc->GetDesc(&now)); CapI("buffers keep their width until ResizeBuffers", now.BufferDesc.Width); }
    CapI("ResizeBuffers(0, 0)", (long long)(unsigned)sc->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, flags)); frame("after ResizeBuffers(0, 0)");
    CapI("ResizeBuffers(2, 200x120, BGRA)", (long long)(unsigned)sc->ResizeBuffers(2, 200, 120, DXGI_FORMAT_B8G8R8A8_UNORM, flags)); frame("200x120 BGRA"); client("after ResizeBuffers to another size");
    CapI("ResizeBuffers(0, 0) again", (long long)(unsigned)sc->ResizeBuffers(0, 0, 0, DXGI_FORMAT_R8G8B8A8_UNORM, flags)); frame("back at the window's size");
    { BOOL fs = TRUE; HR(sc->GetFullscreenState(&fs, nullptr)); CapI("GetFullscreenState in a window", fs); DXGI_SWAP_CHAIN_DESC now = {}; HR(sc->GetDesc(&now)); CapI("Windowed in the description", now.Windowed); CapI("width in the description", now.BufferDesc.Width); CapI("height in the description", now.BufferDesc.Height); }
    if (!AsN11(dev)) return;   // (exclusive fullscreen on Direct3D 11 itself would change the display mode of the machine the tests run on)
    ComPtr<IDXGIOutput> out; DXGI_OUTPUT_DESC od = {}; if (FAILED(sc->GetContainingOutput(&out)) || !out || FAILED(out->GetDesc(&od)) || !od.AttachedToDesktop) { Note("n11: fullscreen part SKIPPED: no display output is attached to the desktop"); return; }
    RECT before = {}; GetWindowRect(w, &before); const LONG style = GetWindowLongA(w, GWL_STYLE);
    HRESULT hr = sc->SetFullscreenState(TRUE, nullptr); PumpMessages(); if (FAILED(hr)) Fail("SetFullscreenState(TRUE) -> 0x%08lx", (unsigned long)hr);
    BOOL fs = FALSE; sc->GetFullscreenState(&fs, nullptr); if (!fs) Fail("GetFullscreenState says windowed after SetFullscreenState(TRUE)");
    RECT full = {}; GetWindowRect(w, &full); const RECT mon = od.DesktopCoordinates;
    if (full.left != mon.left || full.top != mon.top || full.right != mon.right || full.bottom != mon.bottom) Fail("fullscreen: the window is (%ld,%ld)-(%ld,%ld), the output (%ld,%ld)-(%ld,%ld)", full.left, full.top, full.right, full.bottom, mon.left, mon.top, mon.right, mon.bottom);
    hr = sc->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, flags); if (FAILED(hr)) Fail("fullscreen: ResizeBuffers(0, 0) -> 0x%08lx", (unsigned long)hr);
    auto size = frame("fullscreen", false); if ((LONG)size.first != mon.right - mon.left || (LONG)size.second != mon.bottom - mon.top) Fail("fullscreen: ResizeBuffers(0, 0) gave %ux%u on an output of %ldx%ld", size.first, size.second, mon.right - mon.left, mon.bottom - mon.top);
    md.Width = 800; md.Height = 600; hr = sc->ResizeTarget(&md); if (FAILED(hr)) Fail("fullscreen: ResizeTarget -> 0x%08lx", (unsigned long)hr);
    hr = sc->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, flags); if (FAILED(hr)) Fail("fullscreen: ResizeBuffers(0, 0) after ResizeTarget -> 0x%08lx", (unsigned long)hr);
    size = frame("fullscreen 800x600", false); if (size.first != 800 || size.second != 600) Fail("fullscreen: after ResizeTarget(800x600), ResizeBuffers(0, 0) gave %ux%u", size.first, size.second);
    hr = sc->SetFullscreenState(FALSE, nullptr); PumpMessages(); if (FAILED(hr)) Fail("SetFullscreenState(FALSE) -> 0x%08lx", (unsigned long)hr);
    RECT after = {}; GetWindowRect(w, &after); const LONG styleAfter = GetWindowLongA(w, GWL_STYLE);
    if (memcmp(&after, &before, sizeof after) || ((style ^ styleAfter) & (WS_CAPTION | WS_THICKFRAME | WS_POPUP))) Fail("back in a window: rectangle (%ld,%ld)-(%ld,%ld) style 0x%lx, before (%ld,%ld)-(%ld,%ld) style 0x%lx", after.left, after.top, after.right, after.bottom, styleAfter, before.left, before.top, before.right, before.bottom, style);
    hr = sc->ResizeBuffers(0, 0, 0, DXGI_FORMAT_UNKNOWN, flags); if (FAILED(hr)) Fail("back in a window: ResizeBuffers(0, 0) -> 0x%08lx", (unsigned long)hr);
    RECT cr = {}; GetClientRect(w, &cr); size = frame("back in a window", false); if ((LONG)size.first != cr.right || (LONG)size.second != cr.bottom) Fail("back in a window: ResizeBuffers(0, 0) gave %ux%u for a client area of %ldx%ld", size.first, size.second, cr.right, cr.bottom);
    Note("n11: fullscreen part ran on an output of %ldx%ld", mon.right - mon.left, mon.bottom - mon.top);
}

// =====================================================================================================================
// 23. the two halves of the layer together: draw packets, recorded on the calling thread and on worker threads, with
//     constant buffers smaller than the shader declares; queries and predicates around runs the threads record; then
//     (n11 only, on devices the scenario makes itself) a device lost while the threads record, and teardown with threads
// =====================================================================================================================
static const char* kGeoShortSrc = R"(
cbuffer Frame : register(b0) { float4 frameScale; float4 frameMore; };
cbuffer Geom : register(b2) { float4 rect; float4 tintV; float4 geomMore[2]; };
struct GV { float4 pos : SV_Position; float2 uv : TEXCOORD0; float4 col : COLOR0; };
GV VSShort(float2 p : POSITION, float2 uv : TEXCOORD0) { GV o; o.pos = float4((rect.xy + p * rect.zw) * frameScale.xy + frameScale.zw, 0.5, 1); o.uv = uv; o.col = tintV * 0.5 + geomMore[0] * 0.5 + geomMore[1] * 0.25 + frameMore * 0.5; return o; }
cbuffer Mat : register(b2) { float4 matTint; float4 matMore[3]; };
cbuffer PFrame : register(b12) { float4 frameAdd; float4 frameAddMore; };
Texture2D t0 : register(t0); SamplerState s0 : register(s0);
float4 PSShort(GV i) : SV_Target { float4 c = t0.Sample(s0, i.uv); return float4((c * matTint * i.col + frameAdd + matMore[0] * 0.5 + matMore[1] * 0.25 + matMore[2] * 0.125 + frameAddMore * 0.5).rgb, 1); }
)";
// Every constant buffer of a run is smaller than its cbuffer: the frame's (b0 and b12, bound with Direct3D 11 calls before
// the run: 16 bytes for 32), the vertex constants each packet carries (32 bytes for 64) and the material buffers packets
// name for pixel b2 (16 bytes for 64). What the shaders read past the end is zero on Direct3D 11. First the upload memory
// is given other contents, so that zeros are not there by chance.
static void S23a_GeoPacketsConstantBuffersSmallerThanTheShaderDeclares(D dev, C ctx)
{
    {
        auto big = Buf(dev, 65536, D3D11_USAGE_DYNAMIC, D3D11_BIND_VERTEX_BUFFER, D3D11_CPU_ACCESS_WRITE); auto little = DynCB(dev, 256); auto mid = DynCB(dev, 1024); std::vector<float> junk(16384, 0.37f); Target w = MakeTarget(dev, 4, 4);
        for (int round = 0; round < 12; ++round) { for (int i = 0; i < 12; ++i) { Discard(ctx, big.Get(), junk.data(), 65536); Discard(ctx, little.Get(), junk.data(), 256); Discard(ctx, mid.Get(), junk.data(), 1024); } Clear(ctx, w.rtv.Get(), 0, 0, 0, 1); ctx->Flush(); if (round % 4 == 3) ReadPixels(dev, ctx, w.tex.Get()); }
    }
    GeoKit g(dev, ctx); ctx->RSSetState(g.raster[0].Get()); ctx->OMSetDepthStencilState(g.depth[1].Get(), 0); g.s.rasterNow = 0; g.s.depthNow = 1;
    auto vs = VS(dev, kGeoShortSrc, "VSShort"); auto ps = PS(dev, kGeoShortSrc, "PSShort"); ctx->VSSetShader(vs.Get(), nullptr, 0); ctx->PSSetShader(ps.Get(), nullptr, 0);
    std::vector<GeoObj> objs; for (int k = 0; k < 120; ++k) { GeoObj o = g.Obj(k, 12, 10); o.depth = 1; if (k % 11 == 5) o.psCb = nullptr; objs.push_back(o); }
    g.Frame(1, 0.5f, 0, 0); GeoReplay(g.s, objs);                                              // recorded as the environment says (F4RHI_GEO_WORKERS unset: on this thread)
    g.Frame(0.08f, 0.08f, 0.9f, 0.4f); ctx->DrawIndexed(6, 0, 0);                              // an ordinary draw with the buffers the run left bound
    CapTex(dev, ctx, "a run with short constant buffers and a draw after it (top half)", g.t.tex.Get(), 1);
    {
        GeoThreads w(dev, 0, 16);                                                              // the same through worker threads, from the first packet
        g.Frame(1, 0.5f, 0, 0.5f); GeoReplay(g.s, objs);
        g.Frame(0.08f, 0.08f, 0.9f, 0.9f); ctx->DrawIndexed(6, 0, 0);
        w.Check(110, 7);
    }
    GeoStateCaps(ctx, "after the runs", g.known);
    SetRT(ctx, nullptr); CapTex(dev, ctx, "the same run through worker threads (bottom half)", g.t.tex.Get(), 1);
}

// Occlusion queries and predicates around runs that worker threads record, with submits while they are open: a query
// begun and ended inside a run with a Flush between; a query around two runs and the Flush between them, begun while the
// chunks of an earlier run wait; a predicate counted over a run with a Flush inside; runs drawn under predication, which
// is set and taken off inside a run.
static void S23d_GeoWorkersQueriesAndPredicatesAcrossSubmits(D dev, C ctx)
{
    GeoThreads w(dev, 0, 16); GeoKit g(dev, ctx); ctx->RSSetState(g.raster[0].Get()); ctx->OMSetDepthStencilState(g.depth[1].Get(), 0); g.s.rasterNow = 0; g.s.depthNow = 1;
    D3D11_QUERY_DESC qd = { D3D11_QUERY_OCCLUSION, 0 }, pd = { D3D11_QUERY_OCCLUSION_PREDICATE, 0 }; ComPtr<ID3D11Query> q[2]; for (auto& x : q) HR(dev->CreateQuery(&qd, &x));
    ComPtr<ID3D11Predicate> seen, unseen; HR(dev->CreatePredicate(&pd, &seen)); HR(dev->CreatePredicate(&pd, &unseen));
    std::vector<GeoObj> objs; for (int k = 0; k < 200; ++k) { GeoObj o = g.Obj(k, 20, 10); o.depth = 1; objs.push_back(o); }
    g.Frame(0.5f, 0.5f, 0, 0);
    GeoReplay(g.s, objs, [&](size_t k) { if (k == 50) ctx->Begin(q[0].Get()); if (k == 100) ctx->Flush(); if (k == 150) ctx->End(q[0].Get()); });   // objects 50 to 149 counted, over two lists
    g.Frame(0.5f, 0.5f, 0.5f, 0);
    GeoReplay(g.s, objs); ctx->Begin(q[1].Get()); GeoReplay(g.s, objs); ctx->Flush(); GeoReplay(g.s, objs); ctx->End(q[1].Get());                   // the second and third run counted
    g.Frame(0.5f, 0.5f, 0, 0.5f);
    ctx->Begin(seen.Get()); GeoReplay(g.s, objs, [&](size_t k) { if (k == 120) ctx->Flush(); }); ctx->End(seen.Get());                               // true, counted over two lists
    { auto never = DS(dev, DSDesc(TRUE, D3D11_DEPTH_WRITE_MASK_ZERO, D3D11_COMPARISON_NEVER)); ctx->OMSetDepthStencilState(never.Get(), 0);   // false: two draws that fail the depth test, a Flush between them
      ctx->Begin(unseen.Get()); ctx->DrawIndexed(6, 0, 0); ctx->Flush(); ctx->DrawIndexed(6, 0, 0); ctx->End(unseen.Get()); ctx->OMSetDepthStencilState(g.depth[1].Get(), 0); }
    // Draws under predication go to a target of their own, which is not compared with Direct3D 11: the AMD Direct3D 11
    // driver draws or skips them differently from run to run, and draws them all once GetData was called for the
    // predicate (seen while writing this). On n11 the picture is checked against what the calls mean.
    Target pt = MakeTarget(dev, 256, 256); Clear(ctx, pt.rtv.Get(), 0, 0, 0, 1); SetRT(ctx, pt.rtv.Get(), g.d.dsv.Get());
    g.Frame(0.5f, 0.5f, 0, 0); ctx->SetPredication(seen.Get(), FALSE); GeoReplay(g.s, objs);                                                         // a whole run drawn (top left)
    g.Frame(0.5f, 0.5f, 0.5f, 0); ctx->SetPredication(unseen.Get(), FALSE); GeoReplay(g.s, objs);                                                    // a whole run not drawn (top right)
    g.Frame(1, 0.5f, 0, 0.5f);
    GeoReplay(g.s, objs, [&](size_t k) { if (k == 60) ctx->SetPredication(seen.Get(), FALSE); if (k == 120) ctx->SetPredication(seen.Get(), TRUE); if (k == 160) ctx->SetPredication(nullptr, FALSE); });   // rows of 20: 0-2 not, 3-5 drawn, 6-7 not, 8-9 drawn (by the threads)
    if (AsN11(dev)) {
        std::vector<uint32_t> px = ReadPixels(dev, ctx, pt.tex.Get()); SetRT(ctx, pt.rtv.Get(), g.d.dsv.Get());
        auto drawn = [&](int x0, int y0, int x1, int y1) { int n = 0; for (int y = y0; y < y1; ++y) for (int x = x0; x < x1; ++x) if ((px[(size_t)y * 256 + x] >> 24) != 0xff) ++n; return n * 100 / ((x1 - x0) * (y1 - y0)); };
        const int a = drawn(0, 0, 128, 128), b = drawn(128, 0, 256, 128), r0 = drawn(0, 129, 256, 165), r3 = drawn(0, 168, 256, 203), r6 = drawn(0, 206, 256, 229), r8 = drawn(0, 232, 256, 256);
        Note("n11: drawn under predication, percent of each area: run under a true predicate %d, under a false one %d; rows 0-2 %d, 3-5 %d, 6-7 %d, 8-9 %d", a, b, r0, r3, r6, r8);
        if (a < 50 || b != 0 || r0 != 0 || r3 < 50 || r6 != 0 || r8 < 50) Fail("n11: draws under predication: %d%% of the run under a true predicate drawn (most expected), %d%% under a false one (none); rows 0-2 %d%% (none), 3-5 %d%% (most), 6-7 %d%% (none), 8-9 %d%% (most)", a, b, r0, r3, r6, r8);
    }
    SetRT(ctx, g.t.rtv.Get(), g.d.dsv.Get());    { BOOL b = 2; HRESULT hr = Poll(ctx, seen.Get(), &b, sizeof b); CapI("predicate over a run: reached S_OK", hr == S_OK); CapI("predicate over a run: answer", b); b = 2; hr = Poll(ctx, unseen.Get(), &b, sizeof b); CapI("predicate over hidden draws: reached S_OK", hr == S_OK); CapI("predicate over hidden draws: answer", b); }
    for (int i = 0; i < 2; ++i) { UINT64 n = ~0ull; HRESULT hr = Poll(ctx, q[i].Get(), &n, sizeof n); CapI(Fmt("query %d: reached S_OK", i), hr == S_OK); CapI(Fmt("query %d: samples passed", i), (long long)n); }
    GeoStateCaps(ctx, "after the runs", g.known);
    SetRT(ctx, nullptr); CapTex(dev, ctx, "runs under queries and predicates", g.t.tex.Get(), 1);
    w.Check(320, 18);
}

static size_t GeoDrawnPixels(const std::vector<uint32_t>& px) { size_t n = 0; for (uint32_t p : px) if ((p >> 24) != 0xff) ++n; return n; }   // (the kit clears to alpha 1 and its pixel shader writes 0.7)
// What S23b and S23c set on a device of their own: packets go to worker threads from the first one, 16 a list.
static n11::Context* OwnGeoThreads(OwnN11& o) { n11::Context* c = o.N()->immediate; if (!c->geoInit) c->GeoSetup(); if (!c->geoWorkers) c->geoWorkers = 3; c->geoSplit = 0; c->geoChunkPackets = 16; c->geoMinRun = ~0u; return c; }

// The Direct3D 12 device is removed in the middle of a run whose packets worker threads are recording: no hang in the
// submits that wait for them, one report in the log, runs and submits afterwards do nothing and return, and the release
// leaves nothing of the device (the threads end; the lists and allocators they recorded with are given back).
static void S23b_DeviceRemovedWhileWorkerThreadsRecord(D dev, C)
{
    if (dev) return;
    const DWORD threads0 = ThreadCount(); OwnN11 o; if (!o.Make()) Fail("N11_Create failed");
    {
        D d = o.dev; C c = o.ctx; n11::Context* im = OwnGeoThreads(o); GeoKit g(d, c, 128, 128); c->RSSetState(g.raster[0].Get()); c->OMSetDepthStencilState(g.depth[1].Get(), 0); g.s.rasterNow = 0; g.s.depthNow = 1;
        std::vector<GeoObj> objs; for (int k = 0; k < 800; ++k) { GeoObj o2 = g.Obj(k, 40, 20); o2.depth = 1; objs.push_back(o2); }
        for (int f = 0; f < 2; ++f) { g.Frame(1, 1, 0, 0); GeoReplay(g.s, objs); c->Flush(); }                    // two frames first: lists and allocators are pooled ones from here on
        std::vector<uint32_t> px = ReadPixels(d, c, g.t.tex.Get()); const size_t drawn = GeoDrawnPixels(px); if (drawn < px.size() / 4) Fail("before the removal the run drew %zu of %zu pixels", drawn, px.size());
        const UINT64 chunks0 = im->statGeoChunks; if (chunks0 < 90) Fail("only %llu lists went through the worker threads before the removal", chunks0);
        ComPtr<ID3D12Device5> d5; if (FAILED(o.N()->core.d12.As(&d5))) { Note("n11: skipped: this Direct3D 12 has no ID3D12Device5::RemoveDevice"); return; }
        const int lines0 = g_lossLines;
        GeoReplay(g.s, objs, [&](size_t k) { if (k == 400) { d5->RemoveDevice(); d5.Reset(); } if (k == 500 || k == 650) c->Flush(); });   // removed while chunks are with the threads; two submits inside the run after it
        c->Flush();
        for (int f = 0; f < 3; ++f) { GeoReplay(g.s, objs); c->DrawIndexed(6, 0, 0); c->Flush(); }
        D3D11_QUERY_DESC ed = { D3D11_QUERY_EVENT, 0 }; ComPtr<ID3D11Query> event; if (SUCCEEDED(d->CreateQuery(&ed, &event)) && event) { c->End(event.Get()); BOOL done = FALSE; for (int i = 0; i < 200 && c->GetData(event.Get(), &done, sizeof done, 0) == S_FALSE; ++i) Sleep(1); }
        const HRESULT reason = d->GetDeviceRemovedReason(); const int lines = g_lossLines - lines0;
        Note("n11: removed inside a run on %u worker threads: GetDeviceRemovedReason 0x%08lx, %d report(s) in the log, %llu lists through the threads before and %llu after", im->geoWorkers, (unsigned long)reason, lines, chunks0, im->statGeoChunks - chunks0);
        if (reason != DXGI_ERROR_DEVICE_REMOVED && reason != DXGI_ERROR_DEVICE_HUNG && reason != DXGI_ERROR_DEVICE_RESET && reason != DXGI_ERROR_DRIVER_INTERNAL_ERROR) Fail("GetDeviceRemovedReason is 0x%08lx after the removal", (unsigned long)reason);
        if (lines != 1) Fail("the loss was reported %d times in the log (once expected)", lines);
        c->ClearState();
    }
    const ULONG left = o.Destroy(); if (left && !g_abandoned) Fail("%lu references were left on the removed Direct3D 12 device after everything was released (lists or allocators of the worker threads?)", left);
    const DWORD threads1 = ThreadCount(); Note("n11: threads in the process: %lu before the device, %lu after its release", threads0, threads1);
    OwnN11 o2; if (!o2.Make()) Fail("N11_Create failed after the removed device was released");
    {
        OwnGeoThreads(o2); GeoKit g(o2.dev, o2.ctx, 128, 128); o2.ctx->RSSetState(g.raster[0].Get()); o2.ctx->OMSetDepthStencilState(g.depth[1].Get(), 0); g.s.rasterNow = 0; g.s.depthNow = 1;
        std::vector<GeoObj> objs; for (int k = 0; k < 200; ++k) { GeoObj o3 = g.Obj(k, 20, 10); o3.depth = 1; objs.push_back(o3); }
        g.Frame(1, 1, 0, 0); GeoReplay(g.s, objs); std::vector<uint32_t> px = ReadPixels(o2.dev, o2.ctx, g.t.tex.Get()); const size_t drawn = GeoDrawnPixels(px);
        if (drawn < px.size() / 4) Fail("the device made after the removed one drew %zu of %zu pixels through worker threads", drawn, px.size());
        o2.ctx->ClearState();
    }
    o2.Destroy();
}

// Twenty devices one after the other, each recording two frames of packets on worker threads. Every second one is
// released by the caller with the lists of a run still waiting for a submit and nothing flushed. Nothing of Direct3D 12
// may outlive a device, and threads and handles may not grow.
static void S23c_DevicesWithWorkerThreadsCreatedAndDestroyed20Times(D dev, C)
{
    if (dev) return;
    struct Sample { DWORD handles, threads; SIZE_T bytes; ULONG left; }; const int count = 20; std::vector<Sample> s((size_t)count); std::vector<uint32_t> first; UINT workers = 0;
    for (int i = 0; i < count; ++i) {
        OwnN11 o; if (!o.Make()) Fail("iteration %d: N11_Create failed", i);
        ID3D12Device* d12 = o.N()->core.d12.Get(); d12->AddRef();
        {
            n11::Context* im = OwnGeoThreads(o); workers = im->geoWorkers; GeoKit g(o.dev, o.ctx, 128, 128); o.ctx->RSSetState(g.raster[0].Get()); o.ctx->OMSetDepthStencilState(g.depth[1].Get(), 0); g.s.rasterNow = 0; g.s.depthNow = 1;
            std::vector<GeoObj> objs; for (int k = 0; k < 400; ++k) { GeoObj o2 = g.Obj(k, 20, 20); o2.depth = 1; o2.blend = g.blend[(k / 50) % 3].Get(); objs.push_back(o2); }
            g.Frame(1, 1, 0, 0); GeoReplay(g.s, objs); o.ctx->Flush(); g.Frame(0.5f, 0.5f, 0.25f, 0.25f); GeoReplay(g.s, objs);
            std::vector<uint32_t> out = ReadPixels(o.dev, o.ctx, g.t.tex.Get()); if (i == 0) first = out; else if (out != first) Fail("iteration %d: the frame differs from the first device's", i);
            if (im->statGeoChunks < 45) Fail("iteration %d: only %llu lists went through the worker threads", i, im->statGeoChunks);
            if (i & 1) { g.Frame(1, 1, 0, 0); GeoReplay(g.s, objs); if (!im->geoOpen) Fail("iteration %d: no list of the last run waits for a submit", i); }   // left waiting: everything is released under it
            else o.ctx->ClearState();
        }
        if (i & 1) { o.ctx->Release(); o.dev->Release(); o.dev = nullptr; o.ctx = nullptr; } else o.Destroy();
        s[i].left = d12->Release(); PumpMessages();
        GetProcessHandleCount(GetCurrentProcess(), &s[i].handles); s[i].threads = ThreadCount(); s[i].bytes = PrivateBytes();
    }
    for (int i = 0; i < count; i += (i == 0 ? 4 : 5)) Note("n11: after device %2d: %lu handles, %lu threads, %.1f MB private, %lu references left on the Direct3D 12 device", i + 1, s[i].handles, s[i].threads, s[i].bytes / 1048576.0, s[i].left);
    Note("n11: %u worker threads a device; after the last device: %lu handles, %lu threads, %.1f MB private", workers, s[count - 1].handles, s[count - 1].threads, s[count - 1].bytes / 1048576.0);
    for (int i = 0; i < count; ++i) if (s[i].left && !g_abandoned) Fail("device %d: %lu references were left on the Direct3D 12 device after everything was released", i + 1, s[i].left);
    const int last = count - 1;
    if (s[last].threads > s[7].threads + 6) Fail("threads grow: %lu after device 8, %lu after device %d (%u worker threads a device)", s[7].threads, s[last].threads, count, workers);
    if (s[last].handles > s[7].handles + 64) Fail("handles grow: %lu after device 8, %lu after device %d", s[7].handles, s[last].handles, count);
}

// =====================================================================================================================
// the list
// =====================================================================================================================
typedef void (*ScenarioFn)(D, C);
// swap: the harness makes each device with a window and a swap chain. alone: n11 only, on devices the scenario makes and
// destroys itself; the harness releases its own n11 device first and passes null (the Direct3D 11 runs return at once).
struct Scenario { const char* name; ScenarioFn fn; bool swap; bool alone; };
#define SC(f) { #f, f, false, false }
#define SW(f) { #f, f, true, false }
#define SA(f) { #f, f, false, true }
static const Scenario kScenarios[] = {
    SC(S01a_ClearRtvCopyToStaging), SC(S01b_ClearDepthSampleSrv), SC(S01c_ClearStencilPartial),
    SC(S02a_DynamicVbDiscard), SC(S02b_DynamicVbRingNoOverwrite), SC(S02c_DynamicVbIbNoOverwriteOnly),
    SC(S03_SharedBufferVbIbCopyRegion),
    SC(S04a_CbDiscardBetweenDrawsNoRebind), SC(S04b_CbSlots0_1_2_12VsPs), SC(S04c_Cb65520Bytes), SC(S04d_CbDefaultUpdateSubresource), SC(S04e_CbUnboundReadsZero),
    SC(S05a_Mrt4FormatsDepth), SC(S05b_BlendStates), SC(S05c_DepthStates), SC(S05d_StencilStates), SC(S05e_RasterCullFrontCcw), SC(S05f_DepthBiasAndClip), SC(S05g_ScissorRects),
    SC(S06a_ReadOnlyDsvWithDepthSrv), SC(S06b_ReadOnlyDsvAfterWritableSameStates), SC(S06c_SrvThenBoundAsRenderTargetReadsZero), SC(S06d_HazardUnbindsPersistently), SC(S06e_ComputeReadsOneMipWritesTheNext),
    SC(S07a_InitDataFullMipChain), SC(S07b_BlockCompressedMipChains), SC(S07c_CubeMap), SC(S07d_ArrayUpdateSubresource), SC(S07e_Texture3DInitData), SC(S07f_DynamicTextureMapDiscard),
    SC(S07g_StagingMapWriteCopyRegion), SC(S07h_StagingReusedBetweenCopies), SC(S07i_CopySubresourceRegionBox), SC(S07j_ResolveMsaa4x), SC(S07k_GenerateMips), SC(S07m_SrgbViews),
    SC(S08a_FilterAndAddressModes), SC(S08b_LodClampAndBias), SC(S08c_ComparisonSampler), SC(S08d_DefaultSamplerAndHighSlots), SC(S08e_ManySamplerCombinations),
    SC(S09a_InstancedIndexed), SC(S09b_DrawInstancedStepRate), SC(S09c_TwoStreamsAppendAligned), SC(S09d_IndexedInstancedPerVertexLayout), SC(S09e_VertexShaderReadsBuffersAndTexture), SC(S09f_DynamicStructuredBufferSrv), SC(S09g_Topologies),
    SC(S10a_ComputeWritesTexturePixelReads), SC(S10b_ComputeWritesRawBuffer), SC(S10c_ComputeChainSrvSamplerFloatTarget), SC(S10d_StructuredBufferUavReadbackAndStagingWrite),
    SC(S11_TessellationHullDomain),
    SC(S12a_EventQueryGetDataFlushes), SC(S12b_OcclusionQueryCounts), SC(S12c_TimestampQueries),
    SC(S13a_StateGettersRoundTrip), SC(S13b_ViewResourceIdentityAndDescs), SC(S13c_NullDescBufferViews), SC(S13d_ClearStateThenDraw), SC(S13e_SameStateDescriptionSamePointer), SC(S13f_DeviceAndContextIdentity), SC(S13g_ReferenceCountsSeenByTheCaller), SC(S13h_ReferenceCountsOfBoundAndReleasedObjects),
    SC(S14_DeferredContext),
    SC(S15a_ViewportDepthRangeZero), SC(S15b_ManySmallDrawsWithStateChanges), SC(S15c_Churn2000Frames), SC(S15d_ReleaseBeforeFlush), SC(S15e_StagingReleasedBeforeFlush),
    SC(S16_SecondThreadCreatesTextures),
    SC(S18a_GeometryShaderPointsToQuads), SC(S18b_Texture1DTargetAndViews), SC(S18c_DeferredContextsStateCarriedOrCleared), SC(S18d_DynamicSrvBufferNoOverwritePartial), SC(S18e_RenderToArraySlicesAndCubeFaces), SC(S18f_MsaaDepthResolveIntoSliceAndSampleLoad), SC(S18g_StencilOpsWithReadOnlyDepthSampled),
    SC(S19a_ClearUnorderedAccessViews), SC(S19b_OutputMergerUnorderedAccessViews), SC(S19c_IndirectDrawsAndDispatch), SC(S19d_AppendConsumeCounterAndCopyStructureCount), SC(S19e_PredicatedDraws), SC(S19f_OcclusionQueryAcrossFlush),
    SC(S19g_SaveClearRestoreStateThroughGetters), SC(S19h_UpdateSubresourceEveryKindWithBoxes), SC(S19i_CopySubresourceRegionEveryKindWithBoxes), SC(S19j_StagingMapReadWriteAndDoNotWait),
    SC(S20a_GeoPacketsMatchCalls), SC(S20b_GeoPacketsSkinnedDynamicNonIndexed), SC(S20c_GeoPacketsInterruptedRuns),
    SC(S21a_GeoWorkersMatchCalls), SC(S21b_GeoWorkersSkinnedDynamicNonIndexed), SC(S21c_GeoWorkersInterruptedRuns), SC(S21d_GeoWorkersOcclusionQueries), SC(S21e_GeoWorkersThousandsOfPackets),
    SW(S17_SwapChainFrames), SW(S17b_SwapChainChurn600Frames), SW(S17c_ResizeBuffers),
    // S22: the layer's open items
    SC(S22a_ConstantBufferSmallerThanTheShaderDeclares), SC(S22b_UpdateSubresourceOnDepthTextures), SC(S22c_PredicatesAcrossFlushAndOnDeferredContexts), SC(S22d_GpuCopiesIntoDynamicBuffers), SC(S22e_ExecuteCommandListOnADeferredContext), SC(S22f_CommandListsNeverExecuted),
    SC(S22k_ViewsStoodIn),
    // S23: draw packets on worker threads together with the above
    SC(S23a_GeoPacketsConstantBuffersSmallerThanTheShaderDeclares), SC(S23d_GeoWorkersQueriesAndPredicatesAcrossSubmits),
    SW(S22j_SwapChainResizeTargetAndFullscreen),
    SA(S22g_PipelinesMadeAheadFromTheCacheFile), SA(S22i_DeviceCreatedAndDestroyed40Times), SA(S23c_DevicesWithWorkerThreadsCreatedAndDestroyed20Times), SA(S22h_DeviceRemoved), SA(S23b_DeviceRemovedWhileWorkerThreadsRecord),
};
static const int kCount = (int)(sizeof kScenarios / sizeof kScenarios[0]);

// =====================================================================================================================
// harness
// =====================================================================================================================
static bool g_debug = false, g_self = true;
static void N11Log(const char* line) { if (strstr(line, "device lost, noticed")) ++g_lossLines; std::lock_guard<std::mutex> hold(g_noteLock); if (g_logTarget) g_logTarget->notes.push_back(std::string("n11: ") + line); else { std::lock_guard<std::mutex> p(g_printLock); printf("  n11: %s\n", line); fflush(stdout); } }

// ---- crash capture (no C++ objects in the functions that use __try) ----
static thread_local char t_crash[4096];
static int CrashFilter(EXCEPTION_POINTERS* ep)
{
    char* o = t_crash; size_t left = sizeof t_crash; int n;
    const EXCEPTION_RECORD* r = ep->ExceptionRecord;
    n = snprintf(o, left, "exception 0x%08lx at %p", r->ExceptionCode, r->ExceptionAddress); o += n; left -= n;
    if (r->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && r->NumberParameters >= 2) { n = snprintf(o, left, " (%s address 0x%llx)", r->ExceptionInformation[0] == 1 ? "writing" : r->ExceptionInformation[0] == 8 ? "executing" : "reading", (unsigned long long)r->ExceptionInformation[1]); o += n; left -= n; }
    CONTEXT c = *ep->ContextRecord; STACKFRAME64 f = {}; f.AddrPC.Offset = c.Rip; f.AddrPC.Mode = AddrModeFlat; f.AddrFrame.Offset = c.Rbp; f.AddrFrame.Mode = AddrModeFlat; f.AddrStack.Offset = c.Rsp; f.AddrStack.Mode = AddrModeFlat;
    HANDLE proc = GetCurrentProcess();
    for (int i = 0; i < 10 && left > 300; ++i) {
        if (!StackWalk64(IMAGE_FILE_MACHINE_AMD64, proc, GetCurrentThread(), &f, &c, nullptr, SymFunctionTableAccess64, SymGetModuleBase64, nullptr) || !f.AddrPC.Offset) break;
        char sb[sizeof(SYMBOL_INFO) + 256] = {}; SYMBOL_INFO* s = (SYMBOL_INFO*)sb; s->SizeOfStruct = sizeof(SYMBOL_INFO); s->MaxNameLen = 255; DWORD64 disp = 0; IMAGEHLP_LINE64 line = {}; line.SizeOfStruct = sizeof line; DWORD ld = 0;
        IMAGEHLP_MODULE64 mod = {}; mod.SizeOfStruct = sizeof mod; const char* mn = SymGetModuleInfo64(proc, f.AddrPC.Offset, &mod) ? mod.ModuleName : "?";
        bool hasSym = SymFromAddr(proc, f.AddrPC.Offset, &disp, s) != 0, hasLine = SymGetLineFromAddr64(proc, f.AddrPC.Offset, &ld, &line) != 0;
        const char* file = hasLine ? line.FileName : ""; const char* slash = strrchr(file, '\\'); if (slash) file = slash + 1;
        n = snprintf(o, left, "\n        #%d %s!%.120s+0x%llx%s%s%s", i, mn, hasSym ? s->Name : "?", (unsigned long long)disp, hasLine ? " (" : "", file, hasLine ? "" : "");
        o += n; left -= n; if (hasLine) { n = snprintf(o, left, ":%lu)", line.LineNumber); o += n; left -= n; }
    }
    return EXCEPTION_EXECUTE_HANDLER;
}
static void RunCpp(ScenarioFn fn, D dev, C ctx) { try { fn(dev, ctx); } catch (const TestFail&) {} catch (const std::exception& e) { if (t_out) { t_out->error = std::string("C++ exception: ") + e.what(); t_out->failed = true; } } }
static bool RunGuarded(ScenarioFn fn, D dev, C ctx) { __try { RunCpp(fn, dev, ctx); return true; } __except (CrashFilter(GetExceptionInformation())) { return false; } }
static void Cleanup(D, C ctx) { if (!ctx) return; ctx->ClearState(); ctx->Flush(); }

// ---- devices ----
static LRESULT CALLBACK WndProc(HWND h, UINT m, WPARAM w, LPARAM l) { return DefWindowProcA(h, m, w, l); }
static HWND MakeWindow(const char* title, int x)
{
    static bool reg = false; if (!reg) { WNDCLASSA wc = {}; wc.lpfnWndProc = WndProc; wc.hInstance = GetModuleHandleA(nullptr); wc.lpszClassName = "n11test"; RegisterClassA(&wc); reg = true; }
    RECT r = { 0, 0, 320, 240 }; AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
    HWND h = CreateWindowA("n11test", title, WS_OVERLAPPEDWINDOW, x, 60, r.right - r.left, r.bottom - r.top, nullptr, nullptr, GetModuleHandleA(nullptr), nullptr); ShowWindow(h, SW_SHOWNOACTIVATE); return h;
}
static DXGI_SWAP_CHAIN_DESC GameSwapDesc(HWND h)
{   // what the game asks for (docs\port\renderer_layer.md): 2 buffers, RGBA8, usage 0x430, DISCARD, ALLOW_MODE_SWITCH, windowed
    DXGI_SWAP_CHAIN_DESC d = {}; d.BufferDesc.Width = 320; d.BufferDesc.Height = 240; d.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM; d.BufferDesc.RefreshRate.Numerator = 60; d.BufferDesc.RefreshRate.Denominator = 1; d.SampleDesc.Count = 1;
    d.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT | DXGI_USAGE_SHADER_INPUT | DXGI_USAGE_UNORDERED_ACCESS; d.BufferCount = 2; d.OutputWindow = h; d.Windowed = TRUE; d.SwapEffect = DXGI_SWAP_EFFECT_DISCARD; d.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH; return d;
}
// N11_TEST_ADAPTER=<part of an adapter's name>: both devices on that adapter instead of adapter 0.
static IDXGIAdapter* TestAdapter()
{
    static ComPtr<IDXGIAdapter1> found; static bool looked = false; if (looked) return found.Get(); looked = true;
    char want[64] = ""; if (!GetEnvironmentVariableA("N11_TEST_ADAPTER", want, sizeof want) || !want[0]) return nullptr;
    ComPtr<IDXGIFactory1> f; CreateDXGIFactory1(IID_PPV_ARGS(&f));
    for (UINT i = 0; f && !found && f->EnumAdapters1(i, &found) == S_OK; ++i) {
        DXGI_ADAPTER_DESC1 d = {}; found->GetDesc1(&d); char name[128] = ""; WideCharToMultiByte(CP_ACP, 0, d.Description, -1, name, sizeof name, nullptr, nullptr);
        bool match = false; for (const char* s = name; *s && !match; ++s) match = _strnicmp(s, want, strlen(want)) == 0; if (!match) found.Reset();
    }
    if (!found) printf("N11_TEST_ADAPTER=%s: no such adapter; adapter 0 is used\n", want);
    return found.Get();
}
struct Dev { D dev = nullptr; C ctx = nullptr; IDXGISwapChain* swap = nullptr; bool n11 = false; };
static bool MakeReal(Dev& o, HWND swapWindow)
{
    D3D_FEATURE_LEVEL want = D3D_FEATURE_LEVEL_11_0, got; HRESULT hr = E_FAIL; DXGI_SWAP_CHAIN_DESC sd; if (swapWindow) sd = GameSwapDesc(swapWindow);
    for (int attempt = g_debug ? 0 : 1; attempt < 2 && FAILED(hr); ++attempt) {
        UINT flags = attempt == 0 ? D3D11_CREATE_DEVICE_DEBUG : 0; IDXGIAdapter* ad = TestAdapter(); const D3D_DRIVER_TYPE type = ad ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;
        hr = swapWindow ? D3D11CreateDeviceAndSwapChain(ad, type, nullptr, flags, &want, 1, D3D11_SDK_VERSION, &sd, &o.swap, &o.dev, &got, &o.ctx)
                        : D3D11CreateDevice(ad, type, nullptr, flags, &want, 1, D3D11_SDK_VERSION, &o.dev, &got, &o.ctx);
    }
    if (FAILED(hr)) { printf("Direct3D 11 hardware device: 0x%08lx\n", (unsigned long)hr); return false; }
    o.n11 = false; return true;
}
static bool MakeN11(Dev& o, HWND swapWindow)
{
    D3D_FEATURE_LEVEL got; DXGI_SWAP_CHAIN_DESC sd; if (swapWindow) sd = GameSwapDesc(swapWindow);
    HRESULT hr = N11_Create(TestAdapter(), 0, swapWindow ? &sd : nullptr, swapWindow ? &o.swap : nullptr, &o.dev, &got, &o.ctx);
    if (FAILED(hr) || !o.dev || !o.ctx) { std::lock_guard<std::mutex> p(g_printLock); printf("N11_Create: 0x%08lx\n", (unsigned long)hr); return false; }
    static bool said = false; if (g_debug && !said) { said = true; char path[MAX_PATH] = "(not loaded)"; HMODULE m = GetModuleHandleA("D3D12Core.dll"); if (m) GetModuleFileNameA(m, path, MAX_PATH); std::lock_guard<std::mutex> p(g_printLock); printf("  D3D12Core in use: %s\n", path); }
    o.n11 = true; return true;
}
static void ReleaseReal(Dev& d) { if (d.swap) d.swap->Release(); if (d.ctx) { d.ctx->ClearState(); d.ctx->Flush(); d.ctx->Release(); } if (d.dev) d.dev->Release(); d = Dev(); }
static void DrainD3D12(Dev& d, RunOut& out)
{
    if (!g_debug || !d.dev) return; n11::DeviceCom* n = static_cast<n11::DeviceCom*>(d.dev); ComPtr<ID3D12InfoQueue> q; if (FAILED(n->core.d12.As(&q))) return;
    UINT64 count = q->GetNumStoredMessages(); int shown = 0, total = 0; std::vector<std::string> seen;
    for (UINT64 i = 0; i < count; ++i) {
        SIZE_T len = 0; q->GetMessage(i, nullptr, &len); if (!len) continue; std::vector<char> mem(len); D3D12_MESSAGE* m = (D3D12_MESSAGE*)mem.data(); if (FAILED(q->GetMessage(i, m, &len))) continue;
        if (m->Severity > D3D12_MESSAGE_SEVERITY_WARNING) continue; ++total;
        std::string text = Fmt("d3d12 %s #%d: %.600s", m->Severity == D3D12_MESSAGE_SEVERITY_WARNING ? "warning" : "ERROR", (int)m->ID, m->pDescription); std::string key = Fmt("%d", (int)m->ID);
        if (std::find(seen.begin(), seen.end(), key) != seen.end()) continue; seen.push_back(key); if (shown++ < 8) out.notes.push_back(text);
    }
    if (total) out.notes.push_back(Fmt("d3d12: %d debug-layer messages in this scenario (%zu distinct ids, first of each shown)", total, seen.size()));
    q->ClearStoredMessages();
}
static void DrainD3D11(Dev& d, RunOut& out)
{
    if (!g_debug || !d.dev) return; ComPtr<ID3D11InfoQueue> q; if (FAILED(d.dev->QueryInterface(IID_PPV_ARGS(&q)))) return;
    UINT64 count = q->GetNumStoredMessages(); int shown = 0;
    for (UINT64 i = 0; i < count; ++i) {
        SIZE_T len = 0; q->GetMessage(i, nullptr, &len); if (!len) continue; std::vector<char> mem(len); D3D11_MESSAGE* m = (D3D11_MESSAGE*)mem.data(); if (FAILED(q->GetMessage(i, m, &len))) continue;
        if (m->Severity > D3D11_MESSAGE_SEVERITY_WARNING) continue; if (shown++ < 6) out.notes.push_back(Fmt("d3d11 %s #%d: %.400s", m->Severity == D3D11_MESSAGE_SEVERITY_WARNING ? "warning" : "ERROR", (int)m->ID, m->pDescription));
    }
    q->ClearStoredMessages();
}

enum Status { kPending, kPass, kFail, kCrash, kHang, kTestBug };
struct Result { RunOut real, real2, n11; Status status = kPending; std::string detail; };
static Result g_res[sizeof kScenarios / sizeof kScenarios[0]];
static std::atomic<int> g_next{ 0 }, g_gen{ 0 }, g_cur{ -1 }; static std::atomic<ULONGLONG> g_started{ 0 }; static std::atomic<bool> g_finished{ false }; static std::atomic<const char*> g_phase{ "" };
static std::vector<int> g_order;

static void PrintResult(int i)
{
    const Result& r = g_res[i]; static const char* names[] = { "?    ", "PASS ", "FAIL ", "CRASH", "HANG ", "TEST?" };
    std::lock_guard<std::mutex> p(g_printLock);
    printf("%s %s%s%s\n", names[r.status], kScenarios[i].name, r.detail.empty() ? "" : "\n      ", r.detail.c_str());
    for (auto& n : r.real.notes) printf("  [d3d11] %s\n", n.c_str());
    for (auto& n : r.n11.notes) printf("  %s\n", n.c_str());
    fflush(stdout);
}
static void RunPhase(const Scenario& s, Dev& d, RunOut& out, const char* phase)
{
    g_phase = phase; g_started = GetTickCount64(); t_out = &out; t_swap = d.swap; t_crash[0] = 0;
    if (d.n11) { std::lock_guard<std::mutex> hold(g_noteLock); g_logTarget = &out; }
    out.ran = true;
    if (!RunGuarded(Cleanup, d.dev, d.ctx) || !RunGuarded(s.fn, d.dev, d.ctx)) { out.crashed = true; out.error = t_crash; }
    else if (!RunGuarded(Cleanup, d.dev, d.ctx)) { out.crashed = true; out.error = std::string("in ClearState + Flush after the scenario: ") + t_crash; }
    if (d.n11) { std::lock_guard<std::mutex> hold(g_noteLock); g_logTarget = nullptr; }
    t_out = nullptr; t_swap = nullptr;
}
static DWORD WINAPI Runner(void* param)
{
    const int gen = (int)(INT_PTR)param; Dev real, real2, n; g_started = GetTickCount64(); g_phase = "creating devices";
    if (!MakeReal(real, nullptr) || (g_self && !MakeReal(real2, nullptr))) { g_finished = true; return 1; }
    for (;;) {
        if (g_gen != gen) return 0;
        int at = g_next++; if (at >= (int)g_order.size()) break; int i = g_order[at]; g_cur = i; const Scenario& s = kScenarios[i]; Result& r = g_res[i];
        if (s.swap) {   // its own devices, each with a window and a swap chain
            Dev a, b, c; HWND wa = MakeWindow("native_test: Direct3D 11", 60), wb = g_self ? MakeWindow("native_test: Direct3D 11 (second run)", 420) : nullptr, wc = MakeWindow("native_test: n11", 780);
            if (MakeReal(a, wa)) { RunPhase(s, a, r.real, "d3d11"); DrainD3D11(a, r.real); ReleaseReal(a); }
            if (wb && MakeReal(b, wb)) { RunPhase(s, b, r.real2, "d3d11 (second run)"); ReleaseReal(b); }
            if (g_gen != gen) return 0;
            g_phase = "n11 (creating the device and swap chain)"; g_started = GetTickCount64();
            { std::lock_guard<std::mutex> hold(g_noteLock); g_logTarget = &r.n11; }
            bool made = MakeN11(c, wc); { std::lock_guard<std::mutex> hold(g_noteLock); g_logTarget = nullptr; }
            if (made) { RunPhase(s, c, r.n11, "n11"); if (!r.n11.crashed) DrainD3D12(c, r.n11); } else { r.n11.ran = true; r.n11.failed = true; r.n11.error = "N11_Create with a swap chain failed"; }
            DestroyWindow(wa); if (wb) DestroyWindow(wb);
            if (made && !r.n11.crashed) { ReleaseReal(c); DestroyWindow(wc); } else if (made) g_abandoned = true;   // (after a crash the device may hold locks: it and its window stay)
        } else if (s.alone) {
            RunPhase(s, real, r.real, "d3d11"); if (g_self) RunPhase(s, real2, r.real2, "d3d11 (second run)");
            if (g_gen != gen) return 0;
            if (n.dev) ReleaseReal(n);
            Dev none; none.n11 = true; RunPhase(s, none, r.n11, "n11");
        } else {
            RunPhase(s, real, r.real, "d3d11"); DrainD3D11(real, r.real);
            if (g_self) RunPhase(s, real2, r.real2, "d3d11 (second run)");
            if (g_gen != gen) return 0;
            if (!n.dev) { g_phase = "n11 (creating the device)"; g_started = GetTickCount64(); if (!MakeN11(n, nullptr)) { r.n11.ran = true; r.n11.failed = true; r.n11.error = "N11_Create failed"; } }
            if (n.dev) {
                RunPhase(s, n, r.n11, "n11");
                if (g_gen != gen) return 0;
                if (!r.n11.crashed) { DrainD3D12(n, r.n11); HRESULT removed = n.dev->GetDeviceRemovedReason(); if (removed != S_OK) { r.n11.notes.push_back(Fmt("the Direct3D 12 device was REMOVED during this scenario: 0x%08lx (a new n11 device is made for the next one)", (unsigned long)removed)); ReleaseReal(n); } }
                else { n = Dev(); g_abandoned = true; }   // after a crash the old device may hold locks: the next scenario gets a new one
            }
        }
        if (g_gen != gen) return 0;
        // verdict
        if (r.real.crashed || r.real.failed) { r.status = kTestBug; r.detail = "the scenario does not run on Direct3D 11 itself: " + r.real.error; }
        else if (r.n11.crashed) { r.status = kCrash; r.detail = r.n11.error; }
        else if (r.n11.failed) { r.status = kFail; r.detail = "n11: " + r.n11.error; }
        else { std::string diff = Compare(r.real, r.n11, "d3d11", "n11"); r.status = diff.empty() ? kPass : kFail; r.detail = diff; }
        if (g_self && r.status != kTestBug) {
            if (r.real2.crashed || r.real2.failed) r.detail += (r.detail.empty() ? "" : "\n      ") + std::string("NOTE: the second Direct3D 11 run failed: ") + r.real2.error;
            else { std::string self = Compare(r.real, r.real2, "d3d11", "d3d11#2"); if (!self.empty()) { r.detail = "NOT STABLE on Direct3D 11 itself (two runs differ): " + self + (r.detail.empty() ? "" : "\n      and against n11: " + r.detail); r.status = kTestBug; } }
        }
        PrintResult(i);
    }
    g_finished = true; return 0;
}

// Programs that draw over games (RivaTuner Statistics Server, which comes with MSI Afterburner, is one) get their DLL into
// every process with a window by a global Windows hook. RivaTuner's makes a Direct3D 11 device on top of the first Direct3D 12
// device that presents (d3d11on12.dll) and never lets go of it: 36 references stay on that device, Direct3D 12 hands the same
// device out again, and the five scenarios that ask for "nothing of the device is left" (S22g, S22h, S22i, S23b, S23c) fail
// whatever the layer does. This process asks Windows to keep such hooks out of it; nothing else on the machine is touched.
static bool KeepHooksOut()
{
    PROCESS_MITIGATION_EXTENSION_POINT_DISABLE_POLICY p = {}; p.DisableExtensionPoints = 1;
    return SetProcessMitigationPolicy(ProcessExtensionPointDisablePolicy, &p, sizeof p) != FALSE;
}

int main(int argc, char** argv)
{
    setvbuf(stdout, nullptr, _IONBF, 0);
    std::vector<std::string> filters; bool list = false, overlays = false;
    for (int i = 1; i < argc; ++i) { std::string a = argv[i]; if (a == "--noself") g_self = false; else if (a == "--list") list = true; else if (a == "--overlays") overlays = true; else filters.push_back(a); }
    if (!overlays && !KeepHooksOut()) printf("other programs' hooks could not be kept out (error %lu)\n", GetLastError());
    for (int i = 0; i < kCount; ++i) { bool take = filters.empty(); for (auto& f : filters) if (strstr(kScenarios[i].name, f.c_str())) take = true; if (take) g_order.push_back(i); }
    if (list) { for (int i : g_order) printf("%s\n", kScenarios[i].name); return 0; }
    char env[8] = {}; g_debug = GetEnvironmentVariableA("N11_DEBUG", env, sizeof env) > 0 && env[0] == '1';
    SymSetOptions(SYMOPT_LOAD_LINES | SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS); SymInitialize(GetCurrentProcess(), nullptr, TRUE);
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
    if (g_debug) {
        ComPtr<ID3D12Debug> dbg; HRESULT hr = D3D12GetDebugInterface(IID_PPV_ARGS(&dbg));
        if (SUCCEEDED(hr)) { dbg->EnableDebugLayer(); printf("Direct3D 12 debug layer on\n"); } else printf("Direct3D 12 debug layer not available (0x%08lx): the Windows optional feature \"Graphics Tools\" is needed\n", (unsigned long)hr);
    }
    N11_SetLog(N11Log);
    {
        ComPtr<IDXGIFactory1> f; ComPtr<IDXGIAdapter> a = TestAdapter(); const bool named = a != nullptr; char asked[64] = "";
        if (!named && GetEnvironmentVariableA("N11_TEST_ADAPTER", asked, sizeof asked) && asked[0]) return 2;   // (TestAdapter said that there is none by that name: a run meant for one adapter does not quietly use another)
        if (a || (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&f))) && SUCCEEDED(f->EnumAdapters(0, &a)))) { DXGI_ADAPTER_DESC d; a->GetDesc(&d); printf("%s: %ls\n", named ? "adapter (N11_TEST_ADAPTER)" : "adapter 0", d.Description); }
        char e[16] = {}; if (GetEnvironmentVariableA("F4RHI_GEO_WORKERS", e, sizeof e)) printf("F4RHI_GEO_WORKERS=%s\n", e);
    }
    printf("%d scenarios; each runs on Direct3D 11%s and on n11\n\n", (int)g_order.size(), g_self ? " (twice, to check the scenario against itself)" : "");
    const ULONGLONG limit = 240000; int gen = 0; HANDLE th = CreateThread(nullptr, 16 << 20, Runner, (void*)(INT_PTR)gen, 0, nullptr);
    while (!g_finished) {
        if (WaitForSingleObject(th, 250) == WAIT_OBJECT_0) { if (g_finished) break; }
        if (!g_finished && GetTickCount64() - g_started > limit) {
            int i = g_cur; if (i >= 0 && g_res[i].status == kPending) { g_res[i].status = kHang; g_res[i].detail = Fmt("no progress for %llu s while running on %s; the thread is abandoned and the rest continue on a new n11 device", limit / 1000, g_phase.load()); PrintResult(i); }
            { std::lock_guard<std::mutex> hold(g_noteLock); g_logTarget = nullptr; }
            gen = ++g_gen; g_abandoned = true; g_started = GetTickCount64(); th = CreateThread(nullptr, 16 << 20, Runner, (void*)(INT_PTR)gen, 0, nullptr);
        }
    }
    for (const wchar_t* m : { L"RTSSHooks64.dll", L"d3d11on12.dll" }) if (GetModuleHandleW(m)) printf("note: %ls is in this process: another program's overlay, which keeps references on the devices\n", m);
    int counts[6] = {}; for (int i : g_order) ++counts[g_res[i].status];
    printf("\nsummary: %d PASS, %d FAIL, %d CRASH, %d HANG, %d TEST? (scenario invalid or unstable on Direct3D 11), %d not run; %d scenarios\n", counts[kPass], counts[kFail], counts[kCrash], counts[kHang], counts[kTestBug], counts[kPending], (int)g_order.size());
    for (int i : g_order) if (g_res[i].status != kPass) { static const char* names[] = { "not run", "PASS", "FAIL", "CRASH", "HANG", "TEST?" }; printf("  %-6s %s\n", names[g_res[i].status], kScenarios[i].name); }
    fflush(stdout);
    TerminateProcess(GetCurrentProcess(), (UINT)(counts[kFail] + counts[kCrash] + counts[kHang] + counts[kTestBug]));   // n11 objects and abandoned threads are not torn down
    return 0;
}
