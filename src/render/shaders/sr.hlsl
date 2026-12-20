// DLSS SR (sr.h, dlaa.cpp): at the TAA resolve the textures the passes after TAA need are carried from their clones at
// the render size into the originals at the eye size. One full-screen triangle into the original: colors through the
// sampler bound (linear for color formats, point for one-channel data such as linear depth), 16-bit one-channel color
// targets such as the god ray mask through a cubic B-spline (PSSmooth), depth with SV_Depth from the nearest texel (no
// blending of depths at edges).

Texture2D<float4> src : register(t0);
SamplerState samp : register(s0);

struct VsOut {
    float4 pos : SV_Position;
    float2 uv : TEXCOORD0;
};

VsOut VSFull(uint id : SV_VertexID) {
    VsOut o;
    o.uv = float2((id << 1) & 2, id & 2);
    o.pos = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
    return o;
}

float4 PSColor(VsOut i) : SV_Target {
    return src.SampleLevel(samp, i.uv, 0);
}

// Cubic B-spline from four bilinear taps (`samp` linear): no creases at the source's texel edges, so a contour of the
// god ray mask (the edge where the sun's glow saturates) stays round instead of following the texel grid.
float4 PSSmooth(VsOut i) : SV_Target {
    float w, h;
    src.GetDimensions(w, h);
    const float2 size = float2(w, h);
    const float2 p = i.uv * size - 0.5;
    const float2 b = floor(p);
    const float2 f = p - b;
    const float2 f2 = f * f, f3 = f2 * f;
    const float2 w0 = (-f3 + 3 * f2 - 3 * f + 1) / 6;
    const float2 w1 = (3 * f3 - 6 * f2 + 4) / 6;
    const float2 w2 = (-3 * f3 + 3 * f2 + 3 * f + 1) / 6;
    const float2 w3 = f3 / 6;
    const float2 g0 = w0 + w1, g1 = w2 + w3;
    const float2 uv0 = (b - 0.5 + w1 / g0) / size;  // texels b - 1 and b
    const float2 uv1 = (b + 1.5 + w3 / g1) / size;  // texels b + 1 and b + 2
    return g0.y * (g0.x * src.SampleLevel(samp, float2(uv0.x, uv0.y), 0) +
                   g1.x * src.SampleLevel(samp, float2(uv1.x, uv0.y), 0)) +
           g1.y * (g0.x * src.SampleLevel(samp, float2(uv0.x, uv1.y), 0) +
                   g1.x * src.SampleLevel(samp, float2(uv1.x, uv1.y), 0));
}

float PSDepth(VsOut i) : SV_Depth {
    return src.SampleLevel(samp, i.uv, 0).r;
}

// DLSS SR in quad views (sr_cb.h, dlaa-plan S2.1): the passes after the TAA resolve were recorded while the scene's
// render size was in the engine objects, so their constants hold it where the targets now have the view size (soft
// particles and light glows read the depth at SV_Position / size and saw it 1.5 times too far out). A window of such a
// constant buffer, copied into `fixWindow`, gets each pair of floats at an even index that equals a render-size pair
// (width and height, their reciprocals and their fractions) replaced by the view-size pair; the table is in FixPairs.
cbuffer FixPairs : register(b0) {
    uint fixPairCount;   // entries used in fixPairs
    uint fixUnused;      // (the window's size comes from the buffer)
    uint2 fixPad;
    float4 fixPairs[48];  // xy: the render-size pair, zw: the view-size pair
};
RWByteAddressBuffer fixWindow : register(u0);

[numthreads(64, 1, 1)]
void CSFixSizes(uint3 id : SV_DispatchThreadID) {
    const uint i = id.x * 2;
    uint bytes;
    fixWindow.GetDimensions(bytes);
    if (i + 1 >= bytes / 4) return;
    const float2 v = asfloat(fixWindow.Load2(i * 4));
    for (uint p = 0; p < fixPairCount; ++p) {
        const float4 e = fixPairs[p];
        if (all(abs(v - e.xy) <= abs(e.xy) * 2e-6)) {
            fixWindow.Store2(i * 4, asuint(e.zw));
            return;
        }
    }
}
