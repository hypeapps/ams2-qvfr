// The displays' second draw (display_redraw.h).

// The coverage of the draw: 1 where it covers a pixel.
float PSCover() : SV_Target { return 1.0; }

// The scene's target as it was before the first blended display, enlarged to DLSS's output size without the jitter: what
// that display blends with. Only where no display was drawn yet.
cbuffer FillParams : register(b0) {
    float2 toRender;  // render size / output size
    float2 shift;     // the jitter: the scene point of render position p lies at p + shift
    uint2 renderSize;
    uint2 outSize;
    uint outSlice;
    uint3 pad;
};
Texture2D<float4> scene : register(t0);
Texture2DArray<float> covered : register(t1);
RWTexture2DArray<float4> fill : register(u0);

float4 At(int2 p) { return scene.Load(int3(clamp(p, int2(0, 0), int2(renderSize) - 1), 0)); }

[numthreads(8, 8, 1)]
void CSFill(uint3 id : SV_DispatchThreadID) {
    if (id.x >= outSize.x || id.y >= outSize.y || covered.Load(int4(id.xy, 0, 0)) > 0.0) return;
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
Texture2DArray<float> sceneDepth : register(t0);
Buffer<float4> depthParams : register(t1);  // toRender, shift; the render size - 1

float4 VSFull(uint id : SV_VertexID) : SV_Position {
    return float4(id == 1 ? 3.0 : -1.0, id == 2 ? -3.0 : 1.0, 0.0, 1.0);
}

float PSDepth(float4 pos : SV_Position) : SV_Depth {
    const float4 a = depthParams.Load(0);
    const int2 last = int2(depthParams.Load(1).xy);
    const int2 b = int2(floor(pos.xy * a.xy + a.zw - 0.5));
    const int2 p = clamp(b, int2(0, 0), last), q = clamp(b + 1, int2(0, 0), last);
    const float d = max(max(sceneDepth.Load(int4(p, 0, 0)), sceneDepth.Load(int4(q.x, p.y, 0, 0))),
                        max(sceneDepth.Load(int4(p.x, q.y, 0, 0)), sceneDepth.Load(int4(q, 0, 0))));
    return min(d + kSlack, 1.0);
}
