// MVR gate B8 (mvr_pass.h): the module's own passes, one full-screen triangle each.
// - PSDepth: the depth of view 1 (slice 1 of the pass's two-slice copy, top-left corner) into the eye's stash at the
//   focus size: D3D11 copies no part of a depth texture. MVR's view 1 differs from focus's own pass by the GPU's
//   sub-pixel snapping (tens to hundreds of float steps on sloped surfaces, another surface on some silhouette pixels),
//   and the game's later passes (forward, velocity) draw focus's own geometry with LESS_EQUAL against this depth. So it
//   can be made conservative: dilate = the farthest of the 3 x 3 neighbourhood, plus slopeScale pixels' worth of the
//   local slope, plus biasUlps float steps (never past 1, the far plane), or plus `metres` where that is more: the engine
//   rounds each eye's matrices from world positions far from the origin, which moves an object by tenths of a millimetre, at
//   a cockpit's distances many more float steps than biasUlps. The forward pass writes depth, so the exact depth of focus's
//   geometry is back after it.
// - PSMask: a sun mask of outer (1/4 size, drawn at the end of the G-buffer pass) read in the focus window into the
//   focus group's mask target: outer UV = origin + focus UV * scale.
// - PSDepthIn (gate B9c): a focus-size depth (focus's clone) as it is into the top-left corner of slice 1 of a
//   two-slice copy, where the MVR forward pass then draws view 1 against it.

cbuffer Params : register(b0) {
    float2 origin;   // the focus window's top left corner in outer UV
    float2 scale;    // the focus window's size in outer UV
    float2 invSize;  // 1 / the target's size, pixels
    float2 pad;
};

cbuffer DepthParams : register(b1) {
    uint biasUlps;     // float steps farther
    float slopeScale;  // plus this many pixels' worth of the local depth slope
    uint2 cornerSize;  // focus's corner of slice 1 (neighbours are read inside it)
    uint dilate;       // 1: the farthest depth of the 3 x 3 neighbourhood first
    uint slice;        // PSDepth's slice: 1 (view 1's corner), 0 (outer's corner in the corner layout, B20 K2)
    float metres;      // at least this much farther from the camera; needs nearPlane
    float nearPlane;   // the engine's depth is 1 - nearPlane / z (the far plane too far to count); 0: not known
};

Texture2DArray<float> depthArr : register(t0);
Texture2D<float> mask : register(t0);
Texture2D<float> depthIn : register(t0);
SamplerState linearClamp : register(s0);

float4 VSMain(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float DepthAt(int2 p) {
    return depthArr.Load(int4(clamp(p, int2(0, 0), int2(cornerSize) - 1), slice, 0));
}

float Farther(float d) {
    const float w = 1 - d;  // nearPlane / z
    const float by = nearPlane > 0 ? metres * w * w / (nearPlane + metres * w) : 0;
    return min(max(asfloat(asuint(d) + biasUlps), d + by), 1.0);
}

// The smaller one-sided difference per axis: a surface's slope without the jump at a silhouette.
float Slope(int2 p, float d, int2 axis) {
    const float a = DepthAt(p + axis), b = DepthAt(p - axis);
    const float fa = a < 1.0 ? abs(a - d) : 1.0, fb = b < 1.0 ? abs(d - b) : 1.0;
    return min(fa, fb);
}

float PSDepth(float4 pos : SV_Position) : SV_Depth {
    const int2 p = int2(pos.xy);
    float d = DepthAt(p);
    if (d >= 1.0) return d;
    if (dilate) {
        [unroll] for (int y = -1; y <= 1; ++y)
            [unroll] for (int x = -1; x <= 1; ++x) d = max(d, DepthAt(p + int2(x, y)));
        if (d >= 1.0) return d;
    }
    float moved = d;
    if (slopeScale > 0) {
        const float slope = max(Slope(p, d, int2(1, 0)), Slope(p, d, int2(0, 1)));
        moved += slopeScale * (slope < 1.0 ? slope : 0.0);
    }
    return Farther(moved);
}

float PSMask(float4 pos : SV_Position) : SV_Target {
    return mask.SampleLevel(linearClamp, origin + pos.xy * invSize * scale, 0);
}

// PSBlit (gate B9d, run 5): a color texture of outer (the live track map) read in the focus window into a focus-size
// texture, for view 1 of the forward pass: outer UV = origin + focus UV * scale (as PSMask, all four channels).
Texture2D<float4> colorIn : register(t0);
float4 PSBlit(float4 pos : SV_Position) : SV_Target {
    return colorIn.SampleLevel(linearClamp, origin + pos.xy * invSize * scale, 0);
}

float PSDepthIn(float4 pos : SV_Position) : SV_Depth {
    return depthIn.Load(int3(pos.xy, 0));
}

// MSAA (gate B12): the forward pass's targets are multisampled and D3D11 copies no part of a multisampled texture, so
// the corner goes in and out sample by sample (SV_SampleIndex: the PS runs per sample and writes that sample only).
// - PSColorInMs / PSDepthInMs: focus's clone (focus size) into the corner of slice 1 (the copy-in, as PSDepthIn);
// - PSColorOutMs / PSDepthMs: the corner of slice 1 into focus's clone (the depth with the same choices as PSDepth,
//   the neighbourhood read in the same sample).
Texture2DMS<float4> msColorIn : register(t0);
Texture2DMSArray<float4> msColorArr : register(t0);
Texture2DMS<float> msDepthIn : register(t0);
Texture2DMSArray<float> msDepthArr : register(t0);

float4 PSColorInMs(float4 pos : SV_Position, uint s : SV_SampleIndex) : SV_Target {
    return msColorIn.Load(int2(pos.xy), s);
}

float4 PSColorOutMs(float4 pos : SV_Position, uint s : SV_SampleIndex) : SV_Target {
    return msColorArr.Load(int3(pos.xy, 1), s);
}

float PSDepthInMs(float4 pos : SV_Position, uint s : SV_SampleIndex) : SV_Depth {
    return msDepthIn.Load(int2(pos.xy), s);
}

float DepthAtMs(int2 p, uint s) {
    return msDepthArr.Load(int3(clamp(p, int2(0, 0), int2(cornerSize) - 1), 1), s);
}

float SlopeMs(int2 p, uint s, float d, int2 axis) {
    const float a = DepthAtMs(p + axis, s), b = DepthAtMs(p - axis, s);
    const float fa = a < 1.0 ? abs(a - d) : 1.0, fb = b < 1.0 ? abs(d - b) : 1.0;
    return min(fa, fb);
}

float PSDepthMs(float4 pos : SV_Position, uint s : SV_SampleIndex) : SV_Depth {
    const int2 p = int2(pos.xy);
    float d = DepthAtMs(p, s);
    if (d >= 1.0) return d;
    if (dilate) {
        [unroll] for (int y = -1; y <= 1; ++y)
            [unroll] for (int x = -1; x <= 1; ++x) d = max(d, DepthAtMs(p + int2(x, y), s));
        if (d >= 1.0) return d;
    }
    float moved = d;
    if (slopeScale > 0) {
        const float slope = max(SlopeMs(p, s, d, int2(1, 0)), SlopeMs(p, s, d, int2(0, 1)));
        moved += slopeScale * (slope < 1.0 ? slope : 0.0);
    }
    return Farther(moved);
}

// In place of the game's PS that lays a texture over the pass's targets (its clouds, drawn at a lower resolution, over
// the sky): as the game's while slot 3 holds no kCompositeMagic. With it the texture is a target of this very pass and
// each view reads its own slice of the copy, whose corner holds the view's image.
cbuffer Composite : register(b3) {
    float4 viewUv[2];      // per view: the image's size in the copy's UV, the largest UV
    uint compositeMagic;
    uint viewSlice;        // view 1's slice
    uint2 pad2;
    float4 invTarget;      // 1 / the bound target's image size: view 0, view 1
};
cbuffer Common2 : register(b12) {
    float4 screenSpaceDimensions : packoffset(c24);
    float4 viewportPixelDimensions : packoffset(c29);
};
Texture2D overlay : register(t0);
Texture2DArray overlayCopy : register(t21);
SamplerState overlaySampler : register(s0);

float4 PSComposite(float4 pos : SV_Position, float2 uv : TEXCOORD0, uint view : SV_RenderTargetArrayIndex) : SV_Target {
    [branch] if (compositeMagic == 0x434D5651) {  // "QVMC"
        const uint v = view ? 1 : 0;
        const float2 at = pos.xy * (v ? invTarget.zw : invTarget.xy);
        return overlayCopy.SampleLevel(overlaySampler, float3(min(at * viewUv[v].xy, viewUv[v].zw), v ? viewSlice : 0), 0);
    }
    return overlay.Sample(overlaySampler, min(uv, screenSpaceDimensions.xy - 1.0 / viewportPixelDimensions.xy));
}

// The same with the four views (four_views.h) in one draw: each reads its own slice of the copy. The view number comes from
// the vertex shader (dxbc::ViewFromVertexShader).
cbuffer CompositeFour : register(b3) {
    float4 fourUv[4];      // per view: the image's size in the copy's UV, the largest UV
    float4 fourTarget[4];  // per view: 1 / the bound target's image size, the slice
};
float4 PSCompositeFour(float4 pos : SV_Position, float2 uv : TEXCOORD0, uint view : SV_RenderTargetArrayIndex) : SV_Target {
    const uint v = view & 3;
    const float2 at = pos.xy * fourTarget[v].xy;
    return overlayCopy.SampleLevel(overlaySampler, float3(min(at * fourUv[v].xy, fourUv[v].zw), fourTarget[v].z), 0);
}
