// A short message straight ahead in the headset (the test hotkey's scenario): a title and a text on a dark rounded
// card, shown for kShowMs and faded out over kFadeMs, through the backend's IVROverlay relative to the headset
// (toast_vr.cpp). Independent of the game's eye textures.
#pragma once
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace qvfr::toast {

inline constexpr uint32_t kMaxWidth = 960, kMaxHeight = 320;  // a taller text is cut at the bottom
inline constexpr double kShowMs = 1000, kFadeMs = 250;
inline constexpr float kDistanceM = 0.9f, kUpM = 0.05f;  // ahead of and above the eyes
inline constexpr float kMaxWidthM = 0.45f;                 // a kMaxWidth picture's width; narrower ones in proportion

// RGBA8 straight alpha, width x height within kMaxWidth x kMaxHeight; empty when GDI failed. Any one thread at a time.
std::vector<uint32_t> Render(const std::wstring& title, const std::wstring& text, uint32_t& width, uint32_t& height);

// Any thread: the message replaces the one shown and starts its time again.
void Show(const std::wstring& title, const std::wstring& text);

struct Message {
    std::wstring title, text;
    uint64_t serial = 0;
};
std::shared_ptr<const Message> Latest();  // null before the first Show

// IVROverlay way (toast_vr.cpp): every Submit of the right eye, and VR_Shutdown (before gpu::Release).
void OnSubmitVr();
void ShutdownVr();

}  // namespace qvfr::toast
