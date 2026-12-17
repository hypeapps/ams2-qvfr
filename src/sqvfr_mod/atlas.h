// The atlas the core composes from: one texture with the frame's four views (views.h's layout), on the game's device.
// Render thread (xrEndFrame).
#pragma once

#include <d3d11.h>

#include <cstdint>

#include "quad.h"

namespace sqvfr_mod {

class Atlas {
public:
    // Copies this frame's views into the atlas (made again when their sizes, format or the device change) and writes
    // their places into `uv`. With the focus views in it, each eye goes to the render library's image check (focus
    // against its window in outer; it measures once a second per eye). Null when it can't (`why`, logged by the caller).
    ID3D11Texture2D* Build(ID3D11DeviceContext* ctx, const qvfr::quad::Views4& v, float uv[4][4], const char** why);
    void Release();
    // Atlases built since the last call.
    uint64_t TakeFrames();

private:
    ID3D11Texture2D* tex_ = nullptr;
    ID3D11ShaderResourceView* srv_ = nullptr;  // for the image check; null when it could not be made
    D3D11_TEXTURE2D_DESC desc_{};
    uint32_t gen_ = 0;
    uint64_t frames_ = 0;
};

// The typed format the core reads a source of `format` as (an 8-bit typeless one as sRGB, as the game's eyes are).
DXGI_FORMAT ViewFormat(DXGI_FORMAT format);

}  // namespace sqvfr_mod
