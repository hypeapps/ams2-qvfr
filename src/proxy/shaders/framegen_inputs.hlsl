// Frame generation inputs (framegen_inputs.h): a view's motion vectors and depth from the engine's.
// The engine's textures come through one-slice array views: they may be a slice of an array.

cbuffer Params : register(b0) {
    uint2 size;    // the view's render in pixels
    float nearM;   // metres at which outDepth is 1
    float farM;    // metres at an engine depth of 1; 0: cameraParams.y
};
cbuffer Camera : register(b1) {
    float4 cameraParams;  // the engine's: y its far plane in metres
};

Texture2DArray<float2> engineMotion : register(t0);  // uv now - uv before, y down
Texture2DArray<float> engineDepth : register(t1);    // distance / far
RWTexture2D<float2> outMotion : register(u0);
RWTexture2D<float> outDepth : register(u1);

// By the bits: the compiler may drop isfinite.
bool Finite(float v) { return (asuint(v) & 0x7f800000u) != 0x7f800000u; }

[numthreads(8, 8, 1)]
void CSInputs(uint3 id : SV_DispatchThreadID) {
    if (id.x >= size.x || id.y >= size.y) return;
    const float2 m = engineMotion.Load(int4(id.xy, 0, 0));
    outMotion[id.xy] = Finite(m.x) && Finite(m.y) ? -m * float2(size) : float2(0, 0);
    const float z = engineDepth.Load(int4(id.xy, 0, 0));
    outDepth[id.xy] = z > 0 ? saturate(nearM / (z * (farM > 0 ? farM : cameraParams.y))) : 1.0;
}
