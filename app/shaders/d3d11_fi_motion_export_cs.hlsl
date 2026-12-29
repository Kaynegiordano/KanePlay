// Frame interpolation: exports refined per-pixel motion vectors (current -> previous,
// in pixels) for AMD FidelityFX FSR 3.1 Frame Generation.
//
// Inspired by Veyra's FlowRefine: each pixel tests the smoothly interpolated
// block motion, the midpoint-shifted block motion, all 9 vectors of the 3x3
// block neighbourhood, and zero, picking the displacement where prev(pos + mv)
// best agrees with curr(pos) and its 4-tap neighbourhood.
//
// Static UI/HUD elements (unchanged at zero displacement AND disagreeing with
// surrounding motion) cleanly output (0, 0), while uniform moving regions
// inherit their coherent block motion.

Texture2D<float4> prevFrame : register(t0);
Texture2D<float4> currFrame : register(t1);
Texture2D<float4> motionField : register(t2);   // xy: symmetric half-motion d (prev(p-d) == curr(p+d))
Texture2D<float> prevLuma : register(t3);       // Half resolution
Texture2D<float> currLuma : register(t4);
RWTexture2D<float2> motionOut : register(u0);   // Full resolution R16G16_FLOAT (pixels: prev - curr)
SamplerState linearClamp : register(s0);

cbuffer MOTION_EXPORT_CONST_BUF : register(b0)
{
    float2 videoSize;
    float2 invVideoSize;
    float2 gridSize;
    float blockSize;
    float padding;
};

#define STATIC_START 0.012
#define STATIC_END 0.035
#define HUD_DISAGREE_THRESHOLD 0.03
#define NEIGHBOURHOOD_RADIUS 3.0

float luma(float3 rgb)
{
    return dot(rgb, float3(0.299, 0.587, 0.114));
}

float neighbourhoodMismatch(float2 posA, float2 posB)
{
    float2 uvA = posA * invVideoSize;
    float2 uvB = posB * invVideoSize;
    float2 dx = float2(NEIGHBOURHOOD_RADIUS * invVideoSize.x, 0);
    float2 dy = float2(0, NEIGHBOURHOOD_RADIUS * invVideoSize.y);

    float mismatch = 0;
    mismatch += abs(prevLuma.SampleLevel(linearClamp, uvA - dx, 0) - currLuma.SampleLevel(linearClamp, uvB - dx, 0));
    mismatch += abs(prevLuma.SampleLevel(linearClamp, uvA + dx, 0) - currLuma.SampleLevel(linearClamp, uvB + dx, 0));
    mismatch += abs(prevLuma.SampleLevel(linearClamp, uvA - dy, 0) - currLuma.SampleLevel(linearClamp, uvB - dy, 0));
    mismatch += abs(prevLuma.SampleLevel(linearClamp, uvA + dy, 0) - currLuma.SampleLevel(linearClamp, uvB + dy, 0));
    return mismatch * 0.25;
}

float2 sampleMotionField(float2 pixelPos)
{
    float2 uv = clamp(pixelPos / (gridSize * blockSize), 0.0, 1.0);
    return motionField.SampleLevel(linearClamp, uv, 0).xy;
}

void testCandidate(float2 d, float bias, float2 pos, float currY,
                   bool isMoving, inout float bestError, inout float bestMovingError, inout float2 bestMv)
{
    float2 mv = -2.0 * d;
    float2 prevPos = pos + mv;
    float sampleY = luma(prevFrame.SampleLevel(linearClamp, prevPos * invVideoSize, 0).rgb);
    float rawErr = abs(sampleY - currY) + neighbourhoodMismatch(prevPos, pos) * 4.0;
    if (isMoving && rawErr < bestMovingError) {
        bestMovingError = rawErr;
    }
    float err = rawErr + bias;
    if (err < bestError) {
        bestError = err;
        bestMv = mv;
    }
}

[numthreads(8, 8, 1)]
void main(uint3 dispatchThreadId : SV_DispatchThreadID)
{
    uint2 px = dispatchThreadId.xy;
    if (px.x >= (uint)videoSize.x || px.y >= (uint)videoSize.y) {
        return;
    }

    float2 pos = float2(px) + 0.5;
    float2 uv = pos * invVideoSize;

    float currY = luma(currFrame.SampleLevel(linearClamp, uv, 0).rgb);
    float prevY = luma(prevFrame.SampleLevel(linearClamp, uv, 0).rgb);

    int2 maxBlock = int2(gridSize) - 1;
    int2 centerBlock = clamp((int2)(pos / blockSize), int2(0, 0), maxBlock);

    float2 smooth = sampleMotionField(pos);
    float2 midSmooth = sampleMotionField(pos - smooth);

    float bestError = 1e30;
    float bestMovingError = 1e30;
    float2 bestMv = float2(0.0, 0.0);

    // 1. Midpoint-aligned and smooth interpolated block motion
    testCandidate(midSmooth, 0.0, pos, currY, true, bestError, bestMovingError, bestMv);
    testCandidate(smooth, 0.004, pos, currY, true, bestError, bestMovingError, bestMv);

    // 2. Full 3x3 block neighbourhood (Veyra FlowRefine style) to preserve sharp object boundaries
    [unroll]
    for (int dy = -1; dy <= 1; dy++) {
        [unroll]
        for (int dx = -1; dx <= 1; dx++) {
            int2 b = clamp(centerBlock + int2(dx, dy), int2(0, 0), maxBlock);
            float2 v = motionField.Load(int3(b, 0)).xy;
            float bias = (dx == 0 && dy == 0) ? 0.01 : 0.018;
            testCandidate(v, bias, pos, currY, true, bestError, bestMovingError, bestMv);
        }
    }

    // 3. Zero motion candidate (static background / HUD)
    testCandidate(float2(0.0, 0.0), 0.015, pos, currY, false, bestError, bestMovingError, bestMv);

    // Protect static UI/HUD only when pixel is unchanged at zero motion AND
    // disagrees with moving candidates (avoids zeroing flat moving objects).
    float staticChange = max(abs(prevY - currY), neighbourhoodMismatch(pos, pos));
    if (staticChange < STATIC_END && bestMovingError > HUD_DISAGREE_THRESHOLD) {
        float staticWeight = 1.0 - smoothstep(STATIC_START, STATIC_END, staticChange);
        bestMv *= (1.0 - staticWeight);
    }

    motionOut[px] = bestMv;
}
