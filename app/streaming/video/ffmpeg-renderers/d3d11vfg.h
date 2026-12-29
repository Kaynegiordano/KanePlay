// SPDX-License-Identifier: GPL-3.0-only
// Veyra VFG (FGX_Medium) pure-FP16 Native DirectML + HLSL SM 6.6 frame generator
// bridged cleanly from KanePlay's D3D11VA renderer with zero CPU pixel copies.
#pragma once

#include <d3d11_4.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <string>

class D3D11Vfg
{
public:
    D3D11Vfg();
    ~D3D11Vfg();

    // True when DirectML.dll AND verified VFG weights (nvVFXVideoFrameGeneration.dll) are present.
    static bool isRuntimePresent();

    // True when DirectML.dll is present (even if VFG weights aren't downloaded yet).
    static bool isDirectMlPresent();

    // Returns the resolved weights file path if found, or empty string otherwise.
    static std::wstring findWeightsPath();

    // Returns %LOCALAPPDATA%\KaneMode\vfg
    static std::wstring defaultWeightsDirectory();

    // Initializes D3D12 + DirectML FL 6.3 + FGX_Medium on the same adapter LUID as the D3D11 device.
    // flowResolution: 0 = Auto (360p on handheld iGPU @ 50+ FPS, 480p on iGPU @ <50 FPS, 540p on desktop GPU),
    //                 or explicit 360 / 480 / 540 / 720.
    // shaderDirOverride: optional filesystem directory containing VfgAmd*.dxil for standalone tests;
    //                    when null/empty, loads embedded DXIL shaders from Qt resources.
    bool initialize(ID3D11Device* d3d11Device,
                    ID3D11DeviceContext* d3d11Context,
                    DXGI_FORMAT format,
                    int width,
                    int height,
                    int requestedFlowResolution = 0,
                    int streamFps = 60,
                    const wchar_t* shaderDirOverride = nullptr);

    // Step 1 (call with D3D11 context locked):
    // Copies currentFrame into the shared D3D11/D3D12 ring slot and signals D3D12.
    // Returns fence value > 0 on success (0 on failure).
    uint64_t submitFrameD3D11(ID3D11Texture2D* currentFrame);

    // Step 2 (call with D3D11 context UNLOCKED so presentation stays smooth):
    // Runs FGX_Medium backbone (once per frame pair) + decoder/warp for `phase` in (0, 1),
    // waiting up to `timeoutUs` microseconds for D3D12 completion.
    // Call repeatedly with different phases for the same submitted frame pair (backbone is cached).
    // Returns true if the interpolated frame is ready in outputSrv().
    bool dispatchAndWait(uint64_t d3d11SignalVal,
                         float phase,
                         bool reset,
                         uint64_t timeoutUs);

    // Step 3 (call with D3D11 context locked before reading outputSrv()):
    // Inserts GPU-side D3D11 wait on the D3D12 completion fence.
    void waitOutputOnD3D11();

    // Optional (call with D3D11 context locked after drawing outputSrv() when dispatching
    // a subsequent phase for the same frame pair, so D3D12 waits for D3D11 to finish reading).
    uint64_t signalD3D11ReadDone();

    // Forgets frame history (after packet gap, pause, or seek).
    void reset();

    ID3D11ShaderResourceView* outputSrv() const;
    int activeFlowResolution() const;
    bool usingSm66() const;
    bool hasFailed() const;
    uint64_t interpolatedFrames() const;
    double averageWaitUs() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_Impl;
};
