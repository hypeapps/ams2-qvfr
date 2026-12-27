// One switch in front of the diagnosis modules that look at single draws of a probed frame (sr_probe.h, eye_consts.h):
// the draw hooks read it once per draw and call nothing while no frame is probed.
#pragma once

#include <d3d11.h>

#include <atomic>
#include <cstdint>

namespace qvfr::drawprobe {

enum : uint32_t { SrProbe = 1, EyeConsts = 2 };
inline std::atomic<uint32_t> g_armed{0};  // the modules with a probed frame

inline void Set(uint32_t module, bool on) {
    if (on)
        g_armed.fetch_or(module, std::memory_order_relaxed);
    else
        g_armed.fetch_and(~module, std::memory_order_relaxed);
}
inline bool Armed() { return g_armed.load(std::memory_order_relaxed) != 0; }

// Before a draw of the context `c` while Armed. `caller`: the engine's return address, `draw`: the method's name,
// `count`, `start`: its first two numbers (the vertex or index count, the instances or the first index). `first`,
// `base`: the first index and the base vertex of an indexed draw.
void OnDraw(ID3D11DeviceContext* c, void* caller, const char* draw, UINT count, UINT start, UINT first = 0, INT base = 0);

}  // namespace qvfr::drawprobe
