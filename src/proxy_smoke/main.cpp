// qvfr_proxy_smoke: tests the openvr_api.dll proxy without the game.
//
// Loads proxy\openvr_api.dll (next to the exe) with LoadLibrary and calls the same exports as AMS2.
// The proxy writes its logs to smoke_home\ next to the exe (QVFR_HOME variable), not to proxy\qvfr\.
//
//   qvfr_proxy_smoke.exe              Background application: VR_Init, projection queries, VR_Shutdown
//                                     (does not take the HMD from other applications; needs SteamVR running)
//   qvfr_proxy_smoke.exe --scene 12   Scene application: 12 s of D3D11 frames (grey background) with Submit,
//                                     the benchmark starts by itself (auto_start_s=2, delay_s=1, duration_s=5)
//   --experiment focus|outer          sets [experiment] mode (size and projection replaced by the proxy)
//   --center X Y                      with --experiment: focus center tangents (center_x, center_y)
//   --fault N                         [test] fault_frames=N: a deliberate exception in the proxy diagnostics at frame N
//   --trace                           [trace] callers=1; after VR_Shutdown checks the caller stacks in the proxy log
//                                     (they start in this exe, no proxy frames, each unique stack once, hits counted)
//   --probe                           [quad] mode=probe; the scene clears a "final" texture per eye and copies it into
//                                     the Submit texture, like AMS2; after VR_Shutdown checks the probe lines in the log
//                                     (engine hooks off on this exe, D3D11 hooks on, the copy into Submit found, clears
//                                     counted). No Draw: an empty Draw costs several ms in the NVIDIA driver.
//   --quad                            [quad] mode=quad; after VR_Shutdown checks that nothing was hooked or patched
//                                     (the scan finds no engine values in this exe)
//   --framegen-mode off|auto|2x       with --scene: [framegen] mode; on the OpenVR path the frames then go out through
//                                     frame generation's presenter (framegen_vr.h)
//   --dlaa                            [dlaa] mode=dlaa; after VR_Shutdown checks that DLAA stayed off on this exe
//                                     (no engine or draw hooks, no faults)
//   --shots                           without SteamVR and without the proxy DLL: the proxy's shot module on synthetic
//                                     textures (staging copies, PNG files, pixel differences)
//   --quad-compose                    without SteamVR and without the proxy DLL: the proxy's composition module on
//                                     synthetic textures (pixels by region, also with the window in grid corners,
//                                     pipeline state restored)
//   --image-check                     without SteamVR and without the proxy DLL: the image check inside the composition
//                                     (focus matching outer, moved, uniform outer, black focus; the WARNING after a
//                                     mismatch in a row, the stats lines, the game's compute state restored)
//   --focus-geometry                  without SteamVR: focus window placement for a gaze point (Dream Air frusta)
//   --view-crop                       without SteamVR and without the proxy DLL: the size, the projection and the padded
//                                     eyes with a view crop, on a made-up headset and a WARP device (view_crop_smoke.cpp)
//   --focus-cull                      without SteamVR: focus culling's frustum block math on a synthetic engine block
//   --perf-wine                       without SteamVR: the performance overlay's Linux sources under Wine (/proc/stat,
//                                     amdgpu's files); outside Wine it passes without testing
//   --clones                          without SteamVR and without the proxy DLL: the proxy's clones module on fake engine
//                                     objects (learning, clones in the sets' sizes, swap of fields, sizes and bound
//                                     views, viewports, restore, leaks, destroy; focus or outer smaller)
//   --sun-fx                          without SteamVR and without the proxy DLL: the proxy's sun effects module (outer's
//                                     effect draws repeated into its accumulation, focus's replaced by the pass, at an
//                                     effect draw and at the anchor, module off) on a D3D11 device (sun_fx_smoke.cpp)
//   --mvr-vs                          without SteamVR and without the proxy DLL: the proxy's MVR vertex shader patch
//                                     (hook, NVAPI creation, image unchanged with MVR off, view 1 with MVR on, refusal)
//                                     on an NVIDIA D3D11 device (mvr_vs_smoke.cpp)
//   --mvr-ps                          without SteamVR and without the proxy DLL: the proxy's MVR pixel shader patch
//                                     (through the sun effects hook, kinds, image unchanged, refusal, layered GS count)
//                                     on an NVIDIA D3D11 device (mvr_ps_smoke.cpp)
//   --mvr-pass                        without SteamVR and without the proxy DLL: gate B7's test run (a fake task run
//                                     once more with MVR into two-slice copies, view 1 = the focus window in the corner
//                                     of slice 1 against the focus projection) on an NVIDIA D3D11 device
//                                     (mvr_pass_smoke.cpp)
//   --mvr-forward                     without SteamVR and without the proxy DLL: gate B9c's forward test (a fake
//                                     CPhase3Render with MVR, view 1 against focus's own forward pass; the patched VS
//                                     and PS, the copy-in of focus's clones) on an NVIDIA D3D11 device
//                                     (mvr_forward_smoke.cpp)
//   --four-views                      without SteamVR and without the proxy DLL: outer L's passes with outer and focus of
//                                     both eyes against each eye's own passes, and what ends them (four_views_smoke.cpp)
//   --part images|displays|velocity|forward-stops|stops|NAME  with --four-views: only the comparison of every layout, only the
//                                     cockpit displays, only outer R's velocity pass, only what ends the forward pass or the others, or only the
//                                     layouts whose name contains NAME
//   --instancing nvidia|amd           with --mvr-vs, --mvr-ps, --mvr-pass, --mvr-forward or --four-views: by instancing on the
//                                     first card of that vendor (NVIDIA: [mvr] mode=instancing, AMD: the default mode)
//   --mvr-motion                      without SteamVR and without the proxy DLL: the focus motion vectors from outer's
//                                     (B10) against a clip-space reference on a D3D11 device (mvr_motion_smoke.cpp)
//   --mvr-lock                        without SteamVR and without the proxy DLL: the MVR view switch with multithread
//                                     protection on and a second thread at the context (mvr_lock_smoke.cpp)
//   --framegen-warp                   without SteamVR and without the proxy DLL: the generated frame's picture on
//                                     a WARP device (framegen_warp_smoke.cpp)
//   --framegen-replay <file> [out]    without SteamVR and without the proxy DLL: the frames of a capture ([debug]
//                                     framegen_capture_key) through the warp again, against the next frames; BMP files
//                                     (framegen_replay.cpp)
//   --framegen-bench [focus] [out]    the warp's GPU time at a headset's eye size, on the system's GPU; the focus view
//                                     at that many times the eye's density (1.0); BMP files of the focus window
//   --framegen-inputs                 without SteamVR and without the proxy DLL: the frame generation inputs (vectors,
//                                     depth, jitter, freshness) and their check against images on a WARP device
//                                     (framegen_inputs_smoke.cpp)
//   --live-track-mesh [dir]           without SteamVR and without the proxy DLL: the live track section mesh fix on a
//                                     made-up hill and through its hooks on fake engine functions; with a folder also
//                                     on section meshes saved from a capture (live_track_mesh_smoke.cpp)
//   --far-plane                       without SteamVR and without the proxy DLL: the game's far plane from its camera
//                                     velocity pass and FSR's depth in metres (CSFsrDepth) on a WARP device
//                                     (far_plane_smoke.cpp)
//   --mirror-rate                     without SteamVR and without the proxy DLL: which frames draw the car's mirrors
//   --resolve-match                   without SteamVR and without the proxy DLL: a build of another SHA256 takes a
//                                     known build's table when the scan finds its values (resolve_match_smoke.cpp)
//   --vectorxr-switch                 without SteamVR and without the proxy DLL: VectorXR's own on and off switch from
//                                     its settings file (vectorxr_switch_smoke.cpp)
//   --dlaa-displays                   without SteamVR and without the proxy DLL: the displays pass after DLSS SR
//                                     (CSDisplays) against a CPU reference on a D3D11 device (dlaa_displays_smoke.cpp)
//   --eye-consts                      without SteamVR and without the proxy DLL: the probe that compares the two eyes'
//                                     constant buffers, on made-up eyes on a D3D11 device (eye_consts_smoke.cpp)
//   --windscreen-depth                without SteamVR and without the proxy DLL: the windscreen glass's depth
//                                     (CSDilate) against a CPU reference on a D3D11 device (windscreen_smoke.cpp)
//   --game-sharpen                    without SteamVR and without the proxy DLL: the game does not sharpen the focus while
//                                     the mod does, on a D3D11 device (game_sharpen_smoke.cpp)
//   --fixation-depth                  without SteamVR and without the proxy DLL: the scene depth for an entry's
//                                     convergence (fixation_depth.h) on a WARP device (fixation_smoke.cpp)
//   --samplers                        without SteamVR and without the proxy DLL: the sampler log's CreateSamplerState
//                                     hook on a WARP device (distinct descriptions, negative bias; samplers_smoke.cpp)
//                                     and the mip bias test's PSSetSamplers hook (variants per setting and eye group)
//   --context-hooks                   without SteamVR: the D3D11 context hooks on a WARP device while its multithread
//                                     protection goes on and off (each call seen once; context_hooks_smoke.cpp)
//   --cpu-profile                     without SteamVR and without the proxy DLL: the sampling CPU profiler on threads of
//                                     known work, one of them loading and freeing a DLL (cpu_profile_smoke.cpp)
//   --protect                         before --clones, --sun-fx, --taa-fix, --samplers, --mvr-ps, --mvr-pass or
//                                     --mvr-forward: the test runs with that protection on
//   --ngx-log                         without SteamVR: the NGX log filter on lines from a game session (ngx_log.h)
//   --jitter-seq                      without SteamVR: the DLSS jitter sequences (jitter_seq.h) against the engine's
//                                     table and NVIDIA's phase counts (jitter_seq_smoke.cpp)
//   --nr-bridge                       without SteamVR and without the proxy DLL: the NR bridge (D3D11 -> D3D12 -> D3D11
//                                     passthrough) on two focus-sized images, bit for bit (nr_bridge_smoke.cpp)
//   --panel                           without SteamVR and without the proxy DLL: the tuning panel's picture (RmlUi on
//                                     D3D11), its redraws and the game's state around it (panel_smoke.cpp)
//   --perf-overlay                    without SteamVR and without the proxy DLL: the performance overlay's picture
//                                     from synthetic values (perf_overlay_smoke.cpp; QVFR_PERF_BMP=<prefix> saves it)
//   --xr-gaze-layers                  without SteamVR: which implicit OpenXR layers move below ours (test manifests)
//   --gaze-sync                       without SteamVR and without the proxy DLL: when the layer syncs for the gaze, on
//                                     made-up runtimes (gaze_sync_smoke.cpp)
//   --gaze-thread                     without SteamVR and without the proxy DLL: the gaze lookup on its own thread
//                                     (gaze_thread_smoke.cpp)
//   --cpu-isolation                   without SteamVR and without the proxy DLL: the render thread's own core, set and
//                                     taken back on this process (cpu_isolation_smoke.cpp)
//   --xr-layer                        without SteamVR: the proxy DLL as an OpenXR API layer between a fake loader and a
//                                     fake runtime (extension, gaze set in attach and sync, own sync, gaze, 2 sessions)
//   --framegen                        without SteamVR: frame generation ([framegen]): its timing, the module and the
//                                     proxy DLL's layer against fake runtimes (framegen_smoke.cpp)
//   --framegen-openvr <openvr_api.dll> <csv> <s> {off|2x|auto <cpu ms> <gpu ms>}...   the same on the OpenVR path
//                                     with SteamVR (framegen_openvr_headset.cpp)
//   --framegen-headset <loader> <csv> <s> {off|2x|auto <cpu ms> <gpu ms>}...   on the headset's OpenXR runtime, with a
//                                     made-up game (framegen_headset.cpp)
//   --openxr-path                     [runtime] path=openxr with the Valve DLL as the backend: loader environment,
//                                     layer manifest, backend path (needs no SteamVR running)
//   --passthrough                     started by Sim-QVFR's launcher (SIM_QVFR_INI): OpenComposite whatever path says,
//                                     the backend's own interfaces, no layer; without it path's backend; OpenComposite
//                                     missing (a stand-in backend in smoke_fake\, each case in a process of its own)
//   --openxr                          [runtime] path=openxr for the other modes (with --scene: the scene through
//                                     OpenComposite in proxy/qvfr/opencomposite/, the system's OpenXR runtime, our layer)
//   --openxr-nolayer                  the same without our OpenXR layer (openxr_layer=0), for A/B
// smoke_home\qvfr.ini is rewritten on every run, so options never leak from one run into the next.

#include <windows.h>
#include <d3d11.h>
#include <d3d11_1.h>

#include <openvr.h>  // 0.9.12; functions are taken through GetProcAddress

#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "smoke_device.h"
#include "clones.h"
#include "mvr_pass.h"
#include "sr_cb.h"
#include "sr_probe.h"
#include "common.h"
#include "dlaa.h"
#include "ini_config.h"
#include "compose.h"
#include "view_crop.h"

int RunSunFx();  // sun_fx_smoke.cpp
bool g_smokeInstancing = false;  // smoke_device.h
const char* g_smokePart = "";    // smoke_device.h
bool g_smokeFourInstances = false;  // smoke_device.h
bool g_smokeProtect = false;     // smoke_device.h
UINT g_smokeVendor = 0;
int RunMvrVs();  // mvr_vs_smoke.cpp
int RunMvrPs();  // mvr_ps_smoke.cpp
int RunPsPatchDir(const char* dir);  // mvr_ps_smoke.cpp (B20 K4)
int RunMvrPass();  // mvr_pass_smoke.cpp
int RunMvrForward();  // mvr_forward_smoke.cpp
int RunFourViewsSmoke();  // four_views_smoke.cpp
int RunTaaFix();  // taa_fix_smoke.cpp
int RunEyeConsts();  // eye_consts_smoke.cpp
int RunJitterSeq();  // jitter_seq_smoke.cpp
int RunMvrMotion();  // mvr_motion_smoke.cpp
int RunMvrLock();    // mvr_lock_smoke.cpp
int RunFramegenInputs();  // framegen_inputs_smoke.cpp
int RunFramegenWarp();  // framegen_warp_smoke.cpp
int RunViewCrop();      // view_crop_smoke.cpp
int RunFramegenHeadset(int argc, char** argv);  // framegen_headset.cpp
int RunFramegenOpenVr(int argc, char** argv);   // framegen_openvr_headset.cpp
int RunFramegenReplay(const char* file, const char* outFolder);  // framegen_replay.cpp
int RunFramegenBench(float focusMultiplier, const char* outFolder);
int RunFarPlane();  // far_plane_smoke.cpp
int RunMirrorRate();  // mirror_rate_smoke.cpp
int RunVectorXrSwitch(const std::filesystem::path& home);  // vectorxr_switch_smoke.cpp
int RunResolveMatch();  // resolve_match_smoke.cpp
int RunLiveTrackMesh(const char* dir);  // live_track_mesh_smoke.cpp
int RunDlaaDisplays();  // dlaa_displays_smoke.cpp
bool CheckGlassDepth(ID3D11Device*, ID3D11DeviceContext*, bool);
bool GlassDepthIs(ID3D11Device*, ID3D11DeviceContext*, ID3D11DepthStencilView*, float);
int RunWindscreenDepth();  // windscreen_smoke.cpp
int RunGameSharpen();      // game_sharpen_smoke.cpp
int RunFixationDepth();    // fixation_smoke.cpp
int RunSrCarry();       // sr_carry_smoke.cpp
int RunNrBridge();   // nr_bridge_smoke.cpp
int RunSamplers();   // samplers_smoke.cpp
int RunContextHooks();  // context_hooks_smoke.cpp
int RunNgxLog();     // samplers_smoke.cpp
int RunCpuProfile(const std::filesystem::path& home);  // cpu_profile_smoke.cpp
int RunPanel();      // panel_smoke.cpp
int RunPerfOverlay();  // perf_overlay_smoke.cpp
#include "focus_cull.h"
#include "focus_geometry.h"
#include "fwd_rec.h"
#include "hook_prof.h"
#include "hooks.h"
#include "image_check.h"
#include "live_cfg.h"
#include "shots.h"
#include "xr_smoke.h"

namespace fs = std::filesystem;

int RunPerfWine();  // perf_wine_smoke.cpp

namespace {

using InitFn = vr::IVRSystem*(VR_CALLTYPE*)(vr::EVRInitError*, vr::EVRApplicationType);
using ShutdownFn = void(VR_CALLTYPE*)();
using CompositorFn = vr::IVRCompositor*(VR_CALLTYPE*)();
using OverlayFn = vr::IVROverlay*(VR_CALLTYPE*)();
using ErrFn = const char*(VR_CALLTYPE*)(vr::EVRInitError);
using GenericFn = void*(VR_CALLTYPE*)(const char*, vr::EVRInitError*);

fs::path ExeDir() {
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return fs::path(buf).parent_path();
}

const char kSceneIni[] =
    "[proxy]\nwrap=1\n[log]\nwarning_box=0\nfirst_calls=2\nstats_interval_s=5\n[timing]\ncsv_always=1\n"
    "[benchmark]\nmodifier=0xA3\nkey=0x78\ndelay_s=1\nduration_s=5\nfreeze_pose=1\nbeep=0\nauto_start_s=2\n[gaze]\nread=1\n";
// warning_box=0: the smoke exe is never AMS2AVX.exe, so quad runs always have a serious finding (checked in the log).
const char kBackgroundIni[] = "[proxy]\nwrap=1\n[log]\nwarning_box=0\n";

int RunScene(vr::IVRSystem* sys, vr::IVRCompositor* comp, vr::IVROverlay* ov, double seconds, bool probe) {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev,
                                 nullptr, &ctx))) {
        printf("D3D11CreateDevice failed\n");
        return 1;
    }
    // Like AMS2: textures of exactly the size the proxy returns, R8G8B8A8_TYPELESS with GENERATE_MIPS, typed RTV.
    uint32_t w = 0, h = 0;
    sys->GetRecommendedRenderTargetSize(&w, &h);
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
    d.SampleDesc.Count = 1;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    d.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    D3D11_RENDER_TARGET_VIEW_DESC rv{};
    rv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    ID3D11Texture2D* tex[2] = {};
    ID3D11Texture2D* final[2] = {};  // --probe: the eye image is drawn here and copied into the Submit texture
    ID3D11RenderTargetView* rtv[2] = {};
    for (int e = 0; e < 2; ++e) {
        ID3D11Texture2D*& target = probe ? final[e] : tex[e];
        if ((probe && FAILED(dev->CreateTexture2D(&d, nullptr, &tex[e]))) ||
            FAILED(dev->CreateTexture2D(&d, nullptr, &target)) || FAILED(dev->CreateRenderTargetView(target, &rv, &rtv[e]))) {
            printf("Cannot create the eye textures\n");
            return 1;
        }
    }
    // An overlay like "HUD Overlay" in AMS2: texture, width, alpha and transform every frame.
    vr::VROverlayHandle_t ovh = vr::k_ulOverlayHandleInvalid;
    if (ov) ov->CreateOverlay("qvfr.smoke", "Smoke HUD", &ovh);
    printf("Scene: %u x %u per eye for %.0f s, overlay 0x%llX\n", w, h, seconds, (unsigned long long)ovh);
    auto t0 = std::chrono::steady_clock::now();
    int frames = 0;
    while (std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count() < seconds) {
        vr::TrackedDevicePose_t poses[vr::k_unMaxTrackedDeviceCount];
        comp->WaitGetPoses(poses, vr::k_unMaxTrackedDeviceCount, nullptr, 0);
        for (int e = 0; e < 2; ++e) {
            const float c[4] = {0.25f, 0.25f, 0.28f, 1.0f};
            ctx->ClearRenderTargetView(rtv[e], c);
            if (probe) ctx->CopyResource(tex[e], final[e]);
            vr::Texture_t t{tex[e], vr::API_DirectX, vr::ColorSpace_Gamma};
            comp->Submit((vr::EVREye)e, &t, nullptr, vr::Submit_Default);
        }
        if (ovh != vr::k_ulOverlayHandleInvalid) {
            vr::HmdMatrix34_t m = {{{1, 0, 0, 0}, {0, 1, 0, 1.0f}, {0, 0, 1, -1.5f - 0.0001f * frames}}};
            vr::Texture_t t{tex[frames & 1], vr::API_DirectX, vr::ColorSpace_Gamma};
            ov->SetOverlayTexture(ovh, &t);
            ov->SetOverlayWidthInMeters(ovh, 0.5f);
            ov->SetOverlayAlpha(ovh, frames < 20 ? frames / 20.0f : 1.0f);
            ov->SetOverlayTransformAbsolute(ovh, vr::TrackingUniverseStanding, &m);
            ov->ShowOverlay(ovh);
        }
        ctx->Flush();
        ++frames;
    }
    if (ovh != vr::k_ulOverlayHandleInvalid) ov->DestroyOverlay(ovh);
    printf("Frames: %d\n", frames);
    for (int e = 0; e < 2; ++e) {
        rtv[e]->Release();
        tex[e]->Release();
        if (final[e]) final[e]->Release();
    }
    ctx->Release();
    dev->Release();
    return 0;
}

// Newest proxy log in smoke_home\logs.
fs::path NewestLog(const fs::path& dir) {
    fs::path best;
    fs::file_time_type bestTime{};
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (e.path().extension() != L".log") continue;
        auto t = e.last_write_time(ec);
        if (best.empty() || t > bestTime) {
            best = e.path();
            bestTime = t;
        }
    }
    return best;
}

// Reads "Caller stack <method> #<n> (...): <frames>" and "Caller stacks <method> (session total): #1 <hits>, ..." lines.
int CheckTrace(const fs::path& logDir) {
    fs::path log = NewestLog(logDir);
    std::ifstream in(log);
    if (!in) {
        printf("Trace check FAILED: no proxy log in %ls\n", logDir.c_str());
        return 3;
    }
    const std::string kStack = "Caller stack ", kTotal = "Caller stacks ", kSelf = "qvfr_proxy_smoke.exe+";
    std::set<std::string> seen;
    int stacks = 0, fromSmoke = 0, withProxy = 0, duplicates = 0, totals = 0, counted = 0;
    std::string line;
    while (std::getline(in, line)) {
        size_t p = line.find(kStack);
        size_t colon = line.find("): ", p);
        if (p != std::string::npos && colon != std::string::npos) {
            std::string method = line.substr(p + kStack.size(), line.find(" #", p) - p - kStack.size());
            std::string frames = line.substr(colon + 3);
            ++stacks;
            if (frames.compare(0, kSelf.size(), kSelf) == 0) ++fromSmoke;
            if (frames.find("openvr_api.dll+") != std::string::npos) ++withProxy;
            if (!seen.insert(method + "|" + frames).second) ++duplicates;
        }
        p = line.find(kTotal);
        if (p != std::string::npos && line.find("(session total)", p) != std::string::npos) {
            ++totals;
            // A stack hit more than once was counted, not logged again.
            for (size_t h = line.find('#', p); h != std::string::npos; h = line.find('#', h + 1)) {
                size_t sp = line.find(' ', h);
                if (sp != std::string::npos && atoi(line.c_str() + sp + 1) > 1) ++counted;
            }
        }
    }
    bool ok = stacks > 0 && fromSmoke > 0 && !withProxy && !duplicates && totals > 0 && counted > 0;
    printf("Trace check %s: %d caller stacks (%d starting in qvfr_proxy_smoke.exe), %d with proxy frames, %d duplicates, "
           "%d session totals, %d stacks hit more than once (%ls)\n",
           ok ? "OK" : "FAILED", stacks, fromSmoke, withProxy, duplicates, totals, counted, log.filename().c_str());
    return ok ? 0 : 3;
}

// Probe lines: engine hooks off on this exe, D3D11 hooks installed, a copy into each eye's Submit texture,
// stats with immediate context clears (one ClearRenderTargetView per eye and frame in the scene).
int CheckProbe(const fs::path& logDir) {
    fs::path log = NewestLog(logDir);
    std::ifstream in(log);
    if (!in) {
        printf("Probe check FAILED: no proxy log in %ls\n", logDir.c_str());
        return 4;
    }
    bool engineOff = false, d3d = false, intoLeft = false, intoRight = false, total = false, faults = false;
    double clears = 0;
    std::string line;
    while (std::getline(in, line)) {
        engineOff |= line.find("Probe: engine hooks off") != std::string::npos;
        d3d |= line.find("Probe: D3D11 hooks installed") != std::string::npos;
        intoLeft |= line.find("into Submit texture of the left eye") != std::string::npos;
        intoRight |= line.find("into Submit texture of the right eye") != std::string::npos;
        faults |= line.find("exception") != std::string::npos && line.find("probe") != std::string::npos;
        size_t p = line.find("Probe stats (session total)");
        size_t q = line.find("clears ", p);
        if (p != std::string::npos && q != std::string::npos) {
            total = true;
            clears = atof(line.c_str() + q + strlen("clears "));
        }
    }
    bool ok = engineOff && d3d && intoLeft && intoRight && total && clears >= 1.5 && !faults;
    printf("Probe check %s: engine hooks off %d, D3D11 hooks %d, copy into Submit left %d right %d, session stats %d "
           "(%.2f immediate clears per frame, expected about 2), probe faults %d (%ls)\n",
           ok ? "OK" : "FAILED", engineOff, d3d, intoLeft, intoRight, total, clears, faults, log.filename().c_str());
    return ok ? 0 : 4;
}

// Quad mode on a foreign exe: the scan finds no engine values, so no engine hook and no builder patch.
int CheckQuad(const fs::path& logDir) {
    fs::path log = NewestLog(logDir);
    std::ifstream in(log);
    if (!in) {
        printf("Quad check FAILED: no proxy log in %ls\n", logDir.c_str());
        return 5;
    }
    bool settings = false, notSupported = false, hooked = false, faults = false, size = false, resized = false;
    // M8.5: the default preset, the serious finding about the exe (log only with warning_box=0), the Detected block.
    bool preset = false, exeWarning = false, boxOff = false, detected = false, detectedGame = false;
    std::string line;
    while (std::getline(in, line)) {
        settings |= line.find("Settings: [quad] mode=quad") != std::string::npos;
        notSupported |= line.find("Quad: off on this game build") != std::string::npos;
        hooked |= line.find("Quad: engine hooks installed") != std::string::npos ||
                  line.find("builder patch applied") != std::string::npos;
        faults |= line.find("in quad mode") != std::string::npos;
        // Without the focus groups the game must keep the SteamVR size.
        size |= line.find("IVRSystem::GetRecommendedRenderTargetSize = ") != std::string::npos;
        resized |= line.find("quad focus size") != std::string::npos ||
                   line.find("size returned to the game") != std::string::npos;
        preset |= line.find("Settings: [quad] preset=balanced (peripheral_multiplier 0.50, focus section 0.35 x 0.35, "
                            "fixed section 0.50 x 0.45)") != std::string::npos;
        exeWarning |= line.find("WARNING: This qvfr_proxy_smoke.exe build is not one the mod was checked on") !=
                      std::string::npos;
        boxOff |= line.find("Warning box: off ([log] warning_box=0), 1 serious finding(s)") != std::string::npos;
        detected |= line.find("] Detected (") != std::string::npos;
        detectedGame |= line.find("  Game: qvfr_proxy_smoke.exe, unverified build") != std::string::npos &&
                        line.find("quad views off") != std::string::npos;
    }
    bool ok = settings && notSupported && !hooked && !faults && size && !resized && preset && exeWarning && boxOff &&
              detected && detectedGame;
    printf("Quad check %s: settings %d, off on this game build %d, hooks or patch %d, faults %d, size logged %d, size "
           "replaced %d, preset %d, exe warning %d, box off %d, Detected block %d with the game line %d (%ls)\n",
           ok ? "OK" : "FAILED", settings, notSupported, hooked, faults, size, resized, preset, exeWarning, boxOff,
           detected, detectedGame, log.filename().c_str());
    return ok ? 0 : 5;
}

int CheckDlaa(const fs::path& logDir) {
    fs::path log = NewestLog(logDir);
    std::ifstream in(log);
    if (!in) {
        printf("DLAA check FAILED: no proxy log in %ls\n", logDir.c_str());
        return 6;
    }
    bool settings = false, off = false, hooked = false, faults = false;
    std::string line;
    while (std::getline(in, line)) {
        settings |= line.find("Settings: [dlaa] mode=dlaa") != std::string::npos;
        // A proxy without the DLSS SDK says so instead of checking the exe.
        off |= line.find("DLAA: off on this game build") != std::string::npos ||
               line.find("DLAA: this proxy was built without the NVIDIA DLSS SDK") != std::string::npos;
        hooked |= line.find("DLAA: engine hooks installed") != std::string::npos ||
                  line.find("DLAA: D3D11 draw hooks") != std::string::npos;
        faults |= line.find("in DLAA") != std::string::npos;
    }
    bool ok = settings && off && !hooked && !faults;
    printf("DLAA check %s: settings %d, off on this exe %d, hooks %d, faults %d (%ls)\n", ok ? "OK" : "FAILED",
           settings, off, hooked, faults, log.filename().c_str());
    return ok ? 0 : 6;
}

// PNG width and height from the IHDR chunk.
bool PngSize(const fs::path& p, uint32_t& w, uint32_t& h) {
    std::ifstream f(p, std::ios::binary);
    unsigned char b[24] = {};
    if (!f.read((char*)b, sizeof(b)) || memcmp(b + 12, "IHDR", 4) != 0) return false;
    w = (uint32_t)b[16] << 24 | (uint32_t)b[17] << 16 | (uint32_t)b[18] << 8 | b[19];
    h = (uint32_t)b[20] << 24 | (uint32_t)b[21] << 16 | (uint32_t)b[22] << 8 | b[23];
    return true;
}

// The shot module on its own: four textures like the four views (outer_l == focus_l, focus_r differs from outer_r
// in a 16 x 16 block, one image in R10G10B10A2), a focus window (outer_l's 256 x 192 rectangle at (200, 150), each
// pixel repeated 2 x 2), then the log lines and the PNG files it writes.
int RunShots(const fs::path& home) {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev,
                                 nullptr, &ctx))) {
        printf("D3D11CreateDevice failed\n");
        return 1;
    }
    const UINT w = 1024, h = 768;
    static const char* const names[] = {"outer_l", "outer_r", "focus_l", "focus_r", "tonemap", "focus_window",
                                        "hdr16",   "hdr11"};
    static const qvfr::shots::Pair pairs[] = {{2, 0, "focus L vs outer L"},
                                              {3, 1, "focus R vs outer R"},
                                              {0, 1, "outer L vs outer R"},
                                              {5, 0, "window vs outer L", 200, 150, 256, 192}};
    constexpr int kImages = 8;
    std::vector<uint32_t> px((size_t)w * h);
    ID3D11Texture2D* tex[kImages] = {};
    // HDR formats (M7.4 dump): RGBA16F (1, 0.5, 0) with one NaN pixel, R11G11B10 all 1.0; 64 x 64.
    {
        std::vector<uint16_t> h16(64 * 64 * 4);
        for (size_t p = 0; p < 64 * 64; ++p) {
            h16[p * 4 + 0] = p == 0 ? 0x7E00 : 0x3C00;
            h16[p * 4 + 1] = 0x3800;
            h16[p * 4 + 2] = 0;
            h16[p * 4 + 3] = 0x3C00;
        }
        std::vector<uint32_t> r11(64 * 64, 0x3C0u | (0x3C0u << 11) | (0x1E0u << 22));
        const DXGI_FORMAT fmts[2] = {DXGI_FORMAT_R16G16B16A16_FLOAT, DXGI_FORMAT_R11G11B10_FLOAT};
        const void* data[2] = {h16.data(), r11.data()};
        const UINT pitch[2] = {64 * 8, 64 * 4};
        for (int k = 0; k < 2; ++k) {
            D3D11_TEXTURE2D_DESC d{};
            d.Width = d.Height = 64;
            d.MipLevels = d.ArraySize = 1;
            d.Format = fmts[k];
            d.SampleDesc.Count = 1;
            d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA init{data[k], pitch[k], 0};
            if (FAILED(dev->CreateTexture2D(&d, &init, &tex[6 + k]))) {
                printf("Cannot create the HDR shot textures\n");
                return 1;
            }
        }
    }
    for (int i = 0; i < 6; ++i) {
        const UINT iw = i == 5 ? w / 2 : w, ih = i == 5 ? h / 2 : h;
        for (UINT y = 0; y < ih; ++y)
            for (UINT x = 0; x < iw; ++x) {
                UINT u = i == 5 ? 200 + x / 2 : x, v = i == 5 ? 150 + y / 2 : y;  // outer_l pixel shown here
                uint32_t r = u * 255 / w, g = v * 255 / h, b = (i == 1 || i == 3) ? 200 : 40;
                if (i == 3 && x >= 500 && x < 516 && y >= 300 && y < 316) r = (r + 128) % 256;
                px[(size_t)y * iw + x] = i == 4 ? (r << 2) | (g << 12) | (b << 22) | (3u << 30)
                                                : r | g << 8 | b << 16 | 0xFF000000u;
            }
        D3D11_TEXTURE2D_DESC d{};
        d.Width = iw;
        d.Height = ih;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = i == 4 ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_TYPELESS;
        d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{px.data(), iw * 4, 0};
        if (FAILED(dev->CreateTexture2D(&d, &init, &tex[i]))) {
            printf("Cannot create the shot textures\n");
            return 1;
        }
    }
    double t0 = qvfr::NowMs();
    bool begun = qvfr::shots::Begin(names, kImages, pairs, 4);
    bool again = qvfr::shots::Begin(names, kImages, pairs, 4);  // refused while the first shot is active
    int grabbed = 0;
    for (int i = 0; i < kImages; ++i) grabbed += qvfr::shots::Grab(ctx, tex[i], i);
    qvfr::shots::End(ctx);
    // The worker writes the files; Begin succeeds again once it is done.
    bool done = false;
    while (!done && qvfr::NowMs() - t0 < 30000) {
        Sleep(100);
        if (qvfr::shots::Begin(names, 0, nullptr, 0)) {
            qvfr::shots::Cancel();
            done = true;
        }
    }
    for (ID3D11Texture2D* t : tex) t->Release();
    ctx->Release();
    dev->Release();

    fs::path newest;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(home / L"shots", ec))
        if (e.is_directory() && (newest.empty() || e.path().filename() > newest.filename())) newest = e.path();
    int pngs = 0, halfSize = 0;
    for (int i = 0; i < kImages; ++i) {
        uint32_t pw = 0, ph = 0;
        if (PngSize(newest / (std::string(names[i]) + ".png"), pw, ph)) {
            ++pngs;
            halfSize += i >= 6 ? pw == 32 && ph == 32 : i == 5 ? pw == w / 4 && ph == h / 4 : pw == w / 2 && ph == h / 2;
        }
    }
    std::ifstream in(NewestLog(home / L"logs"));
    std::string line;
    bool same = false, differs = false, parallax = false, window = false, hdr16 = false, hdr11 = false;
    while (std::getline(in, line)) {
        hdr16 |= line.find("hdr16 (64 x 64 fmt 10): values 0..1, NaN or infinity in 1 pixels") != std::string::npos;
        hdr11 |= line.find("hdr11 (64 x 64 fmt 26): values 1..1, NaN or infinity in 0 pixels") != std::string::npos;
        window |= line.find("window vs outer L: mean abs difference 0.000 (0..255), max 0,") != std::string::npos &&
                  line.find("256.0 x 192.0 pixels at (200.0, 150.0)") != std::string::npos;
        same |= line.find("focus L vs outer L: mean abs difference 0.000 (0..255), max 0,") != std::string::npos;
        differs |= line.find("focus R vs outer R:") != std::string::npos &&
                   line.find("> 32: 0.033%") != std::string::npos;  // 256 of 786432 pixels
        parallax |= line.find("outer L vs outer R:") != std::string::npos &&
                    line.find("max 0,") == std::string::npos;
    }
    bool ok = begun && !again && grabbed == kImages && done && pngs == kImages && halfSize == kImages && same &&
              differs && parallax && window && hdr16 && hdr11;
    printf("Shots check %s: begin %d, second begin refused %d, grabbed %d, writer done %d (%.1f s), PNG %d (half size %d) in "
           "%ls, diffs: identical %d, block %d, different %d, focus window %d, HDR values RGBA16F %d R11G11B10 %d\n",
           ok ? "OK" : "FAILED", begun, !again, grabbed, done, (qvfr::NowMs() - t0) / 1000.0, pngs, halfSize,
           newest.c_str(), same, differs, parallax, window, hdr16, hdr11);
    return ok ? 0 : 6;
}

// The composition module on its own: a constant outer and a patterned focus (without shader resource binding, so the
// copy path runs) into a 1024 x 768 grid, both eyes, twice. Checks the pixels by region (focus 1:1 inside the blend
// band, outer in the margin and outside the window, between the two in the feather band) and that the pipeline
// state set before the draw is back afterwards.
int RunCompose() {
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    // With the debug layer (Graphics Tools) when installed: its warnings (binding hazards, state) fail the check.
    bool debugLayer = SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_DEBUG,
                                                  nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx));
    if (!debugLayer && FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                                D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        printf("D3D11CreateDevice failed\n");
        return 1;
    }
    ID3D11InfoQueue* info = nullptr;
    if (debugLayer) dev->QueryInterface(__uuidof(ID3D11InfoQueue), (void**)&info);
    // Pre-M7 edge curve first (margin, then feather from 0 to full focus); the mbucchia curve and a focus texture
    // larger than its window below.
    qvfr::compose::Layout l;
    l.gridW = 1024;
    l.gridH = 768;
    l.outerW = l.focusTexW = l.focusW = 512;
    l.outerH = l.focusTexH = l.focusH = 384;
    l.x0 = 300;
    l.y0 = 200;
    l.marginPx = 8;
    l.legacyEdge = true;
    l.featherPx = 32;
    const uint32_t outerPx = 0xFF967D32u;  // r 50, g 125, b 150
    const uint32_t flatPx = 0xFFC04020u;   // the supersampled focus: one color, so bilinear reads it exactly
    auto focusPx = [](uint32_t x, uint32_t y) {
        return ((x * 7) & 255) | ((y * 13) & 255) << 8 | (((x ^ y) * 5) & 255) << 16 | 0xFF000000u;
    };
    std::vector<uint32_t> px;
    auto make = [&](uint32_t w, uint32_t h, auto pixel, UINT bind, ID3D11Texture2D** t) {
        px.assign((size_t)w * h, 0);
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x) px[(size_t)y * w + x] = pixel(x, y);
        D3D11_TEXTURE2D_DESC d{};
        d.Width = w;
        d.Height = h;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
        d.SampleDesc.Count = 1;
        d.BindFlags = bind;
        D3D11_SUBRESOURCE_DATA init{px.data(), w * 4, 0};
        return SUCCEEDED(dev->CreateTexture2D(&d, &init, t));
    };
    auto plain = [&](uint32_t, uint32_t) { return outerPx; };
    auto flat = [&](uint32_t, uint32_t) { return flatPx; };
    ID3D11Texture2D *outer = nullptr, *focus = nullptr, *focusBig = nullptr, *dummy = nullptr;
    ID3D11RenderTargetView* dummyRtv = nullptr;
    const UINT rtSrv = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    bool made = make(512, 384, plain, rtSrv, &outer) && make(512, 384, focusPx, D3D11_BIND_RENDER_TARGET, &focus) &&
                make(768, 576, flat, rtSrv, &focusBig) && make(512, 384, plain, D3D11_BIND_RENDER_TARGET, &dummy);
    D3D11_RENDER_TARGET_VIEW_DESC rv{};
    rv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    made = made && SUCCEEDED(dev->CreateRenderTargetView(dummy, &rv, &dummyRtv));
    if (!made) {
        printf("Cannot create the composition test textures\n");
        return 1;
    }
    // The "game" state: one render target, a viewport and a triangle strip.
    const D3D11_VIEWPORT gameVp = {1, 2, 300, 200, 0, 1};
    ctx->OMSetRenderTargets(1, &dummyRtv, nullptr);
    ctx->RSSetViewports(1, &gameVp);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    ID3D11Texture2D* out[2] = {};
    for (int round = 0; round < 2; ++round)
        for (int e = 0; e < 2; ++e) out[e] = qvfr::compose::Draw(ctx, e, outer, focus, l);
    ID3D11RenderTargetView* rtvAfter = nullptr;
    ctx->OMGetRenderTargets(1, &rtvAfter, nullptr);
    D3D11_VIEWPORT vpAfter{};
    UINT nvp = 1;
    ctx->RSGetViewports(&nvp, &vpAfter);
    D3D11_PRIMITIVE_TOPOLOGY topoAfter{};
    ctx->IAGetPrimitiveTopology(&topoAfter);
    bool stateOk = rtvAfter == dummyRtv && nvp == 1 && !memcmp(&vpAfter, &gameVp, sizeof(gameVp)) &&
                   topoAfter == D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
    if (rtvAfter) rtvAfter->Release();

    // Read back the left eye and check each pixel by its zone (outer, blend band, focus shown exactly); then the same
    // with the window in two corners of the grid (M5: the window follows the gaze up to the frustum edge), with the
    // mbucchia curve, and with a focus texture larger than its window (read bilinearly).
    uint64_t inner = 0, innerBad = 0, outside = 0, outsideBad = 0, band = 0, bandBad = 0;
    bool readOk = out[0] && out[1] && out[0] != out[1];
    D3D11_TEXTURE2D_DESC od{};
    if (readOk) out[0]->GetDesc(&od);
    // 0 = outer, 1 = blend band, 2 = focus; pixel center (qx, qy) in window pixels.
    auto zone = [](const qvfr::compose::Layout& w, float qx, float qy) {
        const float m = w.marginPx;
        if (w.legacyEdge) {
            const float d = std::min(std::min(qx, w.focusW - qx), std::min(qy, w.focusH - qy));
            return d >= m + w.featherPx ? 2 : d <= m ? 0 : 1;
        }
        const float ux = (qx - m) / (w.focusW - 2 * m), uy = (qy - m) / (w.focusH - 2 * m);
        if (ux <= 0 || ux >= 1 || uy <= 0 || uy >= 1) return 0;
        const float a = w.smoothen, eps = 1e-4f;
        if (a <= 0) return 2;
        return ux >= a + eps && ux <= 1 - a - eps && uy >= a + eps && uy <= 1 - a - eps ? 2 : 1;
    };
    auto checkPixels = [&](ID3D11Texture2D* tex, const qvfr::compose::Layout& w, bool bigFocus) {
        if (!tex) return false;
        D3D11_TEXTURE2D_DESC s = od;
        s.Usage = D3D11_USAGE_STAGING;
        s.BindFlags = 0;
        s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D* staging = nullptr;
        D3D11_MAPPED_SUBRESOURCE m{};
        bool mapped = false;
        if (SUCCEEDED(dev->CreateTexture2D(&s, nullptr, &staging))) {
            ctx->CopyResource(staging, tex);
            if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
                mapped = true;
                auto near1 = [](uint32_t a, uint32_t b) {
                    for (int c = 0; c < 24; c += 8)
                        if (std::abs((int)((a >> c) & 255) - (int)((b >> c) & 255)) > 1) return false;
                    return true;
                };
                auto between = [](uint32_t v, uint32_t a, uint32_t b) {
                    for (int c = 0; c < 24; c += 8) {
                        int x = (v >> c) & 255, p = (a >> c) & 255, q = (b >> c) & 255;
                        if (x < std::min(p, q) - 1 || x > std::max(p, q) + 1) return false;
                    }
                    return true;
                };
                for (uint32_t y = 0; y < od.Height; ++y) {
                    const uint32_t* row = (const uint32_t*)((const uint8_t*)m.pData + (size_t)y * m.RowPitch);
                    for (uint32_t x = 0; x < od.Width; ++x) {
                        const uint32_t v = row[x];
                        const float qx = x + 0.5f - w.x0, qy = y + 0.5f - w.y0;
                        const int z = zone(w, qx, qy);
                        const uint32_t f = bigFocus ? flatPx : z ? focusPx(x - w.x0, y - w.y0) : 0;
                        if (z == 2) {
                            ++inner;
                            innerBad += bigFocus ? !near1(v, f) : v != f;
                        } else if (z == 0) {
                            ++outside;
                            outsideBad += !near1(v, outerPx);
                        } else {
                            ++band;
                            bandBad += !between(v, outerPx, f);
                        }
                    }
                }
                ctx->Unmap(staging, 0);
            }
            staging->Release();
        }
        return mapped;
    };
    int cases = 0;
    if (readOk) {
        readOk = checkPixels(out[0], l, false);
        ++cases;
        for (auto [x0, y0] : {std::pair<uint32_t, uint32_t>{0, 0}, {l.gridW - l.focusW, l.gridH - l.focusH}}) {
            qvfr::compose::Layout lc = l;
            lc.x0 = x0;
            lc.y0 = y0;
            readOk &= checkPixels(qvfr::compose::Draw(ctx, 0, outer, focus, lc), lc, false);
            ++cases;
        }
        // mbucchia's curve (smoothen_focus_view_edges 0.2, then a hard edge without a margin), then the focus texture
        // 1.5x its window.
        qvfr::compose::Layout lm = l;
        lm.legacyEdge = false;
        lm.featherPx = 0;
        lm.smoothen = 0.2f;
        readOk &= checkPixels(qvfr::compose::Draw(ctx, 0, outer, focus, lm), lm, false);
        qvfr::compose::Layout lh = lm;
        lh.smoothen = 0;
        lh.marginPx = 0;  // the default since M7.2
        lh.x0 = l.gridW - l.focusW;
        lh.y0 = 0;
        readOk &= checkPixels(qvfr::compose::Draw(ctx, 0, outer, focus, lh), lh, false);
        qvfr::compose::Layout lb = lm;
        lb.focusTexW = 768;
        lb.focusTexH = 576;
        readOk &= checkPixels(qvfr::compose::Draw(ctx, 0, outer, focusBig, lb), lb, true);
        // A focus texture of a size other than the layout's is refused.
        readOk &= qvfr::compose::Draw(ctx, 0, outer, focus, lb) == nullptr;
        cases += 4;
    }
    // A view crop: the same pixels at the cut of a larger output, black around them; the overlay's gaze too. An image
    // without a composition fills the same place, from its own bounds.
    bool cropOk = true;
    {
        auto image = [&](ID3D11Texture2D* t, D3D11_TEXTURE2D_DESC& d) {
            std::vector<uint32_t> out;
            if (!t) return out;
            t->GetDesc(&d);
            D3D11_TEXTURE2D_DESC s = d;
            s.Usage = D3D11_USAGE_STAGING;
            s.BindFlags = 0;
            s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ID3D11Texture2D* staging = nullptr;
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(dev->CreateTexture2D(&s, nullptr, &staging))) return out;
            ctx->CopyResource(staging, t);
            if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
                out.resize((size_t)d.Width * d.Height);
                for (uint32_t y = 0; y < d.Height; ++y)
                    memcpy(&out[(size_t)y * d.Width], (const uint8_t*)m.pData + (size_t)y * m.RowPitch, d.Width * 4);
                ctx->Unmap(staging, 0);
            }
            staging->Release();
            return out;
        };
        qvfr::compose::Layout plainL = l;
        plainL.overlay = true;
        plainL.gazeMode = 1;
        plainL.gazeX = plainL.gazeY = 100.5f;
        qvfr::compose::Layout cropL = plainL;
        cropL.fullW = 1280;
        cropL.fullH = 960;
        cropL.cutX = 200;
        cropL.cutY = 72;
        D3D11_TEXTURE2D_DESC a{}, b{}, p{}, q{};
        const auto before = image(qvfr::compose::Draw(ctx, 0, outer, focus, plainL), a);
        ID3D11Texture2D* whole = qvfr::compose::Draw(ctx, 0, outer, focus, cropL);
        const auto cropped = image(whole, b);
        const bool known = qvfr::compose::IsOutput(0, whole) && !qvfr::compose::IsOutput(0, outer);
        // The right half of an image: red grows by 1 every two pixels, so its first column is 128.
        ID3D11Texture2D* ramp = nullptr;
        make(512, 384, [](uint32_t x, uint32_t) { return 0xFF000000u | x / 2; }, rtSrv, &ramp);
        const float half[4] = {0.5f, 0, 1, 1};
        const auto padded = image(ramp ? qvfr::compose::Pad(ctx, 0, ramp, half, cropL) : nullptr, p);
        qvfr::compose::Composed last;
        const bool noneTaken = !qvfr::compose::TakeLast(0, last);
        uint64_t wrong = 0, notBlack = 0, padWrong = 0;
        cropOk = known && noneTaken && !before.empty() && !cropped.empty() && !padded.empty() && a.Width == 1024 &&
                 b.Width == 1280 && b.Height == 960 && p.Width == 1280;
        for (uint32_t y = 0; cropOk && y < b.Height; ++y)
            for (uint32_t x = 0; x < b.Width; ++x) {
                const uint32_t gx = x - cropL.cutX, gy = y - cropL.cutY;  // wraps outside
                const uint32_t c = cropped[(size_t)y * b.Width + x], d = padded[(size_t)y * p.Width + x];
                if (gx >= cropL.gridW || gy >= cropL.gridH) {
                    notBlack += c != 0xFF000000u || d != 0xFF000000u;
                    continue;
                }
                wrong += c != before[(size_t)gy * a.Width + gx];
                padWrong += std::abs((int)(d & 255) - (int)(128 + gx / 8)) > 2;
            }
        cropOk &= !wrong && !notBlack && !padWrong;
        // A cut that does not fit is refused; without a crop the output is the grid's size again.
        cropL.cutX = 300;
        cropOk &= !qvfr::compose::Draw(ctx, 0, outer, focus, cropL);
        cropOk &= image(qvfr::compose::Draw(ctx, 0, outer, focus, plainL), q) == before;
        printf("View crop %s: %llu pixels differ from the uncropped composition, %llu outside not black, %llu of the padded "
               "image wrong, output known %d, no composition handed on %d\n",
               cropOk ? "ok" : "WRONG", (unsigned long long)wrong, (unsigned long long)notBlack,
               (unsigned long long)padWrong, known, noneTaken);
        if (ramp) ramp->Release();
    }
    // Debug overlay: the gaze dot and the outlines of the margin and sharp edges, the rest unchanged.
    bool overlayOk = false;
    {
        qvfr::compose::Layout lo = l;
        lo.overlay = true;
        lo.gazeMode = 1;
        lo.gazeX = 100.5f;
        lo.gazeY = 100.5f;
        ID3D11Texture2D* o = qvfr::compose::Draw(ctx, 0, outer, focus, lo);
        D3D11_TEXTURE2D_DESC s = od;
        s.Usage = D3D11_USAGE_STAGING;
        s.BindFlags = 0;
        s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D* staging = nullptr;
        D3D11_MAPPED_SUBRESOURCE m{};
        if (o && SUCCEEDED(dev->CreateTexture2D(&s, nullptr, &staging))) {
            ctx->CopyResource(staging, o);
            if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
                auto at = [&](uint32_t x, uint32_t y) {
                    return ((const uint32_t*)((const uint8_t*)m.pData + (size_t)y * m.RowPitch))[x];
                };
                auto ch = [](uint32_t v, int c) { return (int)((v >> (8 * c)) & 255); };
                const uint32_t dot = at(100, 100), gap = at(120, 100), edge = at(l.x0 + (uint32_t)l.marginPx, l.y0 + 100);
                const uint32_t sharp = at(l.x0 + (uint32_t)(l.marginPx + l.featherPx), l.y0 + 150);
                // White gaze dot, red margin edge (#ff5a4a as in the settings GUI), green sharp edge.
                overlayOk = ch(dot, 0) > 200 && ch(dot, 1) > 200 && ch(dot, 2) > 200 && gap == outerPx &&
                            ch(edge, 0) > 200 && ch(edge, 1) > 60 && ch(edge, 1) < 120 && ch(edge, 2) > 40 &&
                            ch(edge, 2) < 110 && ch(sharp, 0) < 60 && ch(sharp, 1) > 200 && ch(sharp, 2) < 160;
                printf("Overlay: gaze dot %08X, between dot and ring %08X, margin edge %08X, sharp edge %08X\n", dot,
                       gap, edge, sharp);
                ctx->Unmap(staging, 0);
            }
            staging->Release();
        }
    }
    // The sharpenings: a flat focus stays flat (black too, where CAS divides by the brightness), the image outside the
    // focus stays as it is, sharpening 0 of CAS and LumaSharpen changes nothing, sharpening raises the contrast of a soft
    // edge, FXAA2 lowers the steps of a slanted hard edge, and LumaSharpen does not darken its dark side to black.
    bool filterOk = true;
    {
        auto grey = [](int v) { return (uint32_t)(v | v << 8 | v << 16) | 0xFF000000u; };
        auto softEdge = [&](uint32_t x, uint32_t) { return grey(x < 255 ? 90 : x > 257 ? 160 : 90 + 70 * ((int)x - 254) / 4); };
        auto stairs = [&](uint32_t x, uint32_t y) { return grey(x > 200 + y / 4 ? 200 : 40); };
        auto black = [&](uint32_t, uint32_t) { return grey(0); };
        ID3D11Texture2D *soft = nullptr, *hard = nullptr, *flatF = nullptr, *blackF = nullptr;
        filterOk = make(512, 384, softEdge, rtSrv, &soft) && make(512, 384, stairs, rtSrv, &hard) &&
                   make(512, 384, flat, rtSrv, &flatF) && make(512, 384, black, rtSrv, &blackF);
        qvfr::compose::Layout lf = l;
        lf.legacyEdge = false;
        lf.smoothen = 0;
        lf.marginPx = 0;
        auto draw = [&](ID3D11Texture2D* f, int filter, float strength) {
            lf.filter = filter;
            lf.filterStrength = strength;
            std::vector<uint32_t> image;
            ID3D11Texture2D* o = qvfr::compose::Draw(ctx, 0, outer, f, lf);
            D3D11_TEXTURE2D_DESC s = od;
            s.Usage = D3D11_USAGE_STAGING;
            s.BindFlags = 0;
            s.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ID3D11Texture2D* staging = nullptr;
            D3D11_MAPPED_SUBRESOURCE m{};
            if (o && SUCCEEDED(dev->CreateTexture2D(&s, nullptr, &staging))) {
                ctx->CopyResource(staging, o);
                if (SUCCEEDED(ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
                    image.resize((size_t)od.Width * od.Height);
                    for (uint32_t y = 0; y < od.Height; ++y)
                        memcpy(&image[(size_t)y * od.Width], (const uint8_t*)m.pData + (size_t)y * m.RowPitch, od.Width * 4);
                    ctx->Unmap(staging, 0);
                }
                staging->Release();
            }
            if (image.empty()) image.resize((size_t)od.Width * od.Height);
            return image;
        };
        // The largest difference of a channel between two images, inside or outside the focus window.
        auto differs = [&](const std::vector<uint32_t>& a, const std::vector<uint32_t>& b, bool inside) {
            int most = 0;
            for (uint32_t y = 0; y < od.Height; ++y)
                for (uint32_t x = 0; x < od.Width; ++x) {
                    const bool in = x >= lf.x0 && x < lf.x0 + lf.focusW && y >= lf.y0 && y < lf.y0 + lf.focusH;
                    if (in != inside) continue;
                    const uint32_t p = a[(size_t)y * od.Width + x], q = b[(size_t)y * od.Width + x];
                    for (int c = 0; c < 32; c += 8)
                        most = std::max(most, std::abs((int)((p >> c) & 255) - (int)((q >> c) & 255)));
                }
            return most;
        };
        // Red at window pixel (x, y); the darkest-to-brightest range and the largest vertical step around the edges.
        auto red = [&](const std::vector<uint32_t>& i, uint32_t x, uint32_t y) {
            return (int)(i[(size_t)(lf.y0 + y) * od.Width + lf.x0 + x] & 255);
        };
        auto range = [&](const std::vector<uint32_t>& i) {
            int lo = 255, hi = 0;
            for (uint32_t x = 240; x < 272; ++x) lo = std::min(lo, red(i, x, 100)), hi = std::max(hi, red(i, x, 100));
            return hi - lo;
        };
        auto step = [&](const std::vector<uint32_t>& i) {
            int most = 0;
            for (uint32_t y = 100; y < 200; ++y)
                for (uint32_t x = 210; x < 260; ++x) most = std::max(most, std::abs(red(i, x, y) - red(i, x, y + 1)));
            return most;
        };
        auto darkest = [&](const std::vector<uint32_t>& i) {
            int lo = 255;
            for (uint32_t y = 100; y < 200; ++y)
                for (uint32_t x = 210; x < 260; ++x) lo = std::min(lo, red(i, x, y));
            return lo;
        };
        if (filterOk) {
            const int lo = darkest(draw(hard, 1 + (int)qvfr::SharpeningFilter::LumaSharpen, 1));  // half the brightness of 40 is 17
            filterOk = lo >= 15 && lo < 40;
            printf("Sharpening lumasharpen %s: the darkest beside a hard edge %d of 40\n", filterOk ? "ok" : "WRONG", lo);
            const auto flat0 = draw(flatF, 0, 0), black0 = draw(blackF, 0, 0), soft0 = draw(soft, 0, 0), hard0 = draw(hard, 0, 0);
            for (int f = 1; f <= 4; ++f) {
                const auto softF = draw(soft, f, 1), hardF = draw(hard, f, 0);
                const int flatD = differs(draw(flatF, f, 1), flat0, true), blackD = differs(draw(blackF, f, 1), black0, true);
                const int outD = differs(softF, soft0, false), offD = f <= 2 ? differs(hardF, hard0, true) : 0;
                const int gain = range(softF) - range(soft0), steps = step(hardF);
                const bool ok = flatD <= 1 && !blackD && !outD && offD <= 1 && gain > 0 && (f <= 2 || steps < step(hard0) * 3 / 4);
                filterOk &= ok;
                printf("Sharpening %-11s %s: flat +-%d, black +-%d, outside +-%d, sharpening 0 +-%d, soft edge's range "
                       "%+d, slanted edge's step %d of %d\n",
                       qvfr::kSharpeningFilterNames[f - 1], ok ? "ok" : "WRONG", flatD, blackD, outD, offD, gain, steps, step(hard0));
            }
        }
        for (ID3D11Texture2D* t : {soft, hard, flatF, blackF})
            if (t) t->Release();
    }
    qvfr::compose::Release();
    int warnings = 0;
    if (info) {
        for (UINT64 i = 0, n = info->GetNumStoredMessages(); i < n; ++i) {
            SIZE_T size = 0;
            info->GetMessage(i, nullptr, &size);
            std::vector<char> buf(size);
            auto* msg = (D3D11_MESSAGE*)buf.data();
            if (FAILED(info->GetMessage(i, msg, &size)) || msg->Severity > D3D11_MESSAGE_SEVERITY_WARNING) continue;
            ++warnings;
            printf("D3D11 debug layer: %.*s\n", (int)msg->DescriptionByteLength, msg->pDescription);
        }
        info->Release();
    }
    for (IUnknown* u : {(IUnknown*)outer, (IUnknown*)focus, (IUnknown*)focusBig, (IUnknown*)dummy, (IUnknown*)dummyRtv})
        u->Release();
    ctx->Release();
    dev->Release();
    bool ok = readOk && stateOk && od.Width == l.gridW && od.Height == l.gridH &&
              od.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS && inner && outside && band && !innerBad && !outsideBad &&
              !bandBad && !warnings && overlayOk && filterOk && cropOk;
    printf("Compose check %s: outputs %p/%p (%u x %u fmt %d), state restored %d, %d layouts, pixels wrong: focus %llu of "
           "%llu, outer %llu of %llu, blend band %llu of %llu; overlay %s; debug layer %s, %d warnings\n",
           ok ? "OK" : "FAILED", (void*)out[0], (void*)out[1], od.Width, od.Height, (int)od.Format, stateOk, cases,
           (unsigned long long)innerBad, (unsigned long long)inner, (unsigned long long)outsideBad,
           (unsigned long long)outside, (unsigned long long)bandBad, (unsigned long long)band,
           overlayOk ? "ok" : "WRONG", debugLayer ? "on" : "not installed", warnings);
    return ok ? 0 : 7;
}

// The image check inside the composition: outer and focus show one smooth pattern in grid pixels (outer at half
// resolution, focus 1:1 in its window), then cases one after another, each until both eyes have several results:
// focus matching outer, focus moved by 10% of the window (mismatch, WARNING), matching again, outer and focus
// uniform (not compared), a black focus over the pattern (mismatch). Checks the results, the log lines and that the
// compute state set before is back afterwards.
int RunImageCheck(const fs::path& home) {
    namespace ic = qvfr::imgcheck;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    bool debugLayer = SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_DEBUG,
                                                  nullptr, 0, D3D11_SDK_VERSION, &dev, nullptr, &ctx));
    if (!debugLayer && FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                                D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        printf("D3D11CreateDevice failed\n");
        return 1;
    }
    ID3D11InfoQueue* info = nullptr;
    if (debugLayer) dev->QueryInterface(__uuidof(ID3D11InfoQueue), (void**)&info);
    qvfr::compose::Layout l;
    l.gridW = 1024;
    l.gridH = 768;
    l.outerW = 512;
    l.outerH = 384;
    l.focusTexW = l.focusW = 256;
    l.focusTexH = l.focusH = 192;
    l.x0 = 400;
    l.y0 = 300;
    l.marginPx = 8;
    l.smoothen = 0.2f;
    auto pattern = [](double gx, double gy) {
        return 0.45 + 0.2 * std::sin(gx / 9.0) * std::cos(gy / 7.0) + 0.15 * std::sin((gx * 0.6 + gy) / 13.0) +
               0.1 * gx / 1024.0;
    };
    std::vector<uint32_t> px;
    // Texture of w x h whose pixel (x, y) shows value(x, y) (0..1) as grey.
    auto make = [&](uint32_t w, uint32_t h, auto value, ID3D11Texture2D** t) {
        px.assign((size_t)w * h, 0);
        for (uint32_t y = 0; y < h; ++y)
            for (uint32_t x = 0; x < w; ++x) {
                const uint32_t v = (uint32_t)std::lround(std::clamp(value(x, y), 0.0, 1.0) * 255);
                px[(size_t)y * w + x] = v | v << 8 | v << 16 | 0xFF000000u;
            }
        D3D11_TEXTURE2D_DESC d{};
        d.Width = w;
        d.Height = h;
        d.MipLevels = 1;
        d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_TYPELESS;
        d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        D3D11_SUBRESOURCE_DATA init{px.data(), w * 4, 0};
        return SUCCEEDED(dev->CreateTexture2D(&d, &init, t));
    };
    const double shift = 0.10 * l.focusW;
    ID3D11Texture2D *outer = nullptr, *focus = nullptr, *moved = nullptr, *outerFlat = nullptr, *focusFlat = nullptr,
                    *black = nullptr;
    bool made =
        make(512, 384, [&](uint32_t x, uint32_t y) { return pattern((x + 0.5) * 2, (y + 0.5) * 2); }, &outer) &&
        make(256, 192, [&](uint32_t x, uint32_t y) { return pattern(l.x0 + x + 0.5, l.y0 + y + 0.5); }, &focus) &&
        make(256, 192, [&](uint32_t x, uint32_t y) { return pattern(l.x0 + x + 0.5 + shift, l.y0 + y + 0.5); },
             &moved) &&
        make(512, 384, [](uint32_t, uint32_t) { return 0.3; }, &outerFlat) &&
        make(256, 192, [](uint32_t, uint32_t) { return 0.3; }, &focusFlat) &&
        make(256, 192, [](uint32_t, uint32_t) { return 0.0; }, &black);
    // The "game's" compute state: a sampler, a constant buffer and a UAV in the slots the check uses.
    ID3D11SamplerState* gameSampler = nullptr;
    ID3D11Buffer *gameCb = nullptr, *gameBuf = nullptr;
    ID3D11UnorderedAccessView* gameUav = nullptr;
    {
        D3D11_SAMPLER_DESC sd{};
        sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
        sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_WRAP;
        sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
        made = made && SUCCEEDED(dev->CreateSamplerState(&sd, &gameSampler));
        D3D11_BUFFER_DESC b{};
        b.ByteWidth = 64;
        b.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        made = made && SUCCEEDED(dev->CreateBuffer(&b, nullptr, &gameCb));
        b.ByteWidth = 256;
        b.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
        b.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
        made = made && SUCCEEDED(dev->CreateBuffer(&b, nullptr, &gameBuf));
        D3D11_UNORDERED_ACCESS_VIEW_DESC u{};
        u.Format = DXGI_FORMAT_R32_TYPELESS;
        u.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
        u.Buffer.NumElements = 64;
        u.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
        made = made && SUCCEEDED(dev->CreateUnorderedAccessView(gameBuf, &u, &gameUav));
    }
    if (!made) {
        printf("Cannot create the image check test textures\n");
        return 1;
    }
    ctx->CSSetSamplers(0, 1, &gameSampler);
    ctx->CSSetConstantBuffers(0, 1, &gameCb);
    ctx->CSSetUnorderedAccessViews(0, 1, &gameUav, nullptr);

    ic::SetIntervalMs(0);  // every composition measures (while a readback buffer is free)
    // Composes both eyes until each has `want` new results; in-flight measurements of the previous case are dropped.
    auto run = [&](ID3D11Texture2D* o, ID3D11Texture2D* f, uint64_t want) {
        ic::Release();
        const ic::Counts before = ic::GetCounts();
        for (int frame = 0; frame < 2000; ++frame) {
            for (int e = 0; e < 2; ++e) qvfr::compose::Draw(ctx, e, o, f, l);
            ctx->Flush();
            Sleep(1);
            const ic::Counts c = ic::GetCounts();
            if (c.measured[0] - before.measured[0] >= want && c.measured[1] - before.measured[1] >= want) break;
        }
        ic::Counts c = ic::GetCounts();
        for (int e = 0; e < 2; ++e) c.measured[e] -= before.measured[e];
        c.compared -= before.compared;
        c.flat -= before.flat;
        c.bad -= before.bad;
        c.warnings -= before.warnings;
        return c;
    };
    static const char* const kinds[] = {"match", "mismatch", "uniform focus", "uniform outer"};
    int bad = 0;
    // Results arrive in bursts (up to one per readback buffer in one composition), so an eye may get a few more.
    auto expect = [&](const char* name, uint64_t want, ic::Kind kind, uint64_t warnings) {
        const ic::Counts c = run(kind == ic::Kind::Flat ? outerFlat : outer,
                                 kind == ic::Kind::Flat       ? focusFlat
                                 : kind == ic::Kind::FocusFlat ? black
                                 : kind == ic::Kind::Mismatch  ? moved
                                                               : focus,
                                 want);
        bool ok = c.measured[0] >= want && c.measured[1] >= want && c.warnings == warnings;
        for (int e = 0; e < 2; ++e) ok &= c.last[e].kind == kind;
        if (kind == ic::Kind::Match) ok &= c.last[0].rd > 0.95f && c.last[1].rd > 0.95f && c.bad == 0;
        if (kind == ic::Kind::Mismatch) ok &= c.last[0].rd < ic::kBadRd && c.last[1].rd < ic::kBadRd;
        if (kind == ic::Kind::Flat) ok &= c.compared == 0;
        printf("Image check %-14s %s: measured L %llu R %llu, last L %s (structure %.3f, means %.3f, mean abs error "
               "%.3f, deviation outer %.3f focus %.3f) R %s (structure %.3f), warnings %llu\n",
               name, ok ? "ok" : "WRONG", (unsigned long long)c.measured[0], (unsigned long long)c.measured[1],
               kinds[(int)c.last[0].kind], c.last[0].rd, c.last[0].r, c.last[0].mae, c.last[0].sdOuter,
               c.last[0].sdFocus, kinds[(int)c.last[1].kind], c.last[1].rd, (unsigned long long)c.warnings);
        bad += !ok;
    };
    expect("match", 4, ic::Kind::Match, 0);
    expect("moved 10%", ic::kWarnRun + 1, ic::Kind::Mismatch, 2);
    expect("match again", 2, ic::Kind::Match, 0);
    expect("uniform", 4, ic::Kind::Flat, 0);
    expect("black focus", 2, ic::Kind::FocusFlat, 0);  // fewer than kWarnRun: no WARNING
    ic::LogStats(false);
    ic::LogStats(true);

    ID3D11SamplerState* samplerAfter = nullptr;
    ID3D11Buffer* cbAfter = nullptr;
    ID3D11UnorderedAccessView* uavAfter = nullptr;
    ID3D11ComputeShader* csAfter = nullptr;
    ctx->CSGetSamplers(0, 1, &samplerAfter);
    ctx->CSGetConstantBuffers(0, 1, &cbAfter);
    ctx->CSGetUnorderedAccessViews(0, 1, &uavAfter);
    ctx->CSGetShader(&csAfter, nullptr, nullptr);
    const bool stateOk = samplerAfter == gameSampler && cbAfter == gameCb && uavAfter == gameUav && !csAfter;
    for (IUnknown* u : {(IUnknown*)samplerAfter, (IUnknown*)cbAfter, (IUnknown*)uavAfter, (IUnknown*)csAfter})
        if (u) u->Release();
    qvfr::compose::Release();
    int warnings = 0;
    if (info) {
        for (UINT64 i = 0, n = info->GetNumStoredMessages(); i < n; ++i) {
            SIZE_T size = 0;
            info->GetMessage(i, nullptr, &size);
            std::vector<char> buf(size);
            auto* msg = (D3D11_MESSAGE*)buf.data();
            if (FAILED(info->GetMessage(i, msg, &size)) || msg->Severity > D3D11_MESSAGE_SEVERITY_WARNING) continue;
            ++warnings;
            printf("D3D11 debug layer: %.*s\n", (int)msg->DescriptionByteLength, msg->pDescription);
        }
        info->Release();
    }
    ctx->ClearState();
    for (IUnknown* u : {(IUnknown*)outer, (IUnknown*)focus, (IUnknown*)moved, (IUnknown*)outerFlat,
                        (IUnknown*)focusFlat, (IUnknown*)black, (IUnknown*)gameSampler, (IUnknown*)gameCb,
                        (IUnknown*)gameBuf, (IUnknown*)gameUav})
        u->Release();
    ctx->Release();
    dev->Release();

    std::ifstream in(NewestLog(home / L"logs"));
    std::string line;
    int warnL = 0, warnR = 0, again = 0, ready = 0, first = 0, window = 0, total = 0, histogram = 0;
    while (std::getline(in, line)) {
        if (line.find("Image check: WARNING: focus image does not match outer (") != std::string::npos) {
            warnL += line.find("(left eye, 5 measurements in a row") != std::string::npos;
            warnR += line.find("(right eye, 5 measurements in a row") != std::string::npos;
        }
        again += line.find("Image check: focus image matches outer again") != std::string::npos;
        ready += line.find("Image check: ready") != std::string::npos;
        first += line.find("Image check: first ") != std::string::npos;
        window += line.find("Image check: measured L ") != std::string::npos;
        total += line.find("Image check (session total): measured L ") != std::string::npos;
        histogram += line.find("Image check (session total): structure histogram >= 0.98: ") != std::string::npos;
    }
    const bool logOk = warnL == 1 && warnR == 1 && again == 2 && ready >= 1 && first == 2 && window == 1 &&
                       total == 1 && histogram == 1;
    const bool ok = !bad && stateOk && logOk && !warnings;
    printf("Image check %s: cases wrong %d, compute state restored %d, log lines: WARNING L %d R %d, matches again %d, "
           "ready %d, first %d, stats %d, session total %d, histogram %d; debug layer %s, %d warnings\n",
           ok ? "OK" : "FAILED", bad, stateOk, warnL, warnR, again, ready, first, window, total, histogram,
           debugLayer ? "on" : "not installed", warnings);
    return ok ? 0 : 7;
}

// Focus window placement for the gaze (M5) on the Dream Air frusta and grid from the game log (2026-11-02): the fixed
// window at the optical axis as in the log, NDC corners to the frustum tangents, the window clamped into the grid
// for a gaze at and beyond the frustum edge, and one gaze direction giving the same window tangents in both eyes.
int RunGeometry() {
    qvfr::focus::Geometry g;
    g.gridW = 6048;
    g.gridH = 5072;
    g.focusW = 3024;
    g.focusH = 2536;
    const float fr[2][4] = {{-1.37856f, 1.15212f, -1.05537f, 1.05537f}, {-1.15212f, 1.37856f, -1.05537f, 1.05537f}};
    for (int i = 0; i < 2; ++i) {
        qvfr::focus::Eye& e = g.eye[i];
        e.l = fr[i][0];
        e.r = fr[i][1];
        e.t = fr[i][2];
        e.b = fr[i][3];
    }
    int bad = 0;
    auto expect = [&](bool ok, const char* what) {
        if (!ok) {
            ++bad;
            printf("Geometry: WRONG %s\n", what);
        }
    };
    auto same = [](float a, float b) { return std::fabs(a - b) <= 1e-5f; };
    // Window at the given center; its tangents must be its grid pixels and lie inside the frustum.
    auto place = [&](int i, float cx, float cy) {
        qvfr::focus::Eye e = g.eye[i];
        qvfr::focus::Place(g, e, cx, cy);
        const float px = (e.r - e.l) / g.gridW, py = (e.b - e.t) / g.gridH;
        expect(same(e.fr - e.fl, g.focusW * px) && same(e.fb - e.ft, g.focusH * py), "window size in tangents");
        expect(e.fl >= e.l - 1e-5f && e.fr <= e.r + 1e-5f && e.ft >= e.t - 1e-5f && e.fb <= e.b + 1e-5f,
               "window inside the frustum");
        expect(same(e.fl, e.l + e.x0 * px) && same(e.fb, e.b - e.y0 * py), "window edges on grid pixels");
        return e;
    };
    qvfr::focus::Eye a = place(0, 0, 0), b = place(1, 0, 0);
    expect(a.x0 == 1783 && a.y0 == 1268 && b.x0 == 1241 && b.y0 == 1268, "fixed window as in the game log");
    float cx, cy;
    qvfr::focus::NdcToTangent(g.eye[0], -1, -1, cx, cy);
    expect(same(cx, g.eye[0].l) && same(cy, g.eye[0].t), "NDC (-1, -1) = tangents (l, t)");
    qvfr::focus::NdcToTangent(g.eye[0], 1, 1, cx, cy);
    expect(same(cx, g.eye[0].r) && same(cy, g.eye[0].b), "NDC (1, 1) = tangents (r, b)");
    qvfr::focus::NdcToTangent(g.eye[0], 0, 0, cx, cy);
    a = place(0, cx, cy);
    expect(a.x0 == (g.gridW - g.focusW) / 2 && a.y0 == (g.gridH - g.focusH) / 2, "NDC (0, 0) = window in the grid center");
    qvfr::focus::NdcToTangent(g.eye[0], -1, 1, cx, cy);
    a = place(0, cx, cy);
    expect(a.x0 == 0 && a.y0 == 0, "gaze at the upper left frustum corner: window in the grid corner");
    qvfr::focus::NdcToTangent(g.eye[0], 1.5f, -2, cx, cy);
    a = place(0, cx, cy);
    expect(a.x0 == g.gridW - g.focusW && a.y0 == g.gridH - g.focusH, "gaze beyond the frustum: window clamped");
    // One direction (tangents 0.3, -0.2) seen through both eyes' projections, as GetEyeTrackedFoveationCenter gives it.
    float ndc[2][2];
    for (int i = 0; i < 2; ++i) {
        const qvfr::focus::Eye& e = g.eye[i];
        ndc[i][0] = (0.3f - e.l) / (e.r - e.l) * 2 - 1;
        ndc[i][1] = (-0.2f - e.t) / (e.b - e.t) * 2 - 1;
    }
    qvfr::focus::NdcToTangent(g.eye[0], ndc[0][0], ndc[0][1], cx, cy);
    a = place(0, cx, cy);
    qvfr::focus::NdcToTangent(g.eye[1], ndc[1][0], ndc[1][1], cx, cy);
    b = place(1, cx, cy);
    const float px = (g.eye[0].r - g.eye[0].l) / g.gridW;
    expect(std::fabs(a.fl - b.fl) <= px && std::fabs(a.fb - b.fb) <= px, "one gaze direction: same window in both eyes");
    // The view crop: both eyes' views are as large, the sides mirrored, the density and the focus window's size kept, and a
    // direction's gaze leads to the same window tangents as without it.
    {
        qvfr::focus::Views full;
        full.gridW = g.gridW;
        full.gridH = g.gridH;
        for (int i = 0; i < 2; ++i) full.eye[i] = {fr[i][0], fr[i][1], fr[i][2], fr[i][3]};
        const qvfr::focus::Views v = qvfr::viewcrop::Crop(full, {15, 5, 20, 10});
        expect(v.fullW == 6048 && v.fullH == 5072 && v.gridW == 4234 && v.gridH == 4058, "view crop: the kept size");
        expect(v.eye[0].cutX == 1210 && v.eye[1].cutX == 604 && v.eye[0].cutY == 760 && v.eye[1].cutY == 760,
               "view crop: outer is the left eye's left and the right eye's right");
        qvfr::focus::Geometry whole, part;
        expect(qvfr::focus::Compute(full, 0.35f, 0.35f, 0, 0, "Test", whole) &&
                   qvfr::focus::Compute(v, 0.35f, 0.35f, 0, 0, "Test", part) && part.focusW == whole.focusW &&
                   part.focusH == whole.focusH, "view crop: the focus window keeps its size");
        for (int i = 0; i < 2; ++i) {
            const qvfr::focus::Frustum &p = full.eye[i], &q = v.eye[i];
            expect(same((q.r - q.l) / v.gridW * 1000, (p.r - p.l) / full.gridW * 1000) &&
                       same((q.b - q.t) / v.gridH * 1000, (p.b - p.t) / full.gridH * 1000), "view crop: the density stays");
            expect(std::fabs(q.b - (p.b - 0.15f * (p.b - p.t))) < 1e-3f && std::fabs(q.t - (p.t + 0.05f * (p.b - p.t))) < 1e-3f,
                   "view crop: top is the upper edge");
            float at[2] = {ndc[i][0], ndc[i][1]};
            qvfr::viewcrop::ToCropped(v, i, at);
            qvfr::focus::NdcToTangent(part.eye[i], at[0], at[1], cx, cy);
            expect(std::fabs(cx - 0.3f) < 1e-4f && std::fabs(cy + 0.2f) < 1e-4f, "view crop: the gaze's direction stays");
            qvfr::focus::Eye w = whole.eye[i], c = part.eye[i];
            qvfr::focus::Place(whole, w, 0.3f, -0.2f);
            qvfr::focus::Place(part, c, cx, cy);
            expect(std::abs((int)(c.x0 + c.cutX) - (int)w.x0) <= 1 && std::abs((int)(c.y0 + c.cutY) - (int)w.y0) <= 1,
                   "view crop: the window at the same place of the eye");
        }
        const qvfr::focus::Views most = qvfr::viewcrop::Crop(full, {90, 90, 90, 90});
        expect(most.gridW >= full.gridW / 5 - 4 && most.gridH >= full.gridH / 5 - 4, "view crop: a fifth stays at least");
    }
    printf("Geometry check %s: %d wrong; gaze (0.3, -0.2): left window (%u, %u) tangents l %.5f b %.5f, right (%u, %u) "
           "l %.5f b %.5f\n",
           bad ? "FAILED" : "OK", bad, a.x0, a.y0, a.fl, a.fb, b.x0, b.y0, b.fl, b.fb);
    return bad ? 8 : 0;
}

// Focus culling math (M9.3) on a synthetic engine frustum block: a rotated eye camera, a symmetric FOV block in a
// shuffled plane and corner order (the engine's order is learned in the game), the eye's asymmetric projection and a
// focus window. Learn must find the sides, Build must keep the window (and the margin) and drop the rest of the eye.
// hx, hy: the block's half tangents; l, r, t, b: the eye's; fl, fr, ft, fb: the focus window's.
int FocusCullCase(const char* name, double hx, double hy, double l, double r, double t, double b, double fl, double fr,
                  double ft, double fb) {
    int bad = 0;
    auto expect = [&](bool ok, const char* what) {
        if (!ok) {
            ++bad;
            printf("Focus cull: WRONG %s\n", what);
        }
    };
    using V3 = std::array<double, 3>;
    auto norm = [](V3 v) {
        double l = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
        return V3{v[0] / l, v[1] / l, v[2] / l};
    };
    auto cross = [](V3 a, V3 b) { return V3{a[1] * b[2] - a[2] * b[1], a[2] * b[0] - a[0] * b[2], a[0] * b[1] - a[1] * b[0]}; };
    // Camera: forward, up and right in world space, position e. View (row vectors): rows of the rotation are the
    // world axes' view coordinates, so V[i][j] = axis_j[i]; row 3 = -e * R.
    const V3 fwd = norm({0.45, -0.18, 0.87});
    const V3 right = norm(cross({0.1, 1, 0.05}, fwd));
    const V3 up = cross(fwd, right);
    const V3 eye = {12.3, 1.2, -45.6};
    const V3 axis[3] = {right, up, fwd};
    float view[16] = {};
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) view[i * 4 + j] = (float)axis[j][i];
    for (int j = 0; j < 3; ++j) view[12 + j] = (float)-(eye[0] * axis[j][0] + eye[1] * axis[j][1] + eye[2] * axis[j][2]);
    view[15] = 1;
    const double nearZ = 0.015, farZ = 1000;
    // Projection for view tangents x/z in [l, r], y/z in [t, b] (the engine's eye data convention).
    auto proj = [&](double l, double r, double t, double b, float* m) {
        memset(m, 0, 64);
        m[0] = (float)(2 / (r - l));
        m[5] = (float)(2 / (b - t));
        m[8] = (float)(-(r + l) / (r - l));
        m[9] = (float)(-(b + t) / (b - t));
        m[10] = (float)(farZ / (farZ - nearZ));
        m[11] = 1;
        m[14] = (float)(-nearZ * farZ / (farZ - nearZ));
    };
    // World point from view tangents at depth z.
    auto at = [&](double tx, double ty, double z) {
        V3 p;
        for (int c = 0; c < 3; ++c) p[c] = eye[c] + tx * z * right[c] + ty * z * up[c] + z * fwd[c];
        return p;
    };
    struct P4 {
        double n[3], d;
    };
    // Inward plane through the eye and the edge x/z = tan (sign +1: inside is x/z >= tan) or y/z.
    auto side = [&](int ax, double tan, double sign) {
        const V3& a = axis[ax];
        V3 n;
        for (int c = 0; c < 3; ++c) n[c] = sign * (a[c] - tan * fwd[c]);
        n = norm(n);
        P4 p{{n[0], n[1], n[2]}, -(n[0] * eye[0] + n[1] * eye[1] + n[2] * eye[2])};
        return p;
    };
    P4 planes[6];
    // Shuffled order: right, left, near, far, bottom (y/z <= hy), top (y/z >= -hy).
    planes[0] = side(0, hx, -1);
    planes[1] = side(0, -hx, 1);
    {
        V3 pn = at(0, 0, nearZ), pf = at(0, 0, farZ);
        planes[2] = {{fwd[0], fwd[1], fwd[2]}, -(fwd[0] * pn[0] + fwd[1] * pn[1] + fwd[2] * pn[2])};
        planes[3] = {{-fwd[0], -fwd[1], -fwd[2]}, fwd[0] * pf[0] + fwd[1] * pf[1] + fwd[2] * pf[2]};
    }
    planes[4] = side(1, hy, -1);
    planes[5] = side(1, -hy, 1);
    alignas(16) uint8_t block[qvfr::focus_cull::kBlockSize] = {};
    float* f = (float*)block;
    for (int i = 0; i < 6; ++i) {
        for (int c = 0; c < 3; ++c) {
            f[4 * i + c] = (float)planes[i].n[c];
            uint32_t m = planes[i].n[c] >= 0 ? 0xFFFFFFFFu : 0u, nm = ~m;
            memcpy(&f[0x18 + 8 * i + c], &m, 4);
            memcpy(&f[0x18 + 8 * i + 4 + c], &nm, 4);
        }
        f[4 * i + 3] = (float)planes[i].d;
    }
    // Corners in a shuffled order: (x side, y side, depth) per corner.
    const int cx[8] = {1, 0, 0, 1, 1, 0, 1, 0}, cy[8] = {5, 5, 4, 4, 5, 4, 4, 5}, cz[8] = {3, 2, 3, 2, 2, 2, 3, 3};
    for (int j = 0; j < 8; ++j) {
        const double tx = cx[j] == 0 ? hx : -hx, ty = cy[j] == 4 ? hy : -hy, z = cz[j] == 2 ? nearZ : farZ;
        V3 p = at(tx, ty, z);
        for (int c = 0; c < 3; ++c) f[0x48 + 4 * j + c] = (float)p[c];
        f[0x48 + 4 * j + 3] = 1;
    }
    float eyeProj[16], focusProj[16];
    proj(l, r, t, b, eyeProj);
    proj(fl, fr, ft, fb, focusProj);
    qvfr::focus_cull::Layout lay;
    char why[256] = "";
    const bool learned = qvfr::focus_cull::Learn(block, view, eyeProj, lay, why, sizeof(why));
    expect(learned, why);
    if (!learned) {
        printf("Focus cull check FAILED (%s): %d wrong\n", name, bad);
        return 9;
    }
    // Edge order left, right, bottom, top: x/z >= l, x/z <= r, y/z >= t, y/z <= b.
    expect(lay.side[0] == 1 && lay.side[1] == 0 && lay.side[2] == 5 && lay.side[3] == 4, "side planes found");
    expect(lay.maskSet == 0xFFFFFFFFu && lay.maskClear == 0, "mask bits");
    alignas(16) uint8_t out[qvfr::focus_cull::kBlockSize];
    const float margin = 0.05f;
    qvfr::focus_cull::Build(block, lay, view, focusProj, margin, out);
    const float* o = (const float*)out;
    expect(!memcmp(o + 8, f + 8, 32), "near and far kept");
    auto inside = [&](const V3& p, int& plane) {
        for (int i = 0; i < 6; ++i)
            if (o[4 * i] * p[0] + o[4 * i + 1] * p[1] + o[4 * i + 2] * p[2] + o[4 * i + 3] < -1e-4) {
                plane = i;
                return false;
            }
        return true;
    };
    // Points by NDC of the focus window: inside up to the margin, outside beyond it.
    auto ndc = [&](double x, double y, double z) {
        const double tx = (fl + fr) / 2 + x * (fr - fl) / 2, ty = (ft + fb) / 2 + y * (fb - ft) / 2;
        return at(tx, ty, z);
    };
    int pl = -1;
    expect(inside(ndc(0, 0, 20), pl), "window center inside");
    for (double z : {0.5, 20.0, 900.0})
        for (int k = 0; k < 4; ++k) {
            const double sx = k == 0 ? -1 : k == 1 ? 1 : 0, sy = k == 2 ? -1 : k == 3 ? 1 : 0;
            expect(inside(ndc(sx * 1.03, sy * 1.03, z), pl), "point inside the margin kept");
            expect(!inside(ndc(sx * 1.1, sy * 1.1, z), pl) && pl == lay.side[k], "point beyond the margin dropped by its edge");
        }
    V3 rest = at(l * 0.9, b * 0.9, 20);  // in the eye, far from the window
    expect(!inside(rest, pl), "rest of the eye dropped");
    // The result is a well-formed block again: corners on their planes, masks by sign.
    qvfr::focus_cull::Layout again;
    expect(qvfr::focus_cull::Learn(out, view, focusProj, again, why, sizeof(why)), why);
    printf("Focus cull check %s (%s): %d wrong; sides L/R/B/T in block planes %d %d %d %d\n", bad ? "FAILED" : "OK",
           name, bad, lay.side[0], lay.side[1], lay.side[2], lay.side[3]);
    printf("  %s\n", qvfr::focus_cull::Describe(block, view, eyeProj).c_str());
    return bad ? 9 : 0;
}

int RunFocusCull() {
    // Dream Air: the eye almost symmetric, the engine's block a little wider.
    const int dream = FocusCullCase("Dream Air", 1.45, 1.12, -1.37856, 1.15212, -1.05537, 1.05537, -0.42, 0.21, -0.33,
                                    0.27);
    // Varjo (a tester's log): the left eye's inner edge at 35 degrees, the outer at 58; the block symmetric around the
    // wider side, its inner plane 26 degrees from the eye's edge.
    const int varjo = FocusCullCase("Varjo", 1.83, 1.30, -1.57614, 0.70990, -1.11843, 0.80150, -0.40005, 0.40018,
                                    -0.33610, 0.33609);
    return dream ? dream : varjo;
}

// A fake engine object: bytes with typed fields at the engine's offsets.
struct FakeObj {
    uint64_t q[0x108 / 8] = {};
    template <class T>
    T& at(size_t off) {
        return *reinterpret_cast<T*>(reinterpret_cast<uint8_t*>(q) + off);
    }
};

// Clones (M7.3, M7.4) on fake engine objects with the engine's layout: texture objects (D3D11 texture at +0x58, views
// after it, u16 size at +0x68, name at +0xf0), a render target object (size at +0x24, view counts at +0x64/+0x66, view
// arrays at +0x78/+0x88, name at +0xb8) and an engine device (render target size per context at +0x9b18, dirty flags
// at +0xe448). Scenario 1, focus smaller than the game: learning sorts written from read-only textures; a focus group
// then swaps the fields (textures, views, sizes), the device sizes and the bound views, scales a viewport set for the
// original, a clear through the render target's array reaches the clone, everything goes back after the group, outer
// groups stay untouched, a write to an original is counted as a leak, and a destroyed object gets its originals back at
// once. Scenario 2, outer smaller: outer gets clones of what it writes, except a texture focus reads but does not write.
int RunClones() {
    namespace cl = qvfr::clones;
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &dev,
                                 nullptr, &ctx))) {
        printf("D3D11CreateDevice failed\n");
        return 1;
    }
    qvfr::hooks::Init();
    cl::InstallD3DHooks(ctx);
    if (!SmokeProtect(ctx)) return 1;
    // Fake engine device: context k's render target size at +0x9b18 + k * 0xe60, its dirty flag at +0xe448 + k.
    std::vector<uint8_t> engineDev(0xe448 + 8);
    auto devSize = [&](int k) { return reinterpret_cast<float*>(engineDev.data() + 0x9b18 + k * 0xe60); };
    auto devDirty = [&](int k) -> uint8_t& { return engineDev[0xe448 + k]; };
    const float devInit[4][2] = {{64, 48}, {32, 24}, {100, 100}, {0, 0}};
    for (int k = 0; k < 4; ++k) {
        devSize(k)[0] = devInit[k][0];
        devSize(k)[1] = devInit[k][1];
    }
    // Postprocess object at device+0x17b0: the scene size as two ints at +0x100.
    FakeObj post;
    post.at<int32_t>(0x100) = 64;
    post.at<int32_t>(0x104) = 48;
    *reinterpret_cast<void**>(engineDev.data() + 0x17b0) = &post;
    cl::TestSetDevice(engineDev.data());
    cl::SetSizes(64, 48, 64, 48, 32, 24);
    auto tex = [&](UINT w, UINT h) {
        D3D11_TEXTURE2D_DESC d{};
        d.Width = w;
        d.Height = h;
        d.MipLevels = d.ArraySize = 1;
        d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        d.SampleDesc.Count = 1;
        d.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
        ID3D11Texture2D* t = nullptr;
        dev->CreateTexture2D(&d, nullptr, &t);
        return t;
    };
    auto srv = [&](ID3D11Texture2D* t) {
        ID3D11ShaderResourceView* v = nullptr;
        dev->CreateShaderResourceView(t, nullptr, &v);
        return v;
    };
    auto rtv = [&](ID3D11Texture2D* t) {
        ID3D11RenderTargetView* v = nullptr;
        dev->CreateRenderTargetView(t, nullptr, &v);
        return v;
    };
    auto size = [](ID3D11Texture2D* t) {
        D3D11_TEXTURE2D_DESC d{};
        if (t) t->GetDesc(&d);
        return std::make_pair(d.Width, d.Height);
    };
    auto viewport = [&](float w, float h) {
        D3D11_VIEWPORT v{0, 0, w, h, 0, 1};
        ctx->RSSetViewports(1, &v);
    };
    auto boundViewport = [&]() {
        D3D11_VIEWPORT v{};
        UINT n = 1;
        ctx->RSGetViewports(&n, &v);
        return std::make_pair(v.Width, v.Height);
    };
    // A: eye size, written and read; B: 1/2, written by a copy; C: eye size, only read; D: not eye size, written.
    ID3D11Texture2D *texA = tex(64, 48), *texB = tex(32, 24), *texC = tex(64, 48), *texD = tex(100, 100),
                    *texE = tex(32, 24);
    ID3D11ShaderResourceView *srvA = srv(texA), *srvC = srv(texC);
    ID3D11RenderTargetView *rtvA = rtv(texA), *rtvA2 = rtv(texA), *rtvA3 = rtv(texA), *rtvD = rtv(texD);
    static const char* const names[] = {"Fake A", "Fake B", "Fake C", "Fake D", "Fake RT"};
    FakeObj A, B, C, D, R;
    A.at<void*>(0x58) = texA;
    A.at<void*>(0x70) = srvA;
    A.at<void*>(0x80) = rtvA;
    B.at<void*>(0x58) = texB;
    C.at<void*>(0x58) = texC;
    C.at<void*>(0x70) = srvC;
    D.at<void*>(0x58) = texD;
    FakeObj* objs[] = {&A, &B, &C, &D};
    ID3D11Texture2D* objTex[] = {texA, texB, texC, texD};
    for (int i = 0; i < 4; ++i) {
        objs[i]->at<const char*>(0xf0) = names[i];
        objs[i]->at<uint16_t>(0x68) = (uint16_t)size(objTex[i]).first;
        objs[i]->at<uint16_t>(0x6a) = (uint16_t)size(objTex[i]).second;
    }
    void* arr78[1] = {rtvA2};
    void* arr88[1] = {rtvA3};
    R.at<uint16_t>(0x24) = 64;
    R.at<uint16_t>(0x26) = 48;
    R.at<uint16_t>(0x64) = 0;
    R.at<uint16_t>(0x66) = 1;
    R.at<void**>(0x78) = arr78;
    R.at<void**>(0x88) = arr88;
    R.at<const char*>(0xb8) = names[4];
    for (FakeObj* o : objs) cl::TestRegister(false, o);
    cl::TestRegister(true, &R);
    int bad = 0;
    auto expect = [&](bool ok, const char* what) {
        if (!ok) {
            ++bad;
            printf("Clones: WRONG %s\n", what);
        }
    };
    const float blue[4] = {0, 0, 1, 1}, red[4] = {1, 0, 0, 1}, green[4] = {0, 1, 0, 1};
    // Learning: 16 outer and 16 focus groups (outer only clears A).
    for (int f = 0; f < 17; ++f) {
        cl::OnFrameStart(ctx, true);
        if (f == 16) break;
        cl::BeginGroup(ctx, cl::Outer);
        ctx->ClearRenderTargetView(rtvA, green);
        cl::EndGroup(ctx);
        cl::BeginGroup(ctx, cl::Focus);
        ctx->ClearRenderTargetView(A.at<ID3D11RenderTargetView*>(0x80), blue);
        ID3D11ShaderResourceView* s[2] = {srvA, srvC};
        ctx->PSSetShaderResources(0, 2, s);
        ctx->CopyResource(texB, texE);
        ctx->ClearRenderTargetView(rtvD, blue);
        cl::EndGroup(ctx);
    }
    cl::TestState st = cl::TestGet();
    expect(st.phase == 2, "phase after learning (ready)");
    expect(st.textures == 3 && st.renderTargets == 1, "listed: A, B, C and the render target (not D)");
    expect(st.clones[1] == 2 && st.clones[0] == 0, "focus clones for A and B only (C is read only), none for outer");
    expect(st.entries == 9, "entries: A +0x58 +0x68 +0x70 +0x80, B +0x58 +0x68, the render target's two arrays and size");
    // Outer at the game size: its groups keep the originals.
    cl::OnFrameStart(ctx, true);
    cl::BeginGroup(ctx, cl::Outer);
    expect(!cl::TestGet().swapped && A.at<void*>(0x58) == texA, "no swap in an outer group");
    cl::EndGroup(ctx);
    // A focus group with clones: fields, sizes and the bound views swapped, the viewport for the original scaled, a
    // clear through the array reaches the clone.
    ID3D11ShaderResourceView* s0[2] = {srvA, srvC};
    ctx->PSSetShaderResources(0, 2, s0);
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    viewport(64, 48);
    cl::BeginGroup(ctx, cl::Focus);
    ID3D11Texture2D* cloneA = A.at<ID3D11Texture2D*>(0x58);
    ID3D11Texture2D* cloneB = B.at<ID3D11Texture2D*>(0x58);
    expect(cl::TestGet().swapped, "swapped inside the focus group");
    expect(cloneA != texA && A.at<void*>(0x70) != srvA && A.at<void*>(0x80) != rtvA, "A's texture and views swapped");
    expect(size(cloneA) == std::make_pair(32u, 24u) && size(cloneB) == std::make_pair(16u, 12u),
           "clones in focus's size: A 32 x 24, B (1/2) 16 x 12");
    expect(A.at<uint16_t>(0x68) == 32 && A.at<uint16_t>(0x6a) == 24 && B.at<uint16_t>(0x68) == 16 &&
               B.at<uint16_t>(0x6a) == 12,
           "texture size fields swapped");
    expect(R.at<uint16_t>(0x24) == 32 && R.at<uint16_t>(0x26) == 24, "render target size swapped");
    expect(C.at<void*>(0x58) == texC && C.at<void*>(0x70) == srvC && D.at<void*>(0x58) == texD &&
               C.at<uint16_t>(0x68) == 64,
           "C and D untouched");
    expect(arr78[0] != rtvA2 && arr88[0] != rtvA3, "render target arrays swapped");
    expect(devSize(0)[0] == 32 && devSize(0)[1] == 24 && devDirty(0) == 1 && devSize(1)[0] == 16 &&
               devSize(1)[1] == 12 && devDirty(1) == 1 && devSize(2)[0] == 100 && devDirty(2) == 0,
           "device render target sizes: game size and 1/2 swapped, others untouched");
    expect(post.at<int32_t>(0x100) == 32 && post.at<int32_t>(0x104) == 24, "postprocess scene size swapped");
    ID3D11ShaderResourceView* bound[2] = {};
    ctx->PSGetShaderResources(0, 2, bound);
    expect(bound[0] == A.at<ID3D11ShaderResourceView*>(0x70) && bound[1] == srvC, "bound SRV translated to the clone");
    for (auto* b : bound)
        if (b) b->Release();
    expect(boundViewport() == std::make_pair(64.0f, 48.0f), "viewport kept without a clone target bound");
    // The engine binds the render target's view (D3D11 unbinds A's clone SRV) and sets the original's viewport again.
    ctx->OMSetRenderTargets(1, (ID3D11RenderTargetView* const*)arr78, nullptr);
    cl::OnOMSetRenderTargets(ctx, 1, (ID3D11RenderTargetView* const*)arr78, nullptr, nullptr);
    viewport(64, 48);
    expect(boundViewport() == std::make_pair(32.0f, 24.0f), "viewport set for the original scaled to the clone");
    viewport(16, 12);
    expect(boundViewport() == std::make_pair(16.0f, 12.0f), "viewport that fits the clone kept");
    viewport(64, 48);
    ctx->ClearRenderTargetView((ID3D11RenderTargetView*)arr78[0], red);
    // A bind of targets of different sizes (the clone and D) is logged as a size mismatch.
    ID3D11RenderTargetView* mixedRtv[2] = {(ID3D11RenderTargetView*)arr78[0], rtvD};
    ctx->OMSetRenderTargetsAndUnorderedAccessViews(2, mixedRtv, nullptr, 0, D3D11_KEEP_UNORDERED_ACCESS_VIEWS, nullptr,
                                                   nullptr);
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    cl::EndGroup(ctx);
    expect(!cl::TestGet().swapped && A.at<void*>(0x58) == texA && A.at<void*>(0x70) == srvA && A.at<void*>(0x80) == rtvA &&
               B.at<void*>(0x58) == texB && arr78[0] == rtvA2 && arr88[0] == rtvA3,
           "originals back after the group");
    expect(A.at<uint16_t>(0x68) == 64 && A.at<uint16_t>(0x6a) == 48 && R.at<uint16_t>(0x24) == 64 &&
               R.at<uint16_t>(0x26) == 48,
           "sizes back after the group");
    expect(devSize(0)[0] == 64 && devSize(0)[1] == 48 && devSize(1)[0] == 32 && devSize(1)[1] == 24,
           "device sizes back after the group");
    expect(post.at<int32_t>(0x100) == 64 && post.at<int32_t>(0x104) == 48,
           "postprocess scene size back after the group");
    expect(boundViewport() == std::make_pair(64.0f, 48.0f), "viewport as the engine asked after the group");
    st = cl::TestGet();
    expect(st.viewportsFixed == 3 && st.viewportMismatches == 3,
           "three viewports for the original scaled (at the bind and two RSSetViewports)");
    expect(cl::Original(cloneA) == texA && cl::Original(texA) == texA, "Original() of a clone");
    // Pixels: the original keeps the learning clear (blue), the clone got red.
    auto pixel = [&](ID3D11Texture2D* t) {
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D* s = nullptr;
        uint32_t px = 0;
        if (SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &s))) {
            ctx->CopyResource(s, t);
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(ctx->Map(s, 0, D3D11_MAP_READ, 0, &m))) {
                px = *(const uint32_t*)m.pData;
                ctx->Unmap(s, 0);
            }
            s->Release();
        }
        return px;
    };
    const uint32_t pxA = pixel(texA), pxClone = pixel(cloneA);
    expect(pxA == 0xFFFF0000u && pxClone == 0xFF0000FFu, "original blue, clone red");
    expect(pixel(cloneB) == 0, "a clone nothing wrote yet is zero");
    // Bind fix: inside a focus group a write to an original through its field view or through a view the engine keeps
    // elsewhere (X) goes to the clone, no leak; the bound SRVs go back after the group.
    ID3D11RenderTargetView* rtvX = rtv(texA);
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    ctx->PSSetShaderResources(0, 2, s0);
    cl::OnFrameStart(ctx, true);
    cl::BeginGroup(ctx, cl::Focus);
    ID3D11ShaderResourceView* cloneSrvA = A.at<ID3D11ShaderResourceView*>(0x70);
    ctx->ClearRenderTargetView(rtvA, red);
    ctx->ClearRenderTargetView(rtvX, green);
    ID3D11RenderTargetView* mapped[8] = {};
    ID3D11DepthStencilView* mappedDsv = nullptr;
    const bool mappedOk = cl::MapTargets(ctx, 1, &rtvX, nullptr, mapped, &mappedDsv, nullptr);
    ID3D11Resource* mappedRes = nullptr;
    if (mapped[0]) mapped[0]->GetResource(&mappedRes);
    expect(mappedOk && mappedRes == cloneA && !mappedDsv, "a bind of a view kept outside the fields goes to the clone");
    if (mappedRes) mappedRes->Release();
    cl::EndGroup(ctx);
    st = cl::TestGet();
    expect(st.leaks == 0 && st.cloneUses >= 1, "no leak, clone uses counted");
    expect(st.bindsToClone == 3 && st.lazyViews == 1, "bind fix: three to the clone, one view made on the clone");
    expect(pixel(texA) == 0xFFFF0000u && pixel(cloneA) == 0xFF00FF00u, "both clears reached the clone");
    ctx->PSGetShaderResources(0, 2, bound);
    expect(bound[0] == srvA && bound[1] == srvC, "bound SRV translated back after the focus group");
    for (auto* b : bound)
        if (b) b->Release();
    // In an outer group (no clones in) a clone view bound by a cached pointer goes back to the original.
    cl::BeginGroup(ctx, cl::Outer);
    ctx->PSSetShaderResources(0, 1, &cloneSrvA);
    ID3D11ShaderResourceView* back = nullptr;
    ctx->PSGetShaderResources(0, 1, &back);
    expect(back == srvA && cl::TestGet().bindsToOriginal == 1, "a clone bound in an outer group goes back to the original");
    if (back) back->Release();
    cl::EndGroup(ctx);
    ctx->PSGetShaderResources(0, 2, bound);
    expect(bound[0] == srvA && bound[1] == srvC, "bound SRV translated back");
    for (auto* b : bound)
        if (b) b->Release();
    // The original's target bound and its viewport set before the group: both go to the clone at the group start.
    ID3D11ShaderResourceView* none[2] = {};
    ctx->PSSetShaderResources(0, 2, none);
    ctx->OMSetRenderTargets(1, &rtvA, nullptr);
    viewport(64, 48);
    cl::OnFrameStart(ctx, true);
    cl::BeginGroup(ctx, cl::Focus);
    ID3D11RenderTargetView* boundRtv = nullptr;
    ctx->OMGetRenderTargets(1, &boundRtv, nullptr);
    expect(boundRtv && boundRtv == A.at<ID3D11RenderTargetView*>(0x80), "bound RTV translated to the clone");
    if (boundRtv) boundRtv->Release();
    expect(boundViewport() == std::make_pair(32.0f, 24.0f), "viewport of the original scaled at the group start");
    cl::EndGroup(ctx);
    expect(boundViewport() == std::make_pair(64.0f, 48.0f), "viewport back after the group");
    ctx->OMGetRenderTargets(1, &boundRtv, nullptr);
    expect(boundRtv == rtvA, "bound RTV translated back");
    if (boundRtv) boundRtv->Release();
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    // Focus R's twins (MVR B9d): A's focus clone gets a twin at the next frame start, with a twin of each focus view of
    // the clone; with eye 1 focus's swap, CloneOf and the bind fix give the twin (B stays shared), with eye 0 the clone.
    cl::WantTwin(texA);
    expect(!cl::HasTwin(texA), "no twin before the frame start");
    cl::OnFrameStart(ctx, true);
    st = cl::TestGet();
    expect(cl::HasTwin(texA) && !cl::HasTwin(texB) && st.twins == 1 && st.twinViews == 5,
           "A's twin with 5 views (SRV and RTV fields, the render target's two arrays, view X)");
    cl::SetFocusEye(1);
    ID3D11Texture2D* twinA = cl::CloneOf(texA, cl::Focus);
    expect(twinA && twinA != cloneA && size(twinA) == size(cloneA) && cl::CloneOf(texB, cl::Focus) == cloneB,
           "eye 1: CloneOf gives A's twin and B's shared clone");
    expect(cl::Original(twinA) == texA, "Original() of a twin");
    expect(twinA && pixel(twinA) == pixel(cloneA), "the twin starts with the clone's contents");
    cl::BeginGroup(ctx, cl::Focus);
    ID3D11ShaderResourceView* twinSrvA = A.at<ID3D11ShaderResourceView*>(0x70);
    expect(A.at<void*>(0x58) == twinA && twinSrvA != cloneSrvA && twinSrvA != srvA && B.at<void*>(0x58) == cloneB &&
               arr78[0] != rtvA2 && A.at<uint16_t>(0x68) == 32,
           "eye 1 swap: A's twin and its views in the fields, B's shared clone");
    ctx->ClearRenderTargetView((ID3D11RenderTargetView*)arr78[0], red);
    ID3D11RenderTargetView* mappedR[8] = {};
    ID3D11DepthStencilView* mappedDsvR = nullptr;
    cl::MapTargets(ctx, 1, &rtvX, nullptr, mappedR, &mappedDsvR, nullptr);
    ID3D11Resource* mappedResR = nullptr;
    if (mappedR[0]) mappedR[0]->GetResource(&mappedResR);
    expect(twinA && mappedResR == twinA, "eye 1: a view kept outside the fields goes to the twin");
    if (mappedResR) mappedResR->Release();
    cl::EndGroup(ctx);
    expect(A.at<void*>(0x58) == texA && A.at<void*>(0x70) == srvA && arr78[0] == rtvA2 && B.at<void*>(0x58) == texB,
           "originals back after the eye 1 group");
    expect(twinA && pixel(twinA) == 0xFF0000FFu && pixel(cloneA) == 0xFF00FF00u,
           "eye 1 wrote the twin (red), the clone kept eye 0's (green)");
    cl::SetFocusEye(0);
    expect(cl::CloneOf(texA, cl::Focus) == cloneA, "eye 0: CloneOf gives the shared clone");
    cl::BeginGroup(ctx, cl::Focus);
    expect(A.at<void*>(0x58) == cloneA && A.at<void*>(0x70) == cloneSrvA, "eye 0 swap: the shared clone");
    cl::EndGroup(ctx);
    cl::BeginGroup(ctx, cl::Outer);
    ctx->PSSetShaderResources(0, 1, &twinSrvA);
    back = nullptr;
    ctx->PSGetShaderResources(0, 1, &back);
    expect(back == srvA, "a twin's view bound in an outer group goes back to the original");
    if (back) back->Release();
    cl::EndGroup(ctx);
    ctx->PSSetShaderResources(0, 2, none);
    // O1 map cache (after the proof groups): in a focus group C's view (no clone) bound twice, the second time without the lock; then A's
    // original view with C's (translated: never from the cache) and C's again (from the cache).
    cl::SetMapCache(1);
    {
        uint64_t h0 = 0, m0 = 0, h1 = 0, m1 = 0;
        bool watching = true;
        for (int g = 0; g < 400 && watching; ++g) {  // past the proof groups (240)
            if (g % 2 == 0) cl::OnFrameStart(ctx, true);
            cl::BeginGroup(ctx, cl::Focus);
            watching = cl::TestMapCache(h0, m0);
            if (watching) cl::EndGroup(ctx);
        }
        ID3D11ShaderResourceView* cv[1] = {srvC};
        ctx->PSSetShaderResources(1, 1, cv);
        ctx->PSSetShaderResources(1, 1, cv);
        ID3D11ShaderResourceView* av[2] = {srvA, srvC};
        ctx->PSSetShaderResources(0, 2, av);
        ID3D11ShaderResourceView* got[2] = {};
        ctx->PSGetShaderResources(0, 2, got);
        const bool translated = got[0] == A.at<ID3D11ShaderResourceView*>(0x70) && got[1] == srvC;
        for (auto* g : got)
            if (g) g->Release();
        ctx->PSSetShaderResources(1, 1, cv);
        cl::TestMapCache(h1, m1);
        // O1 step 3: PsView in a new epoch: slot 1 bound since (the hook's view, no read-back), slot 0 bound before
        // (read back once, then kept), both as PSGetShaderResources gives them.
        {
            cl::NewPsViewEpoch();
            ctx->PSSetShaderResources(1, 1, cv);
            const uint64_t r0 = cl::PsViewReads();
            ID3D11ShaderResourceView* v1 = cl::PsView(ctx, 1);
            const uint64_t r1 = cl::PsViewReads();
            ID3D11ShaderResourceView* v0 = cl::PsView(ctx, 0);
            ID3D11ShaderResourceView* v0b = cl::PsView(ctx, 0);
            const uint64_t r2 = cl::PsViewReads();
            ID3D11ShaderResourceView* real[2] = {};
            ctx->PSGetShaderResources(0, 2, real);
            expect(v1 == real[1] && v0 == real[0] && v0b == v0 && v0 && v1 && r1 == r0 && r2 == r1 + 1,
                   "PsView: the hook's view of slot 1, slot 0 read back once");
            printf("Clones PsView: slot 1 %s (read back %llu), slot 0 %s (read back %llu)\n",
                   v1 == real[1] ? "ok" : "WRONG", (unsigned long long)(r1 - r0), v0 == real[0] ? "ok" : "WRONG",
                   (unsigned long long)(r2 - r1));
            for (auto* r : real)
                if (r) r->Release();
        }
        cl::EndGroup(ctx);
        expect(translated, "map cache: A's original view still translated to its clone");
        expect(cl::GetMapCache() == 1 || watching, "map cache mode 1 for this part");
        expect(watching || (h1 - h0 == 2 && m1 - m0 == 2),
               "map cache: C's view bound again without the lock (2 of 4 binds), A's through the lock");
        printf("Clones map cache: %s group, binds without the lock %llu, locked %llu\n", watching ? "watching" : "plain",
               (unsigned long long)(h1 - h0), (unsigned long long)(m1 - m0));
    }
    uint64_t mapMis0 = 0, mapChk0 = 0;  // scenarios 2 to 5 run with the view cache checked through the lock (mode 3)
    // View cache (clones_map_cache 2): C's view, known to map to itself, binds without the lock in the next focus group
    // and in a second outer group; A's original is translated; a view made at C's address takes the lock again; mode 3
    // checks its hits through the lock without a mismatch; the device hooks see a view made.
    {
        cl::SetMapCache(2);
        ID3D11ShaderResourceView* cv[1] = {srvC};
        ID3D11ShaderResourceView* nil[2] = {};
        uint64_t h0 = 0, m0 = 0, h1 = 0, m1 = 0, h2 = 0, m2 = 0, h3 = 0, m3 = 0;
        bool watching = cl::TestMapCache(h0, m0);
        cl::BeginGroup(ctx, cl::Focus);
        ctx->PSSetShaderResources(1, 1, cv);
        cl::EndGroup(ctx);
        cl::BeginGroup(ctx, cl::Focus);
        watching |= cl::TestMapCache(h0, m0);
        ctx->PSSetShaderResources(1, 1, cv);
        cl::TestMapCache(h1, m1);
        ctx->PSSetShaderResources(0, 1, &srvA);
        ID3D11ShaderResourceView* got = nullptr;
        ctx->PSGetShaderResources(0, 1, &got);
        const bool translated = got && got == A.at<ID3D11ShaderResourceView*>(0x70);
        if (got) got->Release();
        cl::TestMapCache(h2, m2);
        cl::TestViewMade(srvC);
        ctx->PSSetShaderResources(1, 1, cv);
        ctx->PSSetShaderResources(1, 1, cv);
        cl::TestMapCache(h3, m3);
        cl::EndGroup(ctx);
        expect(!watching, "view cache: no watching group");
        expect(h1 - h0 == 1 && m1 == m0, "view cache: C's view in the next focus group without the lock");
        expect(translated && m2 == m1 + 1, "view cache: A's original translated through the lock");
        expect(m3 - m2 == 1 && h3 - h2 == 1, "view cache: a view made at C's address takes the lock once");
        uint64_t o0 = 0, o1 = 0, l0 = 0, l1 = 0;
        cl::BeginGroup(ctx, cl::Outer);
        ctx->PSSetShaderResources(1, 1, cv);
        cl::EndGroup(ctx);
        cl::BeginGroup(ctx, cl::Outer);
        cl::TestMapCache(o0, l0);
        ctx->PSSetShaderResources(1, 1, cv);
        cl::TestMapCache(o1, l1);
        cl::EndGroup(ctx);
        expect(o1 - o0 == 1 && l1 == l0, "view cache: C's view in the second outer group without the lock");
        cl::SetMapCache(3);
        const uint64_t x0 = cl::MapMismatches();
        cl::BeginGroup(ctx, cl::Focus);
        ctx->PSSetShaderResources(1, 1, cv);
        ID3D11ShaderResourceView* ac[2] = {srvA, srvC};
        ctx->PSSetShaderResources(0, 2, ac);
        cl::EndGroup(ctx);
        cl::BeginGroup(ctx, cl::Outer);
        ctx->PSSetShaderResources(1, 1, cv);
        cl::EndGroup(ctx);
        expect(cl::MapMismatches() == x0, "view cache mode 3: no mismatch");
        cl::SetMapCache(3);
        mapMis0 = cl::MapMismatches();
        mapChk0 = cl::MapChecked();
        ctx->PSSetShaderResources(0, 2, nil);
        const uint64_t made0 = cl::TestViewsMade();
        ID3D11ShaderResourceView* extra = srv(texC);
        expect(cl::TestViewsMade() == made0 + 1, "the device hooks see a view made");
        if (extra) extra->Release();
        printf("Clones view cache: next group %s, outer %s, after a view made at its address %s, mode 3 mismatches "
               "%llu, views made seen %llu\n",
               h1 - h0 == 1 ? "hit" : "MISS", o1 - o0 == 1 ? "hit" : "MISS", m3 - m2 == 1 ? "locked once" : "WRONG",
               (unsigned long long)(cl::MapMismatches() - x0), (unsigned long long)(cl::TestViewsMade() - made0));
    }
    // An object destroyed inside a focus group gets its originals back at once; the list is watched again.
    cl::OnFrameStart(ctx, true);
    cl::BeginGroup(ctx, cl::Focus);
    cl::TestDestroy(false, &A);
    expect(A.at<void*>(0x58) == texA && A.at<void*>(0x70) == srvA && A.at<void*>(0x80) == rtvA &&
               A.at<uint16_t>(0x68) == 64,
           "A restored at destroy");
    cl::EndGroup(ctx);
    expect(B.at<void*>(0x58) == texB && arr78[0] == rtvA2 && R.at<uint16_t>(0x24) == 64,
           "the rest restored after the group");
    cl::OnFrameStart(ctx, true);
    st = cl::TestGet();
    expect(st.phase == 1 && st.textures == 2 && st.clones[1] == 0, "list watched again without A");
    // Off: no swap.
    cl::OnFrameStart(ctx, false);
    cl::BeginGroup(ctx, cl::Focus);
    expect(!cl::TestGet().swapped && B.at<void*>(0x58) == texB, "no swap while off");
    cl::EndGroup(ctx);
    const int bad1 = bad;
    const int translated1 = (int)cl::TestGet().translated;
    cl::Shutdown();

    // Scenario 2: outer smaller (32 x 24), focus at the game size. P: written by outer and focus; Q: written by outer,
    // read by focus (kept for outer); S: written by outer only.
    for (int k = 0; k < 4; ++k) {
        devSize(k)[0] = devInit[k][0];
        devSize(k)[1] = devInit[k][1];
        devDirty(k) = 0;
    }
    ID3D11Texture2D *texP = tex(64, 48), *texQ = tex(64, 48), *texS = tex(64, 48);
    ID3D11RenderTargetView *rtvP = rtv(texP), *rtvQ = rtv(texQ), *rtvS = rtv(texS);
    ID3D11ShaderResourceView* srvQ = srv(texQ);
    static const char* const names2[] = {"Fake P", "Fake Q", "Fake S"};
    FakeObj P, Q, S;
    FakeObj* objs2[] = {&P, &Q, &S};
    ID3D11Texture2D* objTex2[] = {texP, texQ, texS};
    void* objView2[] = {rtvP, rtvQ, rtvS};
    for (int i = 0; i < 3; ++i) {
        objs2[i]->at<void*>(0x58) = objTex2[i];
        objs2[i]->at<void*>(0x80) = objView2[i];
        objs2[i]->at<const char*>(0xf0) = names2[i];
        objs2[i]->at<uint16_t>(0x68) = 64;
        objs2[i]->at<uint16_t>(0x6a) = 48;
    }
    Q.at<void*>(0x70) = srvQ;
    cl::SetSizes(64, 48, 32, 24, 64, 48);
    for (FakeObj* o : objs2) cl::TestRegister(false, o);
    for (int f = 0; f < 17; ++f) {
        cl::OnFrameStart(ctx, true);
        if (f == 16) break;
        cl::BeginGroup(ctx, cl::Outer);
        for (ID3D11RenderTargetView* v : {rtvP, rtvQ, rtvS}) ctx->ClearRenderTargetView(v, green);
        cl::EndGroup(ctx);
        cl::BeginGroup(ctx, cl::Focus);
        ctx->ClearRenderTargetView(rtvP, blue);
        ctx->PSSetShaderResources(0, 1, &srvQ);
        cl::EndGroup(ctx);
    }
    st = cl::TestGet();
    expect(st.phase == 2 && st.textures == 3, "outer: ready, three textures listed");
    expect(st.clones[0] == 2 && st.clones[1] == 0, "outer clones for P and S (Q kept: focus reads it), none for focus");
    cl::OnFrameStart(ctx, true);
    cl::BeginGroup(ctx, cl::Outer);
    expect(cl::TestGet().swapped && size(P.at<ID3D11Texture2D*>(0x58)) == std::make_pair(32u, 24u) &&
               size(S.at<ID3D11Texture2D*>(0x58)) == std::make_pair(32u, 24u) && Q.at<void*>(0x58) == texQ,
           "outer group: P and S in 32 x 24 clones, Q the original");
    expect(devSize(0)[0] == 32 && devSize(0)[1] == 24, "outer group: device size swapped");
    cl::EndGroup(ctx);
    expect(P.at<void*>(0x58) == texP && S.at<void*>(0x58) == texS && devSize(0)[0] == 64, "outer: originals back");
    cl::BeginGroup(ctx, cl::Focus);
    expect(!cl::TestGet().swapped && P.at<void*>(0x58) == texP, "focus group at the game size: no swap");
    cl::EndGroup(ctx);
    // The desktop mirror: after the groups the game samples S, which only outer writes, so outer's clone is bound; Q
    // (kept) and P (focus writes it too) and a target view of S stay the originals, as does S before the outer group.
    {
        ID3D11ShaderResourceView *srvS = srv(texS), *srvP = srv(texP);
        ID3D11ShaderResourceView* nil[3] = {};
        auto boundTex = [&](ID3D11ShaderResourceView* v) {
            ctx->PSSetShaderResources(0, 1, &v);
            ID3D11ShaderResourceView* got = nullptr;
            ctx->PSGetShaderResources(0, 1, &got);
            ID3D11Resource* r = nullptr;
            if (got) got->GetResource(&r);
            if (r) r->Release();
            if (got) got->Release();
            ctx->PSSetShaderResources(0, 1, nil);
            return r;
        };
        const uint64_t reads0 = cl::TestGet().readsAfter;
        ID3D11Texture2D* cloneS = cl::CloneOf(texS, cl::Outer);
        for (int f = 0; f < 3; ++f) {
            cl::OnFrameStart(ctx, true);
            expect(boundTex(srvS) == texS, "mirror: S is the original before the frame's outer group");
            cl::BeginGroup(ctx, cl::Outer);
            ctx->ClearRenderTargetView(rtvS, f & 1 ? green : red);
            cl::EndGroup(ctx);
            cl::BeginGroup(ctx, cl::Focus);
            expect(boundTex(srvS) == texS, "mirror: S is the original in a focus group");
            cl::EndGroup(ctx);
            for (int i = 0; i < 2; ++i)
                expect(cloneS && boundTex(srvS) == cloneS, "mirror: S read after the groups is outer's clone");
            expect(boundTex(srvP) == texP && boundTex(srvQ) == texQ, "mirror: P and Q read after the groups stay");
            ctx->OMSetRenderTargets(1, &rtvS, nullptr);
            ID3D11RenderTargetView* target = nullptr;
            ctx->OMGetRenderTargets(1, &target, nullptr);
            expect(target == rtvS, "mirror: a target view of S after the groups stays the original's");
            if (target) target->Release();
            ctx->OMSetRenderTargets(0, nullptr, nullptr);
        }
        expect(cl::TestGet().readsAfter == reads0 + 6, "mirror: six reads sent to outer's clone");
        expect(cloneS && pixel(cloneS) == 0xFF0000FFu && pixel(texS) == 0xFF00FF00u,
               "mirror: the clone has the latest image (red), the original the learning's (green)");
        // Clones off (menus, hotkey): the original again.
        cl::OnFrameStart(ctx, false);
        cl::BeginGroup(ctx, cl::Outer);
        cl::EndGroup(ctx);
        expect(boundTex(srvS) == texS, "mirror: S is the original while clones are off");
        printf("Clones desktop mirror: %llu reads of outer's image sent to its clone\n",
               (unsigned long long)(cl::TestGet().readsAfter - reads0));
        srvS->Release();
        srvP->Release();
    }
    cl::Shutdown();
    // Scenario 2c (issue #10): outer smaller again, with H (1/2). Loading frames write only H: their groups do not count.
    // Then the learning misses Q (nobody writes it); outer binding Q with clones in starts the learning again, after which
    // Q has its clone. Last, a list whose only texture outer writes in the game's size is kept for focus gets no outer
    // clones (outer stays at the game's size).
    {
        auto resetDev = [&] {
            for (int k = 0; k < 4; ++k) {
                devSize(k)[0] = devInit[k][0];
                devSize(k)[1] = devInit[k][1];
                devDirty(k) = 0;
            }
        };
        ID3D11Texture2D* texH = tex(32, 24);
        ID3D11RenderTargetView* rtvH = rtv(texH);
        FakeObj H;
        H.at<void*>(0x58) = texH;
        H.at<void*>(0x80) = rtvH;
        H.at<const char*>(0xf0) = "Fake H";
        H.at<uint16_t>(0x68) = 32;
        H.at<uint16_t>(0x6a) = 24;
        FakeObj* objs2c[] = {&P, &Q, &S, &H};
        auto frames = [&](int n, std::initializer_list<ID3D11RenderTargetView*> outerW,
                          std::initializer_list<ID3D11RenderTargetView*> focusW, bool focusReadsQ) {
            for (int f = 0; f < n; ++f) {
                cl::OnFrameStart(ctx, true);
                cl::BeginGroup(ctx, cl::Outer);
                for (ID3D11RenderTargetView* v : outerW) ctx->ClearRenderTargetView(v, green);
                cl::EndGroup(ctx);
                cl::BeginGroup(ctx, cl::Focus);
                for (ID3D11RenderTargetView* v : focusW) ctx->ClearRenderTargetView(v, blue);
                if (focusReadsQ) ctx->PSSetShaderResources(0, 1, &srvQ);
                cl::EndGroup(ctx);
            }
            cl::OnFrameStart(ctx, true);
        };
        resetDev();
        cl::SetSizes(64, 48, 32, 24, 64, 48);
        for (FakeObj* o : objs2c) cl::TestRegister(false, o);
        frames(20, {rtvH}, {rtvH}, false);
        st = cl::TestGet();
        expect(st.phase == 1 && st.learned[0] == 0 && st.learned[1] == 0 && st.learnSkipped == 40,
               "issue #10: loading groups (only H, 1/2, written) not counted, still learning");
        frames(16, {rtvP, rtvS, rtvH}, {rtvP}, false);
        st = cl::TestGet();
        expect(st.phase == 2 && st.clones[0] == 3 && st.relearns == 0,
               "issue #10: learned on drawing groups: outer clones P, S and H (Q missed)");
        // A group with clones binding a clone's view: nothing missed.
        cl::BeginGroup(ctx, cl::Outer);
        ID3D11RenderTargetView* cloneRtvP = P.at<ID3D11RenderTargetView*>(0x80);
        ctx->OMSetRenderTargets(1, &cloneRtvP, nullptr);
        cl::OnOMSetRenderTargets(ctx, 1, &cloneRtvP, nullptr, nullptr);
        cl::EndGroup(ctx);
        cl::OnFrameStart(ctx, true);
        st = cl::TestGet();
        expect(st.phase == 2 && st.relearns == 0, "issue #10: a clone's view bound: no new learning");
        // Q (neither kind wrote it while learning) bound in a group with clones: learning again.
        cl::BeginGroup(ctx, cl::Outer);
        expect(cl::TestGet().swapped && Q.at<void*>(0x58) == texQ, "issue #10: outer swapped in, Q the original");
        ctx->OMSetRenderTargets(1, &rtvQ, nullptr);
        cl::OnOMSetRenderTargets(ctx, 1, &rtvQ, nullptr, nullptr);
        cl::EndGroup(ctx);
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        cl::OnFrameStart(ctx, true);
        st = cl::TestGet();
        expect(st.phase == 1 && st.relearns == 1 && st.clones[0] == 0 && P.at<void*>(0x58) == texP,
               "issue #10: missed Q starts the learning again, clones dropped");
        frames(16, {rtvP, rtvS, rtvH}, {rtvP}, false);
        st = cl::TestGet();
        expect(st.phase == 2 && st.clones[0] == 4 && st.relearns == 1,
               "issue #10: learned again: outer clones P, Q, S and H (Q counts as written)");
        cl::BeginGroup(ctx, cl::Outer);
        expect(size(Q.at<ID3D11Texture2D*>(0x58)) == std::make_pair(32u, 24u), "issue #10: Q in its 32 x 24 clone");
        ctx->OMSetRenderTargets(1, &rtvQ, nullptr);
        cl::OnOMSetRenderTargets(ctx, 1, &rtvQ, nullptr, nullptr);
        cl::EndGroup(ctx);
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        cl::OnFrameStart(ctx, true);
        expect(cl::TestGet().phase == 2 && cl::TestGet().relearns == 1,
               "issue #10: Q's original bound after it was learned: no new learning");
        cl::Shutdown();
        // Only Q (kept for focus) in the game's size written by outer, and H: no outer clones. Focus writes P (its
        // groups count too).
        resetDev();
        cl::SetSizes(64, 48, 32, 24, 64, 48);
        for (FakeObj* o : objs2c) cl::TestRegister(false, o);
        frames(16, {rtvQ, rtvH}, {rtvP}, true);
        st = cl::TestGet();
        expect(st.phase == 3 && st.setFailed[0] && st.clones[0] == 0,
               "issue #10: no outer clone in the game's size: outer off for this list");
        cl::BeginGroup(ctx, cl::Outer);
        expect(!cl::TestGet().swapped && devSize(0)[0] == 64 && H.at<void*>(0x58) == texH,
               "issue #10: outer group without clones keeps the game's size");
        cl::EndGroup(ctx);
        cl::Shutdown();
        rtvH->Release();
        texH->Release();
    }
    // Scenario 2b (MVR B20 K4): the same with the identity focus set (SetFocusIdentity): P, which focus writes, is its
    // own focus clone (no memory), so focus R gets a twin of the engine's texture; eye 0 keeps the engine's texture.
    for (int k = 0; k < 4; ++k) {
        devSize(k)[0] = devInit[k][0];
        devSize(k)[1] = devInit[k][1];
        devDirty(k) = 0;
    }
    cl::SetSizes(64, 48, 32, 24, 64, 48);
    cl::SetFocusIdentity(true);
    for (FakeObj* o : objs2) cl::TestRegister(false, o);
    for (int f = 0; f < 17; ++f) {
        cl::OnFrameStart(ctx, true);
        if (f == 16) break;
        cl::BeginGroup(ctx, cl::Outer);
        for (ID3D11RenderTargetView* v : {rtvP, rtvQ, rtvS}) ctx->ClearRenderTargetView(v, green);
        cl::EndGroup(ctx);
        cl::BeginGroup(ctx, cl::Focus);
        ctx->ClearRenderTargetView(rtvP, blue);
        ctx->PSSetShaderResources(0, 1, &srvQ);
        cl::EndGroup(ctx);
    }
    st = cl::TestGet();
    expect(st.phase == 2 && st.clones[cl::Outer] == 2 && st.clones[cl::Focus] == 1,
           "identity: outer clones P and S, focus's identity clone P");
    cl::OnFrameStart(ctx, true);
    expect(cl::CloneOf(texP, cl::Focus) == texP && !cl::CloneOf(texQ, cl::Focus), "identity: P's focus clone is P");
    expect(cl::IsClone(texP) && !cl::IsClone(texQ), "identity: P counts as a clone, Q not");
    cl::WantTwin(texP);
    expect(!cl::HasTwin(texP), "identity: no twin before the frame start");
    cl::OnFrameStart(ctx, true);
    expect(cl::HasTwin(texP) && cl::TestGet().twins == 1, "identity: P's twin made");
    cl::SetFocusEye(1);
    ID3D11Texture2D* twinP = cl::CloneOf(texP, cl::Focus);
    expect(twinP && twinP != texP && size(twinP) == std::make_pair(64u, 48u), "identity eye 1: CloneOf gives P's twin");
    expect(twinP && pixel(twinP) == pixel(texP), "identity: the twin starts with the engine texture's contents");
    cl::BeginGroup(ctx, cl::Focus);
    expect(cl::TestGet().swapped && P.at<void*>(0x58) == twinP && P.at<void*>(0x80) != rtvP && Q.at<void*>(0x58) == texQ,
           "identity eye 1 swap: P's twin and its view in the fields, Q the original");
    ctx->ClearRenderTargetView(P.at<ID3D11RenderTargetView*>(0x80), red);
    cl::EndGroup(ctx);
    expect(P.at<void*>(0x58) == texP && P.at<void*>(0x80) == rtvP, "identity: P's fields back after the eye 1 group");
    expect(twinP && pixel(twinP) == 0xFF0000FFu && pixel(texP) == 0xFFFF0000u,
           "identity eye 1 wrote the twin (red), the engine's texture kept focus L's (blue)");
    cl::SetFocusEye(0);
    expect(cl::CloneOf(texP, cl::Focus) == texP, "identity eye 0: CloneOf gives the engine's texture");
    cl::BeginGroup(ctx, cl::Focus);
    ID3D11RenderTargetView* idRtv = P.at<ID3D11RenderTargetView*>(0x80);
    ID3D11Resource* idRes = nullptr;
    if (idRtv) idRtv->GetResource(&idRes);
    expect(P.at<void*>(0x58) == texP && idRes == texP, "identity eye 0 swap: the engine's texture (a view of ours on it)");
    if (idRes) idRes->Release();
    ctx->ClearRenderTargetView(idRtv, green);
    cl::EndGroup(ctx);
    expect(pixel(texP) == 0xFF00FF00u && pixel(twinP) == 0xFF0000FFu,
           "identity eye 0 wrote the engine's texture (green), the twin kept eye 1's (red)");
    st = cl::TestGet();
    expect(st.leaks == 0, "identity: no leaks");
    cl::Shutdown();
    cl::SetFocusIdentity(false);
    const int bad2 = bad;

    // Scenario 3 (MVR B17): a two-slice array in place of an engine texture. G: eye size, written by outer and focus,
    // its SRV at +0x70 and RTV at +0x80, a second RTV in a render target's array, a view X the engine keeps elsewhere.
    for (int k = 0; k < 4; ++k) {
        devSize(k)[0] = devInit[k][0];
        devSize(k)[1] = devInit[k][1];
        devDirty(k) = 0;
    }
    post.at<int32_t>(0x100) = 64;
    post.at<int32_t>(0x104) = 48;
    cl::SetSizes(64, 48, 64, 48, 32, 24);
    ID3D11Texture2D* texG = tex(64, 48);
    ID3D11ShaderResourceView* srvG = srv(texG);
    ID3D11RenderTargetView *rtvG = rtv(texG), *rtvG2 = rtv(texG), *rtvGX = rtv(texG);
    static const char* const names3[] = {"Fake G", "Fake RT G"};
    FakeObj G, RG;
    G.at<void*>(0x58) = texG;
    G.at<void*>(0x70) = srvG;
    G.at<void*>(0x80) = rtvG;
    G.at<const char*>(0xf0) = names3[0];
    G.at<uint16_t>(0x68) = 64;
    G.at<uint16_t>(0x6a) = 48;
    void* arrG[1] = {rtvG2};
    RG.at<uint16_t>(0x24) = 64;
    RG.at<uint16_t>(0x26) = 48;
    RG.at<uint16_t>(0x66) = 1;
    RG.at<void**>(0x78) = arrG;
    RG.at<const char*>(0xb8) = names3[1];
    cl::TestRegister(false, &G);
    cl::TestRegister(true, &RG);
    for (int f = 0; f < 17; ++f) {
        cl::OnFrameStart(ctx, true);
        if (f == 16) break;
        cl::BeginGroup(ctx, cl::Outer);
        ctx->ClearRenderTargetView(rtvG, green);
        cl::EndGroup(ctx);
        cl::BeginGroup(ctx, cl::Focus);
        ctx->ClearRenderTargetView(G.at<ID3D11RenderTargetView*>(0x80), blue);
        cl::EndGroup(ctx);
    }
    st = cl::TestGet();
    expect(st.phase == 2 && st.clones[1] == 1, "B17: ready with G's focus clone");
    ctx->ClearRenderTargetView(rtvG, red);  // the contents slice 0 starts with
    auto arraySize = [](ID3D11Texture2D* t) {
        D3D11_TEXTURE2D_DESC d{};
        if (t) t->GetDesc(&d);
        return d.ArraySize;
    };
    auto resOf = [](void* v) {
        ID3D11Resource* r = nullptr;
        static_cast<ID3D11View*>(v)->GetResource(&r);
        if (r) r->Release();
        return (void*)r;
    };
    cl::WantArray(texG);
    expect(!cl::IsArray(G.at<ID3D11Resource*>(0x58)), "B17: no array before the frame start");
    // View cache: G's old SRV is noted as mapping to itself in an outer group before the array replaces G.
    {
        uint64_t h0 = 0, m0 = 0, h1 = 0, m1 = 0;
        cl::BeginGroup(ctx, cl::Outer);
        ctx->PSSetShaderResources(0, 1, &srvG);
        cl::TestMapCache(h0, m0);
        ctx->PSSetShaderResources(0, 1, &srvG);
        cl::TestMapCache(h1, m1);
        ctx->PSSetShaderResources(0, 2, none);
        cl::EndGroup(ctx);
        expect(h1 - h0 == 1 && m1 == m0, "B17 view cache: G's old SRV from the cache before the array");
    }
    cl::OnFrameStart(ctx, true);
    ID3D11Texture2D* arrTex = G.at<ID3D11Texture2D*>(0x58);
    expect(arrTex != texG && cl::IsArray(arrTex) && arraySize(arrTex) == 2 && size(arrTex) == size(texG),
           "B17: G's texture replaced by a two-slice array of its size");
    ID3D11ShaderResourceView* srvArr = G.at<ID3D11ShaderResourceView*>(0x70);
    ID3D11RenderTargetView* rtvArr = G.at<ID3D11RenderTargetView*>(0x80);
    expect(srvArr != srvG && rtvArr != rtvG && arrG[0] != rtvG2 && resOf(srvArr) == arrTex && resOf(rtvArr) == arrTex &&
               resOf(arrG[0]) == arrTex,
           "B17: the field views and the render target's view are views of the array");
    D3D11_RENDER_TARGET_VIEW_DESC rvd{};
    rtvArr->GetDesc(&rvd);
    expect(rvd.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D, "B17: the array's views keep the engine's TEXTURE2D");
    expect(pixel(arrTex) == 0xFF0000FFu, "B17: slice 0 starts with the texture's contents (red)");
    st = cl::TestGet();
    ID3D11Texture2D* cloneG = cl::CloneOf(arrTex, cl::Focus);
    expect(st.arrays == 1 && st.phase == 2 && st.clones[1] == 1 && cloneG && arraySize(cloneG) == 1 &&
               size(cloneG) == std::make_pair(32u, 24u),
           "B17: one array, focus's clone made again (single, 32 x 24)");
    {
        cl::BeginGroup(ctx, cl::Outer);
        ctx->PSSetShaderResources(0, 1, &srvG);
        ID3D11ShaderResourceView* outerG = nullptr;
        ctx->PSGetShaderResources(0, 1, &outerG);
        expect(outerG == srvArr, "B17 view cache: G's old SRV, known as itself before the array, bound as the array's");
        if (outerG) outerG->Release();
        ctx->PSSetShaderResources(0, 2, none);
        cl::EndGroup(ctx);
    }
    // Outside the groups: a clear through view X goes to slice 0 of the array; the old texture keeps red.
    ctx->ClearRenderTargetView(rtvGX, green);
    uint32_t oldPx = 0;
    {
        cl::RawScope raw;
        oldPx = pixel(texG);
    }
    expect(pixel(arrTex) == 0xFF00FF00u && oldPx == 0xFF0000FFu, "B17: a view kept elsewhere clears the array");
    st = cl::TestGet();
    expect(st.arrayLazy == 1 && st.arrayFixes >= 1, "B17: one view made on the array for view X");
    // A bind of the engine's old SRV gets the array's.
    ctx->PSSetShaderResources(0, 1, &srvG);
    ID3D11ShaderResourceView* boundG = nullptr;
    ctx->PSGetShaderResources(0, 1, &boundG);
    expect(boundG == srvArr, "B17: the engine's old SRV bound as the array's");
    if (boundG) boundG->Release();
    ctx->PSSetShaderResources(0, 2, none);
    // CopyResource between the array and a single texture copies slice 0.
    ID3D11Texture2D* texS1 = tex(64, 48);
    const uint64_t copies0 = cl::TestGet().arrayCopies;
    ctx->CopyResource(texS1, arrTex);
    expect(pixel(texS1) == 0xFF00FF00u && cl::TestGet().arrayCopies > copies0, "B17: CopyResource array -> single");
    // A focus group swaps the clone in; after it the array's views are back.
    cl::OnFrameStart(ctx, true);
    cl::BeginGroup(ctx, cl::Focus);
    expect(cl::TestGet().swapped && G.at<void*>(0x58) == cloneG, "B17: focus group with G's clone");
    cl::EndGroup(ctx);
    expect(G.at<void*>(0x58) == arrTex && G.at<void*>(0x70) == srvArr && G.at<void*>(0x80) == rtvArr &&
               arrG[0] != rtvG2,
           "B17: the array and its views back after the focus group");
    // Destroyed objects get the engine's own texture and views back.
    cl::TestDestroy(true, &RG);
    expect(arrG[0] == rtvG2, "B17: the render target's view back at its destroy");
    cl::TestDestroy(false, &G);
    expect(G.at<void*>(0x58) == texG && G.at<void*>(0x70) == srvG && G.at<void*>(0x80) == rtvG,
           "B17: G's texture and views back at its destroy");
    cl::OnFrameStart(ctx, true);
    st = cl::TestGet();
    expect(st.arrays == 0 && !cl::IsArray(arrTex), "B17: no array left");
    cl::Shutdown();
    const int bad3 = bad;

    // Scenario 4 (MVR B12 step 5): a three-slice array whose slices 1 and 2 are focus L's and focus R's clone. H: eye
    // size, written by outer and focus, its RTV at +0x80, a second RTV in a render target's array.
    cl::SetSizes(64, 48, 64, 48, 32, 24);
    ID3D11Texture2D* texH = tex(64, 48);
    ID3D11RenderTargetView *rtvH = rtv(texH), *rtvH2 = rtv(texH);
    static const char* const names4[] = {"Fake H", "Fake RT H"};
    FakeObj H, RH;
    H.at<void*>(0x58) = texH;
    H.at<void*>(0x80) = rtvH;
    H.at<const char*>(0xf0) = names4[0];
    H.at<uint16_t>(0x68) = 64;
    H.at<uint16_t>(0x6a) = 48;
    void* arrH[1] = {rtvH2};
    RH.at<uint16_t>(0x24) = 64;
    RH.at<uint16_t>(0x26) = 48;
    RH.at<uint16_t>(0x66) = 1;
    RH.at<void**>(0x78) = arrH;
    RH.at<const char*>(0xb8) = names4[1];
    cl::TestRegister(false, &H);
    cl::TestRegister(true, &RH);
    for (int f = 0; f < 17; ++f) {
        cl::OnFrameStart(ctx, true);
        if (f == 16) break;
        cl::BeginGroup(ctx, cl::Outer);
        ctx->ClearRenderTargetView(rtvH, green);
        cl::EndGroup(ctx);
        cl::BeginGroup(ctx, cl::Focus);
        ctx->ClearRenderTargetView(H.at<ID3D11RenderTargetView*>(0x80), blue);
        cl::EndGroup(ctx);
    }
    expect(cl::TestGet().phase == 2 && cl::TestGet().clones[1] == 1, "slices: ready with H's focus clone");
    cl::WantArray(texH, 3);
    cl::OnFrameStart(ctx, true);
    ID3D11Texture2D* arr3 = H.at<ID3D11Texture2D*>(0x58);
    expect(arr3 != texH && cl::IsArray(arr3) && arraySize(arr3) == 3 && size(arr3) == size(texH),
           "slices: H's texture replaced by a three-slice array of its size");
    uint32_t sw = 0, shh = 0;
    expect(cl::CloneOf(arr3, cl::Focus) == arr3 && cl::FocusSlice(arr3, 0, &sw, &shh) == 1 && sw == 32 && shh == 24 &&
               cl::FocusSlice(arr3, 1) == 1,
           "slices: focus's clone is slice 1 of the array (32 x 24), focus R shares it before its twin");
    // Slice k's pixel (0, 0).
    auto slicePixel = [&](ID3D11Texture2D* t, UINT k) {
        D3D11_TEXTURE2D_DESC d{};
        t->GetDesc(&d);
        d.ArraySize = 1;
        d.Usage = D3D11_USAGE_STAGING;
        d.BindFlags = 0;
        d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ID3D11Texture2D* s = nullptr;
        uint32_t px = 0;
        if (SUCCEEDED(dev->CreateTexture2D(&d, nullptr, &s))) {
            cl::RawScope raw;
            ctx->CopySubresourceRegion(s, 0, 0, 0, 0, t, D3D11CalcSubresource(0, k, d.MipLevels), nullptr);
            D3D11_MAPPED_SUBRESOURCE m{};
            if (SUCCEEDED(ctx->Map(s, 0, D3D11_MAP_READ, 0, &m))) {
                px = *(const uint32_t*)m.pData;
                ctx->Unmap(s, 0);
            }
            s->Release();
        }
        return px;
    };
    auto rtvSlice = [](void* v) {
        D3D11_RENDER_TARGET_VIEW_DESC d{};
        if (v) static_cast<ID3D11RenderTargetView*>(v)->GetDesc(&d);
        return d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY && d.Texture2DArray.ArraySize == 1
                   ? (int)d.Texture2DArray.FirstArraySlice
                   : -1;
    };
    ctx->ClearRenderTargetView(H.at<ID3D11RenderTargetView*>(0x80), green);  // slice 0 (outside the groups)
    // The array's own view bound and a viewport of the original set before the group: slice 1 at focus's size in it.
    ID3D11RenderTargetView* hOwn = H.at<ID3D11RenderTargetView*>(0x80);
    ctx->OMSetRenderTargets(1, &hOwn, nullptr);
    viewport(64, 48);
    cl::BeginGroup(ctx, cl::Focus);
    ID3D11RenderTargetView* hBound = nullptr;
    ctx->OMGetRenderTargets(1, &hBound, nullptr);
    expect(rtvSlice(hBound) == 1 && boundViewport() == std::make_pair(32.0f, 24.0f),
           "slices: the bound view goes to slice 1, the original's viewport scaled to focus's size");
    if (hBound) hBound->Release();
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    void* hRtv = H.at<void*>(0x80);
    expect(cl::TestGet().swapped && H.at<void*>(0x58) == arr3 && resOf(hRtv) == arr3 && rtvSlice(hRtv) == 1 &&
               rtvSlice(arrH[0]) == 1 && H.at<uint16_t>(0x68) == 32 && RH.at<uint16_t>(0x24) == 32,
           "slices: focus L's fields hold the array, views of slice 1 and focus's size");
    ctx->ClearRenderTargetView((ID3D11RenderTargetView*)hRtv, blue);
    cl::EndGroup(ctx);
    expect(H.at<void*>(0x58) == arr3 && rtvSlice(H.at<void*>(0x80)) == -1 && H.at<uint16_t>(0x68) == 64,
           "slices: the array's own views back after the focus group");
    expect(slicePixel(arr3, 0) == 0xFF00FF00u && slicePixel(arr3, 1) == 0xFFFF0000u,
           "slices: focus L's clear in slice 1, slice 0 kept");
    // Focus R's twin: slice 2, no texture, nothing copied.
    cl::WantTwin(arr3);
    cl::OnFrameStart(ctx, true);
    expect(cl::HasTwin(arr3) && cl::FocusSlice(arr3, 1) == 2 && cl::FocusSlice(arr3, 0) == 1 &&
               cl::TestGet().twinViews == 2 && cl::TestGet().twins == 1,
           "slices: focus R's twin is slice 2 (two views)");
    cl::SetFocusEye(1);
    expect(cl::CloneOf(arr3, cl::Focus) == arr3, "slices: eye 1's clone is the array too");
    cl::BeginGroup(ctx, cl::Focus);
    expect(rtvSlice(H.at<void*>(0x80)) == 2 && rtvSlice(arrH[0]) == 2 && H.at<uint16_t>(0x68) == 32,
           "slices: focus R's fields hold views of slice 2");
    ctx->ClearRenderTargetView(H.at<ID3D11RenderTargetView*>(0x80), red);
    // A view the engine keeps elsewhere (the array's slice 0 RTV) goes to focus R's slice.
    ID3D11RenderTargetView* mappedH[8] = {};
    ID3D11DepthStencilView* mappedHd = nullptr;
    ID3D11RenderTargetView* keptH = rtv(arr3);
    const bool mappedHok = cl::MapTargets(ctx, 1, &keptH, nullptr, mappedH, &mappedHd, nullptr);
    expect(mappedHok && rtvSlice(mappedH[0]) == 2, "slices: a view kept outside the fields goes to slice 2 for focus R");
    cl::EndGroup(ctx);
    cl::SetFocusEye(0);
    expect(slicePixel(arr3, 0) == 0xFF00FF00u && slicePixel(arr3, 1) == 0xFFFF0000u &&
               slicePixel(arr3, 2) == 0xFF0000FFu,
           "slices: focus R's clear in slice 2, slices 0 and 1 kept");
    // An outer group binds the array's own views (slice 0) as they are.
    cl::BeginGroup(ctx, cl::Outer);
    ID3D11RenderTargetView* mappedO[8] = {};
    ID3D11DepthStencilView* mappedOd = nullptr;
    const bool mappedOk2 = cl::MapTargets(ctx, 1, &keptH, nullptr, mappedO, &mappedOd, nullptr);
    expect(!mappedOk2 || mappedO[0] == keptH, "slices: an outer group's bind of the array stays slice 0");
    cl::EndGroup(ctx);
    keptH->Release();
    cl::TestDestroy(true, &RH);
    cl::TestDestroy(false, &H);
    expect(H.at<void*>(0x58) == texH && H.at<void*>(0x80) == rtvH, "slices: H's texture and views back at its destroy");
    cl::OnFrameStart(ctx, true);
    expect(cl::TestGet().arrays == 0 && !cl::IsArray(arr3), "slices: no array left");
    cl::Shutdown();

    // Scenario 4c (MVR four views): an array of four slices from the engine's texture and from arrays of two and three
    // slices, with focus's clones as textures of their own (the G-buffer) and as slices 1 and 2 (the live track map).
    for (int own = 0; own < 2; ++own)
        for (UINT from : {1u, 2u, 3u}) {
            const int before = bad;
            cl::SetSizes(64, 48, 64, 48, 32, 24);
            ID3D11Texture2D* texV = tex(64, 48);
            ID3D11RenderTargetView* rtvV = rtv(texV);
            FakeObj V;
            V.at<void*>(0x58) = texV;
            V.at<void*>(0x80) = rtvV;
            V.at<const char*>(0xf0) = "Fake V";
            V.at<uint16_t>(0x68) = 64;
            V.at<uint16_t>(0x6a) = 48;
            cl::TestRegister(false, &V);
            for (int f = 0; f < 17; ++f) {
                cl::OnFrameStart(ctx, true);
                if (f == 16) break;
                cl::BeginGroup(ctx, cl::Outer);
                ctx->ClearRenderTargetView(rtvV, green);
                cl::EndGroup(ctx);
                cl::BeginGroup(ctx, cl::Focus);
                ctx->ClearRenderTargetView(V.at<ID3D11RenderTargetView*>(0x80), blue);
                cl::EndGroup(ctx);
            }
            expect(cl::TestGet().phase == 2 && cl::TestGet().clones[1] == 1, "four slices: ready with V's focus clone");
            if (from > 1) {
                cl::WantArray(texV, from);
                cl::OnFrameStart(ctx, true);
                cl::WantTwin(V.at<ID3D11Texture2D*>(0x58));
                cl::OnFrameStart(ctx, true);
                expect(arraySize(V.at<ID3D11Texture2D*>(0x58)) == from, "four slices: the smaller array first");
            }
            ctx->ClearRenderTargetView(V.at<ID3D11RenderTargetView*>(0x80), red);  // what slice 0 has to keep
            ID3D11Texture2D* const small4 = V.at<ID3D11Texture2D*>(0x58);
            // Outer R's own copy: a texture of its own, or slice 2 of the array of four slices.
            ID3D11Texture2D* taken = tex(64, 48);
            const auto right = [&](ID3D11Texture2D* shared, bool sliced) {
                cl::WantRight(shared);
                expect(!cl::RightOf(shared), "outer R's copy: made at the frame start");
                cl::OnFrameStart(ctx, true);
                UINT slice = 9;
                ID3D11Texture2D* const own2 = cl::RightOf(shared, &slice);
                expect(own2 && (sliced ? own2 == shared && slice == cl::kRightSlice : own2 != shared && slice == 0), "outer R's copy: there");
                if (!own2) return;
                ID3D11ShaderResourceView *view = nullptr, *got = nullptr, *none = nullptr;
                const CD3D11_SHADER_RESOURCE_VIEW_DESC like(D3D11_SRV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 1);  // as the engine's
                expect(SUCCEEDED(dev->CreateShaderResourceView(shared, &like, &view)), "outer R's copy: a view");
                ctx->ClearRenderTargetView(V.at<ID3D11RenderTargetView*>(0x80), red);
                cl::BeginGroup(ctx, cl::Outer);
                ctx->PSSetShaderResources(0, 1, &view);
                const auto boundTo = [&](ID3D11Texture2D* t, UINT s) {
                    ctx->PSGetShaderResources(0, 1, &got);
                    D3D11_SHADER_RESOURCE_VIEW_DESC d{};
                    if (got) got->GetDesc(&d);
                    const bool ok = got && resOf(got) == t && (d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY ? d.Texture2DArray.FirstArraySlice : 0) == s;
                    if (got) got->Release();
                    return ok;
                };
                cl::SetRight(ctx, true);
                expect(cl::RightIn() && boundTo(own2, slice), "outer R's copy: the bound view goes to it");
                ctx->ClearRenderTargetView(V.at<ID3D11RenderTargetView*>(0x80), blue);
                ctx->PSSetShaderResources(0, 1, &none);
                ctx->PSSetShaderResources(0, 1, &view);
                expect(boundTo(own2, slice), "outer R's copy: a bind goes to it");
                ctx->CopyResource(taken, shared);
                cl::SetRight(ctx, false);
                expect(!cl::RightIn() && boundTo(shared, 0), "outer R's copy: outer L's view is back");
                ctx->PSSetShaderResources(0, 1, &none);
                cl::EndGroup(ctx);
                expect(slicePixel(shared, 0) == 0xFF0000FFu && slicePixel(own2, slice) == 0xFFFF0000u && pixel(taken) == 0xFFFF0000u,
                       "outer R's copy: written and read, the shared texture kept");
                expect(sliced || cl::Original(own2) == shared, "outer R's copy: its original");
                view->Release();
            };
            if (from == 1) right(small4, false);
            cl::WantFourSlices(small4, own != 0);
            expect(V.at<void*>(0x58) == small4, "four slices: nothing changes before the frame start");
            cl::OnFrameStart(ctx, true);
            ID3D11Texture2D* const arr4 = V.at<ID3D11Texture2D*>(0x58);
            expect(arr4 != texV && arr4 != small4 && cl::IsArray(arr4) && arraySize(arr4) == 4 && size(arr4) == size(texV) &&
                       cl::TestGet().arrays == 1 && resOf(V.at<void*>(0x80)) == arr4,
                   "four slices: one array of four slices in the fields");
            expect(slicePixel(arr4, 0) == 0xFF0000FFu, "four slices: slice 0 keeps the contents");
            expect(cl::IsScratchArray(arr4) == (own != 0) && !cl::IsScratchArray(texV), "four slices: scratch or not");
            cl::WantTwin(arr4);
            cl::OnFrameStart(ctx, true);
            expect(cl::HasTwin(arr4), "four slices: focus R's twin");
            // What the pass writes into the slices from 1 on, and focus's own groups.
            ID3D11RenderTargetView* rest = nullptr;
            const CD3D11_RENDER_TARGET_VIEW_DESC rd(D3D11_RTV_DIMENSION_TEXTURE2DARRAY, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 1, 3);
            const float grey[4] = {0.0f, 1.0f, 1.0f, 1.0f};
            expect(SUCCEEDED(dev->CreateRenderTargetView(arr4, &rd, &rest)), "four slices: a view of slices 1 to 3");
            {
                cl::RawScope raw;
                if (rest) ctx->ClearRenderTargetView(rest, grey);
            }
            ID3D11Texture2D* eyeTex[2] = {};
            for (int eye = 0; eye < 2; ++eye) {
                cl::SetFocusEye(eye);
                expect(cl::FocusEye() == eye, "four slices: the focus eye that is set");
                eyeTex[eye] = cl::CloneOf(arr4, cl::Focus);
                cl::BeginGroup(ctx, cl::Focus);
                ctx->ClearRenderTargetView(V.at<ID3D11RenderTargetView*>(0x80), eye ? green : blue);
                cl::EndGroup(ctx);
            }
            cl::SetFocusEye(0);
            const uint32_t kL = 0xFFFF0000u, kR = 0xFF00FF00u, kPass = 0xFFFFFF00u;
            if (own)
                expect(eyeTex[0] && eyeTex[1] && eyeTex[0] != arr4 && eyeTex[1] != arr4 && eyeTex[0] != eyeTex[1] &&
                           size(eyeTex[0]) == std::make_pair(32u, 24u) && size(eyeTex[1]) == std::make_pair(32u, 24u) &&
                           pixel(eyeTex[0]) == kL && pixel(eyeTex[1]) == kR && slicePixel(arr4, 1) == kPass &&
                           slicePixel(arr4, 2) == kPass && slicePixel(arr4, 3) == kPass,
                       "four slices, own clones: focus writes its textures, slices 1 to 3 keep the pass's images");
            else
                expect(eyeTex[0] == arr4 && eyeTex[1] == arr4 && cl::FocusSlice(arr4, 0) == 1 &&
                           cl::FocusSlice(arr4, 1) == 3 && slicePixel(arr4, 1) == kL && slicePixel(arr4, 3) == kR &&
                           slicePixel(arr4, 2) == kPass,
                       "four slices: focus L writes slice 1, focus R slice 3, slice 2 keeps the pass's image");
            expect(slicePixel(arr4, 0) == 0xFF0000FFu, "four slices: focus leaves slice 0");
            right(arr4, true);
            cl::DropRight();
            expect(!cl::RightOf(arr4), "outer R's copy: dropped");
            taken->Release();
            // Asked again: the same array stays.
            cl::WantFourSlices(arr4, own != 0);
            cl::OnFrameStart(ctx, true);
            expect(V.at<void*>(0x58) == arr4, "four slices: the array stays when asked for again");
            if (rest) rest->Release();
            cl::TestDestroy(false, &V);
            expect(V.at<void*>(0x58) == texV && V.at<void*>(0x80) == rtvV, "four slices: the engine's own back at the destroy");
            cl::OnFrameStart(ctx, true);
            expect(cl::TestGet().arrays == 0 && !cl::IsArray(arr4) && !cl::IsScratchArray(arr4) && cl::TestGet().leaks == 0,
                   "four slices: no array left");
            cl::Shutdown();
            rtvV->Release();
            texV->Release();
            if (bad != before) printf("  four slices: from %u slice%s, %s clones\n", from, from > 1 ? "s" : "", own ? "own" : "slices as");
        }

    // Scenario 4d (MVR four views): the windscreen glass in outer L's and outer R's group. The scene's depth is a texture of the
    // engine, then an array of four slices whose slice 2 is outer R's own; the glass must test the depth of its own eye.
    {
        cl::SetSizes(64, 48, 64, 48, 32, 24);
        const CD3D11_TEXTURE2D_DESC zd(DXGI_FORMAT_R32_TYPELESS, 64, 48, 1, 1, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
        const CD3D11_DEPTH_STENCIL_VIEW_DESC zv(D3D11_DSV_DIMENSION_TEXTURE2D, DXGI_FORMAT_D32_FLOAT);
        const CD3D11_SHADER_RESOURCE_VIEW_DESC zs(D3D11_SRV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R32_FLOAT, 0, 1);
        ID3D11Texture2D* texZ = nullptr;
        ID3D11DepthStencilView* dsvZ = nullptr;
        ID3D11ShaderResourceView* srvZ = nullptr;
        expect(SUCCEEDED(dev->CreateTexture2D(&zd, nullptr, &texZ)) && SUCCEEDED(dev->CreateDepthStencilView(texZ, &zv, &dsvZ)) &&
                   SUCCEEDED(dev->CreateShaderResourceView(texZ, &zs, &srvZ)),
               "glass: the scene's depth");
        FakeObj Z, RZ;
        void* arrZ[1] = {dsvZ};
        Z.at<void*>(0x58) = texZ;
        Z.at<void*>(0x70) = srvZ;
        Z.at<const char*>(0xf0) = "Fake Z";
        Z.at<uint16_t>(0x68) = 64;
        Z.at<uint16_t>(0x6a) = 48;
        RZ.at<uint16_t>(0x24) = 64;
        RZ.at<uint16_t>(0x26) = 48;
        RZ.at<uint16_t>(0x64) = 1;
        RZ.at<void**>(0x90) = arrZ;
        RZ.at<const char*>(0xb8) = "Fake RT Z";
        cl::TestRegister(false, &Z);
        cl::TestRegister(true, &RZ);
        const auto depthView = [&] { return static_cast<ID3D11DepthStencilView*>(arrZ[0]); };
        for (int f = 0; f < 17; ++f) {
            cl::OnFrameStart(ctx, true);
            if (f == 16) break;
            for (const cl::Set k : {cl::Outer, cl::Focus}) {
                cl::BeginGroup(ctx, k);
                ctx->ClearDepthStencilView(depthView(), D3D11_CLEAR_DEPTH, 1, 0);
                cl::EndGroup(ctx);
            }
        }
        expect(cl::TestGet().phase == 2, "glass: the clones are ready");
        const auto glass = [&](bool right, float value) {
            cl::BeginGroup(ctx, cl::Outer);
            if (right) cl::SetRight(ctx, true);
            expect(cl::RightIn() == right, "glass: outer R's copies are in, or not");
            const bool ok = GlassDepthIs(dev, ctx, depthView(), value);
            if (right) cl::SetRight(ctx, false);
            cl::EndGroup(ctx);
            return ok;
        };
        expect(glass(false, 0.25f), "glass: the engine's own depth");
        cl::WantFourSlices(texZ, true);
        cl::OnFrameStart(ctx, true);
        ID3D11Texture2D* const arr4 = Z.at<ID3D11Texture2D*>(0x58);
        expect(arr4 != texZ && arraySize(arr4) == 4 && resOf(depthView()) == arr4, "glass: the depth is an array of four slices");
        cl::WantRight(arr4);
        cl::OnFrameStart(ctx, true);
        UINT own = 0;
        expect(cl::RightOf(arr4, &own) == arr4 && own == cl::kRightSlice, "glass: outer R's depth is slice 2");
        for (const float value : {0.25f, 0.5f}) {
            expect(glass(false, value), "glass: outer L tests its depth, slice 0");
            expect(glass(true, value + 0.4f), "glass: outer R tests its own, slice 2");
        }
        cl::BeginGroup(ctx, cl::Focus);
        expect(GlassDepthIs(dev, ctx, depthView(), 0.35f), "glass: focus tests its clone");
        cl::EndGroup(ctx);
        cl::DropRight();
        cl::TestDestroy(true, &RZ);
        cl::TestDestroy(false, &Z);
        cl::OnFrameStart(ctx, true);
        expect(cl::TestGet().leaks == 0, "glass: nothing left");
        cl::Shutdown();
        dsvZ->Release();
        srvZ->Release();
        texZ->Release();
    }

    // Scenario 4e (MVR four views): outer R's own copy of outer's smaller clone, dropped. A view made later at the address
    // of the copy's view is no clone's: its viewport stays as asked.
    {
        cl::SetSizes(64, 48, 32, 24, 32, 24);
        ID3D11Texture2D *texW = tex(64, 48), *texF = tex(64, 48);
        ID3D11RenderTargetView* rtvW = rtv(texW);
        FakeObj W;
        W.at<void*>(0x58) = texW;
        W.at<void*>(0x80) = rtvW;
        W.at<const char*>(0xf0) = "Fake W";
        W.at<uint16_t>(0x68) = 64;
        W.at<uint16_t>(0x6a) = 48;
        cl::TestRegister(false, &W);
        const auto target = [&] { return W.at<ID3D11RenderTargetView*>(0x80); };
        for (int f = 0; f < 17; ++f) {
            cl::OnFrameStart(ctx, true);
            if (f == 16) break;
            for (const cl::Set k : {cl::Outer, cl::Focus}) {
                cl::BeginGroup(ctx, k);
                ctx->ClearRenderTargetView(target(), blue);
                cl::EndGroup(ctx);
            }
        }
        ID3D11Texture2D* const outerW = cl::CloneOf(texW, cl::Outer);
        expect(outerW && size(outerW) == std::make_pair(32u, 24u), "dropped copy: outer's smaller clone");
        const int targets = cl::TestGet().targets;
        cl::WantRight(outerW);
        cl::OnFrameStart(ctx, true);
        expect(cl::RightOf(outerW) != nullptr, "dropped copy: outer R's own is there");
        cl::BeginGroup(ctx, cl::Outer);
        ID3D11RenderTargetView *bind = target(), *own = nullptr;
        ctx->OMSetRenderTargets(1, &bind, nullptr);
        cl::SetRight(ctx, true);  // the bound view goes to the copy
        viewport(64, 48);
        ctx->OMGetRenderTargets(1, &own, nullptr);
        expect(own && resOf(own) == cl::RightOf(outerW) && boundViewport() == std::make_pair(32.0f, 24.0f),
               "dropped copy: bound while it is in, the original's viewport scaled to it");
        if (own) own->Release();
        cl::SetRight(ctx, false);
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        cl::EndGroup(ctx);
        cl::DropRight();
        cl::OnFrameStart(ctx, true);
        ctx->Flush();
        expect(cl::TestGet().targets == targets, "dropped copy: its views' sizes went with it");
        std::vector<ID3D11RenderTargetView*> later;  // own is only compared
        while (later.size() < 256 && (later.empty() || later.back() != own)) later.push_back(rtv(texF));
        const bool reused = later.back() == own;
        ctx->OMSetRenderTargets(1, &later.back(), nullptr);
        cl::BeginGroup(ctx, cl::Outer);
        viewport(64, 48);
        expect(boundViewport() == std::make_pair(64.0f, 48.0f), "dropped copy: a later view's viewport stays as asked");
        ctx->OMSetRenderTargets(0, nullptr, nullptr);
        cl::EndGroup(ctx);
        printf("  dropped copy: a later view %s its view's address\n", reused ? "took" : "did not take");
        for (ID3D11RenderTargetView* v : later)
            if (v) v->Release();
        cl::TestDestroy(false, &W);
        cl::OnFrameStart(ctx, true);
        cl::Shutdown();
        rtvW->Release();
        texW->Release();
        texF->Release();
    }

    // Scenario 4b (MVR B20 K5): the corner layout, outer 48 x 36 smaller than focus at the game's size 64 x 48 (the
    // identity focus set). J: written by outer and focus; its engine texture becomes a three-slice array whose slice 0
    // is outer's clone too (WantArray with outerSlice), slices 1 and 2 focus L's and focus R's.
    cl::SetSizes(64, 48, 48, 36, 64, 48);
    cl::SetFocusIdentity(true);
    ID3D11Texture2D* texJ = tex(64, 48);
    ID3D11RenderTargetView *rtvJ = rtv(texJ), *rtvJ2 = rtv(texJ);
    static const char* const names4b[] = {"Fake J", "Fake RT J"};
    FakeObj J, RJ;
    J.at<void*>(0x58) = texJ;
    J.at<void*>(0x80) = rtvJ;
    J.at<const char*>(0xf0) = names4b[0];
    J.at<uint16_t>(0x68) = 64;
    J.at<uint16_t>(0x6a) = 48;
    void* arrJ[1] = {rtvJ2};
    RJ.at<uint16_t>(0x24) = 64;
    RJ.at<uint16_t>(0x26) = 48;
    RJ.at<uint16_t>(0x66) = 1;
    RJ.at<void**>(0x78) = arrJ;
    RJ.at<const char*>(0xb8) = names4b[1];
    // K: multisampled (2x) like the game's forward target, resolved by each group into a texture of its size (the
    // game's ResolveSubresource in outer groups).
    D3D11_TEXTURE2D_DESC kd{};
    kd.Width = 64;
    kd.Height = 48;
    kd.MipLevels = kd.ArraySize = 1;
    kd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    kd.SampleDesc.Count = 2;
    kd.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    ID3D11Texture2D* texK = nullptr;
    dev->CreateTexture2D(&kd, nullptr, &texK);
    ID3D11RenderTargetView* rtvK = rtv(texK);
    static const char* const nameK = "Fake K";
    FakeObj K;
    K.at<void*>(0x58) = texK;
    K.at<void*>(0x80) = rtvK;
    K.at<const char*>(0xf0) = nameK;
    K.at<uint16_t>(0x68) = 64;
    K.at<uint16_t>(0x6a) = 48;
    cl::TestRegister(false, &J);
    cl::TestRegister(true, &RJ);
    cl::TestRegister(false, &K);
    for (int f = 0; f < 17; ++f) {
        cl::OnFrameStart(ctx, true);
        if (f == 16) break;
        cl::BeginGroup(ctx, cl::Outer);
        ctx->ClearRenderTargetView(J.at<ID3D11RenderTargetView*>(0x80), green);
        ctx->ClearRenderTargetView(K.at<ID3D11RenderTargetView*>(0x80), green);
        cl::EndGroup(ctx);
        cl::BeginGroup(ctx, cl::Focus);
        ctx->ClearRenderTargetView(J.at<ID3D11RenderTargetView*>(0x80), blue);
        ctx->ClearRenderTargetView(K.at<ID3D11RenderTargetView*>(0x80), blue);
        cl::EndGroup(ctx);
    }
    expect(texK && cl::TestGet().phase == 2 && cl::TestGet().clones[0] == 2 && cl::CloneOf(texJ, cl::Focus) == texJ &&
               cl::CloneOf(texK, cl::Focus) == texK,
           "outer slice: ready with J's and K's outer clones and their identity focus clones");
    cl::WantArray(texJ, 3, true);
    cl::WantArray(texK, 3, true);
    cl::OnFrameStart(ctx, true);
    ID3D11Texture2D* arrJ3 = J.at<ID3D11Texture2D*>(0x58);
    ID3D11Texture2D* arrK3 = K.at<ID3D11Texture2D*>(0x58);
    expect(arrK3 != texK && cl::IsArray(arrK3) && arraySize(arrK3) == 3 && cl::OuterSlice(arrK3),
           "outer slice: K's multisampled texture a three-slice array with outer's clone as slice 0");
    uint32_t ow = 0, oh = 0, jw = 0, jh = 0;
    expect(arrJ3 != texJ && cl::IsArray(arrJ3) && arraySize(arrJ3) == 3 && size(arrJ3) == size(texJ) &&
               cl::OuterSlice(arrJ3, &ow, &oh) && ow == 48 && oh == 36 && cl::CloneOf(arrJ3, cl::Outer) == arrJ3 &&
               cl::CloneOf(arrJ3, cl::Focus) == arrJ3 && cl::FocusSlice(arrJ3, 0, &jw, &jh) == 1 && jw == 64 &&
               jh == 48 && !cl::OuterSlice(texJ),
           "outer slice: J's texture a three-slice array, outer's clone its slice 0 (48 x 36), focus's slice 1 (64 x 48)");
    // The array's own view bound and the original's viewport set before the group: slice 0 at outer's size.
    ID3D11RenderTargetView* jOwn = J.at<ID3D11RenderTargetView*>(0x80);
    ctx->OMSetRenderTargets(1, &jOwn, nullptr);
    viewport(64, 48);
    cl::BeginGroup(ctx, cl::Outer);
    ID3D11RenderTargetView* jBound = nullptr;
    ctx->OMGetRenderTargets(1, &jBound, nullptr);
    expect(jBound && resOf(jBound) == arrJ3 && rtvSlice(jBound) == -1 &&
               boundViewport() == std::make_pair(48.0f, 36.0f),
           "outer slice: the bound view stays on slice 0, the original's viewport scaled to outer's size");
    if (jBound) jBound->Release();
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    void* jRtv = J.at<void*>(0x80);
    expect(cl::TestGet().swapped && J.at<void*>(0x58) == arrJ3 && resOf(jRtv) == arrJ3 && rtvSlice(jRtv) == -1 &&
               resOf(arrJ[0]) == arrJ3 && J.at<uint16_t>(0x68) == 48 && J.at<uint16_t>(0x6a) == 36 &&
               RJ.at<uint16_t>(0x24) == 48,
           "outer slice: outer's fields hold the array, views of slice 0 and outer's size");
    ctx->ClearRenderTargetView((ID3D11RenderTargetView*)jRtv, green);
    {
        // The MVR pass's own view of all three slices (rebound after its passes): left as it is, no clone of it (run 5
        // of 2026-11-16: its clone was noted at outer's size and the viewport scaled back to outer's).
        D3D11_RENDER_TARGET_VIEW_DESC av{};
        av.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        av.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
        av.Texture2DArray = {0, 0, 3};
        ID3D11RenderTargetView* allJ = nullptr;
        dev->CreateRenderTargetView(arrJ3, &av, &allJ);
        ID3D11RenderTargetView* mappedJ[8] = {};
        ID3D11DepthStencilView* mappedJd = nullptr;
        const bool mappedJok = allJ && cl::MapTargets(ctx, 1, &allJ, nullptr, mappedJ, &mappedJd, nullptr);
        expect(allJ && (!mappedJok || mappedJ[0] == allJ),
               "outer slice: a view of all the array's slices stays as it is in an outer group");
        if (allJ) allJ->Release();
    }
    cl::EndGroup(ctx);
    expect(J.at<uint16_t>(0x68) == 64, "outer slice: the engine's size back after the outer group");
    cl::BeginGroup(ctx, cl::Focus);
    expect(rtvSlice(J.at<void*>(0x80)) == 1 && rtvSlice(arrJ[0]) == 1 && J.at<uint16_t>(0x68) == 64,
           "outer slice: focus L's fields hold views of slice 1 at the game's size");
    ctx->ClearRenderTargetView(J.at<ID3D11RenderTargetView*>(0x80), blue);
    cl::EndGroup(ctx);
    cl::WantTwin(arrJ3);
    cl::WantTwin(arrK3);
    cl::OnFrameStart(ctx, true);
    cl::SetFocusEye(1);
    cl::BeginGroup(ctx, cl::Focus);
    expect(cl::HasTwin(arrJ3) && cl::FocusSlice(arrJ3, 1) == 2 && rtvSlice(J.at<void*>(0x80)) == 2,
           "outer slice: focus R's twin is slice 2");
    ctx->ClearRenderTargetView(J.at<ID3D11RenderTargetView*>(0x80), red);
    cl::EndGroup(ctx);
    cl::SetFocusEye(0);
    expect(slicePixel(arrJ3, 0) == 0xFF00FF00u && slicePixel(arrJ3, 1) == 0xFFFF0000u &&
               slicePixel(arrJ3, 2) == 0xFF0000FFu,
           "outer slice: outer's clear in slice 0, focus L's in slice 1, focus R's in slice 2");
    {
        // B20 K5 resolve: K's array resolved as the game's single texture goes to the group's slice, outer's corner
        // through a texture of the slice's size (D3D11 resolves equal sizes only).
        ID3D11Texture2D *resO = tex(48, 36), *resF = tex(64, 48);
        const uint64_t r0 = cl::TestGet().sliceResolves;
        auto resolveIn = [&](cl::Set g, int eye, const float* color, ID3D11Texture2D* to) {
            cl::SetFocusEye(eye);
            cl::BeginGroup(ctx, g);
            ctx->ClearRenderTargetView(K.at<ID3D11RenderTargetView*>(0x80), color);
            ctx->ResolveSubresource(to, 0, K.at<ID3D11Texture2D*>(0x58), 0, DXGI_FORMAT_R8G8B8A8_UNORM);
            cl::EndGroup(ctx);
            cl::SetFocusEye(0);
            return pixel(to);
        };
        const uint32_t pxO = resolveIn(cl::Outer, 0, green, resO);
        const uint32_t pxL = resolveIn(cl::Focus, 0, blue, resF);
        const uint32_t pxR = resolveIn(cl::Focus, 1, red, resF);
        expect(pxO == 0xFF00FF00u && pxL == 0xFFFF0000u && pxR == 0xFF0000FFu &&
                   cl::TestGet().sliceResolves - r0 == 3 && cl::TestGet().sliceResolveFails == 0,
               "outer slice: resolves of K's array in outer (corner 48 x 36), focus L (slice 1) and focus R (slice 2)");
        resO->Release();
        resF->Release();
    }
    {
        // B20 K5b: a focus group's copy of J's array as the game's single texture goes to its slice (1 focus L, 2 focus
        // R's twin), CopyResource and CopySubresourceRegion alike.
        ID3D11Texture2D* cpF = tex(64, 48);
        const uint64_t c0 = cl::TestGet().sliceCopies;
        auto copyIn = [&](int eye, bool region) {
            cl::SetFocusEye(eye);
            cl::BeginGroup(ctx, cl::Focus);
            if (region)
                ctx->CopySubresourceRegion(cpF, 0, 0, 0, 0, J.at<ID3D11Texture2D*>(0x58), 0, nullptr);
            else
                ctx->CopyResource(cpF, J.at<ID3D11Texture2D*>(0x58));
            cl::EndGroup(ctx);
            cl::SetFocusEye(0);
            return pixel(cpF);
        };
        const uint32_t cL = copyIn(0, false), cR = copyIn(1, false), cRr = copyIn(1, true);
        expect(cL == 0xFFFF0000u && cR == 0xFF0000FFu && cRr == 0xFF0000FFu && cl::TestGet().sliceCopies - c0 == 3,
               "outer slice: focus L's copy of J's array from slice 1, focus R's (CopyResource, CopySubresourceRegion) "
               "from slice 2");
        cpF->Release();
    }
    ID3D11Resource* shotList[8] = {};
    char shotLabels[8][64] = {};
    expect(cl::ListForShot(cl::Outer, shotList, shotLabels, 8) == 0, "outer slice: no outer clone of its own to shoot");
    cl::TestDestroy(true, &RJ);
    cl::TestDestroy(false, &J);
    cl::TestDestroy(false, &K);
    expect(J.at<void*>(0x58) == texJ && J.at<void*>(0x80) == rtvJ, "outer slice: J's texture and views back at its destroy");
    cl::OnFrameStart(ctx, true);
    expect(cl::TestGet().arrays == 0 && !cl::IsArray(arrJ3), "outer slice: no array left");
    cl::SetFocusIdentity(false);
    cl::Shutdown();
    const int bad4 = bad;

    // Scenario 5 (DLSS SR in quad views, dlaa-plan S2): outer at the game size 64 x 48 (no post set), focus 32 x 24;
    // scene sets outer 40 x 30, focus 20 x 15. T: written before the TAA draw and read after it (carried); U: written
    // before it only; Hst: focus's TAA target, Ho outer's (the TAA history: no scene clone); a render target object RS
    // with T's view.
    for (int k = 0; k < 4; ++k) {
        devSize(k)[0] = devInit[k][0];
        devSize(k)[1] = devInit[k][1];
        devDirty(k) = 0;
    }
    post.at<int32_t>(0x100) = 64;
    post.at<int32_t>(0x104) = 48;
    ID3D11Texture2D *texT = tex(64, 48), *texU = tex(64, 48), *texHst = tex(64, 48), *texHo = tex(64, 48);
    ID3D11RenderTargetView *rtvT = rtv(texT), *rtvT2 = rtv(texT), *rtvU = rtv(texU), *rtvHst = rtv(texHst),
                           *rtvHo = rtv(texHo);
    ID3D11ShaderResourceView* srvT = srv(texT);
    static const char* const names5[] = {"Fake T", "Fake U", "Fake Hst", "Fake Ho", "Fake RS"};
    FakeObj T, U, Hst, Ho, RS;
    FakeObj* objs5[] = {&T, &U, &Hst, &Ho};
    ID3D11Texture2D* objTex5[] = {texT, texU, texHst, texHo};
    void* objView5[] = {rtvT, rtvU, rtvHst, rtvHo};
    for (int i = 0; i < 4; ++i) {
        objs5[i]->at<void*>(0x58) = objTex5[i];
        objs5[i]->at<void*>(0x80) = objView5[i];
        objs5[i]->at<const char*>(0xf0) = names5[i];
        objs5[i]->at<uint16_t>(0x68) = 64;
        objs5[i]->at<uint16_t>(0x6a) = 48;
    }
    T.at<void*>(0x70) = srvT;
    void* arr5[1] = {rtvT2};
    RS.at<uint16_t>(0x24) = 64;
    RS.at<uint16_t>(0x26) = 48;
    RS.at<uint16_t>(0x64) = 0;
    RS.at<uint16_t>(0x66) = 1;
    RS.at<void**>(0x78) = arr5;
    RS.at<const char*>(0xb8) = names5[4];
    cl::SetSr(true);
    cl::SetSizes(64, 48, 64, 48, 32, 24);
    cl::SetSceneSizes(40, 30, 20, 15);
    cl::SetSrActive(true);
    for (FakeObj* o : objs5) cl::TestRegister(false, o);
    cl::TestRegister(true, &RS);
    ID3D11ShaderResourceView* noSrv = nullptr;
    for (int f = 0; f < 17; ++f) {
        cl::OnFrameStart(ctx, true);
        if (f == 16) break;
        for (cl::Set kind : {cl::Outer, cl::Focus}) {
            cl::BeginGroup(ctx, kind);
            ctx->ClearRenderTargetView(rtvT, green);
            ctx->ClearRenderTargetView(rtvU, green);
            ID3D11RenderTargetView* h = kind == cl::Outer ? rtvHo : rtvHst;
            ctx->OMSetRenderTargets(1, &h, nullptr);
            cl::OnOMSetRenderTargets(ctx, 1, &h, nullptr, nullptr);
            cl::MarkTaa(ctx);  // the TAA draw, its target bound
            ctx->OMSetRenderTargets(0, nullptr, nullptr);
            ctx->PSSetShaderResources(0, 1, &srvT);  // a pass after TAA reads T
            ctx->PSSetShaderResources(0, 1, &noSrv);
            cl::EndGroup(ctx);
        }
    }
    st = cl::TestGet();
    expect(st.phase == 2 && st.textures == 4, "SR: ready, four textures listed");
    expect(st.clones[cl::Outer] == 0 && st.clones[cl::Focus] == 3 && st.clones[cl::OuterScene] == 2 &&
               st.clones[cl::FocusScene] == 2,
           "SR: clones outer 0, focus 3 (T, U, Hst), outer scene 2 and focus scene 2 (T, U)");
    cl::OnFrameStart(ctx, true);
    ID3D11Texture2D* carryC[4] = {};
    ID3D11Resource* carryD[4] = {};
    // The SR probe (sr_probe.h): a PS constant buffer with the game size 64 in outer's scene phase (SUSPECT) and the
    // render width 40 (as it should be), then focus's render width 20 after the TAA draw (SUSPECT) and 1/24 (focus's
    // view height, as it should be).
    auto cbWith = [&](float a, float b) {
        const float data[8] = {a, 7.25f, b, 0};
        D3D11_BUFFER_DESC bd{sizeof(data), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA init{data, 0, 0};
        ID3D11Buffer* b0 = nullptr;
        dev->CreateBuffer(&bd, &init, &b0);
        return b0;
    };
    ID3D11Buffer* cbOuter = cbWith(64.0f, 40.0f);
    // Focus: like the engine, a window of a large buffer (1 MB) through PSSetConstantBuffers1 (constants 1008..1023);
    // the probe copies only the window (a copy of each whole buffer crashed the game).
    std::vector<float> big(65536 * 4, 0.0f);
    big[4032] = 20.0f;
    big[4033] = 7.25f;
    big[4034] = 1.0f / 24.0f;
    big[100] = 20.0f;  // outside the window: not seen
    ID3D11Buffer* cbFocus = nullptr;
    {
        D3D11_BUFFER_DESC bd{(UINT)(big.size() * 4), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        D3D11_SUBRESOURCE_DATA init{big.data(), 0, 0};
        dev->CreateBuffer(&bd, &init, &cbFocus);
    }
    ID3D11DeviceContext1* ctx1 = nullptr;
    ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&ctx1);
    qvfr::srprobe::TestArm(ctx);
    // Outer: the scene set, then the originals at the TAA draw.
    cl::BeginGroup(ctx, cl::Outer);
    ctx->PSSetConstantBuffers(2, 1, &cbOuter);
    qvfr::srprobe::OnDraw(ctx, nullptr, "Draw");
    expect(cl::SceneIn() && size(T.at<ID3D11Texture2D*>(0x58)) == std::make_pair(40u, 30u) &&
               size(U.at<ID3D11Texture2D*>(0x58)) == std::make_pair(40u, 30u) && Ho.at<void*>(0x58) == texHo,
           "SR outer scene: T and U in 40 x 30 clones, its TAA target the original");
    expect(devSize(0)[0] == 40 && devSize(0)[1] == 30 && RS.at<uint16_t>(0x24) == 40, "SR outer scene: sizes 40 x 30");
    int nc = cl::CarryList(carryC, carryD, 4);
    expect(nc == 1 && carryC[0] == T.at<ID3D11Texture2D*>(0x58) && carryD[0] == texT,
           "SR outer: T carried from its scene clone into the original");
    expect(cl::SceneEnd(ctx) && !cl::SceneIn() && T.at<void*>(0x58) == texT && devSize(0)[0] == 64 &&
               RS.at<uint16_t>(0x24) == 64,
           "SR outer after TAA: originals and the game size");
    expect(CheckGlassDepth(dev, ctx, true), "SR glass uses sharpen depth only on the matching resource");
    cl::EndGroup(ctx);
    expect(CheckGlassDepth(dev, ctx, false), "outside SR glass uses current depth");
    // Focus: the scene set with the TAA target in focus's post clone, then the post set at the TAA draw.
    cl::BeginGroup(ctx, cl::Focus);
    ID3D11Texture2D* hstPost = Hst.at<ID3D11Texture2D*>(0x58);
    ID3D11ShaderResourceView* sceneSrvT = T.at<ID3D11ShaderResourceView*>(0x70);
    expect(cl::SceneIn() && size(T.at<ID3D11Texture2D*>(0x58)) == std::make_pair(20u, 15u) &&
               size(hstPost) == std::make_pair(32u, 24u),
           "SR focus scene: T in a 20 x 15 clone, its TAA target in focus's 32 x 24 clone");
    expect(devSize(0)[0] == 20 && devSize(0)[1] == 15 && RS.at<uint16_t>(0x24) == 20, "SR focus scene: sizes 20 x 15");
    nc = cl::CarryList(carryC, carryD, 4);
    expect(nc == 1 && carryC[0] == T.at<ID3D11Texture2D*>(0x58) && carryD[0] != texT &&
               size((ID3D11Texture2D*)carryD[0]) == std::make_pair(32u, 24u),
           "SR focus: T carried into focus's 32 x 24 clone");
    // View cache: T's scene clone view maps to itself in the scene phase (from the cache the second time), and after
    // the TAA draw (post phase) to focus's post clone view.
    uint64_t srH0 = 0, srM0 = 0, srH1 = 0, srM1 = 0;
    ctx->PSSetShaderResources(0, 1, &sceneSrvT);
    const bool srWatching = cl::TestMapCache(srH0, srM0);
    ctx->PSSetShaderResources(0, 1, &sceneSrvT);
    cl::TestMapCache(srH1, srM1);
    expect(srWatching || (srH1 - srH0 == 1 && srM1 == srM0), "SR view cache: the scene clone's view from the cache");
    expect(cl::SceneEnd(ctx) && T.at<void*>(0x58) == carryD[0] && Hst.at<void*>(0x58) == hstPost &&
               devSize(0)[0] == 32 && devSize(0)[1] == 24 && RS.at<uint16_t>(0x24) == 32,
           "SR focus after TAA: focus's clones and size");
    {
        ctx->PSSetShaderResources(0, 1, &sceneSrvT);
        ID3D11ShaderResourceView* postT = nullptr;
        ctx->PSGetShaderResources(0, 1, &postT);
        expect(postT && postT != sceneSrvT && postT == T.at<ID3D11ShaderResourceView*>(0x70),
               "SR view cache: after TAA the scene clone's view goes to focus's post clone view");
        printf("Clones SR view cache: %s group, post phase %s\n", srWatching ? "watching" : "plain",
               postT == T.at<ID3D11ShaderResourceView*>(0x70) ? "translated" : "WRONG");
        if (postT) postT->Release();
        ctx->PSSetShaderResources(0, 2, none);
    }
    const UINT winFirst = 1008, winNum = 16;  // D3D11.1 takes multiples of 16 constants only
    if (ctx1) {
        ctx1->PSSetConstantBuffers1(2, 1, &cbFocus, &winFirst, &winNum);
    } else {
        expect(false, "SR probe: ID3D11DeviceContext1");
    }
    qvfr::srprobe::OnDraw(ctx, nullptr, "Draw");
    if (ctx1) ctx1->Release();
    ID3D11Buffer* noCb = nullptr;
    ctx->PSSetConstantBuffers(2, 1, &noCb);
    size_t probeSuspects = 0;
    const size_t probePlaces = qvfr::srprobe::TestReport(ctx, &probeSuspects);
    expect(probePlaces == 4 && probeSuspects == 2,
           "SR probe: 4 places with a size, 2 SUSPECT (G before TAA, R after it)");
    // The SR constants fix (sr_cb.h): a window of a large buffer at PS slot 12 with focus's render size (20, 15, 20, 15),
    // its reciprocal and a pair that is no size; after the fix the bound window is ours with focus's view size 32 x 24.
    {
        std::fill(big.begin(), big.end(), 0.0f);
        const float win[8] = {20.0f, 15.0f, 20.0f, 15.0f, 1.0f / 20.0f, 1.0f / 15.0f, 7.25f, 20.0f};
        std::copy(win, win + 8, big.begin() + 4032);
        ctx->UpdateSubresource(cbFocus, 0, nullptr, big.data(), 0, 0);
        ID3D11DeviceContext1* c1 = nullptr;
        ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1);
        qvfr::srcb::TestInit(ctx);
        float got[8] = {};
        ID3D11Buffer* fixBound = nullptr;
        if (c1) {
            c1->PSSetConstantBuffers1(12, 1, &cbFocus, &winFirst, &winNum);
            qvfr::srcb::OnDraw(ctx);
            UINT f0 = 0, n0 = 0;
            c1->PSGetConstantBuffers1(12, 1, &fixBound, &f0, &n0);
            if (fixBound && fixBound != cbFocus) {
                D3D11_BUFFER_DESC sd{};
                fixBound->GetDesc(&sd);
                sd.Usage = D3D11_USAGE_STAGING;
                sd.BindFlags = 0;
                sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
                ID3D11Buffer* fixSt = nullptr;
                dev->CreateBuffer(&sd, nullptr, &fixSt);
                if (fixSt) {
                    ctx->CopyResource(fixSt, fixBound);
                    D3D11_MAPPED_SUBRESOURCE m{};
                    if (SUCCEEDED(ctx->Map(fixSt, 0, D3D11_MAP_READ, 0, &m))) {
                        memcpy(got, m.pData, sizeof(got));
                        ctx->Unmap(fixSt, 0);
                    }
                    fixSt->Release();
                }
            }
            c1->PSSetConstantBuffers(12, 1, &noCb);
            c1->Release();
        }
        const float want[8] = {32.0f, 24.0f, 32.0f, 24.0f, 1.0f / 32.0f, 1.0f / 24.0f, 7.25f, 20.0f};
        bool same = true;
        for (int i = 0; i < 8; ++i) same &= fabsf(got[i] - want[i]) <= fabsf(want[i]) * 1e-6f;
        expect(fixBound && fixBound != cbFocus && qvfr::srcb::TestBlocksFixed() == 1 && same,
               "SR constants fix: the window fixBound in its place has focus's view size (32, 24, 32, 24, 1/32, 1/24), the "
               "pair that is no size stays (7.25, 20)");
        if (!same)
            printf("SR constants fix: got %g %g %g %g %g %g %g %g\n", got[0], got[1], got[2], got[3], got[4], got[5],
                   got[6], got[7]);
        if (fixBound) fixBound->Release();
    }
    // At half the view size the render-size pairs are also the view size's own halves, quarters and reciprocals: the
    // render size grows until none is. Other scales and the view size itself stay.
    {
        uint32_t w = 907, h = 760;
        const bool half = qvfr::srcb::Ambiguous(w, h, 1814, 1520);
        const bool grown = qvfr::srcb::AvoidAmbiguous(w, h, 1814, 1520);
        uint32_t w67 = 1215, h67 = 1018, w33 = 798, h33 = 669, wo = 1814, ho = 1520;
        const bool kept = !qvfr::srcb::AvoidAmbiguous(w67, h67, 1814, 1520) &&
                          !qvfr::srcb::AvoidAmbiguous(w33, h33, 2419, 2027) &&
                          !qvfr::srcb::AvoidAmbiguous(wo, ho, 1814, 1520) && w67 == 1215 && w33 == 798 && wo == 1814;
        expect(half && grown && w > 907 && w - 907 == h - 760 && !qvfr::srcb::Ambiguous(w, h, 1814, 1520) && kept,
               "SR constants fix: 907 x 760 of 1814 x 1520 is ambiguous and grows, 67%, 33% and 100% stay");
        printf("SR constants fix: 907 x 760 of 1814 x 1520 grows to %u x %u\n", w, h);
    }
    // Windows of a dynamic buffer share a block: two neighbours take one, a far one its own, and a Map of the buffer
    // drops them, so the next draw sees the new data.
    {
        D3D11_BUFFER_DESC dd{};
        dd.ByteWidth = 1 << 20;
        dd.Usage = D3D11_USAGE_DYNAMIC;
        dd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
        dd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
        ID3D11Buffer* dyn = nullptr;
        dev->CreateBuffer(&dd, nullptr, &dyn);
        ID3D11DeviceContext1* c1 = nullptr;
        ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), (void**)&c1);
        const UINT firstA = 4096, firstB = 4112, firstFar = 32768, numW = 16;
        auto fill = [&](float tail) {
            D3D11_MAPPED_SUBRESOURCE m{};
            if (FAILED(ctx->Map(dyn, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
            memset(m.pData, 0, dd.ByteWidth);
            auto put = [&](UINT first, float x, float y, float z, float w) {
                float* f = (float*)m.pData + first * 4;
                f[0] = x, f[1] = y, f[2] = z, f[3] = w;
            };
            put(firstA, 20.0f, 15.0f, tail, 20.0f);
            put(firstB, 1.0f / 20.0f, 1.0f / 15.0f, 20.0f, 15.0f);
            put(firstFar, 20.0f, 15.0f, 7.25f, 20.0f);
            ctx->Unmap(dyn, 0);
        };
        // What PS slot `slot` shows at its window's start, and the buffer behind it (compared only, not kept).
        auto boundAt = [&](UINT slot, float* out) {
            ID3D11Buffer* b = nullptr;
            UINT first = 0, num = 0;
            c1->PSGetConstantBuffers1(slot, 1, &b, &first, &num);
            if (!b) return b;
            D3D11_BUFFER_DESC sd{};
            b->GetDesc(&sd);
            sd.Usage = D3D11_USAGE_STAGING;
            sd.BindFlags = 0;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ID3D11Buffer* st = nullptr;
            dev->CreateBuffer(&sd, nullptr, &st);
            if (st) {
                ctx->CopyResource(st, b);
                D3D11_MAPPED_SUBRESOURCE m{};
                if (SUCCEEDED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
                    memcpy(out, (const char*)m.pData + first * 16, 16);
                    ctx->Unmap(st, 0);
                }
                st->Release();
            }
            b->Release();
            return b;
        };
        auto close4 = [](const float* g, float x, float y, float z, float w) {
            const float want[4] = {x, y, z, w};
            for (int i = 0; i < 4; ++i)
                if (fabsf(g[i] - want[i]) > fabsf(want[i]) * 1e-6f) return false;
            return true;
        };
        if (dyn && c1) {
            fill(9.5f);
            qvfr::srcb::TestInit(ctx);
            float a[4] = {}, b[4] = {}, far4[4] = {}, again[4] = {};
            c1->PSSetConstantBuffers1(12, 1, &dyn, &firstA, &numW);
            c1->PSSetConstantBuffers1(11, 1, &dyn, &firstB, &numW);
            qvfr::srcb::OnDraw(ctx);
            ID3D11Buffer* ba = boundAt(12, a);
            ID3D11Buffer* bb = boundAt(11, b);
            expect(ba && ba == bb && ba != dyn && qvfr::srcb::TestBlocksFixed() == 1 && close4(a, 32, 24, 9.5f, 20) &&
                       close4(b, 1.0f / 32.0f, 1.0f / 24.0f, 32, 24),
                   "SR constants fix: two neighbouring windows of a dynamic buffer come from one fixed block");
            c1->PSSetConstantBuffers1(12, 1, &dyn, &firstFar, &numW);
            qvfr::srcb::OnDraw(ctx);
            ID3D11Buffer* bf = boundAt(12, far4);
            expect(bf && bf != ba && qvfr::srcb::TestBlocksFixed() == 2 && close4(far4, 32, 24, 7.25f, 20),
                   "SR constants fix: a window far away gets its own block");
            qvfr::srcb::OnBufferWrite(ctx, dyn);
            fill(3.5f);
            c1->PSSetConstantBuffers1(12, 1, &dyn, &firstA, &numW);
            qvfr::srcb::OnDraw(ctx);
            boundAt(12, again);
            expect(qvfr::srcb::TestBlocksFixed() == 3 && close4(again, 32, 24, 3.5f, 20),
                   "SR constants fix: a Map of the buffer drops its blocks, the next draw reads the new data");
            c1->PSSetConstantBuffers(12, 1, &noCb);
            c1->PSSetConstantBuffers(11, 1, &noCb);
        } else {
            expect(false, "SR constants fix: a dynamic constant buffer and ID3D11DeviceContext1");
        }
        if (c1) c1->Release();
        if (dyn) dyn->Release();
    }
    cbOuter->Release();
    cbFocus->Release();
    // A pass recorded in the scene phase binds T's scene clone view: it gets the post clone's view.
    ctx->PSSetShaderResources(0, 1, &sceneSrvT);
    ID3D11ShaderResourceView* gotSrv = nullptr;
    ctx->PSGetShaderResources(0, 1, &gotSrv);
    expect(gotSrv && gotSrv == T.at<ID3D11ShaderResourceView*>(0x70) && gotSrv != sceneSrvT,
           "SR focus after TAA: a scene clone view binds as the post clone's");
    if (gotSrv) gotSrv->Release();
    ctx->PSSetShaderResources(0, 1, &noSrv);
    // A viewport recorded at the render size on focus's TAA target becomes focus's size.
    ID3D11RenderTargetView* mapped5[8] = {};
    ID3D11DepthStencilView* mapped5d = nullptr;
    ID3D11RenderTargetView* const* bind5 =
        cl::MapTargets(ctx, 1, &rtvHst, nullptr, mapped5, &mapped5d, nullptr) ? mapped5 : &rtvHst;
    ctx->OMSetRenderTargets(1, bind5, nullptr);
    cl::OnOMSetRenderTargets(ctx, 1, bind5, nullptr, nullptr);
    viewport(20, 15);
    expect(bind5 == mapped5 && boundViewport() == std::make_pair(32.0f, 24.0f),
           "SR focus after TAA: viewport 20 x 15 set to 32 x 24 on the post clone");
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    cl::EndGroup(ctx);
    expect(!cl::SceneIn() && T.at<void*>(0x58) == texT && Hst.at<void*>(0x58) == texHst && devSize(0)[0] == 64 &&
               RS.at<uint16_t>(0x24) == 64,
           "SR focus: originals back after the group");
    // B20 K4: with DLSS running focus R's twin of T is one of its focus scene clone (the forward pass from outer writes
    // the scene clones): with eye 1 the scene phase's T field is the twin, U stays shared, and CarryList carries from
    // the twin into focus's post clone of T (it has no twin of its own).
    {
        ID3D11Texture2D* sceneT0 = cl::CloneOf(texT, cl::FocusScene);
        ID3D11Texture2D* postT0 = cl::CloneOf(texT, cl::Focus);
        cl::WantTwin(texT);
        expect(!cl::HasTwin(texT), "K4 SR: no twin before the frame start");
        cl::OnFrameStart(ctx, true);
        expect(cl::HasTwin(texT) && !cl::HasTwin(texU) && cl::TestGet().twins == 1,
               "K4 SR: T's twin (of its focus scene clone) made, U without one");
        cl::SetFocusEye(1);
        ID3D11Texture2D* twinT = cl::CloneOf(texT, cl::FocusScene);
        expect(sceneT0 && twinT && twinT != sceneT0 && size(twinT) == std::make_pair(20u, 15u) &&
                   cl::CloneOf(texT, cl::Focus) == postT0 && cl::CloneOf(texU, cl::FocusScene) != nullptr,
               "K4 SR eye 1: T's scene clone is the 20 x 15 twin, its post clone and U's scene clone shared");
        cl::BeginGroup(ctx, cl::Focus);
        expect(cl::SceneIn() && T.at<void*>(0x58) == twinT &&
                   U.at<void*>(0x58) == cl::CloneOf(texU, cl::FocusScene),
               "K4 SR eye 1 scene: T's twin in the field, U's shared scene clone");
        ctx->ClearRenderTargetView(T.at<ID3D11RenderTargetView*>(0x80), red);
        nc = cl::CarryList(carryC, carryD, 4);
        expect(nc == 1 && carryC[0] == twinT && carryD[0] == postT0,
               "K4 SR eye 1: T carried from its twin into focus's post clone");
        cl::SceneEnd(ctx);
        cl::EndGroup(ctx);
        expect(T.at<void*>(0x58) == texT && twinT && pixel(twinT) == 0xFF0000FFu && pixel(sceneT0) != 0xFF0000FFu,
               "K4 SR: eye 1 wrote T's twin (red), not focus L's scene clone; originals back");
        cl::SetFocusEye(0);
        expect(cl::CloneOf(texT, cl::FocusScene) == sceneT0, "K4 SR eye 0: T's shared scene clone");
    }
    // View cache past the proof groups: in a focus group T's scene clone view maps to itself in the scene phase (from
    // the cache the second time) and, after the TAA draw, to focus's post clone view (never from the cache).
    {
        bool watching = true;
        for (int f = 0; f < 600 && watching; ++f) {
            cl::OnFrameStart(ctx, true);
            cl::BeginGroup(ctx, cl::Outer);
            cl::SceneEnd(ctx);
            cl::EndGroup(ctx);
            cl::BeginGroup(ctx, cl::Focus);
            uint64_t h = 0, m = 0;
            watching = cl::TestMapCache(h, m);
            if (watching) {
                cl::SceneEnd(ctx);
                cl::EndGroup(ctx);
            }
        }
        expect(!watching && cl::SceneIn(), "SR view cache: a focus scene group past the proof");
        ID3D11ShaderResourceView* sceneV = T.at<ID3D11ShaderResourceView*>(0x70);
        uint64_t h0 = 0, m0 = 0, h1 = 0, m1 = 0;
        ctx->PSSetShaderResources(0, 1, &sceneV);
        cl::TestMapCache(h0, m0);
        ctx->PSSetShaderResources(0, 1, &sceneV);
        cl::TestMapCache(h1, m1);
        cl::SceneEnd(ctx);
        ID3D11ShaderResourceView* postV = T.at<ID3D11ShaderResourceView*>(0x70);
        ctx->PSSetShaderResources(0, 1, &sceneV);
        ID3D11ShaderResourceView* boundV = nullptr;
        ctx->PSGetShaderResources(0, 1, &boundV);
        const bool postOk = boundV && boundV == postV && postV != sceneV;
        if (boundV) boundV->Release();
        ctx->PSSetShaderResources(0, 2, none);
        cl::EndGroup(ctx);
        expect(h1 - h0 == 1 && m1 == m0, "SR view cache: the scene clone's view from the cache in the scene phase");
        expect(postOk, "SR view cache: after TAA the scene clone's view goes to focus's post clone view");
        printf("Clones SR view cache past the proof: scene phase %s, post phase %s\n",
               h1 - h0 == 1 ? "hit" : "MISS", postOk ? "translated" : "WRONG");
    }
    // B20 K5b with DLSS SR: T's focus scene clone as a three-slice array of ours (WantSceneSlices; the clones are made
    // again, learned stays). Focus L's field view draws into slice 1, focus R's twin (the same array) into slice 2;
    // CarryList gives each eye's slice; a focus scene group's copy of T goes to its slice.
    {
        cl::WantSceneSlices(texT);
        cl::OnFrameStart(ctx, true);
        ID3D11Texture2D* arrT = cl::CloneOf(texT, cl::FocusScene);
        D3D11_TEXTURE2D_DESC ad{};
        if (arrT) arrT->GetDesc(&ad);
        uint32_t fw = 0, fh = 0;
        expect(arrT && ad.ArraySize == 3 && ad.Width == 20 && ad.Height == 15 && cl::TestGet().sceneSlices == 1 &&
                   cl::FocusSlice(texT, 0, &fw, &fh) == 1 && fw == 20 && fh == 15 && cl::FocusSlice(texT, 1) == 1 &&
                   cl::FocusSlice(texU, 0) == 0,
               "K5b SR: T's focus scene clone a 20 x 15 three-slice array, focus slice 1 (focus R too before its twin), "
               "U's a texture of its own");
        UINT ss[4] = {}, ds[4] = {};
        auto focusR = [&](int eye, const FLOAT* col) {
            cl::SetFocusEye(eye);
            cl::BeginGroup(ctx, cl::Focus);
            const bool in = cl::SceneIn() && T.at<void*>(0x58) == arrT;
            ctx->ClearRenderTargetView(T.at<ID3D11RenderTargetView*>(0x80), col);
            nc = cl::CarryList(carryC, carryD, 4, ss, ds);
            ID3D11Texture2D* cp = tex(20, 15);
            ctx->CopyResource(cp, texT);
            cl::SceneEnd(ctx);
            cl::EndGroup(ctx);
            cl::SetFocusEye(0);
            const uint32_t px = pixel(cp);
            cp->Release();
            return in ? px : 0u;
        };
        const uint64_t c0 = cl::TestGet().sliceCopies;
        const uint32_t cpL = focusR(0, red);
        expect(cpL == 0xFF0000FFu && slicePixel(arrT, 1) == 0xFF0000FFu && slicePixel(arrT, 0) != 0xFF0000FFu &&
                   nc == 1 && carryC[0] == arrT && ss[0] == 1 && ds[0] == 0,
               "K5b SR focus L: T's field in slice 1 (red), its copy from slice 1, carried from slice 1");
        cl::WantTwin(texT);
        cl::OnFrameStart(ctx, true);
        expect(cl::HasTwin(texT) && cl::FocusSlice(texT, 1) == 2 && cl::FocusSlice(texT, 0) == 1,
               "K5b SR: focus R's twin of T is slice 2 of the array");
        cl::SetFocusEye(1);
        const bool sameArr = cl::CloneOf(texT, cl::FocusScene) == arrT;
        cl::SetFocusEye(0);
        const uint32_t cpR = focusR(1, green);
        expect(sameArr && cpR == 0xFF00FF00u && slicePixel(arrT, 2) == 0xFF00FF00u &&
                   slicePixel(arrT, 1) == 0xFF0000FFu && nc == 1 && carryC[0] == arrT && ss[0] == 2 && ds[0] == 0 &&
                   cl::TestGet().sliceCopies - c0 == 2,
               "K5b SR focus R: the twin is the array, T's field in slice 2 (green), focus L's slice 1 kept, copy and "
               "carry from slice 2");
    }
    // DLSS not running: the groups stay in their post sets.
    cl::SetSrActive(false);
    cl::OnFrameStart(ctx, true);
    cl::BeginGroup(ctx, cl::Focus);
    expect(!cl::SceneIn() && size(T.at<ID3D11Texture2D*>(0x58)) == std::make_pair(32u, 24u),
           "SR inactive: focus in its 32 x 24 clones the whole group");
    cl::EndGroup(ctx);
    cl::BeginGroup(ctx, cl::Outer);
    expect(!cl::TestGet().swapped, "SR inactive: outer at the game size");
    cl::EndGroup(ctx);
    // A DLSS mode picked while the game runs: the clones are made again at the next frame start, without learning.
    cl::SetSrActive(true);
    cl::SetSceneSizes(24, 18, 32, 24);  // focus at its view size: no focus scene set
    cl::OnFrameStart(ctx, true);
    st = cl::TestGet();
    expect(st.phase == 2 && st.clones[cl::OuterScene] == 2 && st.clones[cl::FocusScene] == 0 && st.clones[cl::Focus] == 3,
           "SR live: ready in the same frame start, outer scene clones again, no focus scene set");
    cl::BeginGroup(ctx, cl::Outer);
    expect(cl::SceneIn() && size(T.at<ID3D11Texture2D*>(0x58)) == std::make_pair(24u, 18u) && devSize(0)[0] == 24,
           "SR live: outer's scene at the new 24 x 18");
    cl::EndGroup(ctx);
    cl::BeginGroup(ctx, cl::Focus);
    expect(!cl::SceneIn() && size(T.at<ID3D11Texture2D*>(0x58)) == std::make_pair(32u, 24u),
           "SR live: focus in its 32 x 24 clones");
    cl::EndGroup(ctx);
    cl::SetSceneSizes(20, 15, 16, 12);  // and a focus scene set again
    cl::OnFrameStart(ctx, true);
    st = cl::TestGet();
    expect(st.phase == 2 && st.clones[cl::FocusScene] == 2, "SR live: the focus scene set is back");
    cl::BeginGroup(ctx, cl::Focus);
    expect(cl::SceneIn() && size(U.at<ID3D11Texture2D*>(0x58)) == std::make_pair(16u, 12u),
           "SR live: focus's scene at the new 16 x 12");
    cl::EndGroup(ctx);
    expect(T.at<void*>(0x58) == texT && U.at<void*>(0x58) == texU, "SR live: the originals back after the groups");
    cl::Shutdown();

    // Scenario 5b (MVR four views with DLSS SR): outer R's own copies of the scene's depth, made and dropped over and over.
    // DLSS's carry (dlaa.cpp) keeps views per pair of textures: outer R's depth must reach the view-size textures every time
    // as it does without the copies, and a dropped copy's pairs must go. kDepths: outer L's, outer R's and focus's pairs
    // together do not fit into the carry's list.
    {
        namespace dl = qvfr::dlaa;
        constexpr int kDepths = 22, kOwn = 4, kCycles = 20;
        static int fullWarnings;
        fullWarnings = 0;
        qvfr::SetLogEcho([](const char*, const char* line) { fullWarnings += strstr(line, "carried textures is full") != nullptr; });
        cl::SetSrActive(true);
        cl::SetSizes(64, 48, 64, 48, 32, 24);
        cl::SetSceneSizes(40, 30, 20, 15);
        const CD3D11_TEXTURE2D_DESC zd(DXGI_FORMAT_R32_TYPELESS, 64, 48, 1, 1, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
        const CD3D11_DEPTH_STENCIL_VIEW_DESC zv(D3D11_DSV_DIMENSION_TEXTURE2D, DXGI_FORMAT_D32_FLOAT);
        const CD3D11_SHADER_RESOURCE_VIEW_DESC zs(D3D11_SRV_DIMENSION_TEXTURE2D, DXGI_FORMAT_R32_FLOAT, 0, 1);
        std::vector<FakeObj> Z(kDepths);
        ID3D11Texture2D* texZ[kDepths] = {};
        ID3D11DepthStencilView* dsvZ[kDepths] = {};
        ID3D11ShaderResourceView* srvZ[kDepths] = {};
        bool made = true;
        for (int i = 0; i < kDepths; ++i) {
            made = made && SUCCEEDED(dev->CreateTexture2D(&zd, nullptr, &texZ[i])) &&
                   SUCCEEDED(dev->CreateDepthStencilView(texZ[i], &zv, &dsvZ[i])) &&
                   SUCCEEDED(dev->CreateShaderResourceView(texZ[i], &zs, &srvZ[i]));
            Z[i].at<void*>(0x58) = texZ[i];
            Z[i].at<void*>(0x70) = srvZ[i];
            Z[i].at<const char*>(0xf0) = "Fake Z";
            Z[i].at<uint16_t>(0x68) = 64;
            Z[i].at<uint16_t>(0x6a) = 48;
            cl::TestRegister(false, &Z[i]);
        }
        expect(made, "carry: the depths");
        cl::TestRegister(false, &Ho);
        const auto draw = [&](float value) {
            for (int i = 0; i < kDepths; ++i) ctx->ClearDepthStencilView(dsvZ[i], D3D11_CLEAR_DEPTH, value + (float)i / 256.0f, 0);
        };
        for (int f = 0; f < 17; ++f) {
            cl::OnFrameStart(ctx, true);
            if (f == 16) break;
            for (const cl::Set k : {cl::Outer, cl::Focus}) {
                cl::BeginGroup(ctx, k);
                draw(0.5f);
                ctx->OMSetRenderTargets(1, &rtvHo, nullptr);
                cl::OnOMSetRenderTargets(ctx, 1, &rtvHo, nullptr, nullptr);
                cl::MarkTaa(ctx);
                ctx->OMSetRenderTargets(0, nullptr, nullptr);
                for (int i = 0; i < kDepths; ++i) ctx->PSSetShaderResources(0, 1, &srvZ[i]);  // read after TAA
                ctx->PSSetShaderResources(0, 1, &noSrv);
                cl::EndGroup(ctx);
            }
        }
        expect(cl::TestGet().phase == 2, "carry: the clones are ready");
        // The view-size depths, all texels.
        const auto viewDepths = [&] {
            std::vector<float> out;
            cl::RawScope raw;
            D3D11_TEXTURE2D_DESC d{};
            texZ[0]->GetDesc(&d);
            d.Usage = D3D11_USAGE_STAGING;
            d.BindFlags = 0;
            d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ID3D11Texture2D* s = nullptr;
            if (FAILED(dev->CreateTexture2D(&d, nullptr, &s))) return out;
            for (int i = 0; i < kDepths; ++i) {
                ctx->CopyResource(s, texZ[i]);
                D3D11_MAPPED_SUBRESOURCE m{};
                if (FAILED(ctx->Map(s, 0, D3D11_MAP_READ, 0, &m))) break;
                for (UINT y = 0; y < d.Height; ++y) {
                    const float* row = (const float*)((const uint8_t*)m.pData + y * m.RowPitch);
                    out.insert(out.end(), row, row + d.Width);
                }
                ctx->Unmap(s, 0);
            }
            s->Release();
            return out;
        };
        int pairs = 0;
        // DLSS's place in a group: the carry, then the view-size textures come in.
        const auto resolve = [&] {
            pairs = dl::TestCarry(ctx);
            cl::SceneEnd(ctx);
        };
        const auto outerGroup = [&](float value) {  // an eye drawn in its own group
            cl::BeginGroup(ctx, cl::Outer);
            draw(value);
            resolve();
            cl::EndGroup(ctx);
            return viewDepths();
        };
        // Both eyes drawn in outer L's group, outer R's into its copies, and each eye's carry in its own group.
        std::vector<float> gotL, gotR;
        const auto fourViews = [&](float left, float right) {
            cl::BeginGroup(ctx, cl::Outer);
            draw(right);  // the textures without a copy: both eyes' (this image)
            cl::SetRight(ctx, true);
            draw(right);
            cl::SetRight(ctx, false);
            for (int i = 0; i < kDepths; ++i)
                if (cl::RightOf(cl::CloneOf(texZ[i], cl::OuterScene)))
                    ctx->ClearDepthStencilView(dsvZ[i], D3D11_CLEAR_DEPTH, left + (float)i / 256.0f, 0);
            resolve();
            cl::EndGroup(ctx);
            gotL = viewDepths();
            cl::BeginGroup(ctx, cl::Outer);
            cl::SetRight(ctx, true);
            resolve();
            cl::SetRight(ctx, false);
            cl::EndGroup(ctx);
            gotR = viewDepths();
        };
        const auto want = [&](int count) {
            bool ok = true;
            for (int i = 0; i < count; ++i) ok = cl::WantRight(cl::CloneOf(texZ[i], cl::OuterScene)) && ok;
            cl::OnFrameStart(ctx, true);
            for (int i = 0; i < count; ++i) ok = cl::RightOf(cl::CloneOf(texZ[i], cl::OuterScene)) != nullptr && ok;
            return ok;
        };
        outerGroup(0.5f);
        if (pairs < 0) {
            printf("  carry of outer R's copies: not checked, a build without DLSS\n");
        } else {
            expect(pairs == kDepths, "carry: a pair for each depth");
            const size_t own = (size_t)kOwn * 64 * 48;
            int wrong = 0, wrongL = 0, first = -1, most = 0, noCopies = 0;
            for (int cyc = 0; cyc < kCycles; ++cyc) {
                const float left = 0.25f + 0.0078125f * cyc / 4, right = left + 0.25f;
                const std::vector<float> oldL = outerGroup(left), oldR = outerGroup(right);
                noCopies += !want(kOwn);
                fourViews(left, right);
                most = std::max(most, pairs);
                const bool okR = !oldR.empty() && gotR == oldR;
                wrongL += oldL.size() < own || gotL.size() < own || !std::equal(oldL.begin(), oldL.begin() + own, gotL.begin());
                wrong += !okR;
                if (!okR && first < 0) first = cyc + 1;
                cl::DropRight();
                cl::OnFrameStart(ctx, true);
            }
            expect(noCopies == 0, "carry: outer R's copies are made in every cycle");
            expect(wrongL == 0, "carry: outer L's view-size depth as without the copies, in every cycle");
            expect(wrong == 0, "carry: outer R's view-size depth as without the copies, in every cycle");
            expect(most == kDepths + kOwn, "carry: the pairs of dropped copies are gone");
            outerGroup(0.5f);
            expect(pairs == kDepths, "carry: only outer L's pairs after the last drop");
            expect(fullWarnings == 0, "carry: the list is not full in any cycle");
            printf("  carry of outer R's copies: %d cycles, outer R wrong in %d (first: %d), outer L in %d, at most %d pairs, %d warnings\n",
                   kCycles, wrong, first, wrongL, most, fullWarnings);
            // More pairs than the list takes: one warning, however often it is full.
            expect(want(kDepths), "carry: outer R's copies of all depths");
            for (int f = 0; f < 3; ++f) {
                fourViews(0.25f, 0.5f);
                cl::BeginGroup(ctx, cl::Focus);
                draw(0.75f);
                resolve();
                cl::EndGroup(ctx);
            }
            expect(pairs == 64 && fullWarnings == 1, "carry: a full list gives one warning");
            printf("  carry with a full list: %d pairs, %d warnings\n", pairs, fullWarnings);
            cl::DropRight();
        }
        dl::TestCarry(nullptr);
        qvfr::SetLogEcho(nullptr);
        for (FakeObj& z : Z) cl::TestDestroy(false, &z);
        cl::TestDestroy(false, &Ho);
        cl::OnFrameStart(ctx, true);
        cl::Shutdown();
        for (int i = 0; i < kDepths; ++i)
            for (IUnknown* u : {(IUnknown*)dsvZ[i], (IUnknown*)srvZ[i], (IUnknown*)texZ[i]})
                if (u) u->Release();
    }
    cl::SetSrActive(true);
    cl::SetSceneSizes(0, 0, 0, 0);
    cl::SetSr(false);

    // --- A game started with DLAA: no SR path at all until SR is turned on while it runs, then the same scene sets as
    // in a game started with SR.
    const int bad5 = bad;
    cl::SetSrActive(false);
    cl::SetSizes(64, 48, 64, 48, 32, 24);
    for (FakeObj* o : objs5) cl::TestRegister(false, o);
    cl::TestRegister(true, &RS);
    auto frames = [&](int n) {
        for (int f = 0; f < n; ++f) {
            cl::OnFrameStart(ctx, true);
            for (cl::Set kind : {cl::Outer, cl::Focus}) {
                cl::BeginGroup(ctx, kind);
                ctx->ClearRenderTargetView(rtvT, green);
                ctx->ClearRenderTargetView(rtvU, green);
                ID3D11RenderTargetView* h = kind == cl::Outer ? rtvHo : rtvHst;
                ctx->OMSetRenderTargets(1, &h, nullptr);
                cl::OnOMSetRenderTargets(ctx, 1, &h, nullptr, nullptr);
                if (cl::SceneIn()) cl::SceneEnd(ctx);
                else cl::MarkTaa(ctx);
                ctx->OMSetRenderTargets(0, nullptr, nullptr);
                ctx->PSSetShaderResources(0, 1, &srvT);
                ctx->PSSetShaderResources(0, 1, &noSrv);
                cl::EndGroup(ctx);
            }
        }
        cl::OnFrameStart(ctx, true);
    };
    frames(16);
    st = cl::TestGet();
    expect(st.phase == 2 && st.clones[cl::Outer] == 0 && st.clones[cl::Focus] == 3 && st.clones[cl::OuterScene] == 0 &&
               st.clones[cl::FocusScene] == 0,
           "DLAA: ready with focus's 3 clones, no scene sets");
    const uint32_t dlaaGen = cl::Generation();
    frames(4);
    expect(cl::TestGet().phase == 2 && cl::Generation() == dlaaGen, "DLAA: the clones stay as they are");
    for (cl::Set kind : {cl::Outer, cl::Focus}) {
        cl::BeginGroup(ctx, kind);
        cl::SrGroup sg;
        const bool noScene = !cl::SceneIn() && !cl::SrGroupNow(sg) && cl::CarryList(carryC, carryD, 4) == 0;
        expect(noScene && !cl::SceneEnd(ctx) && !cl::SrPostNow() &&
                   size(T.at<ID3D11Texture2D*>(0x58)) ==
                       (kind == cl::Outer ? std::make_pair(64u, 48u) : std::make_pair(32u, 24u)),
               kind == cl::Outer ? "DLAA: outer at the game size, no scene phase"
                                 : "DLAA: focus in its 32 x 24 clones the whole group, no scene phase");
        cl::EndGroup(ctx);
    }
    // The first upscaling mode: the order of quad.cpp's frame start.
    cl::SetSr(true);
    cl::SetSceneSizes(40, 30, 20, 15);
    cl::SetSrActive(true);
    cl::OnFrameStart(ctx, true);
    st = cl::TestGet();
    expect(st.phase == 1 && st.clones[cl::Focus] == 0 && st.learned[0] == 0 && st.learned[1] == 0,
           "SR turned on: the groups are watched from scratch");
    cl::BeginGroup(ctx, cl::Outer);
    expect(!cl::SceneIn() && T.at<void*>(0x58) == texT && devSize(0)[0] == 64,
           "SR turned on: DLAA on the originals while watching");
    cl::EndGroup(ctx);
    frames(16);
    st = cl::TestGet();
    expect(st.phase == 2 && st.textures == 4 && st.clones[cl::Outer] == 0 && st.clones[cl::Focus] == 3 &&
               st.clones[cl::OuterScene] == 2 && st.clones[cl::FocusScene] == 2,
           "SR turned on: ready, the clones of a game started with SR");
    cl::BeginGroup(ctx, cl::Outer);
    nc = cl::CarryList(carryC, carryD, 4);
    expect(cl::SceneIn() && size(T.at<ID3D11Texture2D*>(0x58)) == std::make_pair(40u, 30u) && Ho.at<void*>(0x58) == texHo &&
               nc == 1 && carryD[0] == texT,
           "SR turned on: outer's scene at 40 x 30, its TAA target the original, T carried");
    expect(cl::SceneEnd(ctx) && T.at<void*>(0x58) == texT, "SR turned on: the originals after TAA");
    cl::EndGroup(ctx);
    cl::BeginGroup(ctx, cl::Focus);
    expect(cl::SceneIn() && size(T.at<ID3D11Texture2D*>(0x58)) == std::make_pair(20u, 15u) &&
               size(Hst.at<ID3D11Texture2D*>(0x58)) == std::make_pair(32u, 24u),
           "SR turned on: focus's scene at 20 x 15, its TAA target in focus's 32 x 24 clone");
    cl::SceneEnd(ctx);
    cl::EndGroup(ctx);
    // Back to DLAA in both views: the SR path at a scale of 1, ready at once; then a mode again, without watching.
    cl::SetSr(true);
    cl::SetSceneSizes(64, 48, 32, 24);
    cl::OnFrameStart(ctx, true);
    st = cl::TestGet();
    expect(st.phase == 2 && st.clones[cl::OuterScene] == 0 && st.clones[cl::FocusScene] == 0 && st.clones[cl::Focus] == 3,
           "SR back at DLAA: ready in the same frame start, focus's clones alone");
    cl::BeginGroup(ctx, cl::Focus);
    expect(!cl::SceneIn() && size(T.at<ID3D11Texture2D*>(0x58)) == std::make_pair(32u, 24u),
           "SR back at DLAA: focus in its 32 x 24 clones");
    cl::EndGroup(ctx);
    cl::SetSceneSizes(40, 30, 32, 24);
    cl::OnFrameStart(ctx, true);
    st = cl::TestGet();
    expect(st.phase == 2 && st.clones[cl::OuterScene] == 2 && st.clones[cl::FocusScene] == 0,
           "SR again on outer alone: ready in the same frame start");
    cl::Shutdown();
    // Outer and focus at the game's size: no clones at all with DLAA; SR wakes them.
    cl::SetSceneSizes(0, 0, 0, 0);
    cl::SetSr(false);
    cl::SetSizes(64, 48, 64, 48, 64, 48);
    for (FakeObj* o : objs5) cl::TestRegister(false, o);
    cl::TestRegister(true, &RS);
    frames(2);
    expect(cl::TestGet().phase == 4, "DLAA with every view at the game size: clones not needed");
    // The same sizes with MVR (SetFocusOwn): focus gets clones of its own at the game's size, outer's images stay in the
    // engine's textures, and focus R's twins are third images.
    cl::SetFocusOwn(true);
    frames(18);
    st = cl::TestGet();
    ID3D11Texture2D* const engineT = T.at<ID3D11Texture2D*>(0x58);
    ID3D11Texture2D* const ownT = cl::CloneOf(engineT, cl::Focus);
    expect(st.phase == 2 && st.clones[cl::Focus] == 3 && st.clones[cl::Outer] == 0,
           "same sizes with MVR: focus's 3 clones, as with a smaller focus");
    expect(ownT && ownT != engineT && size(ownT) == std::make_pair(64u, 48u),
           "same sizes with MVR: a texture of its own at the game's size");
    if (ownT && ownT != engineT) {
        cl::WantTwin(engineT);
        cl::OnFrameStart(ctx, true);
        expect(cl::HasTwin(engineT), "same sizes with MVR: focus R's twin");
        ctx->ClearRenderTargetView(rtvT, green);  // outer's image
        for (int eye = 0; eye < 2; ++eye) {
            cl::SetFocusEye(eye);
            cl::BeginGroup(ctx, cl::Focus);
            ctx->ClearRenderTargetView(T.at<ID3D11RenderTargetView*>(0x80), eye ? red : blue);
            cl::EndGroup(ctx);
        }
        ID3D11Texture2D* const twinT = cl::CloneOf(engineT, cl::Focus);
        cl::SetFocusEye(0);
        expect(pixel(engineT) == 0xFF00FF00u, "same sizes with MVR: outer's image stays");
        expect(pixel(ownT) == 0xFFFF0000u && twinT != ownT && pixel(twinT) == 0xFF0000FFu,
               "same sizes with MVR: focus L and focus R in images of their own");
    }
    cl::SetFocusOwn(false);
    frames(2);
    expect(cl::TestGet().phase == 4, "same sizes, MVR off again: clones not needed");
    cl::SetSr(true);
    cl::SetSceneSizes(40, 30, 40, 30);
    frames(17);
    st = cl::TestGet();
    expect(st.phase == 2 && st.clones[cl::OuterScene] == 2 && st.clones[cl::FocusScene] == 2,
           "SR turned on there: scene sets for both kinds");
    cl::Shutdown();
    // The live track map: with DLAA the MVR pass makes its target an array whose slices are focus's maps, then DLSS SR goes
    // on. View 1 reads the map of the early run, at focus's view size, while focus's scene clone is another texture.
    {
        namespace mp = qvfr::mvrpass;
        cl::SetSrActive(false);
        cl::SetSceneSizes(0, 0, 0, 0);
        cl::SetSr(false);
        cl::SetSizes(64, 48, 64, 48, 32, 24);
        for (FakeObj* o : objs5) cl::TestRegister(false, o);
        cl::TestRegister(true, &RS);
        frames(16);
        cl::WantArray(texT, 3);
        frames(2);
        ID3D11Texture2D* map = T.at<ID3D11Texture2D*>(0x58);
        expect(map != texT && cl::IsArray(map) && cl::CloneOf(map, cl::Focus) == map && cl::FocusSlice(map, 0) == 1 &&
                   cl::FocusSlice(map, 0, nullptr, nullptr, true) == 1,
               "map with DLAA: focus's clone is slice 1 of the array");
        // The slice of the array the view sees; 0: another texture or no view.
        const auto seen = [&](int eye) -> UINT {
            cl::SetFocusEye(eye);
            ID3D11ShaderResourceView* v = mp::TestEarlyMap(ctx, eye, map, DXGI_FORMAT_R8G8B8A8_UNORM);
            cl::SetFocusEye(0);
            D3D11_SHADER_RESOURCE_VIEW_DESC d{};
            if (v) v->GetDesc(&d);
            return v && resOf(v) == map && d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY && d.Texture2DArray.ArraySize == 1
                       ? d.Texture2DArray.FirstArraySlice
                       : 0;
        };
        mp::SetSizes(64, 48, 64, 48, 32, 24);
        expect(seen(0) == 1 && seen(1) == 1, "map with DLAA: view 1 reads it");
        cl::SetSr(true);
        cl::SetSceneSizes(40, 30, 20, 15);
        cl::SetSrActive(true);
        mp::SetSceneSizes(40, 30, 20, 15);
        mp::SetSrActive(true);
        frames(18);
        ID3D11Texture2D* scene = cl::CloneOf(map, cl::FocusScene);
        expect(cl::TestGet().phase == 2 && T.at<void*>(0x58) == map && cl::CloneOf(map, cl::Focus) == map && scene && scene != map &&
                   size(scene) == std::make_pair(20u, 15u),
               "map, DLSS SR on: still the array, focus's scene clone of its own");
        expect(cl::FocusSlice(map, 0) == 0 && cl::FocusSlice(map, 0, nullptr, nullptr, true) == 1 &&
                   cl::FocusSlice(map, 1, nullptr, nullptr, true) == 1,
               "map, DLSS SR on: slice 1 for the view-size clone, none for the scene clone");
        const UINT l = seen(0), r = seen(1);
        expect(l == 1 && r == 1, "map, DLSS SR on: view 1 of both eyes reads the early run's map");
        ctx->ClearRenderTargetView(rtvT, green);  // outer's slice
        cl::BeginGroup(ctx, cl::Focus, true);     // as quad's early run
        ctx->ClearRenderTargetView(T.at<ID3D11RenderTargetView*>(0x80), red);
        cl::EndGroup(ctx);
        expect(slicePixel(map, 1) == 0xFF0000FFu && slicePixel(map, 0) != 0xFF0000FFu, "map, DLSS SR on: the early run draws into that slice");
        // Focus R's own map of that size (the four views draw both eyes' in one group); its scene clone has none of its own yet.
        cl::WantTwin(map, true);
        cl::OnFrameStart(ctx, true);
        const UINT l2 = seen(0), r2 = seen(1);
        expect(cl::HasTwin(map, true) && !cl::HasTwin(map) && l2 == 1 && r2 == 2, "map, DLSS SR on: focus R's own is slice 2");
        cl::SetFocusEye(1);
        cl::BeginGroup(ctx, cl::Focus, true);
        ctx->ClearRenderTargetView(T.at<ID3D11RenderTargetView*>(0x80), green);
        cl::EndGroup(ctx);
        cl::SetFocusEye(0);
        expect(slicePixel(map, 2) == 0xFF00FF00u && slicePixel(map, 1) == 0xFF0000FFu,
               "map, DLSS SR on: focus R's early run draws into it, focus L's map stays");
        cl::SetSceneSizes(64, 48, 32, 24);  // DLAA in both views again
        mp::SetSceneSizes(64, 48, 32, 24);
        frames(2);
        expect(cl::TestGet().phase == 2 && !cl::HasTwin(map, true) && seen(0) == 1 && seen(1) == 1,
               "map, back at DLAA: the clones made again, view 1 reads it");
        printf("Live track map in an array, DLSS SR turned on: view 1 reads slice %u / %u (0: not the map)\n", l, r);
        mp::SetSrActive(false);
        mp::SetSceneSizes(0, 0, 0, 0);
        mp::SetSizes(0, 0, 0, 0, 0, 0);
        mp::Shutdown();
        cl::Shutdown();
    }
    cl::SetSrActive(true);
    cl::SetSceneSizes(0, 0, 0, 0);
    cl::SetSr(false);
    if (bad != bad5) printf("Clones: SR turned on while the game runs: %d wrong\n", bad - bad5);
    for (IUnknown* u : {(IUnknown*)texT, (IUnknown*)texU, (IUnknown*)texHst, (IUnknown*)texHo, (IUnknown*)rtvT,
                        (IUnknown*)rtvT2, (IUnknown*)rtvU, (IUnknown*)rtvHst, (IUnknown*)rtvHo, (IUnknown*)srvT})
        u->Release();
    const uint64_t mapChecked = cl::MapChecked() - mapChk0, mapMis = cl::MapMismatches() - mapMis0;
    expect(mapChecked > 0 && mapMis == 0, "view cache mode 3 in scenarios 2 to 5: hits checked, no mismatch");
    printf("Clones view cache mode 3 (scenarios 2 to 5): hits checked through the lock %llu, mismatches %llu\n",
           (unsigned long long)mapChecked, (unsigned long long)mapMis);
    cl::SetMapCache(2);
    printf("Clones check %s: %d wrong (focus smaller %d, outer smaller %d, two-slice arrays %d, three-slice arrays %d, "
           "DLSS SR scene sets %d); %d translations, original pixel 0x%08X, clone pixel 0x%08X\n",
           bad ? "FAILED" : "OK", bad, bad1, bad2 - bad1, bad3 - bad2, bad4 - bad3, bad - bad4, translated1, pxA,
           pxClone);
    for (IUnknown* u : {(IUnknown*)texH, (IUnknown*)rtvH, (IUnknown*)rtvH2}) u->Release();
    for (IUnknown* u : {(IUnknown*)texG, (IUnknown*)srvG, (IUnknown*)rtvG, (IUnknown*)rtvG2, (IUnknown*)rtvGX,
                        (IUnknown*)texS1})
        u->Release();
    for (IUnknown* u : {(IUnknown*)srvA, (IUnknown*)srvC, (IUnknown*)rtvA, (IUnknown*)rtvA2, (IUnknown*)rtvA3,
                        (IUnknown*)rtvD, (IUnknown*)texA, (IUnknown*)texB, (IUnknown*)texC, (IUnknown*)texD,
                        (IUnknown*)texE, (IUnknown*)rtvX, (IUnknown*)rtvP, (IUnknown*)rtvQ, (IUnknown*)rtvS, (IUnknown*)srvQ,
                        (IUnknown*)texP, (IUnknown*)texQ, (IUnknown*)texS})
        u->Release();
    ctx->Release();
    dev->Release();
    return bad ? 9 : 0;
}

}  // namespace

// --dlss-modes: the DLSS render scales in the live settings (common.cpp, live_cfg.cpp). A game started with mode=dlaa
// has every scale at 1 whatever the ini holds (so DLSS SR stays off); in quad views the scales change while it runs, from
// the ini and from the panel, in stereo not.
namespace {
int RunDlssModes(const fs::path& home) {
    namespace lc = qvfr::livecfg;
    using LK = lc::Key;
    int bad = 0;
    auto expect = [&](bool ok, const char* what) {
        if (!ok) ++bad;
        printf("%s: %s\n", ok ? "ok" : "WRONG", what);
    };
    auto write = [&](const char* quad, const char* dlaa) {
        if (FILE* f = _wfopen((home / L"qvfr.ini").c_str(), L"wb")) {
            fprintf(f, "[quad]\nmode=%s\n[dlaa]\n%s", quad, dlaa);
            fclose(f);
        }
        Sleep(20);  // another write time
    };
    auto scales = [](float outer, float focus) {
        const qvfr::Config& c = qvfr::Cfg();
        return fabsf(c.dlaaOuterRenderScale - outer) < 0.001f && fabsf(c.dlaaFocusRenderScale - focus) < 0.001f;
    };
    auto upscales = [] { return qvfr::Upscales(qvfr::Cfg().dlaaOuterRenderScale, qvfr::Cfg().dlaaFocusRenderScale); };

    write("quad", "mode=dlaa\nouter_render_scale=0.5\nfocus_render_scale=0.67\n");
    qvfr::LoadConfig();
    expect(qvfr::Cfg().dlaa && !qvfr::Cfg().dlaaSr && scales(1, 1) && !upscales(), "quad, dlaa: stale scales do nothing");
    expect(qvfr::RenderScalesLive(qvfr::Cfg()) && lc::Get(LK::FocusRenderScale) == 100 && !lc::AnySet(),
           "quad, dlaa: the modes are live, the panel shows DLAA");
    write("quad", "mode=dlaa\n");
    qvfr::ReloadConfig(true);
    expect(scales(1, 1), "quad, dlaa without scales: 1, not the default of mode=dlss");
    write("quad", "mode=dlss\nouter_render_scale=0.5\nfocus_render_scale=1.0\n");
    qvfr::ReloadConfig(true);
    expect(scales(0.5f, 1) && upscales() && !qvfr::Cfg().dlaaSr, "quad, dlaa -> dlss in the ini: the scales apply");
    write("quad", "mode=dlaa\nouter_render_scale=0.5\nfocus_render_scale=1.0\n");
    qvfr::ReloadConfig(true);
    expect(scales(1, 1) && !upscales(), "quad, back to dlaa in the ini");
    lc::Set(LK::FocusRenderScale, 67);
    expect(scales(1, 0.67f) && upscales() && lc::IsSet(LK::FocusRenderScale), "quad, a mode picked in the panel");
    write("quad", "mode=dlaa\npreset=m\n");
    qvfr::ReloadConfig(true);
    expect(scales(1, 0.67f) && qvfr::Cfg().dlaaPreset == 13, "the panel's mode stays over a reloaded ini");
    write("quad", "mode=dlss\nouter_render_scale=1.00\nfocus_render_scale=0.67\n");
    qvfr::ReloadConfig(true);
    expect(scales(1, 0.67f) && !lc::AnySet(), "saved: the ini has the panel's mode");
    lc::Set(LK::FsrSharpness, 35);
    expect(fabsf(qvfr::Cfg().dlaaFsrSharpness - 0.35f) < 0.001f && lc::IsSet(LK::FsrSharpness) &&
               lc::IniText(LK::FsrSharpness, 35) == "0.35" && !strcmp(lc::IniKey(LK::FsrSharpness), "fsr_sharpness"),
           "FSR's sharpening picked in the panel");
    write("quad", "mode=dlss\nupscaler=fsr\nfsr_sharpness=0.35\nouter_render_scale=1.00\nfocus_render_scale=0.67\n");
    qvfr::ReloadConfig(true);
    expect(qvfr::Cfg().dlaaUpscaler == 1 && qvfr::IniCfg().dlaaUpscaler == 1 && !lc::AnySet(),
           "saved: the upscaler and the sharpening in the ini, live");
    lc::Set(LK::FocusSharpening, 1);
    lc::Set(LK::FocusSharpeningFilter, (int)qvfr::SharpeningFilter::Fxaa2Cas);
    lc::Set(LK::FocusSharpeningStrength, 80);
    expect(qvfr::Cfg().focusSharpening && qvfr::Cfg().focusSharpeningFilter == qvfr::SharpeningFilter::Fxaa2Cas &&
               fabsf(qvfr::Cfg().focusSharpeningStrength - 0.8f) < 0.001f &&
               lc::IniText(LK::FocusSharpening, 1) == "1" && lc::IniText(LK::FocusSharpening, 0) == "0" &&
               lc::IniText(LK::FocusSharpeningFilter, lc::Get(LK::FocusSharpeningFilter)) == "fxaa2cas" &&
               lc::IniText(LK::FocusSharpeningStrength, 80) == "0.80" &&
               !strcmp(lc::Section(LK::FocusSharpeningFilter), "quad") &&
               !strcmp(lc::IniKey(LK::FocusSharpeningFilter), "focus_sharpening_filter"),
           "the sharpening set in the panel");
    for (LK k : {LK::FocusSharpening, LK::FocusSharpeningFilter, LK::FocusSharpeningStrength}) lc::Clear(k);
    expect(!qvfr::Cfg().focusSharpening && !lc::AnySet(), "... and put back to the ini");
    lc::Set(LK::FramegenMode, (int)qvfr::FramegenMode::Auto);
    lc::Set(LK::FramegenFlow, 0);
    expect(qvfr::Cfg().framegenMode == qvfr::FramegenMode::Auto && !qvfr::Cfg().framegenFlow &&
               lc::IniText(LK::FramegenMode, (int)qvfr::FramegenMode::TwoX) == "2x" && lc::IniText(LK::FramegenBelow, 80) == "80" &&
               !strcmp(lc::Section(LK::FramegenMode), "framegen") && !strcmp(lc::IniKey(LK::FramegenFlow), "optical_flow"),
           "frame generation picked in the panel");
    lc::Clear(LK::FramegenMode);
    lc::Clear(LK::FramegenFlow);
    expect(qvfr::Cfg().framegenMode == qvfr::FramegenMode::Off && qvfr::Cfg().framegenFlow && !lc::AnySet(),
           "... and put back to the ini");
    // The performance overlay's place and the panel's size.
    namespace hud = qvfr::hud;
    auto place = [](int position, float right, float up) {
        const hud::Settings& s = qvfr::Cfg().fpsHud;
        return s.position == position && hud::AnglesOf(s).right == right && hud::AnglesOf(s).up == up;
    };
    lc::PlaceHud(-21, -6);
    expect(place(hud::Custom, -21, -6) && lc::IsSet(LK::HudPosition) && lc::IsSet(LK::HudHorizontal) &&
               lc::IsSet(LK::HudVertical) && lc::IniText(LK::HudPosition, lc::Get(LK::HudPosition)) == "custom" &&
               lc::IniText(LK::HudHorizontal, lc::Get(LK::HudHorizontal)) == "-21" &&
               !strcmp(lc::IniKey(LK::HudVertical), "vertical_deg"),
           "overlay moved in the panel: a custom place");
    lc::PlaceHud(-22, -6);
    expect(place(hud::Left, -22, -6) && lc::IsSet(LK::HudPosition) && !lc::IsSet(LK::HudHorizontal) &&
               !lc::IsSet(LK::HudVertical),
           "... onto a named place: that place, no angles to save");
    lc::PlaceHud(0, -18);
    expect(place(hud::Bottom, 0, -18) && !lc::AnySet(), "... back to the ini's place: nothing to save");
    lc::PlaceHud(12, 7);
    lc::Set(LK::HudDistance, 80);
    lc::Set(LK::PanelSize, 55);
    expect(fabsf(qvfr::Cfg().fpsHud.distanceM - 0.8f) < 0.001f && fabsf(qvfr::Cfg().panelWidthM - 0.57f * 0.55f) < 0.001f &&
               lc::IniText(LK::PanelSize, 55) == "0.314" && !strcmp(lc::Section(LK::PanelSize), "panel") &&
               !strcmp(lc::IniKey(LK::PanelSize), "width_m") && lc::IniText(LK::HudDistance, 80) == "0.80",
           "the overlay's distance and the panel's size picked in the panel");
    write("quad", "mode=dlss\nupscaler=fsr\nfsr_sharpness=0.35\nouter_render_scale=1.00\nfocus_render_scale=0.67\n"
                  "[fps_hud]\nposition=custom\nhorizontal_deg=12\nvertical_deg=7\ndistance_m=0.80\n[panel]\nwidth_m=0.314\n");
    qvfr::ReloadConfig(true);
    expect(place(hud::Custom, 12, 7) && lc::Get(LK::PanelSize) == 55 && !lc::AnySet(), "saved: the ini has all of them");
    lc::PlaceHud(0, 16);
    expect(place(hud::Top, 0, 16) && !lc::IsSet(LK::HudHorizontal), "a named place over a custom one in the ini");
    lc::ClearAll();
    expect(place(hud::Custom, 12, 7), "restore: the ini's custom place");
    write("quad", "mode=dlss\nupscaler=fsr\nfsr_sharpness=0.35\nouter_render_scale=1.00\nfocus_render_scale=0.67\n");
    qvfr::ReloadConfig(true);
    lc::Set(LK::FocusRenderScale, 100);
    expect(scales(1, 1) && !upscales(), "quad, DLAA picked in the panel");
    lc::ClearAll();
    expect(scales(1, 0.67f), "restore: the ini's mode");
    write("quad", "mode=off\nouter_render_scale=0.33\n");
    qvfr::ReloadConfig(true);
    expect(qvfr::Cfg().dlaa && scales(1, 0.67f), "DLSS off in the ini: the game keeps what it started with");

    write("off", "mode=dlaa\nrender_scale=0.5\n");
    qvfr::LoadConfig();
    expect(!qvfr::RenderScalesLive(qvfr::Cfg()) && qvfr::Cfg().dlaaRenderScale == 1, "stereo, dlaa: the modes are not live");
    lc::Set(LK::RenderScale, 67);
    expect(qvfr::Cfg().dlaaRenderScale == 1, "stereo, dlaa: the panel changes nothing");
    lc::ClearAll();
    write("off", "mode=dlss\nrender_scale=0.5\n");
    qvfr::ReloadConfig(true);
    expect(qvfr::Cfg().dlaaRenderScale == 1, "stereo, dlaa -> dlss in the ini: waits for a restart");
    qvfr::LoadConfig();
    lc::Set(LK::RenderScale, 67);
    expect(qvfr::RenderScalesLive(qvfr::Cfg()) && fabsf(qvfr::Cfg().dlaaRenderScale - 0.67f) < 0.001f,
           "stereo, started with dlss: live");
    lc::ClearAll();
    write("quad", "mode=off\nouter_render_scale=0.5\n");
    qvfr::LoadConfig();
    expect(!qvfr::RenderScalesLive(qvfr::Cfg()), "DLSS off: the modes are not live");
    fs::remove(home / L"qvfr.ini");
    printf("DLSS modes check %s: %d wrong\n", bad ? "FAILED" : "OK", bad);
    return bad ? 9 : 0;
}
}  // namespace

int main(int argc, char** argv) {
    double scene = 0;
    std::string experiment;
    std::string center;
    int fault = 0;
    bool trace = false;
    bool probe = false;
    bool quad = false;
    std::string framegenMode;  // --framegen-mode: [framegen] mode for the scene
    bool dlaa = false;
    bool samplersTest = false;
    bool shotsTest = false;
    bool composeTest = false;
    bool imageCheckTest = false;
    bool clonesTest = false, dlssModesTest = false;
    bool sunFxTest = false;
    bool mvrVsTest = false;
    bool mvrPsTest = false;
    bool mvrPassTest = false;
    bool mvrForwardTest = false;
    bool fourViewsTest = false;
    bool xrLayerTest = false;
    bool framegenTest = false;
    int headsetArgs = 0;  // --framegen-headset: its first argument
    int openVrArgs = 0;   // --framegen-openvr: its first argument
    bool openxrPathTest = false;
    bool passthroughTest = false;
    const char* passthroughCase = "";
    bool xrGazeLayersTest = false;
    bool vectorXrSwitchTest = false;
    bool cpuProfileTest = false;
    bool openxr = false;
    bool noLayer = false;
    bool hookProfile = false;
    std::string sequence;  // --scene: [benchmark] sequence (auto_start_s runs it), settle_s=1
    auto hasValue = [&](int i) { return i + 1 < argc && strncmp(argv[i + 1], "--", 2) != 0; };
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "--scene")) scene = hasValue(i) ? atof(argv[++i]) : 12.0;
        else if (!strcmp(argv[i], "--experiment") && hasValue(i)) experiment = argv[++i];
        else if (!strcmp(argv[i], "--fault") && hasValue(i)) fault = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--trace")) trace = true;
        else if (!strcmp(argv[i], "--probe")) probe = true;
        else if (!strcmp(argv[i], "--quad")) quad = true;
        else if (!strcmp(argv[i], "--framegen-mode") && hasValue(i)) framegenMode = argv[++i];
        else if (!strcmp(argv[i], "--dlaa")) dlaa = true;
        else if (!strcmp(argv[i], "--shots")) shotsTest = true;
        else if (!strcmp(argv[i], "--quad-compose")) composeTest = true;
        else if (!strcmp(argv[i], "--image-check")) imageCheckTest = true;
        else if (!strcmp(argv[i], "--focus-geometry")) return RunGeometry();
        else if (!strcmp(argv[i], "--view-crop")) return RunViewCrop();
        else if (!strcmp(argv[i], "--focus-cull")) return RunFocusCull();
        else if (!strcmp(argv[i], "--perf-wine")) return RunPerfWine();
        else if (!strcmp(argv[i], "--fwd-rec")) {
            char text[512];
            const bool ok = qvfr::fwdrec::SelfTest(text, sizeof(text));
            printf("%s\n", text);
            return ok ? 0 : 1;
        }
        else if (!strcmp(argv[i], "--clones")) clonesTest = true;
        else if (!strcmp(argv[i], "--dlss-modes")) dlssModesTest = true;
        else if (!strcmp(argv[i], "--sun-fx")) sunFxTest = true;
        else if (!strcmp(argv[i], "--context-hooks")) return RunContextHooks();
        else if (!strcmp(argv[i], "--protect")) g_smokeProtect = true;
        else if (!strcmp(argv[i], "--taa-fix")) return RunTaaFix();
        else if (!strcmp(argv[i], "--eye-consts")) return RunEyeConsts();
        else if (!strcmp(argv[i], "--jitter-seq")) return RunJitterSeq();
        else if (!strcmp(argv[i], "--mvr-motion")) return RunMvrMotion();
        else if (!strcmp(argv[i], "--mvr-lock")) return RunMvrLock();
        else if (!strcmp(argv[i], "--framegen-inputs")) return RunFramegenInputs();
        else if (!strcmp(argv[i], "--framegen-warp")) return RunFramegenWarp();
        else if (!strcmp(argv[i], "--framegen-replay") && i + 1 < argc)
            return RunFramegenReplay(argv[i + 1], i + 2 < argc ? argv[i + 2] : nullptr);
        else if (!strcmp(argv[i], "--framegen-bench"))
            return RunFramegenBench(hasValue(i) ? (float)atof(argv[i + 1]) : 1.0f, hasValue(i) && hasValue(i + 1) ? argv[i + 2] : nullptr);
        else if (!strcmp(argv[i], "--far-plane")) return RunFarPlane();
        else if (!strcmp(argv[i], "--mirror-rate")) return RunMirrorRate();
        else if (!strcmp(argv[i], "--resolve-match")) return RunResolveMatch();
        else if (!strcmp(argv[i], "--live-track-mesh")) return RunLiveTrackMesh(hasValue(i) ? argv[i + 1] : nullptr);
        else if (!strcmp(argv[i], "--dlaa-displays")) return RunDlaaDisplays();
        else if (!strcmp(argv[i], "--windscreen-depth")) return RunWindscreenDepth();
        else if (!strcmp(argv[i], "--game-sharpen")) return RunGameSharpen();
        else if (!strcmp(argv[i], "--fixation-depth")) return RunFixationDepth();
        else if (!strcmp(argv[i], "--sr-carry")) return RunSrCarry();
        else if (!strcmp(argv[i], "--nr-bridge")) return RunNrBridge();
        else if (!strcmp(argv[i], "--ngx-log")) return RunNgxLog();
        else if (!strcmp(argv[i], "--samplers")) samplersTest = true;
        else if (!strcmp(argv[i], "--panel")) return RunPanel();
        else if (!strcmp(argv[i], "--perf-overlay")) return RunPerfOverlay();
        else if (!strcmp(argv[i], "--mvr-vs")) mvrVsTest = true;
        else if (!strcmp(argv[i], "--ps-patch-dir") && i + 1 < argc) return RunPsPatchDir(argv[i + 1]);
        else if (!strcmp(argv[i], "--mvr-ps")) mvrPsTest = true;
        else if (!strcmp(argv[i], "--mvr-pass")) mvrPassTest = true;
        else if (!strcmp(argv[i], "--mvr-forward")) mvrForwardTest = true;
        else if (!strcmp(argv[i], "--four-views")) fourViewsTest = true;
        else if (!strcmp(argv[i], "--part") && hasValue(i))
            g_smokePart = argv[++i];
        else if (!strcmp(argv[i], "--four-instances")) g_smokeFourInstances = true;
        else if (!strcmp(argv[i], "--instancing") && hasValue(i)) {
            g_smokeInstancing = true;
            g_smokeVendor = !strcmp(argv[++i], "amd") ? 0x1002 : 0x10DE;
        }
        else if (!strcmp(argv[i], "--hook-profile")) hookProfile = true;
        else if (!strcmp(argv[i], "--sequence") && hasValue(i)) sequence = argv[++i];
        else if (!strcmp(argv[i], "--xr-layer")) xrLayerTest = true;
        else if (!strcmp(argv[i], "--framegen")) framegenTest = true;
        else if (!strcmp(argv[i], "--framegen-headset")) {
            headsetArgs = i + 1;
            break;
        }
        else if (!strcmp(argv[i], "--framegen-openvr")) {
            openVrArgs = i + 1;
            break;
        }
        else if (!strcmp(argv[i], "--openxr-path")) openxrPathTest = true;
        else if (!strcmp(argv[i], "--passthrough")) {
            passthroughTest = true;
            if (i + 1 < argc && argv[i + 1][0] != '-') passthroughCase = argv[++i];
        }
        else if (!strcmp(argv[i], "--xr-gaze-layers")) xrGazeLayersTest = true;
        else if (!strcmp(argv[i], "--gaze-sync")) return RunGazeSync();
        else if (!strcmp(argv[i], "--gaze-thread")) return RunGazeThread();
        else if (!strcmp(argv[i], "--cpu-isolation")) return RunCpuIsolation();
        else if (!strcmp(argv[i], "--vectorxr-switch")) vectorXrSwitchTest = true;
        else if (!strcmp(argv[i], "--cpu-profile")) cpuProfileTest = true;
        else if (!strcmp(argv[i], "--openxr")) openxr = true;
        else if (!strcmp(argv[i], "--openxr-nolayer")) openxr = noLayer = true;
        else if (!strcmp(argv[i], "--center") && i + 2 < argc) {
            center = std::string("center_x=") + argv[i + 1] + "\ncenter_y=" + argv[i + 2] + "\n";
            i += 2;
        } else {
            printf("Unknown or incomplete option: %s\n", argv[i]);
            return 2;
        }
    }
    fs::path home = ExeDir() / L"smoke_home";
    std::error_code ec;
    fs::create_directories(home, ec);
    SetEnvironmentVariableW(L"QVFR_HOME", home.c_str());
    if (shotsTest) return RunShots(home);
    if (composeTest) return RunCompose();
    if (imageCheckTest) return RunImageCheck(home);
    if (vectorXrSwitchTest) return RunVectorXrSwitch(home);
    if (cpuProfileTest) return RunCpuProfile(home);
    if (samplersTest) return RunSamplers();
    // --hook-profile with one of the module tests below: the test runs with [debug] hook_profile on (this thread as outer
    // L's group); the detours must have counted and every scope must have closed.
    auto profiled = [&](int (*run)()) {
        if (!hookProfile) return run();
        qvfr::hookprof::SetOn(true);
        qvfr::hookprof::SetGroup(0);
        const int r = run();
        const uint64_t calls = qvfr::hookprof::TestCalls();
        const int depth = qvfr::hookprof::TestDepth();
        const double groupMs[4] = {};
        qvfr::hookprof::LogStats(groupMs);
        qvfr::hookprof::SetGroup(-1);
        qvfr::hookprof::SetOn(false);
        const bool ok = calls && !depth;
        printf("Hook profile check %s: %llu detour calls measured, scope depth after the test %d (lines in the proxy "
               "log)\n", ok ? "OK" : "FAILED", (unsigned long long)calls, depth);
        return r ? r : ok ? 0 : 5;
    };
    if (clonesTest) return profiled(RunClones);
    if (dlssModesTest) return RunDlssModes(home);
    if (sunFxTest) return profiled(RunSunFx);
    if (g_smokeInstancing) {  // the default mode takes instancing by itself on a card that is not NVIDIA's
        if (FILE* f = _wfopen((home / L"qvfr.ini").c_str(), L"wb")) {
            fputs(g_smokeVendor == 0x10DE ? "[mvr]\nmode=instancing\n" : "[mvr]\nmode=mvr\n", f);
            fclose(f);
        }
        qvfr::LoadConfig();
    }
    if (mvrVsTest) return profiled(RunMvrVs);
    if (mvrPsTest) return profiled(RunMvrPs);
    if (mvrPassTest) return profiled(RunMvrPass);
    if (mvrForwardTest) return profiled(RunMvrForward);
    if (fourViewsTest) return profiled(RunFourViewsSmoke);
    if (headsetArgs) return RunFramegenHeadset(argc - headsetArgs, argv + headsetArgs);
    if (openVrArgs) return RunFramegenOpenVr(argc - openVrArgs, argv + openVrArgs);
    if (framegenTest) {
        const int r = RunFramegen();
        return RunXrFramegen(ExeDir() / L"proxy" / L"openvr_api.dll", ExeDir() / L"smoke_fake" / L"openvr_api.dll", home) | r;
    }
    if (xrLayerTest) return RunXrLayer(ExeDir() / L"proxy" / L"openvr_api.dll", home);
    if (openxrPathTest) return RunOpenXrPath(ExeDir() / L"proxy" / L"openvr_api.dll", home);
    if (passthroughTest)
        return RunPassthrough(ExeDir() / L"proxy" / L"openvr_api.dll", ExeDir() / L"smoke_fake" / L"openvr_api.dll", home,
                              passthroughCase);
    if (xrGazeLayersTest) return RunXrGazeLayers(home);
    if (FILE* f = _wfopen((home / L"qvfr.ini").c_str(), L"wb")) {
        std::string base = scene > 0 ? kSceneIni : kBackgroundIni;
        if (scene > 0 && !sequence.empty()) {  // inside [benchmark]: a second section of that name would not be read
            const std::string at = "auto_start_s=2\n";
            base.insert(base.find(at) + at.size(), "sequence=" + sequence + "\nsettle_s=1\n");
        }
        fputs(base.c_str(), f);
        if (!experiment.empty()) fprintf(f, "[experiment]\nmode=%s\n%s", experiment.c_str(), center.c_str());
        if (fault > 0) fprintf(f, "[test]\nfault_frames=%d\n", fault);
        if (trace) fputs("[trace]\ncallers=1\ndepth=12\n", f);
        if (probe) fputs("[quad]\nmode=probe\nprobe_frames=2\n", f);
        if (quad) fputs("[quad]\nmode=quad\n", f);
        if (dlaa) fputs("[dlaa]\nmode=dlaa\n", f);
        if (!framegenMode.empty()) fprintf(f, "[framegen]\nmode=%s\n", framegenMode.c_str());
        if (openxr)
            fprintf(f, "[runtime]\npath=openxr\nopenxr_layer=%d\n", noLayer ? 0 : 1);
        else
            fputs("[runtime]\npath=openvr\n", f);  // openxr is the default
        fclose(f);
    }

    fs::path dll = ExeDir() / L"proxy" / L"openvr_api.dll";
    HMODULE m = LoadLibraryW(dll.c_str());
    if (!m) {
        printf("Cannot load %ls (error %lu)\n", dll.c_str(), GetLastError());
        return 1;
    }
    auto init = (InitFn)GetProcAddress(m, "VR_Init");
    auto shutdown = (ShutdownFn)GetProcAddress(m, "VR_Shutdown");
    auto compositor = (CompositorFn)GetProcAddress(m, "VRCompositor");
    auto overlay = (OverlayFn)GetProcAddress(m, "VROverlay");
    auto errDesc = (ErrFn)GetProcAddress(m, "VR_GetVRInitErrorAsEnglishDescription");
    auto generic = (GenericFn)GetProcAddress(m, "VR_GetGenericInterface");
    // Flat C exports are thunks to the backend (generated/thunks.asm), resolved on their first call.
    using FlatSizeFn = void(VR_CALLTYPE*)(intptr_t, uint32_t*, uint32_t*);
    using FlatProjFn = vr::HmdMatrix44_t(VR_CALLTYPE*)(intptr_t, vr::EVREye, float, float, vr::EGraphicsAPIConvention);
    auto flatSize = (FlatSizeFn)GetProcAddress(m, "VR_IVRSystem_GetRecommendedRenderTargetSize");
    auto flatProj = (FlatProjFn)GetProcAddress(m, "VR_IVRSystem_GetProjectionMatrix");
    printf("Exports: VR_Init %p, VR_Shutdown %p, VRCompositor %p, VROverlay %p, error description %p, generic %p, "
           "thunks VR_IVRSystem_GetRecommendedRenderTargetSize %p, VR_IVRSystem_GetProjectionMatrix %p\n",
           (void*)init, (void*)shutdown, (void*)compositor, (void*)overlay, (void*)errDesc, (void*)generic,
           (void*)flatSize, (void*)flatProj);
    if (!init || !shutdown || !compositor || !overlay || !errDesc || !generic || !flatSize || !flatProj) return 1;

    vr::EVRInitError err = vr::VRInitError_None;
    vr::IVRSystem* sys = init(&err, scene > 0 ? vr::VRApplication_Scene : vr::VRApplication_Background);
    printf("VR_Init = %p, error %d: %s\n", (void*)sys, (int)err, errDesc(err));
    int rc = 0;
    if (sys) {
        uint32_t w = 0, h = 0;
        sys->GetRecommendedRenderTargetSize(&w, &h);
        float l, r, t, b;
        sys->GetProjectionRaw(vr::Eye_Left, &l, &r, &t, &b);
        sys->GetProjectionMatrix(vr::Eye_Left, 0.05f, 1000.0f, vr::API_DirectX);
        sys->GetEyeToHeadTransform(vr::Eye_Right);
        // A second call site hit several times: with --trace one more stack of this method, counted, not logged again.
        // The volatile counter keeps the compiler from unrolling the loop into separate call sites.
        for (volatile int i = 0; i < 4; ++i) sys->GetEyeToHeadTransform((vr::EVREye)(i & 1));
        printf("Size %u x %u, left eye: left %.4f right %.4f top %.4f bottom %.4f\n", w, h, l, r, t, b);
        vr::IVRCompositor* comp = compositor();
        vr::IVROverlay* ov = overlay();
        void* sys9 = generic(vr::IVRSystem_Version, &err);
        printf("VRCompositor %p, VROverlay %p, VR_GetGenericInterface(IVRSystem_009) %p (same as VR_Init: %s)\n",
               (void*)comp, (void*)ov, sys9, sys9 == sys ? "yes" : "no");
        // The thunks must hand every argument through: integer registers, xmm2/xmm3 floats, a stack argument and the
        // hidden return pointer of HmdMatrix44_t. OpenComposite has no flat exports, so there they return 0.
        uint32_t fw = 0, fh = 0;
        flatSize((intptr_t)sys, &fw, &fh);
        const vr::HmdMatrix44_t want = sys->GetProjectionMatrix(vr::Eye_Right, 0.05f, 1000.0f, vr::API_DirectX);
        const vr::HmdMatrix44_t got = flatProj((intptr_t)sys, vr::Eye_Right, 0.05f, 1000.0f, vr::API_DirectX);
        const bool sameProj = memcmp(&want, &got, sizeof(want)) == 0;
        printf("Thunks: GetRecommendedRenderTargetSize %u x %u (%s), GetProjectionMatrix(right) %s\n", fw, fh,
               fw == w && fh == h ? "same as the interface" : "DIFFERENT (0 x 0 = backend without the export)",
               sameProj ? "same as the interface" : "DIFFERENT");
        if (!openxr && (fw != w || fh != h || !sameProj)) rc = 1;
        if (scene > 0 && comp && rc == 0) rc = RunScene(sys, comp, ov, scene, probe);
        shutdown();
        if (trace && rc == 0) rc = CheckTrace(home / L"logs");
        if (probe && rc == 0) rc = CheckProbe(home / L"logs");
        if (quad && rc == 0) rc = CheckQuad(home / L"logs");
        if (dlaa && rc == 0) rc = CheckDlaa(home / L"logs");
    }
    printf("Proxy log: %ls\n", (home / L"logs").c_str());
    return rc;
}
