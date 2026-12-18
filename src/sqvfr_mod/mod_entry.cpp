// The Sim-QVFR mod's entry: the Sim-QVFR core loads sim-qvfr-ams2-qvfr.dll in AMS2AVX.exe when the game reaches OpenXR
// (through OpenComposite) and calls sqvfr_mod_entry. Quad views: the render library patches the engine and renders the
// focus views at the core's sizes, each eye's where the core places its box (qvfr_set_gaze: converged, offset by the
// player, on the gaze with eye tracking); at each xrEndFrame the mod hands the core an atlas of the four views with the
// frame's tangents, and the core composes them. The render library's image check compares each focus view with its
// window in the periphery from that atlas (log only).
//
// Frame generation: Sim-QVFR's own 2x warps the composed eyes with the views' motion vectors and depth, which the
// render library makes (framegen_inputs.h) when the core asks for them at the launch; the mod hands them over in
// xrEndFrame and tells the core it has vectors only while they come (not with MSAA).
//
// Convergence: the core turns the boxes by the distance qvfr_fixation_m gives, which its fixation reader takes from the
// scene depth along qvfr_set_fixation_aim's direction; the render library hands that depth over at outer L's end.
//
// The standalone release's proxy (x64\openvr_api.dll) may stay installed: started by Sim-QVFR's launcher, it passes
// through to OpenComposite and installs nothing, and this mod runs. A proxy that renders (an older release) and this mod
// must not run together: the mod then answers has_qvfr 0, so the core leaves the game to the proxy.
#include <windows.h>

#include <d3d11.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <filesystem>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "atlas.h"
#include "checks.h"
#include "common.h"
#include "dlaa.h"
#include "framegen_inputs.h"
#include "framegen_source.h"
#include "gpu.h"
#include "hooks.h"
#include "image_check.h"
#include "mod.hpp"
#include "quad.h"
#include "render.h"
#include "settings.h"
#include "status.h"
#include "views.h"

#ifndef QVFR_MOD_VERSION
#error QVFR_MOD_VERSION (the project's version) comes from CMake
#endif
#ifndef QVFR_SQVFR_SDK_VERSION
#error QVFR_SQVFR_SDK_VERSION (the Sim-QVFR SDK's version) comes from CMake
#endif

namespace {

constexpr char kGameId[] = "ams2";
// The render library's logs kept in its folder (the core keeps as many session logs).
constexpr size_t kKeepLogs = 30;
// Render library warnings and errors copied to the core's session log per launch (the rest are counted).
constexpr int kEchoLines = 20;

// The folder of this DLL (the developer folder's dev.ini sits beside it).
std::wstring ModDir() {
    HMODULE m = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&ModDir), &m);
    wchar_t buf[MAX_PATH] = {};
    const DWORD n = GetModuleFileNameW(m, buf, MAX_PATH);
    std::wstring p(buf, n < MAX_PATH ? n : 0);
    const size_t slash = p.find_last_of(L"\\/");
    return slash == std::wstring::npos ? std::wstring() : p.substr(0, slash);
}

// Developer switches before the mod has settings: dev.ini beside the DLL, only in a developer folder (not in the zip).
struct DevIni {
    bool present = false;
    std::string resolveFail;  // [dev] resolve_fail: as qvfr.ini's [debug] resolve_fail
};
DevIni ReadDevIni() {
    DevIni d;
    const std::wstring path = ModDir() + L"\\dev.ini";
    if (GetFileAttributesW(path.c_str()) == INVALID_FILE_ATTRIBUTES) return d;
    d.present = true;
    wchar_t v[512] = {};
    GetPrivateProfileStringW(L"dev", L"resolve_fail", L"", v, 512, path.c_str());
    d.resolveFail = qvfr::Narrow(v);
    return d;
}

class Ams2Qvfr;
Ams2Qvfr* g_mod = nullptr;

class Ams2Qvfr final : public sqvfr::Mod {
public:
    // Checked once, at the entry: the proxy, when present, loaded OpenComposite and so came before OpenXR.
    explicit Ams2Qvfr(const SqvfrHost* host) : host_(host), proxy_(sqvfr_mod::FindStandaloneProxy()) {}

    // A proxy that renders gets the game as without Sim-QVFR: a refused qvfr_start would leave the game the periphery's
    // size (Sim-QVFR 2.0.4), so the proxy would render everything blurred.
    int32_t has_qvfr() override { return ProxyRenders() ? 0 : 1; }
    int32_t qvfr_composable() override { return 0; }
    int32_t qvfr_compose_d3d11() override { return 1; }
    int32_t qvfr_eye_columns() override { return 0; }
    int32_t qvfr_separate_views() override { return 1; }
    int32_t qvfr_focus_own_targets() override { return 1; }
    int32_t qvfr_live_resolution() override { return 0; }
    int32_t qvfr_focus_dlss() override { return 0; }
    int32_t defer_swapchain_destroy() override { return 0; }
    // The core's overlay badge, any thread: as of the last frame with an atlas.
    int32_t qvfr_multi_view() override { return multiView_.load(std::memory_order_relaxed); }

    void instance_created(const wchar_t*, const wchar_t* mode) override {
        std::wstring exe(32768, L'\0');
        exe.resize(GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size())));
        const size_t slash = exe.find_last_of(L"\\/");
        const std::string exeName = sqvfr_mod::Utf8(slash == std::wstring::npos ? exe : exe.substr(slash + 1));
        const sqvfr_mod::FileHash hash = sqvfr_mod::HashFile(exe);

        std::string line = "ams2-qvfr " QVFR_MOD_VERSION " (Sim-QVFR SDK " QVFR_SQVFR_SDK_VERSION "): " + exeName;
        line += hash.ok ? " SHA256 " + hash.sha256 + " (" + std::to_string(hash.size) + " B)"
                        : " SHA256 unknown (" + hash.error + ")";
        if (ProxyRenders()) {
            line += "; off: the standalone AMS2 QVFR proxy (" + sqvfr_mod::Utf8(proxy_.path) +
                    ") renders this launch itself (a release without the pass-through to Sim-QVFR), so this mod stays "
                    "off. To use this mod, update the standalone release or remove x64\\openvr_api.dll";
        } else {
            if (proxy_.passthrough)
                line += "; the standalone AMS2 QVFR proxy (" + sqvfr_mod::Utf8(proxy_.path) +
                        ") passes through to OpenComposite in this launch";
            line += "; quad views, the focus where Sim-QVFR places the boxes";
        }
        line += " (core QVFR mode " + (mode && *mode ? sqvfr_mod::Utf8(mode) : std::string("unknown")) + ")";
        Info(line.c_str());
        const std::string clock = sqvfr_mod::ClockNow();
        const bool coreOff = mode && std::wcscmp(mode, L"off") == 0;
        status_.Set(sqvfr_mod::kStateKey, ProxyRenders() ? sqvfr_mod::StateOlderProxy()
                                          : coreOff      ? sqvfr_mod::StateWithoutQvfr(clock)
                                                         : sqvfr_mod::StateStarting(clock));
        status_.Set(sqvfr_mod::kUpscalingStateKey, "");  // written once QVFR starts
        status_.Flush();
        StartModThread();
    }

    bool qvfr_start(const SqvfrQvfrStart& start) override {
        if (ProxyRenders()) {
            const std::string why = "the standalone AMS2 QVFR proxy (" + sqvfr_mod::Utf8(proxy_.path) +
                                    ") renders this launch itself: update the standalone release or remove it from x64";
            sqvfr::qvfr_off(host_, SQVFR_QVFR_OFF_GAME_SETTING, why.c_str());
            return false;
        }
        const SqvfrLayout& L = *start.layout;
        const double fx = start.focusFraction;
        const double fy = start.focusFractionY > 0 ? start.focusFractionY : fx;
        if (!(fx > 0 && fx <= 1 && fy > 0 && fy <= 1) || !(L.outer > 0) || !(L.focus > 0) || !(L.focusHeight > 0)) {
            char why[160];
            std::snprintf(why, sizeof why, "the launch's focus box %.3f x %.3f or layout (outer %.3f, focus %.3f x %.3f) "
                          "is unusable", fx, fy, L.outer, L.focus, L.focusHeight);
            sqvfr::qvfr_off(host_, SQVFR_QVFR_OFF_GAME_SETTING, why);
            status_.Set(sqvfr_mod::kStateKey, sqvfr_mod::StateUnusableLayout(sqvfr_mod::ClockNow()));
            return false;
        }
        layout_ = L;
        boxX_ = fx;
        boxY_ = fy;
        crop_ = {L.cropWidth, L.cropHeight};
        scale_ = sqvfr_mod::OfferScale(L.outer, L.focus, L.focusHeight, crop_);
        const DevIni dev = ReadDevIni();
        card_ = ReadCard();
        cardNew_ = card_;
        const std::string cardLine = "ams2-qvfr: upscaling " + sqvfr_mod::DescribeUpscaling(card_) +
                                     (card_.on ? "; it replaces the game's TAA when TAA is on in the game"
                                               : ": the game's own TAA or MSAA (the Upscaling card turns it on while "
                                                 "the game runs)");
        Info(cardLine.c_str());
        framegenWanted_ = sqvfr::framegen_wanted(host_);
        Info(framegenWanted_ ? "ams2-qvfr: frame generation: Sim-QVFR's 2x asks for the views' motion vectors this launch: "
                               "made with the game's TAA or with upscaling, none with MSAA"
                             : "ams2-qvfr: frame generation: off in Sim-QVFR this launch, so no motion vectors are made");
        // The library's log and the resolver's memory beside the core's session log, not in the mod's folder.
        if (host_->log_dir && *host_->log_dir()) qvfr::SetBaseDir(std::wstring(host_->log_dir()) + L"\\ams2-qvfr");
        RemoveOldLogs();
        qvfr::SetLogEcho(&EchoSink);
        qvfr::Log("ams2-qvfr " QVFR_MOD_VERSION " Sim-QVFR mod (SDK " QVFR_SQVFR_SDK_VERSION "), render library log");
        qvfr::Config& c = qvfr::WritableCfg();
        c.quadMode = qvfr::QuadMode::Quad;
        c.quadCompose = false;  // the core composes
        // The window follows the core's box centres, which carry the player's offset already.
        c.followGaze = true;
        c.focusOffsetX = c.focusOffsetY = 0;
        c.fixedOffsetX = c.fixedOffsetY = 0;
        c.quadCenterX = c.quadCenterY = 0;
        c.peripheralMultiplier = static_cast<float>(L.outer);
        c.focusMultiplier = static_cast<float>(L.focus / fx);
        c.fixedSectionX = c.focusSectionX = static_cast<float>(fx);
        c.fixedSectionY = c.focusSectionY = static_cast<float>(fy);
        c.gazeKey = 0;
        c.testKey = 0;
        // The Rendering card and the keys off the cards (qvfr.ini's [mvr] and [debug] names).
        const sqvfr_mod::Rendering r = sqvfr_mod::ReadRendering(
            [this](const char* key, std::string& value) { return sqvfr::setting(host_, key, value); });
        c.mvr = r.mvr;
        c.mvrInstancing = r.mvr && r.mvrInstancing;
        c.mvrVsPatch = c.mvrPsPatch = c.mvrGbuffer = c.mvr;
        c.focusCull = r.focusCull;
        c.sunEffects = r.sunEffects;
        c.bonnetFromOuter = r.bonnetFromOuter;
        c.bonnetOneImage = r.bonnetOneImage;
        c.liveTrackFix = r.liveTrackFix;
        c.taaViews = r.taaViews;
        c.taaMotionFix = r.taaMotionFix;
        if (const std::string changed = sqvfr_mod::RenderingChanged(r); !changed.empty()) {
            const std::string line = "ams2-qvfr: settings other than the defaults: " + changed;
            Info(line.c_str());
            qvfr::Log("Sim-QVFR: %s", line.c_str() + 11);
        }
        // DLSS (or FSR) in place of the game's TAA on all four views. Its engine hooks go in at every start (where the
        // game has TAA), so the Upscaling card switches between it and the game's TAA while the game runs; off, nothing
        // of DLSS runs and the engine keeps its own jitter. Started below 100%, DLSS SR's hooks go in from the start;
        // otherwise the first lower focus mode turns SR on live.
        c.dlaa = true;
        c.dlaaSr = card_.on && card_.focusPercent < 100;
        c.dlaaFsrVersion = card_.fsrVersion;
        ApplyCard(c);
        NoteDlss5Model();
        c.framegenMode = qvfr::FramegenMode::Off;
        c.warningBox = false;  // no message boxes in the headset's game
        c.resolveFail = dev.resolveFail;
        // nvngx_dlss.dll and DLSS5's loader beside the mod's DLL, not in the game's x64\qvfr. AMD's FSR DLLs too in a
        // developer build; the released zip leaves them out (its 64 MB limit) and FSR takes Sim-QVFR's own copies.
        qvfr::SetRuntimeDir(ModDir());
        if (host_->core_dir && *host_->core_dir()) qvfr::SetFsrSpareDir(host_->core_dir());
        fsrMissing_ = !HasFsrFiles(ModDir()) && !(host_->core_dir && HasFsrFiles(host_->core_dir()));
        qvfr::Log("Sim-QVFR: layout outer %.4f, focus %.4f x %.4f, focus box %.4f x %.4f, crop %.3f x %.3f; core focus "
                  "culling %d (scale %.2f); offer scale %.4f%s%s",
                  L.outer, L.focus, L.focusHeight, fx, fy, L.cropWidth, L.cropHeight, start.focusCull,
                  start.focusCullScale, scale_, dev.present ? "; dev.ini resolve_fail=" : "",
                  dev.present ? dev.resolveFail.c_str() : "");
        const qvfr::quad::InstallResult res = qvfr::render::Install(qvfr::quad::Composer{});
        if (!res.on) {
            qvfr::render::Shutdown();
            const std::string why = "quad views can't run on this game build: " + res.why;
            qvfr::Log("Sim-QVFR: QVFR off: %s", why.c_str());
            sqvfr::qvfr_off(host_, SQVFR_QVFR_OFF_GAME_BUILD, why.c_str());
            status_.Set(sqvfr_mod::kStateKey, sqvfr_mod::StateNewGameBuild(sqvfr_mod::ClockNow()));
            return false;
        }
        started_ = true;
        startClock_ = sqvfr_mod::ClockNow();
        if (!card_.on) qvfr::dlaa::SetGameTaaSwitch(1);  // from the first frame
        upscalingOn_ = card_.on;
        qvfr::Log("Sim-QVFR: %s", cardLine.c_str() + 11);
        NoteUpscalingStatus();
        cardOn_ = true;
        StartModThread();
        char crop[96] = "";
        if (crop_.On())
            std::snprintf(crop, sizeof crop, ", view crop keeps %.0f%% x %.0f%% of the eye (from this start to the game's "
                          "next)", crop_.width * 100, crop_.height * 100);
        char line[400];
        std::snprintf(line, sizeof line, "ams2-qvfr: QVFR on: engine patched; layout outer %.3f, focus %.3f x %.3f, focus "
                      "box %.3f x %.3f, offer scale %.3f%s; render library log in %s",
                      L.outer, L.focus, L.focusHeight, fx, fy, scale_, crop,
                      qvfr::Narrow(qvfr::LogDir().wstring()).c_str());
        Info(line);
        return true;
    }

    // The game's eye targets: the views render into them (or, smaller, into a corner) and the atlas copies from them.
    void qvfr_target_sizes(int32_t (&render)[2], int32_t (&output)[2]) override {
        const bool known = started_ && sizes_.ok;
        render[0] = output[0] = known ? static_cast<int32_t>(sizes_.gameW) : 0;
        render[1] = output[1] = known ? static_cast<int32_t>(sizes_.gameH) : 0;
    }

    double qvfr_offer_scale(const SqvfrLayout& l) override {
        return sqvfr_mod::OfferScale(l.outer, l.focus, l.focusHeight, {l.cropWidth, l.cropHeight});
    }

    void views_offered(uint32_t width, uint32_t height) override {
        if (!started_) return;
        sizes_ = sqvfr_mod::SizesFromOffer(width, height, layout_.outer, layout_.focus, layout_.focusHeight, scale_, crop_);
        char grid[96] = "";
        if (crop_.On())
            std::snprintf(grid, sizeof grid, " (the cropped view's 1:1 grid %u x %u)", sizes_.gridW, sizes_.gridH);
        const char* sets = !sizes_.ok           ? " (unusable: no quad views)"
                           : sizes_.bothInClones ? " (both in clones: the view crop's shape differs from the focus box's)"
                           : *sizes_.grown      ? " at the game's size: one set in clones)"
                                                : "";
        char line[400];
        std::snprintf(line, sizeof line, "ams2-qvfr: the core offers the game %u x %u: native eye %u x %u%s, outer %u x %u, "
                      "focus %u x %u%s%s%s",
                      width, height, sizes_.nativeW, sizes_.nativeH, grid, sizes_.outerW, sizes_.outerH, sizes_.focusW,
                      sizes_.focusH, *sizes_.grown ? " (" : "", sizes_.grown, sets);
        Info(line);
        qvfr::Log("Sim-QVFR: %s", line + 11);
    }

    void session_created(bool) override {
        ++session_;
        if (started_) qvfr::Log("Sim-QVFR: session %d created (thread %lu)", session_, GetCurrentThreadId());
    }

    void d3d11_session(void* device) override {
        if (!started_ || !device) return;
        ReleaseDevice();
        device_ = static_cast<ID3D11Device*>(device);
        device_->AddRef();
        qvfr::Log("Sim-QVFR: session %d's D3D11 device %p (thread %lu)", session_, device, GetCurrentThreadId());
    }

    void session_destroyed() override {
        if (!started_) return;
        StopFixation();
        if (framegenWanted_) qvfr::fgsource::LogStats(true);
        // The game's session (the one that ended frames) ended without a crash: an unverified build keeps its chance.
        if (deviceGiven_) qvfr::hooks::SessionEnded();
        qvfr::render::OnDevice(nullptr);
        atlas_.Release();
        qvfr::imgcheck::Release();
        ReleaseDevice();
        inFrame_ = endMark_ = false;
        vectorsGate_ = sqvfr_mod::VectorsGate{};
        vectorsOn_ = false;
        {
            std::lock_guard lock(recM_);
            records_.Clear();
        }
        qvfr::quad::LogStats(true);
        qvfr::dlaa::LogStats(true);
        qvfr::Log("Sim-QVFR: session %d destroyed (thread %lu)", session_, GetCurrentThreadId());
    }

    void qvfr_note_views(const SqvfrView* views, uint32_t count) override {
        if (!started_) return;
        if (!setupDone_ && sizes_.ok && views && count >= 2) {
            setupDone_ = true;
            qvfr::focus::Views fv;
            fv.gridW = sizes_.gridW;
            fv.gridH = sizes_.gridH;
            for (int e = 0; e < 2; ++e) {
                // focus::Frustum's b is the upper edge and t the lower one (y up).
                qvfr::focus::Frustum& f = fv.eye[e];
                f.l = std::tan(views[e].fov[0]);
                f.r = std::tan(views[e].fov[1]);
                f.b = std::tan(views[e].fov[2]);
                f.t = std::tan(views[e].fov[3]);
                for (int k = 0; k < 4; ++k) fov_[e][k] = std::tan(views[e].fov[k]);
            }
            startFov_ = true;
            const qvfr::quad::Sizes s{sizes_.gameW, sizes_.gameH, sizes_.outerW, sizes_.outerH, sizes_.focusW,
                                      sizes_.focusH};
            const bool on = qvfr::quad::SetupSizes([fv](qvfr::focus::Views& out) { out = fv; return true; }, s);
            const qvfr::quad::Info i = qvfr::quad::GetInfo();
            char line[320];
            std::snprintf(line, sizeof line, "ams2-qvfr: %s: 1:1 grid %u x %u, outer %u x %u, focus %u x %u for a window "
                          "of %u x %u grid pixels (each frame where Sim-QVFR places the box), the game's targets %u x %u",
                          on ? "quad views set up" : "NO quad views (see the render library log)", i.gridW, i.gridH,
                          i.outerW, i.outerH, i.focusW, i.focusH, i.windowW, i.windowH, sizes_.gameW, sizes_.gameH);
            Info(line);
            viewSizes_[0] = i.outerW;
            viewSizes_[1] = i.outerH;
            viewSizes_[2] = i.focusW;
            viewSizes_[3] = i.focusH;
            if (on)
                NoteState();
            else
                status_.Set(sqvfr_mod::kStateKey, sqvfr_mod::StateStopped(sqvfr_mod::ClockNow()));
        }
        // The frame's boundary: the first xrLocateViews after an xrEndFrame ends that frame and starts the next.
        if (inFrame_ && !endMark_) return;
        if (inFrame_) {
            qvfr::render::EndFrame();
            FlushOrder();
        }
        endMark_ = false;
        inFrame_ = true;
        TakeCardChange();
        if (views && count >= 2) NoteEyes(views[0].orientation, views[1].orientation);
        qvfr::quad::FrameInputs in;
        in.eyesParallel = qvfr::Cfg().bonnetOneImage && eyesParallel_ == 1;
        qvfr::render::BeginFrame(framegenWanted_, in);
        qvfr::gpu::FrameStart(++frameNo_);
        if (views && count >= 2) {
            float now[2][4];
            for (int e = 0; e < 2; ++e)
                for (int k = 0; k < 4; ++k) now[e][k] = std::tan(views[e].fov[k]);
            // The engine keeps the projection it took at VR_Init: the window is placed in that view whatever the core
            // locates later (a view crop changed in the headset menu).
            if (!startFov_)
                std::memcpy(fov_, now, sizeof(fov_));
            else
                NoteViewChange(now);
        }
        // qvfr_set_gaze follows in this xrLocateViews; without it in the last frame the window goes where it was.
        if (gazeFrame_ + 1 != frameNo_) PlaceWindow();
        Note("views");
    }

    // Every stereo xrLocateViews, before qvfr_set_gaze: where the depth is read (the left eye, without convergence).
    void qvfr_set_fixation_aim(const float (&tan)[2], bool valid) override {
        if (!started_) return;
        qvfr::quad::SetFixationAim(valid, tan[0], tan[1]);
        Note(valid ? "aim" : "aim(none)");
    }

    // Any thread.
    double qvfr_fixation_m() override {
        std::lock_guard lock(fixM_);
        return fixOn_ ? fixation_.metres() : 0.0;
    }

    // Every stereo xrLocateViews, after qvfr_note_views: the frame's first places its focus windows.
    void qvfr_set_gaze(const float (&tan)[2][2], const int32_t (&valid)[2], bool gazeSample) override {
        if (!started_ || !inFrame_) return;
        for (int e = 0; e < 2; ++e) {
            gaze_[e][0] = valid[e] ? tan[e][0] : 0.0f;  // no turn: the box on the eye's axis
            gaze_[e][1] = valid[e] ? tan[e][1] : 0.0f;
        }
        if (gazeFrame_ == frameNo_) return;
        gazeFrame_ = frameNo_;
        if (gazeSample) ++gazeSamples_;
        ++gazeFrames_;
        PlaceWindow();
        Note(gazeSample ? "gaze(eyes)" : "gaze");
    }

    void frame_end() override {
        if (!started_) return;
        // The session that ends frames has the game's device; the library takes it once the game draws its eyes.
        if (device_ && !deviceGiven_) {
            deviceGiven_ = true;
            qvfr::render::OnDevice(device_);
            qvfr::Log("Sim-QVFR: session %d's device %p to the render library at its first xrEndFrame (thread %lu)",
                      session_, (void*)device_, GetCurrentThreadId());
            StartFixation();
        }
        endMark_ = true;
        Note("frame_end");
    }

    void* qvfr_views_atlas_rects(void* const (&eyes)[2], const int32_t (&rects)[2][4], float (&uv)[4][4]) override {
        if (!started_ || !deviceGiven_) return nullptr;
        TakeFrameViews();
        if (frameAtlas_) std::memcpy(uv, frameUv_, sizeof(frameUv_));
        if (frameAtlas_ && !rectsLogged_) {
            rectsLogged_ = true;
            D3D11_TEXTURE2D_DESC e{};
            if (eyes[0]) static_cast<ID3D11Texture2D*>(eyes[0])->GetDesc(&e);
            qvfr::Log("Sim-QVFR: first atlas (frame %llu); the eyes' image rects %d,%d %dx%d and %d,%d %dx%d, the core's "
                      "eye image %ux%u fmt %d",
                      (unsigned long long)frameNo_, rects[0][0], rects[0][1], rects[0][2], rects[0][3], rects[1][0],
                      rects[1][1], rects[1][2], rects[1][3], e.Width, e.Height, (int)e.Format);
        }
        Note(frameAtlas_ ? (frameOuterOnly_ ? "atlas(outer alone)" : "atlas") : "atlas(none)");
        return frameAtlas_;
    }

    // The core takes the record before it asks for the atlas: both come from this frame's views.
    bool qvfr_take_frame(SqvfrViews4Frame& f) override {
        if (started_ && deviceGiven_) TakeFrameViews();
        std::lock_guard lock(recM_);
        Note("take_frame");
        return records_.Take(f);
    }

    bool qvfr_latest_frame(SqvfrViews4Frame& f) override {
        std::lock_guard lock(recM_);
        return records_.Latest(f);
    }

    void qvfr_frame_end() override {
        if (!started_) return;
        Note("qvfr_frame_end");
        if (qvfr::quad::Faulted() && !offReported_) {
            offReported_ = true;
            sqvfr::qvfr_off(host_, SQVFR_QVFR_OFF_RENDERING, "quad views stopped after a fault in the render library");
            status_.Set(sqvfr_mod::kStateKey, sqvfr_mod::StateStopped(sqvfr_mod::ClockNow()));
        }
        qvfr::gpu::Result r[16];
        int n;
        while ((n = qvfr::gpu::Take(r, 16)) > 0)
            for (int i = 0; i < n; ++i)
                for (int p = 0; p < qvfr::gpu::kPhases; ++p)
                    if (r[i].phaseMs[p] >= 0) {
                        gpuMs_[p] += r[i].phaseMs[p];
                        ++gpuN_[p];
                    }
        const double now = qvfr::NowMs();
        if (!statsT0_) statsT0_ = now;
        const int interval = qvfr::Cfg().statsIntervalS;
        if (interval <= 0 || now - statsT0_ < interval * 1000.0) return;
        qvfr::quad::LogStats(false);
        qvfr::dlaa::LogStats(false);
        double ms[qvfr::gpu::kPhases] = {};
        for (int p = 0; p < qvfr::gpu::kPhases; ++p) ms[p] = gpuN_[p] ? gpuMs_[p] / gpuN_[p] : 0;
        const uint64_t frames = atlas_.TakeFrames();
        char line[900];
        const uint64_t requests = fixRequests_.exchange(0), refused = fixRefused_.exchange(0);
        const qvfr::imgcheck::Counts check = qvfr::imgcheck::GetCounts();
        std::snprintf(line, sizeof line, "ams2-qvfr: last %.0f s: %llu atlases (%llu of them outer alone), %llu frames "
                      "without one, %llu frame records dropped untaken; box centres in %llu frames (%llu from eye "
                      "tracking); depth reads %llu (%llu refused), distance %.2f m; image check: %llu compared, %llu "
                      "mismatches, %llu warnings; box jumps %llu; upscaler %s; GPU per frame outer L %.2f, outer R %.2f, "
                      "focus L %.2f, focus R %.2f ms",
                      (now - statsT0_) / 1000, (unsigned long long)frames, (unsigned long long)outerOnly_,
                      (unsigned long long)noViews_, (unsigned long long)dropped_, (unsigned long long)gazeFrames_,
                      (unsigned long long)gazeSamples_, (unsigned long long)requests, (unsigned long long)refused,
                      qvfr_fixation_m(), (unsigned long long)(check.compared - checkSeen_.compared),
                      (unsigned long long)(check.bad - checkSeen_.bad),
                      (unsigned long long)(check.warnings - checkSeen_.warnings), (unsigned long long)boxJumps_,
                      UpscalerState(frames).c_str(), ms[0], ms[1], ms[2], ms[3]);
        checkSeen_ = check;
        if (const int skipped = echoSkipped_.exchange(0)) {
            const size_t used = std::strlen(line);
            std::snprintf(line + used, sizeof line - used, "; %d more render library warnings or errors in its log",
                          skipped);
        }
        Info(line);
        qvfr::Log("Sim-QVFR: %s", line + 11);
        if (framegenWanted_) {
            std::snprintf(line, sizeof line, "ams2-qvfr: frame generation inputs, last %.0f s: vectors %s; both outer "
                          "views fresh in %llu of %llu frames; asked by the core (fresh): outer L %llu (%llu), outer R "
                          "%llu (%llu), focus L %llu (%llu), focus R %llu (%llu)",
                          (now - statsT0_) / 1000, vectorsOn_ ? "on" : "off", (unsigned long long)fgFreshFrames_,
                          (unsigned long long)fgFrames_, (unsigned long long)fgAsked_[0], (unsigned long long)fgFresh_[0],
                          (unsigned long long)fgAsked_[1], (unsigned long long)fgFresh_[1],
                          (unsigned long long)fgAsked_[2], (unsigned long long)fgFresh_[2],
                          (unsigned long long)fgAsked_[3], (unsigned long long)fgFresh_[3]);
            Info(line);
            qvfr::Log("Sim-QVFR: %s", line + 11);
            qvfr::fgsource::LogStats(false);
            fgFrames_ = fgFreshFrames_ = 0;
            std::fill(std::begin(fgAsked_), std::end(fgAsked_), 0ull);
            std::fill(std::begin(fgFresh_), std::end(fgFresh_), 0ull);
        }
        statsT0_ = now;
        outerOnly_ = noViews_ = dropped_ = gazeFrames_ = gazeSamples_ = boxJumps_ = 0;
        std::fill(std::begin(gpuMs_), std::end(gpuMs_), 0.0);
        std::fill(std::begin(gpuN_), std::end(gpuN_), 0u);
    }

    // Every xrWaitFrame while the core's frame generation is on.
    SqvfrFramegenCaps framegen_caps() override {
        SqvfrFramegenCaps c = sqvfr::sized<SqvfrFramegenCaps>();
        const int32_t on = vectorsOn_.load(std::memory_order_relaxed) ? 1 : 0;
        c.vectors = c.depth = c.focusVectors = on;
        c.uiMask = 0;  // the game's HUD is an overlay of its own, not in the eyes' images
        return c;
    }

    // xrEndFrame, while the core composes: view 0-1 outer L/R, 2-3 focus L/R, as the library numbers them.
    bool framegen_view(int32_t view, SqvfrFramegenView& out) override {
        if (!started_ || !framegenWanted_ || view < 0 || view >= qvfr::fginputs::kViews) return false;
        qvfr::fginputs::View v;
        if (!qvfr::fginputs::Get(view, v)) return false;
        out.motion = v.motion;
        out.depth = v.depth;
        out.width = v.width;
        out.height = v.height;
        out.viewWidth = v.viewWidth;
        out.viewHeight = v.viewHeight;
        out.depthTerms[0] = v.depthTerms[0];
        out.depthTerms[1] = v.depthTerms[1];
        out.fresh = v.fresh;
        out.headRemoved = v.headRemoved;
        out.jitter[0] = v.jitter[0];
        out.jitter[1] = v.jitter[1];
        out.api = 0;
        out.reactive = v.reactive;
        out.glassOpaque = v.glassOpaque;
        out.glassComposed = v.glassComposed;
        ++fgAsked_[view];
        if (v.fresh) ++fgFresh_[view];
        Note(v.fresh ? "framegen_view" : "framegen_view(stale)");
        return true;
    }

    void qvfr_set_live(double focusFraction, double focusFractionY, double, bool) override {
        if (!started_ || liveLogged_) return;
        liveLogged_ = true;
        char line[200];
        std::snprintf(line, sizeof line, "ams2-qvfr: focus box %.3f x %.3f from the headset menu applies at the next "
                      "start of the game (the engine's targets are made once)", focusFraction, focusFractionY);
        Info(line);
    }

private:
    void Info(const char* line) { host_->log(SQVFR_LOG_INFO, line); }

    // The Upscaling card's values: the host reads sim-qvfr.ini at each key, so never on the game's threads per frame.
    sqvfr_mod::Upscaling ReadCard() const {
        return sqvfr_mod::ReadUpscaling(
            [this](const char* key, std::string& value) { return sqvfr::setting(host_, key, value); });
    }

    // The mod's own thread, once a second: the Upscaling card's changes from the headset menu or the launcher once QVFR
    // started, and the status lines' file. The table lives for the process, so the thread does too.
    void StartModThread() {
        if (threadStarted_.exchange(true)) return;
        std::thread([this] {
            for (;;) {
                Sleep(1000);
                if (cardOn_.load()) {
                    const sqvfr_mod::Upscaling u = ReadCard();
                    std::lock_guard lock(cardM_);
                    cardNew_ = u;
                }
                status_.Flush();
            }
        }).detach();
    }

    // The Rendering card's line: the sizes set up and how the focus views are drawn now.
    void NoteState() {
        if (!viewSizes_[0]) return;
        status_.Set(sqvfr_mod::kStateKey,
                    sqvfr_mod::StateOn(startClock_, viewSizes_[0], viewSizes_[1], viewSizes_[2], viewSizes_[3],
                                       sqvfr_mod::MultiViewName(static_cast<int>(qvfr::quad::MultiViewNow()))));
    }

    void NoteUpscalingStatus() {
        status_.Set(sqvfr_mod::kUpscalingStateKey,
                    sqvfr_mod::UpscalingStatus(card_, gameTaaMissing_.load(), dlss5Missing_, fsrMissing_));
    }

    static bool HasFsrFiles(const std::wstring& dir) {
        return !dir.empty() &&
               GetFileAttributesW((dir + L"\\amd_fidelityfx_upscaler_dx12.dll").c_str()) != INVALID_FILE_ATTRIBUTES &&
               GetFileAttributesW((dir + L"\\amd_fidelityfx_loader_dx12.dll").c_str()) != INVALID_FILE_ATTRIBUTES;
    }

    // The library's log folder keeps the newest kKeepLogs logs, this start's among them. Before its first line.
    static void RemoveOldLogs() {
        std::vector<std::string> names;
        std::error_code ec;
        for (const auto& e : std::filesystem::directory_iterator(qvfr::LogDir(), ec))
            names.push_back(qvfr::Narrow(e.path().filename().wstring()));
        for (const std::string& name : sqvfr_mod::OldLogs(std::move(names), kKeepLogs))
            std::filesystem::remove(qvfr::LogDir() / qvfr::Widen(name), ec);
    }

    // The library's warnings and errors, on the thread that logged them: to the core's session log (the logs a report
    // takes), the game's TAA missing under DLSS on the Upscaling card.
    static void EchoSink(const char* id, const char* text) {
        if (!g_mod) return;
        if (id && std::strcmp(id, "dlaa-taa") == 0) {
            g_mod->gameTaaMissing_ = true;
            g_mod->Info("ams2-qvfr: upscaling is on, but the game ran 90 s on the track without TAA: turn TAA on and "
                        "MSAA off in the game's graphics options");
            return;
        }
        if (g_mod->echoed_.fetch_add(1) >= kEchoLines) {
            g_mod->echoSkipped_.fetch_add(1);
            return;
        }
        const std::string line = std::string("ams2-qvfr: render library: ") + text;
        g_mod->Info(line.c_str());
    }

    // The frame's boundary (render thread): the card's latest values.
    void TakeCardChange() {
        if (gameTaaMissing_.load() && !taaShown_) {
            taaShown_ = true;
            NoteUpscalingStatus();
        }
        sqvfr_mod::Upscaling u;
        {
            std::lock_guard lock(cardM_);
            u = cardNew_;
        }
        if (u == card_) return;
        const std::string line = "ams2-qvfr: settings changed: " + sqvfr_mod::UpscalingChanges(card_, u);
        const sqvfr_mod::Upscaling was = card_;
        card_ = u;
        Info(line.c_str());
        qvfr::Log("Sim-QVFR: %s", line.c_str() + 11);
        if (u.on != was.on) {
            qvfr::dlaa::SetGameTaaSwitch(u.on ? 0 : 1);  // at the next frame's start
            upscalingOn_ = u.on;
        }
        ApplyCard(qvfr::WritableCfg());
        if ((u.dlss5 && !was.dlss5) || (u.on && !was.on)) NoteDlss5Model();
        NoteUpscalingStatus();
    }

    // DLSS5's model is the player's (keepFiles in mod.json): without it NR stops at its first frame, the log says why.
    void NoteDlss5Model() {
        if (!qvfr::Cfg().nrMode) return;
        const std::wstring model = ModDir() + L"\\nvngx_dlssnr.dll";
        dlss5Missing_ = GetFileAttributesW(model.c_str()) == INVALID_FILE_ATTRIBUTES;
        if (!dlss5Missing_) return;
        const std::string line = "ams2-qvfr: DLSS5 needs nvngx_dlssnr.dll (NVIDIA's model, not included) in " +
                                 sqvfr_mod::Utf8(ModDir());
        Info(line.c_str());
        qvfr::Log("Sim-QVFR: %s", line.c_str() + 11);
    }

    // The card's live part (the library reads these each frame): the upscaler, the focus mode, the presets, DLSS5. The
    // periphery is always DLAA. The switch goes through dlaa::SetGameTaaSwitch; the FSR version waits for the next start.
    void ApplyCard(qvfr::Config& c) const {
        c.dlaaUpscaler = card_.upscaler;
        c.dlaaRenderScale = c.dlaaOuterRenderScale = 1.0f;
        c.dlaaFocusRenderScale = static_cast<float>(card_.focusPercent) / 100.0f;
        c.dlaaOuterPreset = card_.peripheryPreset;
        c.dlaaFocusPreset = card_.focusPreset;
        // DLSS5 on the finished views (TakeViews), with DLSS's motion vectors and depth: not with FSR.
        c.nrMode = card_.on && card_.dlss5 && card_.upscaler == 0 ? 2 : 0;
    }

    // For the stats line: the upscaler's state and its evaluations per atlas since the last line (4 with all views).
    std::string UpscalerState(uint64_t frames) {
        if (!upscalingOn_) {
            evalsSeen_ = qvfr::dlaa::Evaluations();
            leftSeen_ = qvfr::dlaa::Fallbacks();
            return "off (the game's TAA or MSAA)";
        }
        const uint64_t evals = qvfr::dlaa::Evaluations(), left = qvfr::dlaa::Fallbacks();
        char b[96];
        std::snprintf(b, sizeof b, " (%.2f evaluations per atlas, %llu TAA draws left to the game)",
                      frames ? static_cast<double>(evals - evalsSeen_) / static_cast<double>(frames) : 0.0,
                      (unsigned long long)(left - leftSeen_));
        evalsSeen_ = evals;
        leftSeen_ = left;
        std::string s = qvfr::dlaa::Describe();
        if (s.rfind("DLAA: ", 0) == 0) s = s.substr(6);
        return s + b;
    }

    // The core's fixation reader on the game's device, once the library has it; the library then hands over the depth.
    void StartFixation() {
        bool on;
        {
            std::lock_guard lock(fixM_);
            on = fixOn_ = fixation_.start(host_, device_, "ams2-qvfr fixation");
        }
        if (on) qvfr::quad::SetFixationSink(&FixationSink);
        qvfr::Log("Sim-QVFR: convergence %s", on ? "on: the scene depth goes to the core's fixation reader each frame"
                                                 : "off: the core has no fixation reader for this device (parallel boxes)");
        if (!on) Info("ams2-qvfr: convergence off: the core's fixation reader is unavailable, the focus boxes stay parallel");
    }

    void StopFixation() {
        qvfr::quad::SetFixationSink(nullptr);
        std::lock_guard lock(fixM_);
        fixation_.stop();
        fixOn_ = false;
    }

    // Render thread, at outer L's end (the library's sink): the frame's depth read to the core.
    static void FixationSink(const qvfr::quad::FixationRead& r) {
        if (g_mod) g_mod->RequestFixation(r);
    }
    void RequestFixation(const qvfr::quad::FixationRead& r) {
        std::lock_guard lock(fixM_);
        if (!fixOn_) return;
        const bool bypass = host_->size >= offsetof(SqvfrHost, d3d11_hooks_bypass) + sizeof(host_->d3d11_hooks_bypass) &&
                            host_->d3d11_hooks_bypass;
        if (bypass) host_->d3d11_hooks_bypass(1);
        const bool ok = fixation_.request(r.depth, r.rect, r.px, r.py, r.step, r.tanX, r.tanY, r.a, r.b);
        fixation_.frame_end();
        if (bypass) host_->d3d11_hooks_bypass(0);
        fixRequests_.fetch_add(1, std::memory_order_relaxed);
        if (!ok) fixRefused_.fetch_add(1, std::memory_order_relaxed);
        if (!fixLogged_) {
            fixLogged_ = true;
            qvfr::Log("Sim-QVFR: first depth read to the core %s (outer L texel %d,%d, tangents %.4f %.4f)",
                      ok ? "queued" : "REFUSED", r.outerPx, r.outerPy, r.tanX, r.tanY);
        }
    }

    // Whether the eyes look the same way (the bonnet reflection's one image for both needs it), each frame: the first
    // views may come before tracking.
    void NoteEyes(const float (&q0)[4], const float (&q1)[4]) {
        const double turn = sqvfr_mod::EyesTurn(q0, q1);
        if (turn < 0) return;
        const int parallel = turn < sqvfr_mod::kEyesParallelRad;
        if (parallel == eyesParallel_) return;
        eyesParallel_ = parallel;
        qvfr::Log("Eyes: the views are %s (angle between the eyes' orientations %.4f rad)",
                  parallel ? "parallel" : "turned against each other", turn);
    }

    // A line when the located view leaves the one the game renders, and when it comes back.
    void NoteViewChange(const float (&now)[2][4]) {
        const bool changed = !sqvfr_mod::SameView(now, fov_);
        if (changed == viewChanged_) return;
        viewChanged_ = changed;
        char line[400];
        if (changed)
            std::snprintf(line, sizeof line, "ams2-qvfr: the view crop changed while the game runs (left eye's tangents "
                          "%.3f %.3f %.3f %.3f, at the start %.3f %.3f %.3f %.3f): AMS2 renders the view it started with "
                          "until its next start",
                          now[0][0], now[0][1], now[0][2], now[0][3], fov_[0][0], fov_[0][1], fov_[0][2], fov_[0][3]);
        else
            std::snprintf(line, sizeof line, "ams2-qvfr: the view crop is the start's again");
        Info(line);
        qvfr::Log("Sim-QVFR: %s", line + 11);
    }

    // This frame's focus windows at the latest box centres (the library keeps them for the frame's focus groups).
    void PlaceWindow() {
        float ndc[2][2];
        for (int e = 0; e < 2; ++e) sqvfr_mod::TangentToNdc(fov_[e], gaze_[e][0], gaze_[e][1], ndc[e]);
        if (placed_ && sqvfr_mod::BoxJump(placedNdc_, ndc, boxX_, boxY_)) ++boxJumps_;
        std::memcpy(placedNdc_, ndc, sizeof(ndc));
        placed_ = true;
        qvfr::quad::SetGaze(true, ndc[0], ndc[1], false);
    }

    void ReleaseDevice() {
        if (device_) device_->Release();
        device_ = nullptr;
        deviceGiven_ = false;
    }

    // Once per frame, at the first of take_frame and the atlas in xrEndFrame: the frame's views into the atlas and its
    // record into the queue.
    void TakeFrameViews() {
        if (viewsFrame_ == frameNo_) return;
        viewsFrame_ = frameNo_;
        if (framegenWanted_) FramegenInputs();
        frameAtlas_ = nullptr;
        frameOuterOnly_ = false;
        const char* why = nullptr;
        qvfr::quad::Views4 v;
        if (qvfr::quad::TakeViews(v, &why)) {
            frameAtlas_ = atlas_.Build(qvfr::gpu::Context(), v, frameUv_, &why);
            if (frameAtlas_) {
                SqvfrViews4Frame f = sqvfr::sized<SqvfrViews4Frame>();
                for (int e = 0; e < 2; ++e) {
                    std::memcpy(f.outerTan[e], v.eye[e].outerTan, sizeof(f.outerTan[e]));
                    std::memcpy(f.focusTan[e], v.eye[e].focusTan, sizeof(f.focusTan[e]));
                    f.turn[e][3] = 1;
                }
                Push(f);
                frameOuterOnly_ = v.outerOnly;
                const int32_t mv =
                    sqvfr_mod::MultiViewAnswer(true, static_cast<int>(qvfr::quad::MultiViewNow()), v.outerOnly);
                if (multiView_.exchange(mv) != mv && !offReported_) NoteState();
                if (v.outerOnly) ++outerOnly_;
                if (!recordLogged_) {
                    recordLogged_ = true;
                    qvfr::Log("Sim-QVFR: first frame record (frame %llu): L outer %.4f %.4f %.4f %.4f focus %.4f %.4f "
                              "%.4f %.4f",
                              (unsigned long long)frameNo_, f.outerTan[0][0], f.outerTan[0][1], f.outerTan[0][2],
                              f.outerTan[0][3], f.focusTan[0][0], f.focusTan[0][1], f.focusTan[0][2], f.focusTan[0][3]);
                }
            }
        }
        if (!frameAtlas_) {
            ++noViews_;
            if (why && std::strcmp(why, lastWhy_) != 0) {
                std::snprintf(lastWhy_, sizeof lastWhy_, "%s", why);
                qvfr::Log("Sim-QVFR: frame %llu goes out without an atlas (%s): the core sends the eyes whole",
                          (unsigned long long)frameNo_, why);
            }
        } else {
            lastWhy_[0] = 0;
        }
    }

    // The frame's generation inputs completed before the core reads them in this xrEndFrame (the library's frame ends
    // only at the next xrLocateViews), and whether the core is told it has vectors.
    void FramegenInputs() {
        qvfr::render::SubmitInputs();
        qvfr::fginputs::View l, r;
        const bool fresh = qvfr::fginputs::Get(0, l) && l.fresh && qvfr::fginputs::Get(1, r) && r.fresh;
        ++fgFrames_;
        if (fresh) ++fgFreshFrames_;
        if (!vectorsGate_.Note(fresh, qvfr::NowMs())) return;
        vectorsOn_ = vectorsGate_.On();
        const char* line = vectorsOn_ ? "ams2-qvfr: frame generation: the views' motion vectors come: Sim-QVFR may make "
                                        "the frames between"
                                      : "ams2-qvfr: frame generation: no motion vectors for 3 s (MSAA in the game, a menu "
                                        "or a load): Sim-QVFR keeps the game's full rate";
        Info(line);
        qvfr::Log("Sim-QVFR: %s (frame %llu)", line + 11, (unsigned long long)frameNo_);
    }

    void Push(const SqvfrViews4Frame& f) {
        std::lock_guard lock(recM_);
        dropped_ += records_.Push(frameNo_, f);
    }

    // The order of the core's calls in the first frames with an atlas, for the log.
    void Note(const char* what) {
        if (orderLeft_ <= 0) return;
        char part[64];
        std::snprintf(part, sizeof part, "%s%s(%lu)", order_.empty() ? "" : " ", what, GetCurrentThreadId());
        order_ += part;
    }
    void FlushOrder() {
        if (orderLeft_ > 0 && order_.find("atlas(") != std::string::npos && order_.find("atlas(none)") == std::string::npos) {
            --orderLeft_;
            qvfr::Log("Sim-QVFR: calls of frame %llu (thread): %s", (unsigned long long)frameNo_ - 1, order_.c_str());
        }
        order_.clear();
    }

    const SqvfrHost* host_;
    const sqvfr_mod::StandaloneProxy proxy_;

    // The standalone proxy is loaded and renders this launch itself.
    bool ProxyRenders() const { return !proxy_.path.empty() && !proxy_.passthrough; }

    sqvfr_mod::Upscaling card_;  // the card as the render thread applied it
    std::atomic<bool> upscalingOn_{false};  // card_.on, for the stats line on xrEndFrame's thread
    std::mutex cardM_;
    sqvfr_mod::Upscaling cardNew_;  // the reader thread's latest
    std::atomic<bool> threadStarted_{false}, cardOn_{false};
    sqvfr_mod::StatusLines status_;
    std::string startClock_;
    unsigned viewSizes_[4] = {};  // outer and focus as set up
    std::atomic<int32_t> multiView_{SQVFR_MULTI_VIEW_NONE};
    std::atomic<bool> gameTaaMissing_{false};  // the library found no TAA on the track while DLSS was on
    bool taaShown_ = false, dlss5Missing_ = false, fsrMissing_ = false;
    std::atomic<int> echoed_{0}, echoSkipped_{0};
    bool started_ = false;
    SqvfrLayout layout_{};
    sqvfr_mod::Crop crop_;  // the launch's view crop: the game renders it until its next start
    double scale_ = 1;
    sqvfr_mod::SessionSizes sizes_;
    bool setupDone_ = false;
    int session_ = 0;
    ID3D11Device* device_ = nullptr;  // referenced
    bool deviceGiven_ = false;
    bool inFrame_ = false, endMark_ = false;
    uint64_t frameNo_ = 0;
    sqvfr_mod::Atlas atlas_;
    std::mutex recM_;
    sqvfr_mod::RecordQueue<SqvfrViews4Frame> records_;
    uint64_t dropped_ = 0;
    float fov_[2][4] = {{-1, 1, 1, -1}, {-1, 1, 1, -1}};  // the eyes' tangents the game renders: left, right, up, down
    bool startFov_ = false;     // fov_ is the view set up at the start (the engine's), not this frame's
    bool viewChanged_ = false;  // the located view differs from it
    float gaze_[2][2] = {};                               // the latest box centres (tangents)
    uint64_t gazeFrame_ = 0;                              // the frame the last qvfr_set_gaze placed
    uint64_t gazeFrames_ = 0, gazeSamples_ = 0;
    double boxX_ = 1, boxY_ = 1;   // the focus box as shares of the eye's image
    float placedNdc_[2][2] = {};   // the box centres last placed
    bool placed_ = false;
    uint64_t boxJumps_ = 0;        // placements more than a quarter of the box off the last
    uint64_t evalsSeen_ = 0, leftSeen_ = 0;  // the upscaler's counts at the last stats line
    int eyesParallel_ = -1;  // -1 until the views had two rotations
    std::recursive_mutex fixM_;  // the reader: started and stopped on the session's thread, asked from any (also inside it)
    sqvfr::Fixation fixation_;
    bool fixOn_ = false, fixLogged_ = false;
    std::atomic<uint64_t> fixRequests_{0}, fixRefused_{0};
    bool rectsLogged_ = false, recordLogged_ = false, liveLogged_ = false, offReported_ = false;
    uint64_t viewsFrame_ = 0;  // the frame TakeFrameViews last ran in
    ID3D11Texture2D* frameAtlas_ = nullptr;
    float frameUv_[4][4] = {};
    bool frameOuterOnly_ = false;
    char lastWhy_[160] = "";
    uint64_t outerOnly_ = 0, noViews_ = 0;
    double statsT0_ = 0;
    qvfr::imgcheck::Counts checkSeen_;  // the image check's counts at the last stats line
    double gpuMs_[qvfr::gpu::kPhases] = {};
    uint32_t gpuN_[qvfr::gpu::kPhases] = {};
    std::string order_;
    int orderLeft_ = 3;
    bool framegenWanted_ = false;  // the core's frame generation asks for vectors this launch
    sqvfr_mod::VectorsGate vectorsGate_;
    std::atomic<bool> vectorsOn_{false};  // framegen_caps' answer (asked at xrWaitFrame)
    uint64_t fgFrames_ = 0, fgFreshFrames_ = 0;
    uint64_t fgAsked_[qvfr::fginputs::kViews] = {}, fgFresh_[qvfr::fginputs::kViews] = {};
};

}  // namespace

extern "C" __declspec(dllexport) const SqvfrMod* sqvfr_mod_entry(const SqvfrHost* host) {
    if (!host || host->abi != SQVFR_ABI_VERSION || !host->log)
        return nullptr;
    if (!host->gameId || std::strcmp(host->gameId, kGameId) != 0) {
        const std::string line = std::string("ams2-qvfr: refused: this process is the game '") +
                                 (host->gameId ? host->gameId : "") + "', the mod serves 'ams2' only";
        host->log(SQVFR_LOG_INFO, line.c_str());
        return nullptr;
    }
    static Ams2Qvfr mod(host);
    g_mod = &mod;
    static const SqvfrMod table = sqvfr::mod_table(mod, kGameId);
    return &table;
}
