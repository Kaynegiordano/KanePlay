#pragma once

#include <d3d11_4.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>

// Frame generation powered by AMD FidelityFX FSR 3.1 (via the official signed
// FidelityFX DX12 runtime DLLs) bridged from the D3D11VA renderer with zero
// CPU pixel copies (shared D3D11 <-> D3D12 textures + shared GPU fence).
//
// Runs cross-vendor on AMD (including ROG Ally X), NVIDIA, and Intel DX12 GPUs
// without hijacking the swapchain (FFX_FRAMEGENERATION_FLAG_NO_SWAPCHAIN_CONTEXT_NOTIFY),
// so D3D11FiPresenter retains exact VRR / V-Sync cadence and overlays remain intact.
class D3D11FsrFg
{
public:
    D3D11FsrFg();
    ~D3D11FsrFg();

    // Checks whether the FidelityFX DX12 runtime DLLs are deployed beside the app.
    static bool isRuntimePresent();

    // Creates the D3D12 device on the same adapter as d3d11Device, opens shared
    // interop textures/fence, and initializes the FSR 3.1 FG provider.
    bool initialize(ID3D11Device5* d3d11Device, ID3D11DeviceContext4* d3d11Context,
                    DXGI_FORMAT format, int width, int height);

    // Must be called with the D3D11 context locked.
    // Copies currentFrame into the shared color texture, lets the caller fill
    // the shared motion-vector UAV, signals the shared fence, and flushes D3D11.
    // Returns the fence value D3D12 must wait on, or 0 on failure.
    ID3D11UnorderedAccessView* motionUav() const;
    uint64_t prepareD3D11(ID3D11Texture2D* currentFrame);

    // Must be called WITHOUT the D3D11 context lock so the present thread can
    // keep displaying frames while D3D12 runs FSR 3.1.
    // Waits on signalValue, dispatches FSR 3.1 FG, and waits up to timeoutUs.
    // Returns true when an interpolated frame is ready in outputSrv().
    bool dispatchAndWait(uint64_t signalValue, bool reset, float elapsedMs, uint64_t timeoutUs);

    // Interpolated frame SRV on the D3D11 device (valid after dispatchAndWait() returns true).
    ID3D11ShaderResourceView* outputSrv() const;

    // Resets temporal history (e.g. after network packet loss or pause).
    void reset();

    // True once FSR 3.1 failed repeatedly, so the caller can fall back cleanly.
    bool hasFailed() const;

    // Provider version string reported by FidelityFX (e.g. "3.1.6").
    const char* providerVersion() const;

    // Average GPU wait time per interpolated frame in microseconds.
    double averageWaitUs() const;
    uint64_t interpolatedFrames() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m;
};
