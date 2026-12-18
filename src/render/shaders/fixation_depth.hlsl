// The scene depth along one direction for an entry's convergence (fixation_depth.h): a 5 x 5 texture of reversed depth
// with an infinite far plane (near / distance, 0 for the sky), read from the game's linear depth (distance / far, 0 at
// the camera to 1 at the far plane, the sky >= 0.99999) round one texel of a view.

cbuffer FixParams : register(b0) {
    int2 fCenter;    // the texel read by the middle of the output, in the depth texture
    int2 fMin;       // the view's rectangle in the depth texture: first texel ...
    int2 fMax;       // ... and last texel
    int fHalfStep;   // texels between neighbouring outputs
    uint fSlice;
    float fFarM;     // metres at a linear depth of 1
    float fNearM;    // the output's near plane in metres
    float2 fPad;
};

Texture2DArray<float> linearDepth : register(t0);
RWTexture2D<float> fixOut : register(u0);

[numthreads(5, 5, 1)]
void CSFixation(uint3 id : SV_DispatchThreadID) {
    const int2 p = clamp(fCenter + (int2(id.xy) - 2) * fHalfStep, fMin, fMax);
    const float lin = linearDepth.Load(int4(p, fSlice, 0));
    fixOut[id.xy] = lin > 0 && lin < 0.99999 ? saturate(fNearM / (lin * fFarM)) : 0.0;
}
