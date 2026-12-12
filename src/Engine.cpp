// SpaceCube motion engine. BSD-3-Clause. See Engine.hpp for what and why.
#include "Engine.hpp"
#include <algorithm>
#include <cmath>
#include <format>

namespace SpaceCube {
    double luaRound(double x) { // + 0.0: floor gives an integer value, so -0.4 rounds to 0, not -0.0
        return (x >= 0 ? std::floor(x + 0.5) : -std::floor(-x + 0.5)) + 0.0;
    }
    double luaMod(double a, double b) {
        return a - std::floor(a / b) * b;
    }

    namespace {
        // WHY not std::clamp: the bounds are written as clamp(t, 0, 1); std::clamp needs one type
        double clamp(double x, double a, double b) {
            return x < a ? a : (x > b ? b : x);
        }
        // easings: in-out, ease-out cubic, ease-out quad
        double easeIO(double t) {
            t = clamp(t, 0, 1);
            return t < 0.5 ? 4 * t * t * t : 1 - std::pow(-2 * t + 2, 3) / 2;
        }
        double easeOut(double t) {
            t = clamp(t, 0, 1);
            return 1 - std::pow(1 - t, 3);
        }
        double easeOutQuad(double t) {
            t = clamp(t, 0, 1);
            return 1 - (1 - t) * (1 - t);
        }
    }

    CEngine::CEngine(std::string mon, IHost& host, const SMotionOpts& opts) : m_mon(std::move(mon)), H(host), O(opts) {
        // M.cube: every monitor has its engine from the start, so the first switch knows where it came from
        const int ws = H.activeWs(m_mon);
        m_knownWs = m_frontWs = ws;
    }

    bool CEngine::held(int key) const {
        return std::find(m_heldKeys.begin(), m_heldKeys.end(), key) != m_heldKeys.end();
    }
    void CEngine::eraseHeld(int key) {
        std::erase(m_heldKeys, key);
    }
    int CEngine::frontIndex() const {
        return (int)luaMod(luaRound(m_pos), m_n);
    }

    double CEngine::turnDuration(double steps) const {
        const double base = O.duration_ms;
        if (steps <= 1)
            return base * std::max(0.4, 0.5 + 0.5 * steps);
        const double longest = std::max(2, m_n / 2); // c.n // 2 on a positive integer
        const double maxDur  = std::max(O.duration_max_ms, O.duration_ms);
        const double t = std::min(1.0, (steps - 1) / (longest - 1));
        return base + (maxDur - base) * std::pow(t, 0.75);
    }

    // WHY a regrow carries the drawn count and its speed: a second grow while the first
    // runs starts where nf is, at the speed nf has (cubic Hermite to the new ring, ending at rest); a grow from
    // rest is easeIO. nf and its speed stay continuous.
    std::pair<double, double> CEngine::morphState(double t) const {
        if (m_morphFrom <= 0 || m_morphFrom >= m_n || m_morphMs <= 0)
            return {m_n, 0};
        double s = (t - m_morphT0) / m_morphMs;
        if (s >= 1)
            return {m_n, 0};
        s              = std::max(0.0, s);
        const double d = m_n - m_morphFrom, T = m_morphMs, v = m_morphV0;
        if (v == 0) {
            const double dv = s < 0.5 ? 12 * s * s : 3 * std::pow(2 - 2 * s, 2) / 2;
            return {m_morphFrom + d * easeIO(s), d * dv / T};
        }
        const double s2 = s * s, s3 = s2 * s;
        const double nf = m_morphFrom + d * (3 * s2 - 2 * s3) + T * v * (s3 - 2 * s2 + s);
        return {nf, (d * (6 * s - 6 * s2) + T * v * (3 * s2 - 4 * s + 1)) / T};
    }

    void CEngine::write() {
        H.write(m_mon, m_pos, m_tilt, m_zoom, m_n, morphState(H.now()).first);
    }

    int CEngine::tieDir() const {
        // only a turn that is RUNNING has a direction to keep (a keyboard / wheel turn, or a
        // jump inside a drag); the 1 s after a stop (tie_window_ms) is gone. 0 = at rest: nearestPos turns forward.
        // a turn whose time is up counts as stopped even before its last frame came (a late frame):
        // the next tie then goes forward, as at rest
        // the same for a jump inside a drag (its own clock m_jT0/m_jDur) and for a
        // landing that carries a turn on (the rotation runs on the turn's clock m_lsT0/m_lsDur, evalAnim, not the landing's)
        const bool   lsTurn = m_aKind == LANDSEG && m_lsTurn;
        const double t0 = lsTurn ? m_lsT0 : m_aT0, dur = lsTurn ? m_lsDur : m_aDur;
        if (m_mode == ANIM && std::abs(m_aTo - m_aFrom) > 1e-9 && (H.now() - t0) < dur)
            return m_aTo > m_aFrom ? 1 : -1;
        if (m_mode == DRAG && m_jActive && std::abs(m_jTo - m_jFrom) > 1e-9 && (H.now() - m_jT0) < m_jDur)
            return m_jTo > m_jFrom ? 1 : -1;
        return 0;
    }
    // WHY the tie rule: a face exactly half the ring away has two equally short ways; the cube
    // carries on the way a running turn moves, else it turns FORWARD (the next face in ring order, wrapping;
    // never by workspace number, face_keys may be any keys).
    double CEngine::nearestPos(int idx, double from) const {
        const double n  = m_n;
        const double x  = (from - idx) / n;
        const double lo = idx + std::floor(x) * n;
        const double hi = lo + n;
        if (std::abs((hi - from) - (from - lo)) < 1e-3)
            return tieDir() < 0 ? lo : hi; // hi = forward (from < hi)
        return idx + luaRound(x) * n;
    }
    // A relative step (a wheel notch) is one face
    // in its direction from where the cube is heading (the running turn's / jump's target, else the face it rests on),
    // unwrapped (the real workspace is luaMod(target)). Absolute targets (numbers, Alt+Tab, binds, hyprctl) keep
    // nearestPos + tie.
    // Wheel rules: the cube stops at the target the first time it comes round (no extra passes), the opposite scroll
    // direction interrupts it, and one notch always moves one face (no round limit):
    //  - every notch counts: the workspace always changes one face in the wheel's direction, no notch is refused
    //    (half-ring refusal is gone).
    //  - no extra rounds: the target is the FIRST time that face comes in the wheel's direction from where the cube is
    //    NOW (at most one round ahead). While the wheel keeps going the target keeps moving on, so continuous
    //    scrolling runs lap after lap; once it stops, the cube stops at the target the first time it gets there.
    //    No timer: decided per notch.
    //  - the opposite direction interrupts: a step against the running turn goes one face back from where the cube
    //    is NOW (the face it just passed), not from the far target.
    int CEngine::relPlan(int dir) {
        m_relPlanned = false;
        if (!active() || m_n <= 0 || dir == 0)
            return -1; // closed: the ring rule (Glue::relativeStep)
        if (m_mode == DRAG)
            tick();
        else
            evalNow();
        const bool   turning = m_mode == ANIM;
        const double run     = turning ? m_aTo : (m_mode == DRAG && m_jActive ? m_jTo : luaRound(m_pos));
        double       p;
        if ((run - m_pos) * dir < -1e-6) // against the running motion
            p = (dir < 0 ? std::ceil(m_pos - 1e-6) : std::floor(m_pos + 1e-6)) + dir;
        else
            p = luaRound(run) + dir;
        // first arrival: never more than one round ahead of where the cube is now, always ahead in the step direction
        while ((p - m_pos) * dir > m_n + 1e-6)
            p -= dir * m_n;
        m_relPos = p, m_relPlanned = true;
        return (int)luaMod(p, m_n) + 1;
    }
    double CEngine::switchTarget(int ws) {
        const int  dir = m_relDir, to = m_relTo;
        const bool planned = m_relPlanned;
        m_relDir = 0, m_relTo = -1, m_relPlanned = false;
        if (dir != 0 && to == ws && m_n > 0) {
            double p = planned ? m_relPos : luaRound(m_mode == ANIM ? m_aTo : (m_mode == DRAG && m_jActive ? m_jTo : luaRound(m_pos))) + dir;
            // if relativeStep skipped face(s) owned by another screen, advance p strictly in `dir` to
            // match ws (first arrival within one round) instead of falling back to nearestPos (which breaks ties forward).
            // First arrival = less than one full round ahead of where the cube is (no extra rounds). WHY not
            // "up to one round" as relPlan: when the step's start face and the cube's position disagree (the cube opened
            // from a face of the ring it had before it shrank), a whole extra round came out of it.
            if ((int)luaMod(p, m_n) != ws - 1) {
                const int want = ws - 1;
                const int cur  = (int)luaMod(p, m_n);
                const int step = (int)luaMod(dir > 0 ? (want - cur) : (cur - want), m_n);
                p += dir * step;
                while ((p - m_pos) * dir > m_n - 1e-6)
                    p -= dir * m_n;
            }
            if ((int)luaMod(p, m_n) == ws - 1) {
                return p;
            }
        }
        return nearestPos(ws - 1, m_pos);
    }

    // as the old cube's computeRing. WHY here and not in the ring rule: never shrinking under a running turn and
    // the grow morph are motion, not ring policy.
    void CEngine::computeRing(int a, int b) {
        int n = H.ringSize(m_mon, a, b);
        if (active())
            n = std::max(n, m_n);
        n = std::max(2, n);
        if (active() && n > m_n) {
            const double t       = H.now();
            const auto [from, v] = morphState(t);
            // unused code removed; no ring_grow_ms option: always the former
            // default, max(250, 0.6 * duration); the "0 = jump" and "> 0 ms" branches were unreachable in the shipped cube
            m_morphMs            = std::max(250.0, 0.6 * O.duration_ms);
            m_morphFrom          = std::min(from, (double)m_n);
            m_morphV0            = std::max(0.0, std::min(v, 3 * (n - m_morphFrom) / m_morphMs));
            m_morphT0            = t;
        } else if (!active())
            m_morphFrom = 0;
        m_n = n;
    }

    // the front is the workspace Hyprland really shows. A switch the cube refuses (Input::switchTo: the
    // workspace is shown on another monitor, or is not one of this monitor's faces) leaves the front where it is, so the
    // cube never shows a face the desktop did not go to.
    bool CEngine::setFront(int ws, bool doSwitch) {
        if (doSwitch && !H.switchTo(m_mon, ws))
            return false;
        m_frontWs = ws;
        return true;
    }
    double CEngine::movingDir() const {
        return (m_mode == ANIM || m_mode == REST) ? m_aTo - m_aFrom : 0;
    }

    void CEngine::evalAnim(double t) {
        const double tc = clamp(t, 0, 1), eo = easeOut(tc);
        if (m_aKind == TURN) {
            m_pos = m_aFrom + (m_aTo - m_aFrom) * (m_aEaseOut ? easeOutQuad(tc) : easeIO(tc));
            if (hasHolds() && tc >= 0.5)
                m_zoom = 1;
            else if (tc < 0.5)
                m_zoom = m_aZoomFrom + (1 - m_aZoomFrom) * std::sin(M_PI * tc);
            else
                m_zoom = std::sin(M_PI * tc);
            m_tilt = m_aTiltFrom * (1 - eo);
        } else if (m_aKind == SETTLE) {
            m_pos  = m_aFrom + (m_aTo - m_aFrom) * (m_aInOut ? easeIO(tc) : eo);
            m_zoom = m_aZoomFrom * (1 - eo);
            m_tilt = m_aTiltFrom * (1 - eo);
        } else {
            m_pos = m_aFrom + (m_aTo - m_aFrom) * eo;
            if (m_lsTurn) { // the rotation goes on on the turn's curve and clock; only the zoom-out is new
                const double tt = clamp((m_aT0 + tc * m_aDur - m_lsT0) / m_lsDur, 0, 1);
                m_pos           = m_lsFrom + (m_aTo - m_lsFrom) * (m_lsEaseOut ? easeOutQuad(tt) : easeIO(tt));
            }
            m_zoom = m_aZoomFrom * (1 - easeIO(tc));
            m_tilt = m_aTiltFrom * (1 - eo);
        }
        if (tc >= 1)
            m_pos = m_aTo, m_tilt = 0;
    }
    void CEngine::evalNow() { // where the motion is right now, not at the last frame
        if (m_mode == ANIM) // past the end too (evalAnim clamps): a frame late past the turn's end
            evalAnim((H.now() - m_aT0) / m_aDur); // left the last drawn position, and a new input started from there
    }

    void CEngine::startTurn(double toPos, bool fresh) {
        const double z   = fresh ? 0 : clamp(m_zoom, 0, 1);
        const double mov = fresh ? 0 : movingDir();
        m_aKind          = TURN;
        m_aEaseOut       = (toPos - m_pos) * mov > 0;
        m_aZoomFrom = z, m_aTiltFrom = m_tilt, m_aFrom = m_pos, m_aTo = toPos;
        m_aDur    = std::max(1.0, turnDuration(std::abs(toPos - m_pos)));
        m_aT0     = H.now();
        m_jActive = false;
        m_mode    = ANIM;
        // WHY the first two beats of a turn from rest are paced: the first frame after the
        // switch is drawn at once, anywhere inside a refresh, and may go out a refresh late; the second beat moves
        // the turn's clock so it is one refresh after the first.
        m_pace = 0;
        if (fresh) {
            m_pace   = 1;
            m_paceMs = 1000 / std::max(1.0, H.refreshHz(m_mon));
            m_paceT  = 0;
        }
        write(); // damages the monitor: the next frame's beat evaluates the turn
    }
    void CEngine::paceBeat() { // beat 1 notes its time, beat 2 moves the clock (by at most -1 / +2 refreshes)
        if (!m_pace || m_mode != ANIM || m_aKind != TURN) {
            m_pace = 0;
            return;
        }
        const double t = H.now();
        if (m_pace == 1) {
            m_pace = 2, m_paceT = t;
            return;
        }
        m_pace = 0;
        m_aT0 += clamp((t - m_paceT) - m_paceMs, -m_paceMs, 2 * m_paceMs);
    }
    void CEngine::startSettle(double toPos, bool inOut, double minDur) {
        m_aKind = SETTLE, m_aInOut = inOut;
        m_aZoomFrom = clamp(m_zoom, 0, 1), m_aTiltFrom = m_tilt, m_aFrom = m_pos, m_aTo = toPos;
        // No artificial wait after a mouse release: the snap takes as long as a turn of that distance
        // (turnDuration: 0.5-0.75 x duration_ms for the up to half a face a snap can be), not a full duration_ms; the zoom-out runs on the
        // same clock (simultaneous, as before). A running jump's remaining time is still never cut short.
        m_aDur    = std::max({1.0, turnDuration(std::abs(toPos - m_pos)), minDur});
        m_aT0     = H.now();
        m_jActive = false;
        m_mode    = ANIM;
        write();
    }
    void CEngine::startLandSeg() {
        const double t    = m_mode == REST ? 1 : clamp((H.now() - m_aT0) / m_aDur, 0, 1);
        const double rest = std::max(0.0, (1 - t) * m_aDur);
        m_lsTurn = m_mode == ANIM && m_aKind == TURN;
        m_lsFrom = m_aFrom, m_lsT0 = m_aT0, m_lsDur = m_aDur, m_lsEaseOut = m_aEaseOut;
        m_aKind           = LANDSEG;
        m_aZoomFrom = clamp(m_zoom, 0, 1), m_aTiltFrom = m_tilt, m_aFrom = m_pos;
        // the landing takes 250 ms.
        // A code default, not an option; never longer than one turn (duration_ms), never cutting a running turn short.
        constexpr double kLandMs = 250;
        m_aDur = std::max(1.0, std::max(std::min(kLandMs, (double)O.duration_ms), rest));
        m_aT0  = H.now();
        m_mode = ANIM;
        write();
    }

    // WHY no "land generation" counter: the lock / reload listener calls land() directly.
    void CEngine::land() {
        if (!active())
            return;
        m_mode = IDLE;
        m_zoom = m_tilt = 0;
        m_pos           = luaRound(m_pos);
        m_heldKeys.clear(), m_keyFaces.clear();
        m_heldButton = false;
        if (const int ws = H.activeWs(m_mon); ws != -1)
            m_frontWs = ws;
        H.write(m_mon, m_pos, 0, 0, m_n, m_n);
        H.closed(m_mon, m_frontWs); // input gate off, blur cache rebuilt, held-back focus caught up, pointer back
    }

    // a held key's face (from heldFaceKeys = its own face, or noteHold); held on every key down
    void CEngine::keyHolds(int key, int ws) {
        std::erase_if(m_keyFaces, [&](auto& kf) { return kf.first == key; });
        m_keyFaces.emplace_back(key, ws);
        if (!held(key))
            m_heldKeys.push_back(key);
    }
    void CEngine::captureKeyHolds() {
        // never rewrite a face already recorded for this key. Glue::wheel / an
        // external switch would otherwise retarget a still-held number to the wheel dest.
        auto known = [&](int k) { return std::any_of(m_keyFaces.begin(), m_keyFaces.end(), [&](auto& kf) { return kf.first == k; }); };
        // A held number always keeps the cube open and navigates, no matter when it was pressed: every other face key
        // still down holds too, at its OWN face, as the oldest hold (the newest steers); when the newer holds go up the
        // cube glides to it, its release lands. WHY: a number pressed before the cube
        // opened was ignored and the cube landed under the held key.
        // When the cube is open, cube navigation takes over: a number still held when Alt+Tab's pick or a dock click switches
        // takes the cube back to its own face (Input kbBackRetake / workspaceShown); the pick does not win over it.
        // press order: heldFaceKeys comes oldest press first and keeps that order below the faces already known, so the newest
        // held key is nearest the back (steers next). Nothing is remembered per key: this is the ONLY source of new key
        // holds; the key that fired the switch is no longer filed at the switch's target. WHY: a held
        // number always counts for its own face.
        std::vector<std::pair<int, int>> older;
        for (auto [k, f] : H.heldFaceKeys(m_mon))
            if (!known(k)) {
                older.emplace_back(k, f);
                if (!held(k))
                    m_heldKeys.push_back(k);
            }
        m_keyFaces.insert(m_keyFaces.begin(), older.begin(), older.end());
    }
    void CEngine::captureButton() {
        if (H.buttonsDown(m_mon))
            m_heldButton = true;
    }
    void CEngine::noteHold(int key, int ws) {
        if (key)
            keyHolds(key, ws);
    }
    void CEngine::retakeHeld() { // held face key takes over immediately, no grace
        if (m_keyFaces.empty())
            return;
        const int ws = m_keyFaces.back().second;
        if (m_mode == DRAG) {
            // live: switch for real (doSwitch); with false the cube turned but the workspace
            // stayed on the wheel target while a button (native carry) was held
            startJump(ws, true);
            return;
        }
        if (m_mode == ANIM || m_mode == REST)
            glideHeld(ws);
    }

    void CEngine::onRealSwitch(int from, int to, bool same) {
        // No fullscreen exclusion (a design decision).
        const bool ok = !H.locked() && inRing(from) && inRing(to) && (from != to || same);
        if (!ok) {
            if (same)
                return;
            if (active())
                land();
            m_frontWs = to;
            return;
        }
        if (m_mode == DRAG) {
            captureKeyHolds();
            if (to != m_frontWs || !m_jActive)
                startJump(to, false);
            return;
        }
        const bool fresh = m_mode == IDLE;
        evalNow();
        if (fresh) {
            m_frontWs = from;
            m_pos     = from - 1;
            m_aFrom = m_aTo = m_pos;
            m_zoom = m_tilt = 0;
            m_heldKeys.clear(), m_keyFaces.clear();
            m_heldButton = false;
            computeRing(from, to);
            H.finishSlides(m_mon);
            H.opened(m_mon, from, to);
        } else {
            computeRing(m_frontWs, to);
            if (m_mode == REST)
                H.finishSlides(m_mon);
        }
        captureKeyHolds();
        captureButton();
        setFront(to, false);
        const double target = switchTarget(to);
        startTurn(target, fresh);
    }
    void CEngine::sameSwitch(int ws) {
        if (H.locked() || !inRing(ws))
            return;
        // A drag owns the cube already: a jump. (the half-ring backlog retarget is gone with the backlog.)
        if (m_mode == DRAG) {
            captureKeyHolds();
            if (ws != m_frontWs || !m_jActive)
                startJump(ws, false);
            return;
        }
        if (m_frontWs == ws && (m_mode == REST || (m_mode == ANIM && m_aKind == TURN))) {
            captureKeyHolds();
            captureButton();
            return;
        }
        onRealSwitch(m_mode == IDLE ? ws : m_frontWs, ws, true);
    }

    void CEngine::tick() {
        if (!active())
            return;
        if (H.locked())
            return land();
        if (m_mode == ANIM) {
            const double t = (H.now() - m_aT0) / m_aDur;
            evalAnim(t);
            // had a "duration + 250 ms" stall margin here; it was implied by t >= 1 (elapsed > dur + 250
            // means t > 1), so it never decided anything: a turn ends on the first tick at or after its duration
            if (t >= 1)
                arrive();
        } else if (m_mode == DRAG) {
            const double v = clamp((H.now() - m_dragT0) / std::max(1.0, O.duration_ms), 0, 1);
            m_zoom         = m_dragZoom0 + (1 - m_dragZoom0) * easeOut(v);
            if (m_jActive) {
                const double t   = (H.now() - m_jT0) / m_jDur;
                const double off = -(m_dragDx - m_jDx0) / pxPerFace();
                if (t >= 1) {
                    m_jActive  = false;
                    m_pos      = m_jTo + off;
                    m_dragBase = m_pos + m_dragDx / pxPerFace();
                } else
                    m_pos = m_jFrom + (m_jTo - m_jFrom) * (m_jEaseOut ? easeOutQuad(t) : easeIO(t)) + off;
            }
        }
    }

    // With the left button held still, the wheel takes over until the mouse moves: a jump inside a drag
    // (wheel notch, number, retake) moves exactly like the same turn outside a drag (startTurn): it starts where the
    // running jump is NOW (tick: not the last frame's position) and, retargeted the way it already moves, runs on
    // (ease-out) instead of starting again from standstill (ease-in-out per notch = the slow stop-and-go spin).
    void CEngine::startJump(int ws, bool doSwitch) {
        if (m_mode != DRAG)
            return;
        tick();
        const int from = m_frontWs;
        if (!setFront(ws, doSwitch)) // refused: no jump to a face the desktop does not show
            return;
        const double mov = m_jActive ? m_jTo - m_jFrom : 0;
        computeRing(from, ws);
        const double p = switchTarget(ws);
        m_jEaseOut     = (p - m_pos) * mov > 0;
        m_jFrom = m_pos, m_jTo = p;
        m_jT0     = H.now();
        m_jDur    = std::max(1.0, turnDuration(std::abs(p - m_pos)));
        m_jDx0    = m_dragDx;
        m_jActive = true;
        write();
    }

    bool CEngine::glideHeld(int ws) {
        if (!inRing(ws))
            return false;
        // switch first; refused (shown on another monitor): no glide to a face the desktop does not show
        const int from = m_frontWs;
        if (!setFront(ws, true))
            return false;
        if (m_mode == REST)
            H.finishSlides(m_mon);
        else
            evalNow();
        // a mouse button that is still held keeps holding the cube (was cleared here: releasing the newest
        // number with a button held landed the cube under the held button)
        m_jActive = false;
        computeRing(from, ws);
        startTurn(nearestPos(ws - 1, m_pos), false);
        return true;
    }
    void CEngine::holdsChanged() {
        if (hasHolds())
            return;
        if (m_mode == REST)
            startLandSeg();
        else if (m_mode == ANIM && m_aKind == TURN && (H.now() - m_aT0) / m_aDur >= 0.5)
            startLandSeg();
    }
    void CEngine::keyReleased(int key) {
        const bool steering = !m_keyFaces.empty() && m_keyFaces.back().first == key;
        std::erase_if(m_keyFaces, [&](auto& kf) { return kf.first == key; });
        const bool wasHeld = held(key);
        eraseHeld(key);
        if (steering && !m_keyFaces.empty() && (m_mode == ANIM || m_mode == REST) && glideHeld(m_keyFaces.back().second))
            return;
        // "the last pressed steers"; with a button held (a drag) the release of the newest
        // number goes back to the next newest held one, as it does without the button
        if (steering && !m_keyFaces.empty() && m_mode == DRAG)
            startJump(m_keyFaces.back().second, true);
        if (wasHeld)
            holdsChanged();
    }

    void CEngine::arrive() {
        const double shift = m_aTo - luaMod(m_aTo, m_n);
        m_pos              = m_aTo - shift;
        m_aFrom -= shift, m_aTo -= shift;
        m_tilt = 0;
        if (hasHolds()) { // a held number or button — stay open after any settle/turn
            m_mode = REST, m_zoom = 1;
            return;
        }
        m_zoom = 0;
        land();
    }

    void CEngine::beginDrag() { // no unused carry flag (uniform cube)
        if (m_mode == IDLE) {
            const int a   = H.activeWs(m_mon);
            const int cur = a == -1 ? 1 : a;
            m_frontWs     = cur;
            m_pos         = cur - 1;
            m_zoom = m_tilt = 0;
            m_heldKeys.clear(), m_keyFaces.clear();
            computeRing(cur, cur);
            H.finishSlides(m_mon);
            H.opened(m_mon, cur, cur);
            // A face key already held when a drag opens the cube must hold and steer after the left button goes up
            // (matching onRealSwitch).
            captureKeyHolds();
        } else
            evalNow();
        m_heldKeys.clear();
        for (auto& kf : m_keyFaces)
            if (!held(kf.first))
                m_heldKeys.push_back(kf.first);
        m_mode = DRAG, m_jActive = false;
        m_dragBase = m_pos, m_dragDx = 0, m_dragDy = 0, m_dragZoom0 = m_zoom, m_dragT0 = H.now();
        m_heldButton = true;
        m_pitch = H.pitch();
        write();
    }
    void CEngine::dragTo(double dx, double dy) {
        if (m_mode != DRAG)
            return;
        const double ddy   = dy - m_dragDy;
        const bool   moved = dx != m_dragDx || ddy != 0; // any motion, sideways or up / down
        m_dragDx = dx, m_dragDy = dy;
        if (O.tilt_max > 0)
            m_tilt = clamp(m_tilt + ddy * O.drag_tilt_rate, -O.tilt_max - m_pitch, O.tilt_max - m_pitch);
        if (m_jActive) {
            // a hand that moves while a jump (Alt+N mid-drag) runs takes the cube back at its first pixel (
            // "the mouse takes over at once, no pixel threshold", was 0.05 face = 25 px): from where the
            // jump is now. also an up / down pixel (the input side already gives the mouse the steering on any
            // motion, Input noteMouseMotion; before, a vertical-only move tilted while the jump ran on)
            if (moved) {
                tick();
                m_jActive  = false;
                m_dragBase = m_pos + dx / pxPerFace();
            }
        }
        if (!m_jActive) {
            m_pos = m_dragBase - dx / pxPerFace();
            setFront(frontIndex() + 1, true);
        }
        write();
    }
    void CEngine::endDrag() {
        if (m_mode != DRAG)
            return;
        m_heldButton = false;
        double aim = m_pos, remaining = 0;
        bool   inOut = false;
        if (m_jActive) {
            const double ts = (H.now() - m_jT0) / m_jDur;
            if (ts < 1) {
                aim       = m_jTo - (m_dragDx - m_jDx0) / pxPerFace();
                remaining = (1 - ts) * m_jDur;
                inOut     = ts < 0.5;
            }
            m_jActive = false;
        }
        // the nearest face whose workspace is not shown on another monitor
        double target = luaRound(aim);
        for (int k = 0; k <= m_n; ++k) {
            bool found = false;
            for (double cand : {luaRound(aim) + k, luaRound(aim) - k})
                if (!H.wsOnOtherMonitor(m_mon, (int)luaMod(cand, m_n) + 1)) {
                    target = cand, found = true;
                    break;
                }
            if (found)
                break;
        }
        if (!m_keyFaces.empty()) {
            m_aKind = SETTLE, m_aInOut = false;
            m_aFrom = m_pos, m_aTo = target, m_aZoomFrom = m_zoom, m_aTiltFrom = m_tilt;
            m_aDur = std::max(1.0, O.duration_ms);
            m_aT0  = H.now();
            m_mode = ANIM;
            if (glideHeld(m_keyFaces.back().second))
                return;
        }
        if (!setFront((int)luaMod(target, m_n) + 1, true)) // refused: settle onto the face really shown
            target = nearestPos(m_frontWs - 1, m_pos);
        startSettle(target, inOut, remaining);
    }

    // ---- entries
    void CEngine::buttonReleased() { // the last pointer button went up
        if (m_mode != DRAG && m_heldButton) {
            m_heldButton = false;
            holdsChanged();
        }
    }
    void CEngine::releaseHolds() {
        if (!active())
            return;
        if (m_mode == DRAG)
            endDrag(); // Input::stop() already ended the hand's drag; this covers a drag without one
        m_keyFaces.clear(), m_heldKeys.clear();
        m_heldButton = false;
        holdsChanged();
    }
    void CEngine::frame() { // one beat per frame, before the core reads the state
        if (!active())
            return;
        if (m_pace)
            paceBeat();
        tick();
        if (active())
            write();
        // the core runs a writer's frame start only while its state moves (Render.cpp onPre), but a motion can
        // stand still for a while before its clock ends (a turn onto the face already in front holds the zoom for its
        // first half; a landing from zoom 0 changes nothing): it was never ticked again and stayed ANIM forever (cube
        // open or input gated after every key was up). An animation asks for its next frame until it arrives.
        if (m_mode == ANIM)
            H.more(m_mon);
    }
    // any workspace change turns the cube, whatever caused it; also in fullscreen. A
    // silent move (Alt+Ctrl+N) changes no workspace, so nothing calls this and the cube does not turn.
    void CEngine::workspaceActive(int ws, bool own) {
        const int from = m_knownWs;
        m_knownWs      = ws;
        if (own || from <= 0 || from == ws)
            return;
        onRealSwitch(from, ws, false);
    }
    void CEngine::syncKnown() {
        const int ws = H.activeWs(m_mon);
        if (ws != -1 && !active())
            m_knownWs = m_frontWs = ws;
    }

#ifdef SPACECUBE_TESTING // test builds only
    std::string CEngine::state() const {
        static const char* MODE[] = {"idle", "anim", "drag", "rest"};
        auto               keys   = m_heldKeys;
        std::sort(keys.begin(), keys.end(), [](int a, int b) { return std::to_string(a) < std::to_string(b); });
        std::string k;
        for (int x : keys)
            k += (k.empty() ? "" : ",") + std::to_string(x);
        return std::format("{} {:.4f} {:.4f} {:.4f} {} {:.4f} {} k={} b={}", MODE[m_mode], m_pos, m_zoom, m_tilt, m_n, morphState(H.now()).first, m_frontWs, k,
                           m_heldButton ? "true" : "false");
    }
#endif
}
