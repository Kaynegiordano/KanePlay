// SPDX-License-Identifier: GPL-3.0-only
// Intel XeSS Frame Generation (XeSS-FG 2x + XeLL) D3D12 proxy swapchain presenter
// with dense GPU bidirectional pyramidal optical flow, bridged with zero CPU copies
// from KanePlay's D3D11VA renderer.
#pragma once

#include <d3d11_4.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <cstdint>
#include <memory>
#include <string>

class D3D11XessFg
{
public:
    D3D11XessFg();
    ~D3D11XessFg();

    // True when both libxess_fg.dll and libxell.dll are present in a known runtime folder.
    static bool isRuntimePresent();

    // Returns the folder containing libxess_fg.dll + libxell.dll, or empty string if missing.
    static std::wstring findRuntimeDirectory();

    // Initializes D3D12 + XeLL + Intel XeSS-FG proxy swapchain on the same adapter LUID
    // as d3d11Device, plus the shared D3D11->D3D12 color surface and optical flow pipelines.
    // Note: hwnd must not already have an active DXGI swapchain bound to it.
    bool initialize(ID3D11Device* d3d11Device,
                    ID3D11DeviceContext* d3d11Context,
                    IDXGIFactory5* dxgiFactory,
                    HWND hwnd,
                    const DXGI_SWAP_CHAIN_DESC1& swapChainDesc,
                    int requestedFlowResolution = 0,
                    int streamFps = 60);

    // D3D11 render target view backed by the shared D3D11/D3D12 display surface.
    // Render the letterboxed video frame and overlays into this RTV on D3D11.
    ID3D11RenderTargetView* d3d11RenderTargetView() const;

    // Shared D3D11 color texture (for diagnostic captures).
    ID3D11Texture2D* d3d11ColorTexture() const;

    // Call with D3D11 context locked right after drawing into d3d11RenderTargetView().
    // Signals the shared D3D11->D3D12 fence and flushes the D3D11 context.
    uint64_t signalFrameReadyD3D11();

    // Call with D3D11 context UNLOCKED so FFmpeg decoding never stalls.
    // Runs GPU bidirectional optical flow inside videoRect, copies shared color to the
    // XeSS-FG proxy backbuffer, tags motion/depth/letterbox/constants, and calls Present().
    HRESULT presentFrame(uint64_t d3d11SignalVal,
                         const RECT& videoRect,
                         bool enableFg,
                         bool resetHistory,
                         bool isHdr,
                         float frameRenderTimeMs,
                         UINT syncInterval,
                         UINT presentFlags);

    // Resizes the XeSS-FG proxy swapchain and recreates the shared D3D11 color surface.
    // Must be called when no presentFrame() is in flight.
    bool resize(int width, int height);

    // Updates HDR / SDR swapchain color space on the XeSS-FG proxy swapchain.
    HRESULT setColorSpace(DXGI_COLOR_SPACE_TYPE colorSpace);

    // Resets optical flow and XeSS-FG temporal history.
    void reset();

    int activeFlowHeight() const;
    uint32_t maxSupportedInterpolations() const;
    uint64_t generatedFrames() const;
    uint64_t presentedFrames() const;
    bool isActive() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_Impl;
};
