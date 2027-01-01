// The settings panel's picture: see panel_ui.h.
#include "panel_ui.h"

#include <windows.h>

#include <d3d11_1.h>

#include <RmlUi/Core.h>

#include <algorithm>
#include <cmath>
#include <cstdio>

#include "RmlUi_Renderer_DX11.h"
#include "common.h"
#include "fps_hud_data.h"

namespace qvfr::panelui {

namespace {

template <class T>
void Rel(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

// The views the document binds; each compares, so only what changed is dirtied. The arrays keep a fixed length
// (unused entries "gone", not shown): RmlUi reads past a shorter array while it takes the elements of a longer one away.
constexpr size_t kRowSlots = 28, kOptionSlots = 5, kTabSlots = 6, kStatSlots = 6, kKeySlots = 3;

struct OptView {
    Rml::String name, num, bar = "0%";  // num and bar: a tile's
    bool on = false, gone = true;
    bool operator==(const OptView& o) const {
        return name == o.name && num == o.num && bar == o.bar && on == o.on && gone == o.gone;
    }
};

struct RowView {
    Rml::String label, desc, value, hint, caption, optLabel, fill = "0%";
    bool head = false, line = false, sel = false, on = false, toggle = false, choice = false,
         tiles = false, dim = false, hasFill = false, hasDesc = false, hasCaption = false, hasOptLabel = false,
         showHint = false, showValue = false, changed = false, gone = true;
    std::vector<OptView> options = std::vector<OptView>(kOptionSlots);
    std::vector<OptView> keys = std::vector<OptView>(kKeySlots);  // keycaps after the hint
    bool operator==(const RowView& o) const {
        return label == o.label && desc == o.desc && value == o.value && hint == o.hint && caption == o.caption &&
               optLabel == o.optLabel && fill == o.fill && head == o.head && line == o.line &&
               sel == o.sel && on == o.on && toggle == o.toggle && choice == o.choice && tiles == o.tiles &&
               dim == o.dim && hasFill == o.hasFill && hasDesc == o.hasDesc && hasCaption == o.hasCaption &&
               hasOptLabel == o.hasOptLabel && showHint == o.showHint && showValue == o.showValue &&
               changed == o.changed && gone == o.gone && options == o.options && keys == o.keys;
    }
};

struct TabView {
    Rml::String name;
    bool on = false, key = false, gone = true;
    bool operator==(const TabView& o) const { return name == o.name && on == o.on && key == o.key && gone == o.gone; }
};

// The quad views preview as the document binds it: sizes and places as RCSS lengths, the grids as decorators.
struct PreviewView {
    bool show = false, sharp = false;
    Rml::String head, cw = "0px", ch = "0px", fl = "0%", ft = "0%", fw = "0%", fh = "0%", si = "0%", ss = "0%",
                cl = "0%", ct = "0%", cr = "0%", cb = "0%", outerLines = "none", focusLines = "none", outerDensity, outerSize, focusDensity,
                focusSize, mpx, share, barOuter = "0%", barFocus = "0%", outerMpx, focusMpx, fullMpx;
    bool operator==(const PreviewView& o) const {
        return show == o.show && sharp == o.sharp && head == o.head && cw == o.cw && ch == o.ch &&
               fl == o.fl && ft == o.ft && fw == o.fw && fh == o.fh && si == o.si && ss == o.ss &&
               cl == o.cl && ct == o.ct && cr == o.cr && cb == o.cb &&
               outerLines == o.outerLines && focusLines == o.focusLines &&
               outerDensity == o.outerDensity && outerSize == o.outerSize && focusDensity == o.focusDensity &&
               focusSize == o.focusSize && mpx == o.mpx && share == o.share && barOuter == o.barOuter &&
               barFocus == o.barFocus && outerMpx == o.outerMpx && focusMpx == o.focusMpx && fullMpx == o.fullMpx;
    }
};

// The overlay's box in the view as the document binds it.
struct PlaceView {
    bool show = false;
    Rml::String head, left = "0%", top = "0%", width = "0%", height = "0%";
    bool operator==(const PlaceView& o) const {
        return show == o.show && head == o.head && left == o.left && top == o.top && width == o.width && height == o.height;
    }
};

struct ActView {
    Rml::String name;
    bool sel = false, dim = false;
    bool operator==(const ActView& o) const { return name == o.name && sel == o.sel && dim == o.dim; }
};

struct StatView {
    Rml::String value, label;
    bool gone = true;
    bool operator==(const StatView& o) const { return value == o.value && label == o.label && gone == o.gone; }
};

class System final : public Rml::SystemInterface {
public:
    double GetElapsedTime() override {
        LARGE_INTEGER f, t;
        QueryPerformanceFrequency(&f);
        QueryPerformanceCounter(&t);
        return (double)t.QuadPart / (double)f.QuadPart;
    }
    bool LogMessage(Rml::Log::Type type, const Rml::String& message) override {
        if (type <= Rml::Log::LT_WARNING) Log("Panel: RmlUi: %s", message.c_str());
        return true;
    }
};

HMODULE Self() {
    HMODULE h = nullptr;
    GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                       reinterpret_cast<LPCWSTR>(&Self), &h);
    return h;
}

// The look of the settings GUI (src/config/ui/style.rcss): dark graphite, one red accent, Barlow Condensed for the
// headings and values, Inter for the text. Sizes in px of the panel texture. The attributes qt, qr, qo, qbar and qa
// mark what HitTest finds: a tab, a row, an option of a row, a row's bar and an action.
const char kRml[] = R"RML(<rml>
<head>
<title>QVFR settings</title>
<style>
div, body { display: block; }
body {
    width: 100%;
    height: 100%;
    background-color: #0d0c0e;
    color: #e8e9ed;
    font-family: "Inter";
    font-weight: 400;
    font-size: 26px;
}
/* Three text roles (primary #e8e9ed, secondary #a3a7b0, muted #6f7380), hairlines #ffffff14 and one accent, red, for
   state only: on, chosen, selected and changed. Headings are plain sentence-case text. */
#top {
    display: flex;
    flex-direction: row;
    align-items: center;
    height: 84px;
    padding: 0 32px;
    background-color: #151418;
}
#top:hover { background-color: #222126; }
.grab { margin-left: auto; font-size: 22px; color: #6f7380; }
#top:hover .grab { color: #e8e9ed; }
.mark { width: 22px; height: 22px; border: 3px #ececf0; margin-right: 18px; }
.mark-in { width: 10px; height: 10px; margin: 2px 0 0 10px; background-color: #e2231a; }
/* The name and the title on one line of text: they share its baseline. */
.brand { font-family: "Barlow Condensed"; font-weight: 600; font-size: 40px; letter-spacing: 1px; }
.title { margin-left: 24px; font-family: "Inter"; font-weight: 400; font-size: 28px; letter-spacing: 0; color: #a3a7b0; }
#tabs {
    display: flex;
    flex-direction: row;
    padding: 0 0 0 8px;
    background-color: #121115;
    border-bottom: 2px #ffffff14;
}
.tab { padding: 20px 24px 16px 24px; font-size: 28px; color: #a3a7b0; border-bottom: 4px #00000000; }
.tab:hover { color: #e8e9ed; }
.tab.on { color: #ffffff; border-bottom: 4px #e2231a; }
.tab.key { background-color: #ffffff14; }
#main { display: flex; flex-direction: row; }
/* The rows scroll past this height (Ui::Reveal, ScrollBy), so every tab fits the texture; 958px and the paddings are
   about the height of the Rendering tab's right column. */
#rowbox { position: relative; width: 1000px; }
#rows { width: 1000px; max-height: 958px; padding: 8px 0 24px 0; overflow: hidden; }
#sbar { display: none; position: absolute; left: 976px; top: 8px; width: 24px; }
#strack { position: absolute; left: 10px; top: 0; width: 8px; height: 100%; border-radius: 4px; background-color: #ffffff14; }
#sthumb { position: absolute; left: 10px; width: 8px; border-radius: 4px; background-color: #8a8e9a; }
#sbar:hover #sthumb { background-color: #e8e9ed; }
/* A tab without the right column: the rows over the whole width. */
#main.wide #rowbox, #main.wide #rows { width: 1500px; }
#main.wide #sbar { left: 1476px; }
#side {
    flex: 1;
    padding: 24px 32px;
    background-color: #111014;
    border-left: 2px #ffffff14;
}
.shead { margin-bottom: 4px; font-size: 22px; color: #a3a7b0; }
.dhead { margin-top: 36px; }
/* The column's values: label and value rows, one large figure, a hotkey as keys. */
.kv { display: flex; flex-direction: row; padding: 12px 0; border-bottom: 2px #ffffff14; font-size: 24px; }
.kl { flex: 1; color: #a3a7b0; }
.bigfig { margin: 4px 0 12px 0; }
.bignum { font-family: "Barlow Condensed"; font-weight: 600; font-size: 60px; color: #ffffff; }
.biglab { margin-left: 12px; font-size: 22px; color: #a3a7b0; }
.hkeys { display: flex; flex-direction: row; margin-top: 16px; }
.hk { display: flex; flex-direction: row; align-items: center; }
.hkey {
    padding: 8px 20px;
    border-width: 2px 2px 6px 2px;
    border-color: #ffffff2e;
    border-radius: 10px;
    background-color: #1c1b20;
    font-family: "Barlow Condensed";
    font-weight: 600;
    font-size: 34px;
}
.hplus { margin: 0 14px; font-family: "Barlow Condensed"; font-weight: 600; font-size: 34px; color: #6f7380; }
.snote { margin-top: 16px; font-size: 22px; color: #a3a7b0; }
.row { padding: 8px 32px 8px 28px; border-left: 4px #00000000; }
.row.head { padding: 20px 32px 8px 28px; margin-top: 8px; border-top: 2px #ffffff14; font-size: 22px; color: #a3a7b0; }
.row.head.first { padding-top: 8px; margin-top: 0; border-top: 0 #00000000; }
.row.sel { background-color: #ffffff0f; border-left: 4px #e2231a; }
.row.dim { color: #6f7380; }
.line { display: flex; flex-direction: row; align-items: center; }
.label { flex: 1; }
.desc { margin-left: 16px; font-size: 20px; color: #a3a7b0; }
.row.dim .desc { color: #6f7380; }
.olabel { font-size: 20px; color: #a3a7b0; }
.cdot { display: inline-block; width: 12px; height: 12px; margin-left: 12px; border-radius: 6px; background-color: #e2231a; }
.value {
    min-width: 148px;
    text-align: right;
    font-family: "Barlow Condensed";
    font-weight: 600;
    font-size: 32px;
    color: #ffffff;
}
.row.dim .value { color: #6f7380; }
/* Switch as in the settings app: a framed track with a square knob, left and grey when off, right and red when on. */
.switch {
    position: relative;
    width: 76px;
    height: 40px;
    margin-left: 16px;
    border: 2px #ffffff24;
    border-radius: 6px;
    background-color: #141414;
}
.knob {
    position: absolute;
    top: 4px;
    left: 4px;
    width: 34px;
    height: 32px;
    border-radius: 4px;
    background-color: #4c505b;
}
.row:hover .knob { background-color: #9da1ad; }
.switch.on .knob, .row:hover .switch.on .knob { left: 38px; background-color: #e2231a; }
.row.dim .switch.on .knob { background-color: #4a2523; }
/* Options in one segmented control, the chosen part filled (the settings app's .seg). */
.opts { display: flex; flex-direction: row; margin-left: 16px; padding: 4px; border: 2px #ffffff24; border-radius: 8px; background-color: #141414; }
.opt {
    padding: 1px 16px 5px 16px;
    border-radius: 4px;
    color: #a3a7b0;
    font-family: "Barlow Condensed";
    font-weight: 600;
    font-size: 26px;
}
.opt:hover { color: #ffffff; }
.opt.on { background-color: #e2231a; color: #ffffff; }
.row.dim .opt.on { background-color: #4a2523; color: #a3a7b0; }
/* Tiles across the row (the settings app's DLSS modes): name, value and the share of pixels as a bar. */
.tiles { display: flex; flex-direction: row; margin: 4px -4px 0 -4px; }
.tile {
    flex: 1 1 0;
    margin: 0 4px;
    padding: 8px 12px 12px 12px;
    border: 2px #ffffff24;
    border-radius: 8px;
    background-color: #141414;
}
.tile:hover { border-color: #ffffff4d; }
.tname { font-family: "Barlow Condensed"; font-weight: 600; font-size: 24px; white-space: nowrap; color: #a3a7b0; }
.tnum { font-family: "Barlow Condensed"; font-weight: 600; font-size: 36px; color: #ffffff; }
.tunit { font-family: "Barlow Condensed"; font-weight: 600; font-size: 22px; color: #a3a7b0; margin-left: 4px; }
.tbar { height: 4px; margin-top: 8px; background-color: #333333; }
.tfill { height: 4px; background-color: #8a8e9a; }
.tile.on { background-color: #e2231a; border-color: #e2231a; }
.tile.on .tname, .tile.on .tunit { color: #ffe3e0; }
.tile.on .tbar { background-color: #a51710; }
.tile.on .tfill { background-color: #ffffff; }
.row.dim .tile.on { background-color: #4a2523; border-color: #4a2523; }
.row.dim .tnum { color: #a3a7b0; }
.caption { margin-top: 8px; text-align: right; font-size: 20px; color: #a3a7b0; }
.row.dim .caption { color: #6f7380; }
.barhit { width: 208px; padding: 16px 0; margin-right: 20px; }
.bar { height: 8px; background-color: #ffffff1a; }
.fill { height: 8px; background-color: #e2231a; }
.row.dim .fill { background-color: #6f7380; }
.hint { margin: 8px 132px 8px 0; font-size: 20px; color: #a3a7b0; }  /* wraps clear of the controls */
/* A key as a keycap, in a hint and in the key line. */
.kc { margin-left: 8px; padding: 0 10px; border: 2px #ffffff2e; border-radius: 6px; font-size: 20px; color: #e8e9ed; }
/* The action bar and the keys right under the rows and the column: the overlay shows the picture down to them. */
#acts {
    height: 56px;
    padding: 12px 32px;
    display: flex;
    flex-direction: row;
    align-items: center;
    background-color: #151418;
    border-top: 2px #ffffff14;
}
.status { flex: 1; font-size: 22px; color: #a3a7b0; }
.act {
    margin-left: 16px;
    padding: 6px 24px;
    border-radius: 8px;
    border: 3px #00000000;
    background-color: #2a2a30;
    color: #e8e9ed;
    font-family: "Barlow Condensed";
    font-weight: 600;
    font-size: 28px;
}
.act:hover { background-color: #3a3a42; }
.act.dim { color: #6f7380; }
.act.sel { border: 3px #e2231a; }
#foot {
    display: flex;
    flex-direction: row;
    align-items: center;
    height: 56px;
    padding: 12px 32px;  /* as the action bar: Close is as large as Save and Restore */
    background-color: #151418;
    border-top: 2px #ffffff14;
    font-size: 20px;
    color: #a3a7b0;
}
.help { flex: 1; }
.help .kc { margin: 0 4px 0 0; }
.hl { margin: 0 28px 0 4px; }
.gone { display: none; }
/* The view around straight ahead, 80 x 66 degrees at 5.25 px per degree, and the performance overlay's place in it. */
#place { margin-bottom: 32px; }
.view {
    position: relative;
    width: 420px;
    height: 346px;
    margin-top: 12px;
    overflow: hidden;
    border: 2px #ffffff24;
    border-radius: 8px;
    background-color: #0b0b0c;
}
.ring { position: absolute; left: 50%; top: 50%; border: 2px #ffffff1f; background-color: #ffffff08; }
.ring.r15 { width: 154px; height: 154px; margin: -79px 0 0 -79px; border-radius: 79px; }
.ring.r30 { width: 311px; height: 311px; margin: -157px 0 0 -157px; border-radius: 157px; }
.axis { position: absolute; background-color: #ffffff1a; }
.axis.v { left: 50%; top: 0; width: 2px; height: 100%; margin-left: -1px; }
.axis.h { left: 0; top: 50%; width: 100%; height: 2px; margin-top: -1px; }
.deg { position: absolute; left: 50%; top: 50%; margin-top: 4px; font-size: 17px; color: #a3a7b0; }
.deg.d15 { margin-left: 84px; }
.deg.d30 { margin-left: 162px; }
.view .gaze { border-color: #8f8f90; }
.view .gaze-dot { background-color: #8f8f90; }
.ov { position: absolute; background-color: #e2231acc; border-radius: 4px; }
#pv { margin-top: 40px; }
#pvbody { padding-top: 30px; }  /* room for the focus label above a focus area at the top */
/* The left eye's field of view to scale, as in the settings app; grid lines (decorators) show the pixel density. */
.canvas { position: relative; flex-shrink: 0; background-color: #353535; border: 2px #5a5a5a; }
.clabel, .flabel {
    position: absolute;
    font-family: "Barlow Condensed";
    font-weight: 700;
    font-size: 20px;
    letter-spacing: 1px;
    white-space: nowrap;
}
.clabel { left: 10px; top: 6px; color: #d6d6d6; }
.flabel { left: -3px; top: -28px; color: #ff8a7a; }
.lpx { margin-left: 10px; font-weight: 600; color: #ffffffb0; }
.flabel .lpx { color: #ffb3a8; }
.crop { position: absolute; background-color: #0a0a0a; }
.fov-focus { position: absolute; background-color: #3e100c; border: 3px #ff5a4a; }
.fov-sharp { position: absolute; background-color: #c8352a; border: 2px #ffd6cf; }
.gaze {
    position: absolute;
    left: 50%;
    top: 50%;
    width: 22px;
    height: 22px;
    margin: -14px 0 0 -14px;
    border: 3px #ffffff;
    border-radius: 14px;
}
.gaze-dot { width: 6px; height: 6px; margin: 8px 0 0 8px; border-radius: 3px; background-color: #ffffff; }
.legend { padding-top: 22px; }
.big { font-family: "Barlow Condensed"; font-weight: 700; font-size: 52px; color: #ffffff; }
.bigunit { font-family: "Barlow Condensed"; font-weight: 600; font-size: 24px; color: #a3a7b0; margin-left: 8px; }
.bigsub { font-size: 20px; color: #c4c7ce; margin-top: 2px; }
.pbar { display: flex; flex-direction: row; height: 18px; margin-top: 18px; background-color: #161616; border: 2px #5a5a5a; }
.pbar-outer { height: 18px; background-color: #5a5a5a; }
.pbar-focus { height: 18px; background-color: #d9362a; }
.bkey { display: flex; flex-direction: row; align-items: center; margin-top: 12px; font-size: 19px; color: #c4c7ce; }
.sw { width: 16px; height: 16px; margin: 0 8px 0 0; border: 2px #5a5a5a; background-color: #353535; }
.sw.outer { background-color: #5a5a5a; }
.sw.focus { background-color: #d9362a; border-color: #d9362a; }
.sw.full { background-color: #161616; }
#cursor {
    position: absolute;
    width: 20px;
    height: 20px;
    margin: -15px 0 0 -15px;
    border: 5px #ffffff;
    border-radius: 15px;
    background-color: #e2231a;
    pointer-events: none;
}
</style>
</head>
<body data-model="panel">
<div id="top" qd="1">
<div class="mark"><div class="mark-in"></div></div><div class="brand">AMS2 QVFR<span class="title">{{title}}</span></div><div class="grab">Drag here to move</div>
</div>
<div id="tabs">
<div data-for="t, i : tabs" class="tab" data-class-on="t.on" data-class-key="t.key" data-class-gone="t.gone"
     data-attr-qt="i">{{t.name}}</div>
</div>
<div id="main" data-class-wide="!hasSide">
<div id="rowbox">
<div id="rows">
<div data-for="r, i : rows" class="row" data-class-first="i == 0" data-class-head="r.head" data-class-sel="r.sel" data-class-dim="r.dim"
     data-class-gone="r.gone" data-attr-qr="i">
<div class="line" data-if="r.line">
<div class="label">{{r.label}}<span class="desc" data-if="r.hasDesc">{{r.desc}}</span><span class="cdot" data-if="r.changed"></span></div>
<div class="barhit" data-if="r.hasFill" data-attr-qbar="i"><div class="bar"><div class="fill" data-style-width="r.fill"></div></div></div>
<div class="value" data-if="r.showValue">{{r.value}}</div>
<div class="switch" data-if="r.toggle" data-class-on="r.on"><div class="knob"></div></div>
<div class="olabel" data-if="r.hasOptLabel">{{r.optLabel}}</div>
<div class="opts" data-if="r.choice"><div data-for="o, k : r.options" class="opt" data-class-on="o.on"
     data-class-gone="o.gone" data-attr-qo="k">{{o.name}}</div></div>
</div>
<div data-if="r.head">{{r.label}}</div>
<div class="tiles" data-if="r.tiles"><div data-for="o, k : r.options" class="tile" data-class-on="o.on"
     data-class-gone="o.gone" data-attr-qo="k"><div class="tname">{{o.name}}</div><div><span class="tnum">{{o.num}}</span><span
     class="tunit">%</span></div><div class="tbar"><div class="tfill" data-style-width="o.bar"></div></div></div></div>
<div class="caption" data-if="r.hasCaption">{{r.caption}}</div>
<div class="hint" data-if="r.showHint">{{r.hint}}<span data-for="k : r.keys" class="kc" data-class-gone="k.gone">{{k.name}}</span></div>
</div>
</div>
<div id="sbar" qs="1"><div id="strack"></div><div id="sthumb"></div></div>
</div>
<div id="side" data-if="hasSide">
<div id="place" data-if="place.show">
<div class="shead">{{place.head}}</div>
<div class="view"><div class="ring r30"></div><div class="ring r15"></div><div class="axis v"></div><div class="axis h"></div>
<div class="deg d15">15)RML" "\xC2\xB0" R"RML(</div><div class="deg d30">30)RML" "\xC2\xB0" R"RML(</div>
<div class="gaze"><div class="gaze-dot"></div></div>
<div class="ov" data-style-left="place.left" data-style-top="place.top" data-style-width="place.width"
     data-style-height="place.height"></div></div>
</div>
<div class="shead">{{sideHead}}</div>
<div class="bigfig" data-if="hasBig"><span class="bignum">{{bigValue}}</span><span class="biglab">{{bigLabel}}</span></div>
<div class="kv" data-for="s : stats" data-class-gone="s.gone"><div class="kl">{{s.label}}</div><div>{{s.value}}</div></div>
<div class="hkeys" data-if="hasKeys"><div data-for="k, j : sideKeys" class="hk" data-class-gone="k.gone"><div class="hplus"
     data-if="j > 0">+</div><div class="hkey">{{k.name}}</div></div></div>
<div class="shead dhead" data-if="hasDetails">{{detailsHead}}</div>
<div class="kv" data-for="d : details" data-class-gone="d.gone"><div class="kl">{{d.label}}</div><div>{{d.value}}</div></div>
<div class="snote" data-if="hasNote">{{sideNote}}</div>
<div id="pv" data-if="pv.show">
<div class="shead">{{pv.head}}</div>
<div id="pvbody">
<div class="canvas" data-style-width="pv.cw" data-style-height="pv.ch" data-style-decorator="pv.outerLines">
<div class="crop" style="left: 0; top: 0; width: 100%;" data-style-height="pv.ct"></div>
<div class="crop" style="left: 0; bottom: 0; width: 100%;" data-style-height="pv.cb"></div>
<div class="crop" style="left: 0; top: 0; height: 100%;" data-style-width="pv.cl"></div>
<div class="crop" style="right: 0; top: 0; height: 100%;" data-style-width="pv.cr"></div>
<div class="clabel">OUTER {{pv.outerDensity}}<span class="lpx">{{pv.outerSize}}</span></div>
<div class="fov-focus" data-style-left="pv.fl" data-style-top="pv.ft" data-style-width="pv.fw" data-style-height="pv.fh"
     data-style-decorator="pv.focusLines">
<div class="flabel">FOCUS {{pv.focusDensity}}<span class="lpx">{{pv.focusSize}}</span></div>
<div class="fov-sharp" data-if="pv.sharp" data-style-left="pv.si" data-style-top="pv.si" data-style-width="pv.ss"
     data-style-height="pv.ss" data-style-decorator="pv.focusLines"></div>
</div>
<div class="gaze"><div class="gaze-dot"></div></div>
</div>
<div class="legend">
<div><span class="big">{{pv.mpx}}</span><span class="bigunit">Mpx rendered per eye</span></div>
<div class="bigsub">{{pv.share}}</div>
<div class="pbar"><div class="pbar-outer" data-style-width="pv.barOuter"></div><div class="pbar-focus" data-style-width="pv.barFocus"></div></div>
<div class="bkey"><div class="sw outer"></div><div>Outer {{pv.outerMpx}} Mpx</div></div>
<div class="bkey"><div class="sw focus"></div><div>Focus {{pv.focusMpx}} Mpx</div></div>
<div class="bkey"><div class="sw full"></div><div>Full render {{pv.fullMpx}} Mpx</div></div>
</div>
</div>
</div>
</div>
</div>
<div id="acts">
<div class="status">{{status}}</div>
<div data-for="a, i : actions" class="act" data-class-sel="a.sel" data-class-dim="a.dim" data-attr-qa="i">{{a.name}}</div>
</div>
<div id="foot"><div class="help"><span class="kc">)RML" "\xE2\x86\x91" R"RML(</span><span class="kc">)RML" "\xE2\x86\x93" R"RML(</span><span
     class="hl">Choose</span><span class="kc">)RML" "\xE2\x86\x90" R"RML(</span><span class="kc">)RML" "\xE2\x86\x92" R"RML(</span><span
     class="hl">Change</span><span class="kc">Enter</span><span
     class="hl">Switch</span><span class="kc">Esc</span><span class="hl">Close</span><span>Mouse: point and click</span></div><div class="act"
     data-class-sel="closeSel" data-attr-qa="2">Close</div></div>
<div id="cursor" data-if="cursor" data-style-left="curX" data-style-top="curY"></div>
</body>
</rml>)RML";

template <class T>
bool Assign(T& dst, T&& src) {
    if (dst == src) return false;
    dst = std::move(src);
    return true;
}

Rml::String Pct(float f) {
    char b[24];
    snprintf(b, sizeof(b), "%.2f%%", (double)f * 100.0);
    return b;
}

Rml::String Px(float v) {
    char b[24];
    snprintf(b, sizeof(b), "%.0fpx", (double)v);
    return b;
}

// Grid lines every `step` px: the denser, the sharper (as in the settings app).
Rml::String Lines(float step, const char* color) {
    char b[320];
    snprintf(b, sizeof(b),
             "repeating-linear-gradient(90deg, %s 0px, %s 1px, #00000000 1px, #00000000 %.1fpx), "
             "repeating-linear-gradient(180deg, %s 0px, %s 1px, #00000000 1px, #00000000 %.1fpx)",
             color, color, (double)step, color, color, (double)step);
    return b;
}

PlaceView MakePlace(const Place& p) {
    PlaceView x;
    x.show = !p.head.empty();
    if (!x.show) return x;
    constexpr float kW = 2 * hud::kMaxHorizontalDeg, kH = 2 * hud::kMaxVerticalDeg;
    x.head = p.head;
    x.left = Pct(0.5f + (p.right - p.width / 2) / kW);
    x.top = Pct(0.5f - (p.up + p.height / 2) / kH);
    x.width = Pct(p.width / kW);
    x.height = Pct(p.height / kH);
    return x;
}

PreviewView MakePreview(const Preview& p) {
    PreviewView x;
    x.show = p.show;
    if (!p.show) return x;
    constexpr float kBox = 420;  // the canvas fits a square of this size (the column's width)
    const float aspect = p.aspect > 0 ? p.aspect : 1;
    const float cw = aspect <= 1 ? kBox : kBox / aspect, ch = cw * aspect;
    x.head = p.head;
    x.cw = Px(cw);
    x.ch = Px(ch);
    x.fl = Pct(p.areaX);
    x.ft = Pct(p.areaY);
    x.fw = Pct(p.areaW);
    x.fh = Pct(p.areaH);
    x.cl = Pct(p.cropL);
    x.ct = Pct(p.cropT);
    x.cr = Pct(p.cropR);
    x.cb = Pct(p.cropB);
    x.sharp = p.sharp < 0.495f;
    x.si = Pct(p.sharp);
    x.ss = Pct((std::max)(0.0f, 1 - 2 * p.sharp));
    x.outerLines = Lines((std::max)(2.8f, 6.6f / (std::max)(p.outerDensity, 0.05f)), "#ffffff1f");
    x.focusLines = Lines((std::max)(2.2f, 6.6f / (std::max)(p.focusDensity, 0.05f)), "#ffb3a847");
    char b[64];
    snprintf(b, sizeof(b), "%.0f%%", (double)p.outerDensity * 100.0);
    x.outerDensity = b;
    snprintf(b, sizeof(b), "%.0f%%", (double)p.focusDensity * 100.0);
    x.focusDensity = b;
    x.outerSize = p.outerSize;
    x.focusSize = p.focusSize;
    const double full = (double)p.gridW * p.gridH, outer = (double)p.outerW * p.outerH,
                 focus = (double)p.focusW * p.focusH, total = outer + focus;
    snprintf(b, sizeof(b), "%.1f", total / 1e6);
    x.mpx = b;
    if (full > 0) {
        char t[128];
        if (total < full)
            snprintf(t, sizeof(t), "%.0f%% of a full render at the render resolution: %.1f\xC3\x97 fewer pixels",
                     100.0 * total / full, full / (std::max)(total, 1.0));
        else
            snprintf(t, sizeof(t), "%.0f%% of a full render at the render resolution: no saving", 100.0 * total / full);
        x.share = t;
        const float o = (float)(std::min)(1.0, outer / full);
        x.barOuter = Pct(o);
        x.barFocus = Pct((std::min)(1.0f - o, (float)(focus / full)));
    }
    snprintf(b, sizeof(b), "%.1f", outer / 1e6);
    x.outerMpx = b;
    snprintf(b, sizeof(b), "%.1f", focus / 1e6);
    x.focusMpx = b;
    snprintf(b, sizeof(b), "%.1f", full / 1e6);
    x.fullMpx = b;
    return x;
}

}  // namespace

struct Ui::Impl {
    System sys;
    RenderInterface_DX11* render = nullptr;
    Rml::Context* ctx = nullptr;
    Rml::DataModelHandle model;
    Rml::Element* foot = nullptr;  // the last element: its bottom is the picture's height
    float height = 0;
    Rml::Element *rowsEl = nullptr, *sbar = nullptr, *sthumb = nullptr;
    int reveal = -1;  // the row to bring into view at the next Render
    float barH = -1, thumbTop = -1, thumbH = -1, grab = 0;  // the scroll bar as set last; where its thumb was grabbed
    std::vector<RowView> rows;
    std::vector<TabView> tabs;
    std::vector<ActView> actions;
    std::vector<StatView> stats, details;
    std::vector<OptView> sideKeys;
    PreviewView pv;
    PlaceView place;
    Rml::String title, status, sideHead, detailsHead, sideNote, bigValue, bigLabel, curX = "0px", curY = "0px";
    bool hasSide = false, hasDetails = false, hasNote = false, hasBig = false, hasKeys = false, cursor = false,
         closeSel = false;
    int barRow = -1;  // the bar HitTest found last, in px of the texture
    float barLeft = 0, barWidth = 0;
    ID3D11RenderTargetView* rtv = nullptr;
    ID3DDeviceContextState* state = nullptr;  // the panel's own D3D11 state, swapped in while it draws
    ID3D11DeviceContext1* ctx1 = nullptr;
    bool rml = false;  // Rml::Initialise done

    float ScrollMax() const {
        return rowsEl ? (std::max)(0.0f, rowsEl->GetScrollHeight() - rowsEl->GetClientHeight()) : 0.0f;
    }

    // After the layout: the row asked for into view, then the scroll bar. True: something moved.
    bool LayOutScroll() {
        if (!rowsEl || !sbar || !sthumb) return false;
        const float before = rowsEl->GetScrollTop(), max = ScrollMax();
        float to = (std::min)(before, max);
        if (reveal >= 0 && reveal < (int)rows.size()) {
            constexpr float kPad = 8;
            const float view = rowsEl->GetClientHeight();
            const bool heading = reveal > 0 && rows[reveal - 1].head;
            const bool first = reveal == 0 || (reveal == 1 && heading);
            const bool last = reveal + 1 >= (int)rows.size() || rows[reveal + 1].gone;
            float top = 0, bottom = 0;
            bool found = false;
            for (int i = 0; i < rowsEl->GetNumChildren(); ++i) {
                Rml::Element* e = rowsEl->GetChild(i);
                const int r = e->GetAttribute<int>("qr", -1);
                if (r != reveal && !(heading && r == reveal - 1)) continue;
                const float y = e->GetAbsoluteOffset(Rml::BoxArea::Border).y -
                                rowsEl->GetAbsoluteOffset(Rml::BoxArea::Padding).y + before;
                const float end = y + e->GetBox().GetSize(Rml::BoxArea::Border).y;
                top = found ? (std::min)(top, y) : y;
                bottom = found ? (std::max)(bottom, end) : end;
                found = true;
            }
            if (found && first)
                to = 0;
            else if (found && last)
                to = max;
            else if (found && top - kPad < to)
                to = top - kPad;
            else if (found && bottom + kPad > to + view)
                to = bottom + kPad - view;
            to = (std::clamp)(to, 0.0f, max);
        }
        reveal = -1;
        bool moved = false;
        if (to != before) {
            rowsEl->SetScrollTop(to);
            moved = true;
        }
        const float view = rowsEl->GetClientHeight();
        const float h = max > 1 ? (std::max)(view - 16, 1.0f) : 0.0f;
        const float th = h > 0 ? (std::max)(std::round(h * view / (view + max)), 48.0f) : 0.0f;
        const float tt = h > 0 ? std::round((h - th) * to / max) : 0.0f;
        if (h != barH) {
            barH = h;
            sbar->SetProperty("display", h > 0 ? "block" : "none");
            sbar->SetProperty("height", Px(h));
            moved = true;
        }
        if (th != thumbH || tt != thumbTop) {
            thumbH = th;
            thumbTop = tt;
            sthumb->SetProperty("height", Px(th));
            sthumb->SetProperty("top", Px(tt));
            moved = true;
        }
        return moved;
    }

    // Runs `f` with the panel's state on the immediate context; the game's state comes back after.
    template <class F>
    void InState(F&& f) {
        ID3DDeviceContextState* prev = nullptr;
        ctx1->SwapDeviceContextState(state, &prev);
        f();
        ctx1->SwapDeviceContextState(prev, nullptr);
        Rel(prev);
    }
};

bool Ui::Init(ID3D11Device* dev, unsigned w, unsigned h) {
    Release();
    auto fail = [&](const char* what, HRESULT hr = S_OK) {
        char b[192];
        snprintf(b, sizeof(b), "%s (0x%08lX)", what, (unsigned long)hr);
        why_ = b;
        Log("Panel: %s", b);
        Release();
        return false;
    };
    if (!dev || !w || !h) return fail("no device");
    // RmlUi's renderer compiles its shaders at run time; without the system's compiler there is no panel.
    if (!LoadLibraryW(L"d3dcompiler_47.dll")) return fail("no d3dcompiler_47.dll", HRESULT_FROM_WIN32(GetLastError()));
    impl_ = new Impl;
    Impl& m = *impl_;
    w_ = w;
    h_ = h;
    ID3D11Device1* dev1 = nullptr;
    HRESULT hr = dev->QueryInterface(__uuidof(ID3D11Device1), (void**)&dev1);
    if (FAILED(hr) || !dev1) return fail("no ID3D11Device1", hr);
    const D3D_FEATURE_LEVEL fl = dev->GetFeatureLevel();
    const UINT flags = (dev->GetCreationFlags() & D3D11_CREATE_DEVICE_SINGLETHREADED)
                           ? D3D11_1_CREATE_DEVICE_CONTEXT_STATE_SINGLETHREADED
                           : 0;
    hr = dev1->CreateDeviceContextState(flags, &fl, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr, &m.state);
    dev1->GetImmediateContext1(&m.ctx1);
    dev1->Release();
    if (FAILED(hr) || !m.state || !m.ctx1) return fail("CreateDeviceContextState", hr);

    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(hr = dev->CreateTexture2D(&d, nullptr, &tex_)) ||
        FAILED(hr = dev->CreateRenderTargetView(tex_, nullptr, &m.rtv)))
        return fail("panel texture", hr);

    const char* bad = nullptr;
    m.InState([&] {
        Rml::SetSystemInterface(&m.sys);
        m.render = new RenderInterface_DX11(dev);
        Rml::SetRenderInterface(m.render);
        if (!Rml::Initialise()) {
            bad = "Rml::Initialise";
            return;
        }
        m.rml = true;
        struct Face {
            const wchar_t* resource;
            const char* family;
            int weight;
        } faces[] = {{L"PANEL_FONT_BODY_400", "Inter", 400},
                     {L"PANEL_FONT_BODY_600", "Inter", 600},
                     {L"PANEL_FONT_HEAD_600", "Barlow Condensed", 600},
                     {L"PANEL_FONT_HEAD_700", "Barlow Condensed", 700}};
        const HMODULE self = Self();
        int fonts = 0;
        for (const Face& f : faces) {
            HRSRC r = FindResourceW(self, f.resource, MAKEINTRESOURCEW(10));  // RT_RCDATA; resources stay mapped
            HGLOBAL g = r ? LoadResource(self, r) : nullptr;
            if (g && Rml::LoadFontFace({(const Rml::byte*)LockResource(g), (size_t)SizeofResource(self, r)}, f.family,
                                       Rml::Style::FontStyle::Normal, (Rml::Style::FontWeight)f.weight))
                ++fonts;
        }
        if (fonts < 4) {
            bad = "the panel fonts (panel.rc) are missing";
            return;
        }
        m.ctx = Rml::CreateContext("qvfr_panel", Rml::Vector2i((int)w, (int)h));
        if (!m.ctx) {
            bad = "Rml::CreateContext";
            return;
        }
        Rml::DataModelConstructor mc = m.ctx->CreateDataModel("panel");
        if (auto s = mc.RegisterStruct<OptView>()) {
            s.RegisterMember("name", &OptView::name);
            s.RegisterMember("num", &OptView::num);
            s.RegisterMember("bar", &OptView::bar);
            s.RegisterMember("on", &OptView::on);
            s.RegisterMember("gone", &OptView::gone);
        }
        mc.RegisterArray<std::vector<OptView>>();
        if (auto s = mc.RegisterStruct<RowView>()) {
            s.RegisterMember("label", &RowView::label);
            s.RegisterMember("desc", &RowView::desc);
            s.RegisterMember("value", &RowView::value);
            s.RegisterMember("hint", &RowView::hint);
            s.RegisterMember("caption", &RowView::caption);
            s.RegisterMember("optLabel", &RowView::optLabel);
            s.RegisterMember("fill", &RowView::fill);
            s.RegisterMember("head", &RowView::head);
            s.RegisterMember("line", &RowView::line);
            s.RegisterMember("tiles", &RowView::tiles);
            s.RegisterMember("hasDesc", &RowView::hasDesc);
            s.RegisterMember("hasCaption", &RowView::hasCaption);
            s.RegisterMember("hasOptLabel", &RowView::hasOptLabel);
            s.RegisterMember("sel", &RowView::sel);
            s.RegisterMember("on", &RowView::on);
            s.RegisterMember("toggle", &RowView::toggle);
            s.RegisterMember("choice", &RowView::choice);
            s.RegisterMember("dim", &RowView::dim);
            s.RegisterMember("hasFill", &RowView::hasFill);
            s.RegisterMember("showHint", &RowView::showHint);
            s.RegisterMember("showValue", &RowView::showValue);
            s.RegisterMember("changed", &RowView::changed);
            s.RegisterMember("gone", &RowView::gone);
            s.RegisterMember("options", &RowView::options);
            s.RegisterMember("keys", &RowView::keys);
        }
        mc.RegisterArray<std::vector<RowView>>();
        if (auto s = mc.RegisterStruct<TabView>()) {
            s.RegisterMember("name", &TabView::name);
            s.RegisterMember("on", &TabView::on);
            s.RegisterMember("key", &TabView::key);
            s.RegisterMember("gone", &TabView::gone);
        }
        mc.RegisterArray<std::vector<TabView>>();
        if (auto s = mc.RegisterStruct<ActView>()) {
            s.RegisterMember("name", &ActView::name);
            s.RegisterMember("sel", &ActView::sel);
            s.RegisterMember("dim", &ActView::dim);
        }
        mc.RegisterArray<std::vector<ActView>>();
        if (auto s = mc.RegisterStruct<StatView>()) {
            s.RegisterMember("value", &StatView::value);
            s.RegisterMember("label", &StatView::label);
            s.RegisterMember("gone", &StatView::gone);
        }
        mc.RegisterArray<std::vector<StatView>>();
        if (auto s = mc.RegisterStruct<PreviewView>()) {
            s.RegisterMember("show", &PreviewView::show);
            s.RegisterMember("sharp", &PreviewView::sharp);
            s.RegisterMember("head", &PreviewView::head);
            s.RegisterMember("cw", &PreviewView::cw);
            s.RegisterMember("ch", &PreviewView::ch);
            s.RegisterMember("fl", &PreviewView::fl);
            s.RegisterMember("ft", &PreviewView::ft);
            s.RegisterMember("fw", &PreviewView::fw);
            s.RegisterMember("fh", &PreviewView::fh);
            s.RegisterMember("cl", &PreviewView::cl);
            s.RegisterMember("ct", &PreviewView::ct);
            s.RegisterMember("cr", &PreviewView::cr);
            s.RegisterMember("cb", &PreviewView::cb);
            s.RegisterMember("si", &PreviewView::si);
            s.RegisterMember("ss", &PreviewView::ss);
            s.RegisterMember("outerLines", &PreviewView::outerLines);
            s.RegisterMember("focusLines", &PreviewView::focusLines);
            s.RegisterMember("outerDensity", &PreviewView::outerDensity);
            s.RegisterMember("outerSize", &PreviewView::outerSize);
            s.RegisterMember("focusDensity", &PreviewView::focusDensity);
            s.RegisterMember("focusSize", &PreviewView::focusSize);
            s.RegisterMember("mpx", &PreviewView::mpx);
            s.RegisterMember("share", &PreviewView::share);
            s.RegisterMember("barOuter", &PreviewView::barOuter);
            s.RegisterMember("barFocus", &PreviewView::barFocus);
            s.RegisterMember("outerMpx", &PreviewView::outerMpx);
            s.RegisterMember("focusMpx", &PreviewView::focusMpx);
            s.RegisterMember("fullMpx", &PreviewView::fullMpx);
        }
        mc.Bind("pv", &m.pv);
        if (auto s = mc.RegisterStruct<PlaceView>()) {
            s.RegisterMember("show", &PlaceView::show);
            s.RegisterMember("head", &PlaceView::head);
            s.RegisterMember("left", &PlaceView::left);
            s.RegisterMember("top", &PlaceView::top);
            s.RegisterMember("width", &PlaceView::width);
            s.RegisterMember("height", &PlaceView::height);
        }
        mc.Bind("place", &m.place);
        m.rows.resize(kRowSlots);
        m.tabs.resize(kTabSlots);
        m.stats.resize(kStatSlots);
        m.details.resize(kStatSlots);
        mc.Bind("rows", &m.rows);
        mc.Bind("tabs", &m.tabs);
        mc.Bind("actions", &m.actions);
        mc.Bind("stats", &m.stats);
        mc.Bind("details", &m.details);
        mc.Bind("title", &m.title);
        m.sideKeys.resize(kKeySlots);
        mc.Bind("sideKeys", &m.sideKeys);
        mc.Bind("bigValue", &m.bigValue);
        mc.Bind("bigLabel", &m.bigLabel);
        mc.Bind("hasBig", &m.hasBig);
        mc.Bind("hasKeys", &m.hasKeys);
        mc.Bind("status", &m.status);
        mc.Bind("sideHead", &m.sideHead);
        mc.Bind("detailsHead", &m.detailsHead);
        mc.Bind("sideNote", &m.sideNote);
        mc.Bind("hasSide", &m.hasSide);
        mc.Bind("hasDetails", &m.hasDetails);
        mc.Bind("hasNote", &m.hasNote);
        mc.Bind("cursor", &m.cursor);
        mc.Bind("closeSel", &m.closeSel);
        mc.Bind("curX", &m.curX);
        mc.Bind("curY", &m.curY);
        m.model = mc.GetModelHandle();
        Rml::ElementDocument* doc = m.ctx->LoadDocumentFromMemory(kRml, "panel.rml");
        if (!doc) {
            bad = "the panel document";
            return;
        }
        doc->Show();
        m.foot = doc->GetElementById("foot");
        m.rowsEl = doc->GetElementById("rows");
        m.sbar = doc->GetElementById("sbar");
        m.sthumb = doc->GetElementById("sthumb");
    });
    if (bad) return fail(bad);
    ready_ = true;
    dirty_ = true;
    Log("Panel: ready, %ux%u RGBA8 on the game's device (RmlUi %s)", w, h, Rml::GetVersion().c_str());
    return true;
}

void Ui::Set(const View& v) {
    if (!impl_ || !ready_) return;
    Impl& m = *impl_;
    auto dirty = [&](bool changed, const char* name) {
        if (!changed) return;
        m.model.DirtyVariable(name);
        dirty_ = true;
    };
    std::vector<RowView> rows(kRowSlots);
    for (size_t i = 0; i < v.rows.size() && i < kRowSlots; ++i) {
        const Row& r = v.rows[i];
        RowView& x = rows[i];
        x.gone = false;
        x.label = r.label;
        x.desc = r.desc;
        x.value = r.value;
        x.hint = r.hint;
        x.caption = r.caption;
        x.optLabel = r.optionsLabel;
        x.head = r.kind == Row::Head;
        x.tiles = r.kind == Row::Choice && r.tiles;
        x.line = !x.head && !x.tiles;
        x.toggle = r.kind == Row::Toggle;
        x.choice = r.kind == Row::Choice && !r.tiles;
        x.hasDesc = !r.desc.empty();
        x.hasCaption = !r.caption.empty();
        x.hasOptLabel = x.choice && !r.optionsLabel.empty();
        x.on = r.on;
        x.dim = r.dim;
        x.changed = r.changed;
        x.sel = v.zone == View::Rows && (int)i == v.selected;
        x.showHint = !r.hint.empty();
        x.hasFill = r.kind == Row::Value && r.fill >= 0;
        x.showValue = r.kind == Row::Value || (x.choice && r.option < 0 && !r.value.empty());
        x.sel = x.sel && !x.head;
        for (size_t k = 0; k < r.keys.size() && k < kKeySlots; ++k) x.keys[k] = {r.keys[k], "", "0%", false, false};
        x.fill = "0%";  // also without a bar: the style binding is read anyway
        if (x.hasFill) {
            char b[16];
            snprintf(b, sizeof(b), "%.1f%%", (double)(std::clamp)(r.fill, 0.0f, 1.0f) * 100.0);
            x.fill = b;
        }
        if (r.kind == Row::Choice)
            for (size_t k = 0; k < r.options.size() && k < kOptionSlots; ++k) {
                OptView& o = x.options[k];
                o.name = r.options[k];
                o.on = (int)k == r.option;
                o.gone = false;
                if (k < r.optionNumbers.size()) o.num = r.optionNumbers[k];
                if (k < r.optionBars.size()) o.bar = Pct((std::clamp)(r.optionBars[k], 0.0f, 1.0f));
            }
    }
    dirty(Assign(m.rows, std::move(rows)), "rows");
    std::vector<TabView> tabs(kTabSlots);
    for (size_t i = 0; i < v.tabs.size() && i < kTabSlots; ++i)
        tabs[i] = {v.tabs[i], (int)i == v.tab, (int)i == v.tab && v.zone == View::Tabs, false};
    dirty(Assign(m.tabs, std::move(tabs)), "tabs");
    std::vector<ActView> acts;
    for (size_t i = 0; i < v.actions.size(); ++i)
        acts.push_back({v.actions[i], v.zone == View::Actions && (int)i == v.action,
                        i < v.actionDim.size() && v.actionDim[i]});
    dirty(Assign(m.actions, std::move(acts)), "actions");
    std::vector<StatView> sv(kStatSlots), dv(kStatSlots);
    for (size_t i = 0; i < v.stats.size() && i < kStatSlots; ++i) sv[i] = {v.stats[i].value, v.stats[i].label, false};
    for (size_t i = 0; i < v.details.size() && i < kStatSlots; ++i)
        dv[i] = {v.details[i].value, v.details[i].label, false};
    dirty(Assign(m.stats, std::move(sv)), "stats");
    dirty(Assign(m.details, std::move(dv)), "details");
    dirty(Assign(m.title, Rml::String(v.title)), "title");
    std::vector<OptView> keys(kKeySlots);
    for (size_t i = 0; i < v.keys.size() && i < kKeySlots; ++i) keys[i] = {v.keys[i], "", "0%", false, false};
    dirty(Assign(m.sideKeys, std::move(keys)), "sideKeys");
    dirty(Assign(m.hasKeys, !v.keys.empty()), "hasKeys");
    dirty(Assign(m.bigValue, Rml::String(v.bigValue)), "bigValue");
    dirty(Assign(m.bigLabel, Rml::String(v.bigLabel)), "bigLabel");
    dirty(Assign(m.hasBig, !v.bigValue.empty()), "hasBig");
    dirty(Assign(m.status, Rml::String(v.status)), "status");
    dirty(Assign(m.sideHead, Rml::String(v.sideHead)), "sideHead");
    dirty(Assign(m.detailsHead, Rml::String(v.detailsHead)), "detailsHead");
    dirty(Assign(m.sideNote, Rml::String(v.sideNote)), "sideNote");
    dirty(Assign(m.hasSide, !v.sideHead.empty() || !v.stats.empty()), "hasSide");
    dirty(Assign(m.hasDetails, !v.details.empty()), "hasDetails");
    dirty(Assign(m.hasNote, !v.sideNote.empty()), "hasNote");
    dirty(Assign(m.pv, MakePreview(v.preview)), "pv");
    dirty(Assign(m.place, MakePlace(v.place)), "place");
    dirty(Assign(m.cursor, bool(v.cursor)), "cursor");
    dirty(Assign(m.closeSel, v.zone == View::Actions && v.action == (int)v.actions.size()), "closeSel");
    char b[24];
    snprintf(b, sizeof(b), "%.0fpx", (double)v.cursorX);
    dirty(Assign(m.curX, Rml::String(b)), "curX");
    snprintf(b, sizeof(b), "%.0fpx", (double)v.cursorY);
    dirty(Assign(m.curY, Rml::String(b)), "curY");
}

bool Ui::Render(ID3D11DeviceContext* c, bool force) {
    if (!ready_ || !impl_ || !c || (!dirty_ && !force)) return false;
    Impl& m = *impl_;
    m.InState([&] {
        m.ctx->Update();
        if (m.LayOutScroll()) m.ctx->Update();
        if (m.foot)
            m.height = (std::min)((float)h_, m.foot->GetAbsoluteOffset(Rml::BoxArea::Border).y +
                                                 m.foot->GetBox().GetSize(Rml::BoxArea::Border).y);
        m.render->SetViewport((int)w_, (int)h_);
        m.render->BeginFrame();
        m.ctx->Render();
        m.render->EndFrame(m.rtv);
    });
    dirty_ = false;
    return true;
}

Hit Ui::HitTest(float x, float y) {
    Hit hit;
    if (!ready_ || !impl_) return hit;
    Impl& m = *impl_;
    // The hover styles (:hover) follow; the cursor moved with it, so the next Render draws them.
    m.ctx->ProcessMouseMove((int)x, (int)y, 0);
    int option = -1;
    for (Rml::Element* e = m.ctx->GetHoverElement(); e; e = e->GetParentNode()) {
        if (option < 0) option = e->GetAttribute<int>("qo", -1);
        if (const int bar = e->GetAttribute<int>("qbar", -1); bar >= 0) {
            const float left = e->GetAbsoluteOffset(Rml::BoxArea::Content).x;
            const float width = e->GetBox().GetSize(Rml::BoxArea::Content).x;
            m.barRow = bar;
            m.barLeft = left;
            m.barWidth = width;
            hit = {Hit::Bar, bar, -1, BarFraction(bar, x)};
            return hit;
        }
        if (const int r = e->GetAttribute<int>("qr", -1); r >= 0) {
            hit = option >= 0 ? Hit{Hit::Option, r, option, 0} : Hit{Hit::Row, r, -1, 0};
            return hit;
        }
        if (e->GetAttribute<int>("qs", 0)) return {Hit::Scroll, 0, -1, 0};
        if (e->GetAttribute<int>("qd", 0)) return {Hit::Title, 0, -1, 0};
        if (const int t = e->GetAttribute<int>("qt", -1); t >= 0) return {Hit::Tab, t, -1, 0};
        if (const int a = e->GetAttribute<int>("qa", -1); a >= 0) return {Hit::Action, a, -1, 0};
    }
    return hit;
}

void Ui::Reveal(int row) {
    if (!impl_ || row < 0) return;
    impl_->reveal = row;
    dirty_ = true;
}

void Ui::ScrollBy(float px) {
    if (!impl_ || !ready_) return;
    Impl& m = *impl_;
    const float max = m.ScrollMax(), top = m.rowsEl ? m.rowsEl->GetScrollTop() : 0.0f;
    const float to = (std::clamp)(top + px, 0.0f, max);
    if (to == top) return;
    m.rowsEl->SetScrollTop(to);
    dirty_ = true;
}

void Ui::DragScroll(float y, bool start) {
    if (!impl_ || !ready_ || !impl_->sbar || impl_->barH <= impl_->thumbH) return;
    Impl& m = *impl_;
    const float at = y - m.sbar->GetAbsoluteOffset(Rml::BoxArea::Border).y;
    if (start) m.grab = at >= m.thumbTop && at <= m.thumbTop + m.thumbH ? at - m.thumbTop : m.thumbH / 2;
    const float f = (std::clamp)((at - m.grab) / (m.barH - m.thumbH), 0.0f, 1.0f);
    ScrollBy(f * m.ScrollMax() - m.rowsEl->GetScrollTop());
}

float Ui::ScrollTop() const { return impl_ && impl_->rowsEl ? impl_->rowsEl->GetScrollTop() : 0.0f; }

float Ui::ScrollMax() const { return impl_ ? impl_->ScrollMax() : 0.0f; }

unsigned Ui::ContentHeight() const {
    if (!impl_ || impl_->height <= 0) return h_;
    return (unsigned)std::ceil(impl_->height);
}

float Ui::BarFraction(int row, float x) const {
    if (!impl_ || impl_->barRow != row || impl_->barWidth <= 0) return -1;
    return (std::clamp)((x - impl_->barLeft) / impl_->barWidth, 0.0f, 1.0f);
}

void Ui::Release() {
    if (impl_) {
        Impl& m = *impl_;
        if (m.ctx1 && m.state) {
            m.InState([&] {
                if (m.ctx) Rml::RemoveContext("qvfr_panel");
                if (m.rml) Rml::Shutdown();
                delete m.render;  // after Shutdown, which releases RmlUi's textures through it
            });
        } else {
            delete m.render;
        }
        m.render = nullptr;
        Rel(m.rtv);
        Rel(m.state);
        Rel(m.ctx1);
        delete impl_;
        impl_ = nullptr;
    }
    Rel(tex_);
    ready_ = false;
    dirty_ = true;
}

}  // namespace qvfr::panelui
