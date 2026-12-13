// Developers: consecutive frames of the game as frame generation sees them ([debug] framegen_capture_key), in one file
// that qvfr_proxy_smoke --framegen-replay draws again outside the game: the left eye's composed image around the focus
// area, the vectors and depth of its views, the poses, and the generated frame after one of them. With the next frame at
// hand the replay tells how far a generated frame is from what the game drew.
//
// Only D3D11 and the standard library. Render thread only. Nothing is made until Start.
#pragma once

#include <d3d11.h>

#include <cstdint>
#include <filesystem>

#include "framegen_warp.h"

namespace qvfr::fgcapture {

constexpr int kFrames = 6;
constexpr char kMagic[8] = {'Q', 'V', 'F', 'R', 'F', 'G', 'C', '1'};

// The file: kMagic, uint32 frames, uint32 sizeof(Header), then per frame the header and its images without padding:
// the eye's crop (4 bytes a pixel), the generated one when `inserted`, then motion and depth (4 bytes a texel each) of
// the outer view and, when `hasFocus`, of the focus view.
struct ViewHeader {
    uint32_t w = 0, h = 0;
    float depthTerms[2] = {}, jitter[2] = {}, tan[4] = {}, prevTan[4] = {};
    uint32_t headInVectors = 0;
};
struct Header {
    uint32_t w = 0, h = 0;                  // the eye
    uint32_t x = 0, y = 0, cw = 0, ch = 0;  // the crop in it
    uint32_t format = 0;                    // DXGI_FORMAT of the eye's views
    uint32_t hasFocus = 0, inserted = 0;
    float tan[4] = {}, feather = 0, fraction = 0;
    fgwarp::Pose pose, before;
    int64_t time = 0, beforeTime = 0;
    ViewHeader outer, focus;
};

bool Start(const std::filesystem::path& file);  // false: one is still running
bool Active();
// After the left eye of a generated frame was drawn into `target`. Copies only while a capture collects its frames.
void Take(ID3D11DeviceContext* c, const fgwarp::EyeSource& s, ID3D11Texture2D* target, DXGI_FORMAT format, float fraction);
// Every generated frame after Take: writes one image of a full capture. True once the file is complete (or failed).
bool Step(ID3D11DeviceContext* c, bool& ok);
void Cancel();  // the session's end, device change

}  // namespace qvfr::fgcapture
