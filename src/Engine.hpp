// SpaceCube motion engine: when and how the cube moves. BSD-3-Clause.
// WHAT: one CEngine per monitor turns events (a real workspace switch, a same-workspace request, a drag, a
// released key / button, a frame) into the drawn state {pos, tilt, zoom, ring, nf}.
// HOW: fixed states, formulas, easings and order of steps, so a timeline is reproduced frame by frame. Rounding
// rules on purpose: `round` is half away from zero, `%` is the floored modulo (also on fractional positions),
// `//` is floor division.
// WHY plain C++ with no Hyprland include: everything it needs from Hyprland comes through IHost, so the unit
// tests run it on a fake clock and a fake desktop.
#pragma once
#include <string>
#include <utility>
#include <vector>

namespace SpaceCube {
    // the ring follows the workspaces up to this fixed ceiling (no `faces` option any more;
    // face_keys do not set it). 64 = the engine / draw cap.
    inline constexpr int kMaxFaces = 64;

    // fixed values, not options (their former defaults)
    struct SMotionOpts { // fixed motion values
        double duration_ms      = 650;   // one step
        double duration_max_ms  = 1200;  // the longest turn (half the ring)
        double drag_px_per_face = 500;   // hand way for one face
        double tilt_max         = 89.99; // degrees, total (pitch + tilt)
        double drag_tilt_rate   = 0.1;   // degrees per px of vertical hand motion
    };

    // what the engine needs from the desktop; Glue.cpp implements it on Hyprland, the tests on a fake
    struct IHost {
        virtual ~IHost()                                                     = default;
        virtual double now()                                                 = 0; // ms, monotonic
        virtual double refreshHz(const std::string& mon)                     = 0;
        virtual int    activeWs(const std::string& mon)                      = 0; // -1: none
        virtual bool   wsOnOtherMonitor(const std::string& mon, int ws)      = 0; // ws exists (not inert) and belongs to another monitor, shown or hidden (comment was "shown elsewhere")
        virtual bool   switchTo(const std::string& mon, int ws)              = 0; // our own real switch; false = Hyprland refused it
        virtual void   finishSlides(const std::string& mon)                  = 0; // Hyprland's slide is replaced by the cube
        virtual void   write(const std::string& mon, double pos, double tilt, double zoom, int ring, double nf) = 0;
        virtual void   opened(const std::string& mon, int from, int to)      = 0; // input gate on, pointer hidden
        virtual void   closed(const std::string& mon, int ws)                = 0; // gate off, blur cache, refocus, pointer back
        virtual int    ringSize(const std::string& mon, int a, int b)        = 0; // ring rule
        virtual bool   buttonsDown(const std::string& mon)                   = 0; // a held DRAG button (option drag_buttons, default left); no other button holds
        virtual std::vector<std::pair<int, int>> heldFaceKeys(const std::string& /*mon*/) { return {}; } // face keys down {key, face}
        virtual bool   locked()                                              = 0;
        virtual double pitch()                                               = 0; // look option, for the tilt range
        virtual void   more(const std::string& mon)                          = 0; // the motion's clock runs on: tick again
    };

    class CEngine {
      public:
        enum eMode { IDLE, ANIM, DRAG, REST };
        enum eKind { TURN, SETTLE, LANDSEG };

        CEngine(std::string mon, IHost& host, const SMotionOpts& opts);

        // entries (same_switch, begin_drag, drag_to, end_drag, land, key_released, button_released,
        // frame; M.real_switch is workspaceActive's onRealSwitch)
        void sameSwitch(int ws); // a switch request to the workspace already shown
        void beginDrag(); // the carry window is Input state; the engine just turns the same cube
        void dragTo(double dx, double dy);
        void endDrag();
        void land(); // at once to rest (lock, reload, monitor gone, a switch the cube does not turn for)
        void keyReleased(int key);
        void buttonReleased();
        void releaseHolds(); // Alt+Tab: all holds dropped (a drag ends), the cube lands unless switched again
        void noteHold(int key, int ws); // a key that just navigated (plain number or bind) holds and steers
        void retakeHeld();              // a still-held face key takes steering at once (mouse/wheel stopped)
        // the next switch to `to` is a relative step of `dir` faces from the cube's current target (switchTarget)
        int  relPlan(int dir); // the face (1-based) a relative step goes to while open (never refused; -1 closed)
        void relStep(int dir, int to) { m_relDir = dir, m_relTo = to; }
        void clearRelStep() { m_relDir = 0, m_relTo = -1, m_relPlanned = false; }
        void frame();
        void workspaceActive(int ws, bool own);
        void syncKnown();

        bool               active() const { return m_mode != IDLE; }
        eMode              mode() const { return m_mode; }
        int                ring() const { return m_n; }
        double             pos() const { return m_pos; }
        bool               heldButton() const { return m_heldButton; }
        bool               holdsKey(int k) const { return held(k); } // a held key belongs to one cube (Glue::heldByOther)
        const std::string& monitor() const { return m_mon; }
#ifdef SPACECUBE_TESTING // only the unit tests and test builds use it, not the shipped plugin
        std::string        state() const;
#endif
        int                m_relDir = 0, m_relTo = -1; // pending relative step (relStep)
        double             m_relPos = 0;               // the unwrapped target relPlan chose
        bool               m_relPlanned = false;

      private:
        std::string        m_mon;
        IHost&             H;
        const SMotionOpts& O;

        eMode  m_mode = IDLE;
        int    m_n    = 4;
        double m_morphFrom = 0, m_morphMs = 0, m_morphT0 = 0, m_morphV0 = 0;
        double m_pos = 0, m_zoom = 0, m_tilt = 0;
        int    m_knownWs = -1, m_frontWs = -1;
        eKind  m_aKind = TURN;
        double m_aFrom = 0, m_aTo = 0, m_aDur = 1, m_aT0 = 0, m_aZoomFrom = 0, m_aTiltFrom = 0;
        bool   m_aEaseOut = false, m_aInOut = false;
        double m_lsFrom = 0, m_lsT0 = 0, m_lsDur = 1; // a landing from a held turn keeps the turn's own clock
        bool   m_lsTurn = false, m_lsEaseOut = false;
        std::vector<int>                 m_heldKeys; // a set (few entries)
        std::vector<std::pair<int, int>> m_keyFaces; // {key, ws}, newest last: the newest held key steers
        bool   m_heldButton = false;
        double m_dragBase = 0, m_dragDx = 0, m_dragDy = 0, m_dragZoom0 = 0, m_dragT0 = 0;
        double m_pitch = 18;
        bool   m_jActive = false;
        double m_jFrom = 0, m_jTo = 0, m_jT0 = 0, m_jDur = 1, m_jDx0 = 0;
        bool   m_jEaseOut = false; // a jump retargeted the way it already moves runs on (startTurn's rule)
        int    m_pace = 0; // 0 none, 1 armed, 2 first beat seen (paceBeat)
        double m_paceMs = 0, m_paceT = 0;

        // Internals of the motion engine (Input and Glue call only the public API above).
        // only a held face key, the held drag (left) button, or the wheel while it
        // is turning keeps the cube open; not Super, Alt, Tab or other buttons. Here: a held face key or the button (the
        // wheel's turn is the running animation itself)
        bool   hasHolds() const { return !m_heldKeys.empty() || m_heldButton; }
        bool   held(int key) const;              // key is in m_heldKeys
        void   eraseHeld(int key);               // drop that key from m_heldKeys (keyReleased drops it from m_keyFaces)
        int    frontIndex() const;               // nearest face index to m_pos
        double turnDuration(double steps) const; // ms for a turn of this many faces (duration_ms .. duration_max_ms)
        double pxPerFace() const { return O.drag_px_per_face > 0 ? O.drag_px_per_face : 500; }
        bool   inRing(int ws) const { return ws >= 1 && ws <= kMaxFaces; }
        std::pair<double, double> morphState(double t) const; // {drawn nf, grow} at time t while the ring grows
        void   write();                          // push {pos,tilt,zoom,ring,nf} to the core through IHost
        int    tieDir() const;                   // a running turn's direction, 0 at rest
        double nearestPos(int idx, double from) const; // shortest path on the ring, honouring the tie
        double switchTarget(int ws);                   // relative step target, else nearestPos
        void   computeRing(int a, int b);        // ring size for this monitor; may start a grow morph
        bool   setFront(int ws, bool doSwitch);  // remember the front workspace; optionally ask the host to switch (false: refused, front unchanged)
        double movingDir() const;                // sign of the in-flight animation, or 0
        void   evalAnim(double t);               // sample the current animation at normalised time t
        void   evalNow();                        // evalAnim at the current clock (not the last frame)
        void   startTurn(double toPos, bool fresh); // zoom-out + turn to toPos (fresh = from rest)
        void   paceBeat();                       // keep turn timing aligned with the monitor refresh
        void   startSettle(double toPos, bool inOut, double minDur); // settle onto a face after a drag / jump
        void   startLandSeg();                   // start the land zoom-in from wherever we are
        void   keyHolds(int key, int ws);        // record a held navigating key as a steer source
        void   captureKeyHolds();                // after an open or switch, record every still-down face key at its own face
        void   captureButton();                  // if a pointer button is down, it also holds the cube
        void   onRealSwitch(int from, int to, bool same); // a real workspace change: open / retarget / jump
        void   tick();                           // one engine beat (a frame, or a drag sample)
        void   startJump(int ws, bool doSwitch); // animate to ws as a jump (used mid-hold)
        bool   glideHeld(int ws);                // retarget an in-flight turn toward a still-held number (false: not possible / refused)
        void   holdsChanged();                   // last hold gone -> land; a held number remains -> keep / glide
        void   arrive();                         // the current animation finished
    };

    // the engine's rounding / modulo rules (exposed for the tests)
    double luaRound(double x); // half away from zero (std::round)
    double luaMod(double a, double b); // floored modulo: a - floor(a / b) * b
}
