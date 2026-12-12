// SpaceCube drawn state: one object per monitor. BSD-3-Clause.
// The renderer only draws what it is told: {pos, tilt, zoom, ring, nf} (CCube::set), written by the
// motion engine (Engine.cpp through Glue.cpp).
// WHY no modes / animation / holds here: when and how the cube moves is the engine's decision.
// This state has no clock: it is drawn as of the last write.
#pragma once
#include "Common.hpp"
#include <hyprland/src/desktop/DesktopTypes.hpp>
#include <vector>

namespace SpaceCube {
    class CCube {
      public:
        explicit CCube(PHLMONITOR m) : m_monitor(m) {}

        PHLMONITORREF m_monitor;
        double        m_pos  = 0; // continuous front-face index (0 = workspace 1)
        double        m_tilt = 0; // degrees added to `pitch`
        double        m_zoom = 0; // 0 = full screen, 1 = zoomed out to `zoom`
        int           m_n    = 4; // ring: faces 1..m_n
        // Face k shows workspace m_base + k (this monitor's Omarchy block * 10; 0 on one monitor).
        // Taken once per open (Glue opened()), so drawing never reads the block file itself.
        int           m_base = 0;
        // faces after the block (m_limit) show the guests, in id order; taken with m_base
        int               m_limit = 64;
        std::vector<long> m_guests;
        bool              m_guestsFrozen = false; // set while the cube is open, Glue::guests answers m_guests
        long wsOf(int face) const { // face 1.. -> workspace id
            // a face past the block AND past the guest list is no workspace (0):
            // before it fell back to m_base + face, i.e. a workspace of the next monitor's block.
            if (face > m_limit)
                return face - m_limit <= (int)m_guests.size() ? m_guests[face - m_limit - 1] : 0;
            return m_base + face;
        }
        int faceOf(long id) const { // workspace id -> face 1.., 0 = none
            if (id > m_base && id <= m_base + m_limit)
                return (int)(id - m_base);
            for (size_t i = 0; i < m_guests.size(); ++i)
                if (m_guests[i] == id)
                    return m_limit + 1 + (int)i;
            return 0;
        }
        double        m_nf   = 4; // drawn face count (< m_n while a grown ring morphs in)
        // the face count the ring grew from (0 = none): set by a write that raises the ring while the drawn
        // count is below it. WHY kept by the core and not passed in: the API stays {pos, tilt, zoom, ring, nf}
        // and a writer animating nf alone gets the old cube's widen / fade of the new faces.
        int m_morphFrom = 0;
        // WHY each new face keeps its own fade: a ring that grows again while it still morphs
        // (Super+5 then Super+6) had all new faces share one grow (nf - from) / (n - from) from a floored from: the
        // half-grown face fell back (fade and width jumped) and nf had to jump to match. Now the regrow rebases at
        // the drawn count: m_growBase = nf at that write, m_growFrom[i] = face i's fade then (1 = old face), and a
        // face fades on from there to 1 as nf goes from m_growBase to the ring. A grow from rest has from = base,
        // every new face at 0: exactly the old shared grow. Still only nf in the API, no clock.
        double              m_growBase = 0;
        std::vector<double> m_growFrom;
        // writes that changed the state, and what afterFrame saw of them (Render.cpp wantsFrame)
        uint64_t m_changes = 0, m_changesSeen = 0;
        int      m_stillTicks = 0;
        // frame-start gate (Render.cpp onPre): a write from outside a frame start waits for its frame; the
        // changes counter as of the last frame start and the frames since the state last changed
        bool     m_pendingWrite = false;
        uint64_t m_changesAtFrame = 0;
        int      m_stillFrames    = 0;

        // writes all five fields (the engine always writes all of them); damages the monitor so the next frame shows it
        void set(double pos, double tilt, double zoom, int ring, double nf);
        // WHY "visible" is derived from the state and not a flag: a writer that puts the state back to rest
        // closes the cube, nothing else can (no hidden mode to get stuck in).
        bool   visible() const;
        double morphCount() const;                       // drawn face count
        double faceGrow(int i) const;                    // face i's widen / fade factor (1 = not growing)
        double faceGrowAt(int i, int n, double nf) const; // the same for a ring of n drawn with nf faces
    };

    // WHY created on first write and not per monitor at start: a monitor nobody turns costs nothing and an
    // unwritten monitor is at rest by definition.
    CCube*                  cubeFor(PHLMONITOR m, bool create = false);
    std::vector<UP<CCube>>& cubes();
    void                    removeCube(PHLMONITOR m); // monitor removed (or unload): frees it
}
