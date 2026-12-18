// Composition of the quad views (M4.4, M7): per eye, outer (the full FOV) is scaled bilinearly to the 1:1 grid and the
// focus view is placed into its window with a soft edge (shaders/compose.hlsl): pixel for pixel when the focus texture
// has the window's size, bilinearly otherwise. The result is a grid-size texture per eye that goes to SteamVR instead
// of the game texture.
// Draws on the game's immediate context at Submit; the pipeline state it touches is saved and restored.
// Not thread safe: the caller serializes all calls (quad mode calls Draw under its lock on the render thread,
// as its quad::Composer).
#pragma once

#include <d3d11.h>

#include <cstdint>

#include "quad.h"

namespace qvfr::compose {

using Layout = quad::EyeLayout;  // the render library's layout of an eye (quad.h)

// Composes one eye (0 = left, 1 = right) from outer and focus (2D textures of the layout's sizes, one sample, the same
// format) into that eye's output texture. Returns the output (owned by this module, valid until Release) or null;
// the reason is logged once per kind of failure.
ID3D11Texture2D* Draw(ID3D11DeviceContext* ctx, int eye, ID3D11Texture2D* outer, ID3D11Texture2D* focus,
                      const Layout& l);
// The eye's composed image and its layout, once per Draw: false when nothing was drawn for the eye since the last call.
// The image stays as it is until the eye's next Draw (the game's next Submit).
struct Composed {
    ID3D11Texture2D* image = nullptr;  // not referenced for the caller
    Layout layout;
};
bool TakeLast(int eye, Composed& out);
// The format views of a texture of this format read and draw in: _SRGB for the 8-bit typeless ones, so the compositor's
// sRGB reading and our filtering agree.
DXGI_FORMAT ViewFormat(DXGI_FORMAT f);
void Release();  // all D3D11 objects (VR_Shutdown, device change)

}  // namespace qvfr::compose
