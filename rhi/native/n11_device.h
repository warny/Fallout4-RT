// Native mode: the device (object creation) and the swap chain. See n11_core.h.
#pragma once
#include "n11_draw.h"

namespace n11 {

// =====================================================================================================================
// shared services
// =====================================================================================================================
inline HRESULT Device::MakeGraphicsRoot(bool withExtras, bool withCut, bool withObjects)
{
    HRESULT hr;
    {
        D3D12_DESCRIPTOR_RANGE r[16] = {}; D3D12_ROOT_PARAMETER p[kRootGraphicsParams + kRootExtraCount + 3] = {};
        static const D3D12_SHADER_VISIBILITY vis[5] = { D3D12_SHADER_VISIBILITY_VERTEX, D3D12_SHADER_VISIBILITY_PIXEL, D3D12_SHADER_VISIBILITY_HULL, D3D12_SHADER_VISIBILITY_DOMAIN, D3D12_SHADER_VISIBILITY_GEOMETRY };
        static const D3D12_DESCRIPTOR_RANGE_TYPE types[3] = { D3D12_DESCRIPTOR_RANGE_TYPE_CBV, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER }; static const UINT counts[3] = { kCbSlots, kSrvSlots, kSamplerSlots };
        for (int i = 0; i < 15; ++i) { r[i].RangeType = types[i % 3]; r[i].NumDescriptors = counts[i % 3]; p[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[i].DescriptorTable.NumDescriptorRanges = 1; p[i].DescriptorTable.pDescriptorRanges = &r[i]; p[i].ShaderVisibility = vis[i / 3]; }
        for (UINT st = 0; st < 2; ++st) {
            r[st * 3].BaseShaderRegister = kTableCbFirst; r[st * 3].NumDescriptors = kTableCbCount;
            for (UINT reg = 0; reg < kCbSlots; ++reg) if (kRootCbMask >> reg & 1) { D3D12_ROOT_PARAMETER& x = p[kRootCbBase + st * kRootCbPerStage + RootCbSlot(reg)]; x.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; x.Descriptor.ShaderRegister = reg; x.ShaderVisibility = vis[st]; }
        }
        r[15].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV; r[15].NumDescriptors = kUavSlots; p[kRootOmUav].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; p[kRootOmUav].DescriptorTable.NumDescriptorRanges = 1; p[kRootOmUav].DescriptorTable.pDescriptorRanges = &r[15]; p[kRootOmUav].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
        static_assert(15 + 2 * 2 * kRootCbPerStage + 1 + 2 * (kRootExtraCount + 2) + 1 <= 64, "a root signature has at most 64 words (a table: 1, a root descriptor: 2)");
        // space 1, pixel stage: what replacement shaders with ShaderTable::kFlagExtra declare beyond the game's registers
        if (withExtras) for (UINT i = 0; i < kRootExtraCount; ++i) { D3D12_ROOT_PARAMETER& x = p[kRootExtra + i]; x.ParameterType = i == 2 ? D3D12_ROOT_PARAMETER_TYPE_CBV : D3D12_ROOT_PARAMETER_TYPE_SRV; x.Descriptor.ShaderRegister = i == 2 ? 0 : i; x.Descriptor.RegisterSpace = 1; x.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL; }
        withCut = withCut && withExtras; if (withCut) { D3D12_ROOT_PARAMETER& x = p[kRootCut]; x.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV; x.Descriptor.ShaderRegister = 1; x.Descriptor.RegisterSpace = 1; x.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL; p[kRootTint] = x; p[kRootTint].Descriptor.ShaderRegister = 2; }
        withObjects = withObjects && withCut; if (withObjects) { D3D12_ROOT_PARAMETER& x = p[kRootObj]; x.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS; x.Constants.ShaderRegister = 3; x.Constants.RegisterSpace = 1; x.Constants.Num32BitValues = 1; x.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL; }
        D3D12_ROOT_SIGNATURE_DESC d = {}; d.NumParameters = kRootGraphicsParams + (withExtras ? kRootExtraCount : 0) + (withCut ? 2 : 0) + (withObjects ? 1 : 0); d.pParameters = p; d.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
        ComPtr<ID3DBlob> blob, err;
        if (FAILED(hr = D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) return hr;
        if (FAILED(hr = d12->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(rootGraphics.ReleaseAndGetAddressOf())))) return hr;
    }
    extras = withExtras; cut = withCut; objects = withObjects; return S_OK;
}
// The space-1 parameters: the addresses N11_SetExtra gave. Without a scene the constants are zeros whatever was given,
// so that no shader traces (their flags word reads 0): a ray query against no acceleration structure misses on one
// adapter and loses the device on another (rhi\fwd\test). No buffer given: zeros.
inline void Device::Extras(D3D12_GPU_VIRTUAL_ADDRESS out[3]) const
{
    for (UINT i = 0; i < 3; ++i) out[i] = extra[i].load(std::memory_order_relaxed);
    if (!out[1]) out[1] = zeros.gpu; if (!out[2] || !out[0]) out[2] = zeros.gpu;
}
inline void Device::SetExtras(ID3D12GraphicsCommandList* list, const D3D12_GPU_VIRTUAL_ADDRESS a[3]) const
{
    list->SetGraphicsRootShaderResourceView(kRootExtra, a[0]); list->SetGraphicsRootShaderResourceView(kRootExtra + 1, a[1]); list->SetGraphicsRootConstantBufferView(kRootExtra + 2, a[2]);
}
inline HRESULT Device::Init(IDXGIAdapter* adapter)
{
    HRESULT hr;
    if (FAILED(hr = D3D12CreateDevice(adapter, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&d12)))) return hr;
    D3D12_COMMAND_QUEUE_DESC q = {}; q.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(hr = d12->CreateCommandQueue(&q, IID_PPV_ARGS(&queue)))) return hr;
    if (FAILED(hr = d12->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)))) return hr;
    { char e[8]; if (f4opt::Env("F4RHI_SUBMITTHREAD", e, sizeof e) && e[0] == '1') Log("native: command lists go to the queue on a thread of their own (F4RHI_SUBMITTHREAD): %s", subq::Enable() ? "on" : "not started"); }
    fenceEvent = CreateEventA(nullptr, FALSE, FALSE, nullptr);
    if (FAILED(hr = srvPool.Init(d12.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1 << 18))) return hr;
    if (FAILED(hr = rtvPool.Init(d12.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1 << 13))) return hr;
    if (FAILED(hr = dsvPool.Init(d12.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1 << 12))) return hr;
    if (FAILED(hr = samplerPool.Init(d12.Get(), D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2048))) return hr;
    if (FAILED(hr = visible.Init(d12.Get()))) return hr;
    upload.device = d12.Get(); placed.device = d12.Get(); pool.device = d12.Get(); pool.upload = &upload;
    if (pool.On()) {   // F4RHI_PLACED=2 (n11_pool.h): the pool's worker, and upload pages made outside the lock and ahead
        if (pool.uploadAhead) { upload.poke = [](void* p) { static_cast<HeapPool*>(p)->Poke(); }; upload.pokeArg = &pool; upload.outside = true; upload.wantBig = 1; upload.wantPage = true; upload.trimAt = GetTickCount64(); if (HeapPool::CommitLeft() >= pool.commitFloor) upload.Ahead(true); }   // (what is kept ahead from the start is made here, not by the worker a moment later)
        pool.Start();
    }
    {
        D3D12_DESCRIPTOR_HEAP_DESC h = {}; h.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER; h.NumDescriptors = 2048; h.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
        if (FAILED(hr = d12->CreateDescriptorHeap(&h, IID_PPV_ARGS(&samplerHeap)))) return hr;
        samplerCpu = samplerHeap->GetCPUDescriptorHandleForHeapStart().ptr; samplerGpu = samplerHeap->GetGPUDescriptorHandleForHeapStart().ptr; samplerStep = d12->GetDescriptorHandleIncrementSize(h.Type);
    }
    // root signatures. Graphics: per stage (vertex, pixel, hull, domain, geometry) three tables: constant buffers b0-b13,
    // resources t0-t63, samplers s0-s15 (parameters 0-14); then, for the vertex and the pixel stage, the constant buffers
    // the game changes before nearly every draw as root descriptors (parameters 15-30: kRootCbMask; those two stages'
    // tables hold only b3-b8); then one table for the pixel shader's unordered-access views u0-u7 (parameter 31,
    // kRootOmUav). 15 + 2 * 16 + 1 = 48 of the 64 words a root signature may have. Compute: constant buffers, resources,
    // unordered-access views u0-u7, samplers.
    if (FAILED(hr = MakeGraphicsRoot(false))) return hr;
    {
        D3D12_ROOT_SIGNATURE_DESC d = {}; ComPtr<ID3DBlob> blob, err;
        D3D12_DESCRIPTOR_RANGE c[4] = {}; D3D12_ROOT_PARAMETER cp[4] = {};
        static const D3D12_DESCRIPTOR_RANGE_TYPE ct[4] = { D3D12_DESCRIPTOR_RANGE_TYPE_CBV, D3D12_DESCRIPTOR_RANGE_TYPE_SRV, D3D12_DESCRIPTOR_RANGE_TYPE_UAV, D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER }; static const UINT cc[4] = { kCbSlots, kSrvSlots, kUavSlots, kSamplerSlots };
        for (int i = 0; i < 4; ++i) { c[i].RangeType = ct[i]; c[i].NumDescriptors = cc[i]; cp[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE; cp[i].DescriptorTable.NumDescriptorRanges = 1; cp[i].DescriptorTable.pDescriptorRanges = &c[i]; }
        d.NumParameters = 4; d.pParameters = cp; d.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE; blob.Reset();
        if (FAILED(hr = D3D12SerializeRootSignature(&d, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err))) return hr;
        if (FAILED(hr = d12->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rootCompute)))) return hr;
    }
    // what an unbound slot reads: nothing (a null view of the kind the shader declares), zeros for a constant buffer
    for (UINT dim = D3D12_SRV_DIMENSION_BUFFER; dim <= D3D12_SRV_DIMENSION_TEXTURECUBEARRAY; ++dim) {
        D3D12_SHADER_RESOURCE_VIEW_DESC v = {}; v.ViewDimension = (D3D12_SRV_DIMENSION)dim; v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        v.Format = dim == D3D12_SRV_DIMENSION_BUFFER ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R8G8B8A8_UNORM;
        if (dim == D3D12_SRV_DIMENSION_BUFFER) v.Buffer.NumElements = 1;
        nullSrv[dim] = srvPool.Alloc(); d12->CreateShaderResourceView(nullptr, &v, nullSrv[dim]);
    }
    nullSrv[0] = nullSrv[D3D12_SRV_DIMENSION_TEXTURE2D]; nullSrv[11] = nullSrv[D3D12_SRV_DIMENSION_TEXTURE2D];
    { D3D12_UNORDERED_ACCESS_VIEW_DESC v = {}; v.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D; v.Format = DXGI_FORMAT_R8G8B8A8_UNORM; nullUav = srvPool.Alloc(); d12->CreateUnorderedAccessView(nullptr, nullptr, &v, nullUav); }
    { D3D12_RENDER_TARGET_VIEW_DESC v = {}; v.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D; v.Format = DXGI_FORMAT_R8G8B8A8_UNORM; nullRtv = rtvPool.Alloc(); d12->CreateRenderTargetView(nullptr, &v, nullRtv); }
    zeros = upload.Alloc(65536); if (!zeros) return E_OUTOFMEMORY; memset(zeros.cpu, 0, 65536);
    tune = upload.Alloc(65536); if (!tune) return E_OUTOFMEMORY; memset(tune.cpu, 0, 65536);
    return S_OK;
}
inline ID3D12GraphicsCommandList* Device::InitList()
{
    if (initOpen) return initList.Get();
    if (initAllocator) Bury(initAllocator.Get());
    initAllocator.Reset();
    if (!initSpares.empty() && initSpares.front().fence <= fence->GetCompletedValue()) { initAllocator = std::move(initSpares.front().allocator); initSpares.pop_front(); if (FAILED(initAllocator->Reset())) initAllocator.Reset(); }
    if (!initAllocator && FAILED(d12->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&initAllocator)))) return nullptr;
    if (initList) initLists.Give(initList); initList = initLists.Take();   // (one still on its way to the queue is left alone)
    if (initList) initList->Reset(initAllocator.Get(), nullptr);
    else if (FAILED(d12->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, initAllocator.Get(), nullptr, IID_PPV_ARGS(&initList)))) return nullptr;
    initOpen = true; return initList.Get();
}
inline void Device::SubmitInit()
{
    hitch::Guard<std::mutex> hold(initLock, hitch::kLockInit);
    if (!initOpen) return;
    hitch::Scope hs(hitch::kSubmit);
    CheckAlive(this, "before the upload list runs"); { HRESULT closed = initList->Close(); if (FAILED(closed)) Log("native: the upload list did not close: 0x%08lx", closed); } ID3D12CommandList* l[1] = { initList.Get() }; subq::Execute(queue.Get(), 1, l); CheckAlive(this, "after the upload list ran");
    UINT64 value = ++fenceValue; subq::Signal(queue.Get(), fence.Get(), value);
    for (auto& c : initChunks) upload.Retire(c, value); initChunks.clear();
    if (pool.level == 2 && initSpares.size() < 16) initSpares.push_back({ value, initAllocator }); else { std::lock_guard<std::mutex> g(graveLock); graveyard.push_back({ value, initAllocator }); } initAllocator.Reset();
    initOpen = false;
}
// A run of `count` samplers in the shader-visible sampler heap, one run per distinct combination. Direct3D 12 allows 2,048
// samplers in such a heap: when it is full a new heap is started (the caller sees samplerGen change and binds it).
inline D3D12_GPU_DESCRIPTOR_HANDLE Device::SamplerTable(SamplerState* const* samplers, UINT count, const D3D12_CPU_DESCRIPTOR_HANDLE* handles)
{
    UINT ids[kSamplerSlots + 1]; for (UINT i = 0; i < count; ++i) ids[i] = samplers[i]->id; ids[count] = count;
    UINT64 hash = HashBytes(ids, sizeof(UINT) * (count + 1));
    std::lock_guard<std::mutex> hold(samplerLock);
    auto it = samplerTableOf.find(hash); if (it != samplerTableOf.end()) { D3D12_GPU_DESCRIPTOR_HANDLE g = { samplerGpu + (UINT64)it->second * samplerStep }; return g; }
    if (samplerUsed + count > 2048) {
        D3D12_DESCRIPTOR_HEAP_DESC h = {}; h.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER; h.NumDescriptors = 2048; h.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE; ComPtr<ID3D12DescriptorHeap> fresh;
        if (SUCCEEDED(d12->CreateDescriptorHeap(&h, IID_PPV_ARGS(&fresh)))) {
            oldSamplerHeaps.push_back(samplerHeap); samplerHeap = fresh; samplerCpu = fresh->GetCPUDescriptorHandleForHeapStart().ptr; samplerGpu = fresh->GetGPUDescriptorHandleForHeapStart().ptr;
            samplerTableOf.clear(); samplerUsed = 0; ++samplerGen; if (samplerGen < 4 || samplerGen % 50 == 0) Log("native: sampler heap %u started (%u sampler combinations so far)", samplerGen + 1, samplerTables);
        } else samplerUsed = 0;
    }
    UINT first = samplerUsed; samplerUsed += count; ++samplerTables; D3D12_CPU_DESCRIPTOR_HANDLE at = { samplerCpu + (SIZE_T)first * samplerStep };
    d12->CopyDescriptors(1, &at, &count, count, handles, nullptr, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    samplerTableOf[hash] = first; D3D12_GPU_DESCRIPTOR_HANDLE g = { samplerGpu + (UINT64)first * samplerStep }; return g;
}

// =====================================================================================================================
// the device
// =====================================================================================================================
struct DeviceCom final : ID3D11Device, IDXGIDevice1 {
    Device core; Context* immediate = nullptr; PrivateData priv; ComPtr<IDXGIAdapter> adapter;
    std::unordered_map<UINT64, UINT> shaderIds, layoutIds;

    // ---- IUnknown ----
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
    {
        if (!out) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D11Device) || riid == IID_Native11) { *out = static_cast<ID3D11Device*>(this); AddRef(); return S_OK; }
        if (riid == __uuidof(IDXGIDevice) || riid == __uuidof(IDXGIDevice1) || riid == __uuidof(IDXGIObject)) { *out = static_cast<IDXGIDevice1*>(this); AddRef(); return S_OK; }
        { static std::atomic<int> said{ 0 }; if (said++ < 12) Log("native: device asked for interface %08lx-%04x-%04x (not provided)", riid.Data1, riid.Data2, riid.Data3); }
        *out = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++core.comRefs; }
    ULONG STDMETHODCALLTYPE Release() override { ULONG r = --core.comRefs; if (!r) DeviceUnheld(&core); return r; }   // destroyed when the caller holds nothing of it any more (DestroyDevice)

    // ---- IDXGIDevice1 ----
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g, UINT size, const void* data) override { return priv.Set(g, size, data, nullptr, false); }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID g, const IUnknown* u) override { return priv.Set(g, 0, nullptr, const_cast<IUnknown*>(u), true); }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g, UINT* size, void* data) override { return priv.Get(g, size, data); }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** out) override { return adapter ? adapter->QueryInterface(riid, out) : E_NOINTERFACE; }
    HRESULT STDMETHODCALLTYPE GetAdapter(IDXGIAdapter** out) override { *out = adapter.Get(); if (*out) (*out)->AddRef(); return *out ? S_OK : E_FAIL; }
    HRESULT STDMETHODCALLTYPE CreateSurface(const DXGI_SURFACE_DESC*, UINT, DXGI_USAGE, const DXGI_SHARED_RESOURCE*, IDXGISurface**) override { N11_TODO("IDXGIDevice::CreateSurface"); return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE QueryResourceResidency(IUnknown* const*, DXGI_RESIDENCY* r, UINT n) override { for (UINT i = 0; i < n; ++i) r[i] = DXGI_RESIDENCY_FULLY_RESIDENT; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetGPUThreadPriority(INT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetGPUThreadPriority(INT* p) override { *p = 0; return S_OK; }
    HRESULT STDMETHODCALLTYPE SetMaximumFrameLatency(UINT) override { return S_OK; }
    HRESULT STDMETHODCALLTYPE GetMaximumFrameLatency(UINT* v) override { *v = 3; return S_OK; }

    // ---- resources ----
    HRESULT STDMETHODCALLTYPE CreateBuffer(const D3D11_BUFFER_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Buffer** out) override;
    HRESULT STDMETHODCALLTYPE CreateTexture1D(const D3D11_TEXTURE1D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture1D** out) override;
    HRESULT STDMETHODCALLTYPE CreateTexture2D(const D3D11_TEXTURE2D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D** out) override;
    HRESULT STDMETHODCALLTYPE CreateTexture3D(const D3D11_TEXTURE3D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture3D** out) override;
    HRESULT MakeTexture(ResourceCore& core, D3D12_RESOURCE_DIMENSION dim, const D3D11_SUBRESOURCE_DATA* init);
    // ---- views ----
    HRESULT STDMETHODCALLTYPE CreateShaderResourceView(ID3D11Resource* r, const D3D11_SHADER_RESOURCE_VIEW_DESC* desc, ID3D11ShaderResourceView** out) override;
    HRESULT STDMETHODCALLTYPE CreateUnorderedAccessView(ID3D11Resource* r, const D3D11_UNORDERED_ACCESS_VIEW_DESC* desc, ID3D11UnorderedAccessView** out) override;
    HRESULT STDMETHODCALLTYPE CreateRenderTargetView(ID3D11Resource* r, const D3D11_RENDER_TARGET_VIEW_DESC* desc, ID3D11RenderTargetView** out) override;
    HRESULT STDMETHODCALLTYPE CreateDepthStencilView(ID3D11Resource* r, const D3D11_DEPTH_STENCIL_VIEW_DESC* desc, ID3D11DepthStencilView** out) override;
    // ---- shaders, layouts ----
    UINT ShaderId(const void* code, SIZE_T size, UINT64* key) { UINT64 h = HashBytes(code, size); *key = h; std::lock_guard<std::mutex> hold(core.stateLock); auto it = shaderIds.find(h); if (it != shaderIds.end()) return it->second; UINT id = core.nextId++; shaderIds[h] = id; return id; }
    template <class S, class I> HRESULT MakeShader(const void* code, SIZE_T size, I** out, Stage stage) { if (!code || !size) return E_INVALIDARG; if (!out) return S_FALSE; S* s = new S(&core, code, size); s->s.id = ShaderId(code, size, &s->s.key); g_shaders.Attach(s->s, stage); core.PsoLiveAdd(s->s.key, s->s.bytes, s->s.dxil, s->s.dxilSize); if (stage == kPS && s->s.dxil && core.cut) for (const UINT64 which : { kTops, kTint }) { auto t = std::make_unique<ShaderCore>(); t->bytes = s->s.bytes; t->info = s->s.info; t->id = s->s.id; t->key = s->s.key ^ which; g_shaders.Attach(*t, stage); if (t->dxil) { core.PsoLiveAdd(t->key, t->bytes, t->dxil, t->dxilSize); (which == kTops ? s->s.tops : s->s.tint) = std::move(t); } } s->s.exposes = s->s.key == 0xe5b0d36cd9656d73ull || s->s.key == 0xc940b927cacc00d2ull; /* HDRTonemapBlendCinematic, -Fade */ *out = s; return S_OK; }   // (Attach: the same shader as DXIL, when the shader package has it)
    HRESULT STDMETHODCALLTYPE CreateInputLayout(const D3D11_INPUT_ELEMENT_DESC* e, UINT n, const void*, SIZE_T, ID3D11InputLayout** out) override
    {
        if (!out) return S_FALSE; InputLayout* l = new InputLayout(&core); l->names.reserve(n); UINT64 h = 0x12345;
        for (UINT i = 0; i < n; ++i) {
            l->names.emplace_back(e[i].SemanticName ? e[i].SemanticName : ""); D3D12_INPUT_ELEMENT_DESC d = {};
            d.SemanticIndex = e[i].SemanticIndex; d.Format = e[i].Format; d.InputSlot = e[i].InputSlot; d.AlignedByteOffset = e[i].AlignedByteOffset; d.InputSlotClass = (D3D12_INPUT_CLASSIFICATION)e[i].InputSlotClass; d.InstanceDataStepRate = e[i].InstanceDataStepRate;
            l->elements.push_back(d); h = HashBytes(l->names.back().data(), l->names.back().size(), h); h = HashBytes(&d.SemanticIndex, sizeof d - offsetof(D3D12_INPUT_ELEMENT_DESC, SemanticIndex), h);
        }
        for (UINT i = 0; i < n; ++i) l->elements[i].SemanticName = l->names[i].c_str();
        { std::lock_guard<std::mutex> hold(core.stateLock); auto it = layoutIds.find(h); if (it != layoutIds.end()) l->id = it->second; else { l->id = core.nextId++; layoutIds[h] = l->id; } }
        *out = l; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateVertexShader(const void* c, SIZE_T n, ID3D11ClassLinkage*, ID3D11VertexShader** o) override { return MakeShader<VertexShader>(c, n, o, kVS); }
    HRESULT STDMETHODCALLTYPE CreatePixelShader(const void* c, SIZE_T n, ID3D11ClassLinkage*, ID3D11PixelShader** o) override { return MakeShader<PixelShader>(c, n, o, kPS); }
    HRESULT STDMETHODCALLTYPE CreateHullShader(const void* c, SIZE_T n, ID3D11ClassLinkage*, ID3D11HullShader** o) override { return MakeShader<HullShader>(c, n, o, kHS); }
    HRESULT STDMETHODCALLTYPE CreateDomainShader(const void* c, SIZE_T n, ID3D11ClassLinkage*, ID3D11DomainShader** o) override { return MakeShader<DomainShader>(c, n, o, kDS); }
    HRESULT STDMETHODCALLTYPE CreateComputeShader(const void* c, SIZE_T n, ID3D11ClassLinkage*, ID3D11ComputeShader** o) override { return MakeShader<ComputeShader>(c, n, o, kCS); }
    HRESULT STDMETHODCALLTYPE CreateGeometryShader(const void* c, SIZE_T n, ID3D11ClassLinkage*, ID3D11GeometryShader** o) override { return MakeShader<GeometryShader>(c, n, o, kGS); }
    HRESULT STDMETHODCALLTYPE CreateGeometryShaderWithStreamOutput(const void*, SIZE_T, const D3D11_SO_DECLARATION_ENTRY*, UINT, const UINT*, UINT, UINT, ID3D11ClassLinkage*, ID3D11GeometryShader**) override { N11_TODO("CreateGeometryShaderWithStreamOutput"); return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateClassLinkage(ID3D11ClassLinkage**) override { N11_TODO("CreateClassLinkage"); return E_NOTIMPL; }
    // ---- state objects: one object per distinct description ----
    template <class T, class D> HRESULT MakeState(const D* desc, UINT tag, T** made)
    {
        UINT64 h = HashBytes(desc, sizeof *desc, 0xcbf29ce484222325ull + tag);
        std::lock_guard<std::mutex> hold(core.stateLock);
        auto it = core.states.find(h); if (it != core.states.end()) { *made = static_cast<T*>(it->second.object); (*made)->AddRef(); return S_FALSE; }
        T* s = new T(&core); s->desc = *desc; s->id = core.nextId++; s->Pin(); core.states[h] = { s, [](ID3D11DeviceChild* p) { static_cast<T*>(p)->Unpin(); } }; *made = s; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateBlendState(const D3D11_BLEND_DESC* d, ID3D11BlendState** out) override { if (!d) return E_INVALIDARG; if (!out) return S_FALSE; D3D11_BLEND_DESC n = *d; if (!n.IndependentBlendEnable) for (int i = 1; i < 8; ++i) n.RenderTarget[i] = n.RenderTarget[0]; D3D11_BLEND_DESC z; memset(&z, 0, sizeof z); z.AlphaToCoverageEnable = n.AlphaToCoverageEnable; z.IndependentBlendEnable = n.IndependentBlendEnable; for (int i = 0; i < 8; ++i) { auto& a = z.RenderTarget[i]; const auto& b = n.RenderTarget[i]; a.BlendEnable = b.BlendEnable; a.SrcBlend = b.SrcBlend; a.DestBlend = b.DestBlend; a.BlendOp = b.BlendOp; a.SrcBlendAlpha = b.SrcBlendAlpha; a.DestBlendAlpha = b.DestBlendAlpha; a.BlendOpAlpha = b.BlendOpAlpha; a.RenderTargetWriteMask = b.RenderTargetWriteMask; } n = z;   /* no padding bytes in the key */ BlendState* s; if (MakeState(&n, 1, &s) == S_OK) { s->desc = *d; s->d12 = ToD3D12(n); } *out = s; return S_OK; }
    HRESULT STDMETHODCALLTYPE CreateDepthStencilState(const D3D11_DEPTH_STENCIL_DESC* d, ID3D11DepthStencilState** out) override { if (!d) return E_INVALIDARG; if (!out) return S_FALSE; D3D11_DEPTH_STENCIL_DESC z; memset(&z, 0, sizeof z); z.DepthEnable = d->DepthEnable; z.DepthWriteMask = d->DepthWriteMask; z.DepthFunc = d->DepthFunc; z.StencilEnable = d->StencilEnable; z.StencilReadMask = d->StencilReadMask; z.StencilWriteMask = d->StencilWriteMask; z.FrontFace = d->FrontFace; z.BackFace = d->BackFace; DepthStencilState* s; if (MakeState(&z, 2, &s) == S_OK) s->d12 = ToD3D12(*d); *out = s; return S_OK; }
    HRESULT STDMETHODCALLTYPE CreateRasterizerState(const D3D11_RASTERIZER_DESC* d, ID3D11RasterizerState** out) override { if (!d) return E_INVALIDARG; if (!out) return S_FALSE; RasterizerState* s; if (MakeState(d, 3, &s) == S_OK) s->d12 = ToD3D12(*d); *out = s; return S_OK; }
    HRESULT STDMETHODCALLTYPE CreateSamplerState(const D3D11_SAMPLER_DESC* d, ID3D11SamplerState** out) override
    { if (!d) return E_INVALIDARG; if (!out) return S_FALSE; SamplerState* s; if (MakeState(d, 4, &s) == S_OK) { D3D12_SAMPLER_DESC x = ToD3D12(*d); if (MipBias() != 0 && !(x.Filter & 0x80) && x.MaxLOD > 0) x.MipLODBias += MipBias(); s->handle = core.samplerPool.Alloc(); core.d12->CreateSampler(&x, s->handle); } *out = s; return S_OK; }
    HRESULT STDMETHODCALLTYPE CreateQuery(const D3D11_QUERY_DESC* d, ID3D11Query** out) override { if (!d) return E_INVALIDARG; if (!out) return S_FALSE; Query* q = new Query(&core); q->desc = *d; if (d->Query == D3D11_QUERY_OCCLUSION || d->Query == D3D11_QUERY_OCCLUSION_PREDICATE) q->slot = core.OcclusionSlot(); *out = q; return S_OK; }
    HRESULT STDMETHODCALLTYPE CreatePredicate(const D3D11_QUERY_DESC* d, ID3D11Predicate** out) override
    {
        if (!d || d->Query != D3D11_QUERY_OCCLUSION_PREDICATE) return E_INVALIDARG; if (!out) return S_FALSE;   // (stream-output overflow predicates: there is no stream output here)
        Query* q = new Query(&core); q->desc = *d; q->predicate = true; q->slot = core.OcclusionSlot();
        if (q->slot >= 0) {   // where the answer is kept for SetPredication: 8 bytes in GPU memory
            D3D12_HEAP_PROPERTIES hp = HeapProps(D3D12_HEAP_TYPE_DEFAULT); D3D12_RESOURCE_DESC b = BufferDesc12(8);
            if (FAILED(Seen(&core, core.d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &b, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&q->pred.res)), "predicate creation"))) q->pred.res.Reset();
        }
        *out = q; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE CreateCounter(const D3D11_COUNTER_DESC*, ID3D11Counter**) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CreateDeferredContext(UINT, ID3D11DeviceContext** out) override;
    HRESULT STDMETHODCALLTYPE OpenSharedResource(HANDLE, REFIID, void**) override { N11_TODO("OpenSharedResource"); return E_NOTIMPL; }
    // ---- capabilities ----
    HRESULT STDMETHODCALLTYPE CheckFormatSupport(DXGI_FORMAT f, UINT* support) override
    { D3D12_FEATURE_DATA_FORMAT_SUPPORT s = {}; s.Format = f; HRESULT hr = core.d12->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &s, sizeof s); if (support) { *support = SUCCEEDED(hr) ? (UINT)s.Support1 : 0; const UINT need = D3D11_FORMAT_SUPPORT_RENDER_TARGET | D3D11_FORMAT_SUPPORT_SHADER_SAMPLE | D3D11_FORMAT_SUPPORT_MIP; if ((*support & need) == need) *support |= D3D11_FORMAT_SUPPORT_MIP_AUTOGEN; /* GenerateMips is ours */ } return hr; }
    HRESULT STDMETHODCALLTYPE CheckMultisampleQualityLevels(DXGI_FORMAT f, UINT samples, UINT* levels) override
    { D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS q = {}; q.Format = f; q.SampleCount = samples; HRESULT hr = core.d12->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &q, sizeof q); if (levels) *levels = SUCCEEDED(hr) ? q.NumQualityLevels : 0; return S_OK; }
    void STDMETHODCALLTYPE CheckCounterInfo(D3D11_COUNTER_INFO* i) override { if (i) memset(i, 0, sizeof *i); }
    HRESULT STDMETHODCALLTYPE CheckCounter(const D3D11_COUNTER_DESC*, D3D11_COUNTER_TYPE*, UINT*, LPSTR, UINT*, LPSTR, UINT*, LPSTR, UINT*) override { return E_NOTIMPL; }
    HRESULT STDMETHODCALLTYPE CheckFeatureSupport(D3D11_FEATURE feature, void* data, UINT size) override
    {
        if (!data) return E_INVALIDARG;
        switch (feature) {
        case D3D11_FEATURE_THREADING: if (size != sizeof(D3D11_FEATURE_DATA_THREADING)) return E_INVALIDARG; { auto* t = static_cast<D3D11_FEATURE_DATA_THREADING*>(data); t->DriverConcurrentCreates = TRUE; t->DriverCommandLists = TRUE; } return S_OK;
        case D3D11_FEATURE_DOUBLES: if (size != sizeof(D3D11_FEATURE_DATA_DOUBLES)) return E_INVALIDARG; static_cast<D3D11_FEATURE_DATA_DOUBLES*>(data)->DoublePrecisionFloatShaderOps = TRUE; return S_OK;
        case D3D11_FEATURE_FORMAT_SUPPORT: { if (size != sizeof(D3D11_FEATURE_DATA_FORMAT_SUPPORT)) return E_INVALIDARG; auto* f = static_cast<D3D11_FEATURE_DATA_FORMAT_SUPPORT*>(data); return CheckFormatSupport(f->InFormat, &f->OutFormatSupport); }
        case D3D11_FEATURE_FORMAT_SUPPORT2: { if (size != sizeof(D3D11_FEATURE_DATA_FORMAT_SUPPORT2)) return E_INVALIDARG; auto* f = static_cast<D3D11_FEATURE_DATA_FORMAT_SUPPORT2*>(data); D3D12_FEATURE_DATA_FORMAT_SUPPORT s = {}; s.Format = f->InFormat; HRESULT hr = core.d12->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &s, sizeof s); f->OutFormatSupport2 = (UINT)s.Support2; return hr; }
        case D3D11_FEATURE_D3D10_X_HARDWARE_OPTIONS: if (size != sizeof(D3D11_FEATURE_DATA_D3D10_X_HARDWARE_OPTIONS)) return E_INVALIDARG; static_cast<D3D11_FEATURE_DATA_D3D10_X_HARDWARE_OPTIONS*>(data)->ComputeShaders_Plus_RawAndStructuredBuffers_Via_Shader_4_x = TRUE; return S_OK;
        default: Log("native: CheckFeatureSupport(%d) answered with zeros", (int)feature); memset(data, 0, size); return S_OK;
        }
    }
    D3D_FEATURE_LEVEL STDMETHODCALLTYPE GetFeatureLevel() override { return core.level; }
    UINT STDMETHODCALLTYPE GetCreationFlags() override { return core.creationFlags; }
    HRESULT STDMETHODCALLTYPE GetDeviceRemovedReason() override { HRESULT hr = core.d12->GetDeviceRemovedReason(); if (FAILED(hr)) ReportLoss(&core, "GetDeviceRemovedReason"); return hr; }   // (Direct3D 12 answers with the same codes: DXGI_ERROR_DEVICE_REMOVED, _HUNG, _RESET, ...)
    void STDMETHODCALLTYPE GetImmediateContext(ID3D11DeviceContext** out) override { *out = immediate; immediate->AddRef(); }
    HRESULT STDMETHODCALLTYPE SetExceptionMode(UINT) override { return S_OK; }
    UINT STDMETHODCALLTYPE GetExceptionMode() override { return 0; }

    void GiveDefaults(Context* c);
};

inline void DeviceCom::GiveDefaults(Context* c)
{
    D3D11_BLEND_DESC b = {}; for (auto& t : b.RenderTarget) { t.SrcBlend = t.SrcBlendAlpha = D3D11_BLEND_ONE; t.DestBlend = t.DestBlendAlpha = D3D11_BLEND_ZERO; t.BlendOp = t.BlendOpAlpha = D3D11_BLEND_OP_ADD; t.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL; }
    D3D11_DEPTH_STENCIL_DESC d = {}; d.DepthEnable = TRUE; d.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL; d.DepthFunc = D3D11_COMPARISON_LESS; d.StencilReadMask = d.StencilWriteMask = 0xff;
    d.FrontFace.StencilFailOp = d.FrontFace.StencilDepthFailOp = d.FrontFace.StencilPassOp = D3D11_STENCIL_OP_KEEP; d.FrontFace.StencilFunc = D3D11_COMPARISON_ALWAYS; d.BackFace = d.FrontFace;
    D3D11_RASTERIZER_DESC r = {}; r.FillMode = D3D11_FILL_SOLID; r.CullMode = D3D11_CULL_BACK; r.DepthClipEnable = TRUE;
    D3D11_SAMPLER_DESC s = {}; s.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR; s.AddressU = s.AddressV = s.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP; s.ComparisonFunc = D3D11_COMPARISON_NEVER; s.MaxAnisotropy = 1; s.MinLOD = -FLT_MAX; s.MaxLOD = FLT_MAX; s.BorderColor[0] = s.BorderColor[1] = s.BorderColor[2] = s.BorderColor[3] = 1;
    ID3D11BlendState* bs; ID3D11DepthStencilState* ds; ID3D11RasterizerState* rs; ID3D11SamplerState* ss;
    CreateBlendState(&b, &bs); CreateDepthStencilState(&d, &ds); CreateRasterizerState(&r, &rs); CreateSamplerState(&s, &ss);
    c->defaultBlend = static_cast<BlendState*>(bs); c->defaultDepth = static_cast<DepthStencilState*>(ds); c->defaultRaster = static_cast<RasterizerState*>(rs); c->defaultSampler = static_cast<SamplerState*>(ss);
    c->defaultBlend->Pin(); c->defaultDepth->Pin(); c->defaultRaster->Pin(); c->defaultSampler->Pin(); bs->Release(); ds->Release(); rs->Release(); ss->Release();   // the context's holds, which the caller does not see (given up in ~Context)
}
inline HRESULT STDMETHODCALLTYPE DeviceCom::CreateDeferredContext(UINT, ID3D11DeviceContext** out)
{
    if (!out) return S_FALSE; Context* c = new Context(&core, true); GiveDefaults(c); *out = c;
    static std::atomic<int> count{ 0 }; const int n = ++count; if (n <= 4) Log("native: deferred context %d created%s", n, n == 4 ? " (later ones are not reported)" : ""); return S_OK;
}

// ---- buffers ----------------------------------------------------------------------------------------------------------
inline HRESULT STDMETHODCALLTYPE DeviceCom::CreateBuffer(const D3D11_BUFFER_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Buffer** out)
{
    if (!desc || !desc->ByteWidth) return E_INVALIDARG; if (!out) return S_FALSE; CheckAlive(&core, "start of buffer creation"); LoadTimed timed(kLsBuffers, kLsBufferTicks, kLsBufferBytes); timed.bytes = desc->ByteWidth; CreateTimed timedAll(kCsBuffer, desc->ByteWidth); hitch::Scope hs(hitch::kBufCreate, 1, init && init->pSysMem ? desc->ByteWidth : 0); if (!hs.live && hitch::g_state.on) InterlockedIncrement64(&hitch::g_state.otherBuf);
    Buffer* b = new Buffer(&core); b->desc = *desc; ResourceCore& c = b->core;
    c.dim = D3D11_RESOURCE_DIMENSION_BUFFER; c.width = desc->ByteWidth; c.usage = desc->Usage; c.bind = desc->BindFlags; c.cpuAccess = desc->CPUAccessFlags; c.misc = desc->MiscFlags;
    const bool shaderSeen = (desc->BindFlags & (D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_STREAM_OUTPUT | D3D11_BIND_RENDER_TARGET)) != 0;
    HRESULT hr = S_OK;
    if (desc->Usage == D3D11_USAGE_STAGING) {
        b->kind = Buffer::kStaging; D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_CUSTOM; hp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK; hp.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
        D3D12_RESOURCE_DESC d = BufferDesc12(desc->ByteWidth);
        hr = core.d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&c.r.res));
        if (SUCCEEDED(hr)) hr = c.r.res->Map(0, nullptr, reinterpret_cast<void**>(&c.stagingCpu));
        if (SUCCEEDED(hr)) c.Account(kAcStaging, (long long)AlignUp(desc->ByteWidth, 65536));
        if (SUCCEEDED(hr) && init && init->pSysMem) memcpy(c.stagingCpu, init->pSysMem, desc->ByteWidth);
    } else if (!shaderSeen && (desc->Usage == D3D11_USAGE_DYNAMIC || (desc->BindFlags & D3D11_BIND_CONSTANT_BUFFER))) {
        b->kind = Buffer::kRenamed; b->cbRows = desc->ByteWidth / 16; b->chunk = core.upload.Alloc(desc->ByteWidth); c.r.tracked = false;
        if (!b->chunk) hr = E_OUTOFMEMORY; else if (init && init->pSysMem) memcpy(b->chunk.cpu, init->pSysMem, desc->ByteWidth);
    } else {
        b->kind = Buffer::kGpu; D3D12_HEAP_PROPERTIES hp = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
        // a constant buffer is made 64 KB long (which is what a buffer of its own takes anyway): a shader may declare more
        // rows than the buffer has and must then read zeros, and a view bound by address carries no size (Buffer::cbRows)
        D3D12_RESOURCE_DESC d = BufferDesc12((desc->BindFlags & D3D11_BIND_CONSTANT_BUFFER) ? AlignUp(desc->ByteWidth, 65536) : desc->ByteWidth, (desc->BindFlags & D3D11_BIND_UNORDERED_ACCESS) ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE);
        if (desc->Usage == D3D11_USAGE_DYNAMIC) { b->shadow.resize(desc->ByteWidth); AccountAdd(kAcShadow, (long long)desc->ByteWidth); if (init && init->pSysMem) memcpy(b->shadow.data(), init->pSysMem, desc->ByteWidth); }   // what Map hands out
        const bool fill = init && init->pSysMem; UINT64 zeroFrom = ~0ull;   // zeroFrom: placed by the heap pool, and from this byte on to be filled with zeros (a committed buffer is made zeroed, a reused range is not)
        if (core.pool.On()) {   // F4RHI_PLACED=2 (n11_pool.h): with or without contents
            const UINT64 zeros = fill ? d.Width - desc->ByteWidth : d.Width, page = core.pool.zeroBytes.load();
            hr = (!zeros || (page >= zeros && (fill || core.pool.noData))) ? core.pool.Create(HeapPool::kBuffers, d, D3D12_RESOURCE_STATE_COMMON, c.r.res, c.r.placed) : S_FALSE;
            if (hr == S_OK && zeros) zeroFrom = d.Width - zeros;
        } else hr = fill ? core.placed.Create(PlacedPool::kBuffers, d, D3D12_RESOURCE_STATE_COMMON, c.r.res, c.r.placed) : S_FALSE;   // created with its contents: placed in a heap of the layer's when that is on (n11_place.h)
        if (hr == S_FALSE) { CreateTimed t(kCsCommitted, d.Width); hr = core.d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&c.r.res)); if (SUCCEEDED(hr)) c.Account(kAcBuffer, (long long)AlignUp(d.Width, 65536)); }
        if (SUCCEEDED(hr) && fill) {
            Chunk ch = core.upload.Alloc(desc->ByteWidth); if (!ch) hr = E_OUTOFMEMORY;
            else {
                { CreateTimed t(kCsCopy, desc->ByteWidth); memcpy(ch.cpu, init->pSysMem, desc->ByteWidth); }
                CreateTimed t(kCsRecord); CreateGuard<std::mutex> hold(core.initLock, hitch::kLockInit); ID3D12GraphicsCommandList* l = core.InitList();
                if (l) {   // buffers are promoted to the copy state and fall back to the common state by themselves
                    l->CopyBufferRegion(c.r.res.Get(), 0, ch.page, ch.offset, desc->ByteWidth); core.initChunks.push_back(ch);
                    if (zeroFrom != ~0ull) { l->CopyBufferRegion(c.r.res.Get(), zeroFrom, core.pool.zeroPage.Get(), 0, d.Width - zeroFrom); ++core.pool.zeroFilled; }
                }
            }
        } else if (SUCCEEDED(hr) && zeroFrom != ~0ull) {
            CreateTimed t(kCsRecord); CreateGuard<std::mutex> hold(core.initLock, hitch::kLockInit); ID3D12GraphicsCommandList* l = core.InitList();
            if (l) { l->CopyBufferRegion(c.r.res.Get(), zeroFrom, core.pool.zeroPage.Get(), 0, d.Width - zeroFrom); ++core.pool.zeroFilled; } else hr = E_FAIL;
        }
    }
    if (IsLoss(hr)) { ReportLoss(&core, "buffer creation"); b->Release(); return hr; }
    if (FAILED(hr)) { Log("native: CreateBuffer(%u bytes, usage %d, bind 0x%x) -> 0x%08lx", desc->ByteWidth, (int)desc->Usage, desc->BindFlags, hr); b->Release(); return hr; }
    *out = b; return S_OK;
}

// ---- textures ---------------------------------------------------------------------------------------------------------
inline UINT FullMipCount(UINT w, UINT h, UINT d) { UINT n = 1, m = w > h ? w : h; if (d > m) m = d; while (m > 1) { m >>= 1; ++n; } return n; }
// Creates the Direct3D 12 side of a texture whose description is already in `core`, and uploads its initial data.
inline HRESULT DeviceCom::MakeTexture(ResourceCore& c, D3D12_RESOURCE_DIMENSION dim, const D3D11_SUBRESOURCE_DATA* init)
{
    CheckAlive(&core, "start of texture creation"); LoadTimed timed(kLsTextures, kLsTextureTicks, kLsTextureBytes); hitch::Scope hs(hitch::kTexCreate); CreateTimed timedAll(kCsTexture);
    D3D12_RESOURCE_DESC d = {}; d.Dimension = dim; d.Width = c.width; d.Height = c.height; d.DepthOrArraySize = (UINT16)(dim == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? c.depth : c.array);
    d.MipLevels = (UINT16)c.mips; d.Format = c.format; d.SampleDesc.Count = c.samples; d.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    if (c.bind & D3D11_BIND_RENDER_TARGET) d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    if (c.bind & D3D11_BIND_DEPTH_STENCIL) { d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL; if (!(c.bind & D3D11_BIND_SHADER_RESOURCE)) d.Flags |= D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE; }
    if (c.bind & D3D11_BIND_UNORDERED_ACCESS) d.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    c.planes = (c.bind & D3D11_BIND_DEPTH_STENCIL) ? PlaneCount(c.format) : 1;
    const UINT subs = c.mips * c.array; HRESULT hr;
    const bool cpuSide = c.usage == D3D11_USAGE_STAGING, wantsFootprints = cpuSide || c.usage == D3D11_USAGE_DYNAMIC || init;
    std::vector<D3D12_PLACED_SUBRESOURCE_FOOTPRINT> fp; std::vector<UINT> rows; std::vector<UINT64> rowBytes; UINT64 total = 0;
    if (wantsFootprints) {
        D3D12_RESOURCE_DESC plain = d; plain.Flags = D3D12_RESOURCE_FLAG_NONE; if (IsDepthTypeless(plain.Format) || IsDepthFormat(plain.Format)) plain.Format = TypedOf(plain.Format);
        fp.resize(subs); rows.resize(subs); rowBytes.resize(subs);
        core.d12->GetCopyableFootprints(&plain, 0, subs, 0, fp.data(), rows.data(), rowBytes.data(), &total);
        if (total == ~0ull || !total) { Log("native: no copy layout for a texture %ux%u format %d", c.width, c.height, (int)c.format); return E_INVALIDARG; }
    }
    if (cpuSide) {   // a staging texture is CPU-readable memory laid out as its subresources
        D3D12_HEAP_PROPERTIES hp = {}; hp.Type = D3D12_HEAP_TYPE_CUSTOM; hp.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK; hp.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
        D3D12_RESOURCE_DESC bd = BufferDesc12(total);
        if (FAILED(hr = core.d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&c.r.res)))) return hr;
        if (FAILED(hr = c.r.res->Map(0, nullptr, reinterpret_cast<void**>(&c.stagingCpu)))) return hr;
        c.Account(kAcStaging, (long long)AlignUp(total, 65536));
        c.r.subresources = 1; c.footprints = fp; c.rows = rows; c.rowBytes = rowBytes; c.totalBytes = total;
        if (init) for (UINT i = 0; i < subs; ++i) if (init[i].pSysMem) for (UINT z = 0; z < fp[i].Footprint.Depth; ++z) for (UINT r = 0; r < rows[i]; ++r)
            memcpy(c.stagingCpu + fp[i].Offset + ((size_t)z * rows[i] + r) * fp[i].Footprint.RowPitch, (const unsigned char*)init[i].pSysMem + (size_t)z * init[i].SysMemSlicePitch + (size_t)r * init[i].SysMemPitch, (size_t)rowBytes[i]);
        return S_OK;
    }
    D3D12_HEAP_PROPERTIES hp = HeapProps(D3D12_HEAP_TYPE_DEFAULT);
    // created with all of its contents, sampled only: placed in a heap of the layer's when that is on (n11_place.h)
    const bool sampledOnly = !(c.bind & (D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS)) && c.samples == 1 && !c.r.parked && c.usage != D3D11_USAGE_DYNAMIC;
    bool whole = init && sampledOnly, anyData = false;
    for (UINT i = 0; init && i < subs; ++i) if (init[i].pSysMem) anyData = true; else whole = false;
    // F4RHI_PLACED=2 (n11_pool.h): also a texture that comes without (all of) its contents; `zeroFill`: the subresources
    // without data are then filled with zeros by a copy (a committed texture is made zeroed, a reused range is not)
    const bool pooled = core.pool.On(); bool zeroFill = false;
    if (pooled && sampledOnly) {
        bool can = whole;
        if (!whole && core.pool.noData) {
            if (fp.empty()) {
                fp.resize(subs); rows.resize(subs); rowBytes.resize(subs); core.d12->GetCopyableFootprints(&d, 0, subs, 0, fp.data(), rows.data(), rowBytes.data(), &total);
            }
            const UINT64 page = core.pool.zeroBytes.load(); can = page != 0 && total != ~0ull && total != 0;
            for (UINT i = 0; can && i < subs; ++i) if (!(init && init[i].pSysMem) && (UINT64)fp[i].Footprint.RowPitch * rows[i] * fp[i].Footprint.Depth > page) can = false;
        }
        hr = can ? core.pool.Create(HeapPool::kTextures, d, D3D12_RESOURCE_STATE_COPY_DEST, c.r.res, c.r.placed) : S_FALSE; zeroFill = hr == S_OK && !whole;
    } else hr = whole ? core.placed.Create(PlacedPool::kTextures, d, D3D12_RESOURCE_STATE_COPY_DEST, c.r.res, c.r.placed) : S_FALSE;
    if (hr == S_FALSE) { CreateTimed t(kCsCommitted, total); hr = core.d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, init ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&c.r.res));
        if (SUCCEEDED(hr)) { const D3D12_RESOURCE_ALLOCATION_INFO info = core.d12->GetResourceAllocationInfo(0, 1, &d); c.Account(sampledOnly || c.usage == D3D11_USAGE_DYNAMIC ? kAcTexture : kAcTarget, info.SizeInBytes == ~0ull ? 0 : (long long)info.SizeInBytes); } }
    if (FAILED(hr)) return hr;
    c.r.subresources = subs * c.planes; c.r.state = D3D12_RESOURCE_STATE_COMMON;
    if (c.usage == D3D11_USAGE_DYNAMIC) { c.footprints = fp; c.rows = rows; c.rowBytes = rowBytes; c.totalBytes = total; for (auto& f : c.footprints) f.Offset = 0; }
    if (init || zeroFill) {
        Chunk ch;
        if (init) {
            timed.bytes = total; timedAll.bytes = total; hs.Add(0, total); if (!hs.live && hitch::g_state.on) { InterlockedIncrement64(&hitch::g_state.otherTex); InterlockedAdd64(&hitch::g_state.otherTexBytes, (LONG64)total); }
            if (anyData || !pooled) {
                ch = core.upload.Alloc(total); if (!ch) return E_OUTOFMEMORY;
                CreateTimed t(kCsCopy, total);
                for (UINT i = 0; i < subs; ++i) if (init[i].pSysMem) for (UINT z = 0; z < fp[i].Footprint.Depth; ++z) for (UINT r = 0; r < rows[i]; ++r)
                    memcpy(ch.cpu + fp[i].Offset + ((size_t)z * rows[i] + r) * fp[i].Footprint.RowPitch, (const unsigned char*)init[i].pSysMem + (size_t)z * init[i].SysMemSlicePitch + (size_t)r * init[i].SysMemPitch, (size_t)rowBytes[i]);
            }
        }
        CreateTimed t(kCsRecord); CreateGuard<std::mutex> hold(core.initLock, hitch::kLockInit); ID3D12GraphicsCommandList* l = core.InitList(); if (!l) return E_FAIL;
        for (UINT i = 0; i < subs; ++i) {
            // with the pool on, a subresource that came without data: zeros when placed, nothing when committed (it is
            // zeroed already). Otherwise as it always was: every subresource is copied from the upload memory.
            const bool given = init && init[i].pSysMem; if (pooled && !given && !zeroFill) continue;
            D3D12_TEXTURE_COPY_LOCATION dst = {}, src = {}; dst.pResource = c.r.res.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX; dst.SubresourceIndex = i;
            src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; src.PlacedFootprint = fp[i];
            if (pooled && !given) { src.pResource = core.pool.zeroPage.Get(); src.PlacedFootprint.Offset = 0; } else { src.pResource = ch.page; src.PlacedFootprint.Offset += ch.offset; }
            l->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
        }
        if (zeroFill) ++core.pool.zeroFilled;
        D3D12_RESOURCE_BARRIER b = {}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = c.r.res.Get(); b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON; l->ResourceBarrier(1, &b);
        if (ch) core.initChunks.push_back(ch);
    }
    return S_OK;
}
inline HRESULT STDMETHODCALLTYPE DeviceCom::CreateTexture2D(const D3D11_TEXTURE2D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D** out)
{
    if (!desc || !desc->Width || !desc->Height) return E_INVALIDARG; if (!out) return S_FALSE;
    Texture2D* t = new Texture2D(&core); t->desc = *desc; if (!t->desc.MipLevels) t->desc.MipLevels = FullMipCount(desc->Width, desc->Height, 1); if (!t->desc.ArraySize) t->desc.ArraySize = 1;
    ResourceCore& c = t->core; c.dim = D3D11_RESOURCE_DIMENSION_TEXTURE2D; c.format = desc->Format; c.width = desc->Width; c.height = desc->Height; c.mips = t->desc.MipLevels; c.array = t->desc.ArraySize;
    c.samples = desc->SampleDesc.Count ? desc->SampleDesc.Count : 1; c.usage = desc->Usage; c.bind = desc->BindFlags; c.cpuAccess = desc->CPUAccessFlags; c.misc = desc->MiscFlags;
    c.r.parked = (desc->MiscFlags & (D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX)) != 0;
    HRESULT hr = MakeTexture(c, D3D12_RESOURCE_DIMENSION_TEXTURE2D, init);
    if (IsLoss(hr)) { ReportLoss(&core, "texture creation"); t->Release(); return hr; }
    if (FAILED(hr)) { Log("native: CreateTexture2D(%ux%u, format %d, mips %u, array %u, samples %u, usage %d, bind 0x%x, misc 0x%x) -> 0x%08lx", desc->Width, desc->Height, (int)desc->Format, c.mips, c.array, c.samples, (int)desc->Usage, desc->BindFlags, desc->MiscFlags, hr); t->Release(); return hr; }
    *out = t; return S_OK;
}
inline HRESULT STDMETHODCALLTYPE DeviceCom::CreateTexture1D(const D3D11_TEXTURE1D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture1D** out)
{
    if (!desc || !desc->Width) return E_INVALIDARG; if (!out) return S_FALSE;
    Texture1D* t = new Texture1D(&core); t->desc = *desc; if (!t->desc.MipLevels) t->desc.MipLevels = FullMipCount(desc->Width, 1, 1); if (!t->desc.ArraySize) t->desc.ArraySize = 1;
    ResourceCore& c = t->core; c.dim = D3D11_RESOURCE_DIMENSION_TEXTURE1D; c.format = desc->Format; c.width = desc->Width; c.mips = t->desc.MipLevels; c.array = t->desc.ArraySize;
    c.usage = desc->Usage; c.bind = desc->BindFlags; c.cpuAccess = desc->CPUAccessFlags; c.misc = desc->MiscFlags;
    HRESULT hr = MakeTexture(c, D3D12_RESOURCE_DIMENSION_TEXTURE1D, init);
    if (FAILED(Seen(&core, hr, "texture creation"))) { Log("native: CreateTexture1D(%u, format %d) -> 0x%08lx", desc->Width, (int)desc->Format, hr); t->Release(); return hr; }
    *out = t; return S_OK;
}
inline HRESULT STDMETHODCALLTYPE DeviceCom::CreateTexture3D(const D3D11_TEXTURE3D_DESC* desc, const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture3D** out)
{
    if (!desc || !desc->Width || !desc->Height || !desc->Depth) return E_INVALIDARG; if (!out) return S_FALSE;
    Texture3D* t = new Texture3D(&core); t->desc = *desc; if (!t->desc.MipLevels) t->desc.MipLevels = FullMipCount(desc->Width, desc->Height, desc->Depth);
    ResourceCore& c = t->core; c.dim = D3D11_RESOURCE_DIMENSION_TEXTURE3D; c.format = desc->Format; c.width = desc->Width; c.height = desc->Height; c.depth = desc->Depth; c.mips = t->desc.MipLevels; c.array = 1;
    c.usage = desc->Usage; c.bind = desc->BindFlags; c.cpuAccess = desc->CPUAccessFlags; c.misc = desc->MiscFlags;
    HRESULT hr = MakeTexture(c, D3D12_RESOURCE_DIMENSION_TEXTURE3D, init);
    if (FAILED(Seen(&core, hr, "texture creation"))) { Log("native: CreateTexture3D(%ux%ux%u, format %d) -> 0x%08lx", desc->Width, desc->Height, desc->Depth, (int)desc->Format, hr); t->Release(); return hr; }
    *out = t; return S_OK;
}

// ---- views ------------------------------------------------------------------------------------------------------------
inline void SetRange(ViewRange& r, const ResourceCore* c, UINT mip0, UINT mipCount, UINT slice0, UINT sliceCount, UINT plane)
{
    if (mipCount == ~0u || mip0 + mipCount > c->mips) mipCount = c->mips > mip0 ? c->mips - mip0 : 1;
    if (sliceCount == ~0u || slice0 + sliceCount > c->array) sliceCount = c->array > slice0 ? c->array - slice0 : 1;
    r.mip0 = mip0; r.mipCount = mipCount; r.slice0 = slice0; r.sliceCount = sliceCount; r.plane0 = plane; r.planeCount = 1;
    r.all = mip0 == 0 && mipCount == c->mips && slice0 == 0 && sliceCount == c->array && c->planes == 1;
}
inline HRESULT STDMETHODCALLTYPE DeviceCom::CreateShaderResourceView(ID3D11Resource* r, const D3D11_SHADER_RESOURCE_VIEW_DESC* desc, ID3D11ShaderResourceView** out)
{
    ResourceCore* c = CoreOf(r); if (!c) return E_INVALIDARG; if (!out) return S_FALSE; CheckAlive(&core, "start of resource view creation"); LoadAdd(kLsViews);
    D3D11_SHADER_RESOURCE_VIEW_DESC s = {};
    if (desc) s = *desc;
    else {
        s.Format = TypedOf(DepthReadFormatOf(c->format));
        switch (c->dim) {
        case D3D11_RESOURCE_DIMENSION_TEXTURE1D: if (c->array > 1) { s.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1DARRAY; s.Texture1DArray.MipLevels = ~0u; s.Texture1DArray.ArraySize = c->array; } else { s.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE1D; s.Texture1D.MipLevels = ~0u; } break;
        case D3D11_RESOURCE_DIMENSION_TEXTURE2D:
            if (c->misc & D3D11_RESOURCE_MISC_TEXTURECUBE) { if (c->array > 6) { s.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBEARRAY; s.TextureCubeArray.MipLevels = ~0u; s.TextureCubeArray.NumCubes = c->array / 6; } else { s.ViewDimension = D3D11_SRV_DIMENSION_TEXTURECUBE; s.TextureCube.MipLevels = ~0u; } }
            else if (c->samples > 1) { if (c->array > 1) { s.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY; s.Texture2DMSArray.ArraySize = c->array; } else s.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS; }
            else if (c->array > 1) { s.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DARRAY; s.Texture2DArray.MipLevels = ~0u; s.Texture2DArray.ArraySize = c->array; }
            else { s.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D; s.Texture2D.MipLevels = ~0u; }
            break;
        case D3D11_RESOURCE_DIMENSION_TEXTURE3D: s.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE3D; s.Texture3D.MipLevels = ~0u; break;
        case D3D11_RESOURCE_DIMENSION_BUFFER: { Buffer* b = static_cast<Buffer*>(static_cast<ID3D11Buffer*>(r)); if (!b->desc.StructureByteStride) return E_INVALIDARG;   // only a structured buffer has a default view
            s.Format = DXGI_FORMAT_UNKNOWN; s.ViewDimension = D3D11_SRV_DIMENSION_BUFFER; s.Buffer.FirstElement = 0; s.Buffer.NumElements = b->desc.ByteWidth / b->desc.StructureByteStride; break; }
        default: return E_INVALIDARG;
        }
    }
    if (s.Format == DXGI_FORMAT_UNKNOWN && c->dim != D3D11_RESOURCE_DIMENSION_BUFFER) s.Format = TypedOf(DepthReadFormatOf(c->format));
    if (IsStaging(c) && c->dim != D3D11_RESOURCE_DIMENSION_BUFFER) return E_INVALIDARG;
    {   // Levels the texture does not have: Direct3D 11 refuses the view and goes on (E_INVALIDARG, no view), Direct3D 12 drops the whole device.
        // Seen in the game: its texture streaming now and then asks for a view of 0 levels.
        UINT first = 0, levels = ~0u;
        switch (s.ViewDimension) {
        case D3D11_SRV_DIMENSION_TEXTURE1D: first = s.Texture1D.MostDetailedMip; levels = s.Texture1D.MipLevels; break;
        case D3D11_SRV_DIMENSION_TEXTURE1DARRAY: first = s.Texture1DArray.MostDetailedMip; levels = s.Texture1DArray.MipLevels; break;
        case D3D11_SRV_DIMENSION_TEXTURE2D: first = s.Texture2D.MostDetailedMip; levels = s.Texture2D.MipLevels; break;
        case D3D11_SRV_DIMENSION_TEXTURE2DARRAY: first = s.Texture2DArray.MostDetailedMip; levels = s.Texture2DArray.MipLevels; break;
        case D3D11_SRV_DIMENSION_TEXTURE3D: first = s.Texture3D.MostDetailedMip; levels = s.Texture3D.MipLevels; break;
        case D3D11_SRV_DIMENSION_TEXTURECUBE: first = s.TextureCube.MostDetailedMip; levels = s.TextureCube.MipLevels; break;
        case D3D11_SRV_DIMENSION_TEXTURECUBEARRAY: first = s.TextureCubeArray.MostDetailedMip; levels = s.TextureCubeArray.MipLevels; break;
        default: break;
        }
        if (c->dim != D3D11_RESOURCE_DIMENSION_BUFFER && (first >= c->mips || !levels || (levels != ~0u && levels > c->mips - first))) {
            *out = nullptr; static std::atomic<int> said{ 0 };
            if (said++ < 20) {
                void* from[6] = {}; CaptureStackBackTrace(1, 6, from, nullptr); const uintptr_t exe = (uintptr_t)GetModuleHandleA(nullptr);
                Log("native: a view of levels %u + %d refused, as Direct3D 11 does: the texture (%ux%u, format %d, usage %d) has %u; asked for by exe+0x%llx 0x%llx 0x%llx 0x%llx", first, (int)levels, c->width, c->height, (int)c->format, (int)c->usage, c->mips,
                    (unsigned long long)((uintptr_t)from[0] - exe), (unsigned long long)((uintptr_t)from[1] - exe), (unsigned long long)((uintptr_t)from[2] - exe), (unsigned long long)((uintptr_t)from[3] - exe));
            }
            return E_INVALIDARG;
        }
    }
    D3D12_SHADER_RESOURCE_VIEW_DESC v = {}; v.Format = s.Format; v.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING; v.ViewDimension = (D3D12_SRV_DIMENSION)s.ViewDimension;
    const UINT plane = (s.Format == DXGI_FORMAT_X24_TYPELESS_G8_UINT || s.Format == DXGI_FORMAT_X32_TYPELESS_G8X24_UINT) ? 1u : 0u;
    ShaderResourceView* view = new ShaderResourceView(&core); view->desc = s;
    {   // GetDesc reports the number of levels the view really has, not "all the rest"
        UINT* levels = nullptr; UINT first = 0;
        switch (s.ViewDimension) { case D3D11_SRV_DIMENSION_TEXTURE1D: levels = &view->desc.Texture1D.MipLevels; first = s.Texture1D.MostDetailedMip; break; case D3D11_SRV_DIMENSION_TEXTURE1DARRAY: levels = &view->desc.Texture1DArray.MipLevels; first = s.Texture1DArray.MostDetailedMip; break;
            case D3D11_SRV_DIMENSION_TEXTURE2D: levels = &view->desc.Texture2D.MipLevels; first = s.Texture2D.MostDetailedMip; break; case D3D11_SRV_DIMENSION_TEXTURE2DARRAY: levels = &view->desc.Texture2DArray.MipLevels; first = s.Texture2DArray.MostDetailedMip; break;
            case D3D11_SRV_DIMENSION_TEXTURE3D: levels = &view->desc.Texture3D.MipLevels; first = s.Texture3D.MostDetailedMip; break; case D3D11_SRV_DIMENSION_TEXTURECUBE: levels = &view->desc.TextureCube.MipLevels; first = s.TextureCube.MostDetailedMip; break;
            case D3D11_SRV_DIMENSION_TEXTURECUBEARRAY: levels = &view->desc.TextureCubeArray.MipLevels; first = s.TextureCubeArray.MostDetailedMip; break; default: break; }
        if (levels && *levels == ~0u) *levels = c->mips > first ? c->mips - first : 1;
    } view->Of(r, c); view->stencil = plane == 1;
    switch (s.ViewDimension) {
    case D3D11_SRV_DIMENSION_BUFFER: case D3D11_SRV_DIMENSION_BUFFEREX: {
        Buffer* b = static_cast<Buffer*>(static_cast<ID3D11Buffer*>(r)); view->buffer = b; v.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        if (b->kind != Buffer::kGpu) { N11_TODO("a resource view of a buffer that is not in GPU memory"); }
        UINT first = s.ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX ? s.BufferEx.FirstElement : s.Buffer.FirstElement, count = s.ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX ? s.BufferEx.NumElements : s.Buffer.NumElements;
        v.Buffer.FirstElement = first; v.Buffer.NumElements = count;
        if (s.ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX && (s.BufferEx.Flags & D3D11_BUFFEREX_SRV_FLAG_RAW)) { v.Format = DXGI_FORMAT_R32_TYPELESS; v.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW; }
        else if (b->desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) { v.Format = DXGI_FORMAT_UNKNOWN; v.Buffer.StructureByteStride = b->desc.StructureByteStride; }
        view->range.all = true; break; }
    case D3D11_SRV_DIMENSION_TEXTURE1D: v.Texture1D.MostDetailedMip = s.Texture1D.MostDetailedMip; v.Texture1D.MipLevels = s.Texture1D.MipLevels; SetRange(view->range, c, s.Texture1D.MostDetailedMip, s.Texture1D.MipLevels, 0, ~0u, 0); break;
    case D3D11_SRV_DIMENSION_TEXTURE1DARRAY: v.Texture1DArray.MostDetailedMip = s.Texture1DArray.MostDetailedMip; v.Texture1DArray.MipLevels = s.Texture1DArray.MipLevels; v.Texture1DArray.FirstArraySlice = s.Texture1DArray.FirstArraySlice; v.Texture1DArray.ArraySize = s.Texture1DArray.ArraySize;
        SetRange(view->range, c, s.Texture1DArray.MostDetailedMip, s.Texture1DArray.MipLevels, s.Texture1DArray.FirstArraySlice, s.Texture1DArray.ArraySize, 0); break;
    case D3D11_SRV_DIMENSION_TEXTURE2D: v.Texture2D.MostDetailedMip = s.Texture2D.MostDetailedMip; v.Texture2D.MipLevels = s.Texture2D.MipLevels; v.Texture2D.PlaneSlice = plane; SetRange(view->range, c, s.Texture2D.MostDetailedMip, s.Texture2D.MipLevels, 0, ~0u, plane); break;
    case D3D11_SRV_DIMENSION_TEXTURE2DARRAY: v.Texture2DArray.MostDetailedMip = s.Texture2DArray.MostDetailedMip; v.Texture2DArray.MipLevels = s.Texture2DArray.MipLevels; v.Texture2DArray.FirstArraySlice = s.Texture2DArray.FirstArraySlice; v.Texture2DArray.ArraySize = s.Texture2DArray.ArraySize; v.Texture2DArray.PlaneSlice = plane;
        SetRange(view->range, c, s.Texture2DArray.MostDetailedMip, s.Texture2DArray.MipLevels, s.Texture2DArray.FirstArraySlice, s.Texture2DArray.ArraySize, plane); break;
    case D3D11_SRV_DIMENSION_TEXTURE2DMS: SetRange(view->range, c, 0, 1, 0, ~0u, plane); break;
    case D3D11_SRV_DIMENSION_TEXTURE2DMSARRAY: v.Texture2DMSArray.FirstArraySlice = s.Texture2DMSArray.FirstArraySlice; v.Texture2DMSArray.ArraySize = s.Texture2DMSArray.ArraySize; SetRange(view->range, c, 0, 1, s.Texture2DMSArray.FirstArraySlice, s.Texture2DMSArray.ArraySize, plane); break;
    case D3D11_SRV_DIMENSION_TEXTURE3D: v.Texture3D.MostDetailedMip = s.Texture3D.MostDetailedMip; v.Texture3D.MipLevels = s.Texture3D.MipLevels; SetRange(view->range, c, s.Texture3D.MostDetailedMip, s.Texture3D.MipLevels, 0, ~0u, 0); break;
    case D3D11_SRV_DIMENSION_TEXTURECUBE: v.TextureCube.MostDetailedMip = s.TextureCube.MostDetailedMip; v.TextureCube.MipLevels = s.TextureCube.MipLevels; SetRange(view->range, c, s.TextureCube.MostDetailedMip, s.TextureCube.MipLevels, 0, 6, 0); break;
    case D3D11_SRV_DIMENSION_TEXTURECUBEARRAY: v.TextureCubeArray.MostDetailedMip = s.TextureCubeArray.MostDetailedMip; v.TextureCubeArray.MipLevels = s.TextureCubeArray.MipLevels; v.TextureCubeArray.First2DArrayFace = s.TextureCubeArray.First2DArrayFace; v.TextureCubeArray.NumCubes = s.TextureCubeArray.NumCubes;
        SetRange(view->range, c, s.TextureCubeArray.MostDetailedMip, s.TextureCubeArray.MipLevels, s.TextureCubeArray.First2DArrayFace, s.TextureCubeArray.NumCubes * 6, 0); break;
    default: view->Release(); return E_INVALIDARG;
    }
    view->handle = core.srvPool.Alloc(); core.d12->CreateShaderResourceView(c->r.res.Get(), &v, view->handle);
    if (g_checks && FAILED(core.d12->GetDeviceRemovedReason())) { static std::atomic<bool> said{ false }; if (!said.exchange(true)) Log("native: the device was lost creating a resource view: view format %d dimension %d, resource dimension %d format %d %ux%u mips %u array %u samples %u bind 0x%x usage %d, has resource %d", (int)v.Format, (int)v.ViewDimension, (int)c->dim, (int)c->format, c->width, c->height, c->mips, c->array, c->samples, c->bind, (int)c->usage, (int)(c->r.res != nullptr)); }
    *out = view; return S_OK;
}
inline HRESULT STDMETHODCALLTYPE DeviceCom::CreateUnorderedAccessView(ID3D11Resource* r, const D3D11_UNORDERED_ACCESS_VIEW_DESC* desc, ID3D11UnorderedAccessView** out)
{
    ResourceCore* c = CoreOf(r); if (!c) return E_INVALIDARG; if (!out) return S_FALSE; CheckAlive(&core, "start of unordered-access view creation");
    D3D11_UNORDERED_ACCESS_VIEW_DESC s = {};
    if (desc) s = *desc;
    else { s.Format = TypedOf(c->format); if (c->dim == D3D11_RESOURCE_DIMENSION_BUFFER) { Buffer* b = static_cast<Buffer*>(static_cast<ID3D11Buffer*>(r)); s.ViewDimension = D3D11_UAV_DIMENSION_BUFFER; s.Buffer.NumElements = b->desc.StructureByteStride ? b->desc.ByteWidth / b->desc.StructureByteStride : b->desc.ByteWidth / 4; }
           else if (c->dim == D3D11_RESOURCE_DIMENSION_TEXTURE3D) { s.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D; s.Texture3D.WSize = ~0u; } else if (c->dim == D3D11_RESOURCE_DIMENSION_TEXTURE1D) { if (c->array > 1) { s.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE1DARRAY; s.Texture1DArray.ArraySize = c->array; } else s.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE1D; } else if (c->array > 1) { s.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY; s.Texture2DArray.ArraySize = c->array; } else s.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D; }
    D3D12_UNORDERED_ACCESS_VIEW_DESC v = {}; v.Format = s.Format; v.ViewDimension = (D3D12_UAV_DIMENSION)s.ViewDimension;
    UnorderedAccessView* view = new UnorderedAccessView(&core); view->desc = s; view->Of(r, c);
    switch (s.ViewDimension) {
    case D3D11_UAV_DIMENSION_BUFFER: {
        Buffer* b = static_cast<Buffer*>(static_cast<ID3D11Buffer*>(r)); view->buffer = b; v.Buffer.FirstElement = s.Buffer.FirstElement; v.Buffer.NumElements = s.Buffer.NumElements;
        if (s.Buffer.Flags & D3D11_BUFFER_UAV_FLAG_RAW) { v.Format = DXGI_FORMAT_R32_TYPELESS; v.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW; }
        else if (b->desc.MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED) { v.Format = DXGI_FORMAT_UNKNOWN; v.Buffer.StructureByteStride = b->desc.StructureByteStride; }
        if ((s.Buffer.Flags & (D3D11_BUFFER_UAV_FLAG_APPEND | D3D11_BUFFER_UAV_FLAG_COUNTER)) && v.Buffer.StructureByteStride) {   // the hidden count: 4 bytes in a buffer of the view's own
            D3D12_HEAP_PROPERTIES hp = HeapProps(D3D12_HEAP_TYPE_DEFAULT); D3D12_RESOURCE_DESC cd = BufferDesc12(16, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
            HRESULT hr = core.d12->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &cd, D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&view->counter.res));
            if (FAILED(Seen(&core, hr, "unordered-access view creation"))) { Log("native: counter of an unordered-access view -> 0x%08lx", hr); view->Release(); return hr; }
        }
        if (v.Format == DXGI_FORMAT_UNKNOWN || (v.Buffer.Flags & D3D12_BUFFER_UAV_FLAG_RAW)) {   // for clears: the same bytes as 32-bit integers
            D3D12_UNORDERED_ACCESS_VIEW_DESC w = {}; w.Format = DXGI_FORMAT_R32_UINT; w.ViewDimension = D3D12_UAV_DIMENSION_BUFFER; const UINT64 words = v.Buffer.StructureByteStride ? v.Buffer.StructureByteStride / 4 : 1;
            w.Buffer.FirstElement = v.Buffer.FirstElement * words; w.Buffer.NumElements = (UINT)(v.Buffer.NumElements * words);
            view->clearHandle = core.srvPool.Alloc(); core.d12->CreateUnorderedAccessView(c->r.res.Get(), nullptr, &w, view->clearHandle);
        }
        view->range.all = true; break; }
    case D3D11_UAV_DIMENSION_TEXTURE1D: v.Texture1D.MipSlice = s.Texture1D.MipSlice; SetRange(view->range, c, s.Texture1D.MipSlice, 1, 0, ~0u, 0); break;
    case D3D11_UAV_DIMENSION_TEXTURE1DARRAY: v.Texture1DArray.MipSlice = s.Texture1DArray.MipSlice; v.Texture1DArray.FirstArraySlice = s.Texture1DArray.FirstArraySlice; v.Texture1DArray.ArraySize = s.Texture1DArray.ArraySize; SetRange(view->range, c, s.Texture1DArray.MipSlice, 1, s.Texture1DArray.FirstArraySlice, s.Texture1DArray.ArraySize, 0); break;
    case D3D11_UAV_DIMENSION_TEXTURE2D: v.Texture2D.MipSlice = s.Texture2D.MipSlice; SetRange(view->range, c, s.Texture2D.MipSlice, 1, 0, ~0u, 0); break;
    case D3D11_UAV_DIMENSION_TEXTURE2DARRAY: v.Texture2DArray.MipSlice = s.Texture2DArray.MipSlice; v.Texture2DArray.FirstArraySlice = s.Texture2DArray.FirstArraySlice; v.Texture2DArray.ArraySize = s.Texture2DArray.ArraySize; SetRange(view->range, c, s.Texture2DArray.MipSlice, 1, s.Texture2DArray.FirstArraySlice, s.Texture2DArray.ArraySize, 0); break;
    case D3D11_UAV_DIMENSION_TEXTURE3D: v.Texture3D.MipSlice = s.Texture3D.MipSlice; v.Texture3D.FirstWSlice = s.Texture3D.FirstWSlice; v.Texture3D.WSize = s.Texture3D.WSize; SetRange(view->range, c, s.Texture3D.MipSlice, 1, 0, ~0u, 0); break;
    default: view->Release(); return E_INVALIDARG;
    }
    view->handle = core.srvPool.Alloc(); core.d12->CreateUnorderedAccessView(c->r.res.Get(), view->counter.res.Get(), &v, view->handle);
    if (g_checks && FAILED(core.d12->GetDeviceRemovedReason())) { static std::atomic<bool> said{ false }; if (!said.exchange(true)) Log("native: the device was lost creating a unordered-access view: view format %d dimension %d, resource dimension %d format %d %ux%u mips %u array %u samples %u bind 0x%x usage %d, has resource %d", (int)v.Format, (int)v.ViewDimension, (int)c->dim, (int)c->format, c->width, c->height, c->mips, c->array, c->samples, c->bind, (int)c->usage, (int)(c->r.res != nullptr)); }
    *out = view; return S_OK;
}
inline HRESULT STDMETHODCALLTYPE DeviceCom::CreateRenderTargetView(ID3D11Resource* r, const D3D11_RENDER_TARGET_VIEW_DESC* desc, ID3D11RenderTargetView** out)
{
    ResourceCore* c = CoreOf(r); if (!c) return E_INVALIDARG; if (!out) return S_FALSE; CheckAlive(&core, "start of target view creation");
    D3D11_RENDER_TARGET_VIEW_DESC s = {};
    if (desc) s = *desc;
    else { s.Format = TypedOf(c->format); if (c->dim == D3D11_RESOURCE_DIMENSION_TEXTURE3D) { s.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D; s.Texture3D.WSize = ~0u; } else if (c->dim == D3D11_RESOURCE_DIMENSION_TEXTURE1D) { if (c->array > 1) { s.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE1DARRAY; s.Texture1DArray.ArraySize = c->array; } else s.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE1D; } else if (c->samples > 1) s.ViewDimension = c->array > 1 ? D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY : D3D11_RTV_DIMENSION_TEXTURE2DMS;
           else if (c->array > 1) { s.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY; s.Texture2DArray.ArraySize = c->array; } else s.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D; if (s.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY) s.Texture2DMSArray.ArraySize = c->array; }
    if (s.Format == DXGI_FORMAT_UNKNOWN) s.Format = TypedOf(c->format);
    D3D12_RENDER_TARGET_VIEW_DESC v = {}; v.Format = s.Format; v.ViewDimension = (D3D12_RTV_DIMENSION)s.ViewDimension; UINT mip = 0;
    RenderTargetView* view = new RenderTargetView(&core); view->desc = s; view->Of(r, c); view->format = s.Format;
    switch (s.ViewDimension) {
    case D3D11_RTV_DIMENSION_TEXTURE1D: mip = v.Texture1D.MipSlice = s.Texture1D.MipSlice; SetRange(view->range, c, mip, 1, 0, ~0u, 0); break;
    case D3D11_RTV_DIMENSION_TEXTURE1DARRAY: mip = v.Texture1DArray.MipSlice = s.Texture1DArray.MipSlice; v.Texture1DArray.FirstArraySlice = s.Texture1DArray.FirstArraySlice; v.Texture1DArray.ArraySize = s.Texture1DArray.ArraySize; SetRange(view->range, c, mip, 1, s.Texture1DArray.FirstArraySlice, s.Texture1DArray.ArraySize, 0); break;
    case D3D11_RTV_DIMENSION_TEXTURE2D: mip = v.Texture2D.MipSlice = s.Texture2D.MipSlice; SetRange(view->range, c, mip, 1, 0, 1, 0); break;
    case D3D11_RTV_DIMENSION_TEXTURE2DARRAY: mip = v.Texture2DArray.MipSlice = s.Texture2DArray.MipSlice; v.Texture2DArray.FirstArraySlice = s.Texture2DArray.FirstArraySlice; v.Texture2DArray.ArraySize = s.Texture2DArray.ArraySize; SetRange(view->range, c, mip, 1, s.Texture2DArray.FirstArraySlice, s.Texture2DArray.ArraySize, 0); break;
    case D3D11_RTV_DIMENSION_TEXTURE2DMS: SetRange(view->range, c, 0, 1, 0, 1, 0); break;
    case D3D11_RTV_DIMENSION_TEXTURE2DMSARRAY: v.Texture2DMSArray.FirstArraySlice = s.Texture2DMSArray.FirstArraySlice; v.Texture2DMSArray.ArraySize = s.Texture2DMSArray.ArraySize; SetRange(view->range, c, 0, 1, s.Texture2DMSArray.FirstArraySlice, s.Texture2DMSArray.ArraySize, 0); break;
    case D3D11_RTV_DIMENSION_TEXTURE3D: mip = v.Texture3D.MipSlice = s.Texture3D.MipSlice; v.Texture3D.FirstWSlice = s.Texture3D.FirstWSlice; v.Texture3D.WSize = s.Texture3D.WSize; SetRange(view->range, c, mip, 1, 0, ~0u, 0); break;
    default: view->Release(); return E_INVALIDARG;
    }
    view->width = c->width >> mip ? c->width >> mip : 1; view->height = c->height >> mip ? c->height >> mip : 1;
    view->handle = core.rtvPool.Alloc(); core.d12->CreateRenderTargetView(c->r.res.Get(), &v, view->handle);
    if (g_checks && FAILED(core.d12->GetDeviceRemovedReason())) { static std::atomic<bool> said{ false }; if (!said.exchange(true)) Log("native: the device was lost creating a target view: view format %d dimension %d, resource dimension %d format %d %ux%u mips %u array %u samples %u bind 0x%x usage %d, has resource %d", (int)v.Format, (int)v.ViewDimension, (int)c->dim, (int)c->format, c->width, c->height, c->mips, c->array, c->samples, c->bind, (int)c->usage, (int)(c->r.res != nullptr)); }
    *out = view; return S_OK;
}
inline HRESULT STDMETHODCALLTYPE DeviceCom::CreateDepthStencilView(ID3D11Resource* r, const D3D11_DEPTH_STENCIL_VIEW_DESC* desc, ID3D11DepthStencilView** out)
{
    ResourceCore* c = CoreOf(r); if (!c) return E_INVALIDARG; if (!out) return S_FALSE; CheckAlive(&core, "start of depth view creation");
    D3D11_DEPTH_STENCIL_VIEW_DESC s = {};
    if (desc) s = *desc;
    else { s.ViewDimension = c->samples > 1 ? (c->array > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY : D3D11_DSV_DIMENSION_TEXTURE2DMS) : c->array > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DARRAY : D3D11_DSV_DIMENSION_TEXTURE2D; if (c->array > 1) { s.Texture2DArray.ArraySize = c->array; } }
    s.Format = DepthFormatOf(s.Format == DXGI_FORMAT_UNKNOWN ? c->format : s.Format);
    D3D12_DEPTH_STENCIL_VIEW_DESC v = {}; v.Format = s.Format; v.ViewDimension = (D3D12_DSV_DIMENSION)s.ViewDimension; UINT mip = 0;
    DepthStencilView* view = new DepthStencilView(&core); view->desc = s; view->Of(r, c); view->format = s.Format;
    view->readOnlyDepth = (s.Flags & D3D11_DSV_READ_ONLY_DEPTH) != 0; view->readOnlyStencil = (s.Flags & D3D11_DSV_READ_ONLY_STENCIL) != 0 || !HasStencil(s.Format);
    if (view->readOnlyDepth) v.Flags |= D3D12_DSV_FLAG_READ_ONLY_DEPTH; if ((s.Flags & D3D11_DSV_READ_ONLY_STENCIL) && HasStencil(s.Format)) v.Flags |= D3D12_DSV_FLAG_READ_ONLY_STENCIL;
    switch (s.ViewDimension) {
    case D3D11_DSV_DIMENSION_TEXTURE1D: mip = v.Texture1D.MipSlice = s.Texture1D.MipSlice; SetRange(view->range, c, mip, 1, 0, ~0u, 0); break;
    case D3D11_DSV_DIMENSION_TEXTURE2D: mip = v.Texture2D.MipSlice = s.Texture2D.MipSlice; SetRange(view->range, c, mip, 1, 0, 1, 0); break;
    case D3D11_DSV_DIMENSION_TEXTURE2DARRAY: mip = v.Texture2DArray.MipSlice = s.Texture2DArray.MipSlice; v.Texture2DArray.FirstArraySlice = s.Texture2DArray.FirstArraySlice; v.Texture2DArray.ArraySize = s.Texture2DArray.ArraySize; SetRange(view->range, c, mip, 1, s.Texture2DArray.FirstArraySlice, s.Texture2DArray.ArraySize, 0); break;
    case D3D11_DSV_DIMENSION_TEXTURE2DMS: SetRange(view->range, c, 0, 1, 0, 1, 0); break;
    case D3D11_DSV_DIMENSION_TEXTURE2DMSARRAY: v.Texture2DMSArray.FirstArraySlice = s.Texture2DMSArray.FirstArraySlice; v.Texture2DMSArray.ArraySize = s.Texture2DMSArray.ArraySize; SetRange(view->range, c, 0, 1, s.Texture2DMSArray.FirstArraySlice, s.Texture2DMSArray.ArraySize, 0); break;
    default: view->Release(); return E_INVALIDARG;
    }
    // the range covers the depth plane; the draw path adds the stencil plane itself
    view->range.all = view->range.mip0 == 0 && view->range.mipCount == c->mips && view->range.slice0 == 0 && view->range.sliceCount == c->array;
    view->width = c->width >> mip ? c->width >> mip : 1; view->height = c->height >> mip ? c->height >> mip : 1;
    view->handle = core.dsvPool.Alloc(); core.d12->CreateDepthStencilView(c->r.res.Get(), &v, view->handle);
    if (v.Flags) { v.Flags = D3D12_DSV_FLAG_NONE; view->writeHandle = core.dsvPool.Alloc(); core.d12->CreateDepthStencilView(c->r.res.Get(), &v, view->writeHandle); }
    if (g_checks && FAILED(core.d12->GetDeviceRemovedReason())) { static std::atomic<bool> said{ false }; if (!said.exchange(true)) Log("native: the device was lost creating a depth view: view format %d dimension %d, resource dimension %d format %d %ux%u mips %u array %u samples %u bind 0x%x usage %d, has resource %d", (int)v.Format, (int)v.ViewDimension, (int)c->dim, (int)c->format, c->width, c->height, c->mips, c->array, c->samples, c->bind, (int)c->usage, (int)(c->r.res != nullptr)); }
    *out = view; return S_OK;
}

// =====================================================================================================================
// the swap chain: the game draws into a texture of its own ("buffer 0"); Present copies it to the real back buffer
// =====================================================================================================================
// A present hook (frame generation, rhi\fg, set through N11_SetPresentHook; null unless F4RHI_FG is on): when set and
// answering anything but S_FALSE it has taken the caller's picture (parked: in the common state once the open list is
// submitted) and presents it itself, on a thread of its own; the layer then neither copies nor presents, and the
// answer stands in for Present's (a device loss seen by the presenting thread comes back here on a later frame and is
// reported as any other). S_FALSE: not taken, the layer presents as before. The resize hook is called with phase 0
// before the real buffers are let go of (it waits for its presents and lets go of its own references), with 1 and
// the new size once there are buffers again, and with 2 when the swap chain is released (it stops its thread).
// F4RHI_NOPRESENT=1 and the hook exclude each other: with that switch the hook is not called.
inline HRESULT (*g_presentHook)(ID3D12Resource* picture, UINT sync) = nullptr;
inline void (*g_presentBegin)() = nullptr;   // called first thing in every Present, on the presenting thread (N11_SetPresentBegin)
inline void (*g_resizeHook)(int phase, UINT width, UINT height) = nullptr;
// HDR output (n11_hdr.h; N11_SetHdr): what was asked for before the swap chain is made, and the caller's pass that turns
// the float back buffer into the swap chain's encoding at the start of every Present.
inline int g_hdrWant = 0;
inline void (*g_presentEncode)(ID3D11Texture2D* back, ID3D11Texture2D* encoded) = nullptr;
// The display the window is mostly on, as DXGI describes it now. Read only.
inline bool HdrProbe(IDXGIFactory* factory, HWND window, N11HdrInfo* info)
{
    HMONITOR want = MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST); ComPtr<IDXGIAdapter> a;
    for (UINT i = 0; factory && factory->EnumAdapters(i, &a) == S_OK; ++i, a.Reset()) {
        ComPtr<IDXGIOutput> o;
        for (UINT k = 0; a->EnumOutputs(k, &o) == S_OK; ++k, o.Reset()) {
            ComPtr<IDXGIOutput6> o6; DXGI_OUTPUT_DESC1 d = {};
            if (FAILED(o.As(&o6)) || FAILED(o6->GetDesc1(&d)) || d.Monitor != want) continue;
            info->outputFound = 1; info->colorSpace = (int)d.ColorSpace; info->bitsPerColor = (int)d.BitsPerColor; info->minNits = d.MinLuminance; info->maxNits = d.MaxLuminance; info->maxFullFrameNits = d.MaxFullFrameLuminance;
            wcsncpy_s(info->device, d.DeviceName, _TRUNCATE); return true;
        }
    }
    return false;
}
struct SwapChain final : IDXGISwapChain {
    std::atomic<ULONG> refs{ 1 }; DeviceCom* device; ComPtr<IDXGISwapChain3> real; ComPtr<IDXGIFactory2> factory; DXGI_SWAP_CHAIN_DESC desc = {}; PrivateData priv;
    Texture2D* back = nullptr; Texture2D* encoded = nullptr; int hdr = 0; N11HdrInfo hdrInfo = {}; std::vector<std::unique_ptr<Res>> buffers; bool tearing = false; UINT presents = 0; double presentMs = 0;
    ComPtr<ID3D12InfoQueue> infoQueue; bool infoAsked = false; int infoPrinted = 0; UINT64 sent[2] = {};   // sent: with F4RHI_NOPRESENT, the fence values of the last two frames

    // After the real swap chain exists: its colour space, or the way back to the caller's format when the system
    // refuses the encoding (then nothing of HDR remains).
    HRESULT HdrColourSpace(DXGI_FORMAT callerFormat)
    {
        if (!hdr) return S_OK;
        const DXGI_COLOR_SPACE_TYPE cs = hdr == 2 ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 : DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020; UINT support = 0;
        HRESULT hr = real->CheckColorSpaceSupport(cs, &support);
        if (SUCCEEDED(hr) && !(support & DXGI_SWAP_CHAIN_COLOR_SPACE_SUPPORT_FLAG_PRESENT)) hr = DXGI_ERROR_UNSUPPORTED;
        if (SUCCEEDED(hr)) hr = real->SetColorSpace1(cs);
        if (SUCCEEDED(hr)) { DXGI_SWAP_CHAIN_DESC1 d; real->GetDesc1(&d); hdrInfo.mode = hdr; hdrInfo.format = (unsigned)d.Format; Log("native: HDR output: swap chain format %d, colour space %d set", (int)d.Format, (int)cs); return S_OK; }
        Log("native: HDR output: colour space %d refused (0x%08lx, support 0x%x): back to the caller's format %d", (int)cs, hr, support, (int)callerFormat);
        DXGI_SWAP_CHAIN_DESC1 d; real->GetDesc1(&d); hdr = 0; hdrInfo.mode = 0;
        hr = real->ResizeBuffers(d.BufferCount, d.Width, d.Height, callerFormat, d.Flags); hdrInfo.format = (unsigned)callerFormat; return hr;
    }
    HRESULT MakeBuffers()
    {
        buffers.clear(); DXGI_SWAP_CHAIN_DESC1 d; real->GetDesc1(&d);
        for (UINT i = 0; i < d.BufferCount; ++i) { auto r = std::make_unique<Res>(); HRESULT hr = real->GetBuffer(i, IID_PPV_ARGS(&r->res)); if (FAILED(hr)) return hr; r->state = D3D12_RESOURCE_STATE_PRESENT; buffers.push_back(std::move(r)); }
        D3D11_TEXTURE2D_DESC t = {}; t.Width = d.Width; t.Height = d.Height; t.MipLevels = 1; t.ArraySize = 1; t.Format = hdr ? DXGI_FORMAT_R16G16B16A16_FLOAT : desc.BufferDesc.Format; t.SampleDesc.Count = 1; t.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE; if (desc.BufferUsage & DXGI_USAGE_UNORDERED_ACCESS) t.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;   // HDR output: the caller draws into a float texture (n11_hdr.h)
        ID3D11Texture2D* made = nullptr; HRESULT hr = device->CreateTexture2D(&t, nullptr, &made); if (FAILED(hr)) return hr;
        back = static_cast<Texture2D*>(made); back->Pin(); made->Release();   // the swap chain's hold, which the caller does not see
        if (hdr) {   // the picture in the swap chain's own encoding, written by g_presentEncode and copied to the real buffer
            D3D11_TEXTURE2D_DESC e = t; e.Format = d.Format; e.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE; made = nullptr; if (FAILED(hr = device->CreateTexture2D(&e, nullptr, &made))) return hr;
            encoded = static_cast<Texture2D*>(made); encoded->Pin(); made->Release(); g_hdrBack = &back->core;
        }
        desc.BufferDesc.Width = d.Width; desc.BufferDesc.Height = d.Height; return S_OK;
    }
    void DropBack() { if (back) { if (g_hdrBack.load() == &back->core) g_hdrBack = nullptr; back->Unpin(); back = nullptr; } if (encoded) { encoded->Unpin(); encoded = nullptr; } }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override
    {
        if (!out) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDXGIObject) || riid == __uuidof(IDXGIDeviceSubObject) || riid == __uuidof(IDXGISwapChain)) { *out = this; AddRef(); return S_OK; }
        { static std::atomic<int> said{ 0 }; if (said++ < 8) Log("native: swap chain asked for interface %08lx-%04x-%04x (not provided)", riid.Data1, riid.Data2, riid.Data3); }
        *out = nullptr; return E_NOINTERFACE;
    }
    ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
    // The caller is done with it (the game: at exit): what the pipeline cache still holds goes to disk, and the real swap
    // chain is released once the GPU has finished every list that names its buffers.
    ULONG STDMETHODCALLTYPE Release() override
    {
        ULONG r = --refs; if (r) return r;
        Device* core = &device->core; core->psoCache.Flush(3000);
        if (!ShuttingDown()) { device->immediate->Submit(true); if (g_resizeHook) g_resizeHook(2, 0, 0); DropBack(); buffers.clear(); real.Reset(); delete this; }
        if (!--core->holds) DeviceUnheld(core);
        return 0;
    }
    HRESULT STDMETHODCALLTYPE SetPrivateData(REFGUID g, UINT size, const void* data) override { return priv.Set(g, size, data, nullptr, false); }
    HRESULT STDMETHODCALLTYPE SetPrivateDataInterface(REFGUID g, const IUnknown* u) override { return priv.Set(g, 0, nullptr, const_cast<IUnknown*>(u), true); }
    HRESULT STDMETHODCALLTYPE GetPrivateData(REFGUID g, UINT* size, void* data) override { return priv.Get(g, size, data); }
    HRESULT STDMETHODCALLTYPE GetParent(REFIID riid, void** out) override { return factory->QueryInterface(riid, out); }
    HRESULT STDMETHODCALLTYPE GetDevice(REFIID riid, void** out) override { return device->QueryInterface(riid, out); }
    HRESULT STDMETHODCALLTYPE Present(UINT sync, UINT flags) override
    {
        if (flags & DXGI_PRESENT_TEST) return S_OK;
        if (!planHolding && device->core.psoPlan.Holding()) PlanHold();   // F4RHI_PSOPLAN: the first launch's compile, behind a progress bar
        if (g_presentBegin) g_presentBegin(); LoadTimed timed(kLsPresents, kLsPresentTicks, kLsPresents);
        Context* c = device->immediate; if (!back || buffers.empty()) return DXGI_ERROR_INVALID_CALL;   // a resize failed and left no buffers
        // HDR output: the float picture is encoded for the swap chain by the caller's pass (draws through this context);
        // what is presented is then that texture. Without such a pass there is nothing that could be copied: the frame is
        // presented as the buffer is.
        Texture2D* shown = back; bool nothing = false;
        if (hdr) { if (g_presentEncode && encoded) { g_presentEncode(back, encoded); shown = encoded; } else { nothing = true; static bool said = false; if (!said) { said = true; Log("native: HDR output is on but no encoding pass was given (N11_SetHdr): the picture is not shown"); } } }
        if (FAILED(c->Open())) { HRESULT lost = device->core.d12->GetDeviceRemovedReason(); if (FAILED(lost)) ReportLoss(&device->core, "present"); return FAILED(lost) ? lost : E_FAIL; }
        if (c->prof) c->ProfFrame();   // F4RHI_GPUPROF: the frame's timestamps are resolved by the list that is open now
        // F4RHI_NOPRESENT=1 (unattended test runs on a machine whose display is off): the frame is rendered and copied to
        // the swap chain's buffer but not presented, since a present with no active display waits about two seconds.
        // The frame from two presents ago is waited for instead, so the processor cannot run ahead of the graphics card.
        static int noPresent = -1; if (noPresent < 0) { char e[8]; noPresent = GetEnvironmentVariableA("F4RHI_NOPRESENT", e, sizeof e) && e[0] == '1' ? 1 : 0; if (noPresent) Log("native: frames are not presented (F4RHI_NOPRESENT); frame times leave out the present"); }
        LARGE_INTEGER pq0 = {}, pq1, pqf; HRESULT hr = S_OK, taken = S_FALSE;
        if (g_presentHook && !noPresent && !nothing) {
            shown->core.r.parked = true; c->RequireAll(&shown->core.r, D3D12_RESOURCE_STATE_COMMON);   // as N11_Park
            c->Submit();                                                                             // the frame's last list reaches the queue before the hook's
            CheckAlive(&device->core, "before present"); QueryPerformanceCounter(&pq0);
            { hitch::Scope hs(hitch::kFg); subq::Flush(); taken = g_presentHook(shown->core.r.res.Get(), sync); }
            if (taken == S_FALSE && FAILED(c->Open())) return E_FAIL;                                // not taken after all: a list for the copy below
        }
        if (taken == S_FALSE) {
        Res* target = buffers[real->GetCurrentBackBufferIndex()].get();
        if (!nothing) { c->RequireAll(&shown->core.r, D3D12_RESOURCE_STATE_COPY_SOURCE); c->RequireAll(target, D3D12_RESOURCE_STATE_COPY_DEST);
        c->rec->list->CopyResource(target->res.Get(), shown->core.r.res.Get());
        c->RequireAll(target, D3D12_RESOURCE_STATE_PRESENT); }
        c->Submit();
        CheckAlive(&device->core, "before present"); QueryPerformanceCounter(&pq0);
        if (noPresent) { device->core.WaitFor(sent[presents & 1]); sent[presents & 1] = device->core.fenceValue; }
        else { hitch::Scope hs(hitch::kPresent); subq::Flush(); hr = real->Present(sync, (!sync && tearing) ? DXGI_PRESENT_ALLOW_TEARING : 0); }
        } else hr = taken;   // the hook presents: the time measured below is the time inside it (recording its list, and any holding back)
        QueryPerformanceCounter(&pq1); QueryPerformanceFrequency(&pqf); presentMs += (pq1.QuadPart - pq0.QuadPart) * 1000.0 / pqf.QuadPart; CheckAlive(&device->core, "after present");
        {   // with the Direct3D 12 debug layer on (F4RHI_D3D12_DEBUG=1): its messages go to the log, the first 400
            ComPtr<ID3D12InfoQueue>& iq = infoQueue; bool& asked = infoAsked; int& printed = infoPrinted;
            if (!asked) { asked = true; device->core.d12.As(&iq); }
            if (iq) { UINT64 n = iq->GetNumStoredMessages(); for (UINT64 i = 0; i < n && printed < 400; ++i) { SIZE_T len = 0; iq->GetMessage(i, nullptr, &len); std::vector<char> buf(len); auto* m = reinterpret_cast<D3D12_MESSAGE*>(buf.data()); if (SUCCEEDED(iq->GetMessage(i, m, &len))) { ++printed; Log("d3d12 [frame %u]: %.900s", presents, m->pDescription); } } iq->ClearStoredMessages(); }
            if (IsLoss(hr)) ReportLoss(&device->core, "present");
        }
        ++device->core.frame; device->core.Collect(); device->core.PsoPairsKick(); device->core.PsoPlanKick();
        if ((presents % 600) == 599 && device->core.psoPlan.on) { std::lock_guard<std::mutex> hold(device->core.psoLock); device->core.psoPlan.Summary("so far"); }
        if ((++presents % 600) == 0) { Log("native: Present itself took %.2f ms a frame over the last 600%s", presentMs / 600, taken == S_FALSE ? "" : " (inside the present hook: frame generation presents on its own thread)"); presentMs = 0; } if ((presents % 600) == 0) Log("native: frame %u: %llu draws and %llu submits so far, %ld pipelines (%.0f ms creating them), upload memory %.0f MB, %u sampler tables, %llu state changes", presents, c->statDraws, c->statSubmits, device->core.psoCreated, device->core.psoMs, device->core.upload.bytes / 1048576.0, device->core.samplerTables, c->statBarriers); if ((presents % 600) == 0) { static unsigned long long was = 0, wasB = 0, wasH = 0; const unsigned long long n = g_paddedCopies.load(), b = g_paddedBytes.load(), h = g_paddedHits.load(); if (n) Log("native: constant buffers bound as a zero-padded copy over the last 600 frames: %.1f copies a frame, %.1f KB a frame; %.1f more a frame used a copy made earlier in the list", (n - was) / 600.0, (b - wasB) / 600.0 / 1024.0, (h - wasH) / 600.0); was = n; wasB = b; wasH = h; }
        if ((presents % 600) == 0) { double* s = subq::Steps(); LARGE_INTEGER f; QueryPerformanceFrequency(&f); const double k = 1000.0 / f.QuadPart / 600; Log("native: frame %u: submits, ms a frame: close %.3f, upload list %.3f, states %.3f, allocator for the transitions %.3f, recording them %.3f, hand over %.3f, rest %.3f; opening the next list: allocator %.3f, list %.3f; allocators given to deferred contexts again %llu", presents, s[0] * k, s[1] * k, s[2] * k, s[3] * k, s[4] * k, s[5] * k, s[6] * k, s[7] * k, s[8] * k, device->core.recycled); for (int i = 0; i < subq::kStCount; ++i) s[i] = 0; }
        if ((presents % 600) == 0 && subq::On()) { auto& q = subq::S(); Log("native: frame %u: submit thread, a frame over the last 600: %.1f tasks, %.2f ms of its time; callers waited %.3f ms for it to catch up (%.1f times); lists wanted back too early %.2f", presents, q.tasks.exchange(0) / 600.0, q.busyUs.exchange(0) / 6e5, q.flushUs.exchange(0) / 6e5, q.flushes.exchange(0) / 600.0, q.resets.exchange(0) / 600.0); }
        if ((presents % 600) == 0 && device->core.psoAsync) { Device& d = device->core; std::lock_guard<std::mutex> hold(d.psoLock); Log("native: frame %u: pipelines made by worker threads so far %ld in %.0f ms of their time (%ld failed; the latest was ready %.0f ms at most after its draw); %ld times the game's own shaders stood in meanwhile; %ld draws left out waiting", presents, d.psoAsyncMade, d.psoAsyncMs, d.psoAsyncFailed, d.psoAsyncLateMs, d.psoStoodIn, d.psoLeftOut); }
        if ((presents % 600) == 0 && ReleaseBudgetMs() > 0) { Device& d = device->core; size_t waiting; { std::lock_guard<std::mutex> hold(d.graveLock); waiting = d.graveyard.size(); } { std::lock_guard<std::mutex> hold(d.limboLock); waiting += d.limbo.size(); } Log("native: frame %u: released objects destroyed within %.1f ms a frame (F4RHI_RELEASEMS): %lld Direct3D 12 objects so far, %lld times the rest was left for the next frame, %zu waiting now", presents, ReleaseBudgetMs(), d.releasedTotal, d.releaseHeldBack, waiting); }
        if ((presents % 600) == 0) { Device& d = device->core; Log("native: frame %u: memory the layer holds, all of it charged to the process's commit: %s; heap pool %llu MB in %llu heaps (F4RHI_PLACED=2) or %llu MB in %llu heaps (F4RHI_PLACED=1); upload memory %llu MB; page of zeros %llu MB. Not in this list: the swap chain, the DLL's own Direct3D 12 resources (ray tracing structures and targets, DLSS, frame generation), pipelines and shaders", presents, AccountLine().c_str(), d.pool.heapBytes.load() >> 20, d.pool.heapsNow.load(), d.placed.heapsMade.load() * 64, d.placed.heapsMade.load(), (unsigned long long)d.upload.bytes >> 20, d.pool.zeroBytes.load() >> 20); }
        if ((presents % 600) == 0 && device->core.pool.On()) { Device& d = device->core; Log("native: frame %u: %s; upload pages made ahead %llu, on a calling thread %llu; released by the release thread %lld", presents, d.pool.Line().c_str(), d.upload.pagesAhead.load(), d.upload.pagesInline.load(), d.releasedByThread); }
        if ((presents % 600) == 0 && device->core.dxil) Log("native: frame %u: replacement shaders: %ld of %ld shaders created have one (%ld entries switched off, %ld refused); pipelines: %ld on DXIL, %ld on the originals because a stage had none, %ld refused by Direct3D 12 with DXIL and made from the originals", presents, g_shaders.matched.load(), g_shaders.seen.load(), g_shaders.off.load(), g_shaders.refused.load(), device->core.dxilPipelines, device->core.dxilPartial, device->core.dxilFallbacks);
        return hr;
    }
    // F4RHI_PSOPLAN (n11_plan.h): while the plan's pipelines are compiled for the first time, the caller's present does
    // not return. The picture the game last drew is presented again and again with a bar over it (how much of the plan
    // has been looked at) and two numbers in seven-segment figures (entries looked at, entries in all), drawn with
    // rectangle clears: no shader, no font, nothing that could itself need a pipeline. On the thread that owns the
    // window the message queue is looked at (not emptied), so that Windows does not call the window unresponsive.
    bool planHolding = false;
    void PlanBar(Context* c, RenderTargetView* v, long done, long total)
    {
        if (FAILED(c->Open())) return; c->Require(&v->core->r, v->range, v->core, D3D12_RESOURCE_STATE_RENDER_TARGET); ID3D12GraphicsCommandList* list = c->rec->list.Get();
        const LONG W = (LONG)desc.BufferDesc.Width, H = (LONG)desc.BufferDesc.Height; if (W < 64 || H < 64) return;
        const float dark[4] = { 0.02f, 0.02f, 0.02f, 1 }, rim[4] = { 0.35f, 0.35f, 0.35f, 1 }, lit[4] = { 0.85f, 0.85f, 0.85f, 1 };
        const LONG x0 = W / 4, x1 = W - W / 4, bh = H / 90 > 6 ? H / 90 : 6, y0 = H - H / 8, e = bh / 4 > 1 ? bh / 4 : 1;
        auto box = [&](LONG l, LONG t, LONG r, LONG b, const float* colour) { D3D12_RECT rc = { l < 0 ? 0 : l, t < 0 ? 0 : t, r > W ? W : r, b > H ? H : b }; if (rc.right > rc.left && rc.bottom > rc.top) list->ClearRenderTargetView(v->handle, colour, 1, &rc); };
        box(x0 - e, y0 - e, x1 + e, y0 + bh + e, rim); box(x0, y0, x1, y0 + bh, dark);
        if (total > 0) box(x0, y0, x0 + (LONG)((long long)(x1 - x0) * (done < total ? done : total) / total), y0 + bh, lit);
        // the figures: "done-total" above the bar's left end
        static const unsigned char segments[10] = { 0x3f, 0x06, 0x5b, 0x4f, 0x66, 0x6d, 0x7d, 0x07, 0x7f, 0x6f };   // bits: a top, b top right, c bottom right, d bottom, e bottom left, f top left, g middle
        char text[32]; snprintf(text, sizeof text, "%ld-%ld", done, total); const LONG dh = bh * 3, dw = dh / 2, t = dh / 8 > 1 ? dh / 8 : 1; LONG x = x0; const LONG y = y0 - e - dh - bh;
        box(x - t, y - t, x + (LONG)strlen(text) * (dw + 2 * t) + t, y + dh + t, dark);
        for (const char* ch = text; *ch; ++ch, x += dw + 2 * t) {
            const unsigned bits = *ch == '-' ? 0x40u : segments[*ch - '0'];
            if (bits & 0x01) box(x, y, x + dw, y + t, lit); if (bits & 0x02) box(x + dw - t, y, x + dw, y + dh / 2, lit); if (bits & 0x04) box(x + dw - t, y + dh / 2, x + dw, y + dh, lit); if (bits & 0x08) box(x, y + dh - t, x + dw, y + dh, lit);
            if (bits & 0x10) box(x, y + dh / 2, x + t, y + dh, lit); if (bits & 0x20) box(x, y, x + t, y + dh / 2, lit); if (bits & 0x40) box(x, y + dh / 2 - t / 2, x + dw, y + dh / 2 - t / 2 + t, lit);
        }
    }
    void PlanHold()
    {
        PsoPlan& plan = device->core.psoPlan; Context* c = device->immediate; planHolding = true; const ULONGLONG t0 = GetTickCount64(); ULONGLONG said = t0; long shown = 0;
        const bool mine = GetWindowThreadProcessId(desc.OutputWindow, nullptr) == GetCurrentThreadId(); Texture2D* drawn = nullptr; ID3D11RenderTargetView* view = nullptr;
        Log("native: pso plan: the picture is held while the plan's pipelines are compiled (%s; F4RHI_PSOPLAN_HOLD)", plan.capS > 0 ? "up to the limit set" : "no time limit");
        while (plan.Holding()) {
            const ULONGLONG now = GetTickCount64();
            if (plan.capS > 0 && (now - t0) > plan.capS * 1000) { plan.background = true; break; }
            if (drawn != back) { if (view) { view->Release(); view = nullptr; } drawn = back; if (back) device->CreateRenderTargetView(back, nullptr, &view); }
            if (view) PlanBar(c, static_cast<RenderTargetView*>(view), plan.examined.load(), plan.total.load());
            if (FAILED(Present(1, 0))) break; ++shown;
            if (mine) { MSG m; PeekMessageW(&m, nullptr, 0, 0, PM_NOREMOVE); }
            Sleep(25);
            if (now - said >= 5000) { said = now; Log("native: pso plan: held for %.0f s: %ld of %ld entries looked at, %ld pipelines compiled, %ld already there", (now - t0) / 1000.0, plan.examined.load(), plan.total.load(), plan.made.load(), plan.had.load()); }
        }
        if (view) view->Release(); planHolding = false;
        Log("native: pso plan: the picture was held for %.1f s (%ld presents of the bar); %s", (GetTickCount64() - t0) / 1000.0, shown, plan.state.load() == PsoPlan::kDone ? "the plan is through" : "the rest is compiled behind the game on fewer threads at low priority");
    }
    HRESULT STDMETHODCALLTYPE GetBuffer(UINT, REFIID riid, void** out) override { return back ? back->QueryInterface(riid, out) : E_FAIL; }
    // "Fullscreen" is a borderless window over the monitor: a flip-model swap chain will not present after an exclusive
    // switch until its buffers are resized, which the game never does. The real swap chain stays windowed.
    // While "fullscreen": the window's style and place from before (put back when the caller leaves fullscreen), and the
    // size the caller last asked the display to have (ResizeTarget), which is the size ResizeBuffers(0, 0) then means.
    bool fullscreen = false; LONG_PTR windowedStyle = 0; RECT windowedRect = {}; UINT targetW = 0, targetH = 0;
    HRESULT STDMETHODCALLTYPE SetFullscreenState(BOOL full, IDXGIOutput*) override
    {
        HWND w = desc.OutputWindow;
        if (full && !fullscreen) {
            MONITORINFO mi = { sizeof mi };
            if (GetMonitorInfoA(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi)) {
                windowedStyle = GetWindowLongPtrA(w, GWL_STYLE); GetWindowRect(w, &windowedRect);
                SetWindowLongPtrA(w, GWL_STYLE, (windowedStyle & ~(LONG_PTR)WS_OVERLAPPEDWINDOW) | WS_POPUP | WS_VISIBLE);
                SetWindowPos(w, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left, mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
            }
            Log("native: fullscreen asked: borderless window, swap chain stays windowed");
        } else if (!full && fullscreen) {
            if (windowedStyle) {
                SetWindowLongPtrA(w, GWL_STYLE, windowedStyle);
                SetWindowPos(w, HWND_NOTOPMOST, windowedRect.left, windowedRect.top, windowedRect.right - windowedRect.left, windowedRect.bottom - windowedRect.top, SWP_FRAMECHANGED | SWP_NOOWNERZORDER | SWP_ASYNCWINDOWPOS);
            }
            windowedStyle = 0; targetW = targetH = 0; Log("native: fullscreen left: the window has its style and place back");
        }
        fullscreen = full != 0; return S_OK;
    }
    HRESULT STDMETHODCALLTYPE GetFullscreenState(BOOL* full, IDXGIOutput** target) override { if (full) *full = fullscreen; if (target) { *target = nullptr; if (fullscreen) real->GetContainingOutput(target); } return S_OK; }
    HRESULT STDMETHODCALLTYPE GetDesc(DXGI_SWAP_CHAIN_DESC* d) override { *d = desc; d->Windowed = !fullscreen; return S_OK; }
    // The rules of a flip-model swap chain: nothing may hold one of its buffers when it is resized, and no list the GPU has
    // not finished may name one. The buffers are only ever held here (`buffers`; the caller draws into `back`, a texture of
    // the layer's own), so: submit, wait, let go, resize. Afterwards the buffers are new, in the present state, and the
    // current one is buffer 0 again (Present asks for the index every time).
    // What the caller still holds of the old "buffer 0" (Direct3D 11 would refuse the resize: DXGI_ERROR_INVALID_CALL) is
    // tolerated here: that texture just lives on until released; a line in the log says so.
    HRESULT STDMETHODCALLTYPE ResizeBuffers(UINT count, UINT w, UINT h, DXGI_FORMAT format, UINT flags) override
    {
        Device& core = device->core; device->immediate->Submit(true); core.Drain();   // (views of the old texture the caller has released go now)
        if (g_resizeHook) g_resizeHook(0, 0, 0);   // frame generation: waits for its presents, lets go of its references to the real buffers
        if (back) {
            const UINT64 held = back->count.load(); if (held != (1ull << 32)) Log("native: ResizeBuffers while the old back buffer is still held (%u references of the caller, %u bindings or views): Direct3D 11 would refuse; here the old texture lives on until released", (UINT)held, (UINT)(held >> 32) - 1);
            DropBack();
        }
        buffers.clear();
        DXGI_SWAP_CHAIN_DESC1 d; real->GetDesc1(&d);
        if (!w || !h) {   // "the window's size": a minimised window has none, and DXGI would then make 8x8 buffers; the size in use is kept instead
            RECT rc = {}; GetClientRect(desc.OutputWindow, &rc); w = rc.right - rc.left; h = rc.bottom - rc.top;
            if (fullscreen && targetW && targetH) { w = targetW; h = targetH; }   // exclusive fullscreen: the display mode's size, which here is only remembered
            if (!w || !h || IsIconic(desc.OutputWindow)) { w = d.Width; h = d.Height; }
        }
        DXGI_FORMAT real12 = format == DXGI_FORMAT_UNKNOWN ? (hdr ? desc.BufferDesc.Format : d.Format) : format;
        if (real12 == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) real12 = DXGI_FORMAT_R8G8B8A8_UNORM; if (real12 == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) real12 = DXGI_FORMAT_B8G8R8A8_UNORM;
        const DXGI_FORMAT asked12 = real12; if (hdr) real12 = d.Format;   // HDR output: the real buffers keep their encoding, the caller keeps the format it believes in
        // (the count and the tearing flag stay as created: a flip-model chain needs two buffers at least and may not change that flag)
        HRESULT hr = real->ResizeBuffers(d.BufferCount, w, h, real12, d.Flags); Log("native: swap chain resized to %ux%u -> 0x%08lx", w, h, hr);
        if (IsLoss(hr)) ReportLoss(&core, "ResizeBuffers");
        if (SUCCEEDED(hr)) { desc.BufferDesc.Format = asked12; if (count) desc.BufferCount = count; desc.Flags = flags; if (hdr) real->SetColorSpace1(hdr == 2 ? DXGI_COLOR_SPACE_RGB_FULL_G10_NONE_P709 : DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020); }
        HRESULT made = MakeBuffers();   // also after a failure: the chain keeps the buffers it had, and the caller a back buffer
        if (SUCCEEDED(made) && g_resizeHook) g_resizeHook(1, desc.BufferDesc.Width, desc.BufferDesc.Height);
        return FAILED(hr) ? hr : made;
    }
    // Windowed: DXGI resizes the window. "Fullscreen" (a borderless window over the monitor): the display mode is not
    // changed and the window keeps covering the monitor; the size is remembered for ResizeBuffers(0, 0), and the swap
    // chain stretches its buffers to the window.
    HRESULT STDMETHODCALLTYPE ResizeTarget(const DXGI_MODE_DESC* m) override
    {
        if (!m) return DXGI_ERROR_INVALID_CALL;
        if (fullscreen) { targetW = m->Width; targetH = m->Height; Log("native: ResizeTarget(%ux%u) while fullscreen: the display mode stays, the next ResizeBuffers(0, 0) takes that size", m->Width, m->Height); return S_OK; }
        return real->ResizeTarget(m);
    }
    HRESULT STDMETHODCALLTYPE GetContainingOutput(IDXGIOutput** o) override { return real->GetContainingOutput(o); }
    HRESULT STDMETHODCALLTYPE GetFrameStatistics(DXGI_FRAME_STATISTICS* s) override { return real->GetFrameStatistics(s); }
    HRESULT STDMETHODCALLTYPE GetLastPresentCount(UINT* n) override { return real->GetLastPresentCount(n); }
};

// =====================================================================================================================
// entry: what F4RHI_CreateDeviceAndSwapChain calls in native mode
// =====================================================================================================================
inline DeviceCom* g_device = nullptr;   // the newest device alive: the one the N11_ functions mean
inline std::mutex g_devicesLock; inline std::vector<DeviceCom*> g_devices;
// The pipeline cache file (N11_SetPipelineCache; null or empty: none). Read when the device is created; named after
// that, it is read at once. Without a call, the environment variable N11_PIPELINE_CACHE names it.
inline std::wstring g_pipelineCachePath; inline bool g_pipelineCacheSet = false;
inline void OpenPipelineCache(DeviceCom* d)   // d->core.psoLock held
{
    // With replacement shaders the file is another one, tied to the package: switching the package off leaves the plain
    // file as it was, and a file written with another package is started again (the tag is part of the header).
    std::wstring path = g_pipelineCachePath; UINT32 tag = 0; if (d->core.dxil) { path += d->core.extras ? L".dxil.rt" : L".dxil"; tag = g_shaders.CacheTag(); }
    d->core.psoCache.Open(path.c_str(), d->adapter.Get(), tag);
    if (d->core.dxil && d->core.extras) d->core.psoCache.Inherit((g_pipelineCachePath + L".dxil").c_str());
    char off[8]; if (!(GetEnvironmentVariableA("N11_PREBUILD", off, sizeof off) && off[0] == '0')) d->core.psoCache.Prebuild(d->core.d12.Get(), d->core.rootGraphics.Get(), d->core.rootCompute.Get());
    d->core.psoPlan.Open(d->core.psoCache, d->core.d12.Get(), d->core.rootGraphics.Get(), d->core.rootCompute.Get(), d->core.dxil);   // F4RHI_PSOPLAN (n11_plan.h)
}
inline void SetPipelineCache(const wchar_t* path)
{
    g_pipelineCachePath = path ? path : L""; g_pipelineCacheSet = true;
    if (g_device) { std::lock_guard<std::mutex> hold(g_device->core.psoLock); OpenPipelineCache(g_device); }
}
// The shader package (N11_SetShaderPackage; null or empty: none; n11_dxil.h). Read at the first device created after it
// was named; without a call, the environment variable F4RHI_DXIL_PACKAGE names it. Shader objects point into it, so it
// is not read again while a device is alive.
inline std::wstring g_shaderPackagePath; inline bool g_shaderPackageSet = false, g_shaderPackageRead = false;
inline void SetShaderPackage(const wchar_t* path) { g_shaderPackagePath = path ? path : L""; g_shaderPackageSet = true; g_shaderPackageRead = false; }
// The caller holds nothing of the device any more (no child, no context, no swap chain): everything goes. The pipeline
// cache is written and its threads end; the GPU finishes; the immediate context, the state objects and every object still
// waiting for deferred destruction are destroyed; then the Direct3D 12 objects, the device last.
inline void DestroyDevice(DeviceCom* d)
{
    Device& c = d->core; Context* im = d->immediate;
    { std::lock_guard<std::mutex> hold(g_devicesLock); g_devices.erase(std::remove(g_devices.begin(), g_devices.end(), d), g_devices.end()); if (g_device == d) g_device = g_devices.empty() ? nullptr : g_devices.back(); }
    c.PsoAsyncStop();   // (before the cache closes: a worker adds what it made)
    c.psoPlan.Stop();   // (its threads end; the store is closed)
    { std::lock_guard<std::mutex> hold(c.psoLock); c.psoCache.Close(); }
    if (im) { im->ClearState(); im->Submit(true); c.immediate = nullptr; d->immediate = nullptr; delete im; }
    { std::vector<Device::State> all; { std::lock_guard<std::mutex> hold(c.stateLock); for (auto& s : c.states) all.push_back(s.second); c.states.clear(); } for (auto& s : all) s.unpin(s.object); }
    c.Drain();
    { std::lock_guard<std::mutex> hold(c.graveLock); c.graveyard.clear(); }
    c.ReleaseThreadStop();   // (F4RHI_RELEASETHREAD: Drain has waited for it to let everything go)
    c.pool.Stop();           // (F4RHI_PLACED=2: the worker; the heaps go with the device, after everything placed in them)
    delete d;
}
inline void DeviceUnheld(Device* dev)
{
    if (dev->comRefs.load() || dev->holds.load() || ShuttingDown() || dev->dying.exchange(true)) return;
    DestroyDevice(static_cast<DeviceCom*>(reinterpret_cast<ID3D11Device*>(dev->com)));
}
// N11_DRED=1: Direct3D keeps, for every command list, which command the GPU last finished, and what was at an address
// that faulted; ReportLoss prints both when the device is lost. To be set before the device is created; costs a little
// on every command.
inline void EnableDred()
{
    char e[8]; if (!(GetEnvironmentVariableA("N11_DRED", e, sizeof e) && e[0] == '1')) return;
    ComPtr<ID3D12DeviceRemovedExtendedDataSettings> dred; HRESULT hr = D3D12GetDebugInterface(IID_PPV_ARGS(&dred));
    if (SUCCEEDED(hr)) { dred->SetAutoBreadcrumbsEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON); dred->SetPageFaultEnablement(D3D12_DRED_ENABLEMENT_FORCED_ON); Log("native: command history and page-fault records on (N11_DRED)"); }
    else Log("native: N11_DRED=1, but Direct3D gave no settings interface: 0x%08lx", hr);
}
inline HRESULT Create(IDXGIAdapter* adapter, UINT flags, const DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** swapChain, ID3D11Device** device, D3D_FEATURE_LEVEL* level, ID3D11DeviceContext** context)
{
    HRESULT hr; ComPtr<IDXGIFactory4> factory; ComPtr<IDXGIAdapter> use = adapter;
    if (adapter) { if (FAILED(hr = adapter->GetParent(IID_PPV_ARGS(&factory)))) return hr; }
    else { if (FAILED(hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return hr; factory->EnumAdapters(0, &use); }
    EnableDred();
    DeviceCom* d = new DeviceCom(); d->adapter = use; d->core.creationFlags = flags; d->core.com = static_cast<ID3D11Device*>(d);
    if (FAILED(hr = d->core.Init(use.Get()))) { Log("native: Direct3D 12 device -> 0x%08lx", hr); delete d; return hr; }
    d->immediate = new Context(&d->core, false); d->core.immediate = d->immediate; d->GiveDefaults(d->immediate); d->immediate->prof = GpuProf::Create(&d->core);
    if (!g_shaderPackageSet) { wchar_t env[1024]; DWORD n = GetEnvironmentVariableW(L"F4RHI_DXIL_PACKAGE", env, 1024); if (n && n < 1024) g_shaderPackagePath = env; g_shaderPackageSet = true; }
    if (!g_shaderPackageRead) {
        bool alive; { std::lock_guard<std::mutex> hold(g_devicesLock); alive = !g_devices.empty(); }
        if (!alive) { g_shaders.Load(g_shaderPackagePath.c_str()); g_shaderPackageRead = true; } else Log("native: the shader package was named while a device is alive; it is read when none is");
    }
    d->core.dxil = g_shaders.Usable(d->core.d12.Get());   // (before the pipeline cache is opened: which file that is depends on it)
    if (d->core.dxil && g_shaders.ExtrasUsable(d->core.d12.Get())) {   // shaders with bindings in register space 1: the root signature gets their parameters (before any pipeline is made)
        if (FAILED(hr = d->core.MakeGraphicsRoot(true, g_shaders.cutEntries != 0, g_shaders.objEntries != 0))) { Log("native: root signature with the space-1 parameters -> 0x%08lx; the shaders that need them stay on the game's bytecode", hr); g_shaders.extraOn = false; d->core.MakeGraphicsRoot(false); }
        else Log("native: shader package: %u shaders with ray queries are in use; root parameters %u to %u are theirs (N11_SetExtra)", g_shaders.extraEntries, (UINT)kRootExtra, (UINT)kRootExtra + kRootExtraCount - 1);
    } else g_shaders.extraOn = false;
    if (!g_pipelineCacheSet) { wchar_t env[1024]; DWORD n = GetEnvironmentVariableW(L"N11_PIPELINE_CACHE", env, 1024); if (n && n < 1024) g_pipelineCachePath = env; }
    if (g_device) { std::lock_guard<std::mutex> hold(g_device->core.psoLock); g_device->core.psoPlan.Stop(); g_device->core.psoCache.Close(); }   // an earlier device (tests make several): the file has one writer
    if (!g_pipelineCachePath.empty()) { std::lock_guard<std::mutex> hold(d->core.psoLock); OpenPipelineCache(d); }
    d->core.PsoAsyncStart();   // F4RHI_PSOASYNC (n11_draw.h)
    { std::lock_guard<std::mutex> hold(g_devicesLock); g_devices.push_back(d); g_device = d; }
    if (context) { *context = d->immediate; d->immediate->AddRef(); }   // (from here on a failure is undone by releasing what the caller was given)
    if (desc && swapChain) {
        SwapChain* s = new SwapChain(); s->device = d; s->desc = *desc; factory.As(&s->factory); ++d->core.holds;
        ComPtr<IDXGIFactory5> f5; BOOL allow = FALSE; if (SUCCEEDED(factory.As(&f5)) && SUCCEEDED(f5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof allow))) s->tearing = allow != FALSE;
        DXGI_SWAP_CHAIN_DESC1 d1 = {}; d1.Width = desc->BufferDesc.Width; d1.Height = desc->BufferDesc.Height; d1.Format = desc->BufferDesc.Format; d1.SampleDesc.Count = 1; d1.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        if (d1.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB) d1.Format = DXGI_FORMAT_R8G8B8A8_UNORM; if (d1.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB) d1.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        d1.BufferCount = 3; d1.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD; d1.Flags = (s->tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0);
        // HDR output (n11_hdr.h): asked for, and the display the window is on says HDR is active: the real buffers are
        // HDR10 (or scRGB) and the caller draws into a float texture. Otherwise everything is as without the switch.
        const DXGI_FORMAT callerFormat = d1.Format; s->hdrInfo.wanted = g_hdrWant;
        if (g_hdrWant & 3) {
            HdrProbe(factory.Get(), desc->OutputWindow, &s->hdrInfo);
            const bool active = s->hdrInfo.outputFound && s->hdrInfo.colorSpace == (int)DXGI_COLOR_SPACE_RGB_FULL_G2084_NONE_P2020 && !(g_hdrWant & 8);
            if (active || (g_hdrWant & 4)) { s->hdr = (g_hdrWant & 3) == 2 ? 2 : 1; s->hdrInfo.forced = active ? 0 : 1; d1.Format = s->hdr == 2 ? DXGI_FORMAT_R16G16B16A16_FLOAT : DXGI_FORMAT_R10G10B10A2_UNORM; }
        }
        DXGI_SWAP_CHAIN_FULLSCREEN_DESC fs = {}; fs.RefreshRate = desc->BufferDesc.RefreshRate; fs.Windowed = TRUE;   // starts windowed; the game switches itself if it wants exclusive mode
        ComPtr<IDXGISwapChain1> s1;
        if (FAILED(hr = factory->CreateSwapChainForHwnd(d->core.queue.Get(), desc->OutputWindow, &d1, &fs, nullptr, &s1)) || FAILED(hr = s1.As(&s->real)) || (s->desc.BufferDesc.Format = callerFormat, FAILED(hr = s->HdrColourSpace(callerFormat))) || FAILED(hr = s->MakeBuffers())) {
            Log("native: swap chain -> 0x%08lx", hr); s1.Reset();
            if (context) { *context = nullptr; d->immediate->Release(); } s->Release(); d->Release();   // the device goes with its last holder
            return hr;
        }
        *swapChain = s;
    }
    if (device) *device = d; if (level) *level = D3D_FEATURE_LEVEL_11_0;
    Log("native: Direct3D 11 interfaces on Direct3D 12 ready (tearing %d)", (int)(swapChain && *swapChain ? static_cast<SwapChain*>(*swapChain)->tearing : 0));
    return S_OK;
}}   // namespace n11
