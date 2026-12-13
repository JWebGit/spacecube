// SpaceCube page number. BSD-3-Clause. See PageNumber.hpp.
#include "PageNumber.hpp"
#include "StateFile.hpp"
#include "Common.hpp"
#include <hyprland/src/render/OpenGL.hpp>
#include <GLES3/gl32.h>
#include <algorithm>
#include <cmath>
#include <set>
#include <string>

namespace {
    constexpr float GLYPH_W = 0.6f, GLYPH_T = 0.17f, GLYPH_ADV = 0.76f;
    constexpr float SWAP_FADE = 0.1745f; // radians: old and new numbers crossfade 80..100 degrees (edge-on)

    struct SRect {
        float u0, v0, u1, v1;
    };
    struct SGlyph {
        std::vector<SRect> cells, edges, corners;
    };

    // squared digits on a 3 x 5 cell grid; cells = filled rectangles, edges = merged outline segments,
    // corners = every outline vertex (each gets a line into depth)
    const SGlyph& glyph(int digit) {
        static const char* const  FONT[10][5] = {{"111", "101", "101", "101", "111"}, {"110", "010", "010", "010", "111"}, {"111", "001", "111", "100", "111"},
                                                 {"111", "001", "011", "001", "111"}, {"101", "101", "111", "001", "001"}, {"111", "100", "111", "001", "111"},
                                                 {"111", "100", "111", "101", "111"}, {"111", "001", "001", "001", "001"}, {"111", "101", "111", "101", "111"},
                                                 {"111", "101", "111", "001", "111"}};
        static std::vector<SGlyph> cache;
        if (cache.empty()) {
            const float t = GLYPH_T, W = GLYPH_W, m = (1.f - 3.f * t) * 0.5f;
            const float X[4] = {0.f, t, W - t, W};
            const float V[6] = {1.f, 1.f - t, 1.f - t - m, t + m, t, 0.f}; // grid lines, top to bottom
            for (int g = 0; g < 10; ++g) {
                SGlyph G;
                auto   on = [&](int r, int c) { return r >= 0 && r < 5 && c >= 0 && c < 3 && FONT[g][r][c] == '1'; };
                for (int r = 0; r < 5; ++r)
                    for (int c = 0; c < 3; ++c)
                        if (on(r, c))
                            G.cells.push_back({X[c], V[r + 1], X[c + 1], V[r]});
                std::set<std::pair<int, int>> vs;
                for (int i = 0; i <= 5; ++i)
                    for (int c = 0; c < 3;) {
                        const int side = (int)on(i, c) - (int)on(i - 1, c);
                        if (!side) {
                            ++c;
                            continue;
                        }
                        int e = c + 1;
                        while (e < 3 && (int)on(i, e) - (int)on(i - 1, e) == side)
                            ++e;
                        G.edges.push_back({X[c], V[i], X[e], V[i]});
                        vs.insert({c, i});
                        vs.insert({e, i});
                        c = e;
                    }
                for (int c = 0; c <= 3; ++c)
                    for (int r = 0; r < 5;) {
                        const int side = (int)on(r, c) - (int)on(r, c - 1);
                        if (!side) {
                            ++r;
                            continue;
                        }
                        int e = r + 1;
                        while (e < 5 && (int)on(e, c) - (int)on(e, c - 1) == side)
                            ++e;
                        G.edges.push_back({X[c], V[r], X[c], V[e]});
                        vs.insert({c, r});
                        vs.insert({c, e});
                        r = e;
                    }
                for (const auto& [c, i] : vs)
                    G.corners.push_back({X[c], V[i], X[c], V[i]});
                cache.push_back(std::move(G));
            }
        }
        return cache[std::clamp(digit, 0, 9)];
    }

    struct SPose {
        int   ws = 0;
        float theta = 0, weight = 1;
        int   wsFrom = 0, wsTo = 0;
        float blend = 0;
    };

    // the number turns about its vertical axis with the cube, 180 degrees per face step (eased), and swaps to
    // the next workspace edge-on (crossfade), so it never reads mirrored
    std::vector<SPose> poses(int n, double x) {
        std::vector<SPose> out;
        if (n <= 0 || !std::isfinite(x))
            return out;
        double f = std::floor(x), t = x - f;
        if (t > 1.0 - 1e-5) {
            f += 1.0;
            t = 0.0;
        }
        auto        wsAt = [&](double k) { return (int)(((long long)k % n + n) % n) + 1; };
        const float e    = (float)(t * t * (3.0 - 2.0 * t));
        const float phi  = e * (float)M_PI;
        SPose       po{wsAt(f), -phi, 1.f}, pn{wsAt(f + 1.0), (float)M_PI - phi, 1.f};
        if (t > 0.0)
            for (SPose* p : {&po, &pn}) {
                p->wsFrom = wsAt(f);
                p->wsTo   = wsAt(f + 1.0);
                p->blend  = e;
            }
        float w = std::clamp((phi - ((float)M_PI / 2 - SWAP_FADE)) / (2.f * SWAP_FADE), 0.f, 1.f);
        w       = w * w * (3.f - 2.f * w);
        po.weight = 1.f - w;
        pn.weight = w;
        if (w < 1.f)
            out.push_back(po);
        if (w > 0.f)
            out.push_back(pn);
        return out;
    }

    // Emit screen-space line/fill draws for one posed number (a face's workspace) at the bottom-right corner.
    void poseDraws(std::vector<SpaceCube::PageNumber::SDraw>& out, const SPose& pose, float alpha, float W, float H, const SpaceCube::PageNumber::SOpts& o) {
        using SpaceCube::PageNumber::SDraw;
        if (pose.ws <= 0 || alpha <= 0.f || o.alpha <= 0.f || W < 2.f || H < 2.f)
            return;
        const std::string digits = std::to_string(pose.ws);
        // sized by the screen's short side (its height on a landscape screen, as before): a monitor turned to portrait
        // shows the number at the same size as unturned, not 1920 / 1080 times bigger.
        const float       px     = std::min(W, H) / 1080.f;
        const float       h      = std::clamp(o.sizePx, 8.f, 400.f) * px; // glyph unit = cap height
        const float       adv    = GLYPH_ADV * h;
        auto              totOf  = [&](int ws) { return (std::to_string(ws).size() - 1) * adv + GLYPH_W * h; };
        const float       tot    = totOf(pose.ws);
        const float       mx = 0.75f * h, my = 0.75f * h;
        // the fixed corner, bottom right (no corner option)
        auto              cxOf  = [&](float tw) { return W - mx - 0.5f * tw; };
        // during a turn the pivot slides from the old number's centre to the new one's
        const float cx = pose.wsFrom > 0 && pose.wsTo > 0 ? cxOf(totOf(pose.wsFrom)) + (cxOf(totOf(pose.wsTo)) - cxOf(totOf(pose.wsFrom))) * pose.blend : cxOf(tot);
        const float cy = H - my - 0.5f * h; // screen px, y down
        const float F  = 6.f * std::max(tot, h);                   // viewing distance (gentle perspective)
        const float ct = std::cos(pose.theta), st = std::sin(pose.theta);
        const float dz = std::clamp(o.depth, 0.f, 1.f) * h;
        struct V4 {
            float x, y, z, w;
        };
        auto clip = [&](float X, float Y, float Z) { // turns about the middle of the depth
            const float zz = Z + 0.5f * dz;
            const float rx = X * ct + zz * st, ry = Y, rz = -X * st + zz * ct - 0.5f * dz;
            const float s  = F / std::max(F - rz, 1e-3f);
            const float sx = cx + rx * s, sy = cy - ry * s;
            const float w  = 1.f / s;
            return V4{(sx / W * 2.f - 1.f) * w, (sy / H * 2.f - 1.f) * w, 0.f, w};
        };
        const float a = std::clamp(alpha * pose.weight, 0.f, 1.f) * std::clamp(o.alpha, 0.f, 1.f);
        if (a <= 0.f)
            return;
        const float hl   = std::clamp(o.outlinePx, 0.3f, 20.f) * 0.5f * px;
        auto        base = [&](float shade, float al) {
            SDraw d;
            d.alpha = al;
            for (int k = 0; k < 3; ++k)
                d.col[k] = o.color[k] * shade;
            return d;
        };
        auto cp   = [](const V4& v, float* dst) { dst[0] = v.x, dst[1] = v.y, dst[2] = v.z, dst[3] = v.w; };
        auto line = [&](float shade, float al, const V4& A, const V4& B) {
            SDraw d = base(shade, al);
            cp(A, d.a);
            cp(B, d.b);
            d.line = hl;
            d.hw   = hl + 1.2f;
            out.push_back(d);
        };
        // a pencil sketch of an extruded block number, back to front: back outline, a line into depth from
        // every corner, the flat front fill, the front outline
        for (int pass = 0; pass < 4; ++pass)
            for (size_t i = 0; i < digits.size(); ++i) {
                const SGlyph& G  = glyph(digits[i] - '0');
                const float   x0 = -0.5f * tot + i * adv;
                auto          P  = [&](float u, float v, float z) { return clip(x0 + u * h, (v - 0.5f) * h, z); };
                if (pass == 0 && dz > 0.f)
                    for (const SRect& e : G.edges)
                        line(0.7f, a * 0.6f, P(e.u0, e.v0, -dz), P(e.u1, e.v1, -dz));
                if (pass == 1 && dz > 0.f)
                    for (const SRect& c : G.corners)
                        line(0.85f, a * 0.8f, P(c.u0, c.v0, 0.f), P(c.u0, c.v0, -dz));
                if (pass == 2 && o.fillAlpha > 0.f)
                    for (const SRect& c : G.cells) {
                        SDraw d = base(1.f, a * std::clamp(o.fillAlpha, 0.f, 1.f));
                        cp(P(c.u0, c.v0, 0.f), d.a);
                        cp(P(c.u1, c.v0, 0.f), d.b);
                        cp(P(c.u0, c.v1, 0.f), d.c);
                        cp(P(c.u1, c.v1, 0.f), d.d);
                        d.fill = true;
                        out.push_back(d);
                    }
                if (pass == 3)
                    for (const SRect& e : G.edges)
                        line(1.f, a, P(e.u0, e.v0, 0.f), P(e.u1, e.v1, 0.f));
            }
    }

}

namespace SpaceCube::PageNumber {
    std::vector<SDraw> draws(int n, double pos, double zoom, float W, float H, const SOpts& o) {
        std::vector<SDraw> out;
        // fades in with the zoom-out (fixed, no persist option)
        const float t     = std::clamp(((float)zoom - 0.02f) / 0.2f, 0.f, 1.f);
        const float alpha = t * t * (3.f - 2.f * t);
        if (alpha <= 0.f)
            return out;
        for (const SPose& p : poses(n, pos))
            poseDraws(out, p, alpha, W, H, o);
        return out;
    }
}


// ---- plugin side: options, theme colour, GL
namespace {
    using namespace SpaceCube;
    const char* NVS = R"(#version 300 es
uniform vec4 pa;
uniform vec4 pb;
uniform vec4 pc;
uniform vec4 pd;
uniform vec2 halfPx;
uniform float hw;
uniform float fill;
uniform mat2 xf; // upright screen -> monitor buffer, the ring's turn (Render.cpp screenTurn)
in vec2 pos;
out vec2 vT;
out float vLen;
void main() {
    if (fill > 0.5) {
        float s = pos.x + 0.5, t = pos.y + 0.5;
        vec4 c = mix(mix(pa, pb, s), mix(pc, pd, s), t);
        gl_Position = vec4(xf * c.xy, 0.0, c.w);
        vT = vec2(0.0);
        vLen = 1.0;
        return;
    }
    vec2 a = pa.xy / pa.w * halfPx, b = pb.xy / pb.w * halfPx;
    vec2 d = b - a;
    float len = length(d);
    vec2 dir = len > 1e-3 ? d / len : vec2(1.0, 0.0);
    vec2 n = vec2(-dir.y, dir.x);
    float t = pos.x + 0.5;
    vec2 p = mix(a - dir * hw, b + dir * hw, t) + n * (pos.y * 2.0) * hw;
    vT = vec2(mix(-hw, len + hw, t), pos.y * 2.0 * hw);
    vLen = len;
    gl_Position = vec4(xf * (p / halfPx), 0.0, 1.0);
}
)";
    const char* NFS = R"(#version 300 es
precision highp float;
uniform float alpha;
uniform float line;   // half width px
uniform float fill;
uniform vec3 col;
in vec2 vT;
in float vLen;
out vec4 frag;
void main() {
    if (fill > 0.5) { frag = vec4(col * alpha, alpha); return; }
    float along = max(max(-vT.x, vT.x - vLen), 0.0);
    float dist = length(vec2(along, vT.y));
    float hwl = max(line, 0.15);
    float a = clamp(hwl + 0.5 - dist, 0.0, 1.0) * min(1.0, 2.0 * hwl) * alpha;
    frag = vec4(col * a, a);
}
)";
    GLuint g_prog = 0, g_vao = 0, g_vbo = 0;
    bool   g_failed = false;
    GLint  g_uPa = -1, g_uPb = -1, g_uPc = -1, g_uPd = -1, g_uHalf = -1, g_uHw = -1, g_uFill = -1, g_uAlpha = -1, g_uLine = -1, g_uCol = -1, g_aPos = -1, g_uXf = -1;
    PageNumber::SOpts g_o; // fixed values (PageNumber.hpp); the colour is the theme's (readTheme)

    // The theme colour, with white as the fallback: the number is drawn in the Omarchy theme's text colour, `foreground = "#rrggbb"` in
    // $XDG_STATE_HOME/omarchy/current/theme/colors.toml (~/.local/state/...; omarchy-theme-set replaces that folder and then
    // reloads Hyprland). Read at load and at every config reload (main.cpp config.reloaded), never per frame, no timer.
    // Anything else (no file, no / broken foreground line, no theme at all) gives white, the old fixed colour, so the number
    // never goes invisible and a half-read value never becomes black.
    void readThemeColor() {
        float             rgb[3] = {1.f, 1.f, 1.f};
        std::string       text;
        StateFile::SStamp st;
        // bounded, never blocking (StateFile::readBounded): a FIFO, a device, a directory or a file over 64 KiB gives
        // white at once. Symlinks are followed: a theme folder or colors.toml may be a link into the theme's own folder.
        const auto r = StateFile::readBounded(StateFile::xdgDir("XDG_STATE_HOME", "/.local/state") + "/omarchy/current/theme/colors.toml",
                                              StateFile::kMaxBytes, true, text, st);
        size_t     pos = 0;
        while (r == StateFile::EResult::OK && pos < text.size()) {
            size_t end = text.find('\n', pos);
            if (end == std::string::npos)
                end = text.size();
            const std::string line = text.substr(pos, end - pos);
            pos                    = end + 1;
            const auto k = line.find_first_not_of(" \t");
            if (k == std::string::npos || line.compare(k, 10, "foreground") != 0)
                continue;
            const auto eq = line.find_first_not_of(" \t", k + 10);
            if (eq == std::string::npos || line[eq] != '=')
                continue;
            const auto h = line.find('#', eq);
            if (h == std::string::npos || h + 7 > line.size())
                break; // a broken value: white
            const std::string hex = line.substr(h + 1, 6);
            if (hex.find_first_not_of("0123456789abcdefABCDEF") != std::string::npos)
                break;
            const unsigned v = (unsigned)std::stoul(hex, nullptr, 16);
            rgb[0] = ((v >> 16) & 255) / 255.f, rgb[1] = ((v >> 8) & 255) / 255.f, rgb[2] = (v & 255) / 255.f;
            break;
        }
        for (int i = 0; i < 3; ++i)
            g_o.color[i] = rgb[i];
    }

    GLuint compile(GLenum type, const char* src) {
        GLuint s = glCreateShader(type);
        glShaderSource(s, 1, &src, nullptr);
        glCompileShader(s);
        GLint ok = 0;
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            glDeleteShader(s);
            return 0;
        }
        return s;
    }
    // WHY lazily at the first draw: the draw-along runs with Hyprland's GL context current; at load it may not be
    bool glInit() {
        if (g_prog || g_failed)
            return g_prog != 0;
        GLuint vs = compile(GL_VERTEX_SHADER, NVS), fs = compile(GL_FRAGMENT_SHADER, NFS);
        if (vs && fs) {
            g_prog = glCreateProgram();
            glAttachShader(g_prog, vs);
            glAttachShader(g_prog, fs);
            glLinkProgram(g_prog);
            GLint ok = 0;
            glGetProgramiv(g_prog, GL_LINK_STATUS, &ok);
            if (!ok) {
                glDeleteProgram(g_prog);
                g_prog = 0;
            }
        }
        if (vs)
            glDeleteShader(vs);
        if (fs)
            glDeleteShader(fs);
        if (!g_prog) {
            g_failed = true; // WHY no retry: the same shaders fail the same way; one log line, no per-frame cost
            logErr("page number shaders failed to build: no page number");
            return false;
        }
        g_uPa    = glGetUniformLocation(g_prog, "pa");
        g_uPb    = glGetUniformLocation(g_prog, "pb");
        g_uPc    = glGetUniformLocation(g_prog, "pc");
        g_uPd    = glGetUniformLocation(g_prog, "pd");
        g_uHalf  = glGetUniformLocation(g_prog, "halfPx");
        g_uHw    = glGetUniformLocation(g_prog, "hw");
        g_uFill  = glGetUniformLocation(g_prog, "fill");
        g_uAlpha = glGetUniformLocation(g_prog, "alpha");
        g_uLine  = glGetUniformLocation(g_prog, "line");
        g_uCol   = glGetUniformLocation(g_prog, "col");
        g_uXf    = glGetUniformLocation(g_prog, "xf");
        g_aPos   = glGetAttribLocation(g_prog, "pos");
        glGenVertexArrays(1, &g_vao);
        glGenBuffers(1, &g_vbo);
        // WHY uploaded once into our own VAO: the unit quad never changes; the core rebinds its own
        // VAO / VBO after the draw-alongs (Render.cpp draw-along)
        static const float unit[12] = {-0.5f, -0.5f, 0.5f, -0.5f, 0.5f, 0.5f, -0.5f, -0.5f, 0.5f, 0.5f, -0.5f, 0.5f};
        glBindVertexArray(g_vao);
        glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
        glBufferData(GL_ARRAY_BUFFER, sizeof(unit), unit, GL_STATIC_DRAW);
        glEnableVertexAttribArray(g_aPos);
        glVertexAttribPointer(g_aPos, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(float), (void*)0);
        return true;
    }
    // page-number geometry for this frame, then the line/fill shader (called from PageNumber::drawAlong)
    void draw(int n, double pos, double zoom, float W, float H, const float* xf) {
        const auto list = PageNumber::draws(n, pos, zoom, W, H, g_o);
        if (list.empty() || !glInit())
            return;
        GLint prevProg = 0;
        glGetIntegerv(GL_CURRENT_PROGRAM, &prevProg);
        glUseProgram(g_prog);
        glBindVertexArray(g_vao);
        glUniform2f(g_uHalf, W * 0.5f, H * 0.5f);
        glUniformMatrix2fv(g_uXf, 1, GL_FALSE, xf);
        for (auto& d : list) {
            glUniform4fv(g_uPa, 1, d.a);
            glUniform4fv(g_uPb, 1, d.b);
            glUniform4fv(g_uPc, 1, d.c);
            glUniform4fv(g_uPd, 1, d.d);
            glUniform1f(g_uHw, d.hw);
            glUniform1f(g_uFill, d.fill ? 1.f : 0.f);
            glUniform1f(g_uAlpha, d.alpha);
            glUniform1f(g_uLine, d.line);
            glUniform3fv(g_uCol, 1, d.col);
            glDrawArrays(GL_TRIANGLES, 0, 6);
        }
        glUseProgram(prevProg); // the core rebinds its VAO / VBO after the draw-alongs
    }
}

namespace SpaceCube::PageNumber {
    void init() {
        readThemeColor(); // theme text colour
    }
    void drawAlong(int n, double pos, double zoom, float W, float H, const float* xf) {
        draw(n, pos, zoom, W, H, xf);
    }
    void themeChanged() { // config reload (Omarchy reloads after a theme switch): read the theme colour again
        readThemeColor();
    }
    void exit() { // drop the GL program; Render.cpp rebinds its own VAO after the page number anyway
        if (g_prog && ::Render::GL::g_pHyprOpenGL) {
            ::Render::GL::g_pHyprOpenGL->makeEGLCurrent();
            glDeleteProgram(g_prog);
            glDeleteVertexArrays(1, &g_vao);
            glDeleteBuffers(1, &g_vbo);
        }
        g_prog = g_vao = g_vbo = 0;
        g_failed = false;
    }
}
