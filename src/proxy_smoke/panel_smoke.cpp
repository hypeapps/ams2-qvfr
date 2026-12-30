// qvfr_proxy_smoke --panel: the settings panel's picture (panel_ui.h) without the game. RmlUi draws the tabs, rows,
// side column and action bar into the texture on a D3D11 device with the debug layer; each picture (three tabs
// with DLSS5 and a three-tab one with the cursor) must hold the background, the red accent and text, the mouse
// must find the tabs, rows, options, a bar and the actions, the picture must change with the selection and the
// keys' zone and not be drawn again without a change, and the "game's" state (a render target, a viewport, a pixel
// shader resource) must be the same after drawing. With QVFR_PANEL_BMP=<path> the pictures are saved next to it
// (<name>_<n>.bmp).
#include <windows.h>

#include <d3d11.h>
#include <d3d11sdklayers.h>
#include <dxgi.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

#include "panel_ui.h"

namespace {

constexpr unsigned kW = 1500, kH = 1400;
IDXGIAdapter1* NvidiaAdapter() {
    IDXGIFactory1* f = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&f))) return nullptr;
    IDXGIAdapter1* found = nullptr;
    for (UINT i = 0; !found; ++i) {
        IDXGIAdapter1* a = nullptr;
        if (f->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 d{};
        a->GetDesc1(&d);
        if (d.VendorId == 0x10DE) found = a;
        else a->Release();
    }
    f->Release();
    return found;
}

bool ReadBack(ID3D11Device* dev, ID3D11DeviceContext* ctx, ID3D11Texture2D* tex, std::vector<uint32_t>& out) {
    D3D11_TEXTURE2D_DESC d{};
    tex->GetDesc(&d);
    d.Usage = D3D11_USAGE_STAGING;
    d.BindFlags = 0;
    d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* st = nullptr;
    if (FAILED(dev->CreateTexture2D(&d, nullptr, &st))) return false;
    ctx->CopyResource(st, tex);
    D3D11_MAPPED_SUBRESOURCE m{};
    if (FAILED(ctx->Map(st, 0, D3D11_MAP_READ, 0, &m))) {
        st->Release();
        return false;
    }
    out.resize((size_t)d.Width * d.Height);
    for (UINT y = 0; y < d.Height; ++y)
        memcpy(&out[(size_t)y * d.Width], (const uint8_t*)m.pData + (size_t)y * m.RowPitch, d.Width * 4);
    ctx->Unmap(st, 0);
    st->Release();
    return true;
}

void SaveBmp(const char* path, const std::vector<uint32_t>& px, unsigned w, unsigned h) {
    FILE* f = fopen(path, "wb");
    if (!f) return;
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + w * h * 4;
    ih.biSize = sizeof(ih);
    ih.biWidth = (LONG)w;
    ih.biHeight = -(LONG)h;  // top-down
    ih.biPlanes = 1;
    ih.biBitCount = 32;
    fwrite(&fh, sizeof(fh), 1, f);
    fwrite(&ih, sizeof(ih), 1, f);
    for (uint32_t p : px) {  // RGBA -> BGRA
        const uint32_t bgra = (p & 0xFF00FF00u) | ((p & 0xFFu) << 16) | ((p >> 16) & 0xFFu);
        fwrite(&bgra, 4, 1, f);
    }
    fclose(f);
}

}  // namespace

int RunPanel() {
    IDXGIAdapter1* adapter = NvidiaAdapter();
    ID3D11Device* dev = nullptr;
    ID3D11DeviceContext* ctx = nullptr;
    const D3D_DRIVER_TYPE type = adapter ? D3D_DRIVER_TYPE_UNKNOWN : D3D_DRIVER_TYPE_HARDWARE;
    const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_1;
    const bool debugLayer = SUCCEEDED(D3D11CreateDevice(adapter, type, nullptr, D3D11_CREATE_DEVICE_DEBUG, &fl, 1,
                                                        D3D11_SDK_VERSION, &dev, nullptr, &ctx));
    if (!debugLayer &&
        FAILED(D3D11CreateDevice(adapter, type, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        printf("Panel: D3D11CreateDevice failed\n");
        if (adapter) adapter->Release();
        return 1;
    }
    if (adapter) adapter->Release();
    ID3D11InfoQueue* info = nullptr;
    if (debugLayer) dev->QueryInterface(__uuidof(ID3D11InfoQueue), (void**)&info);
    printf("Panel: D3D11 device, debug layer %s\n", debugLayer ? "on" : "off");

    // The "game's" state: a render target, a viewport and a pixel shader resource that must survive the panel.
    D3D11_TEXTURE2D_DESC gd{};
    gd.Width = 64;
    gd.Height = 64;
    gd.MipLevels = 1;
    gd.ArraySize = 1;
    gd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    gd.SampleDesc.Count = 1;
    gd.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    ID3D11Texture2D *gameRt = nullptr, *gameTex = nullptr;
    ID3D11RenderTargetView* gameRtv = nullptr;
    ID3D11ShaderResourceView* gameSrv = nullptr;
    if (FAILED(dev->CreateTexture2D(&gd, nullptr, &gameRt)) || FAILED(dev->CreateTexture2D(&gd, nullptr, &gameTex)) ||
        FAILED(dev->CreateRenderTargetView(gameRt, nullptr, &gameRtv)) ||
        FAILED(dev->CreateShaderResourceView(gameTex, nullptr, &gameSrv))) {
        printf("Panel: game state textures failed\n");
        return 1;
    }
    const D3D11_VIEWPORT gameVp{3, 5, 40, 30, 0, 1};
    ctx->OMSetRenderTargets(1, &gameRtv, nullptr);
    ctx->RSSetViewports(1, &gameVp);
    ctx->PSSetShaderResources(0, 1, &gameSrv);

    int fails = 0;
    {
        qvfr::panelui::Ui ui;
        if (!ui.Init(dev, kW, kH)) {
            printf("Panel: Init failed: %s\n", ui.why().c_str());
            return 1;
        }
        using R = qvfr::panelui::Row;
        using V = qvfr::panelui::View;
        using H = qvfr::panelui::Hit;
        auto row = [](R::Kind k, const char* label, const char* value, float fill, bool on, const char* hint) {
            R r;
            r.kind = k;
            r.label = label;
            r.value = value;
            r.fill = fill;
            r.on = on;
            r.hint = hint;
            return r;
        };
        auto choice = [&](const char* label, std::vector<std::string> options, int option, const char* hint) {
            R r = row(R::Choice, label, "", -1, false, hint);
            r.options = std::move(options);
            r.option = option;
            return r;
        };
        auto base = [&](int tab) {
            V v;
            v.title = "Mod settings";
            v.tabs = {"Rendering", "Eye tracking", "Sharpening", "DLSS5", "Frame generation", "Overlays"};
            v.tab = tab;
            v.selected = 0;
            v.actions = {"Save to qvfr.ini", "Restore"};
            v.actionDim = {false, false};
            v.status = "2 changes not saved";
            return v;
        };
        std::vector<V> views;
        V fsr;
        {
            V v = base(0);
            auto preset = [&](const char* label, const char* desc, int option) {
                R r = choice(label, {"F", "J", "K", "L", "M"}, option, "");
                r.desc = desc;
                r.optionsLabel = "Preset";
                return r;
            };
            auto modes = [&](int option, const char* caption) {
                R r = choice("Mode", {"DLAA", "Quality", "Balanced", "Performance", "Ultra performance"}, option, "");
                r.tiles = true;
                r.optionNumbers = {"100", "67", "58", "50", "33"};
                r.optionBars = {1.0f, 0.4489f, 0.3364f, 0.25f, 0.1089f};
                r.caption = caption;
                return r;
            };
            v.rows.push_back(row(R::Toggle, "Multi-View Rendering (MVR)", "ON", -1, true,
                                 "The outer view draws the scene of its sharp area in the same pass. Saves CPU time "
                                 "every frame. Turns back on only in a game started with it"));
            v.rows.push_back(row(R::Toggle, "DLSS or FSR", "ON", -1, true,
                                 "Replaces the game's TAA. Turns back on only in a game started with it"));
            v.rows.push_back(choice("Upscaler", {"NVIDIA DLSS", "AMD FSR"}, 0,
                                    "FSR has the same modes as DLSS, without the presets"));
            v.rows.push_back(row(R::Toggle, "NVIDIA DLSS5", "ON", -1, true,
                                 "NVIDIA's model reworks the light and materials of the image. Turns DLSS on"));
            v.rows.push_back(row(R::Head, "Presets and modes", "", -1, false, ""));
            v.rows.push_back(preset("Focus", "The sharp area you look at", 2));
            v.rows.push_back(modes(0, "1810 x 1518, no upscaling"));
            v.rows.push_back(preset("Periphery", "The whole field of view", 0));
            v.rows.back().changed = true;
            v.rows.push_back(modes(3, "1207 x 1012, upscaled to 2413 x 2024"));
            v.sideHead = "This session";
            v.stats = {{"On, performance", "Quad views"}, {"Upscaling", "DLSS"}};
            qvfr::panelui::Preview& p = v.preview;
            p.show = true;
            p.head = "Quad views preview";
            p.aspect = 5060.0f / 6032;
            p.areaX = p.areaY = 0.35f;
            p.areaW = p.areaH = 0.3f;
            p.sharp = 0.2f;
            p.outerDensity = 0.4f;
            p.focusDensity = 1.0f;
            p.gridW = 6032;
            p.gridH = 5060;
            p.outerW = 1207;
            p.outerH = 1012;
            p.focusW = 1810;
            p.focusH = 1518;
            p.outerSize = "1207 x 1012 to 2413 x 2024 px";
            p.focusSize = "1810 x 1518 px";
            views.push_back(v);
            // The same tab with FSR, drawn after the others (index 4).
            fsr = v;
            fsr.tabs = {"Rendering", "Eye tracking", "Sharpening", "Frame generation", "Overlays"};
            fsr.selected = 2;
            fsr.rows = {v.rows[0], v.rows[1], v.rows[2],
                        row(R::Value, "FSR sharpening", "20%", 0.2f, false, "On top of the game's own sharpening. 0 is off"),
                        row(R::Head, "Focus", "", -1, false, ""), modes(0, "1810 x 1518, no upscaling"),
                        row(R::Head, "Periphery", "", -1, false, ""), modes(3, "1207 x 1012, upscaled to 2413 x 2024")};
            fsr.rows[2].option = 1;
            fsr.rows[2].changed = true;
            fsr.rows[5].options[0] = fsr.rows[7].options[0] = "Native AA";
            fsr.stats[1].label = "FSR";
        }
        {
            V v = base(1);
            v.rows.push_back(row(R::Toggle, "Eye tracking", "ON", -1, true, "Off: the sharp area stays straight ahead."));
            v.rows.back().keys = {"Right Ctrl", "F1"};
            v.rows.push_back(row(R::Toggle, "Show the gaze", "OFF", -1, false,
                                 "A white ring where you look. Red where the focus starts to blend in, green where it is sharp"));
            v.rows.push_back(row(R::Value, "Hold the last gaze", "0.6 s", 0.3f, false,
                                 "How long the sharp area waits when the eye tracker loses your eyes"));
            v.rows.push_back(row(R::Head, "Focus shift with eye tracking", "", -1, false, ""));
            v.rows.push_back(row(R::Value, "Horizontal", "+0%", 0.5f, false, "+ moves both areas away from the nose"));
            v.rows.push_back(row(R::Value, "Vertical", "+0%", 0.5f, false, "+ moves both areas up"));
            v.rows.push_back(row(R::Head, "Focus shift without eye tracking", "", -1, false, ""));
            v.rows.push_back(row(R::Value, "Horizontal", "+0%", 0.5f, false, ""));
            v.rows.push_back(row(R::Value, "Vertical", "+0%", 0.5f, false, ""));
            v.rows.push_back(row(R::Head, "Focus edge", "", -1, false, ""));
            v.rows.push_back(row(R::Value, "Transition thickness", "0.20", 0.4f, false,
                                 "Width of the blend between the focus and the periphery"));
            v.rows.back().changed = true;
            v.sideHead = "Eye tracker";
            v.stats = {{"Tracking", "State"}, {"Follows your gaze", "Focus"}, {"30 x 30%", "Focus area"}};
            views.push_back(v);
        }
        {
            V v = base(3);
            v.rows.push_back(row(R::Toggle, "DLSS5", "ON", -1, true, "Turns DLSS5 off and on again to compare"));
            v.rows.push_back(row(R::Value, "Intensity", "1.00", 1.0f, false, "How much of the model's change reaches the image"));
            v.rows.push_back(choice("Style", {"Default", "1", "Cinematic", "3"}, 2,
                                    "The model's look. Cinematic: softer, photographic light"));
            v.rows.push_back(choice("Preset", {"Default", "#1", "#2", "#3"}, 0,
                                    "The model's variant. #1 costs about twice the GPU time"));
            v.rows.push_back(row(R::Value, "Strength", "1.5x", 0.5f, false, "Multiplies the model's change; above 1 stronger"));
            v.rows.push_back(row(R::Value, "Local tone", "1.00", 0.5f, false, "Light and shadow in small areas (local contrast)"));
            v.rows.push_back(row(R::Value, "Local structure", "1.00", 0.5f, false, "Fine detail and texture of surfaces"));
            v.rows.push_back(row(R::Toggle, "Auto mask", "ON", -1, true, "Leaves flat text and displays as they are"));
            v.rows.push_back(row(R::Head, "Periphery", "", -1, false, ""));
            v.rows.push_back(row(R::Toggle, "DLSS5 on the periphery", "OFF", -1, false,
                                 "The periphery too; hides the tone step at the focus edge, about +0.5 ms"));
            v.rows.push_back(choice("Resolution", {"Full", "1/2", "1/3"}, 1,
                                    "Lower is cheaper; only the model's change is enlarged back"));
            v.rows.back().dim = true;
            v.rows.push_back(row(R::Value, "Area", "100%", 1.0f, false, "Only this centre part of the periphery goes through the model"));
            v.rows.back().dim = true;
            v.rows.push_back(choice("Evaluation", {"With the focus", "Separate"}, 0,
                                    "Separate: the periphery does not change the focus, about +0.9 ms"));
            v.rows.back().dim = true;
            v.sideHead = "Last second";
            v.bigValue = "3.95";
            v.bigLabel = "ms DLSS5 on the GPU";
            v.stats = {{"90 fps", "Frame rate"}, {"11.09 ms", "GPU frame"}, {"6.42 ms", "CPU frame"}};
            v.detailsHead = "DLSS5 cost";
            v.details = {{"3.31 ms", "Model"}, {"0.34 ms", "Queue switches"}, {"0.12 ms", "Guides"},
                         {"0.16 ms", "Pack and unpack"}, {"2.9 MP", "Atlas"}};
            views.push_back(v);
        }
        {
            V v = base(4);  // without DLSS5: five tabs
            v.tabs = {"Rendering", "Eye tracking", "Sharpening", "Frame generation", "Overlays"};
            v.selected = 1;
            v.rows.push_back(row(R::Head, "Performance overlay", "", -1, false, ""));
            v.rows.push_back(row(R::Toggle, "Show", "OFF", -1, false, ""));
            v.rows.push_back(choice("Layout", {"Full", "Minimal"}, 0, ""));
            v.rows.push_back(choice("Position", {"Bottom", "Top", "Left", "Right"}, -1, ""));
            v.rows.back().value = "Custom";
            v.rows.back().changed = true;
            v.rows.push_back(row(R::Value, "Horizontal", "12\xC2\xB0 right", 0.65f, false, ""));
            v.rows.back().changed = true;
            v.rows.push_back(row(R::Value, "Vertical", "18\xC2\xB0 down", 15.0f / 66, false, ""));
            v.rows.push_back(row(R::Value, "Distance", "0.49 m", 19.0f / 120, false, ""));
            v.rows.push_back(row(R::Value, "Size", "100%", 1.0f / 3.0f, false, ""));
            v.rows.push_back(row(R::Toggle, "Fade when not looking", "OFF", -1, false,
                                 "With eye tracking, the overlay fades to 10% while you look elsewhere and comes back "
                                 "when you look at it. Without a gaze it stays fully visible."));
            v.rows.push_back(row(R::Head, "Settings panel (this panel)", "", -1, false, ""));
            v.rows.push_back(row(R::Value, "Size", "100%", 0.5f, false, ""));
            v.place = {"Position in your view", 12, -18, 23, 10};
            v.sideHead = "Hotkey";
            v.keys = {"Right Ctrl", "F3"};
            v.sideNote = "Shows or hides the performance overlay at any time";
            v.cursor = true;
            v.cursorX = 1400;
            v.cursorY = 640;
            views.push_back(v);
        }
        views.push_back(fsr);
        {
            V v = base(4);
            v.rows.push_back(choice("Generated frames", {"Off", "Automatic", "2x"}, 1,
                                    "A picture of the mod's own between two frames of the game. Automatic: only while the "
                                    "game cannot hold the refresh rate. Needs TAA"));
            v.rows.push_back(row(R::Value, "Automatic: turn on below", "95%", 0.94f, false,
                                 "Share of the headset's refresh rate the game has to fall under"));
            v.rows.push_back(row(R::Toggle, "NVIDIA optical flow", "ON", -1, true,
                                 "Finds the motion of fences and windscreen stickers, which the game gives none for. NVIDIA "
                                 "RTX only"));
            v.sideHead = "Now";
            v.stats = {{"2x", "State"}};
            v.sideNote = "A generated frame follows every frame of the game";
            views.push_back(v);
        }
        {
            V v = base(2);
            v.rows.push_back(row(R::Toggle, "Sharpening", "ON", -1, true,
                                 "It only applies to the focus image and replaces the game's active sharpening (or FSR "
                                 "sharpening)."));
            v.rows.push_back(choice("Filter", {"LumaSharpen", "CAS", "FXAA2", "FXAA2 CAS"}, 0,
                                    "FXAA2 also smooths edges and is softer"));
            v.rows.push_back(row(R::Value, "Strength", "25%", 0.25f, false, ""));
            views.push_back(v);
        }
        {
            V v = base(0);  // the game without TAA: nothing of DLSS and FSR
            v.tabs = {"Rendering", "Eye tracking", "Sharpening", "Frame generation", "Overlays"};
            v.rows = {views[0].rows[0]};
            v.sideHead = "This session";
            v.stats = {{"On, performance", "Quad views"}, {"Need TAA", "DLSS and FSR"}};
            v.preview = views[0].preview;
            views.push_back(v);
        }
        std::vector<std::vector<uint32_t>> pictures;
        std::vector<unsigned> heights;  // each picture's height (the overlay shows the texture down to it)
        const char* bmp = getenv("QVFR_PANEL_BMP");
        for (size_t t = 0; t < views.size(); ++t) {
            ui.Set(views[t]);
            std::vector<uint32_t> a;
            if (!ui.Render(ctx) || !ReadBack(dev, ctx, ui.Texture(), a)) {
                printf("Panel: render of picture %zu failed\n", t);
                return 1;
            }
            // Background (dark), the accent (red) and text (light) must all be there.
            size_t dark = 0, red = 0, light = 0;
            for (uint32_t p : a) {
                const int r = p & 0xFF, g = (p >> 8) & 0xFF, bl = (p >> 16) & 0xFF;
                if (r < 40 && g < 40 && bl < 40) ++dark;
                if (r > 180 && g < 70 && bl < 70) ++red;
                if (r > 200 && g > 200 && bl > 200) ++light;
            }
            heights.push_back(ui.ContentHeight());
            printf("Panel: picture %zu (%ux%u, %u high): dark %zu, red %zu, light %zu pixels\n", t, kW, kH, heights.back(),
                   dark, red, light);
            if (dark < a.size() / 2 || red < 500 || light < 500) ++fails;
            if (bmp) {
                std::string path = bmp;
                const size_t dot = path.rfind('.');
                path.insert(dot == std::string::npos ? path.size() : dot, "_" + std::to_string(t));
                const std::vector<uint32_t> shown(a.begin(), a.begin() + (size_t)kW * heights.back());
                SaveBmp(path.c_str(), shown, kW, heights.back());
                printf("Panel: picture %zu saved to %s\n", t, path.c_str());
            }
            pictures.push_back(std::move(a));
        }
        // The overlay's box in the view follows its place.
        {
            auto boxCentre = [&](const std::vector<uint32_t>& a) {
                size_t n = 0;
                double x = 0, y = 0;
                for (unsigned py = 200; py < 620; ++py)
                    for (unsigned px = 1030; px < 1470; ++px) {
                        const uint32_t p = a[(size_t)py * kW + px];
                        if ((p & 0xFF) > 150 && ((p >> 8) & 0xFF) < 90 && ((p >> 16) & 0xFF) < 90) ++n, x += px, y += py;
                    }
                return n > 2000 ? std::pair<double, double>{x / n, y / n} : std::pair<double, double>{-1, -1};
            };
            V moved = views[3];
            moved.place.right = -20;
            moved.place.up = 16;
            ui.Set(moved);
            std::vector<uint32_t> b;
            ui.Render(ctx);
            ReadBack(dev, ctx, ui.Texture(), b);
            const auto from = boxCentre(pictures[3]), to = boxCentre(b);
            // 32 degrees left and 34 up at 5.25 px per degree.
            const bool ok = from.first > 0 && to.first > 0 && std::fabs(from.first - to.first - 168) < 4 &&
                            std::fabs(from.second - to.second - 178.5) < 4;
            printf("Panel: the overlay's box moved %.0f px left and %.0f up: %s\n", from.first - to.first,
                   from.second - to.second, ok ? "ok" : "WRONG");
            if (!ok) ++fails;
        }
        // What the mouse finds in the DLSS5 picture (its layout drawn last but one: draw it again).
        ui.Set(views[2]);
        ui.Render(ctx, true);
        int tabsFound = 0, lastTab = -1, rowsFound = 0, options = 0, bars = 0, actions = 0;
        for (float x = 4; x < kW; x += 8) {
            const H h = ui.HitTest(x, 84 + 40);
            if (h.kind == H::Tab && h.index != lastTab) {
                lastTab = h.index;
                ++tabsFound;
            }
        }
        for (float y = 160; y < kH - 120; y += 6)
            if (ui.HitTest(60, y).kind == H::Row) ++rowsFound;
        float barY = -1;
        for (float y = 160; y < kH - 120 && (barY < 0 || !options); y += 4)
            for (float x = 500; x < 1000; x += 6) {
                const H h = ui.HitTest(x, y);
                if (h.kind == H::Option) ++options;
                if (h.kind == H::Bar && barY < 0) {
                    barY = y;
                    ++bars;
                    const float f0 = h.fraction, f1 = ui.HitTest(x + 60, y).fraction;
                    if (!(f1 > f0) || ui.BarFraction(h.index, x - 1000) != 0.0f || ui.BarFraction(h.index, x + 1000) != 1.0f)
                        bars = -1000;  // the bar's fraction must grow to the right and stay in 0..1 past its ends
                }
            }
        int close = 0;
        for (float x = 900; x < kW; x += 8) {  // the action bar right above the key line (82 px each), Close in that line
            if (ui.HitTest(x, (float)ui.ContentHeight() - 82 - 41).kind == H::Action) ++actions;
            const H k = ui.HitTest(x, (float)ui.ContentHeight() - 41);
            if (k.kind == H::Action && k.index == 2) ++close;
        }
        // The top bar moves the panel, over its whole width.
        const bool title = ui.HitTest(30, 40).kind == H::Title && ui.HitTest(700, 40).kind == H::Title &&
                           ui.HitTest(kW - 60, 40).kind == H::Title;
        printf("Panel: hits: %d tabs, %d row points, %d option points, bar %s, %d action points, %d Close points, top bar %s\n",
               tabsFound, rowsFound, options, bars > 0 ? "ok" : "MISSING OR WRONG", actions, close, title ? "ok" : "MISSING");
        if (tabsFound != 6 || !title || rowsFound < 50 || options < 3 || bars <= 0 || actions < 4 || close < 3) ++fails;
        // The panel is as tall as its tab: the shorter Overlays tab below the Rendering tab, which fits the texture.
        printf("Panel: heights: Rendering %u, Overlays %u of %u px\n", heights[0], heights[3], kH);
        if (!(heights[3] < heights[0]) || heights[0] > kH) ++fails;
        // The DLSS5 rows are taller than their part: they scroll, the panel keeps its height, and
        // the keys' row comes into view. Rows scrolled out of it are not found.
        ui.Set(views[2]);
        ui.Render(ctx, true);
        const int lastRow = (int)views[2].rows.size() - 1;
        auto points = [&](int index) {
            int n = 0;
            for (float y = 160; y < (float)kH; y += 4) {
                const H h = ui.HitTest(60, y);
                n += (h.kind == H::Row || h.kind == H::Option) && h.index == index;
            }
            return n;
        };
        const float max = ui.ScrollMax();
        const bool top = ui.ScrollTop() == 0 && points(0) > 4 && points(lastRow) == 0;
        const bool barHit = ui.HitTest(988, 400).kind == H::Scroll;
        ui.Reveal(lastRow);
        const bool drawn = ui.Render(ctx);
        const bool end = drawn && std::fabs(ui.ScrollTop() - max) < 1 && points(lastRow) > 4 && points(0) == 0;
        if (bmp) {
            std::vector<uint32_t> a;
            ReadBack(dev, ctx, ui.Texture(), a);
            a.resize((size_t)kW * ui.ContentHeight());
            std::string path = bmp;
            path.insert(path.rfind('.') == std::string::npos ? path.size() : path.rfind('.'), "_2end");
            SaveBmp(path.c_str(), a, kW, ui.ContentHeight());
        }
        ui.DragScroll(170, true);  // the track's top
        ui.DragScroll(0, false);
        const bool dragged = ui.Render(ctx) && ui.ScrollTop() == 0;
        ui.ScrollBy(84);
        ui.Render(ctx);
        const bool wheel = std::fabs(ui.ScrollTop() - (std::min)(84.0f, max)) < 1;
        ui.ScrollBy(-10000);
        ui.Set(views[0]);
        ui.Render(ctx, true);
        const bool none = ui.ScrollMax() == 0 && ui.HitTest(988, 400).kind != H::Scroll;
        printf("Panel: scroll: DLSS5 tab %u px high, %.0f px out of view; top %s, bar %s, last row %s, drag %s, wheel %s, "
               "no bar on Rendering %s\n",
               heights[2], max, top ? "ok" : "WRONG", barHit ? "ok" : "MISSING", end ? "ok" : "WRONG",
               dragged ? "ok" : "WRONG", wheel ? "ok" : "WRONG", none ? "ok" : "WRONG");
        if (max < 20 || heights[2] > 1330 || !top || !barHit || !end || !dragged || !wheel || !none) ++fails;
        for (unsigned h : heights)
            if (h >= kH) ++fails;  // cut at the texture's end
        ui.Set(views[2]);
        ui.Render(ctx, true);
        // No change: no new picture. A new measured value: a new picture. Another selection: a different picture.
        ui.Set(views[2]);
        const bool again = ui.Render(ctx);
        views[2].stats[0].value = "45 fps";
        ui.Set(views[2]);
        const bool statDrawn = ui.Render(ctx);
        views[2].stats[0].value = "90 fps";
        views[2].selected = 3;
        ui.Set(views[2]);
        std::vector<uint32_t> b;
        if (!ui.Render(ctx) || !ReadBack(dev, ctx, ui.Texture(), b)) {
            printf("Panel: second render failed\n");
            return 1;
        }
        size_t diff = 0;
        for (size_t i = 0; i < b.size(); ++i) diff += pictures[2][i] != b[i];
        views[2].zone = V::Actions;
        ui.Set(views[2]);
        std::vector<uint32_t> c;
        ui.Render(ctx);
        ReadBack(dev, ctx, ui.Texture(), c);
        size_t zoneDiff = 0;
        for (size_t i = 0; i < b.size(); ++i) zoneDiff += b[i] != c[i];
        printf("Panel: unchanged picture drawn again: %s; a new measured value drawn: %s; another selection changed %zu "
               "pixels; the action bar's focus %zu\n",
               again ? "yes" : "no", statDrawn ? "yes" : "no", diff, zoneDiff);
        if (again || !statDrawn || diff < 1000 || zoneDiff < 200) ++fails;
        // The game's state after drawing.
        ID3D11RenderTargetView* rtv = nullptr;
        ID3D11ShaderResourceView* srv = nullptr;
        D3D11_VIEWPORT vp{};
        UINT nvp = 1;
        ctx->OMGetRenderTargets(1, &rtv, nullptr);
        ctx->RSGetViewports(&nvp, &vp);
        ctx->PSGetShaderResources(0, 1, &srv);
        const bool same = rtv == gameRtv && srv == gameSrv && nvp == 1 && vp.TopLeftX == gameVp.TopLeftX &&
                          vp.Width == gameVp.Width && vp.Height == gameVp.Height;
        printf("Panel: the game's render target, viewport and shader resource after drawing: %s\n",
               same ? "unchanged" : "CHANGED");
        if (!same) ++fails;
        if (rtv) rtv->Release();
        if (srv) srv->Release();
    }  // the panel is released here, while the device lives

    if (info) {
        UINT64 errors = 0;
        const UINT64 n = info->GetNumStoredMessages();
        for (UINT64 k = 0; k < n; ++k) {
            SIZE_T len = 0;
            info->GetMessage(k, nullptr, &len);
            std::vector<char> buf(len);
            auto* msg = (D3D11_MESSAGE*)buf.data();
            if (FAILED(info->GetMessage(k, msg, &len))) continue;
            if (msg->Severity <= D3D11_MESSAGE_SEVERITY_ERROR) {
                if (errors < 5) printf("  D3D11 debug: %.*s\n", (int)msg->DescriptionByteLength, msg->pDescription);
                ++errors;
            }
        }
        printf("Panel: D3D11 debug layer errors: %llu\n", (unsigned long long)errors);
        if (errors) ++fails;
        info->Release();
    }
    ctx->OMSetRenderTargets(0, nullptr, nullptr);
    ctx->PSSetShaderResources(0, 0, nullptr);
    gameSrv->Release();
    gameRtv->Release();
    gameTex->Release();
    gameRt->Release();
    ctx->Release();
    dev->Release();
    printf("Panel: %s\n", fails ? "FAIL" : "PASS");
    return fails ? 1 : 0;
}
