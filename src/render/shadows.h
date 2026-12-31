// Shadow anti-flicker ([debug] shadow_filter, live).
// Smooths mainLight.fx 3x3 PCF radii (cShadowTransitions) across all four CSM cascades.
// Zero overhead when off: draw hooks check a single inline relaxed atomic.
#pragma once
#include <d3d11.h>
#include <atomic>
#include <cstddef>
namespace qvfr::shadows {
extern std::atomic<bool> g_active;
__forceinline bool Active() noexcept { return g_active.load(std::memory_order_relaxed); }
// Any thread, from sun_fx's CreatePixelShader detour: notes mainLight.fx shadow-resolve pixel shaders.
void OnPixelShaderMade(ID3D11PixelShader* ps, const void* code, size_t len);
// Render thread, frame start: refreshes active state from live config.
void OnFrameStart();
// Render thread, around CPhase2Render (all 4 views, including EarlyFocus/EarlyRight).
bool Enabled();
void BeginPhase2();
void EndPhase2();
// Render thread, before/after a draw while Active() is true.
void BeforeDraw(ID3D11DeviceContext* c);
void AfterDraw(ID3D11DeviceContext* c);
void Shutdown();
}  // namespace qvfr::shadows
