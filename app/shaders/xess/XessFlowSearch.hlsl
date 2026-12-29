// SPDX-License-Identifier: GPL-3.0-only
// Intel XeSS-FG guidance: dense coarse-to-fine pyramidal patch-match + sub-pixel refinement.
// Computes displacement v (in pixels of this pyramid level) such that refLuma(p + v) ~= srcLuma(p).

Texture2D<float> srcLuma : register(t0);
Texture2D<float> refLuma : register(t1);
Texture2D<float2> coarseFlow : register(t2);
Texture2D<float2> temporalFlow : register(t3);
RWTexture2D<float2> dstFlow : register(u0);
SamplerState linearClamp : register(s0);

cbuffer SearchParams : register(b0)
{
    uint width;
    uint height;
    uint coarseW;
    uint coarseH;
    int searchRadius;
    uint isCoarsest;
    uint hasTemporal;
    uint refineSubpixel;
};

float patchCost(float2 p, float2 v, float2 invSize, float2 pred, float regWeight)
{
    // 5x5 sparse-plus-cross window (13 taps) for fast, sharp patch matching
    static const float2 kOffsets[13] = {
        float2( 0.0,  0.0),
        float2(-1.0,  0.0), float2( 1.0,  0.0), float2( 0.0, -1.0), float2( 0.0,  1.0),
        float2(-1.0, -1.0), float2( 1.0, -1.0), float2(-1.0,  1.0), float2( 1.0,  1.0),
        float2(-2.0,  0.0), float2( 2.0,  0.0), float2( 0.0, -2.0), float2( 0.0,  2.0)
    };
    static const float kWeights[13] = {
        2.0,
        1.5, 1.5, 1.5, 1.5,
        1.0, 1.0, 1.0, 1.0,
        0.75, 0.75, 0.75, 0.75
    };

    float2 q = p + v;
    float sad = 0.0;
    [unroll]
    for (int i = 0; i < 13; ++i) {
        float s = srcLuma.SampleLevel(linearClamp, (p + kOffsets[i]) * invSize, 0);
        float r = refLuma.SampleLevel(linearClamp, (q + kOffsets[i]) * invSize, 0);
        sad += abs(s - r) * kWeights[i];
    }

    // Light regularization keeps flat regions coherent without fighting real edges
    float2 diff = v - pred;
    float reg = regWeight * (abs(diff.x) + abs(diff.y));

    // Penalize out-of-frame motion slightly so border pixels stay well-behaved
    float oob = 0.0;
    if (q.x < 0.0 || q.x > (float)width || q.y < 0.0 || q.y > (float)height) {
        oob = 0.25;
    }

    return sad + reg + oob;
}

[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= width || id.y >= height) {
        return;
    }

    float2 invSize = 1.0 / float2(width, height);
    float2 p = float2(id.xy) + 0.5;

    float2 bestV = float2(0.0, 0.0);
    float2 pred = float2(0.0, 0.0);
    float bestCost = 1e30;

    if (isCoarsest != 0) {
        float reg = 0.015;
        // Exhaustive search on coarsest pyramid level
        for (int dy = -searchRadius; dy <= searchRadius; ++dy) {
            for (int dx = -searchRadius; dx <= searchRadius; ++dx) {
                float2 cand = float2((float)dx, (float)dy);
                float c = patchCost(p, cand, invSize, pred, reg);
                if (c < bestCost) {
                    bestCost = c;
                    bestV = cand;
                }
            }
        }
        if (hasTemporal != 0) {
            float2 tv = temporalFlow.SampleLevel(linearClamp, p * invSize, 0);
            if (all(isfinite(tv))) {
                float c = patchCost(p, tv, invSize, pred, reg * 0.5);
                if (c < bestCost) {
                    bestCost = c;
                    bestV = tv;
                }
            }
        }
    }
    else {
        float2 scale = float2(width, height) / max(float2(coarseW, coarseH), float2(1.0, 1.0));
        float2 invCoarse = 1.0 / max(float2(coarseW, coarseH), float2(1.0, 1.0));
        float2 cp = (p / scale);

        // Center coarse prediction
        pred = coarseFlow.SampleLevel(linearClamp, cp * invCoarse, 0) * scale;
        if (!all(isfinite(pred))) {
            pred = float2(0.0, 0.0);
        }

        float reg = 0.006;

        // Test center coarse prediction, zero motion, and 4 spatial neighbors from coarse level
        static const float2 kNeigh[5] = {
            float2(0.0, 0.0),
            float2(-1.0, 0.0), float2(1.0, 0.0),
            float2(0.0, -1.0), float2(0.0, 1.0)
        };
        [unroll]
        for (int i = 0; i < 5; ++i) {
            float2 cand = coarseFlow.SampleLevel(linearClamp, (cp + kNeigh[i]) * invCoarse, 0) * scale;
            if (!all(isfinite(cand))) continue;
            float c = patchCost(p, cand, invSize, pred, reg);
            if (c < bestCost) {
                bestCost = c;
                bestV = cand;
            }
        }

        // Always test static zero (crucial for HUD/text over moving backgrounds)
        {
            float c0 = patchCost(p, float2(0.0, 0.0), invSize, float2(0.0, 0.0), 0.0);
            if (c0 < bestCost) {
                bestCost = c0;
                bestV = float2(0.0, 0.0);
            }
        }

        if (hasTemporal != 0) {
            float2 tv = temporalFlow.SampleLevel(linearClamp, p * invSize, 0);
            if (all(isfinite(tv))) {
                float ct = patchCost(p, tv, invSize, pred, reg * 0.5);
                if (ct < bestCost) {
                    bestCost = ct;
                    bestV = tv;
                }
            }
        }

        // Two-stage local refinement: +/- 1.0 px then +/- 0.5 px
        float2 stepBest = bestV;
        static const float2 kRing[8] = {
            float2(-1.0,  0.0), float2( 1.0,  0.0), float2( 0.0, -1.0), float2( 0.0,  1.0),
            float2(-1.0, -1.0), float2( 1.0, -1.0), float2(-1.0,  1.0), float2( 1.0,  1.0)
        };

        [unroll]
        for (int i = 0; i < 8; ++i) {
            float2 cand = stepBest + kRing[i];
            float c = patchCost(p, cand, invSize, pred, reg);
            if (c < bestCost) {
                bestCost = c;
                bestV = cand;
            }
        }

        stepBest = bestV;
        [unroll]
        for (int i = 0; i < 8; ++i) {
            float2 cand = stepBest + kRing[i] * 0.5;
            float c = patchCost(p, cand, invSize, pred, reg);
            if (c < bestCost) {
                bestCost = c;
                bestV = cand;
            }
        }

        if (refineSubpixel != 0) {
            // Sub-pixel 0.25 px cross polish
            stepBest = bestV;
            [unroll]
            for (int i = 0; i < 4; ++i) {
                float2 cand = stepBest + kRing[i] * 0.25;
                float c = patchCost(p, cand, invSize, pred, reg);
                if (c < bestCost) {
                    bestCost = c;
                    bestV = cand;
                }
            }
        }
    }

    dstFlow[id.xy] = bestV;
}
