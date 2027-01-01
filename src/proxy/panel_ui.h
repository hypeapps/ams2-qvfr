// The settings panel's picture: RmlUi (MIT, third_party/rmlui-6.3) lays out the tabs, the rows of the open tab, a
// column of values right of them and the action bar, and its D3D11 renderer draws them into a texture on the game's
// device. The game's whole D3D11 state is swapped out while the panel draws
// (ID3D11DeviceContext1::SwapDeviceContextState), so the game sees no change. Fonts come from the module's resources
// (panel.rc). No dependency on the rest of the proxy except Log (common.h), so qvfr_proxy_smoke --panel tests it
// directly. One Ui at a time (RmlUi is global); render thread only.
#pragma once

#include <d3d11.h>

#include <cstdint>
#include <string>
#include <vector>

namespace qvfr::panelui {

// Head is not selectable: a heading over a group of rows, with a hairline above it.
struct Row {
    enum Kind { Head, Value, Toggle, Choice };
    Kind kind = Value;
    std::string label;
    std::string desc;                  // a short text after the label, on its line ("The sharp area you look at.")
    std::string value;                 // Value: as shown ("0.50", "0.6 s")
    std::string hint;                  // a short description under the row, in a smaller font
    std::vector<std::string> keys;     // keycaps after the hint ("Right Ctrl", "F1")
    std::string caption;               // a line under the row, right-aligned ("1811 x 1517, no upscaling")
    float fill = -1;                   // Value: 0..1, a bar left of the value (click or drag it); < 0 none
    bool on = false;                   // Toggle: switched on (a switch as in the settings app)
    bool dim = false;                  // not in effect now (e.g. outer options with the outer images off)
    bool changed = false;              // set in this session, not saved yet (a mark after the label)
    std::vector<std::string> options;  // Choice: the options, in one segmented control
    int option = -1;                   // Choice: the one chosen; -1 none of them (value shows instead)
    std::string optionsLabel;          // Choice: a small label before the options ("Preset")
    // Choice as tiles across the whole row, without the label line: each option's name, a large number with a % and
    // a bar 0..1 under it.
    bool tiles = false;
    std::vector<std::string> optionNumbers;
    std::vector<float> optionBars;
};

// A row of the column right of the rows: a label and its value ("Frame rate", "90 fps").
struct Stat {
    std::string value, label;
    bool operator==(const Stat& o) const { return value == o.value && label == o.label; }
};

// The left eye's quad views to scale, in the column right of the rows under its values (as the settings app's
// preview): the focus area (fractions of the view, x right, y down), its fully sharp centre (inset per side as a
// fraction of the focus area, >= 0.5 none), the pixel densities and the pixels rendered against a full render at the
// grid size. With a view crop all of it is of the whole eye, black where the game does not render.
struct Preview {
    bool show = false;
    std::string head;
    float aspect = 1;  // the view's height / width
    float areaX = 0, areaY = 0, areaW = 0, areaH = 0;  // the focus area
    float cropL = 0, cropT = 0, cropR = 0, cropB = 0;  // the view crop's shares
    float sharp = 0.5f;
    float outerDensity = 1, focusDensity = 1;  // pixels per grid pixel and axis
    std::string outerSize, focusSize;          // as the labels show them ("1224 x 1224 px")
    uint32_t gridW = 0, gridH = 0, outerW = 0, outerH = 0, focusW = 0, focusH = 0;  // rendered sizes
};

// Where the performance overlay sits in the view, at the top of the column right of the rows (as the settings app's): the
// view kMaxHorizontalDeg and kMaxVerticalDeg (fps_hud_data.h) to each side of straight ahead, with a ring every 15
// degrees, and the overlay as a box in it (degrees; its centre right and up from straight ahead).
struct Place {
    std::string head;  // empty: no preview
    float right = 0, up = 0, width = 0, height = 0;
};

// The whole picture. zone: where the keys are (the tab bar, the rows, the action bar).
struct View {
    enum Zone { Tabs, Rows, Actions };
    std::string title;
    std::vector<std::string> tabs;
    int tab = 0;
    std::vector<Row> rows;
    int selected = -1;  // index into rows, -1 none
    Zone zone = Rows;
    std::vector<std::string> actions;  // the action bar's buttons
    std::vector<bool> actionDim;
    int action = 0;  // the chosen button; actions.size() = Close, at the right end of the key line (HitTest: Action)
    std::string status;  // left in the action bar
    Place place;
    std::string sideHead;
    std::string bigValue, bigLabel;  // one large figure under the heading ("3.95", "ms DLSS5 on the GPU")
    std::vector<Stat> stats;         // label and value rows
    std::vector<std::string> keys;   // a hotkey drawn as keys ("Right Ctrl", "F3"), under the rows
    std::string detailsHead;
    std::vector<Stat> details;  // label and value rows under their own heading
    std::string sideNote;
    Preview preview;
    bool cursor = false;  // the mouse pointer at cursorX, cursorY (px of the texture)
    float cursorX = 0, cursorY = 0;
};

// What is under a point of the picture as last drawn.
struct Hit {
    enum Kind { None, Tab, Row, Option, Bar, Action, Scroll, Title };  // Title: the top bar, which moves the panel
    Kind kind = None;
    int index = -1;     // the tab, row or action
    int option = -1;    // Option: the option of row `index`
    float fraction = 0; // Bar: 0..1 along the bar of row `index`
};

class Ui {
public:
    Ui() = default;
    Ui(const Ui&) = delete;
    Ui& operator=(const Ui&) = delete;
    ~Ui() { Release(); }

    // RmlUi, the fonts, the document and a w x h RGBA8 texture on `dev`. False: why().
    bool Init(ID3D11Device* dev, unsigned w, unsigned h);
    // The picture; redraws at the next Render when something changed.
    void Set(const View& v);
    // Draws into the texture when something changed (or `force`), on `c` (the device's immediate context). True: drawn.
    bool Render(ID3D11DeviceContext* c, bool force = false);
    // What is at (x, y) px of the texture in the layout of the last Render.
    Hit HitTest(float x, float y);
    // Along the bar of `row` as HitTest found it last (dragging past its ends): 0..1, or < 0 when it has not.
    float BarFraction(int row, float x) const;
    // The rows scroll when they are taller than their part of the picture. Reveal: the row into view at the next Render
    // (with the heading above it; the first row goes to the top, the last to the end). ScrollBy: px, + down. DragScroll:
    // the scroll bar follows y (px of the texture); start: grabbed there (Hit::Scroll).
    void Reveal(int row);
    void ScrollBy(float px);
    void DragScroll(float y, bool start);
    float ScrollTop() const;
    float ScrollMax() const;  // 0: everything is in view
    // The picture's height in px as last drawn: from the top down to the end of the key line (the texture below it is
    // empty). The texture's height before the first Render.
    unsigned ContentHeight() const;
    ID3D11Texture2D* Texture() const { return tex_; }
    unsigned Width() const { return w_; }
    unsigned Height() const { return h_; }
    void Release();

    bool ready() const { return ready_; }
    const std::string& why() const { return why_; }

private:
    struct Impl;
    Impl* impl_ = nullptr;
    ID3D11Texture2D* tex_ = nullptr;
    unsigned w_ = 0, h_ = 0;
    bool ready_ = false;
    bool dirty_ = true;
    std::string why_;
};

}  // namespace qvfr::panelui
