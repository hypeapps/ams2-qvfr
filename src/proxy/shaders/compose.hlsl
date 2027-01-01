// Quad views composition (M4.4, M7): one full-screen triangle per eye over the 1:1 grid. Outer covers the whole grid and
// is scaled bilinearly; focus fills its window (pixel for pixel when its texture has the window's size, bilinearly
// otherwise) and is blended into outer at the window edge, inside the hidden margin. Views are _SRGB where the format
// allows, so filtering and blending run on linear values and untouched focus pixels come out bit for bit.
// Soft edge: the curve of the Quad-Views-Foveated layer by Matthieu Bucchianeri (ProjectionPS.hlsl, MIT License,
// https://github.com/mbucchia/Quad-Views-Foveated) without its 0.5 floor, or the pre-M7 one (legacyEdge). The game
// renders bloom, haze and the upscaler per view, so the focus edge differs a little from outer; a weight that jumps to
// 0.5 there shows that difference as a line.
// Debug overlay (M4.5): the edges of the blend band (red as the focus frame in the settings GUI's preview: where the
// focus starts to show; green: from where it is fully sharp) and the gaze point (white ring, blue when frozen).
//
// QVFR_FILTER: the second pixel shader, with a sharpening filter on the focus image ([quad] focus_sharpening). The
// filters read the focus in steps of one output pixel. LumaSharpen and FXAA2 measure brightness on a square root (near the sRGB curve)
// and mix colors linearly.
// - CAS: AMD FidelityFX Contrast Adaptive Sharpening (MIT License, https://github.com/GPUOpen-Effects/FidelityFX-CAS),
//   its sharpen-only filter with the better diagonals.
// - LumaSharpen: the "normal" pattern of LumaSharpen by CeeJay.dk (MIT License, https://github.com/CeeJayDK/SweetFX).
// - FXAA2: the mod's own code of the second version of FXAA, an algorithm by Timothy Lottes (NVIDIA): it blurs along
//   the edge that the brightness of the pixel's four corners shows.

cbuffer Params : register(b0) {
    float2 gridSize;     // output size in pixels (the 1:1 grid)
    float2 focusOrigin;  // top left corner of the focus window, grid pixels
    float2 focusSize;    // focus window size, grid pixels
    float margin;        // hidden band at the focus edge (guard band), grid pixels
    float feather;       // legacyEdge: blend band inside the margin, grid pixels (> 0)
    float2 gaze;         // gaze point, grid pixels
    float gazeMode;      // 0 = no gaze, 1 = live, 2 = frozen
    float overlay;       // 1 = draw the debug overlay
    float smoothen;      // mbucchia's smoothen_focus_view_edges (0 = hard edge)
    float legacyEdge;    // 1 = the pre-M7 curve over `feather`
    float exact;         // 1 = the focus texture has the window's size: pixels are loaded, not filtered
    float filterKind;    // QVFR_FILTER: 1 = LumaSharpen, 2 = CAS, 3 = FXAA2, 4 = FXAA2 and CAS
    float2 filterStep;   // QVFR_FILTER: one output pixel (a focus pixel when those are larger), focus texture 0..1
    float filterStrength;  // QVFR_FILTER: sharpening, 0..1
    float pad;
    float2 gridOrigin;   // where the grid starts in the output (a view crop)
    float2 pad2;
    float4 outerUv;      // the part of the outer texture over the grid: offset, size
};

Texture2D outerTex : register(t0);
Texture2D focusTex : register(t1);
SamplerState linearClamp : register(s0);

float4 VSMain(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

// 1 on a rectangle outline at distance d (per axis) from the focus window edge (lines `width` pixels wide), else 0.
float Outline(float2 q, float2 d, float width) {
    float2 lo = d, hi = focusSize - d;
    bool inside = all(q >= lo - width * 0.5) && all(q <= hi + width * 0.5);
    float2 e = min(abs(q - lo), abs(q - hi));
    return inside && min(e.x, e.y) <= width * 0.5 ? 1 : 0;
}

// Focus weight at q (pixel center in window pixels).
float FocusWeight(float2 q) {
    if (legacyEdge > 0) {
        float2 e = min(q, focusSize - q);
        float w = saturate((min(e.x, e.y) - margin) / feather);
        return w * w * (3 - 2 * w);
    }
    float2 uv = (q - margin) / (focusSize - 2 * margin);  // 0..1 over the shown focus
    if (any(uv <= 0) || any(uv >= 1)) return 0;
    if (smoothen <= 0) return 1;
    float2 s = smoothstep(0, smoothen, uv) - smoothstep(1 - smoothen, 1, uv);
    return s.x * s.y;  // from 0 on the shown edge: mbucchia's max(0.5, ...) leaves a visible line there
}

#ifdef QVFR_FILTER
float3 Tap(float2 uv, float x, float y) {
    return focusTex.SampleLevel(linearClamp, uv + float2(x, y) * filterStep, 0).rgb;
}

float Brightness(float3 c) { return sqrt(dot(c, float3(0.2126, 0.7152, 0.0722))); }

// Sharpens by the pixel's difference in brightness from `blur`, at most `limit`; the same step on every channel. A pixel
// keeps at least half its brightness, so dark ones beside bright ones do not turn black.
float3 SharpenLuma(float3 c, float blur, float strength, float limit) {
    const float own = Brightness(c);
    const float3 s = max(sqrt(c) + clamp((own - blur) * strength, -min(limit, own / 2), limit), 0);
    return s * s;
}

// AMD's CAS of e with its 3 x 3 neighborhood: cross = b d f h, corners = a c g i.
float3 SharpenCas(float3 e, float3 cross[4], float3 corners[4]) {
    float3 lo = min(e, min(min(cross[0], cross[1]), min(cross[2], cross[3])));
    float3 hi = max(e, max(max(cross[0], cross[1]), max(cross[2], cross[3])));
    lo += min(lo, min(min(corners[0], corners[1]), min(corners[2], corners[3])));
    hi += max(hi, max(max(corners[0], corners[1]), max(corners[2], corners[3])));
    float3 amount = sqrt(saturate(min(lo, 2 - hi) / max(hi, 1e-5)));
    float3 w = -amount / lerp(8, 5, filterStrength);
    float3 c = saturate(((cross[0] + cross[1] + cross[2] + cross[3]) * w + e) / (1 + 4 * w));
    return lerp(e, c, filterStrength);
}

// The focus pixel c at uv, filtered.
float3 Filter(float3 c, float2 uv) {
    const bool fxaa = filterKind > 2.5;
    const bool cas = filterKind > 3.5 || (filterKind > 1.5 && !fxaa);
    const float r = cas && !fxaa ? 1 : 0.5;  // half a pixel: each corner is the average of four pixels
    float3 corners[4] = {Tap(uv, -r, -r), Tap(uv, r, -r), Tap(uv, -r, r), Tap(uv, r, r)};
    const float4 b = float4(Brightness(corners[0]), Brightness(corners[1]), Brightness(corners[2]),
                            Brightness(corners[3]));
    const float blur = dot(b, 0.25);
    [branch] if (fxaa) {
        const float own = Brightness(c);
        const float lo = min(own, min(min(b.x, b.y), min(b.z, b.w)));
        const float hi = max(own, max(max(b.x, b.y), max(b.z, b.w)));
        // Along the edge, across the brightness gradient: long where the edge is nearly horizontal or vertical, up to 8 pixels.
        float2 along = float2(b.z + b.w - b.x - b.y, b.x + b.z - b.y - b.w);
        along = clamp(along / (min(abs(along.x), abs(along.y)) + max(blur / 8, 1.0 / 128)), -8, 8);
        const float2 n = along / 6, f = along / 2;
        const float3 near = (Tap(uv, -n.x, -n.y) + Tap(uv, n.x, n.y)) / 2;
        const float3 wide = near / 2 + (Tap(uv, -f.x, -f.y) + Tap(uv, f.x, f.y)) / 4;
        const float reach = Brightness(wide);
        c = reach < lo || reach > hi ? near : wide;  // the far samples left the edge
    }
    [branch] if (cas) {
        float3 cross[4] = {Tap(uv, 0, -1), Tap(uv, -1, 0), Tap(uv, 1, 0), Tap(uv, 0, 1)};
        c = SharpenCas(c, cross, corners);
    } else {
        c = SharpenLuma(c, blur, (fxaa ? 2 : 4) * filterStrength, fxaa ? 0.05 : 0.1);
    }
    return c;
}
#endif

float4 PSMain(float4 pos : SV_Position) : SV_Target {
    float2 at = pos.xy - gridOrigin;  // grid pixels
    float4 c = outerTex.SampleLevel(linearClamp, outerUv.xy + at / gridSize * outerUv.zw, 0);
    float2 q = at - focusOrigin;  // pixel center in window pixels
    float w = FocusWeight(q);
    [branch] if (w > 0) {
        float4 f = exact > 0 ? focusTex.Load(int3(q, 0)) : focusTex.SampleLevel(linearClamp, q / focusSize, 0);
#ifdef QVFR_FILTER
        f.rgb = Filter(f.rgb, q / focusSize);
#endif
        c = w < 1 ? lerp(c, f, w) : f;  // exact focus pixels where the weight is 1
    }
    [branch] if (overlay > 0) {
        const float lineW = 6;
        float2 sharp = legacyEdge > 0 ? margin + feather : margin + smoothen * (focusSize - 2 * margin);
        if (Outline(q, margin, lineW) > 0) c = float4(1, 0.102, 0.069, 1);  // #ff5a4a (linear, written to sRGB)
        if (Outline(q, sharp, lineW) > 0) c = float4(0, 1, 0.2, 1);
        if (gazeMode > 0) {
            float r = length(at - gaze);
            if (abs(r - 36) <= 5 || r <= 6) c = gazeMode > 1 ? float4(0.1, 0.4, 1, 1) : float4(1, 1, 1, 1);
        }
    }
    return c;
}
