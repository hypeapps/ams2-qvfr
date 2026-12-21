/* SPDX-License-Identifier: MIT. Part of the Sim-QVFR mod SDK (its LICENSE); the rest of Sim-QVFR is PolyForm
 * Noncommercial 1.0.0. Copyright (c) 2026 Williem3. */
/* Sim-QVFR's game-mod ABI: the one contract between the core (sim-qvfr.dll,
 * the OpenXR layer) and a game mod (sim-qvfr-<game>.dll), first-party or not.
 *
 * ABI 1 IS FROZEN (2026-11-25). From here on:
 *   - the tables (SqvfrHost, SqvfrMod, SqvfrFocusImages) and every sized struct only grow at their end;
 *   - an entry or field is never removed, moved or reordered: a retired one stays where it is, the core no longer
 *     calling or filling it (a mod reading it gets its default);
 *   - an entry's or field's meaning never changes: a new meaning is a new entry;
 *   - SQVFR_ABI_VERSION 2 only for what can't be done by appending, and the core then refuses ABI 1 mods by name;
 *   - one mod per game, one game per process: everything the host calls back (observers, the hang watch) belongs to
 *     the one mod loaded. A second mod in a game (an add-on beside a game mod) is an ABI 2 change.
 *
 * Plain C on purpose: no C++ types, no STL, no OpenXR or Direct3D headers, so a mod built with any compiler and any
 * runtime library talks to any core of the same ABI. Two tables cross the boundary, each starting with its own size
 * and the ABI version it was built against:
 *
 *   SqvfrHost  core -> mod: the services a mod may use (log, its ini and settings, the D3D11 hooks)
 *   SqvfrMod   mod -> core: what the core asks of a game (each entry's meaning is at the entry, below)
 *
 * Each table also has an `extension` entry: a further table by name and version. That is where anything that is one
 * game's, or Sim-QVFR's own, crosses (not in the SDK), so this header only holds what every
 * mod may rely on.
 *
 * The one export of a mod DLL is sqvfr_mod_entry (SqvfrModEntry): the core calls it once, with its host table, and the
 * mod returns its table (it lives for the process).
 *
 * Growing the ABI without breaking it: new entries are only ever appended to a table, and each side reads an entry only
 * when the other side's `size` covers it. A core reading a mod's table treats an entry beyond its size, or null, as the
 * core's default; a mod must do the same with the host's. A change that can't be an append (an entry's meaning,
 * a struct's layout) is a new SQVFR_ABI_VERSION, and the core refuses a table of another version.
 *
 * Sized structs: every struct passed by pointer starts with its own `size` (sizeof as the side that filled it was
 * built), so it can grow at its end as the tables do. A side reading a struct takes only the fields its `size` covers
 * (the rest: zero, or the reader's default); a side writing into a struct the other passed (an "out" struct, its `size`
 * set by the caller) writes only as far as that `size`, and leaves `size` as it is. An array of a sized struct
 * (SqvfrView) has every element's `size` the same, and the first's is the array's stride. mod.hpp's sqvfr::read_sized,
 * write_sized and sized_at do this for a C++ mod.
 *
 * Booleans cross as int32_t (0 false, 1 true). A query's int32_t result below 0 means "the core's default" (what
 * default noted at each entry), so a mod answers only what it knows. Strings: paths are UTF-16 (wchar_t
 * on Windows), everything else UTF-8 (char); owned by the side that passes them and valid only during the call, but
 * for those the host returns (they live for the process).
 */
#ifndef SIM_QVFR_MOD_API_H
#define SIM_QVFR_MOD_API_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SQVFR_ABI_VERSION 1u

/* The export a mod DLL provides, by this name. */
#define SQVFR_MOD_ENTRY_NAME "sqvfr_mod_entry"

#define SQVFR_FOCUS_POINTS_MAX 10 /* the most points a free-form focus outline has */

/* ---- Plain data, copied field by field from and to the core's own types ---- */

/* Where the four views sit in the game's target. host->view_rect turns it into pixel rects: use that. */
typedef struct SqvfrLayout {
    uint32_t size;
    double outer, focus, focusHeight; /* linear scale of the native eye width / height */
    double cropWidth, cropHeight;     /* the outer views' kept share of the eye (FOV crop) */
    double width[4];                  /* fraction of the target width */
    double height[4];                 /* fraction of the target height */
    double layerFloor;                /* one view size: every view at least this large, in native eye sizes */
    int32_t live;                     /* width/height come from a live layout */
    int32_t sharedColumnWidth;        /* eye columns: every view as wide as the outer view */
    int32_t secondViewRoom;           /* room for the focus view in its eye's image (multi-view) */
    int32_t secondViewBeside;         /* ... beside the eye rather than below */
} SqvfrLayout;

/* QVFR's launch settings, all known at xrCreateInstance (SqvfrMod::qvfr_start). */
typedef struct SqvfrQvfrStart {
    uint32_t size;
    const SqvfrLayout* layout; /* the launch layout (a sized struct of its own; never null) */
    double focusFraction;  /* the focus box: share of each eye's tangent width (0: the eyes' own cameras) */
    double focusFractionY; /* and height (<= 0: as focusFraction) */
    int32_t dlssLive;      /* live resolution resizes the views below DLSS */
    int32_t focusCull;     /* the focus views skip draws outside their frustum */
    double focusCullScale; /* the cull box's extent, a multiple of the focus box */
    int32_t focusCullGaze; /* the cull box follows the gaze */
    const wchar_t* ini;    /* the launch's ini (the game's own [experiment] keys) */
} SqvfrQvfrStart;

/* What one game frame's views were rendered with (SqvfrMod::qvfr_take_frame), so the core composes each frame with
 * exactly the cameras it was drawn with, on any headset. Tangents are tan() of the view's edges off its own axis, x right
 * and y up (OpenXR's XrFovf as tangents: left and down are negative), in the order left, right, up, down.
 *
 * A focus box off-centre (eye tracking), the simple way: keep the focus camera unturned (`turn` 0 0 0 1) and draw the
 * focus view with an off-axis projection whose edges are `focusTan`, the gaze tangents qvfr_set_gaze gave you plus and
 * minus the box's half size (half the eye's tangent width times the box's share, qvfr_set_live's focusFraction):
 *
 *     float L = outer[0], R = outer[1], U = outer[2], D = outer[3];   // the eye's FOV this frame (qvfr_note_views)
 *     float hw = (R - L) * focusX / 2, hh = (U - D) * focusY / 2;      // the box's half size, in tangents
 *     float gx = gaze[e][0], gy = gaze[e][1];                         // qvfr_set_gaze's tangents for eye e
 *     rec.outerTan[e] = {L, R, U, D};
 *     rec.focusTan[e] = {gx - hw, gx + hw, gy + hh, gy - hh};         // the focus view's edges
 *     rec.turn[e] = {0, 0, 0, 1};                                     // unturned
 *     // ...draw eye e's focus view with a projection over exactly focusTan[e], then once both eyes are recorded,
 *     // queue `rec` for qvfr_take_frame (in drawing order: the core takes one per frame it composes).
 *
 * Use the gaze you drew with, not the newest: a record that says one gaze over an image drawn with another makes the box
 * swim. A game whose focus camera can only look straight along its own axis turns it instead (`turn`) and records the
 * box centred in that turned camera's frame. */
typedef struct SqvfrViews4Frame {
    uint32_t size;
    float outerTan[2][4]; /* per eye: the outer view's (the eye's) edges as drawn this frame */
    float focusTan[2][4]; /* per eye: the focus view's edges, in the focus camera's frame (the eye's when unturned) */
    float turn[2][4];     /* per eye: the focus camera's orientation relative to the eye's, a quaternion x, y, z, w
                             (0 0 0 1: unturned, looking along the eye's axis) */
    int32_t live;         /* 1: this frame used the sizes below (live resolution); 0: the launch layout's */
    double width[4], height[4];             /* with `live`: each view's share of the game's target width and height
                                               (views 0-3), as SqvfrLayout's width/height */
    double renderWidth[4], renderHeight[4]; /* the same for the views as rendered before an upscaler (DLSS's input);
                                               without one, the same as width/height */
    int32_t eyesOnly;                       /* 1: the game drew only its two eyes this frame, each over its whole half
                                               (a menu): nothing to compose, the eyes go out as they are */
} SqvfrViews4Frame;

/* The focus shape as the compositor composes it (SqvfrMod::qvfr_set_focus_mask). */
typedef struct SqvfrFocusArea {
    uint32_t size;
    float point[2 * SQVFR_FOCUS_POINTS_MAX];
    int32_t points;
    float radius;
    float aspect;
    float visible[4]; /* left, top, right, bottom shares of the box the headset shows */
} SqvfrFocusArea;

/* Sim-QVFR's own (side-loaded) DLSS settings (SqvfrMod::qvfr_set_dlss). */
typedef struct SqvfrDlssSettings {
    uint32_t size;
    int32_t on;
    const wchar_t* folder; /* empty: the nvngx_dlss.dll Sim-QVFR includes */
    int32_t focusScale, focusPreset, eyePreset, textureSharpening;
    int32_t carVectors;
    int32_t upscaler; /* 0 DLSS, 1 FSR */
    /* Appended in 2.0.0 (sized: an older side reads them as 0): */
    int32_t lightGlow;  /* percent, 200 Bright lights */
    int32_t carMotion;  /* 0 tracking, 1 optical flow */
    int32_t fsrVersion; /* 0 the newest AMD offers (FSR 4 where the GPU has it), 3 FSR 3.1 */
} SqvfrDlssSettings;

/* The headset menu's sizes, live, for a game composing its own box (SqvfrMod::live_view): the periphery's and the
 * focus view's densities as shares of native, the box's shares of the eye's screen, its feather and corner radius as
 * shares of half its shorter side, the outline and eye tracking. */
typedef struct SqvfrLiveView {
    uint32_t size;
    double periphery, focusX, focusY, density, feather, cornerRadius;
    int32_t border;
    float borderColor[4];
    int32_t gaze;
    /* Appended in 2.0.1 (sized: an older core's struct reads them as 0): for a game with the "sharpening" feature, CAS's
     * sharpness 0..1 on the focus view as you compose it ([quad] sharpen_percent / 100; 0 off), and the colour
     * correction's three shader constants (Sim-QVFR's quad/color_grade.h color_grade_constants: the exposure's scale, 0
     * off; the brightness's power; the contrast and saturation packed). All 0: leave the image as it is. */
    double sharpness;
    float grade[3];
} SqvfrLiveView;

/* OpenXR's XrView, without OpenXR's headers: the pose and the field of view. Passed as an array (qvfr_note_views,
 * qvfr_jitter_views): the first element's `size` is the stride. */
typedef struct SqvfrView {
    uint32_t size;
    float orientation[4]; /* x, y, z, w */
    float position[3];
    float fov[4]; /* angleLeft, angleRight, angleUp, angleDown (radians) */
} SqvfrView;

/* How the focus views were drawn (SqvfrMod::qvfr_multi_view, the overlay's badge): no multi-view, NVIDIA's, Sim-QVFR's
 * own by instancing, multi-view on but fallen back to separate passes, or on with no focus views made (the eyes alone). */
enum {
    SQVFR_MULTI_VIEW_NONE = 0,
    SQVFR_MULTI_VIEW_NVIDIA = 1,
    SQVFR_MULTI_VIEW_SOFTWARE = 2,
    SQVFR_MULTI_VIEW_FALLBACK = 3,
    SQVFR_MULTI_VIEW_EYES_ONLY = 4
};

enum { SQVFR_LOG_INFO = 0, SQVFR_LOG_DEBUG = 1 };

/* SqvfrHost::qvfr_off's reason */
#define SQVFR_QVFR_OFF_GAME_BUILD 0 /* the game's build isn't one the mod runs on (an update) */
#define SQVFR_QVFR_OFF_RENDERING 1  /* the build was accepted, but the game draws in a way the mod doesn't follow */
#define SQVFR_QVFR_OFF_GAME_SETTING 2 /* a game setting the mod needs is off (the player turns it on, restarts) */
/* SqvfrHost::qvfr_off_test's `when` */
#define SQVFR_QVFR_OFF_TEST_START 0
#define SQVFR_QVFR_OFF_TEST_RUNNING 1
#define SQVFR_QVFR_OFF_TEST_VALUE 2 /* the switch's value itself (0 off, 1 at the start, N seconds) */

/* SqvfrHost::flags */
#define SQVFR_HOST_DEV_BUILD 0x1u /* a development build of the core (diagnostic switches allowed) */

/* The observed D3D11 entries, as bits for SqvfrHost::d3d11_hooks_install's `wanted` (1 << entry). Once your mod has
 * called d3d11_hooks_install, the core hooks these ID3D11DeviceContext functions: don't hook them yourself as well
 * (ask for them here). A mod that never installs the core's hooks may hook them itself; never both. */
enum {
    SQVFR_D3D11_OM_SET_RENDER_TARGETS = 0,
    SQVFR_D3D11_OM_SET_RENDER_TARGETS_AND_UAVS = 1,
    SQVFR_D3D11_DRAW_INDEXED = 2,
    SQVFR_D3D11_DRAW = 3,
    SQVFR_D3D11_DRAW_INDEXED_INSTANCED = 4,
    SQVFR_D3D11_DRAW_INSTANCED = 5,
    SQVFR_D3D11_DRAW_INDEXED_INSTANCED_INDIRECT = 6,
    SQVFR_D3D11_DRAW_INSTANCED_INDIRECT = 7,
    SQVFR_D3D11_EXECUTE_COMMAND_LIST = 8,
    SQVFR_D3D11_RS_SET_VIEWPORTS = 9,
    SQVFR_D3D11_RS_SET_SCISSOR_RECTS = 10,
    SQVFR_D3D11_VS_SET_CONSTANT_BUFFERS1 = 11,
    SQVFR_D3D11_PS_SET_CONSTANT_BUFFERS1 = 12,
    SQVFR_D3D11_UNMAP = 13,
    SQVFR_D3D11_RESOLVE_SUBRESOURCE = 14, /* SqvfrD3D11Observers' resolve / resolved */
    /* Appended (ACC's API-level focus views): the observers after other_targets. */
    SQVFR_D3D11_MAP = 15,                    /* map_before / map */
    SQVFR_D3D11_UPDATE_SUBRESOURCE = 16,     /* update */
    SQVFR_D3D11_DISPATCH = 17,               /* dispatch / dispatch_replace / dispatch_after */
    SQVFR_D3D11_DISPATCH_INDIRECT = 18,      /* dispatch (counts 0) / dispatch_after */
    SQVFR_D3D11_DRAW_AUTO = 19,              /* draw_call_after */
    SQVFR_D3D11_CLEAR_RENDER_TARGET_VIEW = 20, /* clear_target */
    SQVFR_D3D11_CLEAR_DEPTH_STENCIL_VIEW = 21, /* clear_depth */
    SQVFR_D3D11_VS_SET_CONSTANT_BUFFERS = 22,  /* bind */
    SQVFR_D3D11_PS_SET_CONSTANT_BUFFERS = 23,  /* bind */
    SQVFR_D3D11_CS_SET_CONSTANT_BUFFERS = 24,  /* bind */
    SQVFR_D3D11_CS_SET_CONSTANT_BUFFERS1 = 25, /* bind (with first / num) */
    SQVFR_D3D11_PS_SET_SHADER_RESOURCES = 26,  /* bind */
    SQVFR_D3D11_CS_SET_SHADER_RESOURCES = 27,  /* bind */
    SQVFR_D3D11_CLEAR_STATE = 28,              /* bind (count 0, items null) */
    /* Appended 2026-12-07 (the copies; SqvfrD3D11Observers' copy / copy_after after bind). Not asked: those functions
     * aren't hooked at all, the copies go on as they always did. */
    SQVFR_D3D11_COPY_RESOURCE = 29,            /* copy / copy_after */
    SQVFR_D3D11_COPY_SUBRESOURCE_REGION = 30,  /* copy / copy_after */
    SQVFR_D3D11_COPY_SUBRESOURCE_REGION1 = 31  /* copy / copy_after (ID3D11DeviceContext1's, its CopyFlags in `flags`) */
};

/* A copy's arguments (SqvfrD3D11Observers::copy, copy_after; appended 2026-12-07). `dst` and `src` ID3D11Resource*, `box`
 * a D3D11_BOX or null; CopyResource's subresources, place and box 0 / null. */
typedef struct SqvfrCopyCall {
    uint32_t size;
    int32_t entry; /* SQVFR_D3D11_COPY_RESOURCE, _COPY_SUBRESOURCE_REGION or _COPY_SUBRESOURCE_REGION1 */
    void* dst;
    uint32_t dstSub, dstX, dstY, dstZ;
    void* src;
    uint32_t srcSub;
    const void* box;
    uint32_t flags; /* CopySubresourceRegion1's CopyFlags (0 for the others) */
} SqvfrCopyCall;

/* A draw's arguments (SqvfrD3D11Observers::draw_replace, draw_call_after). */
typedef struct SqvfrDrawCall {
    uint32_t size;
    uint32_t count, instances, start, startInstance;
    int32_t baseVertex;
    /* Appended (draw_call_after): which draw (SQVFR_D3D11_*), the indirect forms' buffer (ID3D11Buffer*) and offset. */
    int32_t entry;
    void* indirect;
    uint32_t indirectOffset;
} SqvfrDrawCall;

/* The D3D11 observers, each null or a function of the mod's. D3D11 objects as opaque pointers (`context` an
 * ID3D11DeviceContext*, `rtvs` ID3D11RenderTargetView* const*, `viewports` D3D11_VIEWPORT, `rects` D3D11_RECT,
 * `buffers` ID3D11Buffer*, `dst`/`src` ID3D11Resource*, `format` a DXGI_FORMAT), entries as SQVFR_D3D11_*. Booleans
 * returned as int32_t. `other_targets`: a target bind on another immediate context than the observed one
 * (SqvfrHost::d3d11_hooks_retarget moves to it). */
typedef struct SqvfrD3D11Observers {
    uint32_t size;
    void (*targets)(void* context, uint32_t count, void* const* rtvs, void* dsv);
    void (*draw)(void* context, int32_t entry, uint32_t count, uint32_t instances);
    void (*execute)(void* context, void* list);
    int32_t (*draw_replace)(void* context, int32_t entry, const SqvfrDrawCall* call);
    void (*draw_after)(void* context, int32_t entry, uint32_t count, uint32_t instances, uint32_t start);
    int32_t (*viewports)(void* context, uint32_t count, const void* in, void* out);
    int32_t (*scissors)(void* context, uint32_t count, const void* in, void* out);
    int32_t (*constant_buffers)(void* context, int32_t pixel, uint32_t start, uint32_t count, void* const* in,
                                void** out);
    void (*unmap)(void* context, void* resource, uint32_t subresource);
    void (*resolve)(void* context, void* dst, uint32_t dstSub, void* src, uint32_t srcSub, uint32_t format);
    void (*resolved)(void* context, void* dst, uint32_t dstSub, void* src, uint32_t srcSub, uint32_t format);
    void (*other_targets)(void* context, uint32_t count, void* const* rtvs, void* dsv);
    /* Appended (ACC's API-level focus views; each with its SQVFR_D3D11_* bit). `type` a D3D11_MAP, `mapped` a
     * D3D11_MAPPED_SUBRESOURCE (after it succeeded), `box` a D3D11_BOX or null. dispatch: before Dispatch (and
     * DispatchIndirect, counts 0); dispatch_replace: 1 when the mod dispatched in the game's place; dispatch_after: after
     * either went on. draw_call_after: after any draw went on, all its arguments. clear_target / clear_depth: before
     * they go on (`rtv` / `dsv` the views). bind: a binding before it goes on (`entry` SQVFR_D3D11_*: the constant
     * buffers of a stage, `first` and `num` null without ranges; the PS/CS shader resources; ClearState with count 0
     * and items null). */
    void (*map_before)(void* context, void* resource, uint32_t subresource, uint32_t type);
    void (*map)(void* context, void* resource, uint32_t subresource, uint32_t type, const void* mapped);
    void (*update)(void* context, void* resource, uint32_t subresource, const void* box, const void* data,
                   uint32_t rowPitch, uint32_t depthPitch);
    void (*dispatch)(void* context, uint32_t x, uint32_t y, uint32_t z);
    int32_t (*dispatch_replace)(void* context, uint32_t x, uint32_t y, uint32_t z);
    void (*dispatch_after)(void* context);
    void (*draw_call_after)(void* context, const SqvfrDrawCall* call);
    void (*clear_target)(void* context, void* rtv, const float color[4]);
    void (*clear_depth)(void* context, void* dsv, uint32_t flags, float depth, uint32_t stencil);
    void (*bind)(void* context, int32_t entry, uint32_t start, uint32_t count, void* const* items, const uint32_t* first,
                 const uint32_t* num);
    /* Appended 2026-12-07 (each null unless the mod wants it; an older mod's struct ends before them). copy: a copy
     * (SQVFR_D3D11_COPY_*, its bit asked) before it goes on: nonzero when the mod did it itself (its own calls inside the
     * observer go straight on), the game's call is then not passed on; 0 lets it through. copy_after: after it went on
     * or was answered (`replaced` 1). resolve_replace: ResolveSubresource (SQVFR_D3D11_RESOLVE_SUBRESOURCE), after
     * `resolve`: nonzero when the mod resolved in the game's place (the game's call not passed on; `resolved` still
     * runs). */
    int32_t (*copy)(void* context, const SqvfrCopyCall* call);
    void (*copy_after)(void* context, const SqvfrCopyCall* call, int32_t replaced);
    int32_t (*resolve_replace)(void* context, void* dst, uint32_t dstSub, void* src, uint32_t srcSub, uint32_t format);
} SqvfrD3D11Observers;

/* A view's pixel rect in the game's target (SqvfrHost::view_rect). */
typedef struct SqvfrRect {
    uint32_t size;
    int32_t left, top, width, height;
} SqvfrRect;

/* The GPU's load: the adapter's busiest 3D or compute engine (`busy`) and this process on it (`game`), in
 * percent. `valid` 0 before the second sample or without the counters. */
typedef struct SqvfrGpuLoad {
    uint32_t size;
    int32_t valid;
    double busy, game;
} SqvfrGpuLoad;

/* A compare's numbers (SqvfrHost::compare_result; appended 2026-12-06). B / A ratios as in compare_regions' line; the
 * luminance measures linear Rec. 709 over each region as compared (A's size). Doubles; booleans none. */
typedef struct SqvfrCompareResult {
    uint32_t size;
    int32_t width, height;        /* the compared size */
    int32_t dx, dy;               /* the best alignment */
    double brightness;            /* mean luminance B / A */
    double cellMedian;            /* median of the 16 x 16 cells' B / A */
    double differingPct;          /* cells off the brightness ratio by more than `tolerance`, percent */
    double tolerance;             /* 0.10 */
    double meanA, meanB;          /* luminance means */
    double p10A, p50A, p90A;      /* A's luminance percentiles */
    double p10B, p50B, p90B;      /* B's */
} SqvfrCompareResult;

/* What NVAPI's multi-view supports on a device (SqvfrHost::nvapi_query). */
typedef struct SqvfrNvapiSupport {
    uint32_t size;
    int32_t loaded, singlePassStereo, xyzw, multiView;
    int32_t status;
} SqvfrNvapiSupport;

/* SqvfrHost::multi_view_shaders_option */
enum {
    SQVFR_MVS_POSITION_TWINS = 0,  /* mvr_probe_position_twins */
    SQVFR_MVS_OWN_PIXEL_LOADS = 1, /* mvr_probe_own_pixel_loads */
    SQVFR_MVS_TINT_ROWS = 2,       /* mvr_probe_tint_rows */
    SQVFR_MVS_CB_ROWS = 3,         /* mvr_probe_cb_rows */
    /* Appended 2026-12-06 (an older core ignores it: no pixel twins). Off by default. On (before the game makes its
     * pixel shaders): every pixel shader that reads SV_Position carries its pixel-position twin
     * (mod_multi_view.hpp kMultiViewPixelPositionTwin), which reads the remap at the pixel slot
     * (multi_view_shaders_slots; 12 by default). */
    SQVFR_MVS_PIXEL_POSITION_TWINS = 4,
    /* Appended 2026-12-06 (an older core ignores it: the hooks go at the first xrCreateSession as before). Off by
     * default. On (before multi_view_shaders_install): D3D11's device creation stays hooked past xrCreateSession for
     * the process's life, for a game that makes the device it renders with after its first OpenXR session (Assetto
     * Corsa through OpenComposite), so that device's shaders are seen from its creation. Before the first session every
     * device is hooked as always; after it, only a device made by the game's own code (a module in the game's folder
     * that is no OpenXR runtime, API layer or OpenVR shim): the runtime's devices are left alone. */
    SQVFR_MVS_KEEP_DEVICE_HOOKS = 5,
    /* Appended 2026-12-06 (an older core ignores it: no such twins). Off by default. On (before the game makes its pixel
     * shaders): every pixel shader that asks a multisampled texture its size (resinfo on a Texture2DMS: GetDimensions)
     * carries its MS-dims twin (mod_multi_view.hpp kMultiViewMsDimsTwin), which reads those sizes from the pixel slot's
     * constant buffer instead (MultiViewPixelConstants), for a texture widened by texture_widen whose reader must see
     * the size the game asked for. Shaders without that pattern get none. */
    SQVFR_MVS_MS_DIMS_TWINS = 6,
    /* Appended 2026-12-07 (an older core ignores it: such a device is seen only from its session, hooked late). Off by
     * default. On (before multi_view_shaders_install), for a game that makes its D3D11 device before the layer is loaded
     * (Assetto Corsa: its device first, then OpenVR -> OpenComposite -> OpenXR), whose creation no hook can see: at the
     * install the service hooks D3D11's own CreateInputLayout, CreateVertexShader, CreatePixelShader, CreateTexture2D and
     * CreateTexture2D1 (once, for the process's life), and the game's existing device is adopted at its first such call
     * made by the game's own code (a module in the game's folder that is no OpenXR runtime, API layer or OpenVR shim, as
     * with SQVFR_MVS_KEEP_DEVICE_HOOKS): from then on its shaders get their twins and its textures the texture_widen rule,
     * as on a device hooked at its creation. Calls by the runtime, other tools or Sim-QVFR on devices not adopted go
     * straight on. Shaders and textures made on it before that first call aren't seen. Use with
     * SQVFR_MVS_KEEP_DEVICE_HOOKS. */
    SQVFR_MVS_ADOPT_EXISTING_DEVICE = 7,
    /* Appended 2026-12-07 (an older core ignores it: no shader carries the mark, SQVFR_MVS_COUNT_SHADERS_MARKED_SEEN
     * answers 0). Off by default. On (before the game makes its shaders): every vertex and pixel shader whose creation
     * the service examines (on a device hooked at its creation, hooked late or adopted) carries the mark
     * mod_multi_view.hpp kMultiViewShaderSeen, so a mod can tell a shader the service saw made from one made before it
     * hooked or adopted the device (whose twins and marks it can't have). The service's own twins don't carry it. */
    SQVFR_MVS_MARK_SEEN = 8,
    /* Appended 2026-12-08 (an older core ignores it: nothing written). Off by default; a developer's diagnostic. On
     * (before the game makes its shaders): every vertex and pixel shader whose creation the service examines has its
     * bytecode written once to <captures_dir>\shaders\vs-<hash>.dxbc or ps-<hash>.dxbc (<hash> the 16 hex digits the
     * service's log names shaders by, mod_multi_view.hpp MultiViewShaderIdentity::hash; at most 4096 files a process; a
     * file already there is left as it is; a failed write is skipped). SQVFR_MVS_COUNT_SHADERS_DUMPED counts them. */
    SQVFR_MVS_DUMP_SHADERS = 9,
    /* Appended 2026-12-08 (an older core ignores it: no such twins). Off by default. On (before the game makes its pixel
     * shaders): every pixel shader that samples a texture it declares as a plain Texture2D is marked with those registers
     * (mod_multi_view.hpp kMultiViewSampleScaleRegisters) and carries its sample-scale twin (kMultiViewSampleScaleTwin),
     * which scales each such address by its register's row of the pixel slot's constant buffer
     * (MultiViewPixelConstantsScaled), for a widened multisampled texture bound where the shader declares a Texture2D. */
    SQVFR_MVS_SAMPLE_SCALE_TWINS = 10,
    /* Appended 2026-12-08 (an older core ignores it: no record). Off by default. On (before the game makes its shaders):
     * every vertex and pixel shader whose creation the service examines carries the texture registers its bytecode
     * declares (mod_multi_view.hpp kMultiViewShaderResources). */
    SQVFR_MVS_SHADER_RESOURCES = 11,
    /* Appended 2026-12-08 (an older core ignores it: no echo; SQVFR_MVS_COUNT_INPUT_ECHOES answers 0). Off by default.
     * On (before the game makes its vertex shaders): every vertex shader whose creation the service examines carries
     * what an input-echo probe needs (mod_multi_view.hpp kMultiViewInputEchoStride, kMultiViewInputEcho,
     * kMultiViewInputEchoStreamOut): a mod can measure whether a draw through an input layout made before the device was
     * seen (no kMultiViewLayoutKind) reads per-instance data. Two more small shader objects a vertex shader. */
    SQVFR_MVS_INPUT_ECHO = 12
};
enum { SQVFR_MVS_BACKEND_NONE = 0, SQVFR_MVS_BACKEND_NVAPI = 1, SQVFR_MVS_BACKEND_INSTANCED = 2 };
/* SqvfrHost::multi_view_shaders_count: the service's flags and counters. */
enum {
    SQVFR_MVS_COUNT_USABLE = 0,                  /* mvr_probe_usable (0/1) */
    SQVFR_MVS_COUNT_INSTANCED = 1,               /* mvr_probe_instanced (0/1) */
    SQVFR_MVS_COUNT_INSTANCED_LAYOUTS = 2,       /* mvr_probe_instanced_layouts */
    SQVFR_MVS_COUNT_LAYOUTS_TO_CHECK = 3,        /* mvr_probe_layouts_to_check (0/1) */
    SQVFR_MVS_COUNT_LAYOUT_GENERATION = 4,       /* mvr_probe_layout_generation */
    SQVFR_MVS_COUNT_SHADER_GENERATION = 5,       /* mvr_shader_generation */
    SQVFR_MVS_COUNT_PIXEL_SHADER_GENERATION = 6, /* mvr_pixel_shader_generation */
    SQVFR_MVS_COUNT_PIXEL_POSITION_TWINS = 7,    /* appended 2026-12-06: pixel shaders given a pixel-position twin */
    /* Appended 2026-12-06 (an older core answers 0): */
    SQVFR_MVS_COUNT_TEXTURES_WIDENED = 8,        /* textures texture_widen's rule widened (the process's) */
    SQVFR_MVS_COUNT_WIDENED_EXTRA_BYTES = 9,     /* their extra memory, bytes (formats the core doesn't know count 0) */
    SQVFR_MVS_COUNT_MS_DIMS_TWINS = 10,          /* pixel shaders given an MS-dims twin (SQVFR_MVS_MS_DIMS_TWINS) */
    SQVFR_MVS_COUNT_MS_DIMS_SHADERS = 11,        /* pixel shaders seen with that pattern (kMultiViewMsDimsRegisters) */
    /* Appended 2026-12-07 (an older core answers 0): the last session's device (multi_view_shaders_device) */
    SQVFR_MVS_COUNT_SESSION_DEVICE = 12,         /* how it was seen: SQVFR_MVS_DEVICE_* (0: none known) */
    SQVFR_MVS_COUNT_SESSION_DEVICE_QPC = 13,     /* when it was hooked or adopted (QueryPerformanceCounter ticks) */
    SQVFR_MVS_COUNT_SESSION_VERTEX_SHADERS = 14, /* its vertex shaders seen since then */
    SQVFR_MVS_COUNT_SESSION_PIXEL_SHADERS = 15,  /* its pixel shaders seen since then */
    SQVFR_MVS_COUNT_SESSION_INPUT_LAYOUTS = 16,  /* its input layouts seen since then */
    SQVFR_MVS_COUNT_SESSION_TEXTURES = 17,       /* its CreateTexture2D(1) calls seen since then (while a rule was set) */
    SQVFR_MVS_COUNT_FIRST_WIDEN_MATCH_QPC = 18,  /* when texture_widen's rule first matched a creation (ticks; 0: never) */
    SQVFR_MVS_COUNT_ADOPTION = 19,               /* SQVFR_MVS_ADOPT_EXISTING_DEVICE: 0 not asked, 1 hooks in, 2 refused */
    SQVFR_MVS_COUNT_ADOPTION_PATCHED_ENTRIES = 20, /* d3d11 vtable entries another hooker had overwritten (of 5) */
    /* Appended 2026-12-07 (an older core answers 0) */
    SQVFR_MVS_COUNT_SHADERS_MARKED_SEEN = 21, /* shaders given kMultiViewShaderSeen (SQVFR_MVS_MARK_SEEN; the process's) */
    /* Appended 2026-12-07 (an older core answers 0): texture_widen's reportAskedDesc at the function level. At the rule's
     * first widened creation d3d11's own ID3D11Texture2D::GetDesc / ID3D11Texture2D1::GetDesc1 functions are hooked (for
     * the process's life; never without reportAskedDesc), so a widened texture answers the asked size however GetDesc is
     * reached; each caller reaching the function past the texture's own vtable entry is said once in the core's log. */
    SQVFR_MVS_COUNT_GETDESC_FUNCTION_HOOK = 22,  /* 0 not asked yet, 1 hooked, 2 refused (the core's log says why) */
    SQVFR_MVS_COUNT_GETDESC_THROUGH_VTABLE = 23, /* GetDesc(1) calls on widened textures through their own vtable entry */
    SQVFR_MVS_COUNT_GETDESC_PAST_VTABLE = 24,    /* those that reached d3d11's function another way (answered asked) */
    /* Appended 2026-12-08 (an older core answers 0) */
    SQVFR_MVS_COUNT_SHADERS_DUMPED = 25,         /* bytecode files written (SQVFR_MVS_DUMP_SHADERS; the process's) */
    /* Appended 2026-12-08 (an older core answers 0) */
    SQVFR_MVS_COUNT_SAMPLE_SCALE_TWINS = 26,     /* pixel shaders given a sample-scale twin (SQVFR_MVS_SAMPLE_SCALE_TWINS) */
    SQVFR_MVS_COUNT_SAMPLE_SCALE_SHADERS = 27,   /* pixel shaders seen sampling a Texture2D (kMultiViewSampleScaleRegisters) */
    SQVFR_MVS_COUNT_SHADER_RESOURCES = 28,       /* shaders given kMultiViewShaderResources (SQVFR_MVS_SHADER_RESOURCES) */
    /* Appended 2026-12-08 (an older core answers 0) */
    SQVFR_MVS_COUNT_INPUT_ECHOES = 29            /* vertex shaders given kMultiViewInputEchoStride (SQVFR_MVS_INPUT_ECHO) */
};
/* SQVFR_MVS_COUNT_SESSION_DEVICE's answers (appended 2026-12-07) */
enum {
    SQVFR_MVS_DEVICE_NONE = 0,
    SQVFR_MVS_DEVICE_HOOKED_AT_CREATION = 1,
    SQVFR_MVS_DEVICE_HOOKED_LATE = 2, /* at its session: what was made on it before isn't seen */
    SQVFR_MVS_DEVICE_ADOPTED = 3      /* SQVFR_MVS_ADOPT_EXISTING_DEVICE: at the game's first call on it */
};

/* SqvfrHost::texture_widen's rule (appended 2026-12-06; sized: a side reads only what `size` covers). A creation of a
 * texture (ID3D11Device::CreateTexture2D / ID3D11Device3::CreateTexture2D1) on a device the multi-view shader service
 * hooked matches when it has at least `minSamples` samples, is exactly `width` x `height` (0, 0: the eye size the core
 * last offered the game, SqvfrMod::views_offered), one array layer and one mip level, and has any of `bindAny`'s
 * D3D11_BIND_* bits; it is then made `extraWidth` wider and `extraHeight` taller (past 16384, or refused by D3D11: made as
 * asked, logged). The core's own creations and the mod's pass as asked. */
typedef struct SqvfrTextureWidenRule {
    uint32_t size;
    uint32_t minSamples;      /* 2: multisampled only */
    uint32_t width, height;   /* the exact size asked that is widened; 0, 0: the size last offered (views_offered) */
    uint32_t bindAny;         /* D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL; 0xFFFFFFFF: any bind flags (a
                                 multisampled texture always has some: D3D11 refuses one with none) */
    uint32_t extraWidth, extraHeight; /* pixels added */
    int32_t reportAskedDesc;  /* 1: GetDesc / GetDesc1 on a widened texture answer the size the game asked for (through
                                 its vtable and, from 2026-12-07, at d3d11's functions: SQVFR_MVS_COUNT_GETDESC_*) */
} SqvfrTextureWidenRule;

/* The D3D12 multi-view service (SqvfrHost::d3d12_multiview; appended to ABI 1 2026-12-20): a D3D12 game's own
 * single-pass stereo draws (one draw, both eyes: SV_InstanceID & 1 written to SV_ViewportArrayIndex, two viewports side
 * by side in one double-wide target) also draw the two focus views, with no replay of the game's work. The core makes
 * the game's eye-atlas render and depth textures with a second array slice (the game's views still address slice 0),
 * appends a root constant buffer (b0 space999) to its root signatures, makes a twin of each pipeline with a stereo
 * vertex shader (its shaders rewritten by their signatures: the focus pass remapped into slice 1, the pixel shader's
 * SV_Position mapped back to its eye's pixels) and, in a stereo pass, draws each draw under a twin as one draw of twice
 * the instances (instance bit 0: the focus views), an ExecuteIndirect from a copy of its arguments with each
 * InstanceCount doubled.
 * All sized (append-only). Nothing of it runs for a mod that doesn't call `early`. */
typedef struct SqvfrD3D12MultiViewStart {
    uint32_t size;
    uint32_t eyeWidth, eyeHeight; /* one eye of the game's double-wide target; 0, 0: the size the core last offered the
                                     game (SqvfrMod::views_offered), read at each creation */
    int32_t debugImage; /* 1: debug_image answers (the focus views from the game's scene colour, before its post) */
    /* A/B switches for a test run (0, the default, keeps each on): */
    int32_t noSecondDraw; /* 1: no focus views drawn: draws as the game made them (rooms, root signatures and twins as
                             usual) */
    int32_t noBind;       /* 1: the room never bound (no both-slice views, no four viewports) */
    int32_t census;       /* 1: each second, the stereo passes' draws without a twin by pipeline, logged */
    /* Bisect switches (0, the default, keeps each on): */
    int32_t noRooms; /* 1: no second slices (no GetDesc narrowing, no view conversion, nothing bound) */
    int32_t noRoot;  /* 1: no root signature appended (so no twins) */
    /* Appended to ABI 1 (2026-12-15): twins are made from the game's pipeline creations on (cache hits first), on
     * `twinThreads` threads of the core's (0: 3) below normal priority. 1 in twinsAfterFirstFrame: from the game's first
     * frame on, on one thread (an A/B of the launch time). */
    int32_t twinsAfterFirstFrame;
    uint32_t twinThreads;
    /* Appended to ABI 1 (2026-12-15): the stages a mod opts into (SQVFR_MV12_STAGE_*; 0, and a mod built before it:
     * none, the focus views from the stereo passes only). POST: the game's full-screen post passes and compute passes
     * whose outputs are all room textures made again on slice 1 (their room reads through slice 1's views, veils
     * resampled per focus box); debug_image then answers slice 1 of the game's final room output (debugImage 1 keeps
     * the scene colour, tonemapped). PER_EYE: the game's per-eye draws into the room targets (one viewport over one
     * eye) made again into that eye's focus view by per-eye twins. DLSS: the mod upscales the focus views itself
     * (focus_source, focus_hand_back, SqvfrD3D12MultiViewFrame::focusShift); needs POST. */
    uint32_t stages;
    /* Appended to ABI 1 (2026-12-17): SQVFR_FOCUS_AA_AUTO, the core anti-aliases each focus view itself (focus_aa) where
     * the game copies its upscaler's output for an eye back into a room texture, from the inputs that list copied out
     * of room textures for that eye, with these flags (SQVFR_FOCUS_AA_HDR, _DEPTH_INVERTED) and the jitter read from
     * the stereo vertex shader's two projections; only with the player's [experiment] focus_aa=1. 0 (and a mod built
     * before it): none. */
    int32_t focusAa;
    /* Appended to ABI 1 (2026-12-17): the game's vectors (the upscaler's input focus_aa reads) times this are eye render
     * pixels, to where the texel was (the scale the game hands its own upscaler; 0, NaN, and a mod built before it:
     * 1). */
    float focusAaMotionScale[2];
    /* Appended to ABI 1 (2026-12-17): 1, focus screen masks: the core finds a screen-space mask's producer by structure
     * (a per-eye full-screen pass that rebuilds positions from depth read at TEXCOORD x k + c), makes it again per eye
     * into the focus view, and points the focus views' reads of that mask (at SV_Position / k through a bindless index
     * held in a constant buffer) at it; needs stages POST and PER_EYE. Only with the player's [experiment]
     * focus_screen_masks=1. 0 (and a mod built before it): none, the focus views read the eye's masks. */
    int32_t screenMasks;
    /* Appended to ABI 1 (2026-12-18): 1, lower periphery texture detail: the core's twins' pixel shaders add a per-view
     * mip bias to their implicit-LOD texture samples (Sample, SampleBias, SampleGrad; never SampleLevel, comparisons,
     * loads or gathers) and split lists draw the eyes by the focus-flag twin, so the eyes can sample coarser mips than
     * the focus views. The bias is the player's ([quad] periphery_detail_lower, periphery_detail_mips; live), 0 until
     * set: drawn as the game. The core's [experiment] ace_multiview_periphery_mip=0 takes it out. 0 (and a mod built
     * before it): none, the twins sample as the game's shaders. */
    int32_t peripheryMip;
    /* Appended to ABI 1 (2026-12-19): 1, a pass that sets two side-by-side viewports each a quarter of its room
     * target's width (a game's own half-resolution stereo pair into a full-width target, such as a per-pixel flags pass
     * its transparency composite then reads at the pixel) has them, and its scissors, widened to the target's halves
     * before the core binds its four views. 0 (and a mod built before it): such a pair is taken as it is. */
    int32_t widenQuarterStereo;
    /* Appended to ABI 1 (2026-12-20): 1, the core supplies frame generation's inputs (SqvfrD3D12MultiView::
     * framegen_view): the eyes' from what the mod's focus_aa_after_upscaler names at the game's upscaler call (its
     * vectors, depth and reactive mask, copied there), the focus views' from focus_aa. Needs stage POST and focusAa
     * SQVFR_FOCUS_AA_AUTO (the log says when it stays off). 0 (and a mod built before it): none. */
    int32_t framegen;
} SqvfrD3D12MultiViewStart;
enum { SQVFR_MV12_STAGE_POST = 1, SQVFR_MV12_STAGE_PER_EYE = 2, SQVFR_MV12_STAGE_DLSS = 4 };

/* The focus views for the frames recorded from now on (each xrEndFrame). */
typedef struct SqvfrD3D12MultiViewFrame {
    uint32_t size;
    double box, boxY;     /* the focus box's half extent in each eye's NDC (boxY 0: as box) */
    float centre[2][2];   /* each eye's box centre in its NDC (x right, y up) */
    double scale, scaleY; /* focus pixels per eye pixel each way (scaleY 0: as scale); capped by the room (logged) */
    /* Appended to ABI 1 (2026-12-15): 1: `centre` is each box's centre off its eye's forward axis, as
     * SqvfrFocusImages::set_gaze gives it and the core composes a focus image (SqvfrFocusImage::offset); the core places
     * it with the FOV the game's views were located with. 0 (or not given): in the eye's NDC, as above. */
    int32_t centreOffAxis;
    /* Appended to ABI 1 (2026-12-15), stage SQVFR_MV12_STAGE_DLSS: a sub-pixel shift of each focus view's geometry in
     * the focus pass, in focus pixels (x right, y down): the mod's own jitter for its focus views' upscaler in place of
     * the eye's (0, and a mod built before it: none). */
    float focusShift[2][2];
} SqvfrD3D12MultiViewFrame;

/* Stage SQVFR_MV12_STAGE_DLSS (appended to ABI 1, 2026-12-15): where a texture the game hands its upscaler has its
 * focus views (SqvfrD3D12MultiView::focus_source). */
typedef struct SqvfrD3D12MultiViewSource {
    uint32_t size;
    void* room;           /* the room texture (ID3D12Resource*) whose second array slice holds them */
    uint32_t subresource; /* that slice's mip 0 */
    int32_t state;        /* its D3D12_RESOURCE_STATES in the list as the game's barriers left it (0: not seen) */
    int32_t how;          /* 1 the texture itself, 2 copied from the room texture, 3 made by a pass that read it,
                             4 the only single-sample room texture of its format */
    uint32_t rect[2][4];  /* each focus view's x, y, width, height in that slice (the frame being recorded) */
    float density[2];     /* focus pixels per eye pixel, x and y: the eye's jitter and motion vectors scale by it */
    int32_t format;       /* the room texture's DXGI_FORMAT */
    /* Appended to ABI 1 (2026-12-15): where `state` came from: 1 the list's own barriers, 2 the list closed last that
     * moved the room texture (the list given doesn't move it), 0 not known (`state` 0: copy nothing). */
    int32_t stateFrom;
} SqvfrD3D12MultiViewSource;

/* Appended to ABI 1 (2026-12-17): one focus view's temporal anti-aliasing by the core (SqvfrD3D12MultiView::focus_aa):
 * FSR (AMD's FidelityFX upscaler at 1x, the game's own size) on the focus view `eye` of the textures the game hands its
 * own temporal AA or upscaler for that eye, the result put into slice 1 of the room texture where the game's output for
 * that eye goes (as focus_hand_back). A field beyond `size` takes its default. */
typedef struct SqvfrFocusAaInputs {
    uint32_t size;
    void* list;       /* the ID3D12GraphicsCommandList* the work is recorded on */
    int32_t eye;      /* 0 left, 1 right */
    void* colour;     /* ID3D12Resource*s the game hands its temporal AA / upscaler for that eye: each traced to its */
    void* depth;      /* focus views as focus_source traces them (the depth as a colour texture, R32F or alike) */
    void* motion;     /* the game's motion vectors (two channels) */
    void* gameOutput; /* where the game's AA output for that eye goes (focus_hand_back's gameOutput) */
    float jitter[2];  /* the eye's projection jitter this frame, in eye render pixels (0, 0: none) */
    float motionScale[2]; /* the game's vectors times this are eye render pixels to where the texel was (0: 1) */
    int32_t flags;        /* SQVFR_FOCUS_AA_* */
    float frameMs;        /* since the last frame (0: 11.1) */
    float cameraNear, cameraFar, fovY; /* metres, radians (0: 0.1, 10000, 1.5) */
    /* Appended to ABI 1 (2026-12-17): the game's exposure texture (1x1) its upscaler reads, or null. The core copies
     * it for the mod's upscaler (SqvfrFocusUpscale::exposure) where its state is exact (focus_aa_after_upscaler). */
    void* exposure;
    /* Appended to ABI 1 (2026-12-20), with SqvfrD3D12MultiViewStart::framegen (focus_aa_after_upscaler only): the
     * game's reactive mask for that eye (ID3D12Resource*, one channel, the upscaler's "bias current colour" mask; null:
     * none), how frame generation reads its bits (SqvfrFramegenView::reactiveBits), and each input's eye region base
     * in its texture, x then y: [0] depth, [1] motion, [2] reactive (the upscaler's subrect bases). A mod built before
     * them: no mask, and each base x = eye x the eye's width when the texture holds both eyes side by side, else 0. */
    void* reactive;
    int32_t reactiveBits;
    uint32_t inputBase[3][2];
    /* Appended to ABI 1 (2026-12-20), with the fields above: the inputs' region size, width then height (the
     * upscaler's render subrect: smaller than the eye in an upscaling mode). 0, and a mod built before it: the eye's. */
    uint32_t inputSize[2];
} SqvfrFocusAaInputs;
enum {
    SQVFR_FOCUS_AA_HDR = 1,            /* linear HDR colour (FSR's own exposure); else 0..1 */
    SQVFR_FOCUS_AA_DEPTH_INVERTED = 2, /* 1 near, 0 far */
    SQVFR_FOCUS_AA_RESET = 4,          /* the game dropped its own history this frame (a cut) */
    SQVFR_FOCUS_AA_AUTO = 8,           /* SqvfrD3D12MultiViewStart::focusAa: the core triggers it itself */
    /* Appended to ABI 1 (2026-12-17), SqvfrD3D12MultiViewStart::focusAa: the mod's own upscaler (set_focus_upscaler)
     * in place of FSR, FSR its fallback; exact states only: a room texture's state carried from a closed list, or a
     * hand-back that would wait for a later list, is refused (the log says so). */
    SQVFR_FOCUS_AA_MOD_UPSCALER = 16
};

/* Appended to ABI 1 (2026-12-17): one focus view for the mod's upscaler (SqvfrD3D12MultiView::set_focus_upscaler),
 * recorded on `list` inside focus_aa: the core's own-calls scope (the mod's D3D12 calls there pass the core's hooks as
 * they are) and its lock (one at a time). Inputs are the core's copies of the focus view in
 * D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE (the vectors RG16F, in focus pixels, towards the frame before, the
 * box's move in: a scale of 1); the output is the core's, in D3D12_RESOURCE_STATE_UNORDERED_ACCESS: leave it so. */
typedef struct SqvfrFocusUpscale {
    uint32_t size;
    void* list;   /* ID3D12GraphicsCommandList* */
    int32_t eye;  /* 0 left, 1 right */
    void* colour; /* ID3D12Resource*s, width x height */
    void* depth;
    void* motion;
    void* output;
    uint32_t width, height;
    float density[2]; /* focus pixels per eye pixel */
    float jitter[2];  /* the eye's projection jitter x density (focus pixels) */
    int32_t reset;    /* 1: no history this frame */
    /* Appended to ABI 1 (2026-12-17): the game's list the trigger was seen on (identity only). The core may record
     * the work on a list of its own submitted right before that one (`list` then differs): match the game's own
     * calls of that frame against this. */
    void* gameList;
    /* Appended to ABI 1 (2026-12-17): the core's 1x1 copy of the game's exposure
     * (SqvfrFocusAaInputs::exposure), a shader resource; null when the game gave none, or when its state wasn't exact
     * where the copy was recorded (exposureWanted 1 then: decline rather than guess one). */
    void* exposure;
    int32_t exposureWanted;
} SqvfrFocusUpscale;
/* 1: `output` upscaled; 0: FSR does this one. */
typedef int32_t (*SqvfrFocusUpscaleFn)(void* context, const SqvfrFocusUpscale* in);

struct SqvfrFramegenView; /* (below: frame generation's structs, named by the table's framegen entries) */
struct SqvfrFramegenCaps;
typedef struct SqvfrD3D12MultiView {
    uint32_t size; /* sizeof as the core was built */
    /* xrCreateInstance, before the game makes its device (call it before other D3D12 hooks of the mod: the game's own
     * root signatures then reach those as the game made them). 1 on, 0 off (the log says why). */
    int32_t (*early)(const SqvfrD3D12MultiViewStart* start);
    /* xrCreateSession: `device` an ID3D12Device*, `queue` the ID3D12CommandQueue* that presents. */
    int32_t (*session)(void* device, void* queue);
    void (*frame)(const SqvfrD3D12MultiViewFrame* frame);
    /* The debug image (both focus views side by side) as a SqvfrFocusImage's image and state (box and offset left to
     * the caller), its work recorded on the queue now. 0: none yet. */
    int32_t (*debug_image)(void** image, int32_t* state);
    /* What it did since the process started (SQVFR_MV12_*); 0 for a counter this core doesn't know. */
    uint64_t (*count)(uint32_t which);
    /* Appended to ABI 1 (2026-12-15): the frame the image debug_image last answered was drawn with (box, boxY and
     * centre as that frame's `frame` gave them): hand these to the compositor with that image (SqvfrFocusImage's box,
     * boxY and offset), not the latest frame's. 0: none yet. */
    int32_t (*debug_frame)(SqvfrD3D12MultiViewFrame* out);
    /* Appended to ABI 1 (2026-12-15): the serial of the image debug_image last answered (SqvfrFocusImage::serial):
     * it changes only when the game's passes copied new focus views. 0: none yet. */
    uint64_t (*debug_serial)(void);
    /* Appended to ABI 1 (2026-12-15), stage SQVFR_MV12_STAGE_DLSS: a mod that upscales the focus views itself (the
     * game's upscaler can't read a second array slice). focus_source: `resource` (an input the game hands its upscaler)
     * traced to its focus views, `list` the game's command list (ID3D12GraphicsCommandList*); 1 found. focus_hand_back:
     * the mod's upscaled focus view `eye` (`ours`, an ID3D12Resource* in D3D12_RESOURCE_STATES `oursState`) put into
     * slice 1 of the room texture the game's upscaler output `gameOutput` goes to: 1 now (it is a room texture), 2
     * pending (within two frames): read in place of `gameOutput` by the game's next pass over that eye that the core
     * makes again on slice 1, else copied after the game's copy or pass that moves `gameOutput` into a room texture;
     * 0 refused. The core holds a reference to `ours` while it is pending; the mod keeps `ours` alive (and unchanged)
     * until the list the copy is recorded in has run: a texture it replaces is released only frames later. */
    int32_t (*focus_source)(void* list, void* resource, SqvfrD3D12MultiViewSource* out);
    int32_t (*focus_hand_back)(void* list, void* gameOutput, int32_t eye, void* ours, int32_t oursState);
    /* Appended to ABI 1 (2026-12-15), stage SQVFR_MV12_STAGE_DLSS: focus view `eye` of `source` (focus_source's
     * answer) copied out of slice 1 into the mod's `ours` (an ID3D12Resource* in `oursState`, put back after) at 0,0, on
     * `list`: the core moves slice 1 from its state and back, and copies a depth-stencil room texture whole into a
     * stage of its own first (D3D12 copies those only whole). 1 copied, 2 copied through the stage, 0 refused (the
     * log says why: slice 1's state not known, a format that doesn't copy). */
    int32_t (*focus_copy)(void* list, const SqvfrD3D12MultiViewSource* source, int32_t eye, void* ours,
                          int32_t oursState);
    /* Appended to ABI 1 (2026-12-17): the focus view `in->eye` anti-aliased by the core (SqvfrFocusAaInputs), recorded
     * on `in->list`: 1 handed back now, 2 pending (as focus_hand_back), 0 not done (the log says why; off unless the
     * player's [experiment] focus_aa=1). The core sets its own descriptor heaps, compute root signature and pipeline
     * on the list (FSR's too): set yours again before your next draw or dispatch there, as after an NGX evaluation. */
    int32_t (*focus_aa)(const SqvfrFocusAaInputs* in);
    /* Appended to ABI 1 (2026-12-17): the mod's upscaler for focus_aa (used only with SQVFR_FOCUS_AA_MOD_UPSCALER in
     * its start; null removes it): 1 set. Called on the game's render threads, the core's lock held. */
    int32_t (*set_focus_upscaler)(SqvfrFocusUpscaleFn fn, void* context);
    /* Appended to ABI 1 (2026-12-17): the state `list`'s own barriers recorded so far left `resource`'s `subresource`
     * in (an all-subresources barrier counts): 1 and *state set, 0 when none named it (never a state carried from
     * another list). Only while stage SQVFR_MV12_STAGE_POST runs (it follows the barriers); 0 otherwise. */
    int32_t (*list_state)(void* list, void* resource, uint32_t subresource, int32_t* state);
    /* Appended to ABI 1 (2026-12-17), with SQVFR_FOCUS_AA_AUTO: the game's upscaler call for `in->eye` just recorded on
     * `in->list` (call it from your observer after that call returned, on the thread recording the list): the core
     * runs focus_aa before the next draw the game records on that list (never at its barriers, heap or root signature
     * changes, dispatches or copies, which a wrapper such as Streamline records before its own call returns; a list
     * that closes with no draw after it: declined that frame, logged), its result into
     * slice 1 of `in->gameOutput` when that is a room texture, else of the room texture the colour input came from.
     * Once per eye and list; the jitter is the core's own. 1 armed, 0 not. */
    int32_t (*focus_aa_after_upscaler)(const SqvfrFocusAaInputs* in);
    /* Appended to ABI 1 (2026-12-20), with SqvfrD3D12MultiViewStart::framegen: frame generation's inputs as the core
     * supplies them, for a mod's own framegen_view and framegen_caps to answer with (or the core answers them for a
     * mod whose own report no vectors). framegen_view: view 0-1 the eyes, 2-3 the focus views; api 1, the textures
     * the core's (a ring of 3 per view) in D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE; 1 answered, 0 nothing
     * copied for that view. framegen_caps: what it can answer now. */
    int32_t (*framegen_view)(int32_t view, struct SqvfrFramegenView* out);
    void (*framegen_caps)(struct SqvfrFramegenCaps* out);
} SqvfrD3D12MultiView;

enum {
    SQVFR_MV12_ROOTS_APPENDED = 0,
    SQVFR_MV12_ROOTS_REFUSED = 1,
    SQVFR_MV12_ROOM_TEXTURES = 2,
    SQVFR_MV12_TWINS_MADE = 3,
    SQVFR_MV12_TWINS_REFUSED = 4,
    SQVFR_MV12_TWINS_FROM_CACHE = 5,
    SQVFR_MV12_STEREO_PASSES = 6,
    SQVFR_MV12_DOUBLED_DRAWS = 7,
    SQVFR_MV12_DOUBLED_INDIRECT = 8,
    SQVFR_MV12_PER_EYE_DRAWS = 9,
    SQVFR_MV12_STEREO_DRAWS_NO_TWIN = 10,
    SQVFR_MV12_COPIES_NARROWED = 11,
    SQVFR_MV12_SLICE_CLEARS = 12,
    SQVFR_MV12_VIEW_SLOTS_FULL = 13,
    SQVFR_MV12_FAIL_SAFE = 14,
    SQVFR_MV12_BARRIERS_MIRRORED = 15,
    SQVFR_MV12_TWINS_DROPPED = 16,
    SQVFR_MV12_ROOMS_DROPPED = 17,
    SQVFR_MV12_TWIN_BINDS = 18,
    SQVFR_MV12_NO_TWIN_NOT_STEREO_VS = 19,
    SQVFR_MV12_NO_TWIN_ROOT_REFUSED = 20,
    SQVFR_MV12_NO_TWIN_NEVER_SEEN = 21,
    SQVFR_MV12_NO_TWIN_PENDING = 22,
    SQVFR_MV12_NO_TWIN_REFUSED = 23,
    SQVFR_MV12_LIBRARY_HITS = 24,
    SQVFR_MV12_LIBRARY_MISSES = 25,
    SQVFR_MV12_PIPELINES_MADE = 26,
    SQVFR_MV12_DEBUG_PASSES_ENDED = 27,
    SQVFR_MV12_CACHED_GIVEN = 28,
    SQVFR_MV12_CACHED_REFUSED = 29,
    /* Appended to ABI 1 (2026-12-15): frames whose focus views were held back (the stereo passes' draws still waiting
     * for twins: debug_image answered nothing, the eyes went out without focus views). */
    SQVFR_MV12_FRAMES_HELD = 30,
    /* Appended to ABI 1 (2026-12-15): region copies between two room textures made for slice 1 too. */
    SQVFR_MV12_SLICE_COPIES = 31,
    /* Appended to ABI 1 (2026-12-15), stage SQVFR_MV12_STAGE_POST: full-screen draws and dispatches made again on
     * slice 1, passes into room textures kept single, veils resampled, passes left single for want of heap-tail slots,
     * copies of the game's final output's focus views (the focus image). */
    SQVFR_MV12_POST_DRAWS = 32,
    SQVFR_MV12_POST_DISPATCHES = 33,
    SQVFR_MV12_POST_SINGLE = 34,
    SQVFR_MV12_VEILS_RESAMPLED = 35,
    SQVFR_MV12_POST_RING_FULL = 36,
    SQVFR_MV12_FINAL_COPIES = 37,
    /* Appended to ABI 1 (2026-12-15), stage SQVFR_MV12_STAGE_PER_EYE: per-eye draws made again into their eye's focus
     * view, per-eye draws still waiting for (or refused) their per-eye twin, per-eye twins made. */
    SQVFR_MV12_PER_EYE_DOUBLED = 38,
    SQVFR_MV12_PER_EYE_WAITING = 39,
    SQVFR_MV12_PER_EYE_TWINS = 40,
    /* Appended to ABI 1 (2026-12-15), stage SQVFR_MV12_STAGE_POST: resolves between two room textures made for slice 1
     * too (the game's MSAA resolve before its post). */
    SQVFR_MV12_SLICE_RESOLVES = 41,
    /* Appended to ABI 1 (2026-12-15), stage SQVFR_MV12_STAGE_DLSS: upscaler inputs traced to their room texture, focus
     * outputs handed back into slice 1, hand-backs dropped. */
    SQVFR_MV12_FOCUS_SOURCES = 42,
    SQVFR_MV12_HAND_BACKS = 43,
    SQVFR_MV12_HAND_BACKS_DROPPED = 44,
    /* Appended to ABI 1 (2026-12-15): per-eye draws kept eye only (their shaders or root signature write a UAV); veil
     * textures made and retired; hand-backs read in place of the game's output by the pass made again; slice probes
     * read and failed (stage 1 then off); frames whose focus image was held (post not whole); focus views copied out
     * (focus_copy). */
    SQVFR_MV12_PER_EYE_UAV_KEPT = 45,
    SQVFR_MV12_VEILS_MADE = 46,
    SQVFR_MV12_VEILS_RETIRED = 47,
    SQVFR_MV12_HANDS_READ = 48,
    SQVFR_MV12_SLICE_PROBES = 49,
    SQVFR_MV12_SLICE_PROBE_FAILS = 50,
    SQVFR_MV12_POST_HELD = 51,
    SQVFR_MV12_FOCUS_COPIES = 52,
    /* Appended to ABI 1 (2026-12-17): focus views anti-aliased by the core (focus_aa), and their histories reset. */
    SQVFR_MV12_FOCUS_AA = 53,
    SQVFR_MV12_FOCUS_AA_RESETS = 54
};

/* A widened texture's sizes (SqvfrHost::texture_widened; an out struct). */
typedef struct SqvfrTextureWidened {
    uint32_t size;
    uint32_t askedWidth, askedHeight; /* what the game asked for */
    uint32_t width, height;           /* what it got */
    uint32_t format;                  /* DXGI_FORMAT */
    uint32_t samples;
} SqvfrTextureWidened;

/* What the core settles at the session's start, for a mod that renders the focus views itself at the D3D12 level
 * (SqvfrFocusImages). `device` an ID3D12Device*, `queue` the ID3D12CommandQueue* that presents (both null in `early`).
 * Booleans as int32_t. Starts with its own size (append-only, like the tables). On the focus-image path a community
 * mod gets mode 3, compose 1, apiPath 1, post 1 and dlss 1 unless the player's [experiment] keys say otherwise: what
 * it needs is `compose` (0: the core won't compose this launch, draw nothing), the box and the pixel scale. */
typedef struct SqvfrFocusImagesStart {
    uint32_t size;
    void* device;
    void* queue;
    const wchar_t* ini;  /* the launch's ini: the mod reads its own switches there */
    int32_t mode;        /* 3: draw the focus views (1 and 2 are Sim-QVFR's own cost probes: draw nothing) */
    int32_t compose;     /* the core composes the focus image with the game's eyes this launch */
    int32_t apiPath;     /* the game's QVFR is this path (always 1 for a community mod; may be ignored) */
    double boxFraction, boxFractionY; /* the focus box: half extent in each eye's NDC (Y 0: as X) */
    double pixelScale, pixelScaleY;   /* focus pixels per eye pixel (Y 0: as X): the focus image's size */
    int32_t post;        /* 1: hand over the focus image after your own post-processing (tonemap, bloom...), as the
                            eyes look in the swapchain: the core composes it as it is */
    int32_t dlss;        /* Sim-QVFR's DLSS setting for the focus views (a mod without DLSS of its own ignores it) */
    double dlssScale;    /* their render share with DLSS (1: DLAA) */
} SqvfrFocusImagesStart;

/* The focus views' image as the core composes it. `image` an ID3D12Resource* (both
 * eyes side by side, after the post, the swapchain's format), `state` its D3D12_RESOURCE_STATES. */
typedef struct SqvfrFocusImage {
    uint32_t size;
    void* image;
    int32_t state;
    double box, boxY;     /* the focus box's half extent in each eye's NDC */
    float offset[2][2];   /* each eye's box centre off its forward axis (the gaze this frame used) */
    /* Appended to ABI 1 (2026-12-15): a number that changes with each new focus image (0: not given). An image whose
     * serial didn't change since the last composed frame is held a few frames, then faded out (the eyes alone), never
     * a stale focus for long (sdk/AGENTS.md). */
    uint64_t serial;
} SqvfrFocusImage;

/* What DLSS runs for the eyes and the focus views (the headset menu's note). */
typedef struct SqvfrFocusDlssState {
    uint32_t size;
    int32_t seen, forcedDlaa;
    int32_t gameQuality;  /* the in-game mode as the game asked (NGX's PerfQuality value) */
    uint32_t width, height, outWidth, outHeight;  /* the eyes' feature as made */
    int32_t eyePreset, focusPreset;
    int32_t focusRunning;
} SqvfrFocusDlssState;

/* A D3D12 mod's own focus views (SqvfrMod::focus_images): the game draws its two eyes (a double-wide image, each eye
 * its half), the mod draws both focus views into an image of its own, and the core composes the two. The core takes
 * this path for any game whose mod returns this table, with has_qvfr 1 and a launch in QVFR mode (AGENTS.md section 2,
 * "D3D12 games"). Every entry takes the table's `self`; read each only where `size` covers it (null: not offered).
 * Booleans as int32_t. "Required" entries are what the path needs to show anything; the rest are optional. */
typedef struct SqvfrFocusImages {
    uint32_t size; /* sizeof(SqvfrFocusImages) as the mod was built */
    void* self;
    /* Optional. xrCreateInstance, before the game makes its device, swap chain or renderer (no device or queue in
     * `start`): set up what must exist before the game's renderer does. */
    void (*early)(void* self, const SqvfrFocusImagesStart* start);
    /* Required. xrCreateSession with a D3D12 binding: the game's device and the queue that presents, the box's size and
     * the focus views' pixel density. 0: no focus views this session (the game's eyes go out as they are). */
    int32_t (*start)(void* self, const SqvfrFocusImagesStart* start);
    /* Required. Every xrEndFrame, on the thread that calls it: the frame is done; record the next. */
    void (*frame_end)(void* self);
    /* Optional (eye tracking). Every stereo xrLocateViews: where each eye's focus box sits, off its forward axis in the
     * eye's NDC (x right, y up), for the next frame drawn. Not offered: the box stays centred. */
    void (*set_gaze)(void* self, const float ndc[2][2]);
    /* Optional (live sizes), right after xrEndFrame: the focus views' output size as a share of the eye each way and
     * their render share (0: unchanged). */
    void (*set_size)(void* self, double k, double kY, double renderScale);
    /* Optional (live sizes): the focus box's half extent in each eye's NDC. */
    void (*set_box)(void* self, double box, double boxY);
    /* Optional (live periphery): the game's eyes drawn at `scale` of their launch size, in the image's top-left (1: as
     * launched); say which share you drew with eye_region. */
    void (*set_eye_scale)(void* self, double scale);
    /* Optional (the showcase's Stock): 1 no focus views, the game's eyes at their launch size. */
    void (*set_stock)(void* self, int32_t on);
    /* First-party for now (periphery texture match, not a mod.json feature): the periphery's texture sharpness. */
    void (*set_eye_texture_match)(void* self, double share, double mips);
    /* Required. Each frame the core composes (on the thread that releases the game's eye image): the focus views'
     * image, both eyes side by side, its state, the box it was drawn with and each eye's box centre. 0: none yet, and
     * the game's eyes go out uncomposed. */
    int32_t (*focus_image)(void* self, SqvfrFocusImage* out);
    /* Optional (live periphery): the share of each eye's image the game drew this frame, from its top-left. Not
     * offered: all of it. */
    int32_t (*eye_region)(void* self, float* fx, float* fy);
    /* Optional: 0 before the core composes a frame, 1 once it has. While 0 the game's eyes may go out uncomposed, so a
     * mod that shrinks them keeps them whole. */
    void (*eye_allow)(void* self, int32_t composed);
    /* Optional: 1 before and 0 after the compositor's GPU work on the game's queue (a mod timing its own work). */
    void (*gpu_scope)(void* self, int32_t compositor);
    /* First-party: development builds' draw census. */
    int32_t (*census)(void* self, uint32_t frames);
    /* First-party: development builds' live diagnostics. */
    void (*set_live_diag)(void* self, uint32_t bits);
    /* Optional (DLSS): the eyes' and the focus views' presets (0: the game's own), at launch before `early` and live. */
    void (*set_dlss_presets)(void* self, int32_t eye, int32_t focus);
    /* Optional (DLSS): what DLSS runs, for the headset menu's note. 0: nothing to report. */
    int32_t (*dlss_state)(void* self, SqvfrFocusDlssState* out);
    /* Optional. At xrCreateInstance, before the eyes' sizes and `early`: whether the mod's path may run on the game
     * build in use. 0 leaves the launch as mode=off and shows the "Sim-QVFR is off" notice, `why` (UTF-8, `whyBytes`
     * with its terminator) naming what failed. Not offered: it may. */
    int32_t (*allowed)(void* self, const wchar_t* ini, char* why, uint32_t whyBytes);
    /* Optional. Each xrEndFrame: 1 once after the mod's path turned itself off while running (the core shows its
     * notice). Not offered: never. */
    int32_t (*take_off_notice)(void* self);
} SqvfrFocusImages;

/* Frame generation (appended to ABI 1, 2026-12-02): what a game's mod can hand Sim-QVFR's own frame generation, and
 * one view's inputs for the frame being submitted. The mod supplies facts about its frame; the core makes the generated
 * frame (pacing, the warp, late-frame cover). A mod that answers nothing leaves frame generation off in its game.
 * Booleans as int32_t. */
typedef struct SqvfrFramegenCaps {
    uint32_t size;
    int32_t vectors;      /* framegen_view answers views 0-1 (the eyes) with motion vectors */
    int32_t depth;        /* ... with each view's depth */
    int32_t uiMask;       /* qvfr_ui_mask answers with the game's UI coverage */
    int32_t focusVectors; /* framegen_view answers views 2-3 (the focus views) too */
} SqvfrFramegenCaps;

/* One view's frame generation inputs (SqvfrMod::framegen_view). `motion` an ID3D11ShaderResourceView* of a two-channel
 * float texture: x right and y down, in the view's render pixels, pointing to the frame before. `depth` an
 * ID3D11ShaderResourceView* of the view's depth (R32_FLOAT as the scene's: depth = depthTerms[0] + depthTerms[1] /
 * distance). Both are `width` x `height` over the view's `viewWidth` x `viewHeight` render (the vectors in the render's
 * pixels). `fresh` 1: made for the frame being submitted (0: from an earlier one; the core then repeats the real frame).
 * `headRemoved` 1: the head's own motion taken out of the vectors. `jitter`: the jitter the view was drawn at, in the
 * textures' texels (0 without). Lifetime: the views are the mod's, on the game's D3D11 device (the core's too); valid
 * until that view's next pass, so the core uses them within the xrEndFrame it asked in and never keeps them. */
typedef struct SqvfrFramegenView {
    uint32_t size;
    void* motion;
    void* depth;
    uint32_t width, height;
    uint32_t viewWidth, viewHeight;
    double depthTerms[2];
    int32_t fresh;
    int32_t headRemoved;
    float jitter[2];
    /* Appended 2026-12-02 (a D3D12 game's inputs; a mod built before leaves them 0, its views D3D11 as above):
     * `api` 0: `motion` and `depth` are ID3D11ShaderResourceView* as above; 1: they are ID3D12Resource* (the textures
     * themselves, on the game's D3D12 device), resting in `motionState` / `depthState` (D3D12_RESOURCE_STATES) on the
     * game's queue from the end of the frame being submitted for as long as the core may read them: until the mod draws
     * into that same texture again, which it does only a few frames later (it keeps several in turn). The core wraps
     * them itself (D3D11On12) and reads them on the game's queue after the frame's own work. */
    int32_t api;
    int32_t motionState;
    int32_t depthState;
    /* Appended 2026-12-02 (a reactive mask; a core built before passes a `size` without them, and the SDK's table
     * copies only that much): `reactive` the view's reactive mask, or null: one channel 0-1 over the same
     * texels as `motion`, where the frame's pixels don't move with the vectors (particles, smoke, spray; a DLSS "bias
     * current colour" mask). The core keeps the real frame's own pixel there by the mask's value. As `motion`: an
     * ID3D11ShaderResourceView* (api 0) or an ID3D12Resource* (api 1) resting in `reactiveState`. */
    void* reactive;
    int32_t reactiveState;
    /* Appended 2026-12-02 (the glass inputs; a core or mod built before passes a `size` without them):
     * `glassOpaque` the view's scene colour before its translucent layers (glass, rain on it, reflections, smoke) and
     * `glassComposed` after them, over the same texels as `motion`, in the same space; null: none. The core takes where
     * they differ as pixels that don't move with the vectors (framegen_glass_mode). As `motion`: ID3D11ShaderResourceView*
     * (api 0) or ID3D12Resource* (api 1) resting in `glassState`. */
    void* glassOpaque;
    void* glassComposed;
    int32_t glassState;
    /* Appended 2026-12-02 (the mod's reactive default; a core or mod built before passes a `size` without it, read as 0):
     * how the core reads `reactive` as bit flags where the player's ini doesn't set framegen_reactive_bits: 1-255 a texel
     * held fully where its byte has one of these bits, -1 by its value over framegen_reactive_threshold, 0 nothing said
     * (the core's default: the mask off). */
    int32_t reactiveBits;
} SqvfrFramegenView;

/* The vector helper (appended to ABI 1, 2026-12-12; SqvfrHost::vectors_make): a view's motion vectors made by the core
 * from the view's depth and its camera of this frame and the frame before. One convention, for every field below:
 *
 *  - Matrices: 4x4, row-major, row vectors (clip = [x y z 1] x viewMatrix x projection), doubles. `viewMatrix` takes
 *    the world into the camera's view space, `projection` the view space into clip space, both WITHOUT jitter. The
 *    projection's clip z / clip w is the value in `depth`.
 *  - `jitter`: the sub-pixel shift this frame's image was drawn with, in the view's render pixels, x right, y down (the
 *    image moved by it; the clip shift it means is 2 jx / width, -2 jy / height, added after the projection). 0, 0
 *    without. Only this frame's: the vectors carry no jitter, so the frame before's isn't needed.
 *  - The vectors: in the view's render pixels, x right, y down, from where a pixel's point is now to where it was in
 *    the frame before, both places without jitter (no jitter and no jitter difference in them). A pixel's point is the
 *    one drawn at its centre in the jittered image. A point behind the frame before's camera: 0, 0.
 *  - The head (optional): the core has the eyes' poses in the tracking space (the game's last stereo xrLocateViews when
 *    the call is made, in a scene space; a game that locates only in a VIEW space has no head motion, and these options
 *    stay off, logged). The frame before's: the pose at your call for that view and purpose in the frame before,
 *    frames counted at the core's xrEndFrame. After a gap (a frame or more with no call for that view and purpose) and
 *    at the first call there is none: for that one frame the box takes the head as still and the head's motion is left
 *    in (`headRemoved` 0; frame generation then takes it out itself); the next consecutive frame has it again. Nothing
 *    to do on a skipped frame; `viewMatrixBefore` is always the camera of the frame just before. The core checks the
 *    call is in step: a call that sees a newer eye pose than the call before it with no xrEndFrame between (a call for
 *    the next frame before the xrEndFrame of this one) is treated as after a gap, logged; call before your
 *    xrEndFrame of the frame the views were located for. For these options both `projection` and `projectionBefore`
 *    must be real projections of the same shape (not a view x projection in `viewMatrixBefore` with an identity
 *    `projectionBefore`: the world's vectors would still be right, the head's not), the view space x right, y up, and
 *    +z forward (w = z) or -z forward (w = -z, OpenXR's eye frame), in metres as the tracking space is: a game in other
 *    units folds the scale into both matrices, view x diag(s, s, s, 1) and diag(1/s, 1/s, 1/s, 1) x projection (s the
 *    metres per game unit, 0.01 for centimetres; the clip coordinates stay the same), and gives its depth terms in
 *    metres. Anything else leaves the head's options off (logged). A focus view (2, 3) made after its eye in the same
 *    pose sample follows a focus camera turned against the eye (from the two view matrices); otherwise it is taken to
 *    look where its eye looks (logged once).
 *    `headBoxOn` with `headBox`: what lies in the box about the eye's position (metres to the left, right, down, up,
 *    front and back in the tracking space's axes) moves with the head alone, as if fixed in the tracking space (a car's
 *    cockpit, the seat: the box's size is your game's to pick). `removeHead`: the head's own motion taken out of every
 *    pixel (the vector a point fixed in the tracking space would have, subtracted): frame generation's vectors, whose
 *    runtime reprojection already moves the image with the head; what is in the box then comes out 0, 0.
 *
 * Booleans as int32_t; 0 for every optional field is "off". */
enum {
    SQVFR_VECTORS_FRAMEGEN = 0, /* for SqvfrMod::framegen_view */
    SQVFR_VECTORS_UPSCALER = 1  /* for an upscaler (with the head's motion in, as DLSS and FSR take them) */
};
/* SqvfrVectorsView::cameraLayout bits. */
enum {
    SQVFR_VECTORS_CAMERA_COLUMN_MAJOR = 1 /* the buffer's matrices are stored column-major (transposed) */
};

/* Moving volumes (appended to ABI 1, 2026-12-16; SqvfrVectorsView::volumes): other objects that move rigidly (other
 * cars, their wheels, people) as volumes in each object's own space. A pixel whose point (from the depth and this
 * frame's camera) lies inside a volume, in that object's space this frame, takes the object's rigid motion: where that
 * point of the object was in the frame before (through the frame before's world matrix and camera), in the vectors'
 * convention above. Where volumes overlap the smallest (by its volume in the world) wins; the head box wins over every
 * volume unless the volume has SQVFR_VOLUME_OVER_HEAD_BOX; a volume without a frame before takes no part (its pixels
 * keep what they would have without it: a larger volume's motion, or the world's).
 * World matrices: 4x4, row-major, row vectors, the object's space into the world (world = [x y z 1] x world matrix),
 * the same world as viewMatrix's; affine: last column exactly 0, 0, 0, 1 (a rigid object's motion is; a volume whose
 * matrix isn't is not paired, counted in volumesNoInverse; a view that isn't is inverted whole, as the world's vectors
 * do it). By default one per volume, by index; SqvfrVectorsVolume::matrix lets several volumes share one (a car's body
 * volumes the body's matrix; a wheel its own).
 * Units: the helper's unit is your world's unit (whatever viewMatrix maps; metres where the head's options are used).
 * Extents, volumeMaxMove and the log's distances are in it. */
enum {
    SQVFR_VOLUME_BOX = 0,       /* centre +- extents along the object's x, y, z */
    SQVFR_VOLUME_ELLIPSOID = 1, /* semi-axes extents[0..2] along the object's x, y, z */
    SQVFR_VOLUME_CAPSULE = 2,   /* the points within extents[0] of the segment centre +- extents[1] x axis */
    SQVFR_VOLUME_CYLINDER = 3   /* radius extents[0] about `axis` through the centre, extents[1] each way along it */
};
/* SqvfrVectorsVolume::flags bits (the others are reserved: set them 0; the core ignores them). */
enum {
    SQVFR_VOLUME_OVER_HEAD_BOX = 1 /* this volume wins over the head box (by default the head box wins) */
};
/* SqvfrVectorsView::volumeFlags bits. */
enum {
    /* pair this frame's volumes with the frame before's by nearest position within a group (on the GPU, one to one),
     * not by index; only with the core's own copy of the frame before's matrices */
    SQVFR_VECTORS_VOLUMES_PAIR_NEAREST = 1
};
/* The most volumes a call takes (more: the first ones taken, logged). */
#define SQVFR_VECTORS_MAX_VOLUMES 256

/* One volume (an array of these: the first one's `size` is the stride, at least 40 (up to `extents`) and at most
 * 4096). Numbers in the object's own space, in the world's units. Shapes the core doesn't know, extents not above 0
 * or not finite, a capsule's or cylinder's axis of length 0, or a `matrix` past the matrices handed skip that volume
 * (counted in SqvfrVectorsOut, logged once). */
typedef struct SqvfrVectorsVolume {
    uint32_t size;
    int32_t shape;  /* SQVFR_VOLUME_* */
    uint32_t group; /* volumes of one object model and part (pairing by nearest stays within a group) */
    uint32_t flags; /* SQVFR_VOLUME_* bits */
    float centre[3];
    float extents[3];
    float axis[3]; /* capsule and cylinder: the axis direction (any length above 0); box, ellipsoid: unused */
    /* Which world matrix: 0 (or a size that doesn't reach it) the one at this volume's own index; n the one at index
     * n - 1 (several volumes of one body share the body's matrix). The frame before's by the same index. */
    uint32_t matrix;
    /* The volume this one is a part of: 0 (or a size that doesn't reach it) none; n the volume at index n - 1 of the
     * same call (parts of one vehicle: give each its body as parent). Used by SQVFR_VECTORS_VOLUMES_PAIR_NEAREST: the
     * parent is paired first, then this volume among the frame before's volumes of its group whose parent is the
     * parent's pair, by nearest place in the parent's own space (a part keeps its place on its body, so repeated parts
     * along the motion, such as a front and a rear wheel of one model, pair right at any speed); its move limit then
     * applies to its movement in the parent's space. A parent without a pair leaves its parts without one. A parent
     * index past the call's volumes, its own, or a chain that loops or runs deeper than 4 skips that volume. */
    uint32_t parent;
} SqvfrVectorsVolume;

typedef struct SqvfrVectorsView {
    uint32_t size;
    /* 0: D3D11 (`context` an ID3D11DeviceContext*, `depth` an ID3D11Texture2D*); anything else is refused */
    int32_t api;
    int32_t view;    /* 0-1 the eyes, 2-3 their focus views */
    int32_t purpose; /* SQVFR_VECTORS_*: the core keeps one result per view and purpose */
    /* The view's depth: one sample, bound as a shader resource, R32_FLOAT or a typeless depth format
     * (R32_TYPELESS, R24G8_TYPELESS, R32G8X24_TYPELESS, R16_TYPELESS); `rect` the view's x, y, width, height in it
     * (the render size). */
    void* depth;
    int32_t rect[4];
    /* depth = depthTerms[0] + depthTerms[1] / distance (as fixation_request and SqvfrFramegenView) */
    double depthTerms[2];
    double viewMatrix[16];
    double projection[16];
    double viewMatrixBefore[16]; /* the frame before's (on a view's first frame: this frame's) */
    double projectionBefore[16];
    float jitter[2];
    int32_t headBoxOn;
    float headBox[6]; /* left, right, down, up, front, back of the eye's position, metres */
    int32_t removeHead;
    /* Cameras on the GPU (all 0 or null: the matrices above, as numbers). For a game whose camera exists only on the
     * GPU (it writes its camera through write-only mapped memory, so a mod reads it back only frames late):
     * `cameraBuffer` an ID3D11Buffer* (a constant buffer, at most 16384 bytes) holding this view's camera as it was at
     * the view's draw: the game's buffer if it holds this view's camera now, else the mod's GPU copy of it made at the
     * draw (a buffer the game rewrites per eye holds another view's camera by the time of the call).
     * `cameraBufferBefore` the same for the frame before; null: the core keeps its own GPU copy of the `cameraBuffer`
     * of this view and purpose's call in the frame before (none after a gap or at the first call: this frame's camera
     * stands for both). `viewOffset`, `projectionOffset`: byte offsets of the two 4x4 float matrices in the buffers
     * (multiples of 16); `cameraLayout` SQVFR_VECTORS_CAMERA_* bits. With `cameraBuffer` set, `viewMatrix`,
     * `projection` and their frame before's twins aren't read: the core does the matrix work on the GPU and never maps
     * or reads the buffers back. `projectionForward`: what the head's options need of the projection and the core can't
     * read: 1 for w = z, -1 for w = -z, 0 unknown (the head's options stay off).
     * `postProjection`, `postProjectionBefore` (either path; all zero reads as identity): a matrix applied after the
     * projection, clip' = clip x postProjection (a focus view drawn through a remap of its eye's clip hands the remap
     * here). With cameras on the GPU a focus view's head is its eye's: hand a focus view drawn through its eye's clip
     * remap its remap in `postProjection` (it needs no call of its eye first: a remap's head is its eye's on either
     * path); a focus camera turned against its eye needs its matrices as numbers. A wrong offset or a matrix with no
     * inverse makes zero vectors; the core says so in the log a few calls later ("... can't be inverted ..."). */
    void* cameraBuffer;
    void* cameraBufferBefore;
    uint32_t viewOffset;
    uint32_t projectionOffset;
    uint32_t cameraLayout;
    int32_t projectionForward;
    double postProjection[16];
    double postProjectionBefore[16];
    /* Appended to ABI 1 (2026-12-16): moving volumes (all 0 or null: none, the vectors as before). `volumes` an array
     * of `volumeCount` SqvfrVectorsVolume (at most SQVFR_VECTORS_MAX_VOLUMES). Their world matrices (`volumeMatrixCount`
     * of them; 0: volumeCount), either as numbers or on the GPU:
     *  - `volumeMatrices`: 16 doubles per matrix, this frame's; `volumeMatricesBefore` the frame before's, by the same
     *    index (null: the core's own copy, below). With `volumeMatrices` set the buffers aren't read.
     *  - `volumeBuffer`: an ID3D11Buffer* (not structured) holding this frame's matrices as 4x4 floats, matrix i at
     *    byte volumeOffset + i x volumeStride (multiples of 16; the stride at least 64), `volumeLayout`
     *    SQVFR_VECTORS_CAMERA_COLUMN_MAJOR when stored transposed (other bits: the buffer refused). The core copies
     *    that range on the GPU (at most 1 MB: copy just the matrices into a compact buffer of your own when the
     *    stride is large) and never reads it back. `volumeBufferBefore` the frame before's, the same layout and
     *    index; null: the core's own copy.
     * A frame before handed by the mod pairs by index (a matrix of all zeros: that volume has none). The core's own
     * copy is kept per view and purpose: the volumes and matrices of this view and purpose's call in the frame before
     * (none at its first call, after a frame without one, and for a call out of step: a newer eye pose with no
     * xrEndFrame since its last call, or a second, different input for it in one frame). Volume i pairs with that
     * call's volume i, or with SQVFR_VECTORS_VOLUMES_PAIR_NEAREST in `volumeFlags` the nearest of its group (one to
     * one). A pair further apart than `volumeMaxMove` world units a frame counts as no frame before; 0: 10 times the
     * volume's own size (its bounding radius in the world). Calls in a frame that hand the same input share the
     * uploads (and the pairing, when their frames before are the same too). Bad volume input skips the volumes
     * (logged) and still makes the world's vectors. */
    const SqvfrVectorsVolume* volumes;
    uint32_t volumeCount;
    uint32_t volumeFlags;
    float volumeMaxMove;
    uint32_t volumeLayout;
    const double* volumeMatrices;
    const double* volumeMatricesBefore;
    void* volumeBuffer;
    void* volumeBufferBefore;
    uint32_t volumeOffset;
    uint32_t volumeStride;
    uint32_t volumeMatrixCount;
    /* Reserved: 0 (a value that isn't is ignored, logged once); it keeps the struct's size a multiple of 8, so the next
     * appended field starts past this version's `size`. */
    uint32_t volumeReserved;
} SqvfrVectorsView;

/* What vectors_make made (an out struct: its `size` set by the mod). `motion` an ID3D11ShaderResourceView* of the
 * vectors (R16G16_FLOAT), `depth` one of the depth they were made from (R32_FLOAT, the view's rect at 0, 0), both
 * `width` x `height` over the view's `viewWidth` x `viewHeight` render (the same in this version); `depthTerms`,
 * `jitter` as handed over; `fresh` 1: made by this call; `headRemoved` 1: the head's motion is out of the vectors (0
 * when removeHead wasn't asked or couldn't be done: no pose yet, or no frame before's); `headBox` 1: the box was
 * applied.
 * `motionTexture`, `depthTexture` the ID3D11Texture2D* themselves. The core's, on the context's device: valid until the
 * next vectors_make for the same view and purpose, or the session's end; never released by the mod. The fields up to
 * `jitter` are SqvfrFramegenView's (sqvfr::framegen_view_from copies them). */
typedef struct SqvfrVectorsOut {
    uint32_t size;
    void* motion;
    void* depth;
    uint32_t width, height;
    uint32_t viewWidth, viewHeight;
    double depthTerms[2];
    int32_t fresh;
    int32_t headRemoved;
    float jitter[2];
    int32_t headBox;
    void* motionTexture;
    void* depthTexture;
    /* Appended to ABI 1 (2026-12-16): moving volumes. Check `volumesTaken` first: a core built before the volumes
     * leaves every one of these 0 (none taken, nothing late). At the call: `volumesTaken` the volumes drawn into the
     * vectors' work (handed, well formed, within the limit); `volumesSkipped` those skipped at the call (shape out of
     * range, extents, axis, matrix index, numbers not finite, over the limit, or the whole input set aside: the log
     * says why); `volumesWithBefore` taken ones that had a frame before to pair with. Late (from a read-back a few
     * calls of this view and purpose old, never waited for; on this core -1 until the first): `volumesPaired` paired
     * within the move, `volumesJumped` paired but further than the move allows, `volumesUnpaired` no one-to-one pair or
     * no frame before, `volumesNoInverse` a world matrix that can't be inverted or isn't affine (or a camera that can't
     * be inverted), `volumesLateCalls` how many calls ago those were made, `volumesGeneral` paired ones seen through a
     * view that isn't affine (inverted whole: less precise far from the origin), `volumesThroughParent` paired ones
     * paired through their parent. */
    int32_t volumesTaken;
    int32_t volumesSkipped;
    int32_t volumesWithBefore;
    int32_t volumesPaired;
    int32_t volumesJumped;
    int32_t volumesUnpaired;
    int32_t volumesNoInverse;
    int32_t volumesLateCalls;
    int32_t volumesGeneral;
    int32_t volumesThroughParent;
} SqvfrVectorsOut;

/* The upscaler service (appended to ABI 1, 2026-12-16; SqvfrHost::upscale_*): a view's colour, depth, motion vectors and
 * jitter handed to the core, which runs them through NVIDIA DLSS (DLAA or super resolution) or AMD FSR (native AA or
 * upscaling) by the player's [dlss] settings, and writes the result where the mod says. One convention, for every
 * struct below:
 *
 *  - Views: 0-1 the eyes, 2-3 their focus views; one feature each.
 *  - Jitter: the projection's sub-pixel jitter in the view's render pixels, x right, y down: the image is moved by it.
 *    The clip shift it means is (2 jx / renderWidth, -2 jy / renderHeight), added to clip x and y (times w) after the
 *    projection. The same as SqvfrVectorsView::jitter. The phase advances once a frame, at the core's xrEndFrame.
 *  - Motion vectors: R16G16_FLOAT, in render pixels, x right, y down, from where a pixel's point is now to where it was
 *    in the frame before, both places without jitter (none in them). What vectors_make with SQVFR_VECTORS_UPSCALER
 *    returns, so its `motionTexture` passes straight in.
 *  - Depth: one convention with the vector helper and convergence: depth = depthTerms[0] + depthTerms[1] / distance
 *    (metres). The core derives from it whether the depth is reversed (1 near) or ordinary, whether the far plane is
 *    infinite, and the near and far planes AMD FSR asks for.
 *  - Formats (the contract; anything else is refused with a log line): every input a single-sample ID3D11Texture2D a
 *    shader can read (bound as a shader resource; the colour a typed format, the depth R32_FLOAT or a typeless depth
 *    format: R32_TYPELESS, R24G8_TYPELESS, R32G8X24_TYPELESS, R16_TYPELESS), the vectors R16G16_FLOAT (they are copied,
 *    so they need no binding); the output single-sample, default usage, in the colour's format family (the same
 *    typeless group), and may be the colour texture itself. NGX and FSR take whole textures, so the core copies
 *    depth, vectors (and for FSR the colour) into its own, and the result back into the output's rectangle.
 *  - Frames: the core's xrEndFrame is the frame boundary (live settings are taken there, the jitter's phase moves on,
 *    a view's history counts consecutive frames). A game whose xrEndFrame isn't on the thread that draws would need an
 *    entry appended for its own boundary.
 *  - Sizes: a new render or output size is taken once it has held 500 ms (the view is left as drawn meanwhile), with
 *    or without a feature made before; a size that changes every frame (a game's dynamic resolution) stays as drawn.
 *    Appendable: an optional largest render size to make the feature for (0: as today).
 *  - The calling pattern each frame: upscale_state, upscale_jitter (draw with its jitter, 0, 0 when it answers 0),
 *    then upscale_evaluate whatever upscale_jitter answered: an evaluation is what turns the jitter on.
 *
 * Booleans as int32_t; 0 for every optional field is "off" / the default. */
enum {
    SQVFR_UPSCALE_NONE = 0, /* off now, or not started */
    SQVFR_UPSCALE_DLSS = 1, /* NVIDIA DLSS through NGX on the game's D3D11 device */
    SQVFR_UPSCALE_FSR = 2   /* AMD FSR (4 where the GPU has it, else 3.1) on the core's D3D12 device beside it */
};
enum {
    SQVFR_UPSCALE_COLOUR_HDR = 0, /* linear HDR, the scene before tone mapping (the upscaler's own exposure) */
    SQVFR_UPSCALE_COLOUR_LDR = 1  /* already in 0..1 (after tone mapping: no HDR flag, exposure 1) */
};

/* What a mod declares once a session (upscale_start). Anything here can't change within the session. */
typedef struct SqvfrUpscaleStart {
    uint32_t size;
    int32_t api;         /* 0: D3D11 (`device` an ID3D11Device*); anything else is refused */
    uint32_t views;      /* bit n: view n will be handed over (0x3 the eyes, 0xF the eyes and their focus views) */
    int32_t colourRange; /* SQVFR_UPSCALE_COLOUR_* */
} SqvfrUpscaleStart;

/* One view's state now (upscale_state, an in/out struct: its `size` set by the mod, `view` in, the rest out). Cheap;
 * ask each frame before the view is drawn. `on` 1: the view is upscaled now (the player's live settings, an upscaler
 * running). `upscaler` SQVFR_UPSCALE_*. `renderScale`: the view's render size over its output size, each way, for
 * the chosen mode (1: DLAA or FSR's native AA; the eyes always 1; a focus view the player's focus mode, 0.5-1): draw at
 * sqvfr::upscale_render_size(output, renderScale). `mipBias`: the texture mip bias that goes with it (0: sample as
 * the game does; [dlss] texture_sharpening), only while the view is being upscaled. `jitterPhases`: the sequence's
 * length, written on or off. While off: `on`, `upscaler` and `mipBias` 0, `renderScale` 1. */
typedef struct SqvfrUpscaleState {
    uint32_t size;
    int32_t view;
    int32_t on;
    int32_t upscaler;
    double renderScale;
    float mipBias;
    uint32_t jitterPhases;
} SqvfrUpscaleState;

/* This frame's jitter for a view (upscale_jitter, an in/out struct: `size`, `view` and the four sizes in, the rest
 * out). In: the size the view will be drawn at this frame and the size it is upscaled to. Out: `jitter` (render
 * pixels, x right, y down), `clipShift` (2 jx / renderWidth, -2 jy / renderHeight), `phase` (this frame's place in the
 * sequence) and `phases` (its length). 1 and the sequence's jitter only for a view the core evaluated the frame before
 * at these render and output sizes, with the upscaler, preset and FSR version now in use; 0 with 0, 0 otherwise: off, the view not handed over, its first frame, a frame after one
 * without an evaluation, a new size, mode or upscaler, a refusal, a failed evaluation. 0 does NOT mean "don't
 * evaluate": draw the view without jitter and still call upscale_evaluate (with jitter 0, 0); the answer turns 1 the
 * frame after an evaluation that was done. A mod that skips upscale_evaluate while the answer is 0 never gets one.
 * This way a view left as drawn never shows the jitter as a shake. A change the core sees only at the evaluation (the
 * colour's format, the depth's convention) can follow a frame drawn with jitter: that feature is made again and its
 * first evaluation resets, as at any new feature. */
typedef struct SqvfrUpscaleJitter {
    uint32_t size;
    int32_t view;
    uint32_t renderWidth, renderHeight;
    uint32_t outputWidth, outputHeight;
    float jitter[2];
    float clipShift[2];
    uint32_t phase;
    uint32_t phases;
} SqvfrUpscaleJitter;

/* One view through the upscaler (upscale_evaluate), the convention and the format contract above. `colour` and
 * `colourRect` (x, y, width, height: the render size); `depth` and `motion` with the render rectangle's top-left in
 * them (`depthOrigin`, `motionOrigin`); `output` and `outputRect` (any size at or above the render size: equal is DLAA
 * or FSR's native AA); `depthTerms`; `jitter` as the view was drawn (upscale_jitter's, or 0, 0); `reset` 1 when the
 * history must go (a cut, a teleport, the first frame after a pause); `fovY` the view's vertical field of view in
 * radians (AMD FSR asks; 0: 90 degrees). D3D11 objects as ID3D11Texture2D*. */
typedef struct SqvfrUpscaleView {
    uint32_t size;
    int32_t api; /* 0: D3D11 */
    int32_t view;
    /* (4 bytes of padding at offset 12 on x64: keep them unused; a new field is appended at the end) */
    void* colour;
    int32_t colourRect[4];
    void* depth;
    int32_t depthOrigin[2];
    void* motion;
    int32_t motionOrigin[2];
    void* output;
    int32_t outputRect[4];
    double depthTerms[2];
    float jitter[2];
    int32_t reset;
    float fovY;
} SqvfrUpscaleView;

/* ---- core -> mod ---- */

typedef struct SqvfrHost {
    uint32_t size;  /* sizeof(SqvfrHost) as the core was built */
    uint32_t abi;   /* SQVFR_ABI_VERSION as the core was built */
    uint32_t flags; /* SQVFR_HOST_* */
    /* The game this process is (its id, "ats"), as the core recognised it from the exe. A mod serving several games
     * (one engine, several identities: SCS Software's two truck sims) picks the one it is in from this, and returns
     * that game's table. */
    const char* gameId;
    /* The id of the mod this table was given to (its mods\<id> folder), which names its settings; empty when the core
     * loaded it some other way. */
    const char* modId;

    /* ---- Logs, folders and the mod's settings ---- */

    /* A line into the game's session log (UTF-8, no newline). SQVFR_LOG_DEBUG lines only in a Detailed logs launch. */
    void (*log)(int32_t level, const char* message);
    /* Debug lines are written this launch (a mod skips building costly ones otherwise). */
    int32_t (*log_debug_on)(void);
    /* The launch's ini (the game's settings copy for this run); never null, empty when unknown. */
    const wchar_t* (*ini_path)(void);
    /* The folder the game's session log is in (debug captures and dumps go beside it); never null. */
    const wchar_t* (*log_dir)(void);
    /* The folder for the game's captures (diagnostic images); never null. */
    const wchar_t* (*captures_dir)(void);
    /* The core's own folder (the layer's DLL's): where NVIDIA's and AMD's runtime DLLs it ships sit; never null. */
    const wchar_t* (*core_dir)(void);
    /* The value of setting `key` of this mod (its settings.json, set on the launcher's Game tab; [mod_<modId>] of
     * sim-qvfr.ini; ASCII, as settings.json names its values: "1"/"0" for a toggle, an option's value for a choice, a
     * slider's number) into `out`, terminated. Its length, or -1 when it isn't set (the mod then uses its own
     * default), the key isn't a setting name, or `size` is too small. `host` is this table. sqvfr::setting (mod.hpp)
     * wraps it. */
    int32_t (*mod_setting)(const struct SqvfrHost* host, const char* key, char* out, uint32_t size);

    /* ---- The game's D3D11 calls ---- */

    /* The game's D3D11 immediate context observed at the API level: the core hooks the context's functions and calls
     * your observers on the thread that made the call, before it goes on. One observer set per process: 1 hooked;
     * 0 refused, the log saying why (already installed: d3d11_hooks_uninstall first; no context; the hooking library
     * didn't start). `wanted`: bits of SQVFR_D3D11_*; `observers` is copied (as far as its `size` reaches). Install in
     * SqvfrMod::d3d11_session, uninstall in session_destroyed (a game can make a second session in the same process).
     * D3D11 calls you make from inside an observer go straight to D3D11 and aren't observed; your own calls anywhere
     * else on a hooked context (frame_end, a thread of yours) need d3d11_hooks_bypass(1) ... (0) around them. */
    int32_t (*d3d11_hooks_install)(void* context, uint32_t wanted, const struct SqvfrD3D11Observers* observers);
    /* Observing moves to `context` (another immediate context of the game's; the observers' other_targets sees it). */
    int32_t (*d3d11_hooks_retarget)(void* context);
    /* The context's functions hooked again if the game (or another tool) swapped any; call it once a frame. */
    void (*d3d11_hooks_rescan)(void);
    /* Unhooks and forgets the observers (calls already inside one are waited out). Never from inside an observer. */
    void (*d3d11_hooks_uninstall)(void);
    int32_t (*d3d11_hooks_installed)(void);
    /* Our own calls on the game's thread pass straight through while a bypass is held: 1 enters, 0 leaves (nested). */
    void (*d3d11_hooks_bypass)(int32_t enter);

    /* ---- Multi-view: the core's shader service and NVIDIA's ---- */

    /* The core's multi-view shader service (every vertex shader given its twins at creation, the private-data GUIDs
     * the twins carry). One per process. */
    int32_t (*multi_view_shaders_install)(const wchar_t* ini, int32_t attachTwins, int32_t nameShaders);
    void (*multi_view_shaders_device)(void* device);
    void (*multi_view_shaders_option)(int32_t option, int32_t on); /* SQVFR_MVS_* */
    void (*multi_view_shaders_frame_end)(void);
    int32_t (*multi_view_shaders_backend)(void);        /* SQVFR_MVS_BACKEND_* */
    uint64_t (*multi_view_shaders_count)(int32_t what); /* SQVFR_MVS_COUNT_*; 0 for one it doesn't know */
    /* NVIDIA's multi-view through NVAPI: what the device supports (`support` an out struct: its
     * `size` set by the mod), two views on a context. */
    void (*nvapi_query)(void* device, struct SqvfrNvapiSupport* support);
    int32_t (*nvapi_set_two_views)(void* context, int32_t on, int32_t independentMasks, uint32_t targetOffset);
    const char* (*nvapi_status_name)(int32_t status);

    /* ---- QVFR ---- */

    /* Where view `view` (0 and 1 the left and right outer views, 2 and 3 their focus views) sits in a game target of
     * `targetWidth` x `targetHeight` (the whole image the game draws its eyes into: for a double-wide target both
     * eyes), as Sim-QVFR's compositor reads it: the layout of qvfr_start, or the last qvfr_set_live_layout, in the
     * image the mod asked for (qvfr_eye_columns: outer views over focus views; else side by side). `out` an out
     * struct. 1, or 0 (`out` untouched) before qvfr_start or for a view outside 0-3. `host` is this table. So a mod
     * draws its views where the core will look for them without doing the core's layout maths. */
    int32_t (*view_rect)(const struct SqvfrHost* host, int32_t view, uint32_t targetWidth, uint32_t targetHeight,
                         SqvfrRect* out);

    /* ---- The machine and the player ---- */

    /* The last sample of the GPU's load (`out` an out struct). 0: none (`out` cleared). */
    int32_t (*gpu_load_latest)(SqvfrGpuLoad* out);
    /* Called when the core's hang watch fires (no frame for hang_watch_s seconds), before it writes its dump. */
    void (*hang_watch_on_fire)(void (*fn)(void));
    /* The player's one eye off (the game's eyeOff feature): -1 both eyes on, 0 the left off, 1 the
     * right off. */
    int32_t (*eye_off)(void);

    /* ---- Everything else, by name ---- */

    /* A service of the core's by name, at exactly `version` (a table that starts with its own size), or null when the
     * core has none by that name and version. `host` is this table. Sim-QVFR's own mods find services here that are
     * no promise to community mods (not in the SDK); some are theirs alone, among them the core's own services for
     * patching or hooking a game's code: a community mod asking for one gets null, and the game's log says so (a
     * community mod that patches a game does it with its own code and declares patchesGameCode). */
    const void* (*extension)(const struct SqvfrHost* host, const char* name, uint32_t version);

    /* ---- Appended to ABI 1 (2026-11-27): a core older than these has a `size` that doesn't reach them ---- */

    /* "Sim-QVFR is off": the mod's QVFR gave up for this launch, and the game renders as without Sim-QVFR (the mod
     * does its own pass-through: this only says so). `reason`: SQVFR_QVFR_OFF_*, which picks the headset notice's
     * text (an unknown one is SQVFR_QVFR_OFF_GAME_BUILD's); `detail`: what failed, short, English, UTF-8, for the log
     * only (may be null). The first report in the process logs "qvfr off: <game>: <reason> (<modId>: <detail>)" and
     * shows the headset's "Sim-QVFR is off" notice once; later ones only log. Any thread, never blocks. 1 for the
     * first report, 0 for a later one. Only for the whole launch: a frame or a stretch that falls back and comes back
     * is not one. `host` is this table. sqvfr::qvfr_off (mod.hpp) wraps it. */
    int32_t (*qvfr_off)(const struct SqvfrHost* host, int32_t reason, const char* detail);
    /* [experiment] qvfr_off_test: a forced pass-through, to check the notice without a game update (development cores
     * only; 0 in a release, which logs once that it ignored the switch). `when` SQVFR_QVFR_OFF_TEST_START: 1 when the
     * mod's start should refuse QVFR as on a build it doesn't know (qvfr_off_test=1). SQVFR_QVFR_OFF_TEST_RUNNING: 1
     * once qvfr_off_test=N has run N seconds since the first such call (ask it once a frame from the mod's per-frame
     * gate; the clock starts at the first call). The mod then passes through and reports with qvfr_off, as when its own
     * check fails. SQVFR_QVFR_OFF_TEST_VALUE: the value itself, for a mod whose own timed test takes the N.
     * sqvfr::qvfr_off_test wraps it. */
    int32_t (*qvfr_off_test)(int32_t when);

    /* ---- Appended to ABI 1 (2026-11-28) ---- */

    /* Convergence: the core aims both eyes' focus boxes at the point the eyes look at, as far away as the mod's
     * qvfr_fixation_m says (0: parallel boxes, and near things, a dashboard, fall in one eye's box but not the other's).
     * This is the core's reader of that distance from a D3D11 game's scene depth, so a mod only says where its depth is:
     * fixation_create on the game's ID3D11Device (`tag` the log's prefix, e.g. "mygame fixation"; null when the device
     * can't, logged); each frame, on the thread that draws with the device's immediate context, fixation_request with
     * the scene depth (an ID3D11Texture2D, typeless or depth format, read without stalling a frame or two later), the
     * left eye's rectangle in it (x, y, width, height), the pixel at the focus box's centre and the step of the 3x3
     * grid read round it, the box centre's tangents in the eye (x right, y up) and the depth terms (the depth sample
     * = a + b / z, z in metres: a reversed infinite projection is a = 0, b = its near plane in metres), then
     * fixation_frame_end once (a read that came back is taken into the smoothed distance; a line in the log now and
     * then). fixation_metres from any thread is the distance to answer qvfr_fixation_m with (0 before the first read).
     * fixation_destroy at the session's end. sqvfr::Fixation (mod.hpp) wraps it. */
    void* (*fixation_create)(void* d3d11Device, const char* tag);
    void (*fixation_destroy)(void* fixation);
    int32_t (*fixation_request)(void* fixation, void* depthTexture, const int32_t rect[4], int32_t px, int32_t py,
                                int32_t step, double tanX, double tanY, double depthA, double depthB);
    void (*fixation_frame_end)(void* fixation);
    double (*fixation_metres)(void* fixation);

    /* ---- Appended to ABI 1 (2026-12-02): frame generation ---- */

    /* 1: Sim-QVFR's frame generation wants motion vectors from the mod this launch (on, and not its plain-copy mode):
     * draw them (SqvfrMod::framegen_view) only then. Any thread; the same answer for the whole launch. sqvfr::framegen_wanted
     * (mod.hpp) wraps it. The core can make the vectors from depth and camera matrices: vectors_make (appended
     * 2026-12-12). */
    int32_t (*framegen_wanted)(void);

    /* ---- Appended to ABI 1 (2026-12-06): multi-view for a game drawn as separate views ----
     *
     * A core older than these has a `size` that doesn't reach them (mod.hpp's wrappers answer as without them). A mod
     * that can't do without one sets "minSimQvfr" to the first release that has them in its mod.json. */

    /* The constant buffer slots the multi-view twins read their remap from (mod_multi_view.hpp): `vertexRemapSlot` for
     * the vertex shaders' twins (kMultiViewTwin, kMultiViewInstancedTwin; default 13, kMultiViewRemapSlot) and
     * `pixelRemapSlot` for the pixel twins that read a remap of their own (default 12, kMultiViewPixelRemapSlot), each a
     * D3D11 slot 0-13 the game's shaders don't declare (a shader that declares it gets no twin). Call it before
     * multi_view_shaders_install: 1 taken; 0 refused (a slot outside 0-13, the service already installed, or twins
     * already made), the log saying why, and the slots stay as they were. Not called: the defaults, for every twin
     * exactly as before. sqvfr::multi_view_shaders_slots (mod.hpp) wraps it. */
    int32_t (*multi_view_shaders_slots)(uint32_t vertexRemapSlot, uint32_t pixelRemapSlot);
    /* For a game whose views are separate images with room for each focus view beside its eye (qvfr_separate_views
     * with the multi-view layout: the core offers each eye an image of the outer view's shape, beside_scale times its
     * size): where view `view` (0, 1 the eyes; 2, 3 their focus views) sits inside its own eye's image of `imageWidth`
     * x `imageHeight`. The eye at the image's top-left, its focus view beside it from the eye's right edge, top-aligned;
     * at the launch's sizes, or the live ones from the last qvfr_set_live_layout. `out` an out struct. 1, or 0 (`out`
     * untouched) before qvfr_start, for a view outside 0-3, or when the game's layout isn't separate views with that
     * room (view_rect answers the double-wide and eye-column layouts). `host` is this table.
     * sqvfr::view_rect_in_image (mod.hpp) wraps it. */
    int32_t (*view_rect_in_image)(const struct SqvfrHost* host, int32_t view, uint32_t imageWidth, uint32_t imageHeight,
                                  SqvfrRect* out);

    /* ---- Appended to ABI 1 (2026-12-06): comparing two regions of the game's images ---- */

    /* A diagnostic for a mod changing how the game draws: how alike two regions of D3D11 textures are, in the session
     * log, without stalling the frame. Call on the thread that draws with the hooked immediate context `context`
     * (inside your observers; d3d11_hooks_install first): region `rectA` (x, y, width, height) of `textureA` and
     * `rectB` of `textureB` (ID3D11Texture2D*, one layer; colour formats RGBA8/BGRA8 (gamma-encoded 8-bit decoded as
     * sRGB), R11G11B10_FLOAT, RGBA16F; multisampled ones resolved; each readable by shaders) are copied now into the
     * core's own textures, B resampled to A's size with a linear filter (both made at most 512 pixels on their longer
     * side, box-filtered), and read back at later polls. Then one line: "compare <tag>: <w>x<h> ..., best alignment
     * dx,dy, brightness ratio (B / A), cell median ratio, differing <p>% of the cells (each of 16 x 16 cells whose B / A
     * ratio is off the brightness ratio by more than 10%)". `tag` (UTF-8, may be null) names the line. 1 queued; 0 not
     * (another context than the hooked one, no hooks, a texture or rect it can't read, or 8 compares already waiting: a
     * counted line says so), with nothing done. `textureA` null (a poll): no compare; the reads that came back are
     * logged, tried from the second poll after their compare on and never waiting on the GPU; returns how many. Poll
     * once a frame while compares wait. Everything is let go at d3d11_hooks_uninstall. sqvfr::compare_regions and
     * sqvfr::compare_regions_poll (mod.hpp) wrap it. */
    int32_t (*compare_regions)(void* context, void* textureA, const int32_t rectA[4], void* textureB,
                               const int32_t rectB[4], const char* tag);

    /* ---- Appended to ABI 1 (2026-12-06): a compare's numbers back, and a region saved to look at ----
     *
     * A core older than these has a `size` that doesn't reach them (mod.hpp's wrappers answer false). */

    /* The oldest compare_regions result for `tag` that came back and wasn't taken yet, into `out` (an out struct: its
     * `size` set by the mod; filled as far as it reaches), and taken: 1; 0 when none (not back yet, never queued, or a
     * null tag). The service keeps the last 64 results of all tags (older ones dropped). The compare's line also gives,
     * after the measures above, the luminance mean and 10th/50th/90th percentiles of each region as compared (linear
     * Rec. 709, B at A's size): an exposure change reads as a clean ratio of those where the cells don't. Call on the
     * thread that draws with the hooked context `context`, e.g. after the poll. sqvfr::compare_result (mod.hpp) wraps it. */
    int32_t (*compare_result)(void* context, const char* tag, struct SqvfrCompareResult* out);
    /* A diagnostic for a developer's switch only, never on by default (the project makes no captures by itself): region
     * `rect` (x, y, width, height) of `texture` (as compare_regions reads it: multisampled resolved) saved as a PNG in
     * captures_dir, at most 1024 pixels on its longer side (box-filtered), without stalling the frame: copied now, read
     * back and written at a later compare_regions poll. 8-bit colour is written as it is (decoded for the filter,
     * sRGB-encoded again); float colour tonemapped simply: each channel x / (1 + x), then sRGB-encoded. The file is
     * "<tag>-<n>.png" (the tag's characters other than letters, digits, '-' and '_' as '_'; n counts the process's
     * saves); one line in the log names it. At most 4 saves wait at once and 64 files are written per process. 1 queued;
     * 0 not (as compare_regions refuses, or past those bounds: logged). sqvfr::save_region (mod.hpp) wraps it. */
    int32_t (*save_region)(void* context, void* texture, const int32_t rect[4], const char* tag);

    /* ---- Appended to ABI 1 (2026-12-06): textures created wider than the game asks ----
     *
     * A core older than these has a `size` that doesn't reach them (mod.hpp's wrappers answer false). */

    /* For a mod that draws more into the game's own targets than the game does (a focus view beside each eye, in the
     * same multisampled scene targets): the game's multisampled targets of one size are made wider at their creation,
     * the game drawing and reading them at the size it asked for (its viewports; Load at integer pixels doesn't move).
     * Needs the multi-view shader service installed with SQVFR_MVS_KEEP_DEVICE_HOOKS (the textures are seen at their
     * creation on the devices it hooked). `rule` (sized; null clears it: creations from then on as asked) takes effect
     * for creations from now on, any thread. 1 taken; 0 not (the log says why: no service, the option off, a rule that
     * widens nothing). A widened texture's GetDimensions in a shader answers its real size: a reader that scales by it
     * needs its MS-dims twin (SQVFR_MVS_MS_DIMS_TWINS). sqvfr::texture_widen (mod.hpp) wraps it. */
    int32_t (*texture_widen)(const SqvfrTextureWidenRule* rule);
    /* Whether `texture` (an ID3D11Texture2D* or any interface of it, e.g. a view's GetResource) was widened by the rule:
     * 1 with its sizes in `out` (an out struct: its `size` set by the mod), else 0 (`out` untouched). Any thread.
     * sqvfr::texture_widened (mod.hpp) wraps it. */
    int32_t (*texture_widened)(void* texture, SqvfrTextureWidened* out);

    /* ---- Appended to ABI 1 (2026-12-12): the focus mask's mesh ----
     *
     * A core older than this has a `size` that doesn't reach it (mod.hpp's wrapper answers 0: no mesh, go on unmasked). */

    /* The focus mask (SqvfrMod::qvfr_set_focus_mask) as triangles, so a mod masks exactly what the compositor leaves out:
     * the focus view's texels more than `marginTexels` outside the shape in `area`, for a focus view of `width` x
     * `height` texels. `area`: as qvfr_set_focus_mask gave it, with the four values of the last
     * SqvfrMod::qvfr_set_focus_visible (the part of the box the headset shows; 0 0 1 1 unless the runtime composes the
     * views itself) copied into its `visible` first: qvfr_set_focus_mask's area always says the whole box, and a mod
     * that leaves it so masks less than the compositor leaves out. Read as far as its `size`; clamped as the core's own
     * (`radius` 0..1, 0 for an outline; `points` at most SQVFR_FOCUS_POINTS_MAX, each 0..1; `visible` 0..1); its
     * `aspect` replaced by width / height (square texels); any value not finite, or a `visible` with no area: nothing
     * to mask. A triangle list, x then y per vertex, in the focus view's clip space (x right, y up, the box -1..1;
     * points past it are the viewport's to clip): drawn into the focus viewport's depth at the nearest depth before the
     * scene, the scene's draws skip those texels. Returns the vertices the mesh has (0: nothing to mask: the plain box,
     * a margin past the rounding, no area or size), whatever `capacity` is; `out` (`capacity` floats, 2 per vertex) is
     * written only when it holds them all (ask with null first: the core keeps the last few meshes, so the second ask
     * doesn't build it again). `shareSaved` (may be null; only then not worked out): the share 0..1 of the focus view's
     * texels the mesh covers. Ask when the shape, the margin, the visible part or the focus view's size changes, and
     * keep the mesh: not every frame. Any thread; a brief lock. A set of inputs not among the last few asked logs
     * "focus mask mesh (<modId>): asked for ..." (32 lines a process). `host` is this table. sqvfr::focus_mask_mesh
     * (mod.hpp) wraps it. */
    int32_t (*focus_mask_mesh)(const struct SqvfrHost* host, const SqvfrFocusArea* area, int32_t marginTexels,
                               uint32_t width, uint32_t height, float* out, uint32_t capacity, double* shareSaved);

    /* ---- Appended to ABI 1 (2026-12-12): the vector helper ----
     *
     * A core older than this has a `size` that doesn't reach it (mod.hpp's wrapper answers 0: no vectors from the
     * core). */

    /* A view's motion vectors from its depth and its camera of this frame and the frame before (SqvfrVectorsView,
     * read as far as its `size`; the convention above it), into the core's own textures (`out`, written as far as its
     * `size`). Call on the thread that draws with `context`, the game's immediate context (`in->api` 0), once a frame
     * for each view and purpose you use, after the view's depth is complete. The core draws with its D3D11 hooks
     * bypassed, sets the game's predicate off for its draw, puts the context's state back before it returns (the
     * input assembler, the shaders, pixel constant buffer and resource slot 0, the output merger's targets with its
     * UAVs, blend, depth, rasterizer state, viewports, the predicate; not touched: stream-output targets; the
     * geometry, hull and domain shaders come back without class instances) and never waits on the GPU. 1 made; 0 not
     * (`out` untouched; a frame without a call for the head's chain), the log saying why:
     * "vectors: <modId>: view <n> (<purpose>): refused: ...". The first call for a view
     * and purpose, and each change of size, format or what the head's options could do, logs
     * "vectors: <modId>: view <n> (<purpose>): ...".
     * Everything is let go at the session's end. `host` is this table. sqvfr::vectors_make (mod.hpp) wraps it. */
    int32_t (*vectors_make)(const struct SqvfrHost* host, void* context, const SqvfrVectorsView* in,
                            SqvfrVectorsOut* out);

    /* ---- Appended to ABI 1 (2026-12-16): the upscaler service ----
     *
     * A core older than these has a `size` that doesn't reach them (mod.hpp's wrappers answer "not offered": draw
     * without an upscaler). The convention and the format contract are above SqvfrUpscaleStart. Every struct is read
     * as far as its `size` (beyond it: 0, the default) and written as far as the mod's `size`. `host` is this table.
     * sqvfr::upscale_* (mod.hpp) wrap them. Log lines: "upscale: <modId>: ...". */

    /* Once a session, on the thread that draws with the game's immediate context: the views the mod will hand over and
     * its colour's range (`start`). The core picks NVIDIA DLSS or AMD FSR by the player's [dlss] settings and the GPU
     * (FSR where DLSS can't run: not an NVIDIA GPU, or NGX refuses to start) and starts it now if [dlss] on, else when
     * the player turns it on. 1 started (on or off now); 0 not, one log line saying why ("upscale: <modId>: not
     * started: ..."): draw as without. Called at all, done or not, the headset menu offers its DLSS page for the game
     * this session. Within the core, NGX and FSR have one user: Sim-QVFR's own DLSS for the games it runs itself, or
     * this service; whichever starts second is refused (those games never run beside a mod's game in one process). */
    int32_t (*upscale_start)(const struct SqvfrHost* host, void* device, const SqvfrUpscaleStart* start);
    /* A view's state now (SqvfrUpscaleState). Any thread, never blocks on the GPU. 1 answered; 0 not (no session, a
     * view outside 0-3, a struct too short): `state` untouched. */
    int32_t (*upscale_state)(const struct SqvfrHost* host, SqvfrUpscaleState* state);
    /* This frame's jitter for a view (SqvfrUpscaleJitter). Any thread. 1: draw the view with this jitter; 0: draw it
     * without (`jitter` 0, 0; the out fields still written), and still call upscale_evaluate: see SqvfrUpscaleJitter. */
    int32_t (*upscale_jitter)(const struct SqvfrHost* host, SqvfrUpscaleJitter* jitter);
    /* One view through the upscaler (SqvfrUpscaleView), on the thread that draws with `context`, the game's immediate
     * context, after the view's colour, depth and vectors are complete; at most once per view and frame. The core works
     * with its D3D11 hooks bypassed, never waits on the GPU, keeps no reference on the mod's textures after it returns
     * and puts the context's state back (everything but stream-output targets, which it doesn't touch). It makes or
     * remakes the view's feature as sizes, mode, preset, upscaler or the depth's convention change (a size change once
     * the size has held 500 ms; the view is left as drawn meanwhile). 1 done: the output rectangle holds the result; 0
     * not, the output untouched (off now, settling, refused or failed; a refusal's reason logged:
     * "upscale: <modId>: view <n>: refused: ..."). */
    int32_t (*upscale_evaluate)(const struct SqvfrHost* host, void* context, const SqvfrUpscaleView* view);
    /* The session's use ends, on the thread that draws with the game's immediate context: features released, the
     * upscaler shut down, nothing of the device held, the counters logged. `context`: that context, of the start's
     * `api` (api 0: the ID3D11DeviceContext of upscale_start's device; a later api's context the same way); null, or a
     * context of another device (logged), and the core takes the start's device's own immediate context. A new device
     * (the game made its device again) needs upscale_stop, then upscale_start with it. Not called, the core does the
     * same at the session's end on its own, on the thread that destroys the session (as its own DLSS does there).
     * upscale_start may be called again after. */
    void (*upscale_stop)(const struct SqvfrHost* host, void* context);

    /* ---- Appended to ABI 1 (2026-12-20): the D3D12 multi-view service ---- */

    /* The D3D12 multi-view service's table (SqvfrD3D12MultiView), the process's; read each of its entries only where
     * its `size` covers it. Null (an older core): not offered. */
    const SqvfrD3D12MultiView* (*d3d12_multiview)(void);
} SqvfrHost;

/* ---- mod -> core ---- */

/* Every entry takes the table's `self` first. "(query)" marks an int32_t answer where below 0 (or no entry) is the
 * core's default, named at each. Opaque pointers: `device` an ID3D11Device*, `eyes` ID3D11Texture2D*, `chain` an
 * XrSwapchain, `enumerate` the next layer's PFN_xrEnumerateSwapchainImages, `frameEnd` a const XrFrameEndInfo* (OpenXR's
 * own C structs). Entries marked "first-party" serve one of Sim-QVFR's own games: a community mod leaves them null
 * (sqvfr::Mod's default). AGENTS.md section 6 has the order the core calls them in and on which thread.
 *
 * Threads: the queries, early_start, instance_created, qvfr_start and the session entries come on the thread that makes
 * the OpenXR call (xrCreateInstance, xrCreateSession...); xrLocateViews' (qvfr_note_views, qvfr_set_gaze,
 * qvfr_jitter_views) and xrEndFrame's (frame_end, qvfr_frame_end, qvfr_take_frame, and the live qvfr_set_* calls right
 * after it) on the threads the game calls those on, which in many games aren't the thread that draws; with the D3D12
 * compositor, qvfr_take_frame comes when the game releases its eye image. Anything an entry
 * hands to your D3D11 observers crosses threads: make it atomic or lock it. */
typedef struct SqvfrMod {
    uint32_t size; /* sizeof(SqvfrMod) as the mod was built */
    uint32_t abi;  /* SQVFR_ABI_VERSION as the mod was built */
    void* self;    /* passed back as every entry's first argument */
    const char* gameId; /* the game this table is for (SqvfrHost::gameId): the core refuses a table for another */

    /* ---- What the game does: asked at the launch's start ---- */

    /* (query) The mod gives this game QVFR: the core then calls qvfr_start and offers the game QVFR's eye images.
     * Default 1: a mod without QVFR yet must answer 0, else its default qvfr_start refuses and the player sees the
     * "Sim-QVFR is off" notice. */
    int32_t (*has_qvfr)(void* self);
    /* (query, first-party) QVFR on a path of the mod's own with the core's QVFR off (has_qvfr 0). Default 0. */
    int32_t (*own_qvfr)(void* self, const wchar_t* ini);
    /* (query) The core's D3D12 compositor composes this game's views. Default: has_qvfr. A D3D11 game answers 0 and
     * qvfr_compose_d3d11 1. */
    int32_t (*qvfr_composable)(void* self);
    /* (query) Sim-QVFR's D3D11 compositor composes the views instead: one image holds all four in eye columns
     * (qvfr_eye_columns), each focus view placed by its frame record (or centred without one). Default 0. */
    int32_t (*qvfr_compose_d3d11)(void* self);
    /* (unused since 2.0.1) Was: Cheeky Foveated DLSS runs in this game. The core no longer calls it; the entry stays
     * so the table's layout is unchanged. */
    int32_t (*loads_cheeky)(void* self);
    /* (query) The game lays its views out in eye columns: each eye's image holds its outer view on top and its focus
     * view under it (host->view_rect says where); the core offers that taller eye image. Default 0: double-wide, the
     * views side by side. Answer as mod.json's "image" says (eyeColumns). */
    int32_t (*qvfr_eye_columns)(void* self);
    /* (query) With qvfr_eye_columns: all four views at one size (instanced layers in one viewport), each eye column one
     * view wide and two high, a view the larger of the outer and focus sizes. Default 0. "image": oneViewSize. */
    int32_t (*qvfr_one_view_size)(void* self);
    /* (query) Every view is an image of its own, each eye's submitted in a swapchain of its own: the core offers one
     * view size (the larger of the outer and focus sizes) as each eye's and composes from qvfr_views_atlas. Default 0.
     * "image": separateViews. */
    int32_t (*qvfr_separate_views)(void* self);
    /* (query) Live resolution works this run: qvfr_set_live_layout is applied. Default: mod.json's liveResolution. */
    int32_t (*qvfr_live_resolution)(void* self);
    /* (query) The game attaches OpenXR action sets (xrAttachSessionActionSets): the core's gaze and menu actions ride
     * along with them. 0: the game uses no OpenXR input, and the core attaches its own at xrBeginSession. Default 1. */
    int32_t (*attaches_action_sets)(void* self);
    /* (query) d3d11_session is wanted even when the core doesn't compose this game. Default 0. */
    int32_t (*observes_d3d11)(void* self);
    /* (query) A game without the core's QVFR (has_qvfr 0) that follows the gaze itself: the core sets up eye tracking
     * and calls qvfr_note_views and qvfr_set_gaze at every stereo xrLocateViews. With has_qvfr 1 the core does this
     * anyway when eye tracking is on. Default 0. */
    int32_t (*wants_gaze)(void* self);
    /* (query) A game whose QVFR runs through none of the core's compositors but still shows the overlay and headset
     * menu, and takes the menu's sizes live through live_view. Default 0. */
    int32_t (*shows_overlay)(void* self);
    /* Seconds the game may go without a frame (a loading screen) before the hang watch writes a dump; 0: the core's
     * default (30). */
    uint32_t (*hang_watch_s)(void* self);

    /* ---- The session ---- */

    /* First-party: the layer was loaded at the game's first vkCreateInstance (an early load), under the loader lock. */
    void (*early_start)(void* self, const wchar_t* ini);
    /* xrCreateInstance, before qvfr_start: `ini` the launch's settings copy, `mode` the core's own QVFR mode in effect
     * ("off" for a launch without it; also "off" on the focus-image path, where your focus_images table runs QVFR).
     * Check the game build here; log a line (ladder rung 2). */
    void (*instance_created)(void* self, const wchar_t* ini, const wchar_t* mode);
    /* xrEnumerateViewConfigurationViews (stereo), after qvfr_start: the eye image size the core offered the game (with
     * QVFR, the layout's: taller with eye columns). host->view_rect answers from here on. */
    void (*views_offered)(void* self, uint32_t width, uint32_t height);
    /* xrCreateSession. `probed`: Sim-QVFR's own diagnostics are on (first-party). */
    void (*session_created)(void* self, int32_t probed);
    /* xrCreateSession with a D3D11 binding, when the core composes D3D11 views or observes_d3d11 is 1: the game's
     * device (the core holds no reference for you: AddRef what you keep). Install your D3D11 hooks here. */
    void (*d3d11_session)(void* self, void* device);
    /* 1: xrBeginSession succeeded (views can be located from now); 0: at xrCreateSession (before session_created) and
     * at xrDestroySession. */
    void (*session_running)(void* self, int32_t running);
    /* xrDestroySession: let go of everything of the session (uninstall hooks, release the device's objects). A game
     * may create another session later in the same process. */
    void (*session_destroyed)(void* self);
    /* Every xrEndFrame, on the thread that calls it. Once a frame: host->d3d11_hooks_rescan, your counters. */
    void (*frame_end)(void* self);
    /* First-party: one of the game's swapchain images acquired (`enumerate` lists its images), about to be released,
     * or the swapchain destroyed (drop what you keep for `chain`; the handle may come back for another). */
    void (*swapchain_acquired)(void* self, uint64_t chain, uint32_t index, void* enumerate);
    void (*swapchain_releasing)(void* self, uint64_t chain);
    void (*swapchain_destroyed)(void* self, uint64_t chain);
    /* First-party: the frame the core submits, changed. Null: the frame as it was. */
    const void* (*adjust_frame_end)(void* self, const void* frameEnd, void* enumerate);
    /* The game fetched view `viewIndex`'s hidden-area mesh (xrGetVisibilityMaskKHR): it is for the FOV located then,
     * so a game that turns it into screen space has a mask for that FOV only. Notice only. */
    void (*visibility_mask_taken)(void* self, uint32_t viewIndex);

    /* ---- QVFR ---- */

    /* xrCreateInstance, before the game makes its renderer, when has_qvfr is 1: QVFR's launch settings. 0 refuses (a
     * build the mod doesn't know): the game runs as without Sim-QVFR and the player sees the "Sim-QVFR is off" notice
     * (call host->qvfr_off first to say why). */
    int32_t (*qvfr_start)(void* self, const SqvfrQvfrStart* start);
    /* Every stereo xrLocateViews while QVFR runs (or with wants_gaze): where each eye's focus box goes, as tangents
     * (x right, y up) off that eye's view axis, already converged and offset by the player's settings. `valid[e]` 0: no
     * turn for that eye. `gazeSample` 1: from a gaze sample, not the untracked default. */
    void (*qvfr_set_gaze)(void* self, const float tan[2][2], const int32_t valid[2], int32_t gazeSample);
    /* Live resolution: the new layout, from the next frame the game draws. Only lowering works live: the game keeps the
     * targets it launched with, and you draw into the part the new layout uses. */
    void (*qvfr_set_live_layout)(void* self, const SqvfrLayout* live);
    /* Live, right after xrEndFrame: the focus box as a share of each eye's tangent width and height, the cull box's
     * multiple of it, and eye tracking on. */
    void (*qvfr_set_live)(void* self, double focusFraction, double focusFractionY, double cullScale, int32_t gaze);
    /* Live: the focus shape the compositor composes (mod.json's focusMask) and the margin in focus-view texels. A game
     * that can, skips the focus views' texels outside it. */
    void (*qvfr_set_focus_mask)(void* self, int32_t on, const SqvfrFocusArea* area, int32_t marginTexels);
    /* Live: the part of the focus box the headset shows (shares: left, top, right, bottom; all of it 0 0 1 1). */
    void (*qvfr_set_focus_visible)(void* self, const float visible[4]);
    /* At launch: the focus box's feather, corner radius, outline and its colour, for a game composing its own box
     * (later changes come through live_view). */
    void (*qvfr_set_look)(void* self, double feather, double cornerRadius, int32_t border, const float color[4]);
    /* Live, with shows_overlay: the headset menu's sizes (SqvfrLiveView). */
    void (*live_view)(void* self, const SqvfrLiveView* view);
    /* At launch and at every settings change: Sim-QVFR's own DLSS settings; apply what changed. */
    void (*qvfr_set_dlss)(void* self, const SqvfrDlssSettings* settings);
    /* The game upscales with DLSS and the views keep their launch sizes (live resolution waits for the next launch). */
    int32_t (*qvfr_dlss_held)(void* self);
    /* The game's render and output target sizes (width, height) as last laid out; 0 before the first frame. */
    void (*qvfr_target_sizes)(void* self, int32_t render[2], int32_t output[2]);
    /* With qvfr_separate_views, a frame qvfr_views_atlas has no four views for: the part of each eye's image drawn
     * this frame, from its top-left, in pixels. 0: the eyes whole. */
    int32_t (*qvfr_eye_extent)(void* self, uint32_t width[2], uint32_t height[2]);
    /* With qvfr_separate_views, in xrEndFrame: one texture (an ID3D11Texture2D* of yours)
     * holding the frame's four views, the game's two eye images (`eyes`) copied in, and each view's region in it
     * (u0, v0, du, dv; view e the outer view of eye e, e + 2 its focus view). Null: nothing to compose this frame. */
    void* (*qvfr_views_atlas)(void* self, void* const eyes[2], float uv[4][4]);
    /* The record of the next frame to compose, in drawing order (the core takes one per frame it composes: the D3D11
     * compositor in xrEndFrame, the D3D12 one when the game releases its eye image, on that thread). 0: none, and the
     * core composes each focus box of the set size centred on its eye's view axis (a fixed box: the demo). Record
     * frames once the box moves (eye tracking) or the views change size per frame. */
    int32_t (*qvfr_take_frame)(void* self, SqvfrViews4Frame* frame);
    /* The latest record without taking it (the menu and overlay read it). */
    int32_t (*qvfr_latest_frame)(void* self, SqvfrViews4Frame* frame);
    /* Convergence: how far away the player looks, in metres (the depth at the focus box's centre); 0: the boxes stay
     * parallel. Any thread. The core's reader does the work: host->fixation_* (sqvfr::Fixation). Where to read:
     * qvfr_set_fixation_aim's tangents. */
    double (*qvfr_fixation_m)(void* self);
    /* Every xrLocateViews while QVFR runs: the views as the game gets them (its FOV per eye). */
    void (*qvfr_note_views)(void* self, const SqvfrView* views, uint32_t count);
    /* The game's stereo views just before it gets them: a game whose temporal upscaler is the mod's (DLSS) moves their
     * FOV by its sub-pixel jitter here. The core composes with the FOV as it was before. */
    void (*qvfr_jitter_views)(void* self, SqvfrView* views, uint32_t count);
    /* Every xrEndFrame while QVFR runs, after frame_end: your counters into the log. */
    void (*qvfr_frame_end)(void* self);
    /* How the focus views were drawn as of the last frame (the overlay's badge): SQVFR_MULTI_VIEW_*. Any thread. */
    int32_t (*qvfr_multi_view)(void* self);
    /* A D3D12 game whose mod renders the focus views itself (the core composes them): its table, for the process.
     * Null: none. Asked once at the launch's start when the launch runs QVFR (has_qvfr 1): a table puts the game on
     * the focus-image path (SqvfrFocusImages), the core's own views4 off. */
    const SqvfrFocusImages* (*focus_images)(void* self);

    /* ---- Everything else, by name ---- */

    /* A further table of the mod's by name, at exactly `version` (it starts with its own size, then its `self`), or
     * null. The core asks once, at load, for the one-game features of Sim-QVFR's own mods (road focus, car
     * lighting...); a community mod answers null. */
    const void* (*extension)(void* self, const char* name, uint32_t version);

    /* ---- Appended to ABI 1 (2026-12-01): QVFR with the focus views in the mod's own textures ----
     *
     * A mod using any of these sets "minSimQvfr": "2.0.0" in its mod.json (an older core's reading of this table stops
     * before them: it would offer the game the four views' size and never ask for the atlas's rects). For a game that
     * renders each view into a texture of its own, its mod running its own DLSS or TAA per view (an OpenVR game through
     * OpenComposite): the game draws its two eyes, the periphery, into the images it submits; the mod
     * draws the focus views into textures of its own and hands the core all four at xrEndFrame. Each with
     * qvfr_separate_views 1. */

    /* (query) With qvfr_separate_views: the focus views are images of the mod's own, so the core offers the game only
     * the outer view's size (times qvfr_offer_scale) and the game's two eye images hold the periphery alone; at each
     * xrEndFrame qvfr_views_atlas_rects (or qvfr_views_atlas) hands the core the four views. Default 0: each eye offered
     * the one view size, as qvfr_separate_views says. */
    int32_t (*qvfr_focus_own_targets)(void* self);
    /* (query) With qvfr_focus_own_targets: the outer view's size the core offers the game, times this (each axis), at the
     * launch with its layout (`layout`, never null). Above 1: room in the game's targets beside the eyes it draws (a game
     * whose views can't be smaller than the targets it makes, drawing each eye at the periphery's size in their
     * corner). Not a query of the -1 kind: an answer outside (0, 16) is 1. Default 1: as asked. */
    double (*qvfr_offer_scale)(void* self, const SqvfrLayout* layout);
    /* (query) The mod runs the focus views' DLSS (or another upscaler) itself: the headset menu's DLSS page offers the
     * focus views' mode and preset, and qvfr_set_dlss comes at launch and at every settings change (focusScale,
     * focusPreset...) as for a game with Sim-QVFR's own DLSS. Default 0. */
    int32_t (*qvfr_focus_dlss)(void* self);
    /* qvfr_views_atlas with each eye's region of the image it submitted (`rects`: x, y, width, height per eye, the
     * projection views' imageRect: a game whose eyes are halves of one double-wide image in each swapchain has its eye's
     * half here). Null entry: the core calls qvfr_views_atlas. Null texture: nothing to compose this frame. */
    void* (*qvfr_views_atlas_rects)(void* self, void* const eyes[2], const int32_t rects[2][4], float uv[4][4]);
    /* (query) The game destroys its swapchains on another thread than the one that ends its frames, while that one
     * renders (OpenComposite games: the runtime's destroy used the game's D3D11 immediate context unprotected, and the
     * driver crashed at track loads): the core then hands such a destroy to the runtime at the next xrEndFrame, on that
     * thread (swapchain_destroyed still comes at once). Default 0. */
    int32_t (*defer_swapchain_destroy)(void* self);

    /* ---- Appended to ABI 1 (2026-12-02): Sim-QVFR's frame generation ----
     *
     * Frame generation runs only in a game whose mod reports motion vectors (framegen_caps); a table too short for
     * these, or null entries, leave it off there ("framegen: off (this game's mod delivers no motion vectors yet)"). The
     * core asks in xrEndFrame, on the thread that calls it, while it composes with the D3D11 compositor. */

    /* What the mod delivers to frame generation (`out` an out struct, its `size` set by the core; the mod writes as far as
     * that reaches). Not offered: nothing. */
    void (*framegen_caps)(void* self, SqvfrFramegenCaps* out);
    /* View `view`'s inputs for the frame being submitted (0-1 the eyes, 2-3 their focus views; `out` an out struct). 1
     * filled, 0 none this frame (the generated frame repeats the real one). */
    int32_t (*framegen_view)(void* self, int32_t view, SqvfrFramegenView* out);
    /* With qvfr_separate_views: the UI mask for the atlas qvfr_views_atlas gave this frame, laid out as it (an
     * ID3D11Texture2D*, R8_UNORM: 1 - the game's UI coverage), or null. Frame generation keeps the real frame's pixels
     * where the UI is. Right after qvfr_views_atlas, on the same thread. */
    void* (*qvfr_ui_mask)(void* self);

    /* ---- Appended to ABI 1 (2026-12-03): convergence's aim ----
     *
     * A mod reading it sets "minSimQvfr": "2.0.0" in its mod.json only if it can't do without: an older core never
     * calls it, and the mod then reads at the box's centre as before. */

    /* Every stereo xrLocateViews while QVFR runs, before qvfr_set_gaze: where to read the scene depth for
     * qvfr_fixation_m, as the left eye's tangents (x right, y up) of the gaze, or of straight ahead without eye
     * tracking, with no convergence and the player's box offset applied. `valid` 0: none (read at the focus box's centre).
     * Read here, not at qvfr_set_gaze's converged centre: that centre moves with the distance found, so at a depth edge
     * the read chased its own result (0.67 <-> 2.2 m every 120-230 ms, the boxes swinging 2 degrees). */
    void (*qvfr_set_fixation_aim)(void* self, const float tan[2], int32_t valid);

    /* ---- Appended to ABI 1 (2026-12-08): the periphery's size at the next start ----
     *
     * An older core's reading of this table stops before it: its headset menu shows no such note, nothing else
     * changes. */

    /* (query) With qvfr_live_resolution 1: the periphery's size (its resolution and the eye scale) applies only when the
     * game next starts (a game that makes its eye targets once, at its start), while the focus sizes stay live: the
     * headset menu says so on its resolution rows. Default 0: the periphery as live as qvfr_live_resolution says. */
    int32_t (*qvfr_periphery_next_start)(void* self);
} SqvfrMod;

/* The mod's one export (SQVFR_MOD_ENTRY_NAME). `host` lives for the process. Null: the mod refuses this core (it logs
 * why through host->log first). */
typedef const SqvfrMod* (*SqvfrModEntry)(const SqvfrHost* host);

#ifdef __cplusplus
}  /* extern "C" */
#endif

#endif /* SIM_QVFR_MOD_API_H */
