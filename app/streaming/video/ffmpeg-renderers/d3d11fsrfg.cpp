#include "d3d11fsrfg.h"

#include <d3d12.h>
#include <dxgi1_6.h>
#include <SDL.h>

#ifndef _WINDOWS
#define _WINDOWS
#endif
#include <ffx_api.h>
#include <ffx_api_loader.h>
#include <ffx_framegeneration.h>
#include <dx12/ffx_api_dx12.h>
#include <dx12/ffx_api_framegeneration_dx12.h>

#include <cmath>
#include <cstring>
#include <filesystem>
#include <string>
#include <string_view>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

// Abandon FSR 3.1 for this session after this many consecutive errors/timeouts
constexpr int k_MaxConsecutiveFailures = 20;

using PFN_D3D12CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);

std::filesystem::path executableDirectory()
{
    wchar_t buf[MAX_PATH * 4] = {};
    DWORD len = GetModuleFileNameW(nullptr, buf, (DWORD)std::size(buf));
    if (len == 0 || len >= std::size(buf)) {
        return {};
    }
    return std::filesystem::path(buf).parent_path();
}

bool resolveRuntimePaths(std::filesystem::path& loaderPath, std::filesystem::path& providerPath)
{
    const auto dir = executableDirectory();
    if (dir.empty()) {
        return false;
    }

    const std::filesystem::path candidates[] = {
        dir,
        dir / L"fidelityfx",
    };

    for (const auto& root : candidates) {
        auto loader = root / L"amd_fidelityfx_loader_dx12.dll";
        auto provider = root / L"amd_fidelityfx_framegeneration_dx12.dll";
        std::error_code ec1, ec2;
        if (std::filesystem::is_regular_file(loader, ec1) &&
            std::filesystem::is_regular_file(provider, ec2)) {
            loaderPath = std::move(loader);
            providerPath = std::move(provider);
            return true;
        }
    }
    return false;
}

uint32_t surfaceFormatFromDxgi(DXGI_FORMAT format)
{
    switch (format) {
    case DXGI_FORMAT_R8G8B8A8_UNORM:       return FFX_API_SURFACE_FORMAT_R8G8B8A8_UNORM;
    case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:  return FFX_API_SURFACE_FORMAT_R8G8B8A8_SRGB;
    case DXGI_FORMAT_R10G10B10A2_UNORM:    return FFX_API_SURFACE_FORMAT_R10G10B10A2_UNORM;
    case DXGI_FORMAT_R16G16B16A16_FLOAT:   return FFX_API_SURFACE_FORMAT_R16G16B16A16_FLOAT;
    case DXGI_FORMAT_R16G16_FLOAT:         return FFX_API_SURFACE_FORMAT_R16G16_FLOAT;
    case DXGI_FORMAT_R32_FLOAT:            return FFX_API_SURFACE_FORMAT_R32_FLOAT;
    default:                               return FFX_API_SURFACE_FORMAT_UNKNOWN;
    }
}

FfxApiResource makeApiResource(ID3D12Resource* resource, uint32_t state)
{
    FfxApiResource api = {};
    if (resource == nullptr) {
        return api;
    }

    const D3D12_RESOURCE_DESC desc = resource->GetDesc();
    api.resource = resource;
    api.description.type = FFX_API_RESOURCE_TYPE_TEXTURE2D;
    api.description.format = surfaceFormatFromDxgi(desc.Format);
    api.description.width = (uint32_t)desc.Width;
    api.description.height = desc.Height;
    api.description.depth = desc.DepthOrArraySize;
    api.description.mipCount = desc.MipLevels;
    api.description.flags = 0;
    api.description.usage = FFX_API_RESOURCE_USAGE_READ_ONLY;
    if ((desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) != 0) {
        api.description.usage |= FFX_API_RESOURCE_USAGE_UAV;
    }
    api.state = state;
    return api;
}

const char* ffxReturnName(ffxReturnCode_t code)
{
    switch (code) {
    case FFX_API_RETURN_OK:                              return "OK";
    case FFX_API_RETURN_ERROR:                           return "ERROR";
    case FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE:          return "ERROR_UNKNOWN_DESCTYPE";
    case FFX_API_RETURN_ERROR_RUNTIME_ERROR:             return "ERROR_RUNTIME_ERROR";
    case FFX_API_RETURN_NO_PROVIDER:                     return "NO_PROVIDER";
    case FFX_API_RETURN_ERROR_MEMORY:                    return "ERROR_MEMORY";
    case FFX_API_RETURN_ERROR_PARAMETER:                 return "ERROR_PARAMETER";
    case FFX_API_RETURN_PROVIDER_NO_SUPPORT_NEW_DESCTYPE: return "PROVIDER_NO_SUPPORT_NEW_DESCTYPE";
    default:                                             return "OTHER";
    }
}

// Keep FidelityFX runtime DLLs resident once loaded (matching AMD/Veyra guidance)
HMODULE loadResidentModule(const std::filesystem::path& path)
{
    HMODULE existing = GetModuleHandleW(path.c_str());
    if (existing != nullptr) {
        return existing;
    }
    return LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
}

} // namespace

struct D3D11FsrFg::Impl
{
    ComPtr<ID3D11Device5> d3d11Device;
    ComPtr<ID3D11DeviceContext4> d3d11Context;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    uint32_t width = 0;
    uint32_t height = 0;

    // D3D12 side (same adapter as d3d11Device)
    ComPtr<ID3D12Device> d3d12Device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> cmdAlloc;
    ComPtr<ID3D12GraphicsCommandList> cmdList;

    // Shared GPU fence (D3D12 owns creation, D3D11 opens shared handle)
    ComPtr<ID3D12Fence> fence12;
    ComPtr<ID3D11Fence> fence11;
    HANDLE fenceEvent = nullptr;
    uint64_t fenceValue = 0;
    uint64_t lastSubmitted12 = 0;

    // Shared D3D11 <-> D3D12 textures
    ComPtr<ID3D11Texture2D> color11;
    ComPtr<ID3D12Resource> color12;

    ComPtr<ID3D11Texture2D> motion11;
    ComPtr<ID3D11UnorderedAccessView> motionUav11;
    ComPtr<ID3D12Resource> motion12;

    ComPtr<ID3D11Texture2D> output11;
    ComPtr<ID3D11ShaderResourceView> outputSrv11;
    ComPtr<ID3D12Resource> output12;

    // Constant depth buffer (0.5f) owned by D3D12
    ComPtr<ID3D12Resource> depth12;

    // FidelityFX FSR 3.1 context
    ffxFunctions ffx = {};
    ffxContext fgContext = nullptr;
    std::string providerVersion;
    uint64_t frameId = 0;
    bool needsReset = true;
    int consecutiveFailures = 0;
    bool fatalFailure = false;

    // Performance counters
    uint64_t interpolatedFrames = 0;
    uint64_t missedFrames = 0;
    uint64_t totalWaitUs = 0;

    ~Impl()
    {
        if (interpolatedFrames + missedFrames > 0) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "FSR 3.1 FG (%s): %llu frames generated, %llu missed, %.2f ms average wait",
                        providerVersion.c_str(),
                        (unsigned long long)interpolatedFrames,
                        (unsigned long long)missedFrames,
                        interpolatedFrames ? totalWaitUs / 1000.0 / interpolatedFrames : 0.0);
        }

        drainD3D12();

        if (fgContext != nullptr && ffx.DestroyContext != nullptr) {
            ffx.DestroyContext(&fgContext, nullptr);
            fgContext = nullptr;
        }

        if (fenceEvent != nullptr) {
            CloseHandle(fenceEvent);
            fenceEvent = nullptr;
        }
    }

    void drainD3D12()
    {
        if (!queue || !fence12 || !fenceEvent) {
            return;
        }
        const uint64_t drainVal = ++fenceValue;
        if (SUCCEEDED(queue->Signal(fence12.Get(), drainVal))) {
            if (fence12->GetCompletedValue() < drainVal &&
                SUCCEEDED(fence12->SetEventOnCompletion(drainVal, fenceEvent))) {
                WaitForSingleObject(fenceEvent, 2000);
            }
        }
    }

    bool waitForFence(uint64_t value, DWORD timeoutMs)
    {
        if (value == 0 || !fence12 || !fenceEvent) {
            return true;
        }
        if (fence12->GetCompletedValue() >= value) {
            return true;
        }
        if (FAILED(fence12->SetEventOnCompletion(value, fenceEvent))) {
            return false;
        }
        return WaitForSingleObject(fenceEvent, timeoutMs) == WAIT_OBJECT_0;
    }

    bool createSharedTexture(DXGI_FORMAT texFormat, UINT bindFlags11,
                             ComPtr<ID3D11Texture2D>& out11,
                             ComPtr<ID3D12Resource>& out12)
    {
        D3D11_TEXTURE2D_DESC desc = {};
        desc.Width = width;
        desc.Height = height;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = texFormat;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = bindFlags11;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

        HRESULT hr = d3d11Device->CreateTexture2D(&desc, nullptr, &out11);
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "FSR 3.1 FG: CreateTexture2D(format=%d, bind=0x%x) failed: 0x%x",
                         (int)texFormat, bindFlags11, hr);
            return false;
        }

        ComPtr<IDXGIResource1> dxgiRes;
        hr = out11.As(&dxgiRes);
        if (FAILED(hr)) {
            return false;
        }

        HANDLE sharedHandle = nullptr;
        hr = dxgiRes->CreateSharedHandle(nullptr, GENERIC_ALL, nullptr, &sharedHandle);
        if (FAILED(hr) || sharedHandle == nullptr) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "FSR 3.1 FG: CreateSharedHandle(texture) failed: 0x%x",
                         hr);
            return false;
        }

        hr = d3d12Device->OpenSharedHandle(sharedHandle, IID_PPV_ARGS(&out12));
        CloseHandle(sharedHandle);
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "FSR 3.1 FG: ID3D12Device::OpenSharedHandle(texture) failed: 0x%x",
                         hr);
            return false;
        }

        return true;
    }

    bool createConstantDepthTexture()
    {
        D3D12_RESOURCE_DESC texDesc = {};
        texDesc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        texDesc.Width = width;
        texDesc.Height = height;
        texDesc.DepthOrArraySize = 1;
        texDesc.MipLevels = 1;
        texDesc.Format = DXGI_FORMAT_R32_FLOAT;
        texDesc.SampleDesc.Count = 1;
        texDesc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;

        D3D12_HEAP_PROPERTIES defaultHeap = {};
        defaultHeap.Type = D3D12_HEAP_TYPE_DEFAULT;

        HRESULT hr = d3d12Device->CreateCommittedResource(
            &defaultHeap, D3D12_HEAP_FLAG_NONE, &texDesc,
            D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&depth12));
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION,
                         "FSR 3.1 FG: failed to create D3D12 depth texture: 0x%x", hr);
            return false;
        }

        D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
        UINT numRows = 0;
        UINT64 rowSize = 0;
        UINT64 totalBytes = 0;
        d3d12Device->GetCopyableFootprints(&texDesc, 0, 1, 0, &footprint, &numRows, &rowSize, &totalBytes);

        D3D12_RESOURCE_DESC bufDesc = {};
        bufDesc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        bufDesc.Width = totalBytes;
        bufDesc.Height = 1;
        bufDesc.DepthOrArraySize = 1;
        bufDesc.MipLevels = 1;
        bufDesc.SampleDesc.Count = 1;
        bufDesc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

        D3D12_HEAP_PROPERTIES uploadHeap = {};
        uploadHeap.Type = D3D12_HEAP_TYPE_UPLOAD;

        ComPtr<ID3D12Resource> uploadBuf;
        hr = d3d12Device->CreateCommittedResource(
            &uploadHeap, D3D12_HEAP_FLAG_NONE, &bufDesc,
            D3D12_RESOURCE_STATE_GENERIC_READ, nullptr, IID_PPV_ARGS(&uploadBuf));
        if (FAILED(hr)) {
            return false;
        }

        uint8_t* mapped = nullptr;
        D3D12_RANGE noRead = { 0, 0 };
        hr = uploadBuf->Map(0, &noRead, reinterpret_cast<void**>(&mapped));
        if (FAILED(hr)) {
            return false;
        }

        const float midDepth = 0.5f;
        for (UINT y = 0; y < numRows; ++y) {
            float* row = reinterpret_cast<float*>(mapped + footprint.Offset + (size_t)y * footprint.Footprint.RowPitch);
            for (uint32_t x = 0; x < width; ++x) {
                row[x] = midDepth;
            }
        }
        uploadBuf->Unmap(0, nullptr);

        if (FAILED(cmdAlloc->Reset()) || FAILED(cmdList->Reset(cmdAlloc.Get(), nullptr))) {
            return false;
        }

        D3D12_TEXTURE_COPY_LOCATION dst = {};
        dst.pResource = depth12.Get();
        dst.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        dst.SubresourceIndex = 0;

        D3D12_TEXTURE_COPY_LOCATION src = {};
        src.pResource = uploadBuf.Get();
        src.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        src.PlacedFootprint = footprint;

        cmdList->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

        D3D12_RESOURCE_BARRIER barrier = {};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition.pResource = depth12.Get();
        barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
        barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
        cmdList->ResourceBarrier(1, &barrier);

        if (FAILED(cmdList->Close())) {
            return false;
        }

        ID3D12CommandList* lists[] = { cmdList.Get() };
        queue->ExecuteCommandLists(1, lists);
        drainD3D12();
        return true;
    }

    bool initFidelityFx()
    {
        std::filesystem::path loaderPath, providerPath;
        if (!resolveRuntimePaths(loaderPath, providerPath)) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "FSR 3.1 FG: runtime DLLs not found beside executable");
            return false;
        }

        HMODULE loaderMod = loadResidentModule(loaderPath);
        HMODULE providerMod = loadResidentModule(providerPath);
        if (!loaderMod || !providerMod) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "FSR 3.1 FG: failed to load FidelityFX DLLs (error %lu)",
                        GetLastError());
            return false;
        }

        ffxLoadFunctions(&ffx, loaderMod);
        if (!ffx.CreateContext || !ffx.DestroyContext || !ffx.Query || !ffx.Configure || !ffx.Dispatch) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "FSR 3.1 FG: FidelityFX loader missing required entry points");
            return false;
        }

        uint64_t count = 0;
        ffxQueryDescGetVersions versions = {};
        versions.header.type = FFX_API_QUERY_DESC_TYPE_GET_VERSIONS;
        versions.createDescType = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
        versions.device = d3d12Device.Get();
        versions.outputCount = &count;
        ffxReturnCode_t rc = ffx.Query(nullptr, &versions.header);
        if (rc != FFX_API_RETURN_OK || count == 0 || count > 64) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "FSR 3.1 FG: version query failed (%s, count=%llu)",
                        ffxReturnName(rc), (unsigned long long)count);
            return false;
        }

        std::vector<uint64_t> ids((size_t)count, 0);
        std::vector<const char*> names((size_t)count, nullptr);
        versions.versionIds = ids.data();
        versions.versionNames = names.data();
        rc = ffx.Query(nullptr, &versions.header);
        if (rc != FFX_API_RETURN_OK) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "FSR 3.1 FG: version list read failed (%s)", ffxReturnName(rc));
            return false;
        }

        // Select the newest 3.1.x analytical provider (works cross-vendor on AMD/NVIDIA/Intel)
        uint64_t selected = 0;
        for (size_t i = 0; i < (size_t)count; ++i) {
            const std::string_view name = names[i] ? names[i] : "unknown";
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "FSR 3.1 FG: available provider id=0x%llX name=%s",
                        (unsigned long long)ids[i], name.data());
            if (name.find("3.1.") != std::string_view::npos && (!selected || ids[i] > selected)) {
                selected = ids[i];
            }
        }
        if (selected == 0) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "FSR 3.1 FG: no 3.1.x provider available on this GPU");
            return false;
        }

        ffxOverrideVersion overrideVer = {};
        overrideVer.header.type = FFX_API_DESC_TYPE_OVERRIDE_VERSION;
        overrideVer.versionId = selected;

        ffxCreateContextDescFrameGenerationVersion apiVer = {};
        apiVer.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION_VERSION;
        apiVer.version = FFX_FRAMEGENERATION_VERSION;
        apiVer.header.pNext = &overrideVer.header;

        ffxCreateBackendDX12Desc backend = {};
        backend.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_DX12;
        backend.device = d3d12Device.Get();
        backend.header.pNext = &apiVer.header;

        ffxCreateContextDescFrameGeneration desc = {};
        desc.header.type = FFX_API_CREATE_CONTEXT_DESC_TYPE_FRAMEGENERATION;
        desc.header.pNext = &backend.header;
        desc.flags = FFX_FRAMEGENERATION_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS |
                     ((format == DXGI_FORMAT_R10G10B10A2_UNORM || format == DXGI_FORMAT_R16G16B16A16_FLOAT)
                          ? FFX_FRAMEGENERATION_ENABLE_HIGH_DYNAMIC_RANGE
                          : 0);
        desc.displaySize = { width, height };
        desc.maxRenderSize = { width, height };
        desc.backBufferFormat = surfaceFormatFromDxgi(format);

        rc = ffx.CreateContext(&fgContext, &desc.header, nullptr);
        if (rc == FFX_API_RETURN_ERROR_PARAMETER) {
            // Older provider DLL paired with newer SDK headers: retry without apiVer descriptor
            if (fgContext != nullptr) {
                ffx.DestroyContext(&fgContext, nullptr);
                fgContext = nullptr;
            }
            backend.header.pNext = &overrideVer.header;
            rc = ffx.CreateContext(&fgContext, &desc.header, nullptr);
        }
        if (rc != FFX_API_RETURN_OK || fgContext == nullptr) {
            SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                        "FSR 3.1 FG: CreateContext failed (%s, 0x%X)",
                        ffxReturnName(rc), (unsigned)rc);
            return false;
        }

        ffxQueryGetProviderVersion actual = {};
        actual.header.type = FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION;
        if (ffx.Query(&fgContext, &actual.header) == FFX_API_RETURN_OK && actual.versionName != nullptr) {
            providerVersion = actual.versionName;
        }
        else {
            providerVersion = "3.1";
        }

        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "FSR 3.1 FG: initialized provider %s (%ux%u, format=%d)",
                    providerVersion.c_str(), width, height, (int)format);
        return true;
    }
};

D3D11FsrFg::D3D11FsrFg() = default;
D3D11FsrFg::~D3D11FsrFg() = default;

bool D3D11FsrFg::isRuntimePresent()
{
    std::filesystem::path loader, provider;
    return resolveRuntimePaths(loader, provider);
}

bool D3D11FsrFg::initialize(ID3D11Device5* d3d11Device, ID3D11DeviceContext4* d3d11Context,
                            DXGI_FORMAT format, int width, int height)
{
    if (!d3d11Device || !d3d11Context || width <= 0 || height <= 0 ||
        surfaceFormatFromDxgi(format) == FFX_API_SURFACE_FORMAT_UNKNOWN) {
        return false;
    }

    auto impl = std::make_unique<Impl>();
    impl->d3d11Device = d3d11Device;
    impl->d3d11Context = d3d11Context;
    impl->format = format;
    impl->width = (uint32_t)width;
    impl->height = (uint32_t)height;

    // Resolve the exact DXGI adapter backing the D3D11 render device
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(d3d11Device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) ||
        FAILED(dxgiDevice->GetAdapter(&adapter))) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "FSR 3.1 FG: unable to query DXGI adapter");
        return false;
    }

    HMODULE d3d12Mod = LoadLibraryW(L"d3d12.dll");
    auto createD3D12Device = d3d12Mod
        ? reinterpret_cast<PFN_D3D12CreateDevice>(GetProcAddress(d3d12Mod, "D3D12CreateDevice"))
        : nullptr;
    if (!createD3D12Device) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "FSR 3.1 FG: d3d12.dll unavailable");
        return false;
    }

    HRESULT hr = createD3D12Device(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&impl->d3d12Device));
    if (FAILED(hr)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "FSR 3.1 FG: D3D12CreateDevice failed: 0x%x", hr);
        return false;
    }

    D3D12_COMMAND_QUEUE_DESC qdesc = {};
    qdesc.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qdesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    hr = impl->d3d12Device->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&impl->queue));
    if (FAILED(hr)) {
        // High-priority queue may require elevated rights on some drivers; retry with normal priority
        qdesc.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        hr = impl->d3d12Device->CreateCommandQueue(&qdesc, IID_PPV_ARGS(&impl->queue));
    }
    if (FAILED(hr)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "FSR 3.1 FG: CreateCommandQueue failed: 0x%x", hr);
        return false;
    }

    if (FAILED(impl->d3d12Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                         IID_PPV_ARGS(&impl->cmdAlloc))) ||
        FAILED(impl->d3d12Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT,
                                                    impl->cmdAlloc.Get(), nullptr,
                                                    IID_PPV_ARGS(&impl->cmdList))) ||
        FAILED(impl->cmdList->Close())) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "FSR 3.1 FG: failed to create D3D12 command list");
        return false;
    }

    // Create shared D3D12 <-> D3D11 fence
    hr = impl->d3d12Device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&impl->fence12));
    if (FAILED(hr)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "FSR 3.1 FG: CreateFence failed: 0x%x", hr);
        return false;
    }

    HANDLE fenceHandle = nullptr;
    hr = impl->d3d12Device->CreateSharedHandle(impl->fence12.Get(), nullptr, GENERIC_ALL, nullptr, &fenceHandle);
    if (FAILED(hr) || fenceHandle == nullptr) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "FSR 3.1 FG: CreateSharedHandle(fence) failed: 0x%x", hr);
        return false;
    }

    hr = d3d11Device->OpenSharedFence(fenceHandle, IID_PPV_ARGS(&impl->fence11));
    CloseHandle(fenceHandle);
    if (FAILED(hr)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "FSR 3.1 FG: OpenSharedFence failed: 0x%x", hr);
        return false;
    }

    impl->fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (impl->fenceEvent == nullptr) {
        return false;
    }

    // Create shared color, motion, and output textures
    if (!impl->createSharedTexture(format, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET,
                                   impl->color11, impl->color12) ||
        !impl->createSharedTexture(DXGI_FORMAT_R16G16_FLOAT,
                                   D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                                   impl->motion11, impl->motion12) ||
        !impl->createSharedTexture(format, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                                   impl->output11, impl->output12)) {
        return false;
    }

    if (FAILED(d3d11Device->CreateUnorderedAccessView(impl->motion11.Get(), nullptr, &impl->motionUav11)) ||
        FAILED(d3d11Device->CreateShaderResourceView(impl->output11.Get(), nullptr, &impl->outputSrv11))) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "FSR 3.1 FG: failed to create D3D11 shared views");
        return false;
    }

    if (!impl->createConstantDepthTexture()) {
        return false;
    }

    if (!impl->initFidelityFx()) {
        return false;
    }

    m = std::move(impl);
    return true;
}

ID3D11UnorderedAccessView* D3D11FsrFg::motionUav() const
{
    return m ? m->motionUav11.Get() : nullptr;
}

uint64_t D3D11FsrFg::prepareD3D11(ID3D11Texture2D* currentFrame)
{
    if (!m || m->fatalFailure || currentFrame == nullptr) {
        return 0;
    }

    // Make sure the previous D3D12 command list finished before overwriting shared inputs
    if (m->lastSubmitted12 != 0 && !m->waitForFence(m->lastSubmitted12, 100)) {
        m->consecutiveFailures++;
        m->missedFrames++;
        return 0;
    }

    m->d3d11Context->CopyResource(m->color11.Get(), currentFrame);

    const uint64_t signalVal = ++m->fenceValue;
    if (FAILED(m->d3d11Context->Signal(m->fence11.Get(), signalVal))) {
        m->consecutiveFailures++;
        return 0;
    }
    m->d3d11Context->Flush();
    return signalVal;
}

bool D3D11FsrFg::dispatchAndWait(uint64_t signalValue, bool reset, float elapsedMs, uint64_t timeoutUs)
{
    if (!m || m->fatalFailure || signalValue == 0) {
        return false;
    }

    const bool doReset = reset || m->needsReset;

    LARGE_INTEGER freq, start, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&start);

    if (FAILED(m->cmdAlloc->Reset()) || FAILED(m->cmdList->Reset(m->cmdAlloc.Get(), nullptr))) {
        m->consecutiveFailures++;
        m->missedFrames++;
        return false;
    }

    ffxConfigureDescFrameGeneration configure = {};
    configure.header.type = FFX_API_CONFIGURE_DESC_TYPE_FRAMEGENERATION;
    configure.flags = FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY;
    configure.frameGenerationEnabled = true;
    configure.frameID = m->frameId;
    configure.generationRect = { 0, 0, (int32_t)m->width, (int32_t)m->height };

    ffxReturnCode_t rc = m->ffx.Configure(&m->fgContext, &configure.header);
    if (rc != FFX_API_RETURN_OK) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "FSR 3.1 FG: Configure failed (%s)", ffxReturnName(rc));
        m->cmdList->Close();
        m->consecutiveFailures++;
        m->missedFrames++;
        return false;
    }

    ffxDispatchDescFrameGenerationPrepareV2 prepare = {};
    prepare.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION_PREPARE_V2;
    prepare.commandList = m->cmdList.Get();
    prepare.frameID = m->frameId;
    prepare.renderSize = { m->width, m->height };
    prepare.motionVectorScale = { 1.0f, 1.0f };
    prepare.frameTimeDelta = (std::isfinite(elapsedMs) && elapsedMs > 0.0f) ? elapsedMs : 16.6667f;
    prepare.reset = doReset;
    prepare.cameraNear = 0.1f;
    prepare.cameraFar = 1000.0f;
    prepare.cameraFovAngleVertical = 1.0f;
    prepare.viewSpaceToMetersFactor = 1.0f;
    prepare.cameraUp[1] = 1.0f;
    prepare.cameraRight[0] = 1.0f;
    prepare.cameraForward[2] = 1.0f;
    prepare.depth = makeApiResource(m->depth12.Get(), FFX_API_RESOURCE_STATE_COMMON);
    prepare.motionVectors = makeApiResource(m->motion12.Get(), FFX_API_RESOURCE_STATE_COMMON);

    rc = m->ffx.Dispatch(&m->fgContext, &prepare.header);
    if (rc != FFX_API_RETURN_OK) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "FSR 3.1 FG: PrepareV2 failed (%s)", ffxReturnName(rc));
        m->cmdList->Close();
        m->consecutiveFailures++;
        m->missedFrames++;
        return false;
    }

    ffxDispatchDescFrameGeneration dispatch = {};
    dispatch.header.type = FFX_API_DISPATCH_DESC_TYPE_FRAMEGENERATION;
    dispatch.commandList = m->cmdList.Get();
    dispatch.frameID = m->frameId;
    dispatch.reset = doReset;
    dispatch.presentColor = makeApiResource(m->color12.Get(), FFX_API_RESOURCE_STATE_COMMON);
    dispatch.outputs[0] = makeApiResource(m->output12.Get(), FFX_API_RESOURCE_STATE_COMMON);
    dispatch.numGeneratedFrames = 1;
    dispatch.generationRect = configure.generationRect;
    dispatch.backbufferTransferFunction =
        m->format == DXGI_FORMAT_R16G16B16A16_FLOAT ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SCRGB :
        m->format == DXGI_FORMAT_R10G10B10A2_UNORM  ? FFX_API_BACKBUFFER_TRANSFER_FUNCTION_PQ :
                                                      FFX_API_BACKBUFFER_TRANSFER_FUNCTION_SRGB;
    dispatch.minMaxLuminance[0] = 0.0f;
    dispatch.minMaxLuminance[1] = 1000.0f;

    rc = m->ffx.Dispatch(&m->fgContext, &dispatch.header);
    if (rc != FFX_API_RETURN_OK) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "FSR 3.1 FG: Generate failed (%s)", ffxReturnName(rc));
        m->cmdList->Close();
        m->consecutiveFailures++;
        m->missedFrames++;
        return false;
    }

    if (FAILED(m->cmdList->Close())) {
        m->consecutiveFailures++;
        m->missedFrames++;
        return false;
    }

    if (FAILED(m->queue->Wait(m->fence12.Get(), signalValue))) {
        m->consecutiveFailures++;
        m->missedFrames++;
        return false;
    }

    ID3D12CommandList* lists[] = { m->cmdList.Get() };
    m->queue->ExecuteCommandLists(1, lists);

    const uint64_t doneVal = ++m->fenceValue;
    if (FAILED(m->queue->Signal(m->fence12.Get(), doneVal))) {
        m->consecutiveFailures++;
        m->missedFrames++;
        return false;
    }
    m->lastSubmitted12 = doneVal;
    m->frameId++;

    DWORD timeoutMs = (DWORD)((timeoutUs + 999) / 1000);
    if (timeoutMs < 2) {
        timeoutMs = 2;
    }

    if (!m->waitForFence(doneVal, timeoutMs)) {
        m->consecutiveFailures++;
        m->missedFrames++;
        return false;
    }

    QueryPerformanceCounter(&now);
    const uint64_t waitUs = (uint64_t)((now.QuadPart - start.QuadPart) * 1000000 / freq.QuadPart);

    m->consecutiveFailures = 0;

    // The first frame after a reset only seeds FSR 3.1's history; do not present it as interpolated
    if (doReset) {
        m->needsReset = false;
        return false;
    }

    m->interpolatedFrames++;
    m->totalWaitUs += waitUs;
    return true;
}

ID3D11ShaderResourceView* D3D11FsrFg::outputSrv() const
{
    return m ? m->outputSrv11.Get() : nullptr;
}

void D3D11FsrFg::reset()
{
    if (m) {
        m->needsReset = true;
    }
}

bool D3D11FsrFg::hasFailed() const
{
    return !m || m->fatalFailure || m->consecutiveFailures >= k_MaxConsecutiveFailures;
}

const char* D3D11FsrFg::providerVersion() const
{
    return m ? m->providerVersion.c_str() : "";
}

double D3D11FsrFg::averageWaitUs() const
{
    if (!m || m->interpolatedFrames == 0) {
        return 0.0;
    }
    return (double)m->totalWaitUs / m->interpolatedFrames;
}

uint64_t D3D11FsrFg::interpolatedFrames() const
{
    return m ? m->interpolatedFrames : 0;
}
