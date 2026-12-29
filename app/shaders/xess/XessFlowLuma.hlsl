// SPDX-License-Identifier: GPL-3.0-only
// Intel XeSS-FG guidance: RGB/HDR10 -> perceptual luma and 2x Gaussian pyramid downsample.

Texture2D<float4> srcTex : register(t0);
RWTexture2D<float> dstLuma : register(u0);
SamplerState linearClamp : register(s0);

cbuffer LumaParams : register(b0)
{
    uint outW;
    uint outH;
    uint srcX;
    uint srcY;
    uint srcW;
    uint srcH;
    uint mode;   // 0 = RGB/HDR10 region -> L0 luma, 1 = luma 2x downsample
    uint isHdr;  // 0 = SDR BT.709, 1 = HDR10 PQ BT.2020
};

float rgbToLuma(float3 rgb)
{
    return isHdr != 0
        ? dot(rgb, float3(0.2627, 0.6780, 0.0593))
        : dot(rgb, float3(0.2126, 0.7152, 0.0722));
}

[numthreads(16, 16, 1)]
void main(uint3 id : SV_DispatchThreadID)
{
    if (id.x >= outW || id.y >= outH) {
        return;
    }

    uint texW, texH;
    srcTex.GetDimensions(texW, texH);
    float2 invTex = 1.0 / max(float2(texW, texH), float2(1.0, 1.0));

    if (mode == 0) {
        // 4-tap box-bilinear filter inside the active video region [srcX..srcX+srcW, srcY..srcY+srcH]
        float2 regionBase = float2(srcX, srcY);
        float2 regionSize = float2(srcW, srcH);
        float2 stepPx = regionSize / float2(outW, outH);
        float2 center = regionBase + (float2(id.xy) + 0.5) * stepPx;
        float2 off = stepPx * 0.25;

        float3 c0 = srcTex.SampleLevel(linearClamp, (center + float2(-off.x, -off.y)) * invTex, 0).rgb;
        float3 c1 = srcTex.SampleLevel(linearClamp, (center + float2( off.x, -off.y)) * invTex, 0).rgb;
        float3 c2 = srcTex.SampleLevel(linearClamp, (center + float2(-off.x,  off.y)) * invTex, 0).rgb;
        float3 c3 = srcTex.SampleLevel(linearClamp, (center + float2( off.x,  off.y)) * invTex, 0).rgb;

        dstLuma[id.xy] = saturate(rgbToLuma(0.25 * (c0 + c1 + c2 + c3)));
    }
    else {
        // 4-tap bilinear 2x downsample from previous luma pyramid level
        float2 uv = (float2(id.xy) + 0.5) / float2(outW, outH);
        float2 d = 0.5 * invTex;
        float l0 = srcTex.SampleLevel(linearClamp, uv + float2(-d.x, -d.y), 0).r;
        float l1 = srcTex.SampleLevel(linearClamp, uv + float2( d.x, -d.y), 0).r;
        float l2 = srcTex.SampleLevel(linearClamp, uv + float2(-d.x,  d.y), 0).r;
        float l3 = srcTex.SampleLevel(linearClamp, uv + float2( d.x,  d.y), 0).r;
        dstLuma[id.xy] = 0.25 * (l0 + l1 + l2 + l3);
    }
}
