// SpaceCube rendering. BSD-3-Clause.
// While a cube is visible on a monitor:
//  * render.pre: every face that faces the camera is rendered offscreen with Hyprland's own
//    background / layer / window rendering (so borders, rounding, opacity, shadows and blur are exactly
//    Hyprland's), with that face's workspace temporarily made the monitor's visible one.
//  * Hyprland's main pass for the monitor is replaced (hook on renderAllClientsForWorkspace) by:
//    blurred wallpaper backdrop -> the ring (one custom GL pass element) -> visible special workspace
//    -> top/overlay layers and popups (bar, dock, notifications stay flat in front).
// When no cube is visible nothing here runs and Hyprland renders exactly as without the plugin.
#include "Render.hpp"
#include "Cube.hpp"
#include "Config.hpp"
#include "Common.hpp"
#include "Hypr.hpp"
#include "Glue.hpp"
#include "PageNumber.hpp"
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/render/OpenGL.hpp>
#include <hyprland/src/render/Framebuffer.hpp>
#include <hyprland/src/render/Texture.hpp>
#include <hyprland/src/render/pass/PassElement.hpp>
#include <hyprland/src/render/pass/TexPassElement.hpp>
#include <hyprland/src/render/pass/RectPassElement.hpp>
#include <hyprland/src/render/pass/ClearPassElement.hpp>
#include <hyprland/src/desktop/state/WindowState.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/view/Popup.hpp>
#include <hyprland/src/desktop/view/WLSurface.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/FadingOutState.hpp>
#include <hyprland/src/protocols/core/Compositor.hpp>
#include <hyprland/src/animation/AnimationManager.hpp>
#include <hyprland/src/helpers/AnimatedVariable.hpp>
#include <unordered_map>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/helpers/math/Math.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>
#include <hyprland/src/desktop/view/LayerSurface.hpp>
#include <hyprland/src/state/WorkspaceState.hpp>
#include <hyprland/src/state/WorkspaceQuery.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/managers/SessionLockManager.hpp>
#include <hyprland/protocols/wlr-layer-shell-unstable-v1.hpp>
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/render/scene/SceneSelection.hpp>
#include <hyprland/src/desktop/view/window/WindowPresentation.hpp>
#include <hyprland/src/desktop/view/window/WindowEffectsController.hpp>
#include <hyprland/src/render/transformer/TransformerList.hpp>
#include <wayland-server-core.h>
#include <GLES3/gl32.h>
#include <algorithm>
#include <array>
#include <functional>
#include <utility>
#include <cmath>
#include <map>
#include <set>
#include <dlfcn.h>
#include <cstring>

using namespace SpaceCube;
using RENDERER = ::Render::IHyprRenderer;

namespace {
    // Hyprland 0.57 keeps the per-frame render state in one context object instead of on the renderer
    ::Render::CRenderContext& CTX() {
        return g_pHyprRenderer->context();
    }
    // reach Hyprland's protected render helpers (we never instantiate this)
    struct SAccess : RENDERER {
        static void background(PHLMONITOR m) {
            (g_pHyprRenderer.get()->*(&SAccess::renderBackground))(CTX(), m);
        }
        // Thin wrappers around Hyprland's own pass builders: we temporarily show a face's workspace and let Hyprland
        // draw background / layers / windows / the DnD icon exactly as it would on the desktop (borders, blur, rounding).
        static void layer(PHLLS ls, PHLMONITOR m, const Time::steady_tp& t, bool popups) {
            (g_pHyprRenderer.get()->*(&SAccess::renderLayer))(CTX(), ls, m, t, popups, false, false);
        }
        static void window(PHLWINDOW w, PHLMONITOR m, const Time::steady_tp& t) {
            (g_pHyprRenderer.get()->*(&SAccess::renderWindow))(CTX(), w, m, w->presentation().renderPresentation(), t, true, ::Render::RENDER_PASS_ALL, false, false);
        }
        static void dragIcon(PHLMONITOR m, const Time::steady_tp& t) {
            (g_pHyprRenderer.get()->*(&SAccess::renderDragIcon))(CTX(), m, t);
        }
        static void windows(PHLMONITOR m, PHLWORKSPACE w, const Time::steady_tp& t) {
            // 0.57 overloads these with an eSceneMode variant: pick the plain one (as the desktop pass does)
            using FN = void (RENDERER::*)(::Render::CRenderContext&, PHLMONITOR, PHLWORKSPACE, const Time::steady_tp&);
            if (Fullscreen::controller()->hasFullscreen(w))
                (g_pHyprRenderer.get()->*(static_cast<FN>(&SAccess::renderWorkspaceWindowsFullscreen)))(CTX(), m, w, t);
            else
                (g_pHyprRenderer.get()->*(static_cast<FN>(&SAccess::renderWorkspaceWindows)))(CTX(), m, w, t);
        }
    };

    // a window's rounded outline in face texture pixels (top-left origin): x, y, w, h, corner radius, rounding power
    using SOutline = std::array<float, 6>;
    // per layer; a layer with more windows keeps hard window edges. Edge smoothing covers up to 64 windows per level
    // (was 16: with more than 16 windows on one level the whole level lost its smoothing). The shader's wRect / wRound
    // arrays and loop below must match. GLES 3 guarantees 224 fragment uniform vectors; this uses 128 + 6.
    constexpr int MAX_OUTLINES = 64;

    // one lift level of a face's windows (liftFractions): the tiled windows are one level; inside an overlap
    // group the k-th from the bottom of n lifts (k + 1) / n; windows at the same level share a layer
    struct SLayer {
        SP<::Render::IFramebuffer> fb;
        float                      frac = 1.f;
        std::vector<SOutline>      outlines; // edge_aa: the outlines of the windows drawn into fb
    };
    struct SFaces {
        std::map<int64_t, std::vector<SLayer>>        layers;   // per workspace id, bottom to top
        SP<::Render::IFramebuffer>                    glass, matte, comp; // scratch for the window layers
        SP<::Render::IFramebuffer>                    backdrop; // the wallpaper (blur source)
        bool                                          backdropValid = false;
        uint64_t                                      wallSig = 0; // wallpaper_live: what the backdrop was drawn from
        uint64_t                                      wallGen = 0; // bumped on every backdrop redraw (cached faces' glass)
        GLuint                                        blurTex[2] = {0, 0}, blurFbo[2] = {0, 0};
        int                                           blurW = 0, blurH = 0;
        bool                                          blurFP16 = false; // blurTex are half float (the monitor renders in fp16)
        bool                                          blurred = false; // blurTex[1] holds the blurred backdrop
        std::map<int64_t, uint64_t>                   key; // face_cache: each cached face's window set and frame setup
        std::set<int64_t>                             dirty;     // faces to draw again at the next cube frame
        std::set<int64_t>                             dirtyNext; // raised while a face was drawn: the frame after
        std::set<int64_t>                             animated;  // faces with a running animation last frame
        std::vector<CBox>                             anon;      // changed rects nothing names (layout coordinates)
        bool                                          dirtyAll = false;
    };
    std::map<const void*, SFaces> g_faces; // by monitor

    // ---- face_cache: a face is drawn again only when something on it changed. ONE rule: whatever
    // tells Hyprland that something on screen changed tells the cube too, resolved to the face it is on:
    //  * a commit of any surface of a window on a face (toplevel, subsurface, popup; watched through the surface's
    //    own commit signal, as Hyprland drops hidden-workspace commits before any damage, Window.cpp:2750)
    //  * every running Hyprland animation (the animation manager's active variables: their window / workspace)
    //  * window transformers (plugins drawing a window their own way, for example a window-effect plugin): every frame they exist
    //  * the renderer's damage calls (damageWindow, damageSurface, damageBox, damageMonitor; hooked): a window's
    //    -> its face; one raised while a face is drawn or a window rendered -> that face; a bare rect -> the faces
    //    with a window (or a closing one) under it; a whole monitor -> all its faces. The cube's own calls are not
    //    changes.
    // A face with an animation or a transformer is drawn once more after it ended (the last step). If a damage
    // hook cannot be installed, every visible face is drawn every frame.
    struct SSurfWatch {
        WP<CWLSurfaceResource> surf;
        CHyprSignalListener    l;
        uint64_t               commits = 0;
        PHLWINDOWREF           owner; // the window on a face it belongs to (none: a wallpaper surface)
    };
    std::unordered_map<const void*, SSurfWatch> g_watch;
    int      g_inRender = 0; // inside Hyprland's renderMonitor (see noteChange)
    bool     g_preStage = false; // between render.pre and this frame's faces (see noteChange)
    int      g_selfDamage = 0;       // > 0 while the cube draws: damage calls made then are its own
    int64_t  g_capWs      = -1;      // the face being drawn right now (-1: none)
    bool     g_hooksOk    = false;   // all damage hooks installed (else: every visible face every frame)
    void*    g_ownBase    = nullptr; // this plugin's load address: calls from its code are its own

    struct SHash {
        uint64_t h = 1469598103934665603ULL;
        void     add(const void* p, size_t n) {
            const auto* b = (const unsigned char*)p;
            for (size_t i = 0; i < n; ++i)
                h = (h ^ b[i]) * 1099511628211ULL;
        }
        template <typename T>
        void v(const T& x) {
            add(&x, sizeof(T));
        }
    };

    bool anyCubeVisible() { // any monitor currently has a drawn cube (zoom/tilt/mid-face/morph); the pre-pass skips work otherwise
        for (auto const& c : cubes())
            if (c && c->visible())
                return true;
        return false;
    }

    // fn(cube, its monitor) for every visible cube whose monitor is still there
    template <typename F>
    void forEachVisible(F&& fn) {
        for (auto const& c : cubes())
            if (auto M = c ? c->m_monitor.lock() : nullptr; M && c->visible())
                fn(*c, M);
    }

    // face id -> dirty on every visible cube (next: from the frame after this one)
    void markFace(int64_t id, bool next = false) {
        forEachVisible([&](CCube&, const PHLMONITOR& M) { (next ? g_faces[M.get()].dirtyNext : g_faces[M.get()].dirty).insert(id); });
    }
    // A window on a cached face changed: mark that face dirty so the next pre-pass re-renders it (face_cache).
    void markWindow(PHLWINDOW w) {
        if (w && w->m_workspace)
            markFace(Hypr::wsNum(w->m_workspace));
    }

    // WHY: a change outside the frame (a commit, a window moving, an animation tick) on any face asks every
    // visible cube's monitor for a frame. Windows on hidden workspaces (the side faces) damage nothing on this
    // monitor by themselves, so a held-still cube - which has no frame timer any more - would freeze them.
    void     wakeSoon();        // Render.cpp below, by the frame rule (wantsFrame)
    // WHY once per frame and monitor: a turn made ~63 window damage calls per frame (Hyprland's own animation ticks), and each one damaged the whole monitor again; the first
    // already asked for the next frame, the rest changed nothing. g_woken holds the monitors asked since their last
    // frame (cleared in hkRMon when Hyprland draws that monitor).
    // A side-face animation still wakes 60 frames/s; turn frames are unchanged.
    std::set<void*> g_woken;
    void     wakeVisible() {
        g_selfDamage++; // our own damage calls: noteChange counts them as ours, no recursion
        forEachVisible([](CCube&, const PHLMONITOR& M) {
            if (!g_woken.insert(M.get()).second)
                return;
            g_pHyprRenderer->damageMonitor(M);
        });
        g_selfDamage--;
    }

    // WHY a cache of who called: while a cube is open every damage call Hyprland makes passed its return
    // address to dladdr() (a walk of the loaded objects' symbol tables) once or twice to ask "is it ours?" and "is it
    // a layer surface's code?". The answer for one code address never changes while the same objects are loaded,
    // so it is looked up once. Cleared on every config reload (a plugin load / unload reloads the config, so code at
    // a reused address is looked up again) and when it grows past 4096 entries.
    // Result: dladdr calls far below caller lookups; turn frames and pictures unchanged.
    enum : uint8_t { CALLER_OWN = 1, CALLER_LAYER = 2 };
    struct SCaller {
        uint8_t kind = 0;
    };
    std::unordered_map<void*, SCaller> g_callerKind;
    const SCaller&                     callerOf(void* caller) {
        if (auto it = g_callerKind.find(caller); it != g_callerKind.end())
            return it->second;
        if (g_callerKind.size() > 4096)
            g_callerKind.clear();
        SCaller e;
        Dl_info di;
        if (dladdr(caller, &di)) {
            if (g_ownBase && di.dli_fbase == g_ownBase)
                e.kind |= CALLER_OWN;
            if (di.dli_sname && (std::strstr(di.dli_sname, "CLayerSurface") || std::strstr(di.dli_sname, "LayerFadeout")))
                e.kind |= CALLER_LAYER;
        }
        return g_callerKind[caller] = e;
    }

    // a change: w = the window it is about, m = a whole monitor, else box (layout coordinates)
    void noteChange(void* caller, const CBox& box, PHLWINDOW w, PHLMONITOR m) {
        if (!anyCubeVisible())
            return;
        static const SCaller none;
        const SCaller&       who = caller ? callerOf(caller) : none;
        if (who.kind & CALLER_OWN)
            return;
        if (g_capWs >= 0) { // raised by Hyprland's own code while it drew a face for the cube: that face, next frame
            markFace(g_capWs, true);
            return;
        }
        if (g_selfDamage > 0)
            return;
        // WHY g_preStage: the frame's bookkeeping other plugins do at RENDER_PRE (before this
        // frame's faces are drawn, see onPre) is a content change, not a redraw request: a window made visible there
        // (alpha 0 -> 1 at the end of an animation) damages it there and nothing else ever does, so its face kept
        // the cached picture without it until the cube closed (a window moved onto a face by a bind while the number is held, an idle window).
        if (g_inRender > 0 && !g_preStage) {
            // raised while Hyprland draws a frame (e.g. its wallpaper-blur cache asking for another full frame,
            // the error bar, screencopy): a request to draw again, not new content. Content changes arrive as
            // commits, animation ticks and window transformers, which all happen outside the frame.
            return;
        }
        if (!w && (who.kind & CALLER_LAYER))
            return; // a layer surface's own code (its commit, its fade): layers are never on a face (see hkDSurf)
        wakeVisible();
        if (!w)
            w = CTX().m_data.currentWindow.lock();
        if (w)
            return markWindow(w);
        forEachVisible([&](CCube&, const PHLMONITOR& M) {
            if (m && m != M)
                return;
            auto&      f      = g_faces[M.get()];
            const bool covers = box.x <= M->m_position.x && box.y <= M->m_position.y && box.x + box.w >= M->m_position.x + M->m_size.x &&
                box.y + box.h >= M->m_position.y + M->m_size.y;
            // at most 256 damage boxes per face and frame; past that the whole face is redrawn (dirtyAll: never less than
            // the boxes would give, so the cap bounds the list without changing what is drawn)
            if (m || covers || f.anon.size() >= 256)
                f.dirtyAll = true;
            else
                f.anon.push_back(box);
        });
    }

    uint64_t watchSurface(const SP<CWLSurfaceResource>& s, PHLWINDOW owner = nullptr) {
        if (!s)
            return 0;
        auto it = g_watch.find(s.get());
        if (it == g_watch.end() || it->second.surf.expired()) {
            auto& e = g_watch[s.get()];
            e.surf  = s;
            e.owner = owner;
            e.commits++;
            const void* key = s.get();
            e.l             = s->m_events.commit.listen([key] {
                auto wit = g_watch.find(key);
                if (wit == g_watch.end())
                    return;
                wit->second.commits++;
                auto w = wit->second.owner.lock();
                if (!w)
                    return;
                if (g_inRender > 0 && anyCubeVisible()) {
                    // WHY: Hyprland applies some commits inside its frame (a side-face client's
                    // commits counted only as in-render changes, then its animation stalled with the cube held
                    // still). A commit is new content: the face is drawn again next frame, and that frame is asked
                    // for after this one (damage now would be consumed by it).
                    if (w->m_workspace)
                        markFace(Hypr::wsNum(w->m_workspace), true);
                    wakeSoon();
                } else
                    noteChange(nullptr, {}, w, nullptr);
            });
            return e.commits;
        }
        if (owner)
            it->second.owner = owner;
        return it->second.commits;
    }

    // closing windows on a face. Hyprland unmaps a closing window and fades a snapshot of it
    // out from the fading-out state (IHyprRenderer::renderFadeouts, per workspace and plane); the faces showed
    // nothing of it (the window left the face at once). Its window planes, on this workspace and monitor:
    std::vector<SP<Desktop::IFadeout>> windowFadeouts(PHLMONITOR M, PHLWORKSPACE W) {
        std::vector<SP<Desktop::IFadeout>> out;
        for (auto const& fo : Desktop::fadingOutState()->fadeouts()) {
            if (!fo || fo->done() || fo->workspace().lock() != W || (M && fo->monitor().lock() != M))
                continue;
            const auto pl = fo->plane();
            if (pl == Desktop::FADEOUT_PLANE_WINDOW_TILED || pl == Desktop::FADEOUT_PLANE_WINDOW_FLOATING || pl == Desktop::FADEOUT_PLANE_WINDOW_OVER_FULLSCREEN)
                out.push_back(fo);
        }
        return out;
    }

    // the windows on a face (closing ones included) as the damage calls see them (IHyprRenderer::damageWindow)
    CBox changeBox(PHLWINDOW w) {
        CBox b = w->getFullWindowBoundingBox();
        b.translate(w->presentation().floatingOffset());
        return b;
    }

    // the running animations and window transformers, by face (once per cube frame, before the faces are drawn)
    std::set<int64_t> animatedFaces() {
        std::set<int64_t> out;
        for (auto const& av : Animation::mgr()->m_vActiveAnimatedVariables) {
            auto* v = av.get();
            if (!v)
                continue;
            const SAnimationContext* ctx = nullptr;
            switch (v->m_Type) {
                case AVARTYPE_FLOAT: ctx = &((CAnimatedVariable<float>*)v)->m_Context; break;
                case AVARTYPE_VECTOR: ctx = &((CAnimatedVariable<Vector2D>*)v)->m_Context; break;
                case AVARTYPE_COLOR: ctx = &((CAnimatedVariable<CHyprColor>*)v)->m_Context; break;
                default: continue;
            }
            if (auto w = ctx->pWindow.lock(); w && w->m_workspace)
                out.insert(Hypr::wsNum(w->m_workspace));
            else if (auto W = ctx->pWorkspace.lock())
                out.insert(Hypr::wsNum(W));
        }
        for (auto const& w : Desktop::windowState()->windows())
            if (w && w->mapped() && w->m_workspace && w->effects().transformers() && !w->effects().transformers()->empty())
                out.insert(Hypr::wsNum(w->m_workspace));
        return out;
    }

    // did anything change on face W since its last capture?
    bool faceDirty(const SFaces& f, PHLWORKSPACE W) {
        if (!g_hooksOk || f.dirtyAll || f.dirty.contains(Hypr::wsNum(W)))
            return true;
        if (f.anon.empty())
            return false;
        std::vector<CBox> boxes;
        for (auto const& w : Desktop::windowState()->windows())
            if (w && w->mapped() && w->m_workspace == W)
                boxes.push_back(changeBox(w).expand(2));
        for (auto const& fo : windowFadeouts(nullptr, W))
            boxes.push_back(fo->renderBox().copy().expand(2));
        for (auto const& c : f.anon)
            for (auto const& b : boxes)
                if (std::min(c.x + c.w, b.x + b.w) > std::max(c.x, b.x) && std::min(c.y + c.h, b.y + b.h) > std::max(c.y, b.y))
                    return true;
        return false;
    }

    // what a cached face stays valid for: the monitor size, the frame setup (backdrop, config generation, mips)
    // and which windows (and closing ones) are on it
    uint64_t faceKey(PHLMONITOR M, PHLWORKSPACE W, uint64_t extra) {
        SHash h;
        h.v(M->m_pixelSize.x);
        h.v(M->m_pixelSize.y);
        h.v(extra);
        for (auto const& fo : windowFadeouts(M, W))
            h.v((const void*)fo.get());
        for (auto const& w : Desktop::windowState()->windows()) {
            if (!w || !w->mapped() || w->m_workspace != W)
                continue;
            h.v((const void*)w.get());
            h.v(w->isHidden());
        }
        return h.h;
    }

    // watch the commits of every surface (popups included) of the windows on face W
    void watchFace(PHLWORKSPACE W) {
        for (auto const& w : Desktop::windowState()->windows()) {
            if (!w || !w->mapped() || w->m_workspace != W || w->isHidden())
                continue;
            if (auto ws = w->wlSurface(); ws && ws->resource())
                ws->resource()->breadthfirst([&](SP<CWLSurfaceResource> s, const Vector2D&, void*) { watchSurface(s, w); }, nullptr);
            if (w->popupHead())
                w->popupHead()->breadthfirst(
                    [&](SP<Desktop::View::CPopup> p, void*) {
                        if (p && p->wlSurface() && p->wlSurface()->resource())
                            p->wlSurface()->resource()->breadthfirst([&](SP<CWLSurfaceResource> s, const Vector2D&, void*) { watchSurface(s, w); }, nullptr);
                    },
                    nullptr);
        }
    }

    // ---- wallpaper_live: the backdrop is drawn once when the cube opens, then again whenever a background or
    // bottom layer on that monitor (any wallpaper client: a background layer, swaybg, mpvpaper, ...) commits
    // a new buffer or moves / fades. Their surfaces are watched like the windows' (commit signal, no hook);
    // checked once per frame in onPre, so the backdrop is redrawn at most once per frame per monitor.
    uint64_t wallpaperSig(PHLMONITOR M) {
        SHash h;
        h.v(M->m_pixelSize.x);
        h.v(M->m_pixelSize.y);
        for (auto lay : {ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND, ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM})
            for (auto const& ls : M->m_layerSurfaceLayers[lay]) {
                auto l = ls.lock();
                if (!l)
                    continue;
                h.v((const void*)l.get());
                h.v(l->mapped());
                h.v(l->alpha().value());
                h.v(l->positionAnimation()->value());
                h.v(l->sizeAnimation()->value());
                if (auto ws = l->wlSurface(); ws && ws->resource())
                    ws->resource()->breadthfirst([&](SP<CWLSurfaceResource> s, const Vector2D& off, void*) { h.v(watchSurface(s)); h.v(off); }, nullptr);
            }
        return h.h;
    }

    bool                          g_inFace = false;
    CFunctionHook*                g_hkAll  = nullptr;
    CHyprSignalListener           g_lPre, g_lCfgGen, g_lFaces;
    PHLMONITORREF                 g_facesMon; // the monitor whose render.pre made g_lFaces
    uint64_t                      g_cfgGen = 0; // bumped on config reload: invalidates every cached face

    // ---------------------------------------------------------------- GL
    GLuint g_prog = 0, g_vao = 0, g_vbo = 0;
    GLint  g_locPos = -1, g_locUV = -1, g_locTex = -1, g_locAlpha = -1, g_locShade = -1;

    const char* VS = R"(#version 300 es
in vec4 aPos;
in vec2 aUV;
out vec2 vUV;
void main() { gl_Position = aPos; vUV = aUV; }
)";
    // the ring's own vertex shader: the ring is built upright for the screen as the user sees it (the monitor's
    // transformed size); xf turns it into the monitor's buffer, which is in the panel's own (unturned) orientation.
    // WHY: a turned monitor (transform 1-7) scans its buffer out turned, so a ring drawn straight into the buffer
    // came out lying on its side (page number at the top right on a 90 degree portrait screen). xf is the
    // identity at transform 0.
    const char* RVS = R"(#version 300 es
in vec4 aPos;
in vec2 aUV;
uniform mat2 xf;
out vec2 vUV;
void main() { gl_Position = vec4(xf * aPos.xy, aPos.zw); vUV = aUV; }
)";
    const char* FS = R"(#version 300 es
precision highp float;
in vec2 vUV;
uniform sampler2D tex;
uniform float alpha;
uniform float shade;
uniform vec4 color;   // used when solid > 0.5 (straight alpha)
uniform float solid;
uniform float aaW;    // edge_aa: the ONE smoothing width in screen px for the outer edges (sheet rim, each window's
                      // outer outline and rounded corners); nothing inside a window is touched; 0 = hard edges
uniform int   nWin;   // number of outlines (texture px, top-left origin):
uniform vec4  wRect[64]; // x, y, w, h (MAX_OUTLINES)
uniform vec2  wRound[64]; // corner radius, rounding power
uniform mat2  xf;     // upright screen -> monitor buffer (see RVS); every texture here (faces, wallpaper) was
                      // drawn by Hyprland in the buffer's orientation, so it is sampled through the same turn
out vec4 frag;
vec2 tuv(vec2 uv) { return xf * (uv - 0.5) + 0.5; }
// signed distance (texture px, < 0 inside) to rounded rect i and its outward normal
float sdWin(int i, vec2 p, out vec2 n) {
    vec4  box = wRect[i];
    vec2  h   = box.zw * 0.5;
    vec2  o   = p - (box.xy + h);
    float rad = min(wRound[i].x, min(h.x, h.y));
    vec2  q   = abs(o) - (h - rad);
    vec2  sg  = vec2(o.x < 0.0 ? -1.0 : 1.0, o.y < 0.0 ? -1.0 : 1.0);
    if (q.x > 0.0 && q.y > 0.0) {
        float e = max(wRound[i].y, 1.0);
        n = sg * normalize(q);
        return pow(pow(q.x, e) + pow(q.y, e), 1.0 / e) - rad;
    }
    n = q.x > q.y ? vec2(sg.x, 0.0) : vec2(0.0, sg.y);
    return max(q.x, q.y) - rad;
}
// THE smoothing rule, used for every edge: a pixel at signed distance dpx (screen px, < 0 on the
// inside) from an edge is covered clamp(0.5 - dpx / aaW) by the inside, like a pixel-exact polygon edge; only
// pixels within aaW / 2 of an edge are touched, so contents further in stay bit-identical
bool inBand(float dpx) { return aaW > 0.0 && abs(dpx) < 0.5 * aaW; }
vec4 edgeMix(vec4 outside, vec4 inside, float dpx) { return mix(outside, inside, clamp(0.5 - dpx / aaW, 0.0, 1.0)); }
void main() {
    vec2 dx = dFdx(vUV), dy = dFdy(vUV);
    vec4 c;
    if (solid > 0.5)
        c = vec4(color.rgb * color.a, color.a);
    else {
        c = texture(tex, tuv(vUV));
    }
    if (aaW > 0.0 && nWin > 0) {
        vec2  ts = abs(transpose(xf) * vec2(textureSize(tex, 0))); // upright size (swapped on a 90/270 screen)
        vec2  p  = vUV * ts, n = vec2(0.0), ni; // vUV is the normalised texture position
        float d  = 1e9;
        for (int i = 0; i < 64; i++) { // MAX_OUTLINES
            if (i >= nWin)
                break;
            float di = sdWin(i, p, ni);
            if (di < d) {
                d = di;
                n = ni;
            }
        }
        // texture px per screen px across the outline (the face may be shrunk, tilted, turned)
        float rate = max(length(vec2(dot(n, dx * ts), dot(n, dy * ts))), 1e-6);
        float dpx  = d / rate; // signed distance in screen px to the window's outer outline (< 0 inside)
        // explicit gradients: this branch is not uniform (mipmapped faces)
        if (inBand(dpx)) {
            // inside: the border just inside the outline (never deeper than 1 px, so contents are never
            // sampled); outside: what lies just outside it (shadow or nothing)
            vec4 ci = textureGrad(tex, tuv((p - n * max(d + 1.0, 0.0)) / ts), xf * dx, xf * dy);
            vec4 co = textureGrad(tex, tuv((p + n * (1.5 - d)) / ts), xf * dx, xf * dy);
            c = edgeMix(co, ci, dpx);
        }
    }
    frag = vec4(c.rgb * shade, c.a) * alpha;
    if (aaW > 0.0) { // the sheet's rim: the same rule, with the edge aaW / 2 inside the quad (nothing is drawn outside it)
        vec2 px = min(vUV, 1.0 - vUV) / max(fwidth(vUV), vec2(1e-7)); // distance to the quad's edges in px
        frag = edgeMix(vec4(0.0), frag, 0.5 * aaW - min(px.x, px.y));
    }
}
)";
    // separable Gaussian (edge clamp), one direction per pass
    const char* BFS = R"(#version 300 es
precision highp float;
in vec2 vUV;
uniform sampler2D tex;
uniform vec2 dir;     // one texel of the source in the blur direction (uv)
uniform float sigma;  // in texels
out vec4 frag;
void main() {
    int r = int(ceil(sigma * 3.0));
    vec4 acc = vec4(0.0);
    float ws = 0.0;
    for (int i = -r; i <= r; i++) {
        float w = exp(-float(i * i) / (2.0 * sigma * sigma));
        acc += texture(tex, vUV + dir * float(i)) * w;
        ws += w;
    }
    frag = acc / ws;
}
)";
    // a window layer: inside the outline matte, where the windows alone drew anything, the windows drawn
    // over the wallpaper (glass) replace them; elsewhere (nothing drawn, shadows) the windows alone stay
    const char* CFS = R"(#version 300 es
precision highp float;
in vec2 vUV;
uniform sampler2D snapT;
uniform sampler2D glassT;
uniform sampler2D matteT;
out vec4 frag;
void main() {
    vec4 s = texture(snapT, vUV);
    float m = texture(matteT, vUV).a * clamp(s.a * 4.0, 0.0, 1.0);
    frag = mix(s, texture(glassT, vUV), m);
}
)";
    GLuint g_cprog = 0;
    GLint  g_cSnap = -1, g_cGlass = -1, g_cMatte = -1, g_cPos = -1, g_cUV = -1;
    GLuint g_bprog = 0;
    GLint  g_bTex = -1, g_bDir = -1, g_bSigma = -1, g_bPos = -1, g_bUV = -1;
    GLint  g_locColor = -1, g_locSolid = -1, g_locAA = -1, g_locNWin = -1, g_locWRect = -1, g_locWRound = -1, g_locXf = -1;
    float  g_maxAniso = -1.f; // < 0 unknown, 0 = no GL_EXT_texture_filter_anisotropic

    GLuint compile(GLenum type, const char* src) {
        GLuint s = glCreateShader(type);
        glShaderSource(s, 1, &src, nullptr);
        glCompileShader(s);
        GLint ok = 0;
        glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
        if (!ok) {
            char buf[1024];
            glGetShaderInfoLog(s, sizeof(buf), nullptr, buf);
            logErr("shader: {}", buf);
            glDeleteShader(s);
            return 0;
        }
        return s;
    }

    // Compile and link a GLES program from vertex + fragment source; 0 on failure (ensureProgram reports it).
    GLuint link(const char* vsrc, const char* fsrc) {
        GLuint vs = compile(GL_VERTEX_SHADER, vsrc), fs = compile(GL_FRAGMENT_SHADER, fsrc);
        if (!vs || !fs) {
            if (vs)
                glDeleteShader(vs);
            if (fs)
                glDeleteShader(fs);
            return 0;
        }
        GLuint p = glCreateProgram();
        glAttachShader(p, vs);
        glAttachShader(p, fs);
        glLinkProgram(p);
        glDeleteShader(vs);
        glDeleteShader(fs);
        GLint ok = 0;
        glGetProgramiv(p, GL_LINK_STATUS, &ok);
        if (!ok) {
            logErr("program link failed");
            glDeleteProgram(p);
            return 0;
        }
        return p;
    }

    // Build the ring shader once (faces, panel, edge AA). False if GL is not ready or the program failed to link.
    bool g_progFailed = false; // WHY no retry: the same shaders fail the same way every frame; one log line (reset in exit)
    bool ensureProgram() {
        if (g_prog)
            return true;
        if (g_progFailed)
            return false;
        g_prog = link(RVS, FS);
        g_bprog = link(VS, BFS);
        g_cprog = link(VS, CFS);
        if (!g_prog || !g_bprog || !g_cprog) {
            for (GLuint* p : {&g_prog, &g_bprog, &g_cprog})
                if (*p)
                    glDeleteProgram(*p), *p = 0;
            g_progFailed = true;
            logErr("cube shaders failed to build: no cube drawing until the plugin is loaded again");
            return false;
        }
        g_locColor = glGetUniformLocation(g_prog, "color");
        g_locSolid = glGetUniformLocation(g_prog, "solid");
        g_locAA     = glGetUniformLocation(g_prog, "aaW");
        g_locNWin   = glGetUniformLocation(g_prog, "nWin");
        g_locWRect  = glGetUniformLocation(g_prog, "wRect");
        g_locWRound = glGetUniformLocation(g_prog, "wRound");
        g_locXf     = glGetUniformLocation(g_prog, "xf");
        g_cSnap    = glGetUniformLocation(g_cprog, "snapT");
        g_cGlass   = glGetUniformLocation(g_cprog, "glassT");
        g_cMatte   = glGetUniformLocation(g_cprog, "matteT");
        g_cPos     = glGetAttribLocation(g_cprog, "aPos");
        g_cUV      = glGetAttribLocation(g_cprog, "aUV");
        g_bTex     = glGetUniformLocation(g_bprog, "tex");
        g_bDir     = glGetUniformLocation(g_bprog, "dir");
        g_bSigma   = glGetUniformLocation(g_bprog, "sigma");
        g_bPos     = glGetAttribLocation(g_bprog, "aPos");
        g_bUV      = glGetAttribLocation(g_bprog, "aUV");
        g_locPos   = glGetAttribLocation(g_prog, "aPos");
        g_locUV    = glGetAttribLocation(g_prog, "aUV");
        g_locTex   = glGetUniformLocation(g_prog, "tex");
        g_locAlpha = glGetUniformLocation(g_prog, "alpha");
        g_locShade = glGetUniformLocation(g_prog, "shade");
        glGenVertexArrays(1, &g_vao);
        glGenBuffers(1, &g_vbo);
        return true;
    }

    // ---------------------------------------------------------------- geometry
    struct SQuad {
        std::array<float, 24> v{}; // 4 x (x y z w u v): TL BL TR BR (triangle strip)
        float                 alpha = 1, shade = 1;
        GLuint                tex   = 0;
        bool                  solid = false; // a face panel: flat panel_color
        float                 color[4]{};
        double                depth = 0;
        int                   idx   = 0;
        bool                  back  = false; // the inner side of a far face
        int                   layer = 0;     // 0 = the panel, 1.. = window layers bottom to top
        bool                  face  = false; // a captured face layer (drawn with mipmaps)
        std::vector<SOutline> outlines;      // its windows' outlines (edge_aa smooths them)
    };

    struct SRing {
        std::vector<SQuad>               quads; // back to front
        GLuint                           backdrop = 0; // blurred wallpaper texture (0 = Hyprland drew it)
        float                            backdropShade = 1;
        float                            aa = 0; // edge_aa for this ring (px), eased in with the zoom-out
        // what the page number is drawn from (PageNumber::drawAlong)
        int    n    = 0;
        double pos  = 0;
        double zoom = 0;
    };

    // ---------------------------------------------------------------- the camera
    // The reference cube's camera, in units of half the screen height (the screen is aspect x 1):
    // - the ring's apothem A = aspect / tan(pi / n), the rest distance d0 = 1 / tan(fov / 2) (the front face
    //   exactly fills the screen), the camera backs off from the front face to d0 / zoom;
    // - the view pitches about the front face's centre, or (centring weight c, by drag tilt) about the
    //   ring's axis, with a rise of pitch_lift x sin(pitch) that fades with c;
    // - a steep tilt pulls back (zoom / (1 + 0.8 x tilt in radians)) and blends (log zoom, weight c) into a
    //   framing fitted to the whole ring's projected bounds, centred by a lens shift.
    struct SCam {
        double f = 1, a = 1, A = 0, front = 1, c = 0, pitch = 0, cp = 1, sp = 0, lift = 0, shiftY = 0;
    };
    constexpr double TILT_PULLBACK = 0.8;            // zoom divisor growth per radian of drag tilt
    constexpr double CENTER_FROM_DEG = 3.0;          // tilt past the base pitch where ring centring starts
    constexpr double CENTER_FULL_DEG = 60.0;         // ... and the view angle (up or down) where it is complete
    constexpr double RING_FIT_MARGIN = 0.98;         // of the soft bounds
    constexpr double BLEND_PULLBACK  = 0.25;         // extra pull-back in the middle of the blend
    constexpr double FIT_SOFTNESS    = 0.03;         // soft max temperature (NDC)

    // clip space (x, y, w), y up = screen bottom like GL's flipped framebuffer, for a point on face `th`
    // (xm, ym in the face plane, ym = -1 the face's top edge, zm out of the face)
    struct SClip {
        double x, y, w;
    };
    SClip project(const SCam& k, double th, double xm, double ym, double zm) {
        const double ct = std::cos(th), st = std::sin(th);
        const double X  = ct * xm + st * (zm + k.A);
        const double Z  = -st * xm + ct * (zm + k.A);
        const double Z1 = Z - (1.0 - k.c) * k.A;
        const double Y2 = k.cp * ym + k.sp * Z1;
        const double Z2 = -k.sp * ym + k.cp * Z1;
        const double Y3 = Y2 + (1.0 - k.c) * k.lift * k.sp;
        const double Z3 = Z2 - (k.front + k.c * k.A);
        const double w  = -Z3;
        return {X * k.f / k.a, k.f * Y3 + k.shiftY * w, w};
    }

    double softMax(const double* v, int n) {
        double m = v[0];
        for (int i = 0; i < n; ++i)
            m = std::max(m, v[i]);
        double sum = 0;
        for (int i = 0; i < n; ++i)
            sum += std::exp((v[i] - m) / FIT_SOFTNESS);
        return m + FIT_SOFTNESS * std::log(sum);
    }

    // the ring's soft extent (x, yLo, yHi in NDC) seen from the axis view at this zoom
    bool ringExtent(const SCam& base, double zoom, double R, double hh, double& ex, double& yLo, double& yHi) {
        // Efficiency: fixed arrays instead of three heap vectors per call (fitRing calls this 41 times,
        // twice per tilted frame); the same points in the same order, so the result is unchanged.
        constexpr int N = 256;
        double        xs[2 * N], lo[2 * N], hi[2 * N];
        int           m     = 0;
        const double  front = base.f / zoom;
        for (int i = 0; i < N; ++i) {
            const double an = 2.0 * M_PI * i / N;
            for (double y : {-hh, hh}) {
                const double X = R * std::sin(an), Z = R * std::cos(an);
                const double Y2 = base.cp * y + base.sp * Z;
                const double Z2 = -base.sp * y + base.cp * Z - (front + base.A);
                const double w  = -Z2;
                if (w <= 1e-4)
                    return false;
                xs[m] = X * base.f / base.a / w;
                hi[m] = base.f * Y2 / w;
                lo[m] = -base.f * Y2 / w;
                ++m;
            }
        }
        ex = softMax(xs, m), yLo = -softMax(lo, m), yHi = softMax(hi, m);
        return true;
    }

    // the zoom (and lens shift) at which the whole ring fits the screen: log bisection, 40 steps in [0.01, 4]
    void fitRing(const SCam& base, double shrink, double extra, double& zoom, double& shiftY) {
        // Efficiency: buildRing runs twice per frame (renderFaces for the needed faces, hkAllCube for
        // the ring), each time with the same inputs; the second call reuses the first's result instead of the 40-step
        // search. Only the exact same inputs hit (another monitor or any change searches again), so the result is unchanged.
        struct SFit {
            double a = 0, f = 0, A = 0, cp = 0, sp = 0, shrink = 0, extra = 0, zoom = 1, shiftY = 0;
            bool   valid = false;
        };
        static SFit last;
        if (last.valid && last.a == base.a && last.f == base.f && last.A == base.A && last.cp == base.cp && last.sp == base.sp && last.shrink == shrink &&
            last.extra == extra) {
            zoom = last.zoom, shiftY = last.shiftY;
            return;
        }
        const double R  = std::hypot(base.A + std::max(0.0, extra), base.a * shrink);
        const double hh = shrink;
        double       lo = std::log(0.01), hi = std::log(4.0), ex, yl, yh;
        for (int i = 0; i < 40; ++i) {
            const double mid = (lo + hi) / 2;
            const bool   ok  = ringExtent(base, std::exp(mid), R, hh, ex, yl, yh);
            const double m   = ok ? std::pow(std::pow(std::abs(ex), 8.0) + std::pow((yh - yl) / 2, 8.0), 1.0 / 8.0) : 1e9;
            if (ok && m <= RING_FIT_MARGIN)
                lo = mid;
            else
                hi = mid;
        }
        zoom   = std::exp(lo);
        shiftY = ringExtent(base, zoom, R, hh, ex, yl, yh) ? -(yh + yl) / 2 : 0.0;
        last   = {base.a, base.f, base.A, base.cp, base.sp, shrink, extra, zoom, shiftY, true};
    }

    // Extra Y shift so a hand tilt still frames the ring.
    double tiltCentering(double tiltRad, double basePitchDeg) {
        const double d    = std::abs(tiltRad) * 180.0 / M_PI;
        const double full = std::max(CENTER_FROM_DEG + 1.0, tiltRad >= 0 ? CENTER_FULL_DEG - basePitchDeg : CENTER_FULL_DEG + basePitchDeg);
        const double x    = std::clamp((d - CENTER_FROM_DEG) / (full - CENTER_FROM_DEG), 0.0, 1.0);
        const auto   s5   = [](double u) { return u * u * u * (u * (6.0 * u - 15.0) + 10.0); };
        return x <= 0.5 ? s5(x) : 1.0 - s5(1.0 - x);
    }


    bool faceHasWindows(int64_t id) {
        auto W = Hypr::wsFind(id);
        return W && W->getWindowCount() > 0;
    }
    bool faceExists(int64_t id) {
        return !!Hypr::wsFind(id);
    }

    // The ring: n faces (half size aspect x 1, the screen's shape) around the origin with gaps between them,
    // pitched about its centre, seen by a camera on the z axis with a vertical field of view `fov`. Zoomed in
    // (zoom 0) the front face exactly fills the screen. needFaces lists the faces with windows that are drawn.
    struct SLayerTex {
        GLuint                       tex      = 0;
        float                        frac     = 1.f;
        const std::vector<SOutline>* outlines = nullptr;
    };
    using FLayers = std::function<std::vector<SLayerTex>(int)>;
    SRing buildRing(const CCube& c, double aspect, std::vector<int>* needFaces, const FLayers& faceLayers, GLuint panelTex = 0) {
        const auto&  o     = Opts::get();
        const int    n     = c.m_n;
        const double nf    = c.morphCount();                  // the drawn face count (fractional while it grows)
        const bool   morph = nf < n;
        const double a     = aspect;
        const double k     = std::clamp(c.m_zoom, 0.0, 1.0); // zoomed-out fraction
        const double gap   = std::clamp((double)o.gap, 0.0, 0.9);
        const double shrink = 1.0 - gap * k;                // each face scaled about its own centre
        SCam         cam;
        cam.a              = a;
        cam.f              = 1.0 / std::tan(std::clamp((double)o.fov, 5.0, 170.0) * M_PI / 360.0);
        cam.A              = n > 2 ? a / std::tan(M_PI / (morph ? std::max(nf, 3.0) : (double)n)) : 0.0;
        cam.lift           = o.pitch_lift;
        const double tiltR = c.m_tilt * M_PI / 180.0;
        const double pdeg  = (o.pitch > 0 ? o.pitch * k : 0.0) + c.m_tilt;
        cam.pitch          = pdeg * M_PI / 180.0;
        cam.cp = std::cos(cam.pitch), cam.sp = std::sin(cam.pitch);
        double zoom = 1.0 - (1.0 - std::clamp((double)o.zoom, 0.05, 1.0)) * k; // the front face's scale (before the gap)
        double w    = 0.0;
        if (c.m_tilt != 0.0) {
            zoom /= 1.0 + TILT_PULLBACK * std::abs(tiltR);
            w = std::min(1.0, tiltCentering(tiltR, o.pitch));
        }
        const double extra = o.window_explode * 2.0 * a * k; // windows' lift off the faces
        if (w > 0.0) {
            double fz = 1, fs = 0;
            fitRing(cam, shrink, extra, fz, fs);
            zoom       = std::exp((1.0 - w) * std::log(zoom) + w * std::log(fz)) / (1.0 + BLEND_PULLBACK * 4.0 * w * (1.0 - w));
            cam.shiftY = w * fs;
        }
        cam.c     = w;
        cam.front = cam.f / zoom;
        const double nearW = (cam.A + cam.f) * 0.01;
        const auto   ec    = o.panel_color;
        // WHY no face opacity: a window on a face shows exactly its own Hyprland opacity (focused
        // 1.0, unfocused 0.8, a rule, a runtime set_prop) at every zoom - the face texture already holds it, drawn
        // by Hyprland's own code. The old zoom-based fade (1 - 0.3 * zoom-out) on top of it is gone, and with it
        // plugin:spacecube:opacity / active_opacity. Only a growing ring's new faces fade in (newA). The wallpaper
        // panel (panel_color alpha, bgA) and the backdrop are unchanged.
        // WHY one constant panel alpha and no face shading (faces keep
        // their desktop look at every angle and zoom, no shading or fades): the panel is panel_color's alpha always
        // (the zoom fade 1 -> alpha, back_shade and side_shade are gone); windows show Hyprland's own opacity.
        // (The shader's shade uniform stays for the backdrop's backdropShade.)
        const double bgA = ((ec >> 24) & 255) / 255.0;
        // edge_aa: the one smoothing width for every edge, eased in over the first tenth of the zoom-out so the
        // full-screen picture (k = 0) is exactly the flat one
        const float aaW = (float)(o.edge_aa * std::clamp(k / 0.1, 0.0, 1.0));

        SRing ring;
        ring.aa = aaW;
        ring.n    = c.m_n;
        ring.pos  = c.m_pos;
        ring.zoom = c.m_zoom;
        for (int i = 0; i < n; ++i) {
            const bool   hasWin = faceHasWindows(c.wsOf(i + 1)); // face i = workspace base + i + 1; or a guest
            // WHY: a face whose workspace exists is rendered even without windows: what plugins draw at its
            // window stages (any plugin drawing there, e.g. a bubble of its last window, see renderFace) is on it. Panels follow hasWin.
            const bool   win  = hasWin || faceExists(c.wsOf(i + 1));
            const double th   = (i - c.m_pos) * 2.0 * M_PI / nf;
            const double fg    = morph ? c.faceGrow(i) : 1.0;              // this face's grow (Cube.hpp m_growFrom)
            const double newA  = fg;                                       // new faces fade in (panel and windows)
            const double growX = fg;                                       // ... and widen from nothing
            // seen from behind? (the face's corners turn clockwise on screen)
            bool   back = false;
            {
                const double hx[4] = {-a, a, a, -a}, hy[4] = {-1, -1, 1, 1};
                double       P[4][2];
                for (int q = 0; q < 4; ++q) {
                    const SClip cl = project(cam, th, hx[q], hy[q], 0.0);
                    if (cl.w <= 0) {
                        back = true;
                        break;
                    }
                    P[q][0] = cl.x / cl.w, P[q][1] = cl.y / cl.w;
                }
                if (!back) {
                    double area = 0;
                    for (int q = 0; q < 4; ++q)
                        area += P[q][0] * P[(q + 1) % 4][1] - P[(q + 1) % 4][0] * P[q][1];
                    back = !(area > 1e-6);
                }
            }
            std::vector<SLayerTex> lays;
            if (win)
                lays = faceLayers ? faceLayers(i) : std::vector<SLayerTex>{SLayerTex{}};
            // visibility: a face is needed when ANY of its window layers can be on screen. Before, only the fully lifted level was tested, so with a large window_explode a face whose top layer had
            // passed the camera's near plane / left the screen was not re-rendered while its lower layers were
            // still drawn (stale, and face_cache counted neither a hit nor a miss). Lift fractions lie in
            // (0, 1]; these levels bracket them.
            if (win && needFaces)
                lays = {SLayerTex{.frac = 1.f}, SLayerTex{.frac = 0.75f}, SLayerTex{.frac = 0.5f}, SLayerTex{.frac = 0.25f}, SLayerTex{.frac = 0.0625f}};
            for (int layer = 0; layer < 1 + (int)lays.size(); ++layer) {
                const bool   panel = layer == 0;
                // A constant lift along the face's own outward normal, whatever side the camera is on. WHY no sign flip toward
                // the camera: with a flip a window wandered through its panel during a turn.
                const double zm    = panel ? 0.0 : extra * lays[layer - 1].frac;
                if (panel && ((ec >> 24) & 255) == 0)
                    continue;
                if (panel && hasWin && k <= 0)
                    continue; // flat: the window covers it
                if (back && k <= 0)
                    continue;
                SQuad        q;
                bool         ok = true;
                double       minx = 9, maxx = -9, miny = 9, maxy = -9;
                const double cx[4] = {-a, -a, a, a}, cy[4] = {-1, 1, -1, 1}; // TL BL TR BR (ym -1 = top)
                for (int j = 0; j < 4; ++j) {
                    const SClip cl = project(cam, th, cx[j] * shrink * growX, cy[j] * shrink, zm);
                    if (cl.w < nearW) {
                        ok = false;
                        break;
                    }
                    const float u = cx[j] < 0 ? 0.f : 1.f;
                    const float v = cy[j] < 0 ? 0.f : 1.f;
                    q.v[j * 6 + 0] = (float)cl.x;
                    q.v[j * 6 + 1] = (float)cl.y;
                    q.v[j * 6 + 2] = 0.f;
                    q.v[j * 6 + 3] = (float)cl.w;
                    q.v[j * 6 + 4] = u;
                    q.v[j * 6 + 5] = v;
                    minx = std::min(minx, cl.x / cl.w), maxx = std::max(maxx, cl.x / cl.w);
                    miny = std::min(miny, cl.y / cl.w), maxy = std::max(maxy, cl.y / cl.w);
                }
                if (!ok || maxx < -1 || minx > 1 || maxy < -1 || miny > 1)
                    continue;
                q.idx   = i;
                q.back  = back;
                // WHY one depth per face: sorting every quad by its own centre depth let a lift running nearly across the
                // view (side faces) put a window behind its panel. Faces still sort
                // far to near by their panel centre. Within a face, layer order is back-to-front for the camera
                // see the sort below.
                q.depth = project(cam, th, 0, 0, 0.0).w;
                q.layer = layer;
                if (panel && panelTex) { // the wallpaper over panel_color
                    q.tex   = panelTex;
                    q.alpha = (float)(bgA * newA);
                } else if (panel) {
                    q.solid    = true;
                    q.alpha    = 1.f;
                    q.color[0] = ((ec >> 16) & 255) / 255.f;
                    q.color[1] = ((ec >> 8) & 255) / 255.f;
                    q.color[2] = (ec & 255) / 255.f;
                    q.color[3] = (float)(bgA * newA);
                } else {
                    q.alpha = (float)newA;
                    if (needFaces && (needFaces->empty() || needFaces->back() != i))
                        needFaces->push_back(i);
                    q.tex = lays[layer - 1].tex;
                    q.face = true;
                    if (aaW > 0.f && lays[layer - 1].outlines && !lays[layer - 1].outlines->empty() && (int)lays[layer - 1].outlines->size() <= MAX_OUTLINES) {
                        q.outlines = *lays[layer - 1].outlines;
                    }
                }
                ring.quads.push_back(q);
            }
        }
        // painter's order (current rule): every face seen from inside (back) before every outer one;
        // then faces far to near by their panel centre; within one face back-to-front for the camera (panel, then
        // its window layers by lift; reversed when the face is seen from behind). Not every panel
        // before every window, as the
        // near face's panel (glass with the wallpaper logo) must cover inner faces' windows seen through it.
        std::stable_sort(ring.quads.begin(), ring.quads.end(), [](const SQuad& l, const SQuad& r) {
            // NO all-panels-first. A face seen from inside
            // (back) is behind every outer face; a near face's panel (glass, 0.70, the wallpaper logo) must cover the
            // inner faces' windows seen through it. With every panel first, inner windows painted over the
            // near panel and its logo, and the order flipped when a face crossed edge-on.
            if (l.back != r.back)
                return l.back;
            if (l.depth != r.depth)
                return l.depth > r.depth;
            if (l.idx != r.idx)
                return l.idx < r.idx;
            // Per face, back-to-front relative to the camera.
            // window_explode lifts along the outward normal, so with the camera in front of the face
            // the windows are nearer than the panel — panel then windows, as before, front views unchanged.
            // With the camera behind the face plane the windows sit farther than the panel — windows then
            // panel. An opaque panel then covers its own windows from inside (no wallpaper hole); at 0xb3
            // the windows shimmer through the glass. Among window layers the same rule: higher lift is
            // farther when seen from behind, so those draw first.
            if (l.back)
                return l.layer > r.layer;
            return l.layer < r.layer;
        });
        return ring;
    }

    // ---------------------------------------------------------------- the ring pass element
    class CRingElement : public IPassElement {
      public:
        // px: the monitor buffer (viewport); up: the upright screen size (transformed size); xf: upright -> buffer
        CRingElement(SRing r, Vector2D px, Vector2D up, const std::array<float, 4>& xf) : m_ring(std::move(r)), m_px(px), m_up(up), m_xf(xf) {}
        std::vector<UP<IPassElement>> draw(::Render::CRenderContext& ctx) override {
            if (!ensureProgram())
                return {};
            // save the GL state Hyprland caches or relies on
            GLint prog, vao, abuf, tex, atex, vp[4], bsrc, bdst, bsrcA, bdstA;
            glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
            glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
            glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &abuf);
            glGetIntegerv(GL_ACTIVE_TEXTURE, &atex);
            glActiveTexture(GL_TEXTURE0);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
            glGetIntegerv(GL_VIEWPORT, vp);
            glGetIntegerv(GL_BLEND_SRC_RGB, &bsrc);
            glGetIntegerv(GL_BLEND_DST_RGB, &bdst);
            glGetIntegerv(GL_BLEND_SRC_ALPHA, &bsrcA);
            glGetIntegerv(GL_BLEND_DST_ALPHA, &bdstA);
            const GLboolean blend = glIsEnabled(GL_BLEND), scissor = glIsEnabled(GL_SCISSOR_TEST), cull = glIsEnabled(GL_CULL_FACE), depth = glIsEnabled(GL_DEPTH_TEST);

            glDisable(GL_SCISSOR_TEST);
            glDisable(GL_CULL_FACE);
            glDisable(GL_DEPTH_TEST);
            glEnable(GL_BLEND);
            // premultiplied colour, destination alpha kept (as the old cube)
            glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
            glViewport(0, 0, (GLsizei)m_px.x, (GLsizei)m_px.y);
            glUseProgram(g_prog);
            glUniformMatrix2fv(g_locXf, 1, GL_FALSE, m_xf.data());
            glBindVertexArray(g_vao);
            glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
            glEnableVertexAttribArray(g_locPos);
            glEnableVertexAttribArray(g_locUV);
            glVertexAttribPointer(g_locPos, 4, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void*)0);
            glVertexAttribPointer(g_locUV, 2, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void*)(4 * sizeof(float)));
            glUniform1i(g_locTex, 0);
            glUniform1f(g_locSolid, 0.f);
            glUniform1f(g_locAA, 0.f); // the full-screen backdrop keeps hard (screen) edges
            if (g_maxAniso < 0.f) {
                const char* ext = (const char*)glGetString(GL_EXTENSIONS);
                g_maxAniso      = 0.f;
                if (ext && std::string_view(ext).find("GL_EXT_texture_filter_anisotropic") != std::string_view::npos)
                    glGetFloatv(0x84FF /* GL_MAX_TEXTURE_MAX_ANISOTROPY_EXT */, &g_maxAniso);
            }
            if (m_ring.backdrop) { // the blurred wallpaper, full screen
                const float v0 = 0.f, v1 = 1.f;
                const float bq[24] = {-1, -1, 0, 1, 0, v0, -1, 1, 0, 1, 0, v1, 1, -1, 0, 1, 1, v0, 1, 1, 0, 1, 1, v1};
                glBindTexture(GL_TEXTURE_2D, m_ring.backdrop);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glUniform1f(g_locAlpha, 1.f);
                glUniform1f(g_locShade, m_ring.backdropShade);
                glBufferData(GL_ARRAY_BUFFER, sizeof(bq), bq, GL_STREAM_DRAW);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            }
            glUniform1f(g_locAA, m_ring.aa);
            for (auto& q : m_ring.quads) {
                if (!q.tex && !q.solid)
                    continue;
                glUniform1f(g_locSolid, q.solid ? 1.f : 0.f);
                if (q.solid)
                    glUniform4f(g_locColor, q.color[0], q.color[1], q.color[2], q.color[3]);
                else {
                    glBindTexture(GL_TEXTURE_2D, q.tex);
                    const bool mip = q.face; // face layers: trilinear mipmaps + anisotropic
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, mip ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
                    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                    if (g_maxAniso > 0.f)
                        glTexParameterf(GL_TEXTURE_2D, 0x84FE /* GL_TEXTURE_MAX_ANISOTROPY_EXT */, mip ? std::min(16.f, g_maxAniso) : 1.f);
                }
                const int nw = m_ring.aa > 0.f && !q.solid ? (int)std::min<size_t>(q.outlines.size(), MAX_OUTLINES) : 0;
                glUniform1i(g_locNWin, nw);
                if (nw > 0) {
                    float r[4 * MAX_OUTLINES], rr[2 * MAX_OUTLINES];
                    for (int i = 0; i < nw; ++i) {
                        for (int j = 0; j < 4; ++j)
                            r[4 * i + j] = q.outlines[i][j];
                        rr[2 * i] = q.outlines[i][4], rr[2 * i + 1] = q.outlines[i][5];
                    }
                    glUniform4fv(g_locWRect, nw, r);
                    glUniform2fv(g_locWRound, nw, rr);
                }
                glUniform1f(g_locAlpha, q.alpha);
                glUniform1f(g_locShade, q.shade);
                glBufferData(GL_ARRAY_BUFFER, sizeof(float) * q.v.size(), q.v.data(), GL_STREAM_DRAW);
                glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
            }
            glUniform1f(g_locAA, 0.f);
            glUniform1i(g_locNWin, 0);
            glDisableVertexAttribArray(g_locPos);
            glDisableVertexAttribArray(g_locUV);

            // draw-along: add-ons draw here, after the ring and before the special workspace / top layers
            // (Hyprland's own pass elements, added after this one). WHY here: the page number drew at this
            // exact point, so an add-on reproduces it; what it leaves in the alpha
            // channel is overwritten by the opaque-alpha clear just below.
            {
                GLint sbox[4];
                glGetIntegerv(GL_SCISSOR_BOX, sbox);
                glViewport(0, 0, (GLsizei)m_px.x, (GLsizei)m_px.y);
                glDisable(GL_SCISSOR_TEST);
                glEnable(GL_BLEND);
                glBlendFuncSeparate(GL_ONE, GL_ONE_MINUS_SRC_ALPHA, GL_ZERO, GL_ONE);
                PageNumber::drawAlong(m_ring.n, m_ring.pos, m_ring.zoom, (float)m_up.x, (float)m_up.y, m_xf.data());
                glScissor(sbox[0], sbox[1], sbox[2], sbox[3]);
                glBindVertexArray(g_vao);
                glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
                glActiveTexture(GL_TEXTURE0);
            }

            // the cube is the whole picture and opaque: make the framebuffer's alpha 1 everywhere. The blend above
            // keeps the destination alpha (the cleared 0), which the screen ignores (XRGB scanout) but screencopy
            // (grim, the screenshot freeze overlay) hands on, so screenshots of the cube came out transparent and
            // viewers showed them white
            {
                GLfloat   cc[4];
                GLboolean cm[4];
                glGetFloatv(GL_COLOR_CLEAR_VALUE, cc);
                glGetBooleanv(GL_COLOR_WRITEMASK, cm);
                glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
                glClearColor(0.f, 0.f, 0.f, 1.f);
                glClear(GL_COLOR_BUFFER_BIT);
                glClearColor(cc[0], cc[1], cc[2], cc[3]);
                glColorMask(cm[0], cm[1], cm[2], cm[3]);
            }
            // restore
            glBindTexture(GL_TEXTURE_2D, tex);
            glActiveTexture(atex);
            glBindBuffer(GL_ARRAY_BUFFER, abuf);
            glBindVertexArray(vao);
            glUseProgram(prog);
            glViewport(vp[0], vp[1], vp[2], vp[3]);
            glBlendFuncSeparate(bsrc, bdst, bsrcA, bdstA);
            blend ? glEnable(GL_BLEND) : glDisable(GL_BLEND);
            scissor ? glEnable(GL_SCISSOR_TEST) : glDisable(GL_SCISSOR_TEST);
            cull ? glEnable(GL_CULL_FACE) : glDisable(GL_CULL_FACE);
            depth ? glEnable(GL_DEPTH_TEST) : glDisable(GL_DEPTH_TEST);
            return {};
        }
        bool needsLiveBlur(::Render::CRenderContext& ctx) override {
            return false;
        }
        bool needsPrecomputeBlur(::Render::CRenderContext& ctx) override {
            return false;
        }
        const char* passName() override {
            return "CSpaceCubeRing";
        }
        ePassElementType type() override {
            return EK_CUSTOM;
        }
        bool disableSimplification(::Render::CRenderContext& ctx) override {
            return true;
        }

      private:
        SRing                m_ring;
        Vector2D             m_px, m_up;
        std::array<float, 4> m_xf;
    };

    // ---------------------------------------------------------------- offscreen faces
    Vector2D uprightPx(PHLMONITOR M);
    SP<::Render::IFramebuffer> ensureFB(SP<::Render::IFramebuffer>& fb, PHLMONITOR M, const char* name) {
        if (!fb)
            fb = g_pHyprRenderer->createFB(name);
        const Vector2D px = uprightPx(M);
        // Hyprland's own snapshot format (Renderer.cpp snapshotFormat): fp16 when the monitor renders in fp16 (HDR, 10 bit
        // with render:use_fp16 auto), else 8 bit as before. WHY: the work buffer's image description is taken over below;
        // an 8 bit buffer with an HDR / linear description banded and clipped the faces and the wallpaper.
        const DRMFormat fmt = M->useFP16() ? DRM_FORMAT_ABGR16161616F : DRM_FORMAT_ABGR8888;
        if (!fb->isAllocated() || fb->m_size != px || fb->m_drmFormat != fmt)
            fb->alloc(px.x, px.y, fmt);
        fb->setImageDescription(M->workBufferImageDescription());
        return fb;
    }

    // The turn from the upright screen to the buffer the ring is drawn into, as a column-major mat2 for the ring
    // shaders. WHY identity: Hyprland 0.57 composes the render pass upright (M->m_transformedSize) and turns the whole
    // frame for the monitor at the end, so a turn of our own would turn a rotated / flipped monitor twice. Checked in
    // a nested Hyprland 0.57.2 at all eight transforms 0-7: the same upright picture as at transform 0.
    // the upright pass size in pixels (M->m_pixelSize with width and height swapped on a 90 / 270 degree monitor):
    // every offscreen buffer and the ring use it, as Hyprland 0.57 composes upright (see screenTurn)
    Vector2D uprightPx(PHLMONITOR M) {
        return M->m_transform % 2 ? Vector2D{M->m_pixelSize.y, M->m_pixelSize.x} : M->m_pixelSize;
    }
    std::array<float, 4> screenTurn(PHLMONITOR) {
        return {1.f, 0.f, 0.f, 1.f};
    }
    // bufferBox: an offscreen buffer (wallpaper, faces) is drawn back full screen through Hyprland's pass with the
    // upright box (M->m_transformedSize); Hyprland 0.57 composes the pass upright and turns the frame at the end.

    // Draw the monitor's background/bottom layers into the current framebuffer (face panel wallpaper / backdrop).
    void wallpaperLayers(PHLMONITOR M, const Time::steady_tp& now) {
        SAccess::background(M);
        for (auto const& ls : M->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_BACKGROUND])
            if (auto l = ls.lock())
                SAccess::layer(l, M, now, false);
        for (auto const& ls : M->m_layerSurfaceLayers[ZWLR_LAYER_SHELL_V1_LAYER_BOTTOM])
            if (auto l = ls.lock())
                SAccess::layer(l, M, now, false);
    }

    // overlap of two window boxes (sub-pixel / touching edges are side by side, not stacked)
    bool boxesOverlap(const CBox& a, const CBox& b) {
        constexpr double MIN = 1.0;
        return std::min(a.x + a.w, b.x + b.w) - std::max(a.x, b.x) >= MIN && std::min(a.y + a.h, b.y + b.h) - std::max(a.y, b.y) >= MIN;
    }

    // a window's own drawn body: its current box (what this frame draws) + border and title bars (the
    // decorations' reserved extents). Never the full bounding box (logicalBox / getFullWindowBoundingBox): that
    // also holds the shadow's and glow's extents, the popup tree and, with dim_around, the whole monitor, so
    // side-by-side tiled windows with a shadow range above the gap counted as stacked. Hyprland also keeps a
    // turned-off shadow's extents until the window's decorations update
    CBox windowBody(PHLWINDOW w, uint64_t props) {
        CBox b = w->getWindowMainSurfaceBox();
        b.addExtents(w->getWindowExtentsUnified(props));
        return b;
    }

    // per window (bottom to top): its lift fraction, (rank in its overlap group + 1) / group size.
    // tiled windows never overlap, so they are ONE level, all at the same lift: together they are one
    // member of an overlap group, at its bottom (rank 0). Only floating (and fullscreen) windows step out, above them,
    // sharing the lift among the windows they overlap. Before, a floating window over two tiled ones joined all three
    // into one group, and the two tiled windows got different steps (1/3 and 2/3).
    std::vector<float> liftFractions(const std::vector<CBox>& boxes, const std::vector<bool>& tiled) {
        const int        n    = (int)boxes.size();
        const int        BASE = n; // the tiled level's node
        std::vector<int> grp(n + 1);
        for (int i = 0; i <= n; ++i)
            grp[i] = i;
        auto root = [&](int i) {
            while (grp[i] != i)
                i = grp[i] = grp[grp[i]];
            return i;
        };
        auto node = [&](int i) { return tiled[i] ? BASE : i; };
        for (int i = 0; i < n; ++i)
            for (int j = i + 1; j < n; ++j)
                if (node(i) != node(j) && boxesOverlap(boxes[i], boxes[j]))
                    grp[root(node(i))] = root(node(j));
        std::vector<int> size(n + 1, 0), rank(n + 1, 0);
        bool             anyTiled = false;
        for (int i = 0; i < n; ++i)
            anyTiled |= tiled[i];
        if (anyTiled) // the tiled level is the bottom of its group (the windows are listed tiled first)
            rank[BASE] = size[root(BASE)]++;
        for (int i = 0; i < n; ++i)
            if (!tiled[i])
                rank[i] = size[root(i)]++;
        std::vector<float> out(n);
        for (int i = 0; i < n; ++i)
            out[i] = (float)(rank[node(i)] + 1) / (float)size[root(node(i))];
        return out;
    }

    // a workspace's windows bottom to top: tiled, floating, fullscreen. A pinned floating window is on no face: it
    // belongs to every workspace, so the cube draws it once flat in front (hkAllCube, Hyprland's pinned pass)
    std::vector<PHLWINDOW> stackedWindows(PHLWORKSPACE W) {
        std::vector<PHLWINDOW> tiled, floating, full;
        for (auto const& w : Desktop::windowState()->windows()) {
            if (!w || !w->mapped() || w->isHidden() || w->m_workspace != W || ((w->m_state & Desktop::View::WINDOW_STATE_PINNED) && w->isFloating()))
                continue;
            if (Fullscreen::controller()->isFullscreen(w))
                full.push_back(w);
            else
                (w->isFloating() ? floating : tiled).push_back(w);
        }
        for (auto* v : {&floating, &full})
            tiled.insert(tiled.end(), v->begin(), v->end());
        return tiled;
    }

    // out = mix(snap, glass, matte.a x coverage(snap.a)) into `out` (plain GL, state restored). The coverage
    // gate keeps the matte from pasting glass (bare wallpaper) where no window or decoration drew: an
    // outline rectangle never matches every decoration's real shape (title bar insets, rounding, AA).
    bool composeLayer(PHLMONITOR M, const SP<::Render::IFramebuffer>& snap, const SP<::Render::IFramebuffer>& glass, const SP<::Render::IFramebuffer>& matte,
                      const SP<::Render::IFramebuffer>& out) {
        if (!ensureProgram() || !snap->getTexture() || !glass->getTexture() || !matte->getTexture() || !out->getTexture())
            return false;
        GLint fbo, prog, vao, abuf, tex[3], atex, vp[4];
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
        glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &abuf);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &atex);
        glGetIntegerv(GL_VIEWPORT, vp);
        const GLboolean blend = glIsEnabled(GL_BLEND), scissor = glIsEnabled(GL_SCISSOR_TEST), stencil = glIsEnabled(GL_STENCIL_TEST);
        out->bind();
        glDisable(GL_BLEND);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_STENCIL_TEST);
        glViewport(0, 0, uprightPx(M).x, uprightPx(M).y);
        glUseProgram(g_cprog);
        const GLuint ids[3] = {snap->getTexture()->m_texID, glass->getTexture()->m_texID, matte->getTexture()->m_texID};
        const GLint  locs[3] = {g_cSnap, g_cGlass, g_cMatte};
        for (int i = 0; i < 3; ++i) {
            glActiveTexture(GL_TEXTURE0 + i);
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex[i]);
            glBindTexture(GL_TEXTURE_2D, ids[i]);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glUniform1i(locs[i], i);
        }
        glBindVertexArray(g_vao);
        glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
        const float q[24] = {-1, -1, 0, 1, 0, 0, -1, 1, 0, 1, 0, 1, 1, -1, 0, 1, 1, 0, 1, 1, 0, 1, 1, 1};
        glBufferData(GL_ARRAY_BUFFER, sizeof(q), q, GL_STREAM_DRAW);
        glEnableVertexAttribArray(g_cPos);
        glEnableVertexAttribArray(g_cUV);
        glVertexAttribPointer(g_cPos, 4, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void*)0);
        glVertexAttribPointer(g_cUV, 2, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void*)(4 * sizeof(float)));
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDisableVertexAttribArray(g_cPos);
        glDisableVertexAttribArray(g_cUV);
        for (int i = 2; i >= 0; --i) {
            glActiveTexture(GL_TEXTURE0 + i);
            glBindTexture(GL_TEXTURE_2D, tex[i]);
        }
        glActiveTexture(atex);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glBindBuffer(GL_ARRAY_BUFFER, abuf);
        glBindVertexArray(vao);
        glUseProgram(prog);
        glViewport(vp[0], vp[1], vp[2], vp[3]);
        blend ? glEnable(GL_BLEND) : glDisable(GL_BLEND);
        scissor ? glEnable(GL_SCISSOR_TEST) : glDisable(GL_SCISSOR_TEST);
        stencil ? glEnable(GL_STENCIL_TEST) : glDisable(GL_STENCIL_TEST);
        return true;
    }

    // render workspace `id`'s windows as monitor M would show them into one layer per lift level. Each layer:
    // the windows alone on a transparent buffer (shadows), with the part inside their rounded outlines
    // (borders and title bars included) replaced by the same windows drawn over the wallpaper, so
    // translucent windows and blurred bars show what the desktop shows behind them.
    // returns false when a pass could not be made (beginFullFakeRender / compose failed): the caller then
    // does not remember the face as up to date, so it is drawn again next frame instead of staying stale.
    bool renderFace(PHLMONITOR M, int64_t id, SFaces& f, const Time::steady_tp& now) {
        auto& layers = f.layers[id];
        auto  W      = Hypr::wsFind(id);
        if (!W || W->m_monitor != M) {
            layers.clear();
            return true;
        }
        bool ok = true;
        CRegion    fake{0, 0, INT16_MAX, INT16_MAX};
        const CBox monbox = {0.0, 0.0, M->m_transformedSize.x, M->m_transformedSize.y}; // upright, see bufferBox
        // temporarily make W the visible workspace of M (restored below)
        const auto OLDACTIVE = M->m_activeWorkspace;
        const bool oldVisOld = OLDACTIVE ? OLDACTIVE->visible() : false, oldVisW = W->visible();
        const auto offs = W->m_renderOffset->value();
        const auto alpha = W->m_alpha->value();
        const bool swap = W != OLDACTIVE;
        if (swap) {
            if (OLDACTIVE)
                OLDACTIVE->setVisible(false);
            M->m_activeWorkspace = W;
            W->setVisible(true);
        }
        // drawn as if at rest: only the current value is swapped (a running slide/fade keeps its goal and
        // timing; a warp here would freeze it half-way and leave the workspace offset for good)
        W->m_renderOffset->value() = Vector2D{0, 0};
        W->m_alpha->value()        = 1.f;
        // the swapped flags / values are put back on EVERY way out of here (a scope guard), not only at the end
        struct SRestore {
            std::function<void()> fn;
            void                  now() {
                if (fn)
                    std::exchange(fn, nullptr)();
            }
            ~SRestore() { now(); }
        } restore{[&, OLDACTIVE, oldVisOld, oldVisW, offs, alpha, swap] {
            W->m_renderOffset->value() = offs;
            W->m_alpha->value()        = alpha;
            if (swap) {
                W->setVisible(oldVisW);
                M->m_activeWorkspace = OLDACTIVE;
                if (OLDACTIVE)
                    OLDACTIVE->setVisible(oldVisOld);
            }
        }};
        const bool oldBlock = CTX().m_blockSurfaceFeedback;
        if (swap) // a hidden workspace's surfaces get no feedback from these off-screen passes
            CTX().m_blockSurfaceFeedback = true;
        g_inFace = true;
        g_capWs  = id;
        // WHY (and not snapshot stages): the cube replaces renderAllClientsForWorkspace, which is where
        // Hyprland emits the window stages, INSIDE the render pass of the visible workspace (Renderer.cpp:334 and :438
        // RENDER_PRE_WINDOWS before the windows, :1231 RENDER_POST_WINDOWS after them). A face IS that workspace on
        // screen (live, input goes to it), so it gets them exactly so: emitted inside the face's own passes, not as
        // a snapshot. Whatever a plugin adds to the pass there (a minimize / restore effect, any
        // effect drawn "after the windows") lands on the face, at the face's place, every frame it plays; its damage
        // while the face renders marks that face for the next frame (noteChange, g_capWs), so it keeps playing on a
        // held-still cube. Emitted as a snapshot outside any pass, an effect plugin would show the final window at
        // once (no effect) and anything added would go nowhere. PRE goes into the lowest layer's pass, POST into
        // one pass over the top layer after it is composed (the glass compose would cut it out inside windows). A
        // face with no window (its last one just minimized or closing) gets a layer only if something was drawn.
        // Plugins see M->m_activeWorkspace = this face's workspace, as for the real one.
        auto emitWinStage = [M](eRenderStage st) {
            const bool oldSnap                     = CTX().m_renderingSnapshot;
            const auto oldMon                      = CTX().m_data.pMonitor;
            CTX().m_renderingSnapshot  = false;
            CTX().m_data.pMonitor = M;
            Event::bus()->m_events.render.stage.emit(Event::SRenderStageEvent{.stage = st, .monitor = M, .context = std::ref(CTX())});
            CTX().m_data.pMonitor = oldMon;
            CTX().m_renderingSnapshot  = oldSnap;
        };

        std::vector<PHLWINDOW> wins;
        std::vector<CBox>      boxes;
        std::vector<bool>      tiled;
        for (auto const& w : stackedWindows(W)) {
            if (!g_pHyprRenderer->shouldRenderWindow(w))
                continue;
            wins.push_back(w);
            boxes.push_back(windowBody(w, Desktop::View::RESERVED_EXTENTS));
            tiled.push_back(!w->isFloating() && !Fullscreen::controller()->isFullscreen(w));
        }
        const auto         fr = liftFractions(boxes, tiled);
        std::vector<float> keys;
        for (float x : fr)
            if (std::none_of(keys.begin(), keys.end(), [x](float k) { return std::fabs(k - x) < 1e-5f; }))
                keys.push_back(x);
        const auto fades = windowFadeouts(M, W);
        if (keys.empty() && !fades.empty())
            keys.push_back(1.f); // the last window closing: its fade still needs a layer
        std::sort(keys.begin(), keys.end());
        layers.resize(keys.size());
        // the windows of a layer as Hyprland stacks them (renderWorkspaceWindows): tiled ones, closing tiled ones
        // (lowest layer), floating ones, closing floating ones (top layer)
        auto drawLayer = [&](size_t g, const std::vector<PHLWINDOW>& gw) {
            for (auto const& w : gw)
                if (!w->isFloating())
                    SAccess::window(w, M, now);
            if (!fades.empty() && g == 0)
                g_pHyprRenderer->renderFadeouts(CTX(), M, Desktop::FADEOUT_PLANE_WINDOW_TILED, W);
            for (auto const& w : gw)
                if (w->isFloating())
                    SAccess::window(w, M, now);
            if (!fades.empty() && g + 1 == keys.size()) {
                g_pHyprRenderer->renderFadeouts(CTX(), M, Desktop::FADEOUT_PLANE_WINDOW_FLOATING, W);
                g_pHyprRenderer->renderFadeouts(CTX(), M, Desktop::FADEOUT_PLANE_WINDOW_OVER_FULLSCREEN, W);
            }
        };
        const SP<::Render::ITexture> bg = f.backdrop && f.backdropValid ? f.backdrop->getTexture() : nullptr;
        for (size_t g = 0; g < keys.size(); ++g) {
            std::vector<PHLWINDOW> gw;
            for (size_t i = 0; i < wins.size(); ++i)
                if (std::fabs(fr[i] - keys[g]) < 1e-5f)
                    gw.push_back(wins[i]);
            layers[g].frac = keys[g];
            const float scale = M->m_scale;
            // the windows' rounded outlines (border and title bars included): the matte below and edge_aa
            std::vector<CBox> obox;
            std::vector<int>  orad;
            layers[g].outlines.clear();
            for (auto const& w : gw) {
                const int border = w->backend().traits().suggestsNoBorder ? 0 : w->presentation().borderSize();
                // the reserved extents already hold the border (and title bars): no extra expand
                CBox outline = windowBody(w, Desktop::View::RESERVED_EXTENTS);
                outline.translate(-M->m_position).scale(scale).round();
                // WHY 0 for square corners: Hyprland's border shader draws square border corners when rounding is 0,
                // whatever the border size, so rounding + border gave a sharp window a curved notch on the cube
                // (Omarchy's default look: rounding = 0, border_size = 2). Rounded windows keep rounding + border.
                const float rnd = w->presentation().rounding();
                const int   rad = rnd > 0 ? (int)std::round((rnd + border) * scale) : 0;
                obox.push_back(outline);
                orad.push_back(rad);
                if (outline.w >= 1 && outline.h >= 1)
                    layers[g].outlines.push_back({(float)outline.x, (float)outline.y, (float)outline.w, (float)outline.h, (float)rad, (float)w->presentation().roundingPower()});
            }
            auto snap      = ensureFB(layers[g].fb, M, "spacecube layer");
            // 0. the windows alone, transparent around them
            if (!g_pHyprRenderer->beginFullFakeRender(M, fake, snap)) {
                ok = false;
                continue;
            }
            CTX().m_renderingSnapshot = true;
            g_pHyprRenderer->draw(CTX(), CClearPassElement::SClearData{CHyprColor(0, 0, 0, 0)}, fake);
            g_pHyprRenderer->startRenderPass(CTX());
            if (g == 0)
                emitWinStage(RENDER_PRE_WINDOWS);
            drawLayer(g, gw);
            g_pHyprRenderer->endRender();
            CTX().m_renderingSnapshot = false;
            if (!bg)
                continue;
            // 1. the same windows over the wallpaper (their blur samples the right pixels)
            auto glass = ensureFB(f.glass, M, "spacecube glass");
            if (!g_pHyprRenderer->beginFullFakeRender(M, fake, glass)) {
                ok = false;
                continue;
            }
            g_pHyprRenderer->draw(CTX(), CClearPassElement::SClearData{CHyprColor(0, 0, 0, 0)}, fake);
            g_pHyprRenderer->startRenderPass(CTX());
            g_pHyprRenderer->draw(CTX(), CTexPassElement::SRenderData{.tex = bg, .box = monbox}, fake);
            drawLayer(g, gw);
            g_pHyprRenderer->endRender();
            // 2. their rounded outlines
            auto matte = ensureFB(f.matte, M, "spacecube matte");
            if (!g_pHyprRenderer->beginFullFakeRender(M, fake, matte)) {
                ok = false;
                continue;
            }
            g_pHyprRenderer->draw(CTX(), CClearPassElement::SClearData{CHyprColor(0, 0, 0, 0)}, fake);
            g_pHyprRenderer->startRenderPass(CTX());
            for (size_t i = 0; i < gw.size(); ++i) {
                if (obox[i].w < 1 || obox[i].h < 1)
                    continue;
                g_pHyprRenderer->draw(CTX(), CRectPassElement::SRectData{.box = obox[i], .color = CHyprColor(1, 1, 1, 1), .round = orad[i], .roundingPower = gw[i]->presentation().roundingPower()}, fake);
            }
            g_pHyprRenderer->endRender();
            // 3. inside the outlines, where the windows drew, the glass replaces the plain windows
            auto comp = ensureFB(f.comp, M, "spacecube layer");
            if (composeLayer(M, snap, glass, matte, comp))
                std::swap(layers[g].fb, f.comp);
            else
                ok = false;
        }

        // RENDER_POST_WINDOWS (see emitWinStage above): drawn over the composed top layer, as Hyprland draws it over
        // the windows
        {
            const bool fresh = layers.empty() || !layers.back().fb;
            if (fresh) {
                layers.resize(1);
                layers[0].frac = 1.f;
                layers[0].outlines.clear();
            }
            auto top = fresh ? ensureFB(layers.back().fb, M, "spacecube layer") : layers.back().fb;
            if (g_pHyprRenderer->beginFullFakeRender(M, fake, top)) {
                if (fresh)
                    g_pHyprRenderer->draw(CTX(), CClearPassElement::SClearData{CHyprColor(0, 0, 0, 0)}, fake);
                g_pHyprRenderer->startRenderPass(CTX());
                if (fresh)
                    emitWinStage(RENDER_PRE_WINDOWS);
                emitWinStage(RENDER_POST_WINDOWS);
                const bool drawn = !CTX().m_pass.empty();
                g_pHyprRenderer->endRender();
                if (fresh && !drawn && keys.empty())
                    layers.clear();
            } else {
                ok = false;
                if (fresh && keys.empty())
                    layers.clear();
            }
        }
        CTX().m_blockSurfaceFeedback = oldBlock;
        g_inFace                                 = false;
        g_capWs                                  = -1;
        { // the mip chain of every face layer (trilinear + anisotropic sampling, see the ring draw)
            GLint old = 0;
            glGetIntegerv(GL_TEXTURE_BINDING_2D, &old);
            for (auto& l : layers)
                if (l.fb && l.fb->getTexture()) {
                    glBindTexture(GL_TEXTURE_2D, l.fb->getTexture()->m_texID);
                    glGenerateMipmap(GL_TEXTURE_2D);
                }
            glBindTexture(GL_TEXTURE_2D, old);
        }
        restore.now();
        if (W != OLDACTIVE)
            g_pHyprRenderer->sendFrameEventsToWorkspace(M, W, now);
        // WHY always: a held-still cube has no frame timer, so a face's windows
        // must wake frames by their commits, and only watched surfaces report them.
        watchFace(W);
        return ok;
    }

    void freeBlur(SFaces& f) { // drop a monitor's cached blur framebuffer (wallpaper change, unload, monitor gone)
        if (f.blurFbo[0])
            glDeleteFramebuffers(2, f.blurFbo);
        if (f.blurTex[0])
            glDeleteTextures(2, f.blurTex);
        f.blurFbo[0] = f.blurFbo[1] = f.blurTex[0] = f.blurTex[1] = 0;
        f.blurW = f.blurH = 0;
        f.blurred         = false;
    }

    // Gaussian blur of the wallpaper (sigma = backdrop_blur px at 1920 wide, edge clamp) on a 1/8 size copy:
    // horizontal into blurTex[0], vertical into blurTex[1]
    void blurBackdrop(PHLMONITOR M, SFaces& f) {
        if (!ensureProgram() || !f.backdrop || !f.backdrop->getTexture())
            return;
        const Vector2D px = uprightPx(M);
        const int      sw = std::max(8, (int)px.x / 8), sh = std::max(8, (int)px.y / 8);
        // the GL state is saved BEFORE the buffers are (re)made: making them binds a texture and a framebuffer,
        // which the restore below then did not undo (it had saved the already-changed bindings)
        GLint fbo, prog, vao, abuf, tex, atex, vp[4];
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &fbo);
        glGetIntegerv(GL_CURRENT_PROGRAM, &prog);
        glGetIntegerv(GL_VERTEX_ARRAY_BINDING, &vao);
        glGetIntegerv(GL_ARRAY_BUFFER_BINDING, &abuf);
        glGetIntegerv(GL_ACTIVE_TEXTURE, &atex);
        glActiveTexture(GL_TEXTURE0);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &tex);
        glGetIntegerv(GL_VIEWPORT, vp);
        const GLboolean blend = glIsEnabled(GL_BLEND), scissor = glIsEnabled(GL_SCISSOR_TEST);
        const bool fp16 = M->useFP16(); // same depth as the backdrop buffer (ensureFB)
        if (f.blurW != sw || f.blurH != sh || f.blurFP16 != fp16) {
            freeBlur(f);
            glGenTextures(2, f.blurTex);
            glGenFramebuffers(2, f.blurFbo);
            for (int i = 0; i < 2; ++i) {
                glBindTexture(GL_TEXTURE_2D, f.blurTex[i]);
                if (fp16) // Hyprland enables fp16 only with EXT_color_buffer_half_float (OpenGL.cpp m_fp16Supported)
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA16F, sw, sh, 0, GL_RGBA, GL_HALF_FLOAT, nullptr);
                else
                    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, sw, sh, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
                glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
                glBindFramebuffer(GL_FRAMEBUFFER, f.blurFbo[i]);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, f.blurTex[i], 0);
            }
            f.blurW    = sw;
            f.blurH    = sh;
            f.blurFP16 = fp16;
        }
        glDisable(GL_BLEND);
        glDisable(GL_SCISSOR_TEST);
        glViewport(0, 0, sw, sh);
        glUseProgram(g_bprog);
        glBindVertexArray(g_vao);
        glBindBuffer(GL_ARRAY_BUFFER, g_vbo);
        const float q[24] = {-1, -1, 0, 1, 0, 0, -1, 1, 0, 1, 0, 1, 1, -1, 0, 1, 1, 0, 1, 1, 0, 1, 1, 1};
        glBufferData(GL_ARRAY_BUFFER, sizeof(q), q, GL_STREAM_DRAW);
        glEnableVertexAttribArray(g_bPos);
        glEnableVertexAttribArray(g_bUV);
        glVertexAttribPointer(g_bPos, 4, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void*)0);
        glVertexAttribPointer(g_bUV, 2, GL_FLOAT, GL_FALSE, 6 * sizeof(float), (void*)(4 * sizeof(float)));
        glUniform1i(g_bTex, 0);
        const float sigma = std::max(0.5f, Opts::get().backdrop_blur * (float)px.x / 1920.f / ((float)px.x / sw));
        glUniform1f(g_bSigma, sigma);
        // pass 1: full size wallpaper -> small, horizontal
        const GLuint src = f.backdrop->getTexture()->m_texID;
        glBindTexture(GL_TEXTURE_2D, src);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glBindFramebuffer(GL_FRAMEBUFFER, f.blurFbo[0]);
        glUniform2f(g_bDir, 1.f / sw, 0.f);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        // pass 2: vertical
        glBindTexture(GL_TEXTURE_2D, f.blurTex[0]);
        glBindFramebuffer(GL_FRAMEBUFFER, f.blurFbo[1]);
        glUniform2f(g_bDir, 0.f, 1.f / sh);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDisableVertexAttribArray(g_bPos);
        glDisableVertexAttribArray(g_bUV);
        // restore
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glBindTexture(GL_TEXTURE_2D, tex);
        glActiveTexture(atex);
        glBindBuffer(GL_ARRAY_BUFFER, abuf);
        glBindVertexArray(vao);
        glUseProgram(prog);
        glViewport(vp[0], vp[1], vp[2], vp[3]);
        blend ? glEnable(GL_BLEND) : glDisable(GL_BLEND);
        scissor ? glEnable(GL_SCISSOR_TEST) : glDisable(GL_SCISSOR_TEST);
        f.blurred = true;
    }

    // The pass behind the ring: blurred (or flat) wallpaper at backdrop_brightness, then the ring element is added.
    void renderBackdrop(PHLMONITOR M, SFaces& f, const Time::steady_tp& now) {
        auto    fb = ensureFB(f.backdrop, M, "spacecube backdrop");
        CRegion fake{0, 0, (int)M->m_transformedSize.x, (int)M->m_transformedSize.y};
        if (!g_pHyprRenderer->beginFullFakeRender(M, fake, fb))
            return;
        g_inFace = true;
        const auto pc = Opts::get().panel_color; // also the panels' ground under the wallpaper
        g_pHyprRenderer->draw(CTX(), CClearPassElement::SClearData{CHyprColor(((pc >> 16) & 255) / 255.f, ((pc >> 8) & 255) / 255.f, (pc & 255) / 255.f, 1)});
        g_pHyprRenderer->startRenderPass(CTX());
        wallpaperLayers(M, now);
        g_pHyprRenderer->endRender();
        g_inFace        = false;
        f.backdropValid = true;
        f.blurred       = false;
        blurBackdrop(M, f); // always blurred (backdrop_blur is a fixed sigma, no wallpaper_blur option)
        f.wallGen++;
    }

    // the frame rule of afterFrame (the frame-timer fallback is gone, renderMonitor is required): a cube whose state changed since the last look wants
    // a frame, and so does one standing still for at most `grace` looks (the motion's last step is seen to end)
    bool wantsFrame(CCube& c, int grace) {
        if (c.m_changes != c.m_changesSeen) {
            c.m_changesSeen = c.m_changes;
            c.m_stillTicks  = 0;
            return true;
        }
        return ++c.m_stillTicks <= grace;
    }
    // a frame after the current one: from inside a frame (a commit Hyprland applies there) damage would be consumed
    // a one-shot wl idle source instead of the 1 ms frame-timer kick. It runs when the event
    // loop has finished the dispatch that drew this frame, so the damage belongs to the next frame (same order as
    // the 1 ms timer, no wall-clock delay). Arming again before it ran is a no-op; exit() removes a pending one.
    wl_event_source* g_wakeIdle = nullptr;
    void             wakeSoon() {
        if (g_wakeIdle || !g_pCompositor || !g_pCompositor->m_wlEventLoop)
            return;
        g_wakeIdle = wl_event_loop_add_idle(g_pCompositor->m_wlEventLoop, [](void*) {
            g_wakeIdle = nullptr; // libwayland frees an idle source after it ran
            g_selfDamage++;
            forEachVisible([](CCube&, const PHLMONITOR& M) {
                g_pHyprRenderer->damageMonitor(M);
            });
            g_selfDamage--;
        }, nullptr);
    }

    void renderFaces(PHLMONITOR M);
    // render.pre: if this monitor's cube is visible, render every camera-facing face offscreen (or reuse the cache).
    void onPre(PHLMONITOR M) {
        // frame start for the motion engines first (Glue::frameStart): what they write now is this
        // frame's state.
        // WHY only while the state moves: a writer's frame start exists to advance a motion; a cube held
        // still (or at rest) has nothing to advance, and calling Lua there every frame - a window animating on a
        // face makes 60 frames a second - is pure cost. It fires for the frame after a write made outside a frame
        // start (an event started or changed a motion: the switch, a key release, a drag step, a lock landing; the
        // switch's frame is how a turn starts without a native one-frame flash), and while the frame-start
        // writes keep changing the state, plus STILL_FRAMES frames of grace, so a motion that has reached its
        // target is seen to end by its writer.
        // So still: 0 frame-start calls; moving: one per frame.
        constexpr int STILL_FRAMES = 1;
        if (M) {
            auto* g    = cubeFor(M, false);
            bool  fire = false;
            if (g) {
                if (g->m_changes != g->m_changesAtFrame) {
                    g->m_changesAtFrame = g->m_changes;
                    g->m_stillFrames    = 0;
                } else if (g->m_stillFrames <= STILL_FRAMES)
                    g->m_stillFrames++; // counts only up to the grace (an int bumped on every idle frame overflowed after months)
                // the grace only while the cube is shown: a landed cube has no motion left to see end (an engine still
                // animating asks for its frame itself: CEngine::frame -> H.more -> m_pendingWrite). WHY: after landing, the
                // next unrelated redraw (a window animating) ran one no-op frame start (a flaky test).
                fire                = g->m_pendingWrite || (g->m_stillFrames <= STILL_FRAMES && g->visible());
                g->m_pendingWrite   = false;
            }
            if (fire) {
                Draw::inFrameStart = true;
                Glue::frameStart(M->m_name);
                Draw::inFrameStart = false;
                if (g && g->m_changes != g->m_changesAtFrame) { // this frame's tick moved it
                    g->m_changesAtFrame = g->m_changes;
                    g->m_stillFrames    = 0;
                }
            }
        }
        // WHY the faces are drawn at the RENDER_PRE stage, not here: Hyprland emits
        // render.pre (here) and only then the RENDER_PRE stage (Renderer.cpp:2095 then :2107; nothing is drawn
        // between them). Other plugins do their per-frame bookkeeping at RENDER_PRE: an effect plugin may end a finished
        // animation there (reapAnims -> finishAnim -> unhideWindow: the window's alpha goes 0 -> 1). Drawn here, a
        // face saw the frame BEFORE that bookkeeping: on the frame an effect animation ends (a Super+drag+Alt carry's
        // landing pop) the window was still hidden and the effect already over, so the face showed the landing
        // spot without the window for exactly one frame (1 hole frame per carry).
        // Without the cube Hyprland draws after RENDER_PRE, so it never saw that half state.
        // HOW: the frame start above stays here (it sets this frame's cube state); the faces are drawn by a
        // RENDER_PRE listener that is made anew at every render.pre, so it is the newest listener and Hyprland
        // calls it after every other plugin's RENDER_PRE work (listeners run in the order they were made),
        // whatever order the plugins were loaded in. Still before beginRender, as before.
        auto* c = cubeFor(M, false);
        if (!c || !c->visible()) {
            g_lFaces.reset();
            g_facesMon.reset();
            renderFaces(M); // only clears the cache (no cube on screen)
            return;
        }
        g_facesMon = M;
        g_preStage = true;
        g_lFaces   = Event::bus()->m_events.render.stage.listen([](const Event::SRenderStageEvent& ev) {
            if (ev.stage != RENDER_PRE)
                return;
            g_preStage   = false;
            const auto m = g_facesMon.lock();
            g_facesMon.reset();
            if (m)
                renderFaces(m);
        });
    }

    // the faces of this frame (from the RENDER_PRE listener made in onPre, see there)
    void renderFaces(PHLMONITOR M) {
        auto* c = cubeFor(M, false);
        // no cube on screen: nothing is recorded, so nothing cached stays valid.
        // and nothing is kept either: the first frame after the cube closed on this monitor
        // frees ALL its per-face pictures (every face layer, the glass / matte / comp scratch, the backdrop and the
        // blur textures; no threshold), exactly as for a monitor that went away. The next open draws every face
        // anew (backdrop first, then each face: no entry = no cached key). Measured: 64 faces kept ~330 MiB
        // of VRAM after closing.
        auto off = [&] {
            SpaceCube::Draw::forgetMonitor(M);
            // with no cube on screen anywhere the surface watches go too (every face key they fed is gone
            // with forgetMonitor; before, their commit listeners stayed after close)
            if (!anyCubeVisible())
                g_watch.clear();
        };
        // WHY no cube work at rest: Hyprland draws the frame itself (hkAll passes through) and the faces would
        // cost 2.9 ms per frame unseen.
        // a monitor without a size yet (mode switch, a new output): no ring for it (its aspect would divide by 0)
        if (!c || !c->visible() || !::Render::GL::g_pHyprOpenGL || M->m_transformedSize.x < 1 || M->m_transformedSize.y < 1)
            return off();
        g_selfDamage++; // the faces and the backdrop are drawn with Hyprland's own code: its damage calls are ours

        const auto now = Time::steadyNow();
        auto&      f   = g_faces[M.get()];
        ::Render::GL::g_pHyprOpenGL->makeEGLCurrent();
        std::erase_if(g_watch, [](auto const& e) { return e.second.surf.expired(); });
        if (!f.backdropValid) {
            renderBackdrop(M, f, now);
            f.wallSig = wallpaperSig(M); // after: watches for the wallpaper's surfaces exist now
        } else if (Opts::get().wallpaper_live) {
            if (const uint64_t ws = wallpaperSig(M); ws != f.wallSig) {
                renderBackdrop(M, f, now);
                f.wallSig = ws;
            }
        }

        // the face cache (always on, no face_cache option): only a face something changed on (faceDirty) or
        // whose window set / frame setup changed (faceKey) is drawn again.
        std::vector<int> need;
        buildRing(*c, M->m_transformedSize.x / M->m_transformedSize.y, &need, {});
        { // running animations / transformers: their faces, and once more the frame after they ended
            auto now2 = animatedFaces();
            for (auto id : now2)
                f.dirty.insert(id);
            for (auto id : f.animated)
                f.dirty.insert(id);
            f.animated = std::move(now2);
        }
        // a face that left the screen was not followed: drawn fresh when it comes back
        std::erase_if(f.key, [&](auto const& e) { return std::find(need.begin(), need.end(), c->faceOf(e.first) - 1) == need.end(); });
        // the backdrop a face's glass was drawn over: its texture and, as it is redrawn in place, its generation
        const uint64_t bdGen = f.backdropValid && f.backdrop && f.backdrop->getTexture() ? ((uint64_t)f.backdrop->getTexture()->m_texID ^ (f.wallGen * 0xD6E8FEB86659FD93ull)) : 0;
        const uint64_t extra = bdGen ^ (g_cfgGen * 0x9E3779B97F4A7C15ull);
        for (int i : need) {
            const int64_t id = c->wsOf(i + 1); // this monitor's workspace for face i (or a guest)
            auto W = Hypr::wsFind(id);
            if (W && W->m_monitor == M) {
                const uint64_t k       = faceKey(M, W, extra);
                auto           it      = f.key.find(id);
                const bool     changed = faceDirty(f, W);
                if (!changed && it != f.key.end() && it->second == k && f.layers.contains(id)) {
                    if (W != M->m_activeWorkspace)
                        g_pHyprRenderer->sendFrameEventsToWorkspace(M, W, now);
                    continue;
                }
                // remembered as up to date only when it was really drawn (renderFace watches the face itself;
                // the second watchFace here is gone)
                if (renderFace(M, id, f, now))
                    f.key[id] = faceKey(M, W, extra);
                else
                    f.key.erase(id);
                continue;
            }
            f.key.erase(id);
            renderFace(M, id, f, now);
        }
        f.dirty = std::move(f.dirtyNext);
        f.dirtyNext.clear();
        f.anon.clear();
        f.dirtyAll = false;
        // WHY no damage here any more: damage made inside the frame is consumed by it, so it never kept frames
        // coming; side faces wake frames through noteChange (their windows' changes), a moving cube through
        // afterFrame (the frame just drawn asks for the next one).
        g_selfDamage--;
    }

    // ---------------------------------------------------------------- main pass replacement
    using FAll = void (*)(RENDERER*, ::Render::CRenderContext&, PHLMONITOR, PHLWORKSPACE, const Time::steady_tp&, ::Render::eSceneMode, const Vector2D&, const float&);
    void hkAllCube(RENDERER* self, PHLMONITOR M, SFaces& f, const Time::steady_tp& now);
    // Hook of renderAllClientsForWorkspace: with no cube, call the original. With a cube, take hkAllCube instead.
    // WHY the eSceneMode overload: in 0.57 the plain overload only forwards to it (MONITOR) and may be inlined at its
    // one caller, so this one is the hook that always runs; any other scene mode (workspace scenes) passes through.
    void hkAll(RENDERER* self, ::Render::CRenderContext& ctx, PHLMONITOR M, PHLWORKSPACE W, const Time::steady_tp& now, ::Render::eSceneMode mode, const Vector2D& translate,
               const float& scale) {
        auto* c = (!g_inFace && M && !ctx.m_renderingSnapshot && mode == ::Render::eSceneMode::MONITOR) ? cubeFor(M, false) : nullptr;
        if (!c || !c->visible() || W != M->m_activeWorkspace || translate != Vector2D{} || scale != 1.f || M->m_transformedSize.x < 1 || M->m_transformedSize.y < 1) {
            // WHY no session-lock check: the lock screen is drawn by Hyprland after this pass and covers the cube
            // hiding under a lock is an add-on's choice
            ((FAll)g_hkAll->m_original)(self, ctx, M, W, now, mode, translate, scale);
            return;
        }
        auto& f = g_faces[M.get()];
        g_selfDamage++;
        hkAllCube(self, M, f, now);
        g_selfDamage--;
    }
    // Replace the monitor's main pass: backdrop, the ring, a special-workspace veil, then top/overlay layers and popups.
    void hkAllCube(RENDERER* self, PHLMONITOR M, SFaces& f, const Time::steady_tp& now) {
        auto* c = cubeFor(M, false);

        // backdrop
        if (f.backdrop && f.backdropValid && f.blurred) {
            // drawn by the ring element (own Gaussian blur)
        } else if (f.backdrop && f.backdropValid) {
            CTexPassElement::SRenderData t;
            t.tex          = f.backdrop->getTexture();
            t.box          = {0, 0, M->m_transformedSize.x, M->m_transformedSize.y};
            CTX().m_pass.add(makeUnique<CTexPassElement>(t));
        } else
            wallpaperLayers(M, now);

        // the ring
        auto ring = buildRing(*c, M->m_transformedSize.x / M->m_transformedSize.y, nullptr, [&](int i) {
            std::vector<SLayerTex> out;
            auto                   it = f.layers.find(c->wsOf(i + 1));
            if (it != f.layers.end())
                for (auto const& l : it->second)
                    if (l.fb && l.fb->getTexture())
                        out.push_back({l.fb->getTexture()->m_texID, l.frac, &l.outlines});
            return out;
        }, (f.backdrop && f.backdropValid && f.backdrop->getTexture()) ? f.backdrop->getTexture()->m_texID : 0);
        if (f.backdrop && f.backdropValid && f.blurred) {
            ring.backdrop      = f.blurTex[1];
            ring.backdropShade = std::clamp(Opts::get().backdrop_brightness, 0.f, 1.f);
        }
        CTX().m_pass.add(makeUnique<CRingElement>(std::move(ring), uprightPx(M), M->m_transformedSize, screenTurn(M))); // upright pass size, see screenTurn

        // flat in front as Hyprland draws them over the workspace (renderAllClientsForWorkspace, Renderer.cpp
        // 1186-1230): the special workspace's veil (the monitor's own dim_special / blur:special animations), a
        // special workspace shown on this monitor, then the pinned floating windows. WHY:
        // without the veil the scratchpad stood undimmed over the cube; a pinned window was drawn into the
        // active face and turned away with it, though it is on every workspace
        if (M->m_specialDim->value() != 0.F || M->m_specialBlur->value() != 0.F) {
            CRectPassElement::SRectData d;
            d.box   = {0, 0, M->m_transformedSize.x, M->m_transformedSize.y};
            d.color = CHyprColor(0, 0, 0, M->m_specialDim->value());
            if (M->m_specialBlur->value() != 0.F) {
                d.blur  = true;
                d.blurA = M->m_specialBlur->value();
            }
            CTX().m_pass.add(makeUnique<CRectPassElement>(d));
        }
        for (auto const& w : State::workspaceState()->workspaces()) {
            auto ws = w.lock();
            if (ws && Hypr::wsSpecial(ws) && ws->m_monitor == M && ws->m_alpha->value() > 0.F)
                SAccess::windows(M, ws, now);
        }
        for (auto const& w : Desktop::windowState()->windows())
            if (w && (w->mapped() || !w->isHidden()) && (w->m_state & Desktop::View::WINDOW_STATE_PINNED) && w->isFloating() && self->shouldRenderWindow(w, M))
                SAccess::window(w, M, now);

        // top / overlay layers and all layer popups stay flat in front, each followed by its closing fades and the
        // drag-and-drop icon last, in Hyprland's order (renderAllClientsForWorkspace, Renderer.cpp:1233-1251)
        // WHY: this pass replaces Hyprland's, which draws a closing layer / layer popup
        // (notification, launcher, bar menu) as a fadeout after its plane and the DnD icon at the very end. Without
        // them a closing notification vanished at once and a file dragged from a window showed no icon while the
        // cube was open. They are screen-space like the layers, so they stay flat (not on a face).
        for (auto lay : {ZWLR_LAYER_SHELL_V1_LAYER_TOP, ZWLR_LAYER_SHELL_V1_LAYER_OVERLAY}) {
            for (auto const& ls : M->m_layerSurfaceLayers[lay])
                if (auto l = ls.lock())
                    SAccess::layer(l, M, now, false);
            self->renderFadeouts(CTX(), M, lay == ZWLR_LAYER_SHELL_V1_LAYER_TOP ? Desktop::FADEOUT_PLANE_LAYER_TOP : Desktop::FADEOUT_PLANE_LAYER_OVERLAY);
        }
        for (auto const& lsl : M->m_layerSurfaceLayers)
            for (auto const& ls : lsl)
                if (auto l = ls.lock())
                    SAccess::layer(l, M, now, true);
        self->renderFadeouts(CTX(), M, Desktop::FADEOUT_PLANE_POPUP);
        SAccess::dragIcon(M, now);
    }
}

namespace {
    // ---- the renderer's damage calls (face_cache: what changed on screen, see noteChange)
    CFunctionHook *g_hkDBox = nullptr, *g_hkDBoxI = nullptr, *g_hkDWin = nullptr, *g_hkDSurf = nullptr, *g_hkDMon = nullptr, *g_hkRMon = nullptr, *g_hkSolitary = nullptr;
    // True fullscreen (games, mpv --fs, video): an opaque fullscreen window makes Hyprland 0.57.2 draw only that window.
    // CMonitor::recheckSolitary sets m_solitaryClient once per frame, MonitorFrameScheduler::onFrame; renderMonitor then
    // skips the scene and with it renderAllClientsForWorkspace, our hkAll; direct scanout and tearing hang on the same
    // m_solitaryClient. While this monitor's cube is open or still drawn it has no solitary client, so the scene and
    // the cube are drawn and direct scanout / tearing stay off; after landing the next frame's check sets it again.
    // WHY "open" too: the engine opens before the frame's render.pre writes the first cube state (visible() is still
    // false then); without it the first open frame was the bare fullscreen window. Costs nothing without a fullscreen
    // window (the original returns with no solitary client and we only read it).
    using FSolitary = void (*)(Monitor::CMonitor*);
    void hkSolitary(Monitor::CMonitor* self) {
        ((FSolitary)g_hkSolitary->m_original)(self);
        if (!self || self->m_solitaryClient.expired())
            return;
        const auto M = self->m_self.lock();
        if (!M)
            return;
        auto* c = cubeFor(M, false);
        auto* e = Glue::engine(M->m_name, false);
        if ((c && c->visible()) || (e && e->active()))
            self->m_solitaryClient.reset();
    }
    using FDBox  = void (*)(RENDERER*, const CBox&, bool);
    using FDBoxI = void (*)(RENDERER*, const int&, const int&, const int&, const int&);
    using FDWin  = void (*)(RENDERER*, PHLWINDOW, bool);
    using FDSurf = void (*)(RENDERER*, SP<CWLSurfaceResource>, double, double, double);
    using FDMon  = void (*)(RENDERER*, PHLMONITOR);
    using FRMon  = void (*)(RENDERER*, PHLMONITOR, bool);
    // The next cube frame is asked for by the frame that was just drawn, not by a 16 ms
    // timer. Right after Hyprland has rendered and committed a monitor (its damage is consumed and rotated), a cube
    // whose state changed during that frame (a writer ticked at frame start, Cube::set) or within the last
    // STILL_FRAMES_CHAIN frames damages its monitor: Hyprland schedules the next frame at the next vblank. So a
    // moving cube is drawn once per refresh, locked to the display, and stops asking a few frames after it stands
    // still (held open: no frames; a window changing on a face wakes frames itself: noteChange / wakeSoon).
    // No fallback: without the renderMonitor hook the cube cannot animate (init says so in the log).
    constexpr int STILL_FRAMES_CHAIN = 2;
    void          afterFrame(const PHLMONITOR& m) {
        forEachVisible([&](CCube& c, const PHLMONITOR& M) {
            if (M != m || !wantsFrame(c, STILL_FRAMES_CHAIN))
                return;
            g_selfDamage++;
            g_pHyprRenderer->damageMonitor(M);
            g_selfDamage--;
        });
    }
    void hkRMon(RENDERER* self, PHLMONITOR m, bool commit) { // wraps a monitor render; after a committed one, afterFrame asks for the next frame if the cube still wants one
        g_woken.erase(m.get()); // wakeVisible: this frame answers every wake asked so far
        g_inRender++;
        ((FRMon)g_hkRMon->m_original)(self, m, commit);
        g_inRender--;
        g_preStage = false; // (safety: a frame that never reached RENDER_PRE)
        if (commit && m)
            afterFrame(m);
    }
    // Damage hooks: tell the face cache that this region / window / surface / monitor changed (noteChange / markFace).
    void hkDBox(RENDERER* self, const CBox& box, bool skip) {
        noteChange(__builtin_return_address(0), box, nullptr, nullptr);
        ((FDBox)g_hkDBox->m_original)(self, box, skip);
    }
    void hkDBoxI(RENDERER* self, const int& x, const int& y, const int& w, const int& h) {
        noteChange(__builtin_return_address(0), CBox{(double)x, (double)y, (double)w, (double)h}, nullptr, nullptr);
        ((FDBoxI)g_hkDBoxI->m_original)(self, x, y, w, h);
    }
    void hkDWin(RENDERER* self, PHLWINDOW w, bool full) {
        if (w)
            noteChange(__builtin_return_address(0), {}, w, nullptr);
        ((FDWin)g_hkDWin->m_original)(self, w, full);
    }
    void hkDSurf(RENDERER* self, SP<CWLSurfaceResource> s, double x, double y, double scale) {
        // as Hyprland: a commit that damaged nothing changed nothing
        if (s && anyCubeVisible())
            if (auto ws = Desktop::View::CWLSurface::fromResource(s)) {
                CRegion r = ws->computeDamage(std::nullopt);
                if (!r.empty() && Desktop::View::CLayerSurface::fromView(ws->view())) {
                    // a layer surface (bar, wallpaper, notification) is never on a face: the wallpaper reaches the
                    // faces through the backdrop (wallpaperSig), the top layers are drawn flat in front of the cube
                } else if (!r.empty()) {
                    if (scale != 1.0)
                        r.scale(scale);
                    r.translate({x, y});
                    noteChange(__builtin_return_address(0), r.getExtents(), Desktop::View::CWindow::fromView(ws->view()), nullptr);
                }
            }
        ((FDSurf)g_hkDSurf->m_original)(self, s, x, y, scale);
    }
    void hkDMon(RENDERER* self, PHLMONITOR m) {
        if (m)
            noteChange(__builtin_return_address(0), {}, nullptr, m);
        ((FDMon)g_hkDMon->m_original)(self, m);
    }

}

namespace SpaceCube::Draw {
    // WHY: the cube draws with OpenGL (GLES calls on Hyprland's g_pHyprOpenGL). Hyprland 0.57 can also run a Vulkan
    // renderer, where g_pHyprOpenGL is null: there the plugin stays inert and says why instead of crashing on the first frame.
    bool openGL() {
        return g_pHyprRenderer && g_pHyprRenderer->type() == ::Render::IHyprRenderer::RT_GL && ::Render::GL::g_pHyprOpenGL;
    }
    // Hook the renderer (main pass + damage) and the pre-render listener. False if a required hook is missing.
    bool init() {
        if (!openGL())
            return false;
        g_hkAll = SpaceCube::hookMangled("renderAllClientsForWorkspace",
                              "_ZN6Render13IHyprRenderer28renderAllClientsForWorkspaceERNS_14CRenderContextEN9Hyprutils6Memory14CSharedPointerIN7Monitor8CMonitorEEENS5_IN9Workspace12CHLWorkspaceEEERKNSt6chrono10time_"
                              "pointINSC_3_V212steady_clockENSC_8durationIlSt5ratioILl1ELl1000000000EEEEEENS_10eSceneModeERKNS3_4Math8Vector2DERKf",
                              (void*)hkAll);
        if (!g_hkAll)
            return false;
        if (Dl_info di; dladdr((void*)&noteChange, &di))
            g_ownBase = di.dli_fbase;
        g_hkDBox  = SpaceCube::hookMangled("damageBox", "_ZN6Render13IHyprRenderer9damageBoxERKN9Hyprutils4Math4CBoxEb", (void*)hkDBox);
        g_hkDBoxI = SpaceCube::hookMangled("damageBox", "_ZN6Render13IHyprRenderer9damageBoxERKiS2_S2_S2_", (void*)hkDBoxI);
        g_hkDWin  = SpaceCube::hookMangled("damageWindow", "_ZN6Render13IHyprRenderer12damageWindowEN9Hyprutils6Memory14CSharedPointerIN7Desktop4View7CWindowEEEb", (void*)hkDWin);
        g_hkDSurf = SpaceCube::hookMangled("damageSurface", "_ZN6Render13IHyprRenderer13damageSurfaceEN9Hyprutils6Memory14CSharedPointerI18CWLSurfaceResourceEEddd", (void*)hkDSurf);
        g_hkDMon  = SpaceCube::hookMangled("damageMonitor", "_ZN6Render13IHyprRenderer13damageMonitorEN9Hyprutils6Memory14CSharedPointerIN7Monitor8CMonitorEEE", (void*)hkDMon);
        g_hkRMon  = SpaceCube::hookMangled("renderMonitor", "_ZN6Render13IHyprRenderer13renderMonitorEN9Hyprutils6Memory14CSharedPointerIN7Monitor8CMonitorEEEb", (void*)hkRMon);
        // renderMonitor chains every frame of a moving cube (afterFrame); there is no frame-timer fallback.
        // Without it the cube cannot animate, so the plugin goes inert and says so (main.cpp: notification + hyprctl).
        if (!g_hkRMon) {
            logErr("renderMonitor hook missing: the cube cannot animate (no frame-timer fallback any more)");
            return false;
        }
        // required as well: without it the cube is invisible over a true-fullscreen window (hkSolitary)
        g_hkSolitary = SpaceCube::hookMangled("recheckSolitary", "_ZN7Monitor8CMonitor15recheckSolitaryEv", (void*)hkSolitary);
        if (!g_hkSolitary) {
            logErr("recheckSolitary hook missing: the cube would be invisible over a fullscreen window");
            return false;
        }
        g_hooksOk = g_hkDBox && g_hkDBoxI && g_hkDWin && g_hkDSurf && g_hkDMon;
        if (!g_hooksOk)
            logErr("face_cache: a damage hook is missing, every visible face is drawn every frame");
        g_lPre = Event::bus()->m_events.render.pre.listen([](PHLMONITOR m) { onPre(m); });
        g_lCfgGen = Event::bus()->m_events.config.reloaded.listen([] {
            g_cfgGen++;
            g_callerKind.clear(); // callerOf: a plugin (un)load reloads the config; its code addresses are new
        });
        return true;
    }

    // the writer is still animating although this frame's write repeated the state: fire its frame start at the
    // next frame and make sure there is one (from inside a frame, damage would be consumed by it: an idle, as wakeSoon;
    // also for an invisible cube, whose frames nothing else asks for).
    std::vector<PHLMONITORREF> g_moreMons;
    wl_event_source*           g_moreIdle = nullptr;
    void more(PHLMONITOR M) {
        auto* c = cubeFor(M, false);
        if (!c)
            return;
        c->m_pendingWrite = true;
        g_moreMons.emplace_back(M);
        if (g_moreIdle || !g_pCompositor || !g_pCompositor->m_wlEventLoop)
            return;
        g_moreIdle = wl_event_loop_add_idle(g_pCompositor->m_wlEventLoop, [](void*) {
            g_moreIdle = nullptr; // libwayland frees an idle source after it ran
            g_selfDamage++;
            for (auto const& m : g_moreMons)
                if (auto M = m.lock())
                    g_pHyprRenderer->damageMonitor(M);
            g_moreMons.clear();
            g_selfDamage--;
        }, nullptr);
    }
    // Unhook, drop the pending idle wakes and listeners, free face textures / blur FBs / the ring program. Hyprland then draws as without us.
    void exit() {
        if (g_wakeIdle)
            wl_event_source_remove(g_wakeIdle);
        g_wakeIdle = nullptr;
        if (g_moreIdle)
            wl_event_source_remove(g_moreIdle);
        g_moreIdle = nullptr;
        g_moreMons.clear();
        g_lPre.reset();
        g_lFaces.reset();
        g_facesMon.reset();
        g_lCfgGen.reset();
        g_watch.clear();
        g_woken.clear();
        g_callerKind.clear();
        // Drop only our ring element. Its vtable lives in this .so, so it must not sit in the last
        // frame's pass after we unmap (the next beginRender would clear the whole pass anyway).
        // clear() also destroys every other leftover element, including CSurfacePassElement which
        // holds a PHLWINDOW. That can be the last ref to a window already gone from windowState()
        // (a close animation / just-closed). Hyprland's plugin unload only walks live windows()
        // when removing decorations, so a leftover decoration on that dead window would run its
        // destructor after its plugin is already unmapped: nested SIGSEGV. Other plugins only
        // removeAllOfType their own pass elements for the same reason. The
        // CRectPassElement / CTexPassElement we add are Hyprland types; their vtable stays.
        if (g_pHyprRenderer)
            CTX().m_pass.removeAllOfType("CSpaceCubeRing");
        for (CFunctionHook** h : {&g_hkAll, &g_hkDBox, &g_hkDBoxI, &g_hkDWin, &g_hkDSurf, &g_hkDMon, &g_hkRMon, &g_hkSolitary}) {
            if (*h)
                HyprlandAPI::removeFunctionHook(PHANDLE, *h);
            *h = nullptr;
        }
        if (::Render::GL::g_pHyprOpenGL)
            ::Render::GL::g_pHyprOpenGL->makeEGLCurrent();
        for (auto& [k, f] : g_faces)
            freeBlur(f);
        g_faces.clear();
        for (GLuint* p : {&g_prog, &g_bprog, &g_cprog})
            if (*p)
                glDeleteProgram(std::exchange(*p, 0));
        if (g_vbo)
            glDeleteBuffers(1, &g_vbo);
        if (g_vao)
            glDeleteVertexArrays(1, &g_vao);
        g_vbo = g_vao = 0;
        g_progFailed = false;
    }

    void forgetMonitor(PHLMONITOR m) { // monitor unplugged or unload: drop that monitor's face cache and blur FB
        g_woken.erase(m.get()); // a new monitor at the same address must not count as already woken
        auto it = g_faces.find(m.get());
        if (it == g_faces.end())
            return;
        if (::Render::GL::g_pHyprOpenGL)
            ::Render::GL::g_pHyprOpenGL->makeEGLCurrent();
        freeBlur(it->second);
        g_faces.erase(it);
    }
}
