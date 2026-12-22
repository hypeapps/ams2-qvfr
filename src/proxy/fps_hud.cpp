#include "fps_hud.h"
#include <windows.h>
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cwchar>
#include <initializer_list>
#include <mutex>
#include <string>
#include "common.h"
#include "diag.h"

namespace qvfr::hud {
namespace {
std::mutex g_settingsMutex;
Settings g_configured, g_live;
bool g_keyDown = false;
std::wstring g_notice;  // ShowNotice, until g_noticeUntil (NowMs)
double g_noticeUntil = -1;

std::mutex g_pictureMutex;
std::shared_ptr<const Picture> g_picture;
uint64_t g_serial = 0;

std::atomic<bool> g_xrPresenting{false};

bool Scene(const XrFrameEndInfo* info) {
    if (!info || !info->layers) return false;
    for (uint32_t i = 0; i < info->layerCount; ++i)
        if (info->layers[i] && info->layers[i]->type == XR_TYPE_COMPOSITION_LAYER_PROJECTION) return true;
    return false;
}

// The settings panel's palette (panel_ui.cpp): graphite, one red accent; the graphs green, yellow and red against the
// frame budget.
constexpr COLORREF kBg = RGB(13, 12, 14), kBar = RGB(21, 20, 24), kGraphBg = RGB(17, 16, 20);
constexpr COLORREF kRule = RGB(29, 28, 33), kWhite = RGB(255, 255, 255), kHeadLabel = RGB(208, 210, 216);
constexpr COLORREF kLabel = RGB(163, 167, 176), kUnit = RGB(127, 131, 144);
constexpr COLORREF kSecond = RGB(196, 199, 206), kBudget = RGB(226, 35, 26), kBorder = RGB(42, 42, 48);
constexpr COLORREF kGood = RGB(47, 217, 79), kWarn = RGB(255, 204, 51), kBad = kBudget;
constexpr COLORREF kOverBudget = RGB(44, 19, 18);  // the graph's zone above the budget: the red at 13% on kGraphBg
constexpr COLORREF kCoreIdle = RGB(107, 110, 118), kCoreBusy = kBudget;

constexpr int kPad = 24, kGap = 32, kColW = ((int)kWidth - 2 * kPad - kGap) / 2;
constexpr int kGraphH = 76, kRowPitch = 38;
constexpr double kBudgetAt = 0.8;  // the budget's height in the graph
constexpr int kBarW = 8, kBarStride = 13;  // the graph's capsules (kGraphFrames fill a column)
constexpr int kMiniW = 104, kMiniH = 40, kMiniFrames = 10, kMiniBarW = 6, kMiniStride = 10;  // the minimal's graphs
constexpr int kCoresH = 30;  // the cores' blocks
constexpr float kBusyCore = 65;  // a core above this load (%) is red
constexpr double kCorner = 18, kBorderW = 2;  // the picture's rounded corners and border, px

// The panel's fonts (panel.rc) for GDI, once per process; they stay private to the process.
void LoadFonts() {
    static std::once_flag once;
    std::call_once(once, [] {
        HMODULE self = nullptr;
        GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&LoadFonts), &self);
        for (const wchar_t* name : {L"PANEL_FONT_BODY_400", L"PANEL_FONT_BODY_600", L"PANEL_FONT_HEAD_600",
                                    L"PANEL_FONT_HEAD_700"}) {
            HRSRC r = FindResourceW(self, name, MAKEINTRESOURCEW(10));  // RT_RCDATA
            HGLOBAL g = r ? LoadResource(self, r) : nullptr;
            DWORD fonts = 0;
            if (!g || !AddFontMemResourceEx(LockResource(g), SizeofResource(self, r), nullptr, &fonts))
                Log("Performance overlay: font %s not loaded; a system font is used", Narrow(name).c_str());
        }
    });
}

// GDI renders only into a private memory bitmap. Never captures a screen or changes a game render target. Text is
// placed by its baseline.
class Canvas {
public:
    HDC dc = nullptr;
    HBITMAP bitmap = nullptr;
    HGDIOBJ previous = nullptr;
    HFONT tile = nullptr, tileLabel = nullptr, big = nullptr, value = nullptr, head = nullptr, unit = nullptr,
          second = nullptr, label = nullptr, section = nullptr;
    uint32_t* pixels = nullptr;
    Canvas() {
        LoadFonts();
        dc = CreateCompatibleDC(nullptr);
        BITMAPINFO bi{};
        bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
        bi.bmiHeader.biWidth = kWidth;
        bi.bmiHeader.biHeight = -(LONG)kMaxHeight;
        bi.bmiHeader.biPlanes = 1;
        bi.bmiHeader.biBitCount = 32;
        bi.bmiHeader.biCompression = BI_RGB;
        bitmap = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&pixels, nullptr, 0);
        if (dc && bitmap) previous = SelectObject(dc, bitmap);
        if (dc) {
            SetBkMode(dc, TRANSPARENT);
            SetTextAlign(dc, TA_BASELINE | TA_LEFT | TA_NOUPDATECP);
        }
        const std::initializer_list<const wchar_t*> barlow = {L"Barlow Condensed"};
        const std::initializer_list<const wchar_t*> barlowSemi = {L"Barlow Condensed SemiBold", L"Barlow Condensed"};
        tile = Font(50, FW_BOLD, barlow);
        tileLabel = Font(24, FW_BOLD, barlow);
        big = Font(34, FW_BOLD, barlow);
        value = Font(30, FW_BOLD, barlow);
        head = Font(28, FW_BOLD, barlow);
        unit = Font(24, FW_SEMIBOLD, barlowSemi);
        second = Font(28, FW_SEMIBOLD, barlowSemi);
        label = Font(24, FW_NORMAL, {L"Inter"});
        section = Font(26, FW_SEMIBOLD, barlowSemi);
    }
    ~Canvas() {
        if (previous) SelectObject(dc, previous);
        for (HGDIOBJ o : {(HGDIOBJ)bitmap, (HGDIOBJ)tile, (HGDIOBJ)tileLabel, (HGDIOBJ)big, (HGDIOBJ)value,
                          (HGDIOBJ)head, (HGDIOBJ)unit, (HGDIOBJ)second, (HGDIOBJ)label, (HGDIOBJ)section})
            if (o) DeleteObject(o);
        if (dc) DeleteDC(dc);
    }
    bool Ok() const {
        return dc && bitmap && pixels && tile && tileLabel && big && value && head && unit && second && label &&
               section;
    }
    // The first face GDI really has (a missing one would silently become another font), else Segoe UI.
    HFONT Font(int px, int weight, std::initializer_list<const wchar_t*> faces) {
        if (!dc) return nullptr;
        for (const wchar_t* face : faces) {
            HFONT f = CreateFontW(-px, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                                  CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, face);
            if (!f) continue;
            wchar_t got[LF_FACESIZE] = {};
            HGDIOBJ old = SelectObject(dc, f);
            GetTextFaceW(dc, LF_FACESIZE, got);
            SelectObject(dc, old);
            if (!_wcsicmp(got, face)) return f;
            DeleteObject(f);
        }
        return CreateFontW(-px, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                           CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    }
    void Fill(int x, int y, int w, int h, COLORREF color) {
        SetDCBrushColor(dc, color);
        RECT r{x, y, x + w, y + h};
        FillRect(dc, &r, (HBRUSH)GetStockObject(DC_BRUSH));
    }
    int Width(const std::wstring& text, HFONT font) {
        HGDIOBJ old = SelectObject(dc, font);
        SIZE s{};
        GetTextExtentPoint32W(dc, text.c_str(), (int)text.size(), &s);
        SelectObject(dc, old);
        return s.cx;
    }
    // x: the left edge, or with right = true the right edge; y: the baseline. Returns the text's width.
    int Text(const std::wstring& text, int x, int y, HFONT font, COLORREF color, bool right = false) {
        const int w = Width(text, font);
        HGDIOBJ old = SelectObject(dc, font);
        SetTextColor(dc, color);
        TextOutW(dc, right ? x - w : x, y, text.c_str(), (int)text.size());
        SelectObject(dc, old);
        return w;
    }
    // A section's title (GPU, CPU): red capitals spaced apart. Returns its width.
    int Section(const std::wstring& text, int x, int y) {
        SetTextCharacterExtra(dc, 3);
        const int w = Text(text, x, y, section, kBudget);
        SetTextCharacterExtra(dc, 0);
        return w;
    }
    int SectionWidth(const std::wstring& text) {
        SetTextCharacterExtra(dc, 3);
        const int w = Width(text, section);
        SetTextCharacterExtra(dc, 0);
        return w;
    }
    // A value with its unit after it, ending at `right`. Returns the value's left edge.
    int ValueUnit(int right, int y, const std::wstring& v, const std::wstring& u, HFONT font, COLORREF color = kWhite) {
        int x = right;
        if (!u.empty()) x -= Text(u, right, y, unit, kUnit, true) + 4;
        return x - Text(v, x, y, font, color, true);
    }
};

std::wstring F(const wchar_t* fmt, double v) {
    wchar_t b[64];
    swprintf_s(b, fmt, v);
    return b;
}

std::wstring Of(double used, double total) {
    wchar_t b[64];
    if (used >= 0 && total > 0) swprintf_s(b, L"%.1f / %.1f", used, total);
    else if (used >= 0) swprintf_s(b, L"%.1f", used);
    else if (total > 0) swprintf_s(b, L"-- / %.1f", total);
    else wcscpy_s(b, L"--");
    return b;
}

// The frame rate's tile: its colour against the headset's refresh rate (95% and more, 75% and more, less; with frame
// generation against the share the game renders; grey while measuring) and dark or light text that reads on it.
struct TileColors {
    COLORREF back, number, sub;
};
TileColors Tile(const perf::Snapshot& v) {
    if (v.measuring || v.fps <= 0 || v.hz <= 0) return {RGB(96, 96, 96), kWhite, RGB(220, 220, 224)};
    const double ratio = v.fps * v.framesPerGameFrame / v.hz;
    if (ratio >= 0.95) return {kGood, RGB(11, 42, 18), RGB(19, 70, 31)};
    if (ratio >= 0.75) return {kWarn, RGB(58, 44, 0), RGB(92, 70, 0)};
    return {kBad, kWhite, RGB(255, 214, 207)};
}

// A frame time against the budget: green with room, yellow close to it, red over it.
COLORREF BudgetColor(double ms, double budget) {
    if (budget <= 0) return kGood;
    const double ratio = ms / budget;
    return ratio <= 0.85 ? kGood : ratio <= 1.0 ? kWarn : kBad;
}

// A bar with a round top, smooth at its edge, written straight into the bitmap (GDI flushed first).
void Capsule(Canvas& c, int x, int w, int top, int bottom, COLORREF color) {
    const double r = w / 2.0, cx = x + r, cy = top + r;
    const int cr = color & 0xff, cg = (color >> 8) & 0xff, cb = (color >> 16) & 0xff;
    for (int py = (std::max)(top, 0); py < (std::min)(bottom, (int)kMaxHeight); ++py)
        for (int px = (std::max)(x, 0); px < (std::min)(x + w, (int)kWidth); ++px) {
            int in = 16;
            if (py < cy) {  // the round top: 4 x 4 samples per pixel
                in = 0;
                for (int sy = 0; sy < 4; ++sy)
                    for (int sx = 0; sx < 4; ++sx) {
                        const double dx = px + (sx + 0.5) / 4 - cx, dy = py + (sy + 0.5) / 4 - cy;
                        in += dy >= 0 || dx * dx + dy * dy <= r * r;
                    }
            }
            if (!in) continue;
            uint32_t& p = c.pixels[(size_t)py * kWidth + px];  // 0x00RRGGBB
            const int pr = (p >> 16) & 0xff, pg = (p >> 8) & 0xff, pb = p & 0xff;
            const double k = in / 16.0;
            p = ((uint32_t)std::lround(pr + (cr - pr) * k) << 16) | ((uint32_t)std::lround(pg + (cg - pg) * k) << 8) |
                (uint32_t)std::lround(pb + (cb - pb) * k);
        }
}

// The last `count` frames in a w x h box, newest on the right: one capsule per frame, its colour against the budget;
// the zone above the budget tinted red under a red line.
void Graph(Canvas& c, int x, int y, int w, int h, const std::vector<perf::Sample>& frames, float perf::Sample::* field,
           double budget, int count, int barW, int stride) {
    c.Fill(x, y, w, h, kGraphBg);
    const int bottom = y + h - 2, span = h - 4;
    if (budget > 0) {
        const int line = bottom - (int)std::lround(kBudgetAt * span);
        c.Fill(x, y, w, line - y, kOverBudget);
        c.Fill(x, line, w, 1, kBudget);
    }
    GdiFlush();
    const double range = budget > 0 ? budget / kBudgetAt : 20.0;
    const int inset = (w - count * stride + (stride - barW)) / 2;  // the capsules centred in the box
    int bx = x + w - inset - barW;
    int n = 0;
    for (size_t i = frames.size(); i-- > 0 && n < count; bx -= stride, ++n) {
        const float ms = frames[i].*field;
        if (ms < 0) continue;
        const int bh = (std::max)(barW, (int)std::lround(std::clamp(ms / range, 0.0, 1.0) * span));
        Capsule(c, bx, barW, bottom - bh, bottom, BudgetColor(ms, budget));
    }
}

// The top bar. Full: the frame rate's tile, the average, the dropped frames and the clock; minimal: the tile, then the
// GPU and CPU frame times, each with a small graph of the last frames. Returns the picture's width.
int Header(Canvas& c, const perf::Snapshot& v, bool minimal) {
    // The frame rate's tile at the left edge: the number, and "FPS" over the refresh rate next to it.
    const TileColors t = Tile(v);
    // With frame generation the game's frames, then what the headset gets.
    const std::wstring fps = v.measuring || v.fps <= 0 ? L"--"
                             : v.shownFps > 0          ? F(L"%.0f", v.fps) + L"\u2192" + F(L"%.0f", v.shownFps)
                                                       : F(L"%.0f", v.fps);
    const std::wstring hz = v.hz > 0 ? F(L"/ %.0f Hz", v.hz) : L"";
    const int numW = c.Width(fps, c.tile), subW = (std::max)(c.Width(L"FPS", c.tileLabel), c.Width(hz, c.unit));
    const int tileW = kPad + numW + 8 + subW + 18;
    const int y = 41;
    struct Time {
        const wchar_t* label;
        std::wstring value, unit;
        float perf::Sample::* field;
    };
    const double budget = v.hz > 0 ? 1000.0 * v.framesPerGameFrame / v.hz : 0;
    auto time = [&](const wchar_t* label, double ms, bool off, float perf::Sample::* field) {
        if (off) return Time{label, L"off", L"", nullptr};
        if (ms < 0) return Time{label, L"--", L"ms", field};
        return Time{label, F(L"%.2f", ms), L"ms", field};
    };
    const Time times[2] = {time(L"GPU", v.gpuMs, v.gpuTimingOff, &perf::Sample::gpuMs),
                           time(L"CPU", v.cpuMs, false, &perf::Sample::cpuMs)};
    constexpr int kItemGap = 28, kGraphGap = 14;
    int width = (int)kWidth;
    if (minimal) {
        width = tileW;
        for (const Time& m : times)
            width += kItemGap + c.SectionWidth(m.label) + 10 + c.Width(m.value, c.big) +
                     (m.unit.empty() ? 0 : 4 + c.Width(m.unit, c.unit)) + (m.field ? kGraphGap + kMiniW : 0);
        width = (std::min)((int)kWidth, width + kPad);
    }
    c.Fill(0, 0, width, kCompactHeight, kBar);
    c.Fill(0, 0, tileW, kCompactHeight, t.back);
    c.Text(fps, kPad, 48, c.tile, t.number);
    c.Text(L"FPS", kPad + numW + 8, 27, c.tileLabel, t.number);
    if (!hz.empty()) c.Text(hz, kPad + numW + 8, 50, c.unit, t.sub);
    if (minimal) {
        const int miniY = (int)(kCompactHeight - kMiniH) / 2;
        int x = tileW;
        for (const Time& m : times) {
            x += kItemGap;
            x += c.Section(m.label, x, y) + 10;
            x += c.Text(m.value, x, y, c.big, kWhite);
            if (!m.unit.empty()) x += 4 + c.Text(m.unit, x + 4, y, c.unit, kUnit);
            if (m.field) {
                x += kGraphGap;
                Graph(c, x, miniY, kMiniW, kMiniH, v.graph, m.field, budget, kMiniFrames, kMiniBarW, kMiniStride);
                x += kMiniW;
            }
        }
        return width;
    }
    int x = tileW + 28;
    x += c.Text(L"Avg", x, y, c.label, kHeadLabel) + 8;
    x += c.Text(v.measuring || v.avgFps < 0 ? L"--" : F(L"%.1f", v.avgFps), x, y, c.big, kWhite) + 30;
    x += c.Text(L"Dropped", x, y, c.label, kHeadLabel) + 8;
    c.Text(v.measuring || v.dropped < 0 ? L"--" : std::to_wstring(v.dropped), x, y, c.big, kWhite);
    if (!v.clock.empty()) c.Text(v.clock, width - kPad, y, c.second, kWhite, true);
    return width;
}

// A column's title with its frame time, its graph, then rows from the returned first row's baseline on.
int Column(Canvas& c, int x, int top, const wchar_t* title, double ms, bool off, const perf::Snapshot& v,
           float perf::Sample::* field, double budget) {
    const int y = top + 30;
    c.Section(title, x, y);
    if (off) c.ValueUnit(x + kColW, y, L"off", L"", c.big, kUnit);
    else c.ValueUnit(x + kColW, y, ms >= 0 ? F(L"%.2f", ms) : L"--", L"ms", c.big);
    Graph(c, x, top + 42, kColW, kGraphH, v.graph, field, budget, (int)kGraphFrames, kBarW, kBarStride);
    return top + 42 + kGraphH + 34;
}

// The thin line between two rows of a column whose upper row has its baseline at `y`: halfway between the upper row's
// text (down to about its baseline) and the next one's capitals (about kRowPitch - 21 lower).
void Rule(Canvas& c, int x, int y) { c.Fill(x, y + 8, kColW, 1, kRule); }

// Each logical processor's load as a block, across a column below the baseline `y`, red above kBusyCore.
void Cores(Canvas& c, int x, int y, const std::vector<float>& cores) {
    const int n = (int)cores.size();
    if (!n) return;
    constexpr int kGapPx = 3;
    const int bw = (std::max)(1, (kColW - (n - 1) * kGapPx) / n);
    int bx = x + (kColW - (n * bw + (n - 1) * kGapPx)) / 2;
    const int bottom = y + 12 + kCoresH;
    for (float load : cores) {
        const int bh = std::clamp((int)std::lround(std::clamp(load, 0.0f, 100.0f) / 100.0f * kCoresH * 1.3f), 6,
                                  kCoresH);
        c.Fill(bx, bottom - bh, bw, bh, load > kBusyCore ? kCoreBusy : kCoreIdle);
        bx += bw + kGapPx;
    }
}

int Details(Canvas& c, const perf::Snapshot& v) {
    const double budget = v.hz > 0 ? 1000.0 * v.framesPerGameFrame / v.hz : 0;
    const int top = (int)kCompactHeight + 10;
    const int gx = kPad, cx = kPad + kColW + kGap, gr = gx + kColW, cr = cx + kColW;
    int y = Column(c, gx, top, L"GPU", v.gpuMs, v.gpuTimingOff, v, &perf::Sample::gpuMs, budget);
    Column(c, cx, top, L"CPU", v.cpuMs, false, v, &perf::Sample::cpuMs, budget);
    const int first = y;
    // GPU
    c.Text(L"Load", gx, y, c.label, kLabel);
    const int left = c.ValueUnit(gr, y, v.gpuLoad >= 0 ? std::to_wstring(v.gpuLoad) : L"--", L"%", c.value);
    if (v.gpuTempC >= 0) c.Text(std::to_wstring(v.gpuTempC) + L"°C", left - 12, y, c.second, kSecond, true);
    Rule(c, gx, y);
    y += kRowPitch;
    c.Text(L"Clock", gx, y, c.label, kLabel);
    c.ValueUnit(gr, y, v.gpuClockMhz >= 0 ? std::to_wstring(v.gpuClockMhz) : L"--", L"MHz", c.value);
    Rule(c, gx, y);
    y += kRowPitch;
    c.Text(L"VRAM", gx, y, c.label, kLabel);
    c.ValueUnit(gr, y, Of(v.vramUsedGb, v.vramTotalGb), L"GB", c.value);
    if (v.dlssMs >= 0) {
        Rule(c, gx, y);
        y += kRowPitch;
        c.Text(v.fsr ? L"FSR" : L"DLSS", gx, y, c.label, kLabel);
        c.ValueUnit(gr, y, F(L"%.2f", v.dlssMs), L"ms", c.value);
    }
    if (v.dlss5) {
        Rule(c, gx, y);
        y += kRowPitch;
        c.Text(L"DLSS5", gx, y, c.label, kLabel);
        c.ValueUnit(gr, y, v.dlss5Ms >= 0 ? F(L"%.2f", v.dlss5Ms) : L"--", L"ms", c.value);
    }
    // CPU: the load, the memory, then the cores' blocks under their title and the busiest core's load.
    int yc = first;
    c.Text(L"Load", cx, yc, c.label, kLabel);
    c.ValueUnit(cr, yc, v.cpuLoad >= 0 ? F(L"%.0f", v.cpuLoad) : L"--", L"%", c.value);
    Rule(c, cx, yc);
    yc += kRowPitch;
    c.Text(L"RAM", cx, yc, c.label, kLabel);
    c.ValueUnit(cr, yc, Of(v.ramUsedGb, v.ramTotalGb), L"GB", c.value);
    Rule(c, cx, yc);
    yc += kRowPitch;
    c.Text(L"Cores", cx, yc, c.label, kLabel);
    float busiest = -1;
    for (float load : v.cores) busiest = (std::max)(busiest, load);
    c.ValueUnit(cr, yc, busiest >= 0 ? F(L"%.0f", busiest) : L"--", L"%", c.value);
    Cores(c, cx, yc, v.cores);
    const int coresBottom = yc + 12 + kCoresH;
    return (std::max)(y + 16, coresBottom + 12);
}
}  // namespace

void Configure(const Settings& value) {
    const Settings s = Sanitize(value);
    std::lock_guard lock(g_settingsMutex);
    const bool wasEnabled = g_live.enabled;
    g_live = s;
    // A shortcut toggle survives unrelated slider changes and repeated publication of the same INI.
    if (s.enabled == g_configured.enabled) g_live.enabled = wasEnabled;
    g_configured = s;
}

void PollHotkey() {
    std::lock_guard lock(g_settingsMutex);
    const bool down = g_live.hotkey && g_live.key && (GetAsyncKeyState(g_live.key) & 0x8000) &&
                      (!g_live.modifier || (GetAsyncKeyState(g_live.modifier) & 0x8000));
    if (down && !g_keyDown) {
        g_live.enabled = !g_live.enabled;
        Log("Performance overlay: %s (hotkey 0x%X + 0x%X)", g_live.enabled ? "on" : "off", g_live.modifier, g_live.key);
    }
    g_keyDown = down;
}

Settings Current() { std::lock_guard lock(g_settingsMutex); return g_live; }

void ShowNotice(const std::wstring& text, double ms) {
    std::lock_guard lock(g_settingsMutex);
    g_notice = text;
    g_noticeUntil = NowMs() + ms;
}

Settings Shown() {
    std::lock_guard lock(g_settingsMutex);
    Settings s = g_live;
    if (NowMs() < g_noticeUntil) s.enabled = true;
    return s;
}

void SetEnabled(bool on) {
    std::lock_guard lock(g_settingsMutex);
    if (g_live.enabled == on) return;
    g_live.enabled = on;
    Log("Performance overlay: %s (settings panel)", on ? "on" : "off");
}

std::vector<uint32_t> Render(const perf::Snapshot& value, const Settings& settings, uint32_t& width,
                             uint32_t& height) {
    // Reuse the memory DC, fonts and pens on the drawing thread.
    thread_local Canvas c;
    width = height = 0;
    if (!c.Ok()) return {};
    std::wstring notice;
    {
        std::lock_guard lock(g_settingsMutex);
        if (NowMs() < g_noticeUntil) notice = g_notice;
    }
    c.Fill(0, 0, kWidth, kMaxHeight, kBg);
    if (!notice.empty()) {
        width = (uint32_t)(std::min)((int)kWidth, c.Width(notice, c.big) + 2 * kPad);
        height = kCompactHeight;
        c.Fill(0, 0, (int)width, (int)height, kBar);
        c.Text(notice, kPad, 42, c.big, kWhite);
    } else {
        width = (uint32_t)Header(c, value, !settings.details);
        const int bottom = settings.details ? Details(c, value) : (int)kCompactHeight;
        height = (uint32_t)std::clamp(bottom, (int)kCompactHeight, (int)kMaxHeight);
    }
    GdiFlush();
    // GDI BGRA -> RGBA with straight alpha (the layer declares unpremultiplied): rounded corners, smooth at the edge,
    // and a thin border along it. Only the band along the edge needs the shape.
    std::vector<uint32_t> rgba((size_t)width * height);
    const double hw = width / 2.0, hh = height / 2.0;
    const int br = kBorder & 0xff, bg = (kBorder >> 8) & 0xff, bb = (kBorder >> 16) & 0xff;
    const uint32_t band = (uint32_t)kBorderW + 2;
    for (uint32_t py = 0; py < height; ++py)
        for (uint32_t x = 0; x < width; ++x) {
            const uint32_t p = c.pixels[(size_t)py * kWidth + x];
            int r = (p >> 16) & 0xff, g = (p >> 8) & 0xff, b = p & 0xff;
            const bool nearX = x < (uint32_t)kCorner + band || x >= width - (uint32_t)kCorner - band;
            const bool nearY = py < (uint32_t)kCorner + band || py >= height - (uint32_t)kCorner - band;
            const bool inside = x >= band && x < width - band && py >= band && py < height - band;
            if (inside && !(nearX && nearY)) {
                rgba[(size_t)py * width + x] = (kAlpha << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
                continue;
            }
            const double qx = std::fabs(x + 0.5 - hw) - (hw - kCorner), qy = std::fabs(py + 0.5 - hh) - (hh - kCorner);
            const double ox = (std::max)(qx, 0.0), oy = (std::max)(qy, 0.0);
            const double d = std::sqrt(ox * ox + oy * oy) + (std::min)((std::max)(qx, qy), 0.0) - kCorner;
            const double cover = std::clamp(0.5 - d, 0.0, 1.0), edge = std::clamp(d + kBorderW + 0.5, 0.0, 1.0);
            r = (int)std::lround(r + (br - r) * edge);
            g = (int)std::lround(g + (bg - g) * edge);
            b = (int)std::lround(b + (bb - b) * edge);
            const uint32_t a = (uint32_t)std::lround(kAlpha * cover);
            rgba[(size_t)py * width + x] = (a << 24) | ((uint32_t)b << 16) | ((uint32_t)g << 8) | (uint32_t)r;
        }
    return rgba;
}

void Publish(std::vector<uint32_t> rgba, uint32_t width, uint32_t height) {
    auto p = std::make_shared<Picture>();
    p->rgba = std::move(rgba);
    p->width = width;
    p->height = height;
    std::lock_guard lock(g_pictureMutex);
    p->serial = ++g_serial;
    g_picture = std::move(p);
}

void ClearPicture() {
    std::lock_guard lock(g_pictureMutex);
    g_picture.reset();
}

std::shared_ptr<const Picture> Latest() {
    std::lock_guard lock(g_pictureMutex);
    return g_picture;
}

bool XrPresenting() { return g_xrPresenting.load(); }

namespace {
std::atomic<float> g_opacity{1};
bool g_looking = true;      // the gaze is on the overlay (render thread)
double g_lookedAt = -1e9;   // when it last was (ms)
double g_fadeAt = -1;       // the last update (ms)

// The gaze ray from the eyes hits the overlay's rectangle, grown by margin metres on each side.
bool GazeOn(const Settings& s, const Picture& picture, float degX, float degY, float margin) {
    constexpr double rad = 3.14159265358979323846 / 180;
    double d[3] = {std::tan(degX * rad), std::tan(degY * rad), -1};
    const Pose p = PoseOf(s);
    const double n[3] = {p.rot[0][2], p.rot[1][2], p.rot[2][2]}, r[3] = {p.rot[0][0], p.rot[1][0], p.rot[2][0]},
                 u[3] = {p.rot[0][1], p.rot[1][1], p.rot[2][1]};
    const double dn = d[0] * n[0] + d[1] * n[1] + d[2] * n[2];
    if (std::fabs(dn) < 1e-6) return false;
    const double t = (p.pos[0] * n[0] + p.pos[1] * n[1] + p.pos[2] * n[2]) / dn;
    if (t <= 0) return false;
    double off[3];
    for (int i = 0; i < 3; ++i) off[i] = t * d[i] - p.pos[i];
    const double w = QuadWidthM(s, picture.width), h = QuadWidthM(s) * picture.height / kWidth;
    return std::fabs(off[0] * r[0] + off[1] * r[1] + off[2] * r[2]) <= w / 2 + margin &&
           std::fabs(off[0] * u[0] + off[1] * u[1] + off[2] * u[2]) <= h / 2 + margin;
}
}  // namespace

void UpdateGaze(bool ok, float degX, float degY, double nowMs) {
    constexpr double kEaseMs = 200, kHoldMs = 300;
    const Settings s = Current();
    const auto picture = Latest();
    float target = 1;
    if (s.enabled && s.gazeFade && ok && picture && picture->Valid()) {
        // The tracker's error: the gaze counts within kOnDeg of the overlay and leaves it only beyond kOffDeg, with a
        // short hold, so its jitter at the edge does not flicker.
        constexpr double kOnDeg = 4, kOffDeg = 6, rad = 3.14159265358979323846 / 180;
        const float margin = (float)(s.distanceM * std::tan((g_looking ? kOffDeg : kOnDeg) * rad));
        if (GazeOn(s, *picture, degX, degY, margin)) g_lookedAt = nowMs;
        g_looking = nowMs - g_lookedAt <= kHoldMs;
        target = g_looking ? 1.0f : kFadedOpacity;
    } else {
        g_looking = true;
        g_lookedAt = nowMs;
    }
    const double dt = g_fadeAt < 0 ? 0 : std::clamp(nowMs - g_fadeAt, 0.0, 100.0);
    g_fadeAt = nowMs;
    const float now = g_opacity.load(), step = (float)(dt / kEaseMs * (1 - kFadedOpacity));
    g_opacity = now + std::clamp(target - now, -step, step);
}

float Opacity() { return g_opacity.load(); }

void Overlay::Start(XrSession session, XrSpace space, ID3D11Device* device, uint32_t maxLayers, const Dispatch& api) {
    Stop();
    api_ = api;
    session_ = session;
    space_ = space;
    device_ = device;
    maxLayers_ = maxLayers;
    if (device_) { device_->AddRef(); device_->GetImmediateContext(&context_); }
    g_xrPresenting = session_ && space_ && device_ && context_ && api_.Complete();
}

void Overlay::Stop() {
    if (swapchain_ && api_.destroy) api_.destroy(swapchain_);
    swapchain_ = XR_NULL_HANDLE;
    images_.clear();
    if (context_) context_->Release();
    if (device_) device_->Release();
    context_ = nullptr;
    device_ = nullptr;
    session_ = XR_NULL_HANDLE;
    space_ = XR_NULL_HANDLE;
    acquired_ = ready_ = failed_ = logged_ = false;
    paintedSerial_ = 0;
    paintedWidth_ = paintedHeight_ = 0;
    paintedOpacity_ = 1;
    g_xrPresenting = false;
}

void Overlay::Disable(const char* reason) {
    if (!failed_) {
        Log("Performance overlay: OpenXR layer off for this session: %s (the scene passes through; the IVROverlay way "
            "takes over)", reason);
        diag::Set("Performance overlay", std::string("OpenXR layer unavailable: ") + reason);
    }
    failed_ = true;
    g_xrPresenting = false;
}

bool Overlay::Create() {
    if (swapchain_) return true;
    uint32_t count = 0;
    if (XR_FAILED(api_.formats(session_, 0, &count, nullptr)) || !count || count > 1024) return false;
    std::vector<int64_t> formats(count);
    if (XR_FAILED(api_.formats(session_, count, &count, formats.data()))) return false;
    int64_t format = 0;
    for (auto candidate : {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, DXGI_FORMAT_R8G8B8A8_UNORM})
        if (std::find(formats.begin(), formats.end(), (int64_t)candidate) != formats.end()) { format = candidate; break; }
    if (!format) return false;
    XrSwapchainCreateInfo ci{XR_TYPE_SWAPCHAIN_CREATE_INFO};
    ci.usageFlags = XR_SWAPCHAIN_USAGE_COLOR_ATTACHMENT_BIT | XR_SWAPCHAIN_USAGE_SAMPLED_BIT | XR_SWAPCHAIN_USAGE_TRANSFER_DST_BIT;
    ci.format = format;
    ci.sampleCount = ci.faceCount = ci.arraySize = ci.mipCount = 1;
    ci.width = kWidth;
    ci.height = kMaxHeight;
    if (XR_FAILED(api_.create(session_, &ci, &swapchain_))) return false;
    if (XR_FAILED(api_.images(swapchain_, 0, &count, nullptr)) || !count || count > 64) return false;
    images_.assign(count, {XR_TYPE_SWAPCHAIN_IMAGE_D3D11_KHR});
    if (XR_FAILED(api_.images(swapchain_, count, &count, (XrSwapchainImageBaseHeader*)images_.data()))) return false;
    for (const auto& image : images_) if (!image.texture) return false;
    Log("Performance overlay: %u x %u D3D11 OpenXR swapchain, format %lld, %u images; head locked", kWidth, kMaxHeight,
        format, count);
    diag::Set("Performance overlay", "OpenXR layer (head locked)");
    return true;
}

bool Overlay::Paint(const Picture& picture, float opacity) {
    if (!acquired_) {
        XrSwapchainImageAcquireInfo ai{XR_TYPE_SWAPCHAIN_IMAGE_ACQUIRE_INFO};
        if (XR_FAILED(api_.acquire(swapchain_, &ai, &acquiredIndex_))) { Disable("acquire image failed"); return false; }
        acquired_ = true;
    }
    // Never block the game for the overlay. A timed-out acquire remains pending and is retried next frame.
    XrSwapchainImageWaitInfo wi{XR_TYPE_SWAPCHAIN_IMAGE_WAIT_INFO};
    wi.timeout = 0;
    const XrResult waited = api_.wait(swapchain_, &wi);
    if (waited == XR_TIMEOUT_EXPIRED) return ready_;
    if (waited != XR_SUCCESS || acquiredIndex_ >= images_.size()) { Disable("wait image failed"); return false; }
    const bool ok = picture.Valid();
    if (ok) {
        // A quad layer has no opacity of its own: the gaze fade scales the picture's alpha.
        const uint32_t* data = picture.rgba.data();
        if (opacity < 0.999f) {
            faded_.resize(picture.rgba.size());
            const uint32_t k = (uint32_t)std::lround(std::clamp(opacity, 0.0f, 1.0f) * 256);
            for (size_t i = 0; i < faded_.size(); ++i) {
                const uint32_t p = picture.rgba[i];
                faded_[i] = (p & 0x00ffffffu) | ((((p >> 24) * k) >> 8) << 24);
            }
            data = faded_.data();
        }
        const D3D11_BOX box{0, 0, 0, picture.width, picture.height, 1};
        context_->UpdateSubresource(images_[acquiredIndex_].texture, 0, &box, data, picture.width * 4, 0);
        context_->Flush();  // submit the upload before handing the image back; no CPU wait for the GPU
    }
    XrSwapchainImageReleaseInfo ri{XR_TYPE_SWAPCHAIN_IMAGE_RELEASE_INFO};
    const XrResult released = api_.release(swapchain_, &ri);
    acquired_ = false;
    if (released != XR_SUCCESS || !ok) { Disable("upload/release image failed"); return false; }
    ready_ = true;
    paintedSerial_ = picture.serial;
    paintedWidth_ = picture.width;
    paintedHeight_ = picture.height;
    paintedOpacity_ = opacity;
    return true;
}

bool Overlay::Prepare(const XrFrameEndInfo* input, XrFrameEndInfo& output, XrCompositionLayerQuad& quad,
                      std::vector<const XrCompositionLayerBaseHeader*>& layers, bool shouldRender) {
    const Settings settings = Shown();
    if (!settings.enabled || !shouldRender || !Scene(input) || failed_) return false;
    if (!device_ || !context_ || !space_ || !api_.Complete()) { Disable("requires OpenXR with D3D11 and VIEW space"); return false; }
    if (input->layerCount >= maxLayers_) return false;  // never exceed the runtime's layer limit
    const auto picture = Latest();
    if (!picture) return false;  // nothing drawn since the overlay opened
    if (!Create()) { Disable("no compatible overlay swapchain"); return false; }
    const float opacity = Opacity();
    if (acquired_ || picture->serial != paintedSerial_ || std::fabs(opacity - paintedOpacity_) > 0.01f ||
        (opacity == 1 && paintedOpacity_ != 1))
        if (!Paint(*picture, opacity)) return false;
    if (!ready_ || failed_ || !paintedWidth_ || !paintedHeight_) return false;
    quad = {XR_TYPE_COMPOSITION_LAYER_QUAD};
    quad.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT | XR_COMPOSITION_LAYER_UNPREMULTIPLIED_ALPHA_BIT;
    quad.space = space_;
    quad.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
    quad.subImage.swapchain = swapchain_;
    quad.subImage.imageRect.extent = {(int32_t)paintedWidth_, (int32_t)paintedHeight_};
    const Pose pose = PoseOf(settings);
    quad.pose.orientation = {pose.quat[0], pose.quat[1], pose.quat[2], pose.quat[3]};
    quad.pose.position = {pose.pos[0], pose.pos[1], pose.pos[2]};
    quad.size.width = QuadWidthM(settings, paintedWidth_);
    quad.size.height = QuadWidthM(settings) * paintedHeight_ / kWidth;
    layers.assign(input->layers, input->layers + input->layerCount);
    layers.push_back((const XrCompositionLayerBaseHeader*)&quad);
    output = *input;  // preserve displayTime, environmentBlendMode and the entire next chain
    output.layerCount = (uint32_t)layers.size();
    output.layers = layers.data();
    if (!logged_) {
        Log("Performance overlay: first OpenXR quad submitted (scene layers %u)", input->layerCount);
        logged_ = true;
    }
    return true;
}

void Overlay::Ended(XrResult result, bool added) {
    if (added && XR_FAILED(result)) Disable("runtime rejected frame with the overlay; disabled on following frames");
}

}  // namespace qvfr::hud
