// SPDX-License-Identifier: GPL-3.0-only
// Intel XeSS-FG guidance: edge-aware bilateral 3x3 flow filter.
// Removes isolated patch-match outliers while keeping moving object boundaries sharp.

Texture2D<float2> rawFlow : register(t0);
Texture2D<float> srcLuma : register(t1);
RWTexture2D<float2> smoothFlow : register(u0);

cbuffer SmoothParams : register(b0)
{
    uint width;
    uint height;
    uint pad0;
    uint pad1;
};

[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height) {
        return;
    }

    int2 lim = int2(width - 1, height - 1);
    int2 center = int2(id.xy);
    float cLuma = srcLuma[center];
    float2 cFlow = rawFlow[center];

    float2 sumV = float2(0.0, 0.0);
    float sumW = 0.0;

    [unroll]
    for (int dy = -1; dy <= 1; ++dy) {
        [unroll]
        for (int dx = -1; dx <= 1; ++dx) {
            int2 q = clamp(center + int2(dx, dy), int2(0, 0), lim);
            float2 v = rawFlow[q];
            if (!all(isfinite(v))) continue;
            float dl = abs(srcLuma[q] - cLuma);
            float dv = length(v - cFlow);
            float spatial = (dx == 0 && dy == 0) ? 1.5 : ((dx == 0 || dy == 0) ? 1.0 : 0.7);
            float w = spatial * exp(-dl * 20.0) * exp(-dv * 0.35);
            sumV += v * w;
            sumW += w;
        }
    }

    smoothFlow[center] = (sumW > 1e-4) ? (sumV / sumW) : cFlow;
}
