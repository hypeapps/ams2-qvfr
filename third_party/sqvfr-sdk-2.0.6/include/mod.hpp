// SPDX-License-Identifier: MIT. Part of the Sim-QVFR mod SDK (its LICENSE); the rest of Sim-QVFR is PolyForm
// Noncommercial 1.0.0. Copyright (c) 2026 Williem3.
// The C++ side of a game mod (mod_api.h, ABI 1, frozen), header-only: derive from sqvfr::Mod, override what the game does, and
// export the table sqvfr::mod_table builds. Each method's meaning, default and thread is at its entry in mod_api.h's
// SqvfrMod: a query answers kDefault (the core decides), everything else does nothing. Nothing here crosses the DLL boundary but the
// C table, so a mod may use any compiler and runtime library.
//
//   class MyGame final : public sqvfr::Mod { ... };
//   extern "C" __declspec(dllexport) const SqvfrMod* sqvfr_mod_entry(const SqvfrHost* host) {
//       if (!host || host->abi != SQVFR_ABI_VERSION) return nullptr;
//       static MyGame game(host);
//       static const SqvfrMod table = sqvfr::mod_table(game, "mygame");
//       return &table;
//   }
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

#include "mod_api.h"

namespace sqvfr {

// ---- Sized structs (mod_api.h): every struct passed by pointer starts with its own size ----

// A struct of this build: zeroed, its size set.
template <class T> T sized() {
    T v = {};
    v.size = sizeof(T);
    return v;
}
// What the other side passed in, as this build's struct: the fields its `size` covers, the rest zero.
template <class T> T read_sized(const T* in) {
    T v = sized<T>();
    if (in && in->size >= sizeof(uint32_t)) {
        std::memcpy(&v, in, in->size < sizeof(T) ? in->size : sizeof(T));
        v.size = sizeof(T);
    }
    return v;
}
// `v` into the other side's out struct `out`: as far as the `size` it set, which stays as it was.
template <class T> void write_sized(T* out, const T& v) {
    if (!out || out->size < sizeof(uint32_t))
        return;
    const uint32_t size = out->size;
    std::memcpy(out, &v, size < sizeof(T) ? size : sizeof(T));
    out->size = size;
}
// Element `i` of an array of a sized struct: the first element's `size` is the stride.
template <class T> const T* sized_at(const T* array, uint32_t i) {
    return reinterpret_cast<const T*>(reinterpret_cast<const char*>(array) + static_cast<std::size_t>(i) * array->size);
}
template <class T> T* sized_at(T* array, uint32_t i) {
    return reinterpret_cast<T*>(reinterpret_cast<char*>(array) + static_cast<std::size_t>(i) * array->size);
}

// The mod's own setting `key` (settings.json, set on the launcher's Game tab), as text: false when it isn't set (use
// your default) or the core is older than this service.
inline bool setting(const SqvfrHost* host, const char* key, std::string& value) {
    if (!host || host->size < offsetof(SqvfrHost, mod_setting) + sizeof(host->mod_setting) || !host->mod_setting)
        return false;
    char buffer[128] = {};
    if (host->mod_setting(host, key, buffer, sizeof(buffer)) < 0)
        return false;
    value = buffer;
    return true;
}
// Sim-QVFR's frame generation wants motion vectors this launch (SqvfrHost::framegen_wanted): false with a core older
// than the service.
inline bool framegen_wanted(const SqvfrHost* host) {
    if (!host || host->size < offsetof(SqvfrHost, framegen_wanted) + sizeof(host->framegen_wanted) || !host->framegen_wanted)
        return false;
    return host->framegen_wanted() != 0;
}
// A "toggle" setting: on or off, `def` when it isn't set.
inline bool setting_on(const SqvfrHost* host, const char* key, bool def) {
    std::string v;
    return setting(host, key, v) && (v == "1" || v == "0") ? v == "1" : def;
}
// A "choice" setting: the chosen option's value, `def` when it isn't set.
inline std::string setting_choice(const SqvfrHost* host, const char* key, const char* def) {
    std::string v;
    return setting(host, key, v) ? v : std::string(def);
}
// A "slider" setting: its number (the launcher keeps it on the slider's step and range), `def` when it isn't set or
// isn't a number.
inline double setting_float(const SqvfrHost* host, const char* key, double def) {
    std::string v;
    if (!setting(host, key, v) || v.empty())
        return def;
    char* end = nullptr;
    const double n = std::strtod(v.c_str(), &end);
    return end && *end == '\0' && n == n ? n : def;
}
// A "number" setting (or a slider's) as a whole number: an "integer" number's value, a fractional one rounded; `def`
// when it isn't set or isn't a number. A "preset" isn't stored: read the settings it sets.
inline long long setting_int(const SqvfrHost* host, const char* key, long long def) {
    const double n = setting_float(host, key, static_cast<double>(def));
    if (!(n > -9.2e18 && n < 9.2e18))
        return def;
    return static_cast<long long>(n < 0 ? n - 0.5 : n + 0.5);
}

// Where view `view` (0, 1 the outer views; 2, 3 the focus views) sits in a game target of that size, as the core's
// compositor reads it (SqvfrHost::view_rect): false before qvfr_start, for a view outside 0-3, or from a core without
// the service.
inline bool view_rect(const SqvfrHost* host, int32_t view, uint32_t targetWidth, uint32_t targetHeight,
                      SqvfrRect& out) {
    out = sized<SqvfrRect>();
    if (!host || host->size < offsetof(SqvfrHost, view_rect) + sizeof(host->view_rect) || !host->view_rect)
        return false;
    return host->view_rect(host, view, targetWidth, targetHeight, &out) != 0;
}

// Where view `view` sits inside its own eye's image, for separate views with room beside each eye
// (SqvfrHost::view_rect_in_image): false before qvfr_start, for another layout, or from a core without the entry.
inline bool view_rect_in_image(const SqvfrHost* host, int32_t view, uint32_t imageWidth, uint32_t imageHeight,
                               SqvfrRect& out) {
    out = sized<SqvfrRect>();
    if (!host || host->size < offsetof(SqvfrHost, view_rect_in_image) + sizeof(host->view_rect_in_image) ||
        !host->view_rect_in_image)
        return false;
    return host->view_rect_in_image(host, view, imageWidth, imageHeight, &out) != 0;
}

// Two regions of the game's textures compared, the result a line in the session log a few frames later
// (SqvfrHost::compare_regions): false when not queued, or from a core without the entry. `textureA` null: only the
// reads that came back are logged (once a frame while compares wait).
inline bool compare_regions(const SqvfrHost* host, void* context, void* textureA, const int32_t (&rectA)[4],
                            void* textureB, const int32_t (&rectB)[4], const char* tag) {
    if (!host || host->size < offsetof(SqvfrHost, compare_regions) + sizeof(host->compare_regions) ||
        !host->compare_regions)
        return false;
    return host->compare_regions(context, textureA, rectA, textureB, rectB, tag) > 0;
}
inline int32_t compare_regions_poll(const SqvfrHost* host, void* context) {
    if (!host || host->size < offsetof(SqvfrHost, compare_regions) + sizeof(host->compare_regions) ||
        !host->compare_regions)
        return 0;
    return host->compare_regions(context, nullptr, nullptr, nullptr, nullptr, nullptr);
}
// The oldest compare result for `tag` that came back (SqvfrHost::compare_result), taken: false when none, or from a core
// without the entry.
inline bool compare_result(const SqvfrHost* host, void* context, const char* tag, SqvfrCompareResult& out) {
    out = sized<SqvfrCompareResult>();
    if (!host || host->size < offsetof(SqvfrHost, compare_result) + sizeof(host->compare_result) || !host->compare_result)
        return false;
    return host->compare_result(context, tag, &out) > 0;
}
// A region of a game texture saved as a PNG in the captures folder (SqvfrHost::save_region): a developer's diagnostic,
// never on by default. False when not queued, or from a core without the entry.
inline bool save_region(const SqvfrHost* host, void* context, void* texture, const int32_t (&rect)[4], const char* tag) {
    if (!host || host->size < offsetof(SqvfrHost, save_region) + sizeof(host->save_region) || !host->save_region)
        return false;
    return host->save_region(context, texture, rect, tag) > 0;
}

// Texture widening (SqvfrHost::texture_widen): the game's textures matching `rule` made wider at their creation from
// now on (null clears). False when refused (the log says why), or from a core without the entry.
inline bool texture_widen(const SqvfrHost* host, const SqvfrTextureWidenRule* rule) {
    if (!host || host->size < offsetof(SqvfrHost, texture_widen) + sizeof(host->texture_widen) || !host->texture_widen)
        return false;
    return host->texture_widen(rule) != 0;
}
// The D3D12 multi-view service's table (SqvfrHost::d3d12_multiview, appended 2026-12-20), or null from a core that
// doesn't offer it (its host table too short, or the entry null): the mod then keeps its own path.
inline const SqvfrD3D12MultiView* d3d12_multiview(const SqvfrHost* host) {
    if (!host || host->size < offsetof(SqvfrHost, d3d12_multiview) + sizeof(host->d3d12_multiview) ||
        !host->d3d12_multiview)
        return nullptr;
    const SqvfrD3D12MultiView* t = host->d3d12_multiview();
    return t && t->size >= offsetof(SqvfrD3D12MultiView, frame) + sizeof(t->frame) && t->early && t->session && t->frame
               ? t
               : nullptr;
}
// Whether a texture (any interface of it) was widened by the rule, its sizes in `out` (SqvfrHost::texture_widened).
// False: not widened, or a core without the entry.
inline bool texture_widened(const SqvfrHost* host, void* texture, SqvfrTextureWidened& out) {
    out = sized<SqvfrTextureWidened>();
    if (!host || host->size < offsetof(SqvfrHost, texture_widened) + sizeof(host->texture_widened) ||
        !host->texture_widened || !texture)
        return false;
    return host->texture_widened(texture, &out) != 0;
}

// The multi-view twins' remap slots (SqvfrHost::multi_view_shaders_slots; mod_multi_view.hpp), before
// multi_view_shaders_install. False when refused, or from a core without the entry (an older core: the vertex twins
// read slot 13, kMultiViewRemapSlot).
inline bool multi_view_shaders_slots(const SqvfrHost* host, uint32_t vertexRemapSlot, uint32_t pixelRemapSlot) {
    if (!host || host->size < offsetof(SqvfrHost, multi_view_shaders_slots) + sizeof(host->multi_view_shaders_slots) ||
        !host->multi_view_shaders_slots)
        return false;
    return host->multi_view_shaders_slots(vertexRemapSlot, pixelRemapSlot) != 0;
}

// "Sim-QVFR is off" (SqvfrHost::qvfr_off): your QVFR gave up for this launch and the game renders as without it (you do
// the pass-through; this shows the headset's notice once and logs `detail`). `reason` SQVFR_QVFR_OFF_GAME_BUILD (the
// game updated: a build you don't know) or SQVFR_QVFR_OFF_RENDERING (the build was fine, the frames aren't what you
// follow). True for the process's first report; false for a later one, or from a core without the service (an older
// core: nothing shown, nothing logged).
inline bool qvfr_off(const SqvfrHost* host, int32_t reason, const char* detail) {
    if (!host || host->size < offsetof(SqvfrHost, qvfr_off) + sizeof(host->qvfr_off) || !host->qvfr_off)
        return false;
    return host->qvfr_off(host, reason, detail) != 0;
}
// [experiment] qvfr_off_test (development cores only), to check your pass-through and its notice without a game update:
// qvfr_off_test(host, SQVFR_QVFR_OFF_TEST_START) at your start (true: refuse as on an unknown build), or
// qvfr_off_test(host, SQVFR_QVFR_OFF_TEST_RUNNING) once a frame (true from N seconds on: pass through from then). False
// in a release, or from a core without the service.
inline bool qvfr_off_test(const SqvfrHost* host, int32_t when) {
    if (!host || host->size < offsetof(SqvfrHost, qvfr_off_test) + sizeof(host->qvfr_off_test) || !host->qvfr_off_test)
        return false;
    return host->qvfr_off_test(when) != 0;
}

// The focus mask's mesh (SqvfrHost::focus_mask_mesh, appended 2026-12-12): whether this core offers it, and the
// triangles for a focus view of width x height (x, y per vertex, the focus view's clip space) into `out`, with the share
// of its texels they cover. `area`: qvfr_set_focus_mask's with qvfr_set_focus_visible's four values in its `visible`.
// Ask when an input changes and keep the mesh. 0 (`out` empty, the share 0): nothing to mask, or a core without the
// entry (go on unmasked).
inline bool focus_mask_mesh_offered(const SqvfrHost* host) {
    return host && host->size >= offsetof(SqvfrHost, focus_mask_mesh) + sizeof(host->focus_mask_mesh) &&
           host->focus_mask_mesh;
}
inline uint32_t focus_mask_mesh(const SqvfrHost* host, const SqvfrFocusArea& area, int32_t marginTexels, uint32_t width,
                                uint32_t height, std::vector<float>& out, double* shareSaved = nullptr) {
    out.clear();
    if (shareSaved)
        *shareSaved = 0;
    if (!focus_mask_mesh_offered(host))
        return 0;
    const int32_t n = host->focus_mask_mesh(host, &area, marginTexels, width, height, nullptr, 0, nullptr);
    if (n <= 0)
        return 0;
    out.resize(static_cast<std::size_t>(n) * 2);
    if (host->focus_mask_mesh(host, &area, marginTexels, width, height, out.data(), static_cast<uint32_t>(out.size()),
                              shareSaved) != n) {
        out.clear();
        if (shareSaved)
            *shareSaved = 0;
        return 0;
    }
    return static_cast<uint32_t>(n);
}

// The vector helper (SqvfrHost::vectors_make, appended 2026-12-12; the convention at SqvfrVectorsView): whether this
// core offers it, and one view's vectors made from its depth and cameras into `out`. False (`out` untouched): not made,
// the log says why, or a core without the entry (draw your own vectors, or report none).
inline bool vectors_offered(const SqvfrHost* host) {
    return host && host->size >= offsetof(SqvfrHost, vectors_make) + sizeof(host->vectors_make) && host->vectors_make;
}
inline bool vectors_make(const SqvfrHost* host, void* context, const SqvfrVectorsView& in, SqvfrVectorsOut& out) {
    if (!vectors_offered(host)) return false;
    SqvfrVectorsOut made = sized<SqvfrVectorsOut>();
    if (host->vectors_make(host, context, &in, &made) == 0) return false;
    out = made;
    return true;
}
// What vectors_make made, as frame generation's inputs for that view (SqvfrMod::framegen_view): motion, depth, sizes,
// depth terms, fresh, headRemoved, jitter, api 0. The rest of `fv` (reactive, glass) stays as it is. `fresh` false
// for a result kept from an earlier frame (the core then repeats the real frame).
inline void framegen_view_from(const SqvfrVectorsOut& v, SqvfrFramegenView& fv, bool fresh = true) {
    fv.motion = v.motion;
    fv.depth = v.depth;
    fv.width = v.width;
    fv.height = v.height;
    fv.viewWidth = v.viewWidth;
    fv.viewHeight = v.viewHeight;
    fv.depthTerms[0] = v.depthTerms[0];
    fv.depthTerms[1] = v.depthTerms[1];
    fv.fresh = v.fresh && fresh ? 1 : 0;
    fv.headRemoved = v.headRemoved;
    fv.jitter[0] = v.jitter[0];
    fv.jitter[1] = v.jitter[1];
    fv.api = 0;
}

// The upscaler service (SqvfrHost::upscale_*, appended 2026-12-16; the convention above SqvfrUpscaleStart): whether
// this core offers it, and one wrapper per entry. Each answers false ("not offered": draw without an upscaler, leave
// the out struct as it was) on a core without the entries.
inline bool upscale_offered(const SqvfrHost* host) {
    return host && host->size >= offsetof(SqvfrHost, upscale_stop) + sizeof(host->upscale_stop) &&
           host->upscale_start && host->upscale_state && host->upscale_jitter && host->upscale_evaluate &&
           host->upscale_stop;
}
inline bool upscale_start(const SqvfrHost* host, void* d3d11Device, const SqvfrUpscaleStart& start) {
    return upscale_offered(host) && host->upscale_start(host, d3d11Device, &start) != 0;
}
// `state.view` in; the rest out. (Only `view` is copied in: an input field appended to SqvfrUpscaleState later needs
// this wrapper updated to copy it too.)
inline bool upscale_state(const SqvfrHost* host, SqvfrUpscaleState& state) {
    if (!upscale_offered(host)) return false;
    SqvfrUpscaleState s = sized<SqvfrUpscaleState>();
    s.view = state.view;
    if (host->upscale_state(host, &s) == 0) return false;
    state = s;
    return true;
}
// `jitter.view` and the sizes in; the rest out. True: draw the view with jitter.jitter. False: draw it without jitter
// and still call upscale_evaluate: an evaluation done this frame is what turns the jitter on from the next.
inline bool upscale_jitter(const SqvfrHost* host, SqvfrUpscaleJitter& jitter) {
    if (!upscale_offered(host)) return false;
    SqvfrUpscaleJitter j = jitter;
    j.size = sizeof(SqvfrUpscaleJitter);
    const bool on = host->upscale_jitter(host, &j) != 0;
    jitter = j;
    return on;
}
inline bool upscale_evaluate(const SqvfrHost* host, void* context, const SqvfrUpscaleView& view) {
    return upscale_offered(host) && host->upscale_evaluate(host, context, &view) != 0;
}
inline void upscale_stop(const SqvfrHost* host, void* context) {
    if (upscale_offered(host)) host->upscale_stop(host, context);
}
// The size a side `output` texels long is drawn at for an upscale at `renderScale` (upscale_state): rounded, at least
// 1, at most `output`; the core's own rounding.
inline uint32_t upscale_render_size(uint32_t output, double renderScale) {
    if (!(renderScale > 0) || renderScale >= 1) return output;
    const double r = static_cast<double>(output) * renderScale + 0.5;
    const uint32_t n = static_cast<uint32_t>(r);
    return n < 1 ? 1u : n;
}

// Convergence (mod_api.h fixation_*): the core reads how far away the player looks from your game's scene depth; answer
// qvfr_fixation_m with metres(). On a core without the service every call does nothing and metres() is 0 (the boxes stay
// parallel).
//
//   sqvfr::Fixation fixation;
//   // the session's start:  fixation.start(host, device, "mygame fixation");
//   // each frame, on the render thread, once the scene depth is drawn, (tanX, tanY) qvfr_set_fixation_aim's and
//   // (px, py) the texel they fall on in the left eye:
//   //   fixation.request(depth, leftEyeRect, px, py, step, tanX, tanY, 0.0, nearPlaneMetres);
//   //   fixation.frame_end();
//   // qvfr_fixation_m():     return fixation.metres();
//   // the session's end:     fixation.stop();
class Fixation {
public:
    Fixation() = default;
    Fixation(const Fixation&) = delete;
    Fixation& operator=(const Fixation&) = delete;
    ~Fixation() { stop(); }
    bool start(const SqvfrHost* host, void* d3d11Device, const char* tag) {
        stop();
        if (!host || host->size < offsetof(SqvfrHost, fixation_metres) + sizeof(host->fixation_metres) ||
            !host->fixation_create)
            return false;
        host_ = host;
        handle_ = host->fixation_create(d3d11Device, tag);
        return handle_ != nullptr;
    }
    void stop() {
        if (handle_ && host_)
            host_->fixation_destroy(handle_);
        handle_ = nullptr;
    }
    // `rect`: the left eye's x, y, width, height in `depth`; (px, py) the texel to read in it (where qvfr_set_fixation_aim's
    // tangents fall; the focus box's centre without them); `step` the grid's spacing (about rect width / 150);
    // (tanX, tanY) that texel's tangents; depth = a + b / z (z in metres).
    bool request(void* depth, const int32_t (&rect)[4], int32_t px, int32_t py, int32_t step, double tanX, double tanY,
                 double a, double b) {
        return handle_ && host_->fixation_request(handle_, depth, rect, px, py, step, tanX, tanY, a, b) != 0;
    }
    void frame_end() {
        if (handle_)
            host_->fixation_frame_end(handle_);
    }
    double metres() const { return handle_ ? host_->fixation_metres(handle_) : 0.0; }

private:
    const SqvfrHost* host_ = nullptr;
    void* handle_ = nullptr;
};

class Mod {
public:
    // A query's "the core's default" (mod_api.h).
    static constexpr int32_t kDefault = -1;

    virtual ~Mod() = default;

    // kDefault here is 1 to the core: a mod without QVFR (yet) must answer 0, or its qvfr_start's default refuses and
    // the player sees the "Sim-QVFR is off" notice.
    virtual int32_t has_qvfr() { return kDefault; }
    virtual void views_offered(uint32_t, uint32_t) {}
    virtual int32_t own_qvfr(const wchar_t*) { return kDefault; }
    virtual int32_t qvfr_composable() { return kDefault; }
    virtual int32_t qvfr_compose_d3d11() { return kDefault; }
    virtual int32_t loads_cheeky() { return kDefault; }  // (unused since 2.0.1: the table's entry kept, never called)
    virtual int32_t qvfr_eye_columns() { return kDefault; }
    virtual int32_t qvfr_one_view_size() { return kDefault; }
    virtual int32_t qvfr_separate_views() { return kDefault; }
    virtual bool qvfr_eye_extent(uint32_t (&)[2], uint32_t (&)[2]) { return false; }
    virtual void* qvfr_views_atlas(void* const (&)[2], float (&)[4][4]) { return nullptr; }
    virtual int32_t attaches_action_sets() { return kDefault; }
    virtual uint32_t hang_watch_s() { return 0; }

    // QVFR. qvfr_start's default refuses: a mod without QVFR leaves the game as it is. The start's `layout` is never
    // null here (a zeroed layout when the core sent none). Every struct a method gets or fills is this build's.
    virtual bool qvfr_start(const SqvfrQvfrStart&) { return false; }
    virtual void qvfr_set_gaze(const float (&)[2][2], const int32_t (&)[2], bool) {}
    virtual void qvfr_set_live_layout(const SqvfrLayout&) {}
    virtual int32_t qvfr_live_resolution() { return kDefault; }
    virtual void qvfr_set_live(double, double, double, bool) {}
    virtual void qvfr_set_focus_mask(bool, const SqvfrFocusArea&, int32_t) {}
    virtual void qvfr_set_focus_visible(const float (&)[4]) {}
    virtual void qvfr_set_dlss(const SqvfrDlssSettings&) {}
    virtual bool qvfr_dlss_held() { return false; }
    virtual void qvfr_target_sizes(int32_t (&render)[2], int32_t (&output)[2]) {
        render[0] = render[1] = output[0] = output[1] = 0;
    }
    virtual bool qvfr_take_frame(SqvfrViews4Frame&) { return false; }
    virtual bool qvfr_latest_frame(SqvfrViews4Frame&) { return false; }
    virtual double qvfr_fixation_m() { return 0; }
    // The views as an array of this build's SqvfrView (at most 16).
    virtual void qvfr_note_views(const SqvfrView*, uint32_t) {}
    virtual void qvfr_jitter_views(SqvfrView*, uint32_t) {}
    virtual void visibility_mask_taken(uint32_t) {}
    virtual void qvfr_frame_end() {}
    virtual int32_t qvfr_multi_view() { return SQVFR_MULTI_VIEW_NONE; }

    // The game's own experiments and watches.
    virtual void early_start(const wchar_t*) {}
    virtual void instance_created(const wchar_t*, const wchar_t*) {}
    virtual void session_created(bool) {}
    virtual void d3d11_session(void*) {}
    virtual int32_t observes_d3d11() { return kDefault; }
    virtual int32_t wants_gaze() { return kDefault; }
    virtual int32_t shows_overlay() { return kDefault; }
    virtual void live_view(const SqvfrLiveView&) {}
    virtual void qvfr_set_look(double, double, bool, const float (&)[4]) {}
    virtual void session_running(bool) {}
    virtual void session_destroyed() {}
    virtual void frame_end() {}
    virtual void swapchain_acquired(uint64_t, uint32_t, void*) {}
    virtual void swapchain_releasing(uint64_t) {}
    virtual void swapchain_destroyed(uint64_t) {}
    // Null: the frame as it was.
    virtual const void* adjust_frame_end(const void*, void*) { return nullptr; }
    // A D3D12 game whose mod renders the focus views itself: its table (focus_images_table), for the process.
    virtual const SqvfrFocusImages* focus_images() { return nullptr; }
    // A further table by name and version (mod_api.h SqvfrMod::extension), which must outlive the mod; null: none.
    virtual const void* extension(const char*, uint32_t) { return nullptr; }

    // QVFR with the focus views in your own textures (appended to ABI 1: a mod overriding these sets
    // "minSimQvfr": "2.0.0"). Each with qvfr_separate_views; qvfr_offer_scale's layout is this build's.
    virtual int32_t qvfr_focus_own_targets() { return kDefault; }
    virtual double qvfr_offer_scale(const SqvfrLayout&) { return 1.0; }
    virtual int32_t qvfr_focus_dlss() { return kDefault; }
    // `rects`: x, y, width, height of each eye's region in its image. By default qvfr_views_atlas.
    virtual void* qvfr_views_atlas_rects(void* const (&eyes)[2], const int32_t (&)[2][4], float (&uv)[4][4]) {
        return qvfr_views_atlas(eyes, uv);
    }
    virtual int32_t defer_swapchain_destroy() { return kDefault; }

    // Sim-QVFR's frame generation (appended to ABI 1): what you deliver (nothing by default: frame
    // generation stays off in your game), view `view`'s inputs this frame (false: none), and the UI mask for the atlas.
    virtual SqvfrFramegenCaps framegen_caps() { return sized<SqvfrFramegenCaps>(); }
    virtual bool framegen_view(int32_t, SqvfrFramegenView&) { return false; }
    virtual void* qvfr_ui_mask() { return nullptr; }

    // Convergence's aim (appended to ABI 1): the left eye's tangents to read the scene depth along for
    // qvfr_fixation_m, with no convergence (`valid` false: none, read at the focus box's centre). Before qvfr_set_gaze.
    virtual void qvfr_set_fixation_aim(const float (&)[2], bool) {}

    // The periphery's size at the next start (appended to ABI 1 on 2026-12-08): with live resolution, 1 when the game
    // makes its eye targets once (the periphery and the eye scale apply at its next start, the focus sizes live); the
    // headset menu says so. kDefault: 0.
    virtual int32_t qvfr_periphery_next_start() { return kDefault; }
};

// A D3D12 mod's own focus views (mod_api.h SqvfrFocusImages), the core composing them with the game's eyes: derive,
// override, and return the table focus_images_table builds from Mod::focus_images.
class FocusImages {
public:
    virtual ~FocusImages() = default;
    virtual void early(const SqvfrFocusImagesStart&) {}
    virtual bool start(const SqvfrFocusImagesStart&) { return false; }
    virtual void frame_end() {}
    virtual void set_gaze(const float (&)[2][2]) {}
    virtual void set_size(double, double, double) {}
    virtual void set_box(double, double) {}
    virtual void set_eye_scale(double) {}
    virtual void set_stock(bool) {}
    virtual void set_eye_texture_match(double, double) {}
    virtual bool focus_image(SqvfrFocusImage&) { return false; }
    virtual bool eye_region(float&, float&) { return false; }
    virtual void eye_allow(bool) {}
    virtual void gpu_scope(bool) {}
    virtual bool census(uint32_t) { return false; }
    virtual void set_live_diag(uint32_t) {}
    virtual void set_dlss_presets(int32_t, int32_t) {}
    virtual bool dlss_state(SqvfrFocusDlssState&) { return false; }
    // Whether the mod's path may run on this game build (`why`: a short UTF-8 reason when not); and its notice.
    virtual bool allowed(const wchar_t*, char* /*why*/, uint32_t /*whyBytes*/) { return true; }
    virtual bool take_off_notice() { return false; }
};

namespace detail {

inline Mod& as_mod(void* self) { return *static_cast<Mod*>(self); }
inline FocusImages& as_images(void* self) { return *static_cast<FocusImages*>(self); }
// A start from an older core, its missing fields zero.
inline SqvfrFocusImagesStart full_start(const SqvfrFocusImagesStart* s) { return read_sized(s); }
inline int32_t b(bool v) { return v ? 1 : 0; }
constexpr uint32_t kViewsMax = 16;  // OpenXR's view configurations have 1, 2 or 4 views; anything more is cut
// The core's array of views as this build's, `n` of them.
inline uint32_t read_views(const SqvfrView* in, uint32_t count, SqvfrView (&out)[kViewsMax]) {
    const uint32_t n = in && in->size >= sizeof(uint32_t) ? (count < kViewsMax ? count : kViewsMax) : 0;
    for (uint32_t i = 0; i < n; ++i)
        out[i] = read_sized(sized_at(in, i));
    return n;
}

}  // namespace detail

// The C table for `mod` (which must outlive it), every entry a thunk to its virtual.
inline SqvfrMod mod_table(Mod& mod, const char* gameId) {
    using detail::as_mod;
    using detail::b;
    SqvfrMod t = {};
    t.size = sizeof(SqvfrMod);
    t.abi = SQVFR_ABI_VERSION;
    t.self = &mod;
    t.gameId = gameId;
    t.has_qvfr = [](void* s) { return as_mod(s).has_qvfr(); };
    t.views_offered = [](void* s, uint32_t w, uint32_t h) { as_mod(s).views_offered(w, h); };
    t.own_qvfr = [](void* s, const wchar_t* ini) { return as_mod(s).own_qvfr(ini); };
    t.qvfr_composable = [](void* s) { return as_mod(s).qvfr_composable(); };
    t.qvfr_compose_d3d11 = [](void* s) { return as_mod(s).qvfr_compose_d3d11(); };
    t.loads_cheeky = [](void* s) { return as_mod(s).loads_cheeky(); };
    t.qvfr_eye_columns = [](void* s) { return as_mod(s).qvfr_eye_columns(); };
    t.qvfr_one_view_size = [](void* s) { return as_mod(s).qvfr_one_view_size(); };
    t.qvfr_separate_views = [](void* s) { return as_mod(s).qvfr_separate_views(); };
    t.qvfr_eye_extent = [](void* s, uint32_t w[2], uint32_t h[2]) {
        return b(as_mod(s).qvfr_eye_extent(*reinterpret_cast<uint32_t(*)[2]>(w), *reinterpret_cast<uint32_t(*)[2]>(h)));
    };
    t.qvfr_views_atlas = [](void* s, void* const eyes[2], float uv[4][4]) {
        return as_mod(s).qvfr_views_atlas(*reinterpret_cast<void* const(*)[2]>(eyes),
                                          *reinterpret_cast<float(*)[4][4]>(uv));
    };
    t.attaches_action_sets = [](void* s) { return as_mod(s).attaches_action_sets(); };
    t.hang_watch_s = [](void* s) { return as_mod(s).hang_watch_s(); };

    t.qvfr_start = [](void* s, const SqvfrQvfrStart* start) {
        if (!start)
            return int32_t{0};
        SqvfrQvfrStart st = read_sized(start);
        const SqvfrLayout layout = read_sized(st.layout);
        st.layout = &layout;
        return b(as_mod(s).qvfr_start(st));
    };
    t.qvfr_set_gaze = [](void* s, const float tan[2][2], const int32_t valid[2], int32_t gazeSample) {
        as_mod(s).qvfr_set_gaze(*reinterpret_cast<const float(*)[2][2]>(tan),
                                *reinterpret_cast<const int32_t(*)[2]>(valid), gazeSample != 0);
    };
    t.qvfr_set_live_layout = [](void* s, const SqvfrLayout* live) {
        if (live)
            as_mod(s).qvfr_set_live_layout(read_sized(live));
    };
    t.qvfr_live_resolution = [](void* s) { return as_mod(s).qvfr_live_resolution(); };
    t.qvfr_set_live = [](void* s, double fx, double fy, double cull, int32_t gaze) {
        as_mod(s).qvfr_set_live(fx, fy, cull, gaze != 0);
    };
    t.qvfr_set_focus_mask = [](void* s, int32_t on, const SqvfrFocusArea* area, int32_t margin) {
        if (area)
            as_mod(s).qvfr_set_focus_mask(on != 0, read_sized(area), margin);
    };
    t.qvfr_set_focus_visible = [](void* s, const float visible[4]) {
        as_mod(s).qvfr_set_focus_visible(*reinterpret_cast<const float(*)[4]>(visible));
    };
    t.qvfr_set_dlss = [](void* s, const SqvfrDlssSettings* d) {
        if (d)
            as_mod(s).qvfr_set_dlss(read_sized(d));
    };
    t.qvfr_dlss_held = [](void* s) { return b(as_mod(s).qvfr_dlss_held()); };
    t.qvfr_target_sizes = [](void* s, int32_t render[2], int32_t output[2]) {
        as_mod(s).qvfr_target_sizes(*reinterpret_cast<int32_t(*)[2]>(render), *reinterpret_cast<int32_t(*)[2]>(output));
    };
    t.qvfr_take_frame = [](void* s, SqvfrViews4Frame* f) {
        SqvfrViews4Frame frame = read_sized(f);
        if (!f || !as_mod(s).qvfr_take_frame(frame))
            return int32_t{0};
        write_sized(f, frame);
        return int32_t{1};
    };
    t.qvfr_latest_frame = [](void* s, SqvfrViews4Frame* f) {
        SqvfrViews4Frame frame = read_sized(f);
        if (!f || !as_mod(s).qvfr_latest_frame(frame))
            return int32_t{0};
        write_sized(f, frame);
        return int32_t{1};
    };
    t.qvfr_fixation_m = [](void* s) { return as_mod(s).qvfr_fixation_m(); };
    t.qvfr_note_views = [](void* s, const SqvfrView* v, uint32_t count) {
        SqvfrView views[detail::kViewsMax];
        const uint32_t n = detail::read_views(v, count, views);
        as_mod(s).qvfr_note_views(n ? views : nullptr, n);
    };
    t.qvfr_jitter_views = [](void* s, SqvfrView* v, uint32_t count) {
        SqvfrView views[detail::kViewsMax];
        const uint32_t n = detail::read_views(v, count, views);
        if (!n)
            return;
        as_mod(s).qvfr_jitter_views(views, n);
        for (uint32_t i = 0; i < n; ++i)
            write_sized(sized_at(v, i), views[i]);
    };
    t.visibility_mask_taken = [](void* s, uint32_t view) { as_mod(s).visibility_mask_taken(view); };
    t.qvfr_frame_end = [](void* s) { as_mod(s).qvfr_frame_end(); };
    t.qvfr_multi_view = [](void* s) { return as_mod(s).qvfr_multi_view(); };

    t.early_start = [](void* s, const wchar_t* ini) { as_mod(s).early_start(ini); };
    t.instance_created = [](void* s, const wchar_t* ini, const wchar_t* mode) { as_mod(s).instance_created(ini, mode); };
    t.session_created = [](void* s, int32_t probed) { as_mod(s).session_created(probed != 0); };
    t.d3d11_session = [](void* s, void* device) { as_mod(s).d3d11_session(device); };
    t.observes_d3d11 = [](void* s) { return as_mod(s).observes_d3d11(); };
    t.wants_gaze = [](void* s) { return as_mod(s).wants_gaze(); };
    t.shows_overlay = [](void* s) { return as_mod(s).shows_overlay(); };
    t.live_view = [](void* s, const SqvfrLiveView* v) {
        if (v)
            as_mod(s).live_view(read_sized(v));
    };
    t.qvfr_set_look = [](void* s, double feather, double radius, int32_t border, const float color[4]) {
        as_mod(s).qvfr_set_look(feather, radius, border != 0, *reinterpret_cast<const float(*)[4]>(color));
    };
    t.session_running = [](void* s, int32_t running) { as_mod(s).session_running(running != 0); };
    t.session_destroyed = [](void* s) { as_mod(s).session_destroyed(); };
    t.frame_end = [](void* s) { as_mod(s).frame_end(); };
    t.swapchain_acquired = [](void* s, uint64_t chain, uint32_t index, void* enumerate) {
        as_mod(s).swapchain_acquired(chain, index, enumerate);
    };
    t.swapchain_releasing = [](void* s, uint64_t chain) { as_mod(s).swapchain_releasing(chain); };
    t.swapchain_destroyed = [](void* s, uint64_t chain) { as_mod(s).swapchain_destroyed(chain); };
    t.adjust_frame_end = [](void* s, const void* frameEnd, void* enumerate) {
        return as_mod(s).adjust_frame_end(frameEnd, enumerate);
    };
    t.focus_images = [](void* s) { return as_mod(s).focus_images(); };
    t.extension = [](void* s, const char* name, uint32_t version) {
        return name ? as_mod(s).extension(name, version) : nullptr;
    };
    t.qvfr_focus_own_targets = [](void* s) { return as_mod(s).qvfr_focus_own_targets(); };
    t.qvfr_offer_scale = [](void* s, const SqvfrLayout* layout) {
        return layout ? as_mod(s).qvfr_offer_scale(read_sized(layout)) : 1.0;
    };
    t.qvfr_focus_dlss = [](void* s) { return as_mod(s).qvfr_focus_dlss(); };
    t.qvfr_views_atlas_rects = [](void* s, void* const eyes[2], const int32_t rects[2][4], float uv[4][4]) {
        return as_mod(s).qvfr_views_atlas_rects(*reinterpret_cast<void* const(*)[2]>(eyes),
                                                *reinterpret_cast<const int32_t(*)[2][4]>(rects),
                                                *reinterpret_cast<float(*)[4][4]>(uv));
    };
    t.defer_swapchain_destroy = [](void* s) { return as_mod(s).defer_swapchain_destroy(); };
    t.framegen_caps = [](void* s, SqvfrFramegenCaps* out) { write_sized(out, as_mod(s).framegen_caps()); };
    t.framegen_view = [](void* s, int32_t view, SqvfrFramegenView* out) {
        SqvfrFramegenView v = sized<SqvfrFramegenView>();
        if (!out || !as_mod(s).framegen_view(view, v))
            return int32_t{0};
        write_sized(out, v);
        return int32_t{1};
    };
    t.qvfr_ui_mask = [](void* s) { return as_mod(s).qvfr_ui_mask(); };
    t.qvfr_set_fixation_aim = [](void* s, const float tan[2], int32_t valid) {
        static const float none[2] = {0, 0};
        as_mod(s).qvfr_set_fixation_aim(*reinterpret_cast<const float(*)[2]>(tan ? tan : none), tan && valid != 0);
    };
    t.qvfr_periphery_next_start = [](void* s) { return as_mod(s).qvfr_periphery_next_start(); };
    return t;
}

// The C table for `images` (which must outlive it), every entry a thunk to its virtual.
inline SqvfrFocusImages focus_images_table(FocusImages& images) {
    using detail::as_images;
    using detail::b;
    using detail::full_start;
    SqvfrFocusImages t = {};
    t.size = sizeof(SqvfrFocusImages);
    t.self = &images;
    t.early = [](void* s, const SqvfrFocusImagesStart* start) { as_images(s).early(full_start(start)); };
    t.start = [](void* s, const SqvfrFocusImagesStart* start) {
        return b(start && as_images(s).start(full_start(start)));
    };
    t.frame_end = [](void* s) { as_images(s).frame_end(); };
    t.set_gaze = [](void* s, const float ndc[2][2]) {
        as_images(s).set_gaze(*reinterpret_cast<const float(*)[2][2]>(ndc));
    };
    t.set_size = [](void* s, double k, double kY, double render) { as_images(s).set_size(k, kY, render); };
    t.set_box = [](void* s, double box, double boxY) { as_images(s).set_box(box, boxY); };
    t.set_eye_scale = [](void* s, double scale) { as_images(s).set_eye_scale(scale); };
    t.set_stock = [](void* s, int32_t on) { as_images(s).set_stock(on != 0); };
    t.set_eye_texture_match = [](void* s, double share, double mips) { as_images(s).set_eye_texture_match(share, mips); };
    t.focus_image = [](void* s, SqvfrFocusImage* out) {
        SqvfrFocusImage image = sized<SqvfrFocusImage>();
        if (!out || !as_images(s).focus_image(image))
            return int32_t{0};
        write_sized(out, image);
        return int32_t{1};
    };
    t.eye_region = [](void* s, float* fx, float* fy) {
        float x = 1, y = 1;
        const bool ok = as_images(s).eye_region(x, y);
        if (fx)
            *fx = x;
        if (fy)
            *fy = y;
        return b(ok);
    };
    t.eye_allow = [](void* s, int32_t composed) { as_images(s).eye_allow(composed != 0); };
    t.gpu_scope = [](void* s, int32_t compositor) { as_images(s).gpu_scope(compositor != 0); };
    t.census = [](void* s, uint32_t frames) { return b(as_images(s).census(frames)); };
    t.set_live_diag = [](void* s, uint32_t bits) { as_images(s).set_live_diag(bits); };
    t.set_dlss_presets = [](void* s, int32_t eye, int32_t focus) { as_images(s).set_dlss_presets(eye, focus); };
    t.dlss_state = [](void* s, SqvfrFocusDlssState* out) {
        SqvfrFocusDlssState state = sized<SqvfrFocusDlssState>();
        if (!out || !as_images(s).dlss_state(state))
            return int32_t{0};
        write_sized(out, state);
        return int32_t{1};
    };
    t.allowed = [](void* s, const wchar_t* ini, char* why, uint32_t whyBytes) {
        if (why && whyBytes)
            why[0] = 0;
        return b(as_images(s).allowed(ini ? ini : L"", why, why ? whyBytes : 0));
    };
    t.take_off_notice = [](void* s) { return b(as_images(s).take_off_notice()); };
    return t;
}

}  // namespace sqvfr
