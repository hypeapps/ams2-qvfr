// Outer L's passes with the four views of mvr_eyes.h (four_views.h): the right eye's constants from the left eye's, on the
// GPU, so nothing waits for a read-back. The matrices are row_major with row vectors, view space z forward.

cbuffer Game : register(b0) { float4 g[64]; };  // the left eye's window as the game binds it
cbuffer Frame : register(b1) {
    float4 e[3];     // view_L^-1 * view_R: the rotation's rows, .w = the offset's x, y, z
    float4 projL;    // m00, m11, m20, m21 of the engine's projection of the left eye, without the jitter
    float4 projR;
    uint4 sun;       // CSSun: the first component of sunScreenPos (index of a float), the number of rows
    float4 vsRows[62];  // the rows that do not depend on the camera; the camera's are written here
    float4 psRows[37];
};
RWByteAddressBuffer vsOut : register(u0);
RWByteAddressBuffer psOut : register(u1);

// COMMON_BUFFER2 by register.
static const uint kView = 0, kViewI = 4, kProj = 8, kScreen = 24, kViewport = 29, kCameraPos = 46;
// The rows of the vertex and the pixel shader's buffer (MvrVsPatchOptions, mvr_ps_patch.h with eyes).
static const uint kVsCamera = 17, kPsCamera = 16;

void Put(uint row, float4 v) {
    vsOut.Store4((kVsCamera + row) * 16, asuint(v));
    psOut.Store4((kPsCamera + row) * 16, asuint(v));
}

[numthreads(1, 1, 1)]
void CSRows() {
    uint i;
    for (i = 0; i < 62; ++i) vsOut.Store4(i * 16, asuint(vsRows[i]));
    for (i = 0; i < 37; ++i) psOut.Store4(i * 16, asuint(psRows[i]));
    // View 1 has the screen of the left eye.
    psOut.Store4(6 * 16, asuint(g[kViewport]));
    psOut.Store4(7 * 16, asuint(g[kScreen]));

    const float3x3 rot = float3x3(e[0].xyz, e[1].xyz, e[2].xyz);
    const float3 off = float3(e[0].w, e[1].w, e[2].w);
    precise float4x4 view, viewI, proj, projI, viewProj, viewProjI;
    for (i = 0; i < 4; ++i) view[i] = float4(mul(g[kView + i].xyz, rot), g[kView + i].w);
    view[3].xyz += off;
    // viewI_R = E^-1 * viewI_L
    const float3x3 rotI = transpose(rot);
    const float3x3 camL = float3x3(g[kViewI].xyz, g[kViewI + 1].xyz, g[kViewI + 2].xyz);
    for (i = 0; i < 3; ++i) viewI[i] = float4(mul(rotI[i], camL), g[kViewI + i].w);
    const float3 move = mul(mul(-off, rotI), camL);
    viewI[3] = float4(g[kViewI + 3].xyz + move, g[kViewI + 3].w);
    // The projection keeps the left eye's jitter and depth.
    for (i = 0; i < 4; ++i) proj[i] = g[kProj + i];
    proj[0].x *= projR.x / projL.x;
    proj[1].y *= projR.y / projL.y;
    proj[2].x = projR.z + (proj[2].x - projL.z);
    proj[2].y = projR.w + (proj[2].y - projL.w);
    viewProj = mul(view, proj);
    const float a = proj[0].x, b = proj[1].y, c = proj[2].x, d = proj[2].y, z = proj[2].z, f = proj[2].w, h = proj[3].z;
    projI = float4x4(1 / a, 0, 0, 0,
                     0, 1 / b, 0, 0,
                     0, 0, 0, 1 / h,
                     -c / (a * f), -d / (b * f), 1 / f, -z / (h * f));
    viewProjI = mul(projI, viewI);
    for (i = 0; i < 4; ++i) {
        Put(i, view[i]);
        Put(4 + i, viewI[i]);
        Put(8 + i, proj[i]);
        Put(12 + i, viewProj[i]);
        Put(16 + i, viewProjI[i]);
    }
    Put(20, float4(g[kCameraPos].xyz + move, g[kCameraPos].w));
}

// The sun's place on the screen (sunScreenPos.xy in UV) in the right eye: a direction, so the eyes' distance does not count.
[numthreads(1, 1, 1)]
void CSSun() {
    for (uint i = 0; i < sun.y; ++i) vsOut.Store4(i * 16, asuint(g[i]));
    const float2 uv = float2(g[sun.x / 4][sun.x % 4], g[(sun.x + 1) / 4][(sun.x + 1) % 4]);
    const float2 ndc = float2(2 * uv.x - 1, 1 - 2 * uv.y);
    const float3x3 rot = float3x3(e[0].xyz, e[1].xyz, e[2].xyz);
    const float3 dir = mul(float3((ndc - projL.zw) / projL.xy, 1), rot);
    if (abs(dir.z) < 1e-4) return;
    const float2 r = projR.xy * dir.xy / dir.z + projR.zw;
    vsOut.Store2(sun.x * 4, asuint(float2((r.x + 1) / 2, (1 - r.y) / 2)));
}
