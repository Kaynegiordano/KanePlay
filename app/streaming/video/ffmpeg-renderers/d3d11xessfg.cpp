// SPDX-License-Identifier: GPL-3.0-only
// Intel XeSS Frame Generation (XeSS-FG 2x + XeLL) D3D12 proxy swapchain presenter
// with dense GPU bidirectional pyramidal optical flow, bridged with zero CPU copies
// from KanePlay's D3D11VA renderer.

#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "d3d11xessfg.h"
#include "path.h"

#include <SDL.h>
#include <d3d12.h>
#include <xess_fg/xefg_swapchain.h>
#include <xess_fg/xefg_swapchain_d3d12.h>
#include <xell/xell.h>
#include <xell/xell_d3d12.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

static constexpr int kPyramidLevels = 5;
static constexpr UINT kDescriptorHeapCapacity = 512;

bool fileExistsW(const std::wstring& path)
{
    DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && !(attrs & FILE_ATTRIBUTE_DIRECTORY);
}

std::wstring getExeDirectoryW()
{
    wchar_t buf[MAX_PATH] = {};
    DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return {};
    }
    std::wstring path(buf, len);
    size_t slash = path.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : path.substr(0, slash);
}

std::wstring getLocalAppDataW()
{
    wchar_t buf[MAX_PATH] = {};
    DWORD len = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return {};
    }
    return std::wstring(buf, len);
}

void xefgLogCallback(const char* message, xefg_swapchain_logging_level_t level, void*)
{
    if (!message) {
        return;
    }
    if (level >= XEFG_SWAPCHAIN_LOGGING_LEVEL_ERROR) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: %s", message);
    }
    else if (level == XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: %s", message);
    }
}

ComPtr<ID3D12RootSignature> createComputeRootSignature(
    ID3D12Device* device, PFN_D3D12_SERIALIZE_ROOT_SIGNATURE serializeFn,
    UINT numSrv, UINT numUav, UINT numRootConsts, bool withLinearSampler)
{
    D3D12_DESCRIPTOR_RANGE srvRange = {};
    srvRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    srvRange.NumDescriptors = numSrv;
    srvRange.BaseShaderRegister = 0;

    D3D12_DESCRIPTOR_RANGE uavRange = {};
    uavRange.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    uavRange.NumDescriptors = numUav;
    uavRange.BaseShaderRegister = 0;

    D3D12_ROOT_PARAMETER params[3] = {};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[0].DescriptorTable = { 1, &srvRange };
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = { 1, &uavRange };
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[2].Constants = { 0, 0, numRootConsts };

    D3D12_STATIC_SAMPLER_DESC sampler = {};
    sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
    sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
    sampler.MaxLOD = D3D12_FLOAT32_MAX;
    sampler.ShaderRegister = 0;
    sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

    D3D12_ROOT_SIGNATURE_DESC desc = {};
    desc.NumParameters = 3;
    desc.pParameters = params;
    if (withLinearSampler) {
        desc.NumStaticSamplers = 1;
        desc.pStaticSamplers = &sampler;
    }

    ComPtr<ID3DBlob> serialized, err;
    HRESULT hr = serializeFn(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &serialized, &err);
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: D3D12SerializeRootSignature failed: 0x%08X", (unsigned)hr);
        return nullptr;
    }

    ComPtr<ID3D12RootSignature> rs;
    hr = device->CreateRootSignature(0, serialized->GetBufferPointer(), serialized->GetBufferSize(), IID_PPV_ARGS(&rs));
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: CreateRootSignature failed: 0x%08X", (unsigned)hr);
        return nullptr;
    }
    return rs;
}

ComPtr<ID3D12PipelineState> createComputePsoFromResource(
    ID3D12Device* device, ID3D12RootSignature* rs, const char* resourceName)
{
    QByteArray dxil = Path::readDataFile(resourceName);
    if (dxil.isEmpty()) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: missing embedded shader %s", resourceName);
        return nullptr;
    }
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
    desc.pRootSignature = rs;
    desc.CS = { dxil.constData(), (SIZE_T)dxil.size() };
    ComPtr<ID3D12PipelineState> pso;
    HRESULT hr = device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso));
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: CreateComputePipelineState(%s) failed: 0x%08X",
                     resourceName, (unsigned)hr);
        return nullptr;
    }
    return pso;
}

ComPtr<ID3D12Resource> createTex2D(
    ID3D12Device* device, UINT width, UINT height, DXGI_FORMAT format,
    D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES initialState)
{
    D3D12_HEAP_PROPERTIES hp = {};
    hp.Type = D3D12_HEAP_TYPE_DEFAULT;

    D3D12_RESOURCE_DESC rd = {};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = width;
    rd.Height = height;
    rd.DepthOrArraySize = 1;
    rd.MipLevels = 1;
    rd.Format = format;
    rd.SampleDesc.Count = 1;
    rd.Flags = flags;

    ComPtr<ID3D12Resource> res;
    HRESULT hr = device->CreateCommittedResource(
        &hp, D3D12_HEAP_FLAG_NONE, &rd, initialState, nullptr, IID_PPV_ARGS(&res));
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: CreateCommittedResource(%ux%u fmt=%u) failed: 0x%08X",
                     width, height, (unsigned)format, (unsigned)hr);
        return nullptr;
    }
    return res;
}

void transition(ID3D12GraphicsCommandList* list, ID3D12Resource* res,
                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after)
{
    if (before == after) {
        return;
    }
    D3D12_RESOURCE_BARRIER b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition = { res, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, before, after };
    list->ResourceBarrier(1, &b);
}

int chooseFlowHeight(int requestedFlowRes, int streamFps, UINT videoH,
                     UINT vendorId, SIZE_T dedicatedVramBytes)
{
    int target = requestedFlowRes;
    if (target <= 0) {
        const bool likelyIgpu = (vendorId == 0x1002 || vendorId == 0x8086) &&
                                dedicatedVramBytes < (2ULL * 1024ULL * 1024ULL * 1024ULL);
        if (likelyIgpu) {
            target = (streamFps >= 50) ? 360 : 480;
        }
        else {
            target = 540;
        }
    }
    target = std::clamp(target, 180, std::min(720, (int)videoH));
    // Keep even height so pyramid halves cleanly
    target &= ~1;
    return std::max(128, target);
}

} // namespace

struct D3D11XessFg::Impl
{
    // Declared FIRST so it is destroyed LAST (after proxySwapChain, XeFG, XeLL, and D3D12 COM objects).
    struct ModuleGuard {
        HMODULE d3d12 = nullptr;
        HMODULE xell = nullptr;
        HMODULE xefg = nullptr;
        ~ModuleGuard() {
            if (xefg) FreeLibrary(xefg);
            if (xell) FreeLibrary(xell);
            if (d3d12) FreeLibrary(d3d12);
        }
    } modules;

    // Resolved XeLL & XeSS-FG C API pointers
#define XESS_PROC(fn) decltype(&fn) fn##Fn = nullptr
    XESS_PROC(xellD3D12CreateContext);
    XESS_PROC(xellDestroyContext);
    XESS_PROC(xellSetSleepMode);
    XESS_PROC(xellSleep);
    XESS_PROC(xellAddMarkerData);

    XESS_PROC(xefgSwapChainD3D12CreateContext);
    XESS_PROC(xefgSwapChainSetLoggingCallback);
    XESS_PROC(xefgSwapChainSetLatencyReduction);
    XESS_PROC(xefgSwapChainGetProperties);
    XESS_PROC(xefgSwapChainD3D12GetProperties);
    XESS_PROC(xefgSwapChainD3D12InitFromSwapChainDesc);
    XESS_PROC(xefgSwapChainD3D12GetSwapChainPtr);
    XESS_PROC(xefgSwapChainSetNumInterpolatedFrames);
    XESS_PROC(xefgSwapChainSetEnabled);
    XESS_PROC(xefgSwapChainD3D12TagFrameResource);
    XESS_PROC(xefgSwapChainTagFrameConstants);
    XESS_PROC(xefgSwapChainSetPresentId);
    XESS_PROC(xefgSwapChainGetLastPresentStatus);
    XESS_PROC(xefgSwapChainDestroy);
#undef XESS_PROC

    // D3D11 references (non-owning via ComPtr)
    ComPtr<ID3D11Device5> d3d11Device;
    ComPtr<ID3D11DeviceContext4> d3d11Context;

    // D3D12 core
    ComPtr<ID3D12Device> d3d12Device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> cmdAlloc;
    ComPtr<ID3D12GraphicsCommandList> cmdList;
    ComPtr<ID3D12Fence> localFence;
    HANDLE localFenceEvent = nullptr;
    UINT64 localFenceValue = 0;

    // Shared D3D11 <-> D3D12 color surface & fence
    ComPtr<ID3D11Texture2D> sharedColor11;
    ComPtr<ID3D11RenderTargetView> sharedRtv11;
    ComPtr<ID3D12Resource> sharedColor12;
    ComPtr<ID3D11Fence> d11ToD12Fence11;
    ComPtr<ID3D12Fence> d11ToD12Fence12;
    UINT64 d11SignalValue = 0;

    // XeLL + XeSS-FG handles (destroyed explicitly in ~Impl in strict order)
    xell_context_handle_t xellCtx = nullptr;
    xefg_swapchain_handle_t xefgCtx = nullptr;
    ComPtr<IDXGISwapChain4> proxySwapChain;

    // Optical flow pipelines
    ComPtr<ID3D12RootSignature> rsLuma;
    ComPtr<ID3D12RootSignature> rsSearch;
    ComPtr<ID3D12RootSignature> rsSmooth;
    ComPtr<ID3D12RootSignature> rsValidate;
    ComPtr<ID3D12PipelineState> psoLuma;
    ComPtr<ID3D12PipelineState> psoSearch;
    ComPtr<ID3D12PipelineState> psoSmooth;
    ComPtr<ID3D12PipelineState> psoValidate;

    // Descriptor heaps (shader-visible + non-visible staging for driver-safe SRV staging)
    ComPtr<ID3D12DescriptorHeap> visibleHeap;
    ComPtr<ID3D12DescriptorHeap> stagingHeap;
    UINT descInc = 0;

    // Optical flow textures (sized to active video aspect ratio)
    UINT flowW = 0;
    UINT flowH = 0;
    std::array<UINT, kPyramidLevels> lvlW = {};
    std::array<UINT, kPyramidLevels> lvlH = {};
    std::array<std::array<ComPtr<ID3D12Resource>, kPyramidLevels>, 2> luma;
    std::array<std::array<ComPtr<ID3D12Resource>, kPyramidLevels>, 2> flowRaw;
    std::array<std::array<ComPtr<ID3D12Resource>, kPyramidLevels>, 2> flowSmooth;
    ComPtr<ID3D12Resource> motionOut;
    ComPtr<ID3D12Resource> depthTex;

    // Configuration & state
    UINT displayW = 0;
    UINT displayH = 0;
    DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
    UINT swapChainFlags = 0;
    int requestedFlowRes = 0;
    int streamFps = 60;
    UINT adapterVendorId = 0;
    SIZE_T adapterVramBytes = 0;
    uint32_t maxSupportedInterp = 1;

    uint32_t frameId = 0;
    int curLumaSlot = 0;
    bool hasHistory = false;
    bool fgEnabled = false;
    uint64_t generatedFrames = 0;
    uint64_t presentedFrames = 0;
    int consecutiveErrors = 0;
    bool initialized = false;

    void waitGpuIdle()
    {
        if (!queue || !localFence || !localFenceEvent) {
            return;
        }
        const UINT64 target = ++localFenceValue;
        if (SUCCEEDED(queue->Signal(localFence.Get(), target))) {
            if (localFence->GetCompletedValue() < target &&
                SUCCEEDED(localFence->SetEventOnCompletion(target, localFenceEvent))) {
                WaitForSingleObject(localFenceEvent, 3000);
            }
        }
    }

    ~Impl()
    {
        waitGpuIdle();

        if (xefgCtx && xefgSwapChainSetEnabledFn) {
            xefgSwapChainSetEnabledFn(xefgCtx, 0);
        }

        // Intel contract: all references to the proxy swapchain MUST be released
        // before calling xefgSwapChainDestroy, and XeLL MUST be destroyed AFTER XeFG.
        proxySwapChain.Reset();

        if (xefgCtx && xefgSwapChainDestroyFn) {
            auto r = xefgSwapChainDestroyFn(xefgCtx);
            if (r != XEFG_SWAPCHAIN_RESULT_SUCCESS) {
                SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: xefgSwapChainDestroy returned %d", (int)r);
            }
            xefgCtx = nullptr;
        }
        if (xellCtx && xellDestroyContextFn) {
            xellDestroyContextFn(xellCtx);
            xellCtx = nullptr;
        }

        if (presentedFrames > 0) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "XeSS-FG stats: %llu frames generated across %llu presents (flow %ux%u)",
                        (unsigned long long)generatedFrames,
                        (unsigned long long)presentedFrames,
                        flowW, flowH);
        }

        if (localFenceEvent) {
            CloseHandle(localFenceEvent);
            localFenceEvent = nullptr;
        }
    }

    void stageSrv(UINT idx, ID3D12Resource* res, DXGI_FORMAT fmt)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = fmt;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2D.MipLevels = 1;

        auto sCpu = stagingHeap->GetCPUDescriptorHandleForHeapStart();
        sCpu.ptr += (SIZE_T)idx * descInc;
        auto vCpu = visibleHeap->GetCPUDescriptorHandleForHeapStart();
        vCpu.ptr += (SIZE_T)idx * descInc;
        d3d12Device->CreateShaderResourceView(res, &sd, sCpu);
        d3d12Device->CopyDescriptorsSimple(1, vCpu, sCpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    }

    void stageUav(UINT idx, ID3D12Resource* res, DXGI_FORMAT fmt)
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
        ud.Format = fmt;
        ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;

        auto vCpu = visibleHeap->GetCPUDescriptorHandleForHeapStart();
        vCpu.ptr += (SIZE_T)idx * descInc;
        d3d12Device->CreateUnorderedAccessView(res, nullptr, &ud, vCpu);
    }

    D3D12_GPU_DESCRIPTOR_HANDLE gpuHandle(UINT idx) const
    {
        auto h = visibleHeap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += (UINT64)idx * descInc;
        return h;
    }

    bool createSharedColorSurface(UINT w, UINT h)
    {
        sharedRtv11.Reset();
        sharedColor11.Reset();
        sharedColor12.Reset();

        D3D11_TEXTURE2D_DESC td = {};
        td.Width = w;
        td.Height = h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = format;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

        HRESULT hr = d3d11Device->CreateTexture2D(&td, nullptr, &sharedColor11);
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: CreateTexture2D(shared %ux%u) failed: 0x%08X",
                         w, h, (unsigned)hr);
            return false;
        }
        hr = d3d11Device->CreateRenderTargetView(sharedColor11.Get(), nullptr, &sharedRtv11);
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: CreateRenderTargetView failed: 0x%08X", (unsigned)hr);
            return false;
        }

        ComPtr<IDXGIResource1> dxgiRes;
        hr = sharedColor11.As(&dxgiRes);
        if (FAILED(hr)) {
            return false;
        }
        HANDLE handle = nullptr;
        hr = dxgiRes->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &handle);
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: CreateSharedHandle(color) failed: 0x%08X", (unsigned)hr);
            return false;
        }
        hr = d3d12Device->OpenSharedHandle(handle, IID_PPV_ARGS(&sharedColor12));
        CloseHandle(handle);
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: OpenSharedHandle(color) failed: 0x%08X", (unsigned)hr);
            return false;
        }
        return true;
    }

    bool ensureFlowResources(UINT videoW, UINT videoH)
    {
        if (videoW < 64 || videoH < 64) {
            return false;
        }
        const UINT targetH = (UINT)chooseFlowHeight(requestedFlowRes, streamFps, videoH, adapterVendorId, adapterVramBytes);
        UINT targetW = (UINT)std::lround((double)targetH * (double)videoW / (double)videoH);
        targetW = std::clamp(targetW, 128u, std::min(1280u, videoW)) & ~1u;
        if (targetW < 128) targetW = 128;

        if (targetW == flowW && targetH == flowH && motionOut && depthTex) {
            return true;
        }

        waitGpuIdle();

        flowW = targetW;
        flowH = targetH;
        hasHistory = false;

        for (int l = 0; l < kPyramidLevels; ++l) {
            lvlW[l] = std::max(16u, flowW >> l);
            lvlH[l] = std::max(16u, flowH >> l);
        }

        for (int s = 0; s < 2; ++s) {
            for (int l = 0; l < kPyramidLevels; ++l) {
                luma[s][l] = createTex2D(d3d12Device.Get(), lvlW[l], lvlH[l], DXGI_FORMAT_R16_FLOAT,
                                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                flowRaw[s][l] = createTex2D(d3d12Device.Get(), lvlW[l], lvlH[l], DXGI_FORMAT_R16G16_FLOAT,
                                            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                flowSmooth[s][l] = createTex2D(d3d12Device.Get(), lvlW[l], lvlH[l], DXGI_FORMAT_R16G16_FLOAT,
                                               D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                if (!luma[s][l] || !flowRaw[s][l] || !flowSmooth[s][l]) {
                    return false;
                }
            }
        }

        motionOut = createTex2D(d3d12Device.Get(), flowW, flowH, DXGI_FORMAT_R16G16_FLOAT,
                                D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        depthTex = createTex2D(d3d12Device.Get(), flowW, flowH, DXGI_FORMAT_R32_FLOAT,
                               D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
        if (!motionOut || !depthTex) {
            return false;
        }

        // Upload constant far depth (0.9f) once to depthTex
        const UINT pitch = (flowW * 4u + 255u) & ~255u;
        D3D12_HEAP_PROPERTIES hp = {};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC rd = {};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = (UINT64)pitch * flowH;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        ComPtr<ID3D12Resource> upload;
        if (FAILED(d3d12Device->CreateCommittedResource(
                &hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&upload)))) {
            return false;
        }
        void* mapped = nullptr;
        if (FAILED(upload->Map(0, nullptr, &mapped))) {
            return false;
        }
        for (UINT y = 0; y < flowH; ++y) {
            float* row = reinterpret_cast<float*>(static_cast<uint8_t*>(mapped) + (size_t)y * pitch);
            std::fill_n(row, flowW, 0.9f);
        }
        upload->Unmap(0, nullptr);

        cmdAlloc->Reset();
        cmdList->Reset(cmdAlloc.Get(), nullptr);
        D3D12_TEXTURE_COPY_LOCATION srcLoc = {};
        srcLoc.pResource = upload.Get();
        srcLoc.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        srcLoc.PlacedFootprint.Footprint = { DXGI_FORMAT_R32_FLOAT, flowW, flowH, 1, pitch };
        D3D12_TEXTURE_COPY_LOCATION dstLoc = {};
        dstLoc.pResource = depthTex.Get();
        dstLoc.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        cmdList->CopyTextureRegion(&dstLoc, 0, 0, 0, &srcLoc, nullptr);
        transition(cmdList.Get(), depthTex.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cmdList->Close();
        ID3D12CommandList* lists[] = { cmdList.Get() };
        queue->ExecuteCommandLists(1, lists);
        waitGpuIdle();

        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "XeSS-FG: optical flow grid initialized at %ux%u (5-level bidirectional)",
                    flowW, flowH);
        return true;
    }
};

D3D11XessFg::D3D11XessFg() : m_Impl(std::make_unique<Impl>()) {}
D3D11XessFg::~D3D11XessFg() = default;

std::wstring D3D11XessFg::findRuntimeDirectory()
{
    std::vector<std::wstring> candidates;
    std::wstring exeDir = getExeDirectoryW();
    if (!exeDir.empty()) {
        candidates.push_back(exeDir);
    }
    std::wstring localApp = getLocalAppDataW();
    if (!localApp.empty()) {
        candidates.push_back(localApp + L"\\KaneMode\\xess");
        candidates.push_back(localApp + L"\\KaneMode\\optiscaler");
    }

    for (const auto& dir : candidates) {
        if (fileExistsW(dir + L"\\libxess_fg.dll") && fileExistsW(dir + L"\\libxell.dll")) {
            return dir;
        }
    }
    return {};
}

bool D3D11XessFg::isRuntimePresent()
{
    return !findRuntimeDirectory().empty();
}

bool D3D11XessFg::initialize(ID3D11Device* d3d11Device,
                             ID3D11DeviceContext* d3d11Context,
                             IDXGIFactory5* dxgiFactory,
                             HWND hwnd,
                             const DXGI_SWAP_CHAIN_DESC1& swapChainDesc,
                             int requestedFlowResolution,
                             int streamFps)
{
    if (!d3d11Device || !d3d11Context || !dxgiFactory || !hwnd) {
        return false;
    }

    auto& p = *m_Impl;
    p.requestedFlowRes = requestedFlowResolution;
    p.streamFps = streamFps > 0 ? streamFps : 60;
    p.displayW = swapChainDesc.Width;
    p.displayH = swapChainDesc.Height;
    p.format = swapChainDesc.Format;
    p.swapChainFlags = swapChainDesc.Flags;

    if (FAILED(d3d11Device->QueryInterface(IID_PPV_ARGS(&p.d3d11Device))) ||
        FAILED(d3d11Context->QueryInterface(IID_PPV_ARGS(&p.d3d11Context)))) {
        return false;
    }

    // Locate libxess_fg.dll and libxell.dll
    const std::wstring runtimeDir = findRuntimeDirectory();
    if (runtimeDir.empty()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: libxess_fg.dll / libxell.dll not found");
        return false;
    }

    // Load d3d12.dll dynamically
    p.modules.d3d12 = LoadLibraryExW(L"d3d12.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!p.modules.d3d12) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: d3d12.dll unavailable");
        return false;
    }
    auto d3d12CreateDeviceFn = reinterpret_cast<PFN_D3D12_CREATE_DEVICE>(
        GetProcAddress(p.modules.d3d12, "D3D12CreateDevice"));
    auto d3d12SerializeRootSigFn = reinterpret_cast<PFN_D3D12_SERIALIZE_ROOT_SIGNATURE>(
        GetProcAddress(p.modules.d3d12, "D3D12SerializeRootSignature"));
    if (!d3d12CreateDeviceFn || !d3d12SerializeRootSigFn) {
        return false;
    }

    // Find the exact same adapter LUID used by D3D11
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> d11Adapter;
    DXGI_ADAPTER_DESC adapterDesc = {};
    if (FAILED(d3d11Device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) ||
        FAILED(dxgiDevice->GetAdapter(&d11Adapter)) ||
        FAILED(d11Adapter->GetDesc(&adapterDesc))) {
        return false;
    }
    p.adapterVendorId = adapterDesc.VendorId;
    p.adapterVramBytes = adapterDesc.DedicatedVideoMemory;

    ComPtr<IDXGIAdapter1> adapter;
    if (FAILED(dxgiFactory->EnumAdapterByLuid(adapterDesc.AdapterLuid, IID_PPV_ARGS(&adapter)))) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: EnumAdapterByLuid failed");
        return false;
    }

    HRESULT hr = d3d12CreateDeviceFn(adapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&p.d3d12Device));
    if (FAILED(hr)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: D3D12CreateDevice failed: 0x%08X", (unsigned)hr);
        return false;
    }

    // Verify Shader Model 6.4+ (required by Intel XeSS-FG on non-Intel GPUs)
    D3D12_FEATURE_DATA_SHADER_MODEL sm = { D3D_SHADER_MODEL_6_6 };
    if (FAILED(p.d3d12Device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) ||
        sm.HighestShaderModel < D3D_SHADER_MODEL_6_4) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "XeSS-FG: GPU Shader Model 0x%x < 6.4 (unsupported)",
                    (unsigned)sm.HighestShaderModel);
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC qd = {};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    if (FAILED(p.d3d12Device->CreateCommandQueue(&qd, IID_PPV_ARGS(&p.queue))) ||
        FAILED(p.d3d12Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&p.cmdAlloc))) ||
        FAILED(p.d3d12Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, p.cmdAlloc.Get(), nullptr, IID_PPV_ARGS(&p.cmdList)))) {
        return false;
    }
    p.cmdList->Close();

    if (FAILED(p.d3d12Device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&p.localFence)))) {
        return false;
    }
    p.localFenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!p.localFenceEvent) {
        return false;
    }

    // Load libxell.dll and libxess_fg.dll
    const DWORD loadFlags = LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS;
    p.modules.xell = LoadLibraryExW((runtimeDir + L"\\libxell.dll").c_str(), nullptr, loadFlags);
    p.modules.xefg = LoadLibraryExW((runtimeDir + L"\\libxess_fg.dll").c_str(), nullptr, loadFlags);
    if (!p.modules.xell || !p.modules.xefg) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                     "XeSS-FG: failed to load runtime DLLs from %ls (err=%lu)",
                     runtimeDir.c_str(), (unsigned long)GetLastError());
        return false;
    }

#define LOAD_SYM(mod, name)                                                                 \
    p.name##Fn = reinterpret_cast<decltype(p.name##Fn)>(GetProcAddress(p.modules.mod, #name)); \
    if (!p.name##Fn) {                                                                      \
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: missing export %s", #name);    \
        return false;                                                                       \
    }
    LOAD_SYM(xell, xellD3D12CreateContext)
    LOAD_SYM(xell, xellDestroyContext)
    LOAD_SYM(xell, xellSetSleepMode)
    LOAD_SYM(xell, xellSleep)
    LOAD_SYM(xell, xellAddMarkerData)
    LOAD_SYM(xefg, xefgSwapChainD3D12CreateContext)
    LOAD_SYM(xefg, xefgSwapChainSetLoggingCallback)
    LOAD_SYM(xefg, xefgSwapChainSetLatencyReduction)
    LOAD_SYM(xefg, xefgSwapChainGetProperties)
    LOAD_SYM(xefg, xefgSwapChainD3D12GetProperties)
    LOAD_SYM(xefg, xefgSwapChainD3D12InitFromSwapChainDesc)
    LOAD_SYM(xefg, xefgSwapChainD3D12GetSwapChainPtr)
    LOAD_SYM(xefg, xefgSwapChainSetNumInterpolatedFrames)
    LOAD_SYM(xefg, xefgSwapChainSetEnabled)
    LOAD_SYM(xefg, xefgSwapChainD3D12TagFrameResource)
    LOAD_SYM(xefg, xefgSwapChainTagFrameConstants)
    LOAD_SYM(xefg, xefgSwapChainSetPresentId)
    LOAD_SYM(xefg, xefgSwapChainGetLastPresentStatus)
    LOAD_SYM(xefg, xefgSwapChainDestroy)
#undef LOAD_SYM

    // Create XeLL + XeSS-FG contexts
    xell_result_t lr = p.xellD3D12CreateContextFn(p.d3d12Device.Get(), &p.xellCtx);
    if (lr != XELL_RESULT_SUCCESS || !p.xellCtx) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: xellD3D12CreateContext failed: %d", (int)lr);
        return false;
    }

    xefg_swapchain_result_t fr = p.xefgSwapChainD3D12CreateContextFn(p.d3d12Device.Get(), &p.xefgCtx);
    if (fr != XEFG_SWAPCHAIN_RESULT_SUCCESS || !p.xefgCtx) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: xefgSwapChainD3D12CreateContext failed: %d", (int)fr);
        return false;
    }

    p.xefgSwapChainSetLoggingCallbackFn(p.xefgCtx, XEFG_SWAPCHAIN_LOGGING_LEVEL_WARNING, xefgLogCallback, nullptr);

    fr = p.xefgSwapChainSetLatencyReductionFn(p.xefgCtx, p.xellCtx);
    if (fr < 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: xefgSwapChainSetLatencyReduction failed: %d", (int)fr);
        return false;
    }

    // XeSS-FG requires XeLL low-latency mode enabled to activate frame generation.
    xell_sleep_params_t sleepParams = {};
    sleepParams.bLowLatencyMode = 1;
    lr = p.xellSetSleepModeFn(p.xellCtx, &sleepParams);
    if (lr != XELL_RESULT_SUCCESS) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: xellSetSleepMode failed: %d", (int)lr);
        return false;
    }

    xefg_swapchain_properties_t runtimeProps = {};
    fr = p.xefgSwapChainGetPropertiesFn(p.xefgCtx, &runtimeProps);
    if (fr < 0 || runtimeProps.maxSupportedInterpolations < 1) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: device does not support frame generation (res=%d, max=%u)",
                    (int)fr, runtimeProps.maxSupportedInterpolations);
        return false;
    }
    p.maxSupportedInterp = runtimeProps.maxSupportedInterpolations;

    // Initialize proxy swapchain (3 backbuffers, flip discard, 2x frame generation)
    DXGI_SWAP_CHAIN_DESC1 scDesc = swapChainDesc;
    scDesc.BufferCount = 3;
    scDesc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    scDesc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    scDesc.Scaling = DXGI_SCALING_STRETCH;

    xefg_swapchain_d3d12_init_params_t initParams = {};
    initParams.maxInterpolatedFrames = 1;
    initParams.uiMode = XEFG_SWAPCHAIN_UI_MODE_NONE;

    xefg_swapchain_properties_t scProps = {};
    fr = p.xefgSwapChainD3D12GetPropertiesFn(p.xefgCtx, &initParams, scDesc.Width, scDesc.Height, scDesc.Format, &scProps);
    if (fr < 0 || scProps.maxSupportedInterpolations < 1) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: GetProperties failed: %d", (int)fr);
        return false;
    }

    fr = p.xefgSwapChainD3D12InitFromSwapChainDescFn(
        p.xefgCtx, hwnd, &scDesc, nullptr, p.queue.Get(), dxgiFactory, &initParams);
    if (fr < 0) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: InitFromSwapChainDesc failed: %d", (int)fr);
        return false;
    }

    fr = p.xefgSwapChainD3D12GetSwapChainPtrFn(p.xefgCtx, IID_PPV_ARGS(&p.proxySwapChain));
    if (fr < 0 || !p.proxySwapChain) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: GetSwapChainPtr failed: %d", (int)fr);
        return false;
    }

    p.xefgSwapChainSetNumInterpolatedFramesFn(p.xefgCtx, 1);
    p.xefgSwapChainSetEnabledFn(p.xefgCtx, 1);
    p.fgEnabled = true;

    // Create optical flow compute pipelines from embedded DXIL resources
    p.rsLuma = createComputeRootSignature(p.d3d12Device.Get(), d3d12SerializeRootSigFn, 1, 1, 8, true);
    p.rsSearch = createComputeRootSignature(p.d3d12Device.Get(), d3d12SerializeRootSigFn, 4, 1, 8, true);
    p.rsSmooth = createComputeRootSignature(p.d3d12Device.Get(), d3d12SerializeRootSigFn, 2, 1, 4, false);
    p.rsValidate = createComputeRootSignature(p.d3d12Device.Get(), d3d12SerializeRootSigFn, 4, 1, 8, true);
    if (!p.rsLuma || !p.rsSearch || !p.rsSmooth || !p.rsValidate) {
        return false;
    }

    p.psoLuma = createComputePsoFromResource(p.d3d12Device.Get(), p.rsLuma.Get(), "xess_flow_luma.dxil");
    p.psoSearch = createComputePsoFromResource(p.d3d12Device.Get(), p.rsSearch.Get(), "xess_flow_search.dxil");
    p.psoSmooth = createComputePsoFromResource(p.d3d12Device.Get(), p.rsSmooth.Get(), "xess_flow_smooth.dxil");
    p.psoValidate = createComputePsoFromResource(p.d3d12Device.Get(), p.rsValidate.Get(), "xess_flow_validate.dxil");
    if (!p.psoLuma || !p.psoSearch || !p.psoSmooth || !p.psoValidate) {
        return false;
    }

    // Create descriptor heaps
    p.descInc = p.d3d12Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_DESCRIPTOR_HEAP_DESC hd = {};
    hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    hd.NumDescriptors = kDescriptorHeapCapacity;
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    if (FAILED(p.d3d12Device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&p.visibleHeap)))) {
        return false;
    }
    hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_NONE;
    if (FAILED(p.d3d12Device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&p.stagingHeap)))) {
        return false;
    }

    // Create shared D3D11 <-> D3D12 fence
    if (FAILED(p.d3d11Device->CreateFence(0, D3D11_FENCE_FLAG_SHARED, IID_PPV_ARGS(&p.d11ToD12Fence11)))) {
        return false;
    }
    HANDLE fenceHandle = nullptr;
    if (FAILED(p.d11ToD12Fence11->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &fenceHandle))) {
        return false;
    }
    hr = p.d3d12Device->OpenSharedHandle(fenceHandle, IID_PPV_ARGS(&p.d11ToD12Fence12));
    CloseHandle(fenceHandle);
    if (FAILED(hr)) {
        return false;
    }

    // Create display-sized shared D3D11 color texture
    if (!p.createSharedColorSurface(p.displayW, p.displayH)) {
        return false;
    }

    // Pre-initialize optical flow grid for the display aspect ratio
    if (!p.ensureFlowResources(p.displayW, p.displayH)) {
        return false;
    }

    p.initialized = true;
    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "XeSS-FG: initialized 2x proxy swapchain %ux%u (fmt=%u, maxInterp=%u, flow=%ux%u, adapter=%ls)",
                p.displayW, p.displayH, (unsigned)p.format, p.maxSupportedInterp,
                p.flowW, p.flowH, adapterDesc.Description);
    return true;
}

ID3D11RenderTargetView* D3D11XessFg::d3d11RenderTargetView() const
{
    return m_Impl->sharedRtv11.Get();
}

ID3D11Texture2D* D3D11XessFg::d3d11ColorTexture() const
{
    return m_Impl->sharedColor11.Get();
}

uint64_t D3D11XessFg::signalFrameReadyD3D11()
{
    auto& p = *m_Impl;
    if (!p.initialized || !p.d11ToD12Fence11) {
        return 0;
    }
    const UINT64 val = ++p.d11SignalValue;
    if (FAILED(p.d3d11Context->Signal(p.d11ToD12Fence11.Get(), val))) {
        return 0;
    }
    p.d3d11Context->Flush();
    return val;
}

HRESULT D3D11XessFg::presentFrame(uint64_t d3d11SignalVal,
                                  const RECT& videoRect,
                                  bool enableFg,
                                  bool resetHistory,
                                  bool isHdr,
                                  float frameRenderTimeMs,
                                  UINT syncInterval,
                                  UINT presentFlags)
{
    auto& p = *m_Impl;
    if (!p.initialized || !p.proxySwapChain || d3d11SignalVal == 0) {
        return E_FAIL;
    }

    // Clamp active video region to display bounds
    RECT region = videoRect;
    region.left = std::clamp<LONG>(region.left, 0, (LONG)p.displayW);
    region.top = std::clamp<LONG>(region.top, 0, (LONG)p.displayH);
    region.right = std::clamp<LONG>(region.right, region.left, (LONG)p.displayW);
    region.bottom = std::clamp<LONG>(region.bottom, region.top, (LONG)p.displayH);
    const UINT regW = (UINT)(region.right - region.left);
    const UINT regH = (UINT)(region.bottom - region.top);
    const bool validRegion = (regW >= 64 && regH >= 64);

    if (enableFg && validRegion) {
        if (!p.ensureFlowResources(regW, regH)) {
            enableFg = false;
        }
    }

    const bool wantFg = enableFg && validRegion;
    if (wantFg != p.fgEnabled) {
        p.xefgSwapChainSetEnabledFn(p.xefgCtx, wantFg ? 1u : 0u);
        p.fgEnabled = wantFg;
        if (!wantFg) {
            p.hasHistory = false;
        }
    }

    const uint32_t frameId = ++p.frameId;
    p.xellSleepFn(p.xellCtx, frameId);
    p.xellAddMarkerDataFn(p.xellCtx, frameId, XELL_SIMULATION_START);
    p.xellAddMarkerDataFn(p.xellCtx, frameId, XELL_SIMULATION_END);
    p.xellAddMarkerDataFn(p.xellCtx, frameId, XELL_RENDERSUBMIT_START);

    // Wait on GPU for D3D11 to finish rendering into sharedColor11
    p.queue->Wait(p.d11ToD12Fence12.Get(), d3d11SignalVal);

    p.cmdAlloc->Reset();
    p.cmdList->Reset(p.cmdAlloc.Get(), nullptr);

    ID3D12DescriptorHeap* heaps[] = { p.visibleHeap.Get() };
    p.cmdList->SetDescriptorHeaps(1, heaps);
    UINT dh = 0;

    const bool effectiveReset = resetHistory || !p.hasHistory;
    const int curSlot = p.curLumaSlot;
    const int prevSlot = curSlot ^ 1;

    if (wantFg) {
        // 1. Build 5-level luma pyramid from the active video region in sharedColor12
        p.cmdList->SetComputeRootSignature(p.rsLuma.Get());
        p.cmdList->SetPipelineState(p.psoLuma.Get());
        transition(p.cmdList.Get(), p.sharedColor12.Get(),
                   D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

        for (int l = 0; l < kPyramidLevels; ++l) {
            transition(p.cmdList.Get(), p.luma[curSlot][l].Get(),
                       D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            const UINT sIdx = dh++;
            const UINT uIdx = dh++;
            if (l == 0) {
                p.stageSrv(sIdx, p.sharedColor12.Get(), p.format);
            }
            else {
                p.stageSrv(sIdx, p.luma[curSlot][l - 1].Get(), DXGI_FORMAT_R16_FLOAT);
            }
            p.stageUav(uIdx, p.luma[curSlot][l].Get(), DXGI_FORMAT_R16_FLOAT);

            const uint32_t c[8] = {
                p.lvlW[l], p.lvlH[l],
                (uint32_t)region.left, (uint32_t)region.top, regW, regH,
                (uint32_t)(l == 0 ? 0 : 1),
                (uint32_t)(isHdr ? 1 : 0)
            };
            p.cmdList->SetComputeRootDescriptorTable(0, p.gpuHandle(sIdx));
            p.cmdList->SetComputeRootDescriptorTable(1, p.gpuHandle(uIdx));
            p.cmdList->SetComputeRoot32BitConstants(2, 8, c, 0);
            p.cmdList->Dispatch((p.lvlW[l] + 15) / 16, (p.lvlH[l] + 15) / 16, 1);

            transition(p.cmdList.Get(), p.luma[curSlot][l].Get(),
                       D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        }

        // 2. Bidirectional coarse-to-fine pyramidal optical flow + edge-aware smoothing
        if (!effectiveReset) {
            for (int dir = 0; dir < 2; ++dir) {
                const int srcS = (dir == 0) ? curSlot : prevSlot;
                const int refS = (dir == 0) ? prevSlot : curSlot;

                for (int l = kPyramidLevels - 1; l >= 0; --l) {
                    p.cmdList->SetComputeRootSignature(p.rsSearch.Get());
                    p.cmdList->SetPipelineState(p.psoSearch.Get());
                    transition(p.cmdList.Get(), p.flowRaw[dir][l].Get(),
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

                    const UINT sBase = dh; dh += 4;
                    const UINT uIdx = dh++;
                    p.stageSrv(sBase + 0, p.luma[srcS][l].Get(), DXGI_FORMAT_R16_FLOAT);
                    p.stageSrv(sBase + 1, p.luma[refS][l].Get(), DXGI_FORMAT_R16_FLOAT);
                    p.stageSrv(sBase + 2, (l + 1 < kPyramidLevels ? p.flowSmooth[dir][l + 1] : p.flowSmooth[dir][l]).Get(), DXGI_FORMAT_R16G16_FLOAT);
                    p.stageSrv(sBase + 3, p.flowSmooth[dir][l].Get(), DXGI_FORMAT_R16G16_FLOAT);
                    p.stageUav(uIdx, p.flowRaw[dir][l].Get(), DXGI_FORMAT_R16G16_FLOAT);

                    const uint32_t c[8] = {
                        p.lvlW[l], p.lvlH[l],
                        (l + 1 < kPyramidLevels ? p.lvlW[l + 1] : p.lvlW[l]),
                        (l + 1 < kPyramidLevels ? p.lvlH[l + 1] : p.lvlH[l]),
                        6u,
                        (uint32_t)(l == kPyramidLevels - 1 ? 1 : 0),
                        0u,
                        (uint32_t)(l == 0 ? 1 : 0)
                    };
                    p.cmdList->SetComputeRootDescriptorTable(0, p.gpuHandle(sBase));
                    p.cmdList->SetComputeRootDescriptorTable(1, p.gpuHandle(uIdx));
                    p.cmdList->SetComputeRoot32BitConstants(2, 8, c, 0);
                    p.cmdList->Dispatch((p.lvlW[l] + 15) / 16, (p.lvlH[l] + 15) / 16, 1);

                    transition(p.cmdList.Get(), p.flowRaw[dir][l].Get(),
                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);

                    p.cmdList->SetComputeRootSignature(p.rsSmooth.Get());
                    p.cmdList->SetPipelineState(p.psoSmooth.Get());
                    transition(p.cmdList.Get(), p.flowSmooth[dir][l].Get(),
                               D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

                    const UINT smBase = dh; dh += 2;
                    const UINT smUav = dh++;
                    p.stageSrv(smBase + 0, p.flowRaw[dir][l].Get(), DXGI_FORMAT_R16G16_FLOAT);
                    p.stageSrv(smBase + 1, p.luma[srcS][l].Get(), DXGI_FORMAT_R16_FLOAT);
                    p.stageUav(smUav, p.flowSmooth[dir][l].Get(), DXGI_FORMAT_R16G16_FLOAT);

                    const uint32_t sc[4] = { p.lvlW[l], p.lvlH[l], 0u, 0u };
                    p.cmdList->SetComputeRootDescriptorTable(0, p.gpuHandle(smBase));
                    p.cmdList->SetComputeRootDescriptorTable(1, p.gpuHandle(smUav));
                    p.cmdList->SetComputeRoot32BitConstants(2, 4, sc, 0);
                    p.cmdList->Dispatch((p.lvlW[l] + 15) / 16, (p.lvlH[l] + 15) / 16, 1);

                    transition(p.cmdList.Get(), p.flowSmooth[dir][l].Get(),
                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
                }
            }
        }

        // 3. Forward-backward + photometric validation -> motionOut (low-res MV pixels, scale = 1.0)
        p.cmdList->SetComputeRootSignature(p.rsValidate.Get());
        p.cmdList->SetPipelineState(p.psoValidate.Get());
        transition(p.cmdList.Get(), p.motionOut.Get(),
                   D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);

        const UINT vBase = dh; dh += 4;
        const UINT vUav = dh++;
        p.stageSrv(vBase + 0, p.flowSmooth[0][0].Get(), DXGI_FORMAT_R16G16_FLOAT);
        p.stageSrv(vBase + 1, p.flowSmooth[1][0].Get(), DXGI_FORMAT_R16G16_FLOAT);
        p.stageSrv(vBase + 2, p.luma[prevSlot][0].Get(), DXGI_FORMAT_R16_FLOAT);
        p.stageSrv(vBase + 3, p.luma[curSlot][0].Get(), DXGI_FORMAT_R16_FLOAT);
        p.stageUav(vUav, p.motionOut.Get(), DXGI_FORMAT_R16G16_FLOAT);

        struct ValidateConsts {
            uint32_t w, h, rst, pad0;
            float sx, sy, pad1, pad2;
        } vc = { p.flowW, p.flowH, effectiveReset ? 1u : 0u, 0u, 1.0f, 1.0f, 0.0f, 0.0f };

        p.cmdList->SetComputeRootDescriptorTable(0, p.gpuHandle(vBase));
        p.cmdList->SetComputeRootDescriptorTable(1, p.gpuHandle(vUav));
        p.cmdList->SetComputeRoot32BitConstants(2, 8, &vc, 0);
        p.cmdList->Dispatch((p.flowW + 15) / 16, (p.flowH + 15) / 16, 1);

        transition(p.cmdList.Get(), p.motionOut.Get(),
                   D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    }

    // 4. Copy shared color texture into the XeSS-FG proxy swapchain backbuffer
    const UINT bbIdx = p.proxySwapChain->GetCurrentBackBufferIndex();
    ComPtr<ID3D12Resource> backBuffer;
    HRESULT hr = p.proxySwapChain->GetBuffer(bbIdx, IID_PPV_ARGS(&backBuffer));
    if (FAILED(hr)) {
        p.cmdList->Close();
        return hr;
    }

    transition(p.cmdList.Get(), p.sharedColor12.Get(),
               wantFg ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE : D3D12_RESOURCE_STATE_COMMON,
               D3D12_RESOURCE_STATE_COPY_SOURCE);
    transition(p.cmdList.Get(), backBuffer.Get(),
               D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_COPY_DEST);
    p.cmdList->CopyResource(backBuffer.Get(), p.sharedColor12.Get());
    transition(p.cmdList.Get(), backBuffer.Get(),
               D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PRESENT);
    transition(p.cmdList.Get(), p.sharedColor12.Get(),
               D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);

    // 5. Tag resources and constants for Intel XeSS-FG
    if (wantFg) {
        const bool letterboxed = (region.left != 0 || region.top != 0 ||
                                  regW != p.displayW || regH != p.displayH);
        if (letterboxed) {
            xefg_swapchain_d3d12_resource_data_t bbData = {};
            bbData.type = XEFG_SWAPCHAIN_RES_BACKBUFFER;
            bbData.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
            bbData.resourceBase = { (uint32_t)region.left, (uint32_t)region.top };
            bbData.resourceSize = { regW, regH };
            bbData.pResource = backBuffer.Get();
            bbData.incomingState = D3D12_RESOURCE_STATE_PRESENT;
            p.xefgSwapChainD3D12TagFrameResourceFn(p.xefgCtx, nullptr, frameId, &bbData);
        }

        xefg_swapchain_d3d12_resource_data_t mvData = {};
        mvData.type = XEFG_SWAPCHAIN_RES_MOTION_VECTOR;
        mvData.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
        mvData.resourceBase = { 0, 0 };
        mvData.resourceSize = { p.flowW, p.flowH };
        mvData.pResource = p.motionOut.Get();
        mvData.incomingState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        p.xefgSwapChainD3D12TagFrameResourceFn(p.xefgCtx, nullptr, frameId, &mvData);

        xefg_swapchain_d3d12_resource_data_t depthData = {};
        depthData.type = XEFG_SWAPCHAIN_RES_DEPTH;
        depthData.validity = XEFG_SWAPCHAIN_RV_UNTIL_NEXT_PRESENT;
        depthData.resourceBase = { 0, 0 };
        depthData.resourceSize = { p.flowW, p.flowH };
        depthData.pResource = p.depthTex.Get();
        depthData.incomingState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        p.xefgSwapChainD3D12TagFrameResourceFn(p.xefgCtx, nullptr, frameId, &depthData);

        xefg_swapchain_frame_constant_data_t fc = {};
        for (int i = 0; i < 4; ++i) {
            fc.viewMatrix[i * 5] = 1.0f;
            fc.projectionMatrix[i * 5] = 1.0f;
        }
        fc.motionVectorScaleX = 1.0f;
        fc.motionVectorScaleY = 1.0f;
        fc.resetHistory = effectiveReset ? 1u : 0u;
        fc.frameRenderTime = frameRenderTimeMs;
        p.xefgSwapChainTagFrameConstantsFn(p.xefgCtx, frameId, &fc);
    }

    p.cmdList->Close();
    ID3D12CommandList* lists[] = { p.cmdList.Get() };
    p.queue->ExecuteCommandLists(1, lists);

    p.xellAddMarkerDataFn(p.xellCtx, frameId, XELL_RENDERSUBMIT_END);
    if (wantFg) {
        p.xefgSwapChainSetPresentIdFn(p.xefgCtx, frameId);
    }
    p.xellAddMarkerDataFn(p.xellCtx, frameId, XELL_PRESENT_START);

    hr = p.proxySwapChain->Present(syncInterval, presentFlags);

    p.xellAddMarkerDataFn(p.xellCtx, frameId, XELL_PRESENT_END);

    // Wait for our optical flow & copy command list before returning so sharedColor11
    // is safe for D3D11 to write the next decoded frame into.
    p.waitGpuIdle();

    if (SUCCEEDED(hr)) {
        p.presentedFrames++;
        if (wantFg) {
            xefg_swapchain_present_status_t st = {};
            if (p.xefgSwapChainGetLastPresentStatusFn(p.xefgCtx, &st) == XEFG_SWAPCHAIN_RESULT_SUCCESS) {
                if (st.isFrameGenEnabled && st.frameGenResult == XEFG_SWAPCHAIN_RESULT_SUCCESS && st.framesPresented > 1) {
                    p.generatedFrames += (st.framesPresented - 1);
                    p.consecutiveErrors = 0;
                }
                else if (st.frameGenResult < 0) {
                    if (++p.consecutiveErrors == 1 || p.consecutiveErrors % 60 == 0) {
                        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                                    "XeSS-FG: present status error %d (enabled=%u, presented=%u)",
                                    (int)st.frameGenResult, st.isFrameGenEnabled, st.framesPresented);
                    }
                }
            }
            p.curLumaSlot ^= 1;
            p.hasHistory = true;
        }
    }

    return hr;
}

bool D3D11XessFg::resize(int width, int height)
{
    auto& p = *m_Impl;
    if (!p.initialized || !p.proxySwapChain || width <= 0 || height <= 0) {
        return false;
    }

    p.waitGpuIdle();
    p.sharedRtv11.Reset();
    p.sharedColor11.Reset();
    p.sharedColor12.Reset();
    p.hasHistory = false;

    HRESULT hr = p.proxySwapChain->ResizeBuffers(0, (UINT)width, (UINT)height, DXGI_FORMAT_UNKNOWN, p.swapChainFlags);
    if (FAILED(hr)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "XeSS-FG: ResizeBuffers(%dx%d) failed: 0x%08X",
                     width, height, (unsigned)hr);
        return false;
    }

    p.displayW = (UINT)width;
    p.displayH = (UINT)height;
    return p.createSharedColorSurface(p.displayW, p.displayH);
}

HRESULT D3D11XessFg::setColorSpace(DXGI_COLOR_SPACE_TYPE colorSpace)
{
    auto& p = *m_Impl;
    if (!p.proxySwapChain) {
        return E_FAIL;
    }
    return p.proxySwapChain->SetColorSpace1(colorSpace);
}

void D3D11XessFg::reset()
{
    m_Impl->hasHistory = false;
}

int D3D11XessFg::activeFlowHeight() const
{
    return (int)m_Impl->flowH;
}

uint32_t D3D11XessFg::maxSupportedInterpolations() const
{
    return m_Impl->maxSupportedInterp;
}

uint64_t D3D11XessFg::generatedFrames() const
{
    return m_Impl->generatedFrames;
}

uint64_t D3D11XessFg::presentedFrames() const
{
    return m_Impl->presentedFrames;
}

bool D3D11XessFg::isActive() const
{
    return m_Impl->initialized && m_Impl->fgEnabled;
}
