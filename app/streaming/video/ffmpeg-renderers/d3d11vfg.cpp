// SPDX-License-Identifier: GPL-3.0-only
// Veyra VFG (FGX_Medium) pure-FP16 Native DirectML + HLSL SM 6.6 frame generator
// for KanePlay's D3D11VA renderer (D3D11 -> D3D12 zero-CPU-copy interop).
// Adapted from Likely7/Veyra-NRVideo (GPL-3.0).

#ifndef DML_TARGET_VERSION
#define DML_TARGET_VERSION 0x6300
#endif

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif

#include "d3d11vfg.h"
#include "vfgdmlgraph.h"
#include "vfgweights.h"

#ifndef KANEPLAY_VFG_STANDALONE
#include "path.h"
#endif

#include <d3d12.h>
#include <dxgi1_6.h>
#include <DirectML.h>
#include <SDL.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <cwctype>
#include <filesystem>
#include <fstream>
#include <string>
#include <unordered_map>
#include <vector>

using Microsoft::WRL::ComPtr;
using namespace kaneplay::vfg;

namespace {

constexpr int kMaxConsecutiveFailures = 20;
constexpr uint64_t kShotChangeBytes = 256u;
constexpr uint32_t kShotChangeConstants = 10u;

// Descriptor heap layout (6 descriptors per static slot, followed by DML binding tables)
constexpr uint32_t kDescsPerSlot   = 6u;
constexpr uint32_t kPreSlotBase    = 0u;  // [0..1] parity 0, 1
constexpr uint32_t kCutSlotBase    = 2u;  // [2..3] parity 0, 1
constexpr uint32_t kAttn1SlotBase  = 4u;  // [4..7] block 0..3
constexpr uint32_t kAttn2SlotBase  = 8u;  // [8..11] block 0..3
constexpr uint32_t kGelu1Slot      = 12u; // [12]
constexpr uint32_t kGelu2Slot      = 13u; // [13]
constexpr uint32_t kMidWarpSlot    = 14u; // [14]
constexpr uint32_t kMergeSlotBase  = 15u; // [15..16] parity 0, 1
constexpr uint32_t kTotalStaticSlots = 17u;

constexpr uint64_t alignUp(uint64_t v, uint64_t a)
{
    return (v + a - 1u) & ~(a - 1u);
}

void transitionBarrier(D3D12_RESOURCE_BARRIER& b, ID3D12Resource* r,
                       D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to)
{
    b = {};
    b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    b.Transition.pResource = r;
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = from;
    b.Transition.StateAfter = to;
}

std::wstring getExeDirectory()
{
    wchar_t buf[MAX_PATH];
    DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return {};
    }
    return std::filesystem::path(buf).parent_path().wstring();
}

std::wstring findDirectMlDll()
{
    namespace fs = std::filesystem;
    std::error_code ec;
    std::wstring exeDir = getExeDirectory();
    if (!exeDir.empty()) {
        fs::path beside = fs::path(exeDir) / L"DirectML.dll";
        if (fs::is_regular_file(beside, ec)) {
            return beside.wstring();
        }
    }
    // Check System32 / PATH as fallback
    wchar_t found[MAX_PATH];
    if (SearchPathW(nullptr, L"DirectML.dll", nullptr, MAX_PATH, found, nullptr) > 0) {
        return std::wstring(found);
    }
    return {};
}

bool isLikelyIntegratedGpu(const DXGI_ADAPTER_DESC1& desc)
{
    std::wstring name(desc.Description);
    std::transform(name.begin(), name.end(), name.begin(), [](wchar_t c) { return std::towlower(c); });

    // Dedicated video memory under 3 GiB is almost always an APU/iGPU or very low-tier GPU
    constexpr SIZE_T k3GiB = SIZE_T(3) * 1024 * 1024 * 1024;
    if (desc.VendorId == 0x1002u) {
        // On ROG Ally / Ally X users often allocate 4-8 GiB UMA in BIOS, so also inspect the name
        if (name.find(L"radeon(tm) graphics") != std::wstring::npos ||
            name.find(L"radeon graphics") != std::wstring::npos ||
            name.find(L"780m") != std::wstring::npos ||
            name.find(L"680m") != std::wstring::npos ||
            name.find(L"880m") != std::wstring::npos ||
            name.find(L"890m") != std::wstring::npos ||
            name.find(L"760m") != std::wstring::npos ||
            name.find(L"740m") != std::wstring::npos ||
            name.find(L"z1") != std::wstring::npos ||
            name.find(L"z2") != std::wstring::npos ||
            name.find(L"vangogh") != std::wstring::npos ||
            name.find(L"apu") != std::wstring::npos) {
            return true;
        }
        return desc.DedicatedVideoMemory < k3GiB;
    }
    if (desc.VendorId == 0x8086u) {
        return desc.DedicatedVideoMemory < k3GiB;
    }
    return false;
}

int resolveAutoFlowResolution(const DXGI_ADAPTER_DESC1& desc, int requestedFlowRes, int streamFps)
{
    if (requestedFlowRes >= 240 && requestedFlowRes <= 1080) {
        return requestedFlowRes;
    }
    if (isLikelyIntegratedGpu(desc)) {
        // Handheld/iGPU (e.g. ROG Ally X Radeon 780M): 360p for 60->120 FPS budget, 480p for 30->60 FPS
        return (streamFps >= 50) ? 360 : 480;
    }
    // Discrete desktop GPU (RTX 30/40/50, RX 6000/7000/9000): 540p hits ~3.5-5 ms
    return 540;
}

std::vector<uint8_t> loadDxilBytes(const wchar_t* shaderDirOverride,
                                   const char* qrcAlias,
                                   const wchar_t* fileName)
{
    if (shaderDirOverride && shaderDirOverride[0] != L'\0') {
        std::filesystem::path p = std::filesystem::path(shaderDirOverride) / fileName;
        std::ifstream f(p, std::ios::binary | std::ios::ate);
        if (!f) {
            return {};
        }
        auto sz = f.tellg();
        if (sz <= 0) {
            return {};
        }
        std::vector<uint8_t> bytes(static_cast<size_t>(sz));
        f.seekg(0, std::ios::beg);
        if (!f.read(reinterpret_cast<char*>(bytes.data()), sz)) {
            return {};
        }
        return bytes;
    }
#ifndef KANEPLAY_VFG_STANDALONE
    QByteArray data = Path::readDataFile(qrcAlias);
    if (data.isEmpty()) {
        return {};
    }
    std::vector<uint8_t> bytes(size_t(data.size()));
    std::memcpy(bytes.data(), data.constData(), bytes.size());
    return bytes;
#else
    (void)qrcAlias;
    return {};
#endif
}

struct TensorBuf {
    ComPtr<ID3D12Resource> res;
    uint64_t tensorBytes = 0;
    uint64_t alignedBytes = 0;
};

struct StaticGpuBuf {
    ComPtr<ID3D12Resource> res;
    uint64_t alignedBytes = 0;
};

struct NativeOpExec {
    ComPtr<IDMLCompiledOperator> op;
    ComPtr<IDMLBindingTable> bindingTable;
};

using PFN_D3D12CreateDevice = HRESULT(WINAPI*)(IUnknown*, D3D_FEATURE_LEVEL, REFIID, void**);
using PFN_D3D12SerializeVersionedRootSignature = HRESULT(WINAPI*)(const D3D12_VERSIONED_ROOT_SIGNATURE_DESC*, ID3DBlob**, ID3DBlob**);
using PFN_DMLCreateDevice1 = HRESULT(WINAPI*)(ID3D12Device*, DML_CREATE_DEVICE_FLAGS, DML_FEATURE_LEVEL, REFIID, void**);
using PFN_DMLCreateDevice = HRESULT(WINAPI*)(ID3D12Device*, DML_CREATE_DEVICE_FLAGS, REFIID, void**);

} // namespace

struct ModuleGuard {
    HMODULE handle = nullptr;
    ~ModuleGuard() {
        if (handle) {
            FreeLibrary(handle);
            handle = nullptr;
        }
    }
};

struct D3D11Vfg::Impl
{
    // Declared FIRST so C++ reverse member destruction unloads DLLs LAST,
    // strictly after every ComPtr<IDML*> and ComPtr<ID3D12*> has been released.
    ModuleGuard d3d12Module;
    ModuleGuard dmlModule;
    PFN_D3D12SerializeVersionedRootSignature pfnSerializeRootSig = nullptr;

    // D3D11 side
    ComPtr<ID3D11Device5> d3d11Device5;
    ComPtr<ID3D11DeviceContext4> d3d11Context4;
    std::array<ComPtr<ID3D11Texture2D>, 2> d3d11Inputs;
    ComPtr<ID3D11Texture2D> d3d11Output;
    ComPtr<ID3D11ShaderResourceView> d3d11OutputSrv;
    ComPtr<ID3D11Fence> d3d11SharedFence;

    // D3D12 + DirectML side
    ComPtr<ID3D12Device> d3d12Device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> cmdAlloc;
    ComPtr<ID3D12GraphicsCommandList> cmdList;
    ComPtr<ID3D12Fence> d3d12SharedFence;
    HANDLE fenceEvent = nullptr;
    uint64_t sharedFenceValue = 0;
    uint64_t lastD3d12SubmittedFence = 0;

    std::array<ComPtr<ID3D12Resource>, 2> d3d12Inputs;
    ComPtr<ID3D12Resource> d3d12Output;

    ComPtr<IDMLDevice> dmlDevice;
    ComPtr<IDMLCommandRecorder> dmlRecorder;
    ComPtr<ID3D12DescriptorHeap> descHeap;
    uint32_t descStride = 0;

    // Compute pipelines
    ComPtr<ID3D12RootSignature> preRootSig, attnRootSig, geluRootSig, midWarpRootSig, mergeRootSig, cutRootSig;
    ComPtr<ID3D12PipelineState> prePso, attnPso, geluPso, midWarpPso, mergePso, cutPso;

    // DML persistent / temp / static constant buffers
    ComPtr<ID3D12Resource> dmlPersistentBuf;
    ComPtr<ID3D12Resource> dmlTempBuf;
    ComPtr<ID3D12Resource> dmlStaticConstBuf;
    ComPtr<ID3D12Resource> cutResults;
    D3D12_RESOURCE_STATES cutState = D3D12_RESOURCE_STATE_COMMON;

    // Timestep upload buffer (permanently mapped)
    ComPtr<ID3D12Resource> tUploadBuf;
    uint8_t* tUploadMapped = nullptr;
    bool timestepUploaded = false;
    uint16_t lastTimestepHalf = 0;

    // Intermediate FGX_Medium FP16 tensor buffers
    TensorBuf tMedImg1x, tMedImg2x, tMedImg4x;
    TensorBuf tMedAttn1Ps, tMedAttn2Ps;
    TensorBuf tTimestep;
    TensorBuf tMedStage1, tMedMidWarp, tMedStage2;
    std::array<TensorBuf, 2> tMedA1X;
    TensorBuf tMedA1Qkv, tMedA1Attn, tMedA1Mlp;
    std::array<TensorBuf, 2> tMedA2X;
    TensorBuf tMedA2Qkv, tMedA2Attn, tMedA2Mlp;

    std::array<StaticGpuBuf, 4> medA1Rpb;
    std::array<StaticGpuBuf, 4> medA2Rpb;

    // 19 compiled Native DirectML operators
    NativeOpExec dmlMedStem;
    std::array<NativeOpExec, 8> dmlMedBlockA;
    std::array<NativeOpExec, 8> dmlMedBlockB;
    NativeOpExec dmlMedStage1;
    NativeOpExec dmlMedStage2;

    // Runtime configuration & state
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
    FgxFlowGeometry geo{};
    int flowResolution = 540;
    bool usingSm66 = false;

    unsigned currentParity = 0;
    bool primed = false;
    bool backboneValid = false;
    int consecutiveFailures = 0;
    uint64_t interpolatedFrames = 0;
    uint64_t missedFrames = 0;
    uint64_t totalWaitUs = 0;

    ~Impl()
    {
        if (interpolatedFrames + missedFrames > 0) {
            SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                        "VFG (%dp, %s): %llu frames generated, %llu missed, %.2f ms average wait",
                        flowResolution, usingSm66 ? "SM6.6" : "SM6.0",
                        (unsigned long long)interpolatedFrames,
                        (unsigned long long)missedFrames,
                        interpolatedFrames ? totalWaitUs / 1000.0 / interpolatedFrames : 0.0);
        }

        if (queue && d3d12SharedFence && fenceEvent && lastD3d12SubmittedFence > 0) {
            if (d3d12SharedFence->GetCompletedValue() < lastD3d12SubmittedFence) {
                d3d12SharedFence->SetEventOnCompletion(lastD3d12SubmittedFence, fenceEvent);
                WaitForSingleObject(fenceEvent, 2000);
            }
        }

        if (tUploadBuf && tUploadMapped) {
            tUploadBuf->Unmap(0, nullptr);
            tUploadMapped = nullptr;
        }

        dmlMedStem = {};
        for (auto& o : dmlMedBlockA) o = {};
        for (auto& o : dmlMedBlockB) o = {};
        dmlMedStage1 = {};
        dmlMedStage2 = {};
        dmlRecorder.Reset();
        dmlDevice.Reset();

        if (fenceEvent) {
            CloseHandle(fenceEvent);
            fenceEvent = nullptr;
        }
    }

    D3D12_CPU_DESCRIPTOR_HANDLE slotCpu(uint32_t slot, uint32_t idx = 0) const
    {
        D3D12_CPU_DESCRIPTOR_HANDLE h = descHeap->GetCPUDescriptorHandleForHeapStart();
        h.ptr += SIZE_T(slot * kDescsPerSlot + idx) * descStride;
        return h;
    }

    D3D12_GPU_DESCRIPTOR_HANDLE slotGpu(uint32_t slot, uint32_t idx = 0) const
    {
        D3D12_GPU_DESCRIPTOR_HANDLE h = descHeap->GetGPUDescriptorHandleForHeapStart();
        h.ptr += UINT64(slot * kDescsPerSlot + idx) * descStride;
        return h;
    }

    void writeTexSrv(ID3D12Resource* tex, uint32_t slot, uint32_t idx)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = format;
        d.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Texture2D.MipLevels = 1;
        d3d12Device->CreateShaderResourceView(tex, &d, slotCpu(slot, idx));
    }

    void writeTexUav(ID3D12Resource* tex, uint32_t slot, uint32_t idx)
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
        d.Format = format;
        d.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        d.Texture2D.MipSlice = 0;
        d3d12Device->CreateUnorderedAccessView(tex, nullptr, &d, slotCpu(slot, idx));
    }

    void writeRawBufSrv(ID3D12Resource* buf, uint64_t bytes, uint32_t slot, uint32_t idx)
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = DXGI_FORMAT_R32_TYPELESS;
        d.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        d.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        d.Buffer.FirstElement = 0;
        d.Buffer.NumElements = UINT(bytes / 4u);
        d.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        d3d12Device->CreateShaderResourceView(buf, &d, slotCpu(slot, idx));
    }

    void writeRawBufUav(ID3D12Resource* buf, uint64_t bytes, uint32_t slot, uint32_t idx)
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC d{};
        d.Format = DXGI_FORMAT_R32_TYPELESS;
        d.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
        d.Buffer.FirstElement = 0;
        d.Buffer.NumElements = UINT(bytes / 4u);
        d.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        d3d12Device->CreateUnorderedAccessView(buf, nullptr, &d, slotCpu(slot, idx));
    }

    ComPtr<ID3D12Resource> makeUploadBuffer(uint64_t bytes)
    {
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_UPLOAD;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = alignUp(std::max<uint64_t>(bytes, 256u), 256u);
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        ComPtr<ID3D12Resource> buf;
        if (FAILED(d3d12Device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                        D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                                        IID_PPV_ARGS(&buf)))) {
            return nullptr;
        }
        return buf;
    }

    bool createDefaultUavBuf(uint64_t bytes, D3D12_RESOURCE_STATES initState, ComPtr<ID3D12Resource>& out)
    {
        if (bytes == 0) {
            return true;
        }
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = alignUp(bytes, 256u);
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
        return SUCCEEDED(d3d12Device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                              initState, nullptr, IID_PPV_ARGS(&out)));
    }

    bool allocFp16Tensor(TensorBuf& dst, std::initializer_list<int64_t> dims)
    {
        uint64_t elems = 1;
        for (int64_t d : dims) elems *= uint64_t(d);
        dst.tensorBytes = elems * 2u;
        dst.alignedBytes = alignUp(std::max<uint64_t>(dst.tensorBytes, 4u), 256u);
        return createDefaultUavBuf(dst.alignedBytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, dst.res);
    }

    bool waitGpuFence(uint64_t target, DWORD timeoutMs)
    {
        if (target == 0 || d3d12SharedFence->GetCompletedValue() >= target) {
            return true;
        }
        if (FAILED(d3d12SharedFence->SetEventOnCompletion(target, fenceEvent))) {
            return false;
        }
        return WaitForSingleObject(fenceEvent, timeoutMs) == WAIT_OBJECT_0;
    }

    bool submitAndWaitSync()
    {
        if (FAILED(cmdList->Close())) {
            return false;
        }
        ID3D12CommandList* lists[] = { cmdList.Get() };
        queue->ExecuteCommandLists(1, lists);
        uint64_t sig = ++sharedFenceValue;
        lastD3d12SubmittedFence = sig;
        if (FAILED(queue->Signal(d3d12SharedFence.Get(), sig))) {
            return false;
        }
        return waitGpuFence(sig, 10000);
    }

    bool uploadStaticBuffer(const void* data, uint64_t byteSize, StaticGpuBuf& out)
    {
        out.alignedBytes = alignUp(std::max<uint64_t>(byteSize, 4u), 256u);
        D3D12_HEAP_PROPERTIES hp{};
        hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        D3D12_RESOURCE_DESC rd{};
        rd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
        rd.Width = out.alignedBytes;
        rd.Height = 1;
        rd.DepthOrArraySize = 1;
        rd.MipLevels = 1;
        rd.SampleDesc.Count = 1;
        rd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
        if (FAILED(d3d12Device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd,
                                                        D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                                        IID_PPV_ARGS(&out.res)))) {
            return false;
        }

        ComPtr<ID3D12Resource> up = makeUploadBuffer(out.alignedBytes);
        if (!up) return false;
        void* mapped = nullptr;
        if (FAILED(up->Map(0, nullptr, &mapped))) return false;
        std::memcpy(mapped, data, size_t(byteSize));
        up->Unmap(0, nullptr);

        if (FAILED(cmdAlloc->Reset()) || FAILED(cmdList->Reset(cmdAlloc.Get(), nullptr))) {
            return false;
        }
        cmdList->CopyBufferRegion(out.res.Get(), 0, up.Get(), 0, byteSize);
        D3D12_RESOURCE_BARRIER b{};
        transitionBarrier(b, out.res.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cmdList->ResourceBarrier(1, &b);
        return submitAndWaitSync();
    }

    bool createComputePipeline(const std::vector<uint8_t>& cs,
                               uint32_t numConsts,
                               uint32_t numSrvs,
                               uint32_t numUavs,
                               bool linearSampler,
                               ComPtr<ID3D12RootSignature>& outSig,
                               ComPtr<ID3D12PipelineState>& outPso)
    {
        if (cs.empty()) return false;

        D3D12_DESCRIPTOR_RANGE1 ranges[2]{};
        UINT numRanges = 0;
        if (numSrvs > 0) {
            ranges[numRanges].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
            ranges[numRanges].NumDescriptors = numSrvs;
            ranges[numRanges].BaseShaderRegister = 0;
            ranges[numRanges].OffsetInDescriptorsFromTableStart = 0;
            ranges[numRanges].Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
            ++numRanges;
        }
        if (numUavs > 0) {
            ranges[numRanges].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
            ranges[numRanges].NumDescriptors = numUavs;
            ranges[numRanges].BaseShaderRegister = 0;
            ranges[numRanges].OffsetInDescriptorsFromTableStart = numSrvs;
            ranges[numRanges].Flags = D3D12_DESCRIPTOR_RANGE_FLAG_DESCRIPTORS_VOLATILE;
            ++numRanges;
        }

        D3D12_ROOT_PARAMETER1 params[2]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = { 0, 0, numConsts };
        params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[1].DescriptorTable = { numRanges, ranges };
        params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_STATIC_SAMPLER_DESC samp{};
        samp.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
        samp.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
        samp.ShaderRegister = 0;
        samp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;

        D3D12_VERSIONED_ROOT_SIGNATURE_DESC rs{};
        rs.Version = D3D_ROOT_SIGNATURE_VERSION_1_1;
        rs.Desc_1_1.NumParameters = 2;
        rs.Desc_1_1.pParameters = params;
        rs.Desc_1_1.NumStaticSamplers = linearSampler ? 1u : 0u;
        rs.Desc_1_1.pStaticSamplers = linearSampler ? &samp : nullptr;

        ComPtr<ID3DBlob> blob, err;
        HRESULT hr = pfnSerializeRootSig(&rs, &blob, &err);
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "VFG: SerializeRootSignature failed: 0x%08x", (unsigned)hr);
            return false;
        }
        hr = d3d12Device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&outSig));
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "VFG: CreateRootSignature failed: 0x%08x", (unsigned)hr);
            return false;
        }

        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = outSig.Get();
        pd.CS = { cs.data(), cs.size() };
        hr = d3d12Device->CreateComputePipelineState(&pd, IID_PPV_ARGS(&outPso));
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "VFG: CreateComputePipelineState failed: 0x%08x", (unsigned)hr);
            return false;
        }
        return true;
    }

    bool createSharedTexturePair(UINT w, UINT h, UINT bindFlags,
                                 ComPtr<ID3D11Texture2D>& outD3d11,
                                 ComPtr<ID3D12Resource>& outD3d12)
    {
        D3D11_TEXTURE2D_DESC desc{};
        desc.Width = w;
        desc.Height = h;
        desc.MipLevels = 1;
        desc.ArraySize = 1;
        desc.Format = format;
        desc.SampleDesc.Count = 1;
        desc.Usage = D3D11_USAGE_DEFAULT;
        desc.BindFlags = bindFlags;
        desc.MiscFlags = D3D11_RESOURCE_MISC_SHARED | D3D11_RESOURCE_MISC_SHARED_NTHANDLE;

        HRESULT hr = d3d11Device5->CreateTexture2D(&desc, nullptr, &outD3d11);
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "VFG: CreateTexture2D(shared) failed: 0x%08x", (unsigned)hr);
            return false;
        }

        ComPtr<IDXGIResource1> dxgiRes;
        hr = outD3d11.As(&dxgiRes);
        if (FAILED(hr)) return false;

        HANDLE sharedHandle = nullptr;
        hr = dxgiRes->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                         nullptr, &sharedHandle);
        if (FAILED(hr) || !sharedHandle) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "VFG: CreateSharedHandle(tex) failed: 0x%08x", (unsigned)hr);
            return false;
        }

        hr = d3d12Device->OpenSharedHandle(sharedHandle, IID_PPV_ARGS(&outD3d12));
        CloseHandle(sharedHandle);
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "VFG: OpenSharedHandle(tex) failed: 0x%08x", (unsigned)hr);
            return false;
        }
        return true;
    }

    struct BindSpec {
        DmlCompiledGraph* graph = nullptr;
        NativeOpExec* target = nullptr;
        std::vector<const TensorBuf*> dynInputs;
        std::vector<const TensorBuf*> outputs;
    };

    bool initializeNativeDmlOps(std::vector<BindSpec>& specs)
    {
        HRESULT hr = dmlDevice->CreateCommandRecorder(IID_PPV_ARGS(&dmlRecorder));
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "VFG: CreateCommandRecorder failed: 0x%08x", (unsigned)hr);
            return false;
        }

        const size_t opCount = specs.size();
        std::vector<IDMLCompiledOperator*> rawOps(opCount);
        std::vector<DML_BINDING_PROPERTIES> opProps(opCount);
        std::vector<uint64_t> persistOff(opCount, 0);
        std::vector<uint64_t> persistSize(opCount, 0);

        uint64_t totalPersistBytes = 0;
        uint64_t maxTempBytes = 0;
        uint64_t totalOwnedBytes = 0;
        uint64_t totalConstBytes = 0;

        struct StaticLoc {
            uint64_t offset = 0;
            uint64_t alignedSize = 0;
            bool ownedByDml = false;
        };
        std::vector<std::vector<StaticLoc>> staticLocs(opCount);

        for (size_t i = 0; i < opCount; ++i) {
            auto* g = specs[i].graph;
            rawOps[i] = g->op.Get();
            opProps[i] = g->op->GetBindingProperties();
            if (opProps[i].PersistentResourceSize > 0) {
                persistOff[i] = totalPersistBytes;
                persistSize[i] = opProps[i].PersistentResourceSize;
                totalPersistBytes += alignUp(persistSize[i], 256u);
            }
            maxTempBytes = std::max(maxTempBytes, opProps[i].TemporaryResourceSize);

            staticLocs[i].resize(g->staticInputs.size());
            for (size_t j = 0; j < g->staticInputs.size(); ++j) {
                const auto& s = g->staticInputs[j];
                const uint64_t sz = alignUp(std::max<uint64_t>(s.bytes.size(), 4u), 256u);
                staticLocs[i][j].alignedSize = sz;
                staticLocs[i][j].ownedByDml = s.ownedByDml;
                if (s.ownedByDml) {
                    staticLocs[i][j].offset = totalOwnedBytes;
                    totalOwnedBytes += sz;
                } else {
                    staticLocs[i][j].offset = totalConstBytes;
                    totalConstBytes += sz;
                }
            }
        }

        ComPtr<IDMLOperatorInitializer> initializer;
        hr = dmlDevice->CreateOperatorInitializer(UINT(opCount), rawOps.data(), IID_PPV_ARGS(&initializer));
        if (FAILED(hr)) {
            SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "VFG: CreateOperatorInitializer failed: 0x%08x", (unsigned)hr);
            return false;
        }
        const DML_BINDING_PROPERTIES initProps = initializer->GetBindingProperties();
        maxTempBytes = std::max(maxTempBytes, initProps.TemporaryResourceSize);
        const uint64_t tempBytes = alignUp(std::max<uint64_t>(maxTempBytes, 256u), 256u);

        if (!createDefaultUavBuf(totalPersistBytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, dmlPersistentBuf) ||
            !createDefaultUavBuf(tempBytes, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, dmlTempBuf) ||
            !createDefaultUavBuf(totalConstBytes, D3D12_RESOURCE_STATE_COPY_DEST, dmlStaticConstBuf)) {
            return false;
        }

        ComPtr<ID3D12Resource> ownedGpuBuf, ownedUploadBuf, constUploadBuf;
        if (totalOwnedBytes > 0) {
            if (!createDefaultUavBuf(totalOwnedBytes, D3D12_RESOURCE_STATE_COPY_DEST, ownedGpuBuf)) return false;
            ownedUploadBuf = makeUploadBuffer(totalOwnedBytes);
            if (!ownedUploadBuf) return false;
            uint8_t* mapped = nullptr;
            if (FAILED(ownedUploadBuf->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))) return false;
            std::memset(mapped, 0, size_t(totalOwnedBytes));
            for (size_t i = 0; i < opCount; ++i) {
                for (size_t j = 0; j < specs[i].graph->staticInputs.size(); ++j) {
                    if (staticLocs[i][j].ownedByDml) {
                        const auto& bytes = specs[i].graph->staticInputs[j].bytes;
                        if (!bytes.empty()) std::memcpy(mapped + staticLocs[i][j].offset, bytes.data(), bytes.size());
                    }
                }
            }
            ownedUploadBuf->Unmap(0, nullptr);
        }
        if (totalConstBytes > 0) {
            constUploadBuf = makeUploadBuffer(totalConstBytes);
            if (!constUploadBuf) return false;
            uint8_t* mapped = nullptr;
            if (FAILED(constUploadBuf->Map(0, nullptr, reinterpret_cast<void**>(&mapped)))) return false;
            std::memset(mapped, 0, size_t(totalConstBytes));
            for (size_t i = 0; i < opCount; ++i) {
                for (size_t j = 0; j < specs[i].graph->staticInputs.size(); ++j) {
                    if (!staticLocs[i][j].ownedByDml) {
                        const auto& bytes = specs[i].graph->staticInputs[j].bytes;
                        if (!bytes.empty()) std::memcpy(mapped + staticLocs[i][j].offset, bytes.data(), bytes.size());
                    }
                }
            }
            constUploadBuf->Unmap(0, nullptr);
        }

        // Dedicated init descriptor heap
        ComPtr<ID3D12DescriptorHeap> initHeap;
        {
            D3D12_DESCRIPTOR_HEAP_DESC hd{};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = std::max(1u, initProps.RequiredDescriptorCount);
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            if (FAILED(d3d12Device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&initHeap)))) return false;
        }
        ComPtr<IDMLBindingTable> initTable;
        {
            DML_BINDING_TABLE_DESC td{};
            td.Dispatchable = initializer.Get();
            td.CPUDescriptorHandle = initHeap->GetCPUDescriptorHandleForHeapStart();
            td.GPUDescriptorHandle = initHeap->GetGPUDescriptorHandleForHeapStart();
            td.SizeInDescriptors = std::max(1u, initProps.RequiredDescriptorCount);
            if (FAILED(dmlDevice->CreateBindingTable(&td, IID_PPV_ARGS(&initTable)))) return false;
        }
        if (initProps.TemporaryResourceSize > 0) {
            DML_BUFFER_BINDING tb{ dmlTempBuf.Get(), 0, initProps.TemporaryResourceSize };
            DML_BINDING_DESC td{ DML_BINDING_TYPE_BUFFER, &tb };
            initTable->BindTemporaryResource(&td);
        }

        std::vector<std::vector<DML_BUFFER_BINDING>> perOpInitBufs(opCount);
        std::vector<DML_BUFFER_ARRAY_BINDING> arrayBindings(opCount);
        std::vector<DML_BINDING_DESC> initInputDescs(opCount);
        std::vector<DML_BUFFER_BINDING> persistBufBindings(opCount);
        std::vector<DML_BINDING_DESC> initOutputDescs(opCount);

        for (size_t i = 0; i < opCount; ++i) {
            const auto* g = specs[i].graph;
            perOpInitBufs[i].assign(g->totalInputs, DML_BUFFER_BINDING{ nullptr, 0, 0 });
            bool hasAnyOwned = false;
            for (size_t j = 0; j < g->staticInputs.size(); ++j) {
                if (staticLocs[i][j].ownedByDml) {
                    perOpInitBufs[i][g->staticInputs[j].inputIndex] = DML_BUFFER_BINDING{
                        ownedGpuBuf.Get(), staticLocs[i][j].offset, staticLocs[i][j].alignedSize
                    };
                    hasAnyOwned = true;
                }
            }
            if (hasAnyOwned) {
                arrayBindings[i] = DML_BUFFER_ARRAY_BINDING{ UINT(perOpInitBufs[i].size()), perOpInitBufs[i].data() };
                initInputDescs[i] = DML_BINDING_DESC{ DML_BINDING_TYPE_BUFFER_ARRAY, &arrayBindings[i] };
            } else {
                initInputDescs[i] = DML_BINDING_DESC{ DML_BINDING_TYPE_NONE, nullptr };
            }

            if (persistSize[i] > 0) {
                persistBufBindings[i] = DML_BUFFER_BINDING{ dmlPersistentBuf.Get(), persistOff[i], persistSize[i] };
                initOutputDescs[i] = DML_BINDING_DESC{ DML_BINDING_TYPE_BUFFER, &persistBufBindings[i] };
            } else {
                initOutputDescs[i] = DML_BINDING_DESC{ DML_BINDING_TYPE_NONE, nullptr };
            }
        }
        initTable->BindInputs(UINT(opCount), initInputDescs.data());
        initTable->BindOutputs(UINT(opCount), initOutputDescs.data());

        // Execute weight upload + RecordInitialize in one GPU submission
        if (FAILED(cmdAlloc->Reset()) || FAILED(cmdList->Reset(cmdAlloc.Get(), nullptr))) return false;
        std::vector<D3D12_RESOURCE_BARRIER> copyBarriers;
        if (totalOwnedBytes > 0) {
            cmdList->CopyBufferRegion(ownedGpuBuf.Get(), 0, ownedUploadBuf.Get(), 0, totalOwnedBytes);
            D3D12_RESOURCE_BARRIER b{};
            transitionBarrier(b, ownedGpuBuf.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            copyBarriers.push_back(b);
        }
        if (totalConstBytes > 0) {
            cmdList->CopyBufferRegion(dmlStaticConstBuf.Get(), 0, constUploadBuf.Get(), 0, totalConstBytes);
            D3D12_RESOURCE_BARRIER b{};
            transitionBarrier(b, dmlStaticConstBuf.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            copyBarriers.push_back(b);
        }
        if (!copyBarriers.empty()) {
            cmdList->ResourceBarrier(UINT(copyBarriers.size()), copyBarriers.data());
        }
        ID3D12DescriptorHeap* initHeaps[] = { initHeap.Get() };
        cmdList->SetDescriptorHeaps(1, initHeaps);
        dmlRecorder->RecordDispatch(cmdList.Get(), initializer.Get(), initTable.Get());
        D3D12_RESOURCE_BARRIER uavB{};
        uavB.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        cmdList->ResourceBarrier(1, &uavB);
        if (!submitAndWaitSync()) return false;

        // Release CPU/staging weight copies immediately
        for (auto& sp : specs) {
            for (auto& s : sp.graph->staticInputs) {
                s.bytes.clear();
                s.bytes.shrink_to_fit();
            }
        }

        // Create unified shader-visible descriptor heap (static shader slots + all DML binding tables)
        uint32_t totalDmlDescs = 0;
        for (size_t i = 0; i < opCount; ++i) {
            totalDmlDescs += std::max(1u, opProps[i].RequiredDescriptorCount);
        }
        {
            D3D12_DESCRIPTOR_HEAP_DESC hd{};
            hd.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
            hd.NumDescriptors = kTotalStaticSlots * kDescsPerSlot + totalDmlDescs;
            hd.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            if (FAILED(d3d12Device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&descHeap)))) return false;
            descStride = d3d12Device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        }

        // Pre-bind every DML execution binding table once
        uint32_t cursor = kTotalStaticSlots * kDescsPerSlot;
        for (size_t i = 0; i < opCount; ++i) {
            const auto* g = specs[i].graph;
            const uint32_t reqDescs = std::max(1u, opProps[i].RequiredDescriptorCount);
            NativeOpExec& dst = *specs[i].target;
            dst.op = g->op;

            DML_BINDING_TABLE_DESC td{};
            td.Dispatchable = dst.op.Get();
            td.CPUDescriptorHandle = { descHeap->GetCPUDescriptorHandleForHeapStart().ptr + SIZE_T(cursor) * descStride };
            td.GPUDescriptorHandle = { descHeap->GetGPUDescriptorHandleForHeapStart().ptr + UINT64(cursor) * descStride };
            td.SizeInDescriptors = reqDescs;
            if (FAILED(dmlDevice->CreateBindingTable(&td, IID_PPV_ARGS(&dst.bindingTable)))) return false;
            cursor += reqDescs;

            if (persistSize[i] > 0) {
                DML_BUFFER_BINDING pb{ dmlPersistentBuf.Get(), persistOff[i], persistSize[i] };
                DML_BINDING_DESC pd{ DML_BINDING_TYPE_BUFFER, &pb };
                dst.bindingTable->BindPersistentResource(&pd);
            }
            if (opProps[i].TemporaryResourceSize > 0) {
                DML_BUFFER_BINDING tb{ dmlTempBuf.Get(), 0, opProps[i].TemporaryResourceSize };
                DML_BINDING_DESC td2{ DML_BINDING_TYPE_BUFFER, &tb };
                dst.bindingTable->BindTemporaryResource(&td2);
            }

            std::vector<DML_BUFFER_BINDING> inBufs(g->totalInputs);
            std::vector<DML_BINDING_DESC> inDescs(g->totalInputs, DML_BINDING_DESC{ DML_BINDING_TYPE_NONE, nullptr });
            for (size_t d = 0; d < specs[i].dynInputs.size(); ++d) {
                const auto* buf = specs[i].dynInputs[d];
                inBufs[d] = DML_BUFFER_BINDING{ buf->res.Get(), 0, buf->alignedBytes };
                inDescs[d] = DML_BINDING_DESC{ DML_BINDING_TYPE_BUFFER, &inBufs[d] };
            }
            for (size_t j = 0; j < g->staticInputs.size(); ++j) {
                if (!staticLocs[i][j].ownedByDml) {
                    const uint32_t slotIdx = g->staticInputs[j].inputIndex;
                    inBufs[slotIdx] = DML_BUFFER_BINDING{
                        dmlStaticConstBuf.Get(), staticLocs[i][j].offset, staticLocs[i][j].alignedSize
                    };
                    inDescs[slotIdx] = DML_BINDING_DESC{ DML_BINDING_TYPE_BUFFER, &inBufs[slotIdx] };
                }
            }
            dst.bindingTable->BindInputs(g->totalInputs, inDescs.data());

            std::vector<DML_BUFFER_BINDING> outBufs(specs[i].outputs.size());
            std::vector<DML_BINDING_DESC> outDescs(specs[i].outputs.size());
            for (size_t o = 0; o < specs[i].outputs.size(); ++o) {
                const auto* buf = specs[i].outputs[o];
                outBufs[o] = DML_BUFFER_BINDING{ buf->res.Get(), 0, buf->alignedBytes };
                outDescs[o] = DML_BINDING_DESC{ DML_BINDING_TYPE_BUFFER, &outBufs[o] };
            }
            dst.bindingTable->BindOutputs(UINT(outDescs.size()), outDescs.data());
        }

        // Populate all static HLSL compute shader descriptor slots
        for (uint32_t parity = 0; parity < 2u; ++parity) {
            const uint32_t prevIdx = 1u - parity;
            const uint32_t currIdx = parity;

            // Preprocess [0..1]
            writeTexSrv(d3d12Inputs[prevIdx].Get(), kPreSlotBase + parity, 0);
            writeTexSrv(d3d12Inputs[currIdx].Get(), kPreSlotBase + parity, 1);
            writeRawBufUav(tMedImg1x.res.Get(), tMedImg1x.alignedBytes, kPreSlotBase + parity, 2);
            writeRawBufUav(tMedImg2x.res.Get(), tMedImg2x.alignedBytes, kPreSlotBase + parity, 3);
            writeRawBufUav(tMedImg4x.res.Get(), tMedImg4x.alignedBytes, kPreSlotBase + parity, 4);

            // ShotChange [2..3]
            writeTexSrv(d3d12Inputs[prevIdx].Get(), kCutSlotBase + parity, 0);
            writeTexSrv(d3d12Inputs[currIdx].Get(), kCutSlotBase + parity, 1);
            writeRawBufUav(cutResults.Get(), kShotChangeBytes, kCutSlotBase + parity, 2);

            // FinalWarp [15..16]
            writeTexSrv(d3d12Inputs[prevIdx].Get(), kMergeSlotBase + parity, 0);
            writeTexSrv(d3d12Inputs[currIdx].Get(), kMergeSlotBase + parity, 1);
            writeRawBufSrv(tMedStage2.res.Get(), tMedStage2.alignedBytes, kMergeSlotBase + parity, 2);
            writeRawBufSrv(tMedStage1.res.Get(), tMedStage1.alignedBytes, kMergeSlotBase + parity, 3);
            writeRawBufSrv(cutResults.Get(), kShotChangeBytes, kMergeSlotBase + parity, 4);
            writeTexUav(d3d12Output.Get(), kMergeSlotBase + parity, 5);
        }

        for (uint32_t bi = 0; bi < 4u; ++bi) {
            writeRawBufSrv(tMedA1Qkv.res.Get(), tMedA1Qkv.alignedBytes, kAttn1SlotBase + bi, 0);
            writeRawBufSrv(medA1Rpb[bi].res.Get(), medA1Rpb[bi].alignedBytes, kAttn1SlotBase + bi, 1);
            writeRawBufUav(tMedA1Attn.res.Get(), tMedA1Attn.alignedBytes, kAttn1SlotBase + bi, 2);

            writeRawBufSrv(tMedA2Qkv.res.Get(), tMedA2Qkv.alignedBytes, kAttn2SlotBase + bi, 0);
            writeRawBufSrv(medA2Rpb[bi].res.Get(), medA2Rpb[bi].alignedBytes, kAttn2SlotBase + bi, 1);
            writeRawBufUav(tMedA2Attn.res.Get(), tMedA2Attn.alignedBytes, kAttn2SlotBase + bi, 2);
        }

        writeRawBufUav(tMedA1Mlp.res.Get(), tMedA1Mlp.alignedBytes, kGelu1Slot, 0);
        writeRawBufUav(tMedA2Mlp.res.Get(), tMedA2Mlp.alignedBytes, kGelu2Slot, 0);

        writeRawBufSrv(tMedImg1x.res.Get(), tMedImg1x.alignedBytes, kMidWarpSlot, 0);
        writeRawBufSrv(tMedStage1.res.Get(), tMedStage1.alignedBytes, kMidWarpSlot, 1);
        writeRawBufUav(tMedMidWarp.res.Get(), tMedMidWarp.alignedBytes, kMidWarpSlot, 2);

        SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                    "VFG Native DirectML initialized (%u ops, persist=%.1f MiB, temp=%.1f MiB, descs=%u)",
                    (unsigned)opCount,
                    double(totalPersistBytes) / (1024.0 * 1024.0),
                    double(tempBytes) / (1024.0 * 1024.0),
                    totalDmlDescs);
        return true;
    }

    void recordUavBarrier()
    {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        cmdList->ResourceBarrier(1, &b);
    }

    void recordDml(const NativeOpExec& exec)
    {
        dmlRecorder->RecordDispatch(cmdList.Get(), exec.op.Get(), exec.bindingTable.Get());
        recordUavBarrier();
    }

    void recordShotChange(unsigned parity, bool compare)
    {
        if (cutState != D3D12_RESOURCE_STATE_UNORDERED_ACCESS) {
            D3D12_RESOURCE_BARRIER b{};
            transitionBarrier(b, cutResults.Get(), cutState, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            cmdList->ResourceBarrier(1, &b);
            cutState = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        }
        // Veyra SceneCadenceAnalyzer default scene-cut thresholds
        const float thresholds[6] = { 0.30f, 0.50f, 0.08f, 0.90f, 0.50f, 0.10f };
        uint32_t consts[kShotChangeConstants] = { geo.srcW, geo.srcH, parity, compare ? 1u : 0u };
        std::memcpy(consts + 4, thresholds, sizeof(thresholds));

        cmdList->SetComputeRootSignature(cutRootSig.Get());
        cmdList->SetPipelineState(cutPso.Get());
        cmdList->SetComputeRoot32BitConstants(0, kShotChangeConstants, consts, 0);
        cmdList->SetComputeRootDescriptorTable(1, slotGpu(kCutSlotBase + parity));
        cmdList->Dispatch(1, 1, 1);

        D3D12_RESOURCE_BARRIER b{};
        transitionBarrier(b, cutResults.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cmdList->ResourceBarrier(1, &b);
        cutState = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    }

    void recordPreprocess(unsigned parity)
    {
        const uint32_t consts[8] = {
            geo.srcW, geo.srcH, geo.flowW, geo.flowH,
            geo.padW, geo.padH, geo.padL, geo.padT
        };
        cmdList->SetComputeRootSignature(preRootSig.Get());
        cmdList->SetPipelineState(prePso.Get());
        cmdList->SetComputeRoot32BitConstants(0, 8, consts, 0);
        cmdList->SetComputeRootDescriptorTable(1, slotGpu(kPreSlotBase + parity));
        const uint32_t w4 = geo.padW >> 2u;
        const uint32_t h4 = geo.padH >> 2u;
        cmdList->Dispatch((w4 + 7u) / 8u, (h4 + 7u) / 8u, 1u);
        recordUavBarrier();
    }

    void recordWindowAttn(bool isA2, uint32_t bi)
    {
        const TensorBuf& qkvBuf  = isA2 ? tMedA2Qkv  : tMedA1Qkv;
        const TensorBuf& attnBuf = isA2 ? tMedA2Attn : tMedA1Attn;
        const uint32_t H = isA2 ? (geo.padH / 16u) : (geo.padH / 8u);
        const uint32_t W = isA2 ? (geo.padW / 16u) : (geo.padW / 8u);
        const uint32_t C = isA2 ? 256u : 128u;
        const uint32_t numHeads = isA2 ? 8u : 4u;
        const uint32_t shift = (bi & 1u) ? 4u : 0u;
        const uint32_t nWx = (W + shift + 7u) / 8u;
        const uint32_t nWy = (H + shift + 7u) / 8u;
        const uint32_t slot = (isA2 ? kAttn2SlotBase : kAttn1SlotBase) + bi;

        D3D12_RESOURCE_BARRIER preB{};
        transitionBarrier(preB, qkvBuf.res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cmdList->ResourceBarrier(1, &preB);

        cmdList->SetComputeRootSignature(attnRootSig.Get());
        cmdList->SetPipelineState(attnPso.Get());
        const uint32_t consts[6] = { H, W, C, numHeads, shift, nWx };
        cmdList->SetComputeRoot32BitConstants(0, 6, consts, 0);
        cmdList->SetComputeRootDescriptorTable(1, slotGpu(slot));
        cmdList->Dispatch(numHeads, nWx, nWy);

        D3D12_RESOURCE_BARRIER postB[2]{};
        transitionBarrier(postB[0], qkvBuf.res.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        postB[1].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        postB[1].UAV.pResource = attnBuf.res.Get();
        cmdList->ResourceBarrier(2, postB);
    }

    void recordExactGelu(bool isA2)
    {
        const TensorBuf& mlpBuf = isA2 ? tMedA2Mlp : tMedA1Mlp;
        const uint32_t H = isA2 ? (geo.padH / 16u) : (geo.padH / 8u);
        const uint32_t W = isA2 ? (geo.padW / 16u) : (geo.padW / 8u);
        const uint32_t C = isA2 ? 256u : 128u;
        const uint32_t totalF16x8 = (H * W * 4u * C) / 8u;

        cmdList->SetComputeRootSignature(geluRootSig.Get());
        cmdList->SetPipelineState(geluPso.Get());
        cmdList->SetComputeRoot32BitConstants(0, 1, &totalF16x8, 0);
        cmdList->SetComputeRootDescriptorTable(1, slotGpu(isA2 ? kGelu2Slot : kGelu1Slot));
        cmdList->Dispatch((totalF16x8 + 255u) / 256u, 1u, 1u);

        D3D12_RESOURCE_BARRIER postB{};
        postB.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        postB.UAV.pResource = mlpBuf.res.Get();
        cmdList->ResourceBarrier(1, &postB);
    }

    void recordTimestepUpload(float timestep)
    {
        const uint16_t h = f32ToF16(timestep);
        if (timestepUploaded && h == lastTimestepHalf) {
            return;
        }
        const uint32_t packed = uint32_t(h);
        std::memcpy(tUploadMapped, &packed, sizeof(packed));

        D3D12_RESOURCE_BARRIER b{};
        transitionBarrier(b, tTimestep.res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_COPY_DEST);
        cmdList->ResourceBarrier(1, &b);
        cmdList->CopyBufferRegion(tTimestep.res.Get(), 0, tUploadBuf.Get(), 0, 4u);
        transitionBarrier(b, tTimestep.res.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cmdList->ResourceBarrier(1, &b);

        timestepUploaded = true;
        lastTimestepHalf = h;
    }

    void recordMidWarp()
    {
        D3D12_RESOURCE_BARRIER preB[2]{};
        transitionBarrier(preB[0], tMedImg1x.res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transitionBarrier(preB[1], tMedStage1.res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cmdList->ResourceBarrier(2, preB);

        cmdList->SetComputeRootSignature(midWarpRootSig.Get());
        cmdList->SetPipelineState(midWarpPso.Get());
        const uint32_t consts[2] = { geo.padW, geo.padH };
        cmdList->SetComputeRoot32BitConstants(0, 2, consts, 0);
        cmdList->SetComputeRootDescriptorTable(1, slotGpu(kMidWarpSlot));
        const uint32_t w2 = geo.padW / 2u;
        const uint32_t h2 = geo.padH / 2u;
        cmdList->Dispatch(((w2 / 2u) + 15u) / 16u, (h2 + 15u) / 16u, 1u);

        D3D12_RESOURCE_BARRIER postB[3]{};
        transitionBarrier(postB[0], tMedImg1x.res.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        transitionBarrier(postB[1], tMedStage1.res.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        postB[2].Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
        postB[2].UAV.pResource = tMedMidWarp.res.Get();
        cmdList->ResourceBarrier(3, postB);
    }

    void recordFinalWarp(unsigned parity, bool resetFlag)
    {
        D3D12_RESOURCE_BARRIER preB[2]{};
        transitionBarrier(preB[0], tMedStage2.res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        transitionBarrier(preB[1], tMedStage1.res.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        cmdList->ResourceBarrier(2, preB);

        const uint32_t consts[10] = {
            geo.srcW, geo.srcH, geo.flowW, geo.flowH,
            geo.padW, geo.padH, geo.padL, geo.padT,
            parity, resetFlag ? 1u : 0u
        };
        cmdList->SetComputeRootSignature(mergeRootSig.Get());
        cmdList->SetPipelineState(mergePso.Get());
        cmdList->SetComputeRoot32BitConstants(0, 10, consts, 0);
        cmdList->SetComputeRootDescriptorTable(1, slotGpu(kMergeSlotBase + parity));
        cmdList->Dispatch((geo.srcW + 15u) / 16u, (geo.srcH + 15u) / 16u, 1u);

        D3D12_RESOURCE_BARRIER postB[2]{};
        transitionBarrier(postB[0], tMedStage2.res.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        transitionBarrier(postB[1], tMedStage1.res.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        cmdList->ResourceBarrier(2, postB);
    }
};

D3D11Vfg::D3D11Vfg() = default;
D3D11Vfg::~D3D11Vfg() = default;

bool D3D11Vfg::isDirectMlPresent()
{
    return !findDirectMlDll().empty();
}

std::wstring D3D11Vfg::findWeightsPath()
{
    return findWeightsFile();
}

std::wstring D3D11Vfg::defaultWeightsDirectory()
{
    return kaneplay::vfg::defaultWeightsDirectory();
}

bool D3D11Vfg::isRuntimePresent()
{
    return isDirectMlPresent() && !findWeightsFile().empty();
}

bool D3D11Vfg::initialize(ID3D11Device* d3d11Device,
                          ID3D11DeviceContext* d3d11Context,
                          DXGI_FORMAT format,
                          int width,
                          int height,
                          int requestedFlowResolution,
                          int streamFps,
                          const wchar_t* shaderDirOverride)
{
    m_Impl.reset();

    if (!d3d11Device || !d3d11Context || width < 64 || height < 64) {
        return false;
    }
    if (format != DXGI_FORMAT_R8G8B8A8_UNORM && format != DXGI_FORMAT_R10G10B10A2_UNORM) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "VFG: unsupported format %d", (int)format);
        return false;
    }

    std::wstring dmlDllPath = findDirectMlDll();
    if (dmlDllPath.empty()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "VFG: DirectML.dll not found");
        return false;
    }
    std::wstring weightsPath = findWeightsFile();
    if (weightsPath.empty()) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "VFG: nvVFXVideoFrameGeneration.dll not found");
        return false;
    }

    auto impl = std::make_unique<Impl>();
    impl->format = format;

    if (FAILED(d3d11Device->QueryInterface(IID_PPV_ARGS(&impl->d3d11Device5))) ||
        FAILED(d3d11Context->QueryInterface(IID_PPV_ARGS(&impl->d3d11Context4)))) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "VFG: D3D11.4 fence interop unavailable");
        return false;
    }

    // Match the exact DXGI adapter of the D3D11 render device
    ComPtr<IDXGIDevice> dxgiDevice;
    ComPtr<IDXGIAdapter> dxgiAdapter;
    ComPtr<IDXGIAdapter1> dxgiAdapter1;
    DXGI_ADAPTER_DESC1 adapterDesc{};
    if (FAILED(d3d11Device->QueryInterface(IID_PPV_ARGS(&dxgiDevice))) ||
        FAILED(dxgiDevice->GetAdapter(&dxgiAdapter)) ||
        FAILED(dxgiAdapter.As(&dxgiAdapter1)) ||
        FAILED(dxgiAdapter1->GetDesc1(&adapterDesc))) {
        return false;
    }

    // Dynamically load D3D12 and DirectML (always load bundled DirectML.dll first, never stale System32)
    impl->d3d12Module.handle = LoadLibraryW(L"d3d12.dll");
    if (!impl->d3d12Module.handle) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "VFG: failed to load d3d12.dll");
        return false;
    }
    auto pfnCreateDevice = reinterpret_cast<PFN_D3D12CreateDevice>(GetProcAddress(impl->d3d12Module.handle, "D3D12CreateDevice"));
    impl->pfnSerializeRootSig = reinterpret_cast<PFN_D3D12SerializeVersionedRootSignature>(
        GetProcAddress(impl->d3d12Module.handle, "D3D12SerializeVersionedRootSignature"));
    if (!pfnCreateDevice || !impl->pfnSerializeRootSig) {
        return false;
    }

    impl->dmlModule.handle = LoadLibraryExW(dmlDllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
    if (!impl->dmlModule.handle) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "VFG: failed to load DirectML.dll");
        return false;
    }
    auto pfnDmlCreate1 = reinterpret_cast<PFN_DMLCreateDevice1>(GetProcAddress(impl->dmlModule.handle, "DMLCreateDevice1"));
    auto pfnDmlCreate  = reinterpret_cast<PFN_DMLCreateDevice>(GetProcAddress(impl->dmlModule.handle, "DMLCreateDevice"));
    if (!pfnDmlCreate1 && !pfnDmlCreate) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "VFG: DirectML entrypoints missing");
        return false;
    }

    HRESULT hr = pfnCreateDevice(dxgiAdapter.Get(), D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&impl->d3d12Device));
    if (FAILED(hr)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "VFG: D3D12CreateDevice failed: 0x%08x", (unsigned)hr);
        return false;
    }

    if (pfnDmlCreate1) {
        hr = pfnDmlCreate1(impl->d3d12Device.Get(), DML_CREATE_DEVICE_FLAG_NONE, DML_FEATURE_LEVEL_6_3,
                           IID_PPV_ARGS(&impl->dmlDevice));
    } else {
        hr = pfnDmlCreate(impl->d3d12Device.Get(), DML_CREATE_DEVICE_FLAG_NONE, IID_PPV_ARGS(&impl->dmlDevice));
    }
    if (FAILED(hr) || !supportsNativeDmlFeatureLevel63(impl->dmlDevice.Get())) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION,
                    "VFG: DirectML Feature Level 6.3 unavailable (hr=0x%08x)", (unsigned)hr);
        return false;
    }

    // Check Shader Model 6.6 + Wave32 for the fused SM 6.6 Flash-LDS attention kernel
    D3D12_FEATURE_DATA_SHADER_MODEL sm{ D3D_SHADER_MODEL_6_6 };
    D3D12_FEATURE_DATA_D3D12_OPTIONS1 opts1{};
    const bool hasSm66 = SUCCEEDED(impl->d3d12Device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm))) &&
                         sm.HighestShaderModel >= D3D_SHADER_MODEL_6_6;
    const bool hasWave32 = SUCCEEDED(impl->d3d12Device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1, &opts1, sizeof(opts1))) &&
                           opts1.WaveOps && opts1.WaveLaneCountMin <= 32u;
    impl->usingSm66 = hasSm66 && hasWave32;

    // Create Direct queue, allocator, list, and shared D3D11 <-> D3D12 fence
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_HIGH;
    if (FAILED(impl->d3d12Device->CreateCommandQueue(&qd, IID_PPV_ARGS(&impl->queue)))) {
        qd.Priority = D3D12_COMMAND_QUEUE_PRIORITY_NORMAL;
        if (FAILED(impl->d3d12Device->CreateCommandQueue(&qd, IID_PPV_ARGS(&impl->queue)))) {
            return false;
        }
    }
    if (FAILED(impl->d3d12Device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&impl->cmdAlloc))) ||
        FAILED(impl->d3d12Device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, impl->cmdAlloc.Get(), nullptr, IID_PPV_ARGS(&impl->cmdList)))) {
        return false;
    }
    impl->cmdList->Close();

    hr = impl->d3d12Device->CreateFence(0, D3D12_FENCE_FLAG_SHARED, IID_PPV_ARGS(&impl->d3d12SharedFence));
    if (FAILED(hr)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "VFG: CreateFence(SHARED) failed: 0x%08x", (unsigned)hr);
        return false;
    }
    HANDLE fenceSharedHandle = nullptr;
    hr = impl->d3d12Device->CreateSharedHandle(impl->d3d12SharedFence.Get(), nullptr, GENERIC_ALL, nullptr, &fenceSharedHandle);
    if (FAILED(hr) || !fenceSharedHandle) {
        return false;
    }
    hr = impl->d3d11Device5->OpenSharedFence(fenceSharedHandle, IID_PPV_ARGS(&impl->d3d11SharedFence));
    CloseHandle(fenceSharedHandle);
    if (FAILED(hr)) {
        SDL_LogWarn(SDL_LOG_CATEGORY_APPLICATION, "VFG: OpenSharedFence failed: 0x%08x", (unsigned)hr);
        return false;
    }
    impl->fenceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    if (!impl->fenceEvent) {
        return false;
    }

    // Resolve flow scale (Auto picks 360p/480p on handheld iGPU, 540p on desktop GPU)
    impl->flowResolution = resolveAutoFlowResolution(adapterDesc, requestedFlowResolution, streamFps);
    impl->geo = computeMediumGeometry(uint32_t(width), uint32_t(height), uint32_t(impl->flowResolution));

    // Create shared input/output D3D11 <-> D3D12 textures (zero CPU copies)
    for (int i = 0; i < 2; ++i) {
        if (!impl->createSharedTexturePair(UINT(width), UINT(height), D3D11_BIND_SHADER_RESOURCE,
                                           impl->d3d11Inputs[i], impl->d3d12Inputs[i])) {
            return false;
        }
    }
    if (!impl->createSharedTexturePair(UINT(width), UINT(height),
                                       D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS,
                                       impl->d3d11Output, impl->d3d12Output)) {
        return false;
    }
    if (FAILED(d3d11Device->CreateShaderResourceView(impl->d3d11Output.Get(), nullptr, &impl->d3d11OutputSrv))) {
        return false;
    }

    // Load and SHA-256 verify all 138 FGX_Medium FP16 weights, then compile the 19 DirectML ops
    std::unordered_map<std::string, FgxTensor> weights;
    std::string err;
    if (!loadMediumWeights(weightsPath, weights, err)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "VFG: %s", err.c_str());
        return false;
    }

    MediumNativeDmlPlan plan;
    if (!buildMediumNativeDml(impl->dmlDevice.Get(), weights, impl->geo.padH, impl->geo.padW, plan, err)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "VFG: %s", err.c_str());
        return false;
    }
    weights.clear();

    // Load DXIL shaders and build compute pipelines
    auto preDxil   = loadDxilBytes(shaderDirOverride, "vfg_med_preprocess.dxil", L"VfgAmdMedPreprocess.dxil");
    auto attnDxil  = impl->usingSm66
        ? loadDxilBytes(shaderDirOverride, "vfg_med_window_attn_sm66.dxil", L"VfgAmdMedWindowAttnSm66.dxil")
        : loadDxilBytes(shaderDirOverride, "vfg_med_window_attn.dxil",      L"VfgAmdMedWindowAttn.dxil");
    auto geluDxil  = loadDxilBytes(shaderDirOverride, "vfg_med_exact_gelu.dxil", L"VfgAmdMedExactGelu.dxil");
    auto midDxil   = loadDxilBytes(shaderDirOverride, "vfg_med_mid_warp.dxil",   L"VfgAmdMedMidWarp.dxil");
    auto mergeDxil = loadDxilBytes(shaderDirOverride, "vfg_med_final_warp.dxil", L"VfgAmdMedFinalWarp.dxil");
    auto cutDxil   = loadDxilBytes(shaderDirOverride, "vfg_shot_change.dxil",    L"VfgAmdShotChange.dxil");

    if (!impl->createComputePipeline(preDxil,   8u, 2u, 3u, true,  impl->preRootSig,     impl->prePso) ||
        !impl->createComputePipeline(attnDxil,  6u, 2u, 1u, false, impl->attnRootSig,    impl->attnPso) ||
        !impl->createComputePipeline(geluDxil,  1u, 0u, 1u, false, impl->geluRootSig,    impl->geluPso) ||
        !impl->createComputePipeline(midDxil,   2u, 2u, 1u, false, impl->midWarpRootSig, impl->midWarpPso) ||
        !impl->createComputePipeline(mergeDxil, 10u, 5u, 1u, true, impl->mergeRootSig,   impl->mergePso) ||
        !impl->createComputePipeline(cutDxil,   kShotChangeConstants, 2u, 1u, false, impl->cutRootSig, impl->cutPso)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "VFG: failed to build HLSL compute pipelines");
        return false;
    }

    // Allocate intermediate FP16 tensor buffers
    const int64_t H = impl->geo.padH, W = impl->geo.padW;
    const int64_t h2 = H / 2, w2 = W / 2;
    const int64_t h4 = H / 4, w4 = W / 4;
    const int64_t h8 = H / 8, w8 = W / 8, n1 = h8 * w8;
    const int64_t h16 = H / 16, w16 = W / 16, n2 = h16 * w16;

    if (!impl->createDefaultUavBuf(kShotChangeBytes, D3D12_RESOURCE_STATE_COMMON, impl->cutResults) ||
        !impl->allocFp16Tensor(impl->tMedImg1x,   { 1, 6,  H,  W }) ||
        !impl->allocFp16Tensor(impl->tMedImg2x,   { 1, 6,  h2, w2 }) ||
        !impl->allocFp16Tensor(impl->tMedImg4x,   { 1, 6,  h4, w4 }) ||
        !impl->allocFp16Tensor(impl->tMedAttn1Ps, { 1, 8,  h2, w2 }) ||
        !impl->allocFp16Tensor(impl->tMedAttn2Ps, { 1, 16, h4, w4 }) ||
        !impl->allocFp16Tensor(impl->tTimestep,   { 1, 1,  1,  1 }) ||
        !impl->allocFp16Tensor(impl->tMedStage1,  { 1, 12, h4, w4 }) ||
        !impl->allocFp16Tensor(impl->tMedMidWarp, { 1, 24, h2, w2 }) ||
        !impl->allocFp16Tensor(impl->tMedStage2,  { 1, 12, h2, w2 }) ||
        !impl->allocFp16Tensor(impl->tMedA1X[0],  { n1, 128 }) ||
        !impl->allocFp16Tensor(impl->tMedA1X[1],  { n1, 128 }) ||
        !impl->allocFp16Tensor(impl->tMedA1Qkv,   { n1, 384 }) ||
        !impl->allocFp16Tensor(impl->tMedA1Attn,  { n1, 128 }) ||
        !impl->allocFp16Tensor(impl->tMedA1Mlp,   { n1, 512 }) ||
        !impl->allocFp16Tensor(impl->tMedA2X[0],  { n2, 256 }) ||
        !impl->allocFp16Tensor(impl->tMedA2X[1],  { n2, 256 }) ||
        !impl->allocFp16Tensor(impl->tMedA2Qkv,   { n2, 768 }) ||
        !impl->allocFp16Tensor(impl->tMedA2Attn,  { n2, 256 }) ||
        !impl->allocFp16Tensor(impl->tMedA2Mlp,   { n2, 1024 })) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "VFG: failed to allocate FP16 GPU tensors");
        return false;
    }

    impl->tUploadBuf = impl->makeUploadBuffer(256u);
    if (!impl->tUploadBuf || FAILED(impl->tUploadBuf->Map(0, nullptr, reinterpret_cast<void**>(&impl->tUploadMapped)))) {
        return false;
    }

    for (int bi = 0; bi < 4; ++bi) {
        if (!impl->uploadStaticBuffer(plan.a1RpbScaled[bi].data(), plan.a1RpbScaled[bi].size() * 2u, impl->medA1Rpb[bi]) ||
            !impl->uploadStaticBuffer(plan.a2RpbScaled[bi].data(), plan.a2RpbScaled[bi].size() * 2u, impl->medA2Rpb[bi])) {
            return false;
        }
    }

    // Wire the 19 compiled operators to their dynamic input/output tensor buffers
    std::vector<Impl::BindSpec> specs;
    specs.reserve(19);
    specs.push_back({ &plan.stem, &impl->dmlMedStem, { &impl->tMedImg1x }, { &impl->tMedA1X[0], &impl->tMedA1Qkv } });
    for (int b = 0; b < 8; ++b) {
        const bool isA2 = (b >= 4);
        const int bi = b & 3;
        const auto& xArr = isA2 ? impl->tMedA2X : impl->tMedA1X;
        const auto& attnBuf = isA2 ? impl->tMedA2Attn : impl->tMedA1Attn;
        const auto& mlpBuf  = isA2 ? impl->tMedA2Mlp  : impl->tMedA1Mlp;
        const auto& qkvBuf  = isA2 ? impl->tMedA2Qkv  : impl->tMedA1Qkv;

        specs.push_back({ &plan.blockA[b], &impl->dmlMedBlockA[b], { &xArr[0], &attnBuf }, { &xArr[1], &mlpBuf } });
        if (bi < 3) {
            specs.push_back({ &plan.blockB[b], &impl->dmlMedBlockB[b], { &xArr[1], &mlpBuf }, { &xArr[0], &qkvBuf } });
        } else if (!isA2) {
            specs.push_back({ &plan.blockB[b], &impl->dmlMedBlockB[b], { &xArr[1], &mlpBuf }, { &impl->tMedAttn1Ps, &impl->tMedA2X[0], &impl->tMedA2Qkv } });
        } else {
            specs.push_back({ &plan.blockB[b], &impl->dmlMedBlockB[b], { &xArr[1], &mlpBuf }, { &impl->tMedAttn2Ps } });
        }
    }
    specs.push_back({ &plan.stage1, &impl->dmlMedStage1, { &impl->tMedAttn2Ps, &impl->tMedImg4x, &impl->tTimestep }, { &impl->tMedStage1 } });
    specs.push_back({ &plan.stage2, &impl->dmlMedStage2, { &impl->tMedAttn1Ps, &impl->tMedImg2x, &impl->tMedMidWarp, &impl->tTimestep }, { &impl->tMedStage2 } });

    if (!impl->initializeNativeDmlOps(specs)) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "VFG: Native DirectML initialization failed");
        return false;
    }

    SDL_LogInfo(SDL_LOG_CATEGORY_APPLICATION,
                "VFG initialized: %dx%d -> flow %ux%u (pad %ux%u, %dp, %s, %s)",
                width, height,
                impl->geo.flowW, impl->geo.flowH,
                impl->geo.padW, impl->geo.padH,
                impl->flowResolution,
                impl->usingSm66 ? "SM6.6" : "SM6.0",
                format == DXGI_FORMAT_R10G10B10A2_UNORM ? "HDR10" : "SDR");

    m_Impl = std::move(impl);
    return true;
}

uint64_t D3D11Vfg::submitFrameD3D11(ID3D11Texture2D* currentFrame)
{
    if (!m_Impl || !currentFrame) {
        return 0;
    }

    // Advance ring slot so previous frame remains intact in inputs[1 - parity]
    m_Impl->currentParity = 1u - m_Impl->currentParity;
    m_Impl->backboneValid = false;

    // Ensure any prior D3D12 read on the shared ring slot has completed before overwriting it
    if (m_Impl->lastD3d12SubmittedFence > 0) {
        m_Impl->d3d11Context4->Wait(m_Impl->d3d11SharedFence.Get(), m_Impl->lastD3d12SubmittedFence);
    }

    m_Impl->d3d11Context4->CopyResource(m_Impl->d3d11Inputs[m_Impl->currentParity].Get(), currentFrame);
    uint64_t sig = ++m_Impl->sharedFenceValue;
    if (FAILED(m_Impl->d3d11Context4->Signal(m_Impl->d3d11SharedFence.Get(), sig))) {
        m_Impl->consecutiveFailures++;
        return 0;
    }
    return sig;
}

bool D3D11Vfg::dispatchAndWait(uint64_t d3d11SignalVal, float phase, bool resetFlag, uint64_t timeoutUs)
{
    if (!m_Impl || d3d11SignalVal == 0) {
        return false;
    }

    // First frame (or after gap/pause): store frame A only, nothing to interpolate yet
    if (!m_Impl->primed || resetFlag) {
        m_Impl->primed = true;
        m_Impl->backboneValid = false;
        m_Impl->consecutiveFailures = 0;
        return false;
    }

    // Ensure the single command allocator is idle before resetting
    if (m_Impl->lastD3d12SubmittedFence > 0 &&
        m_Impl->d3d12SharedFence->GetCompletedValue() < m_Impl->lastD3d12SubmittedFence) {
        DWORD waitMs = std::max<DWORD>(1u, DWORD((timeoutUs + 999u) / 1000u));
        if (!m_Impl->waitGpuFence(m_Impl->lastD3d12SubmittedFence, waitMs)) {
            m_Impl->missedFrames++;
            m_Impl->consecutiveFailures++;
            return false;
        }
    }

    LARGE_INTEGER freq{}, tStart{}, tEnd{};
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&tStart);

    // GPU-side wait for D3D11 CopyResource to finish
    if (FAILED(m_Impl->queue->Wait(m_Impl->d3d12SharedFence.Get(), d3d11SignalVal))) {
        m_Impl->consecutiveFailures++;
        return false;
    }

    if (FAILED(m_Impl->cmdAlloc->Reset()) ||
        FAILED(m_Impl->cmdList->Reset(m_Impl->cmdAlloc.Get(), nullptr))) {
        m_Impl->consecutiveFailures++;
        return false;
    }

    ID3D12DescriptorHeap* heaps[] = { m_Impl->descHeap.Get() };
    m_Impl->cmdList->SetDescriptorHeaps(1, heaps);

    const unsigned parity = m_Impl->currentParity;
    const unsigned prevIdx = 1u - parity;
    const unsigned currIdx = parity;

    // Transition shared textures from COMMON (D3D11 interop state) to compute states
    D3D12_RESOURCE_BARRIER inBarriers[3]{};
    transitionBarrier(inBarriers[0], m_Impl->d3d12Inputs[prevIdx].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transitionBarrier(inBarriers[1], m_Impl->d3d12Inputs[currIdx].Get(), D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    transitionBarrier(inBarriers[2], m_Impl->d3d12Output.Get(),          D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    m_Impl->cmdList->ResourceBarrier(3, inBarriers);

    // 1) Time-independent backbone (97.4% of compute — cached across multi-phase subframes!)
    if (!m_Impl->backboneValid) {
        m_Impl->recordShotChange(parity, true);
        m_Impl->recordPreprocess(parity);
        m_Impl->recordDml(m_Impl->dmlMedStem);
        for (uint32_t b = 0; b < 8u; ++b) {
            const bool isA2 = (b >= 4u);
            const uint32_t bi = b & 3u;
            m_Impl->recordWindowAttn(isA2, bi);
            m_Impl->recordDml(m_Impl->dmlMedBlockA[b]);
            m_Impl->recordExactGelu(isA2);
            m_Impl->recordDml(m_Impl->dmlMedBlockB[b]);
        }
        m_Impl->backboneValid = true;
    }

    // 2) Lightweight phase-dependent decoder + final 4-way softmax residual warp
    const float clampedPhase = std::clamp(phase, 0.01f, 0.99f);
    m_Impl->recordTimestepUpload(clampedPhase);
    m_Impl->recordDml(m_Impl->dmlMedStage1);
    m_Impl->recordMidWarp();
    m_Impl->recordDml(m_Impl->dmlMedStage2);
    m_Impl->recordFinalWarp(parity, false);

    // Return shared textures to COMMON for D3D11 sampling
    D3D12_RESOURCE_BARRIER outBarriers[3]{};
    transitionBarrier(outBarriers[0], m_Impl->d3d12Inputs[prevIdx].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    transitionBarrier(outBarriers[1], m_Impl->d3d12Inputs[currIdx].Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COMMON);
    transitionBarrier(outBarriers[2], m_Impl->d3d12Output.Get(),          D3D12_RESOURCE_STATE_UNORDERED_ACCESS,          D3D12_RESOURCE_STATE_COMMON);
    m_Impl->cmdList->ResourceBarrier(3, outBarriers);

    if (FAILED(m_Impl->cmdList->Close())) {
        m_Impl->consecutiveFailures++;
        return false;
    }

    ID3D12CommandList* lists[] = { m_Impl->cmdList.Get() };
    m_Impl->queue->ExecuteCommandLists(1, lists);
    uint64_t doneVal = ++m_Impl->sharedFenceValue;
    m_Impl->lastD3d12SubmittedFence = doneVal;
    if (FAILED(m_Impl->queue->Signal(m_Impl->d3d12SharedFence.Get(), doneVal))) {
        m_Impl->consecutiveFailures++;
        return false;
    }

    DWORD waitMs = std::max<DWORD>(2u, DWORD((timeoutUs + 999u) / 1000u));
    if (!m_Impl->waitGpuFence(doneVal, waitMs)) {
        m_Impl->missedFrames++;
        m_Impl->consecutiveFailures++;
        return false;
    }

    QueryPerformanceCounter(&tEnd);
    uint64_t waitUs = uint64_t((tEnd.QuadPart - tStart.QuadPart) * 1000000 / freq.QuadPart);
    m_Impl->totalWaitUs += waitUs;
    m_Impl->interpolatedFrames++;
    m_Impl->consecutiveFailures = 0;
    return true;
}

void D3D11Vfg::waitOutputOnD3D11()
{
    if (!m_Impl || m_Impl->lastD3d12SubmittedFence == 0) {
        return;
    }
    m_Impl->d3d11Context4->Wait(m_Impl->d3d11SharedFence.Get(), m_Impl->lastD3d12SubmittedFence);
}

uint64_t D3D11Vfg::signalD3D11ReadDone()
{
    if (!m_Impl) {
        return 0;
    }
    uint64_t sig = ++m_Impl->sharedFenceValue;
    if (FAILED(m_Impl->d3d11Context4->Signal(m_Impl->d3d11SharedFence.Get(), sig))) {
        return 0;
    }
    return sig;
}

void D3D11Vfg::reset()
{
    if (!m_Impl) {
        return;
    }
    m_Impl->primed = false;
    m_Impl->backboneValid = false;
}

ID3D11ShaderResourceView* D3D11Vfg::outputSrv() const
{
    return m_Impl ? m_Impl->d3d11OutputSrv.Get() : nullptr;
}

int D3D11Vfg::activeFlowResolution() const
{
    return m_Impl ? m_Impl->flowResolution : 0;
}

bool D3D11Vfg::usingSm66() const
{
    return m_Impl && m_Impl->usingSm66;
}

bool D3D11Vfg::hasFailed() const
{
    return m_Impl && m_Impl->consecutiveFailures >= kMaxConsecutiveFailures;
}

uint64_t D3D11Vfg::interpolatedFrames() const
{
    return m_Impl ? m_Impl->interpolatedFrames : 0;
}

double D3D11Vfg::averageWaitUs() const
{
    return (m_Impl && m_Impl->interpolatedFrames > 0)
        ? double(m_Impl->totalWaitUs) / double(m_Impl->interpolatedFrames)
        : 0.0;
}
