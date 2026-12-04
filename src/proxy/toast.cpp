// The toast's picture (GDI into a private memory bitmap) and its message.
#include "toast.h"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <mutex>

namespace qvfr::toast {

namespace {

constexpr int kPad = 22, kGap = 6, kRadius = 18, kMinWidth = 360;
constexpr int kTitlePx = 28, kTextPx = 38;
constexpr float kCardAlpha = 0.88f;
constexpr uint8_t kCard[3] = {22, 22, 26}, kTitle[3] = {255, 196, 64}, kText[3] = {245, 245, 245};

std::mutex g_m;
std::shared_ptr<const Message> g_latest;
uint64_t g_serial = 0;

// Coverage of a pixel centre by the card's rounded rectangle (0..1, about one pixel of antialiasing).
float CardCover(int x, int y, int w, int h) {
    const float px = x + 0.5f, py = y + 0.5f;
    const float cx = std::clamp(px, (float)kRadius, (float)(w - kRadius));
    const float cy = std::clamp(py, (float)kRadius, (float)(h - kRadius));
    const float d = std::hypot(px - cx, py - cy);
    return std::clamp(kRadius - d + 0.5f, 0.0f, 1.0f);
}

}  // namespace

std::vector<uint32_t> Render(const std::wstring& title, const std::wstring& text, uint32_t& width, uint32_t& height) {
    width = height = 0;
    std::vector<uint32_t> out;
    HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return out;
    BITMAPINFO bi{};
    bi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bi.bmiHeader.biWidth = kMaxWidth;
    bi.bmiHeader.biHeight = -(LONG)kMaxHeight;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    uint32_t* pixels = nullptr;
    HBITMAP bitmap = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&pixels, nullptr, 0);
    auto font = [](int px, int weight) {
        return CreateFontW(-px, 0, 0, 0, weight, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_TT_PRECIS,
                           CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, L"Segoe UI");
    };
    HFONT titleFont = font(kTitlePx, FW_BOLD), textFont = font(kTextPx, FW_SEMIBOLD);
    if (bitmap && pixels && titleFont && textFont) {
        HGDIOBJ previous = SelectObject(dc, bitmap);
        SetBkMode(dc, TRANSPARENT);
        SetTextColor(dc, RGB(255, 255, 255));
        std::fill(pixels, pixels + (size_t)kMaxWidth * kMaxHeight, 0u);
        // Sizes: the text wraps within the widest card; the card is as wide as its longest line.
        const int inner = (int)kMaxWidth - 2 * kPad;
        SelectObject(dc, titleFont);
        RECT tr{0, 0, inner, 0};
        DrawTextW(dc, title.c_str(), -1, &tr, DT_CALCRECT | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(dc, textFont);
        RECT xr{0, 0, inner, 0};
        DrawTextW(dc, text.c_str(), -1, &xr, DT_CALCRECT | DT_WORDBREAK | DT_CENTER | DT_NOPREFIX);
        const int titleH = title.empty() ? 0 : tr.bottom, textH = text.empty() ? 0 : xr.bottom;
        const int w = std::clamp((int)(std::max)(tr.right, xr.right) + 2 * kPad, kMinWidth, (int)kMaxWidth);
        const int h = (std::min)(kPad + titleH + (titleH && textH ? kGap : 0) + textH + kPad, (int)kMaxHeight);
        const int textTop = kPad + titleH + (titleH && textH ? kGap : 0);
        // White on black: the coverage, coloured per line below.
        if (titleH) {
            SelectObject(dc, titleFont);
            RECT r{0, kPad, w, kPad + titleH};
            DrawTextW(dc, title.c_str(), -1, &r, DT_CENTER | DT_SINGLELINE | DT_NOPREFIX);
        }
        if (textH) {
            SelectObject(dc, textFont);
            RECT r{kPad, textTop, w - kPad, h - kPad};
            DrawTextW(dc, text.c_str(), -1, &r, DT_CENTER | DT_WORDBREAK | DT_NOPREFIX);
        }
        GdiFlush();
        out.resize((size_t)w * h);
        for (int y = 0; y < h; ++y) {
            const uint8_t* fg = y < textTop ? kTitle : kText;
            for (int x = 0; x < w; ++x) {
                const uint32_t p = pixels[(size_t)y * kMaxWidth + x];
                const float cov = (float)(std::max)({p & 0xff, (p >> 8) & 0xff, (p >> 16) & 0xff}) / 255.0f;
                const float card = CardCover(x, y, w, h);
                const float a = card * (kCardAlpha + (1 - kCardAlpha) * cov);
                uint32_t rgb[3];
                for (int k = 0; k < 3; ++k) rgb[k] = (uint32_t)std::lround(kCard[k] + (fg[k] - kCard[k]) * cov);
                out[(size_t)y * w + x] =
                    ((uint32_t)std::lround(a * 255) << 24) | (rgb[2] << 16) | (rgb[1] << 8) | rgb[0];
            }
        }
        width = (uint32_t)w;
        height = (uint32_t)h;
        SelectObject(dc, previous);
    }
    for (HGDIOBJ o : {(HGDIOBJ)bitmap, (HGDIOBJ)titleFont, (HGDIOBJ)textFont})
        if (o) DeleteObject(o);
    DeleteDC(dc);
    return out;
}

void Show(const std::wstring& title, const std::wstring& text) {
    auto m = std::make_shared<Message>();
    m->title = title;
    m->text = text;
    std::lock_guard lock(g_m);
    m->serial = ++g_serial;
    g_latest = std::move(m);
}

std::shared_ptr<const Message> Latest() {
    std::lock_guard lock(g_m);
    return g_latest;
}

}  // namespace qvfr::toast
