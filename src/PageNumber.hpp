// SpaceCube page number: the front face's workspace number in a screen corner, turning in 3D with the cube.
// BSD-3-Clause.
// WHAT: geometry (draws(): clip-space lines and fills from pos / zoom / ring only) and its GL draw-along.
// WHY a screen-space draw-along and not a face texture: it is drawn flat in front at screen corner coordinates
// with its own perspective (poseDraws), so it needs no face of its own.
// Provenance: this feature (glyph font, layout, turn/crossfade and fade rules, the line/fill shader) is
// Jakob Widmann's own earlier work (a "page number" patch series of his); none of it is upstream code.
#pragma once
#include <string>
#include <vector>

namespace SpaceCube::PageNumber {
    // Fixed values (only six options; the page number has none). The
    // former option paths are gone (on / corner / persist switches, colour parsing, the page_number_* fields): bottom-right
    // corner, white at 0xd9, fades in with the zoom-out. The colour is the theme's text colour, white
    // only as the fallback (PageNumber.cpp readThemeColor).
    struct SOpts {
        float sizePx    = 112.f;
        float color[3]  = {1.f, 1.f, 1.f};
        float alpha     = 0xd9 / 255.f;
        float depth     = 0.16f; // extrusion depth, fraction of the digit height
        float outlinePx = 1.2f;
        float fillAlpha = 0.2f;
    };
    // one draw: a line a -> b (fill = false; line = half width px, hw = quad half width px) or a flat quad a b c d
    struct SDraw {
        float a[4]{}, b[4]{}, c[4]{}, d[4]{};
        float col[3]{};
        float alpha = 0, line = 0, hw = 0;
        bool  fill  = false;
    };
    // pos: the ring position (face index, fractional mid-turn), n faces showing workspaces 1..n; zoom 0..1.
    // Clip-space draws for a W x H screen (y down), back to front.
    std::vector<SDraw> draws(int n, double pos, double zoom, float W, float H, const SOpts& o);

    // plugin side (PageNumber.cpp)
    void init();
    // Render.cpp calls this once per cube frame, after the ring and before the special workspace / top layers
    // W, H: the upright screen size; xf: the ring's turn into the monitor buffer (column-major mat2, Render.cpp screenTurn)
    void drawAlong(int n, double pos, double zoom, float W, float H, const float* xf);
    void exit();
    void themeChanged(); // re-read the theme text colour (config reload)
}
