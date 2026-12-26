// The displays' second draw (display_redraw.h).

// The coverage of the draw: 1 where it covers a pixel.
float PSCover() : SV_Target { return 1.0; }

// The scene's target as it was before the first display, enlarged to DLSS's output size without the jitter: what a blended
// display draw blends with.
cbuffer FillParams : register(b0) {
    float2 toRender;  // render size / output size
    float2 shift;     // the jitter: the scene point of render position p lies at p + shift
    uint2 renderSize;
    uint2 outSize;
    uint outSlice;
    uint3 pad;
};
Texture2D<float4> scene : register(t0);
RWTexture2DArray<float4> fill : register(u0);

float4 At(int2 p) { return scene.Load(int3(clamp(p, int2(0, 0), int2(renderSize) - 1), 0)); }

[numthreads(8, 8, 1)]
void CSFill(uint3 id : SV_DispatchThreadID) {
    if (id.x >= outSize.x || id.y >= outSize.y) return;
    const float2 p = (float2(id.xy) + 0.5) * toRender + shift - 0.5;
    const int2 b = int2(floor(p));
    const float2 f = p - float2(b);
    fill[uint3(id.xy, outSlice)] =
        lerp(lerp(At(b), At(b + int2(1, 0)), f.x), lerp(At(b + int2(0, 1)), At(b + int2(1, 1)), f.x), f.y);
}

// The scene's depth at that moment at DLSS's output size, for the depth test of the second draw. The farthest of the four
// texels around the point: a display that is itself in that depth passes on its whole face, what stands in front of it
// cuts it within a render pixel. `kSlack` covers the rounding of a 24 bit depth.
static const float kSlack = 4e-6;
Texture2D<float> sceneDepth : register(t0);
RWTexture2D<float> depthOut : register(u0);

float DepthAt(int2 p) { return sceneDepth.Load(int3(clamp(p, int2(0, 0), int2(renderSize) - 1), 0)); }

[numthreads(8, 8, 1)]
void CSDepth(uint3 id : SV_DispatchThreadID) {
    if (id.x >= outSize.x || id.y >= outSize.y) return;
    const int2 b = int2(floor((float2(id.xy) + 0.5) * toRender + shift - 0.5));
    const float far = max(max(DepthAt(b), DepthAt(b + int2(1, 0))), max(DepthAt(b + int2(0, 1)), DepthAt(b + int2(1, 1))));
    depthOut[id.xy] = min(far + kSlack, 1.0);
}
