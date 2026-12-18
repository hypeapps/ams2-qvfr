// Image check (image_check.h): the shown focus window is split into kTilesX x kTilesY tiles, and each tile gets the
// mean brightness of the focus image and of outer over the same area. One thread group per tile, one thread per
// sample cell; each thread averages four bilinear taps in its cell, so both images are seen at about the same
// density.

#define kTilesX 32
#define kTilesY 24
#define kCells 8  // sample cells per tile side

cbuffer Params : register(b0) {
    float2 focusOffset;  // focus texture uv of the shown window's top left corner
    float2 focusScale;   // focus texture uv per shown window uv
    float2 outerOffset;  // the same in outer
    float2 outerScale;
    uint encode;         // 0: values as stored (0..1); 1: linear (sRGB view); 2: linear HDR (float formats)
    uint3 pad;
};

Texture2D outerTex : register(t0);
Texture2D focusTex : register(t1);
SamplerState linearClamp : register(s0);
RWStructuredBuffer<float2> tiles : register(u0);  // x: focus, y: outer

groupshared float2 g_sum[kCells * kCells];

// Brightness on a roughly perceptual scale, so dark and bright areas weigh alike.
float Brightness(float3 c) {
    float l = dot(c, float3(0.2126, 0.7152, 0.0722));
    if (encode == 2) l = l / (1 + max(l, 0));
    l = saturate(l);
    return encode != 0 ? pow(l, 1 / 2.2) : l;
}

[numthreads(kCells, kCells, 1)]
void CSTiles(uint3 group : SV_GroupID, uint3 thread : SV_GroupThreadID, uint index : SV_GroupIndex) {
    const float2 cell = 1.0 / float2(kTilesX * kCells, kTilesY * kCells);
    const float2 center = (float2(group.xy * kCells + thread.xy) + 0.5) * cell;
    float2 sum = 0;
    [unroll] for (uint k = 0; k < 4; ++k) {
        const float2 w = center + (float2(k & 1, k >> 1) - 0.5) * 0.5 * cell;
        sum.x += Brightness(focusTex.SampleLevel(linearClamp, focusOffset + w * focusScale, 0).rgb);
        sum.y += Brightness(outerTex.SampleLevel(linearClamp, outerOffset + w * outerScale, 0).rgb);
    }
    g_sum[index] = sum * 0.25;
    GroupMemoryBarrierWithGroupSync();
    [unroll] for (uint s = kCells * kCells / 2; s > 0; s >>= 1) {
        if (index < s) g_sum[index] += g_sum[index + s];
        GroupMemoryBarrierWithGroupSync();
    }
    if (index == 0) tiles[group.y * kTilesX + group.x] = g_sum[0] / (kCells * kCells);
}
