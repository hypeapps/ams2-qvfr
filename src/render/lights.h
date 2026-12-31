// Cockpit headlight bleed fix ([debug] cockpit_light_fix, live).
// Patches unshadowed deferred-light pixel shaders to fade out diffuse and specular
// inside the cockpit (view-space depth 1.5..2.1 m), stopping rear headlights from shining
// through the seat/bulkhead while keeping overhead track lamps via world-space light height.
// Zero overhead when off: draw hooks check a single inline relaxed atomic.
#pragma once
#include <d3d11.h>
#include <atomic>
#include <cstddef>
namespace qvfr::lights {
extern std::atomic<bool> g_active;
__forceinline bool Active() noexcept { return g_active.load(std::memory_order_relaxed); }
// Any thread, from sun_fx's CreatePixelShader detour: notes unshadowed deferred-light pixel shaders.
void OnPixelShaderMade(ID3D11PixelShader* ps, const void* code, size_t len);
// Render thread, frame start: refreshes enabled state from live config.
void OnFrameStart();
// Render thread, around CPhase2Render (all 4 views, including EarlyFocus/EarlyRight).
bool Enabled();
void BeginPhase2();
void EndPhase2();
// Render thread, before/after a draw while Active() is true.
void BeforeDraw(ID3D11DeviceContext* c);
void AfterDraw(ID3D11DeviceContext* c);
void Shutdown();
}  // namespace qvfr::lights
