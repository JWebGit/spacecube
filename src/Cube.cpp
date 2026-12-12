// SpaceCube core: per-monitor state. BSD-3-Clause.
#include "Cube.hpp"
#include "Config.hpp"
#include "Render.hpp"
#include <hyprland/src/render/Renderer.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <algorithm>
#include <cmath>

namespace SpaceCube {
    static std::vector<UP<CCube>> g_cubes;

    std::vector<UP<CCube>>& cubes() { // the live set; Status and unload walk it
        return g_cubes;
    }

    // Look up the cube for monitor m. create=true makes one on first write (Cube.hpp: a monitor nobody turns costs nothing).
    CCube* cubeFor(PHLMONITOR m, bool create) {
        if (!m)
            return nullptr;
        for (auto& c : g_cubes)
            if (c->m_monitor == m)
                return c.get();
        if (!create)
            return nullptr;
        g_cubes.emplace_back(makeUnique<CCube>(m));
        return g_cubes.back().get();
    }

    void removeCube(PHLMONITOR m) {
        // m null: every cube whose monitor is gone. WHY no landing: the monitor (and its frames) are gone with it
        std::erase_if(g_cubes, [&](auto& c) { return !c->m_monitor || c->m_monitor == m; });
    }

    void CCube::set(double pos, double tilt, double zoom, int ring, double nf) {
        const int    oldN  = m_n;
        const double oldNf = m_nf;
        const double oldP = m_pos, oldT = m_tilt, oldZ = m_zoom;
        // WHY non-finite values are dropped: a NaN position would draw nothing and could never compare as rest
        if (std::isfinite(pos))
            m_pos = pos;
        if (std::isfinite(tilt))
        { // ONE tilt limit, the engine's: pitch + tilt within +-tilt_max (89.99). WHY: at +-90 the projection
          // of the faces degenerates. Was a second clamp of tilt alone to +-89: with the 18 degree pitch up stopped at -71
            const auto& O = Opts::get();
            m_tilt        = std::clamp(tilt, -O.motion.tilt_max - O.pitch, O.motion.tilt_max - O.pitch);
        }
        if (std::isfinite(zoom))
            m_zoom = std::clamp(zoom, 0.0, 1.0); // WHY: the zoom curve is defined on 0..1 (Render.cpp drawRing)
        m_n = std::clamp(ring, 2, 64); // WHY 2..64: a ring needs two faces; 64 bounds the per-face caches
        if (std::isfinite(nf))
            m_nf = nf;
        else
            m_nf = m_n; // no usable nf: no morph
        m_nf = std::clamp(m_nf, 2.0, (double)m_n);
        if (m_n > oldN && m_nf < m_n) { // grown while drawn with fewer faces: rebase every face's fade (Cube.hpp)
            std::vector<double> from((size_t)m_n, 0.0);
            for (int i = 0; i < m_n; ++i)
                from[i] = i < oldN ? faceGrowAt(i, oldN, oldNf) : 0.0;
            const double base = std::min(oldNf, (double)oldN);
            m_morphFrom = 0;
            while (m_morphFrom < m_n && from[m_morphFrom] >= 1.0)
                m_morphFrom++;
            m_growBase = base;
            m_growFrom = std::move(from);
        }
        if (m_nf >= m_n - 1e-9 || m_n < oldN) {
            m_morphFrom = 0;
            m_growFrom.clear();
        }
        if (!Draw::inFrameStart)
            m_pendingWrite = true; // an event (switch, key, drag, lock) wrote: the writer ticks at the next frame
        // WHY damage here: the core has no clock; a write is the only thing that changes the picture
        // (Hyprland draws a frame only for damage).
        if (auto M = m_monitor.lock())
            g_pHyprRenderer->damageMonitor(M);
        // WHY count only a write that moved the cube: a moving cube keeps getting frames (afterFrame chains
        // them while m_changes changes); a write that repeats the state (held still, the target reached) needs none:
        // the picture stands, and window changes on the faces wake frames themselves (Render.cpp noteChange).
        if (m_pos != oldP || m_tilt != oldT || m_zoom != oldZ || m_n != oldN || m_nf != oldNf)
            m_changes++;
    }

    // Derived from the state, not a flag: zoomed out, tilted, mid-face, or still morphing in new faces (Cube.hpp).
    bool CCube::visible() const {
        constexpr double EPS = 1e-9;
        return m_zoom > EPS || std::abs(m_tilt) > EPS || std::abs(m_pos - std::round(m_pos)) > EPS || m_nf < m_n - EPS;
    }

    double CCube::faceGrowAt(int i, int n, double nf) const {
        if (m_morphFrom <= 0 || m_morphFrom >= n || nf >= n || i < m_morphFrom || i >= (int)m_growFrom.size())
            return 1.0;
        const double e = std::clamp((nf - m_growBase) / std::max(1e-9, n - m_growBase), 0.0, 1.0);
        return m_growFrom[i] + (1.0 - m_growFrom[i]) * e;
    }

    double CCube::faceGrow(int i) const {
        return faceGrowAt(i, m_n, m_nf);
    }

    double CCube::morphCount() const {
        // as the old cube: nf = from + (n - from) * e; each new face's own widen / fade is faceGrow (the
        // newest face's factor was handed out here too and never read)
        if (m_morphFrom <= 0 || m_morphFrom >= m_n || m_nf >= m_n)
            return m_n;
        return m_nf;
    }
}
