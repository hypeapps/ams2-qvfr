// The scene depth along one direction, for an entry whose runtime converges the focus boxes (Sim-QVFR's fixation
// reader wants a depth of the form a + b / distance, typeless, one layer). The game's linear depth (distance / far, a
// G-buffer target the engine shares between the views) does not have that form, so a compute pass reads it round one
// texel into a 5 x 5 texture of reversed depth with an infinite far plane: near / distance, 0 for the sky (a = 0, b =
// near). Output texel (i, j) reads the depth at center + (i - 2, j - 2) x halfStep, clamped to the view.
//
// Only D3D11 and the standard library. Render thread (the device's immediate context); Release from any thread.
#pragma once

#include <d3d11.h>

#include <cstdint>

namespace qvfr::fixdepth {

constexpr int kSize = 5;
constexpr float kNearM = 0.015f;  // the output's near plane in metres (the depth term b)

struct Request {
    ID3D11Texture2D* linear = nullptr;  // R32_FLOAT or R32_TYPELESS, single sample, a 2D texture or an array
    uint32_t slice = 0;
    uint32_t viewX = 0, viewY = 0, viewW = 0, viewH = 0;  // the view's rectangle in it
    int32_t px = 0, py = 0;                               // the texel at the output's centre
    int32_t halfStep = 1;
    float farM = 0;
};

// The pass; leaves the compute state as it was. The texture is this module's (R32_TYPELESS, shader resource and
// unordered access), valid until the next Make or Release. Null: not made (`why`, a static string).
ID3D11Texture2D* Make(ID3D11DeviceContext* c, const Request& r, const char** why = nullptr);
// Device change, session end, shutdown.
void Release();

}  // namespace qvfr::fixdepth
