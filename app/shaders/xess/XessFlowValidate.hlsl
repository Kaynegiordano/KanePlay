// SPDX-License-Identifier: GPL-3.0-only
// Intel XeSS-FG guidance: forward-backward consistency + photometric validation.
// Produces clean current->previous R16G16_FLOAT motion vectors for Intel XeSS-FG.

Texture2D<float2> backwardFlow : register(t0);
Texture2D<float2> forwardFlow : register(t1);
Texture2D<float> prevLuma : register(t2);
Texture2D<float> currLuma : register(t3);
RWTexture2D<float2> outMotion : register(u0);
SamplerState linearClamp : register(s0);

cbuffer ValidateParams : register(b0)
{
    uint width;
    uint height;
    uint resetHistory;
    uint pad0;
    float scaleX;
    float scaleY;
    float pad1;
    float pad2;
};

[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height) {
        return;
    }

    if (resetHistory != 0) {
        outMotion[id.xy] = float2(0.0, 0.0);
        return;
    }

    float2 invSize = 1.0 / float2(width, height);
    float2 v = backwardFlow[id.xy];
    float2 q = float2(id.xy) + 0.5 + v;

    float trust = 0.0;
    if (all(isfinite(v)) && q.x >= 0.0 && q.y >= 0.0 && q.x <= (float)width && q.y <= (float)height) {
        float2 rev = forwardFlow.SampleLevel(linearClamp, q * invSize, 0);
        float pLuma = prevLuma.SampleLevel(linearClamp, q * invSize, 0);
        float cLuma = currLuma[id.xy];

        float photoErr = abs(cLuma - pLuma);
        float consistency = length(v + rev);

        // Smooth confidence gate (rejects disocclusions and bad matches cleanly)
        trust = (1.0 - smoothstep(0.04, 0.18, photoErr))
              * (1.0 - smoothstep(0.75, 3.0, consistency));

        // Suppress tiny sub-quarter-pixel shimmer on static HUD / menus
        float mag = length(v);
        trust *= smoothstep(0.08, 0.25, mag);

        if (!isfinite(trust)) {
            trust = 0.0;
        }
    }

    outMotion[id.xy] = (trust > 0.01) ? (v * trust * float2(scaleX, scaleY)) : float2(0.0, 0.0);
}
