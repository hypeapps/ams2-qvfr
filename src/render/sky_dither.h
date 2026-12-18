// The dither of the game's sky, made weaker.
//
// The sky dome's pixel shader adds a pattern of the render pixel to the colour, +-20% of its luminance, against banding.
// At the display's density the eye averages it. A view rendered at a lower density and enlarged (DLSS or FSR with
// upscaling, a small outer view) enlarges the pattern with the image: a grid over the sky, which temporal upscaling
// keeps, as it stands still. +-3% still hides the steps of the HDR target's format (R11G11B10: up to 3% in blue).
//
// The shader is recognised by the pattern's constants in its bytecode; one literal sets the strength. A shader with the
// pattern but without that literal (another game build) stays as it is, with a log line.
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace qvfr::skydither {

// From the CreatePixelShader hook (any thread), before the other shader patches: true = `out` holds the shader to create
// in place of `code`.
bool Soften(const void* code, size_t len, std::vector<uint8_t>& out);
unsigned Softened();  // shaders softened so far

}  // namespace qvfr::skydither
