// SpaceCube engine tests on a fake clock and a fake desktop. BSD-3-Clause.
//   build/engine-test        (make test)
// Hand-written spec checks: each one states an expected behaviour of the motion engine and checks it.
#include "../src/Engine.hpp"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <format>
#include <functional>
#include <map>
#include <set>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace SpaceCube;

static int g_fail = 0, g_checks = 0;
#define CHECK(c, ...)                                                                                                                                            \
    do {                                                                                                                                                         \
        g_checks++;                                                                                                                                              \
        if (!(c)) {                                                                                                                                              \
            g_fail++;                                                                                                                                            \
            std::printf("FAIL %s:%d %s | %s\n", __FILE__, __LINE__, #c, std::format(__VA_ARGS__).c_str());                                                  \
        }                                                                                                                                                        \
    } while (0)

// ---------------------------------------------------------------- the fake desktop (one per engine)
struct SDesk {
    double                     t = 1000;
    std::map<std::string, int> active{{"M", 1}};
    std::map<int, std::string> otherMon;  // ws -> another monitor showing it
    std::set<int>              used;      // workspaces with windows (ring rule)
    int                        trig = 0;  // trigger key (0 none); the engine reads only heldKeys
    int                        btns = 0;
    bool                       locked = false;
    int                        faces = SpaceCube::kMaxFaces; // the ring follows the workspaces up to 64
    std::vector<std::string>   log;
    int ring(int a, int b) const {
        int hi = std::max({a, b, 4});
        for (int u : used)
            if (u <= faces)
                hi = std::max(hi, u);
        bool full = true;
        for (int i = 1; i <= hi; ++i)
            full = full && used.contains(i);
        if (full)
            hi++;
        return std::min(hi, faces);
    }
};
static std::string f6(double v) {
    return std::format("{:.6f}", std::abs(v) < 5e-7 ? 0.0 : v);
}

struct SFakeHost : IHost {
    SDesk&                   d;
    std::function<void(int)> onOwnSwitch;
    explicit SFakeHost(SDesk& desk) : d(desk) {}
    double now() override { return d.t; }
    double refreshHz(const std::string&) override { return 60; }
    int    activeWs(const std::string& m) override { return d.active.contains(m) ? d.active[m] : -1; }
    bool   wsOnOtherMonitor(const std::string& m, int ws) override { return d.otherMon.contains(ws) && d.otherMon[ws] != m; }
    // the return type is the engine's own (void before, bool = "Hyprland did it" after), so the same test file
    // builds against the old engine too and shows which checks it fails
    using SwitchR = decltype(std::declval<IHost&>().switchTo(std::declval<const std::string&>(), 0));
    std::vector<std::pair<int, int>> heldKeys; // face keys down, oldest first (IHost::heldFaceKeys)
    std::vector<std::pair<int, int>> heldFaceKeys(const std::string&) override { return heldKeys; }
    bool doSwitch(const std::string& m, int ws) {
        d.log.push_back(std::format("switch {} {}", m, ws));
        if (d.active[m] == ws)
            return true;
        if (d.otherMon.contains(ws))
            return false; // shown on another monitor: Hyprland refuses
        d.active[m] = ws;
        if (onOwnSwitch)
            onOwnSwitch(ws);
        return true;
    }
    template <class R>
    static R as(bool ok) {
        if constexpr (std::is_same_v<R, bool>)
            return ok;
        else
            (void)ok;
    }
    SwitchR switchTo(const std::string& m, int ws) override { return as<SwitchR>(doSwitch(m, ws)); }
    void finishSlides(const std::string& m) override { d.log.push_back("slides " + m); }
    void write(const std::string& m, double p, double ti, double z, int r, double nf) override {
        d.log.push_back(std::format("set {} {} {} {} {} {}", m, f6(p), f6(ti), f6(z), r, f6(nf)));
    }
    void   opened(const std::string& m, int a, int b) override { d.log.push_back(std::format("open {} {} {}", m, a, b)); }
    void   closed(const std::string& m, int ws) override { d.log.push_back(std::format("close {} {}", m, ws)); }
    int    ringSize(const std::string&, int a, int b) override { return d.ring(a, b); }
    bool   buttonsDown(const std::string&) override { return d.btns > 0; }
    bool   locked() override { return d.locked; }
    double pitch() override { return 18; }
    void   more(const std::string&) override {} // the mock ticks every frame anyway
};

// ---------------------------------------------------------------- 1. spec checks
static void specChecks() {
    SDesk       d;
    SFakeHost   h(d);
    SMotionOpts o;
    CEngine     e("M", h, o);
    h.onOwnSwitch = [&](int ws) { e.workspaceActive(ws, true); };
    auto run = [&](double ms) { // frames at 60 Hz for ms
        for (double end = d.t + ms; d.t < end;) {
            d.t += 1000.0 / 60;
            e.frame();
        }
    };
    // one step takes duration_ms * max(.4, .5 + .5) = 650 ms and lands (rest written, closed)
    d.active["M"] = 2;
    e.workspaceActive(2, false); // 1 -> 2
    CHECK(e.active(), "turn started");
    CHECK(d.log.size() >= 3 && d.log[0] == "slides M" && d.log[1] == "open M 1 2", "{}", d.log.size() ? d.log[0] : "");
    run(600);
    CHECK(e.active(), "still turning at 600 ms: {}", e.state());
    run(80);
    CHECK(!e.active(), "landed after 650 ms: {}", e.state());
    CHECK(d.log.back() == "close M 2", "{}", d.log.back());
    CHECK(std::abs(e.pos() - 1) < 1e-9, "pos {}", e.pos());
    // a held number -> rests at zoom 1, lands on its release (land segment, 250 ms); held = heldFaceKeys at its own face
    h.heldKeys = {{40, 3}};
    d.active["M"] = 3;
    e.workspaceActive(3, false);
    run(1000);
    CHECK(e.mode() == CEngine::REST, "held: rest {}", e.state());
    h.heldKeys = {};
    e.keyReleased(40);
    CHECK(e.mode() == CEngine::ANIM, "release: land segment {}", e.state());
    run(400);
    CHECK(!e.active(), "landed {}", e.state());
    // tie rule: 4-face ring, 1 -> 3 from rest turns forward (higher workspace)
    d.t += 5000;
    d.active["M"] = 1;
    e.workspaceActive(1, false);
    run(1000);
    d.t += 5000;
    const double tieFrom = e.pos();
    d.active["M"] = 3;
    e.workspaceActive(3, false);
    run(300);
    // The direction is read mid-turn (a landed position cannot tell forward from backward)
    CHECK(e.pos() - tieFrom > 0.05 && e.pos() - tieFrom < 2, "tie forward (1 -> 3 via 2): mid-turn moved {} in (0, 2)", e.pos() - tieFrom);
    run(1700);
    CHECK(std::abs(e.pos() - 2) < 1e-9, "tie forward: pos {}", e.pos());
    // at rest a tie ALWAYS turns forward, also to a LOWER workspace: 4-face ring, 3 -> 1 goes 3, 4, 1
    // (a landed cube renormalizes its position, so the direction is read mid-turn)
    run(2000);
    d.t += 5000;
    d.active["M"] = 1;
    e.workspaceActive(1, false);
    run(300);
    CHECK(e.pos() > 2 + 0.05, "tie forward to a lower workspace (3 -> 1 via 4): mid-turn pos {} > 2", e.pos());
    run(2000);
    CHECK(!e.active() && (int)luaMod(luaRound(e.pos()), 4) + 1 == 1, "... lands on 1: pos {}", e.pos());
    // no 1 s window: a tie right after a BACKWARD turn ended still goes forward (1 -> 4 back, at once 4 -> 2)
    d.active["M"] = 4;
    e.workspaceActive(4, false);
    run(700); // the backward turn has just ended (inside the old 1 s window)
    CHECK(!e.active() && (int)luaMod(luaRound(e.pos()), 4) + 1 == 4, "back turn 1 -> 4 landed: {} pos {}", e.state(), e.pos());
    const double p4 = e.pos();
    d.active["M"] = 2;
    e.workspaceActive(2, false);
    run(300);
    CHECK(e.pos() > p4 + 0.05, "tie at once after a backward turn goes forward (no 1 s window): mid-turn pos {} > {}", e.pos(), p4);
    run(2000);
    CHECK(!e.active() && (int)luaMod(luaRound(e.pos()), 4) + 1 == 2, "... lands on 2: pos {}", e.pos());
    // a LATE frame: the backward turn 2 -> 1 is over by the clock but its last frame has not come; a
    // tie now (1 -> 3) is a tie at rest: forward via 2 (kept the old turn's backward direction: via 4)
    d.active["M"] = 1;
    e.workspaceActive(1, false);
    run(300);
    d.t += 2000; // no frame: the turn's time is up
    d.active["M"] = 3; // the turn's end is face 1 = pos 0 (e.pos() still shows the last drawn frame)
    e.workspaceActive(3, false);
    run(300);
    CHECK(e.pos() > 0.05, "late frame: a tie after a backward turn whose time is up goes forward: mid-turn pos {} > 0", e.pos());
    run(2000);
    CHECK(!e.active() && (int)luaMod(luaRound(e.pos()), 4) + 1 == 3, "... lands on 3: pos {}", e.pos());
    // a LANDING that carries a turn on: the held backward turn 3 -> 2 is released at
    // 600 of its 650 ms (land segment of 250 ms; the rotation keeps the turn's clock). 100 ms later the turn's time is up
    // but the landing's is not; a tie now (2 -> 4) goes forward via 3 (read the landing's clock: backward via 1)
    d.t += 5000;
    h.heldKeys    = {{40, 2}}; // was the trigger
    d.active["M"] = 2;
    e.workspaceActive(2, false);
    run(600);
    h.heldKeys = {};
    e.keyReleased(40);
    CHECK(e.mode() == CEngine::ANIM, "landing: release at 600 ms starts the land segment: {}", e.state());
    run(100);
    CHECK(e.active(), "landing: still landing 100 ms later: {}", e.state());
    const double pLand = e.pos();
    d.active["M"] = 4;
    e.workspaceActive(4, false);
    run(300);
    CHECK(e.pos() > pLand + 0.05, "landing: a tie after the carried turn's time is up goes forward: mid-turn pos {} > {}", e.pos(), pLand);
    run(2000);
    CHECK(!e.active() && (int)luaMod(luaRound(e.pos()), 4) + 1 == 4, "... lands on 4: pos {}", e.pos());
    // the jump inside a drag got the same time term in tieDir; no check here: every caller that reads the
    // direction during a drag runs tick() first (startJump, also for a retake) or ends the jump first (endDrag), so a jump
    // whose time is up is already ended there (cannot be shown to differ)
    // locked -> no turn
    d.locked = true;
    d.active["M"] = 4;
    e.workspaceActive(4, false);
    CHECK(!e.active(), "locked: no turn");
    d.locked = false;
    // outside the ring -> plain; the ring reaches 64, so ws 30 turns and only 65+ is outside
    d.active["M"] = 30;
    e.workspaceActive(30, false);
    CHECK(e.active() && e.ring() == 30, "ws 30 is on the ring (ceiling 64): turns, ring {}", e.ring());
    run(4000);
    CHECK(!e.active() && (int)luaMod(luaRound(e.pos()), e.ring() > 0 ? e.ring() : 1) + 1 == 30, "... lands on 30: pos {}", e.pos());
    d.active["M"] = 65;
    e.workspaceActive(65, false);
    CHECK(!e.active(), "ws 65 outside the 64-face ceiling: no turn");
    // the ring never shrinks under a running turn and grows with a morph
    d.active["M"] = 1;
    e.workspaceActive(1, false);
    d.t += 5000;
    d.active["M"] = 2;
    e.workspaceActive(2, false);
    const int n0 = e.ring();
    d.active["M"] = 9;
    e.workspaceActive(9, false); // retarget to 9: ring grows to 9
    CHECK(e.ring() == 9 && n0 == 4, "ring {} -> {}", n0, e.ring());
    run(3000);
    CHECK(!e.active(), "landed {}", e.state());
}

// A relative step (wheel / step bind) turns from the cube's current target in its
// own direction: over half the ring, lap after lap (lead capped at one ring), reversing at once; a tie (a face exactly
// half the ring away) goes forward. Glue::relativeStep is mirrored here: relPlan (open cube), relStep, switch, clearRelStep.
static void specWheelB() {
    SDesk       d;
    SFakeHost   h(d);
    SMotionOpts o;
    CEngine     e("M", h, o);
    h.onOwnSwitch = [&](int ws) { e.workspaceActive(ws, true); };
    // travel: signed motion summed frame by frame while the cube is open (a landing wraps pos into the ring)
    double lastPos = 0, trav = 0;
    int    backward = 0, forward = 0;
    auto   reset = [&]() { lastPos = e.pos(), trav = 0, backward = forward = 0; };
    auto   run   = [&](double ms) {
        for (double end = d.t + ms; d.t < end;) {
            d.t += 1000.0 / 60;
            e.frame();
            const double dp = e.pos() - lastPos;
            if (e.active() && std::abs(dp) < 2) {
                trav += dp;
                if (dp < -1e-9) backward++;
                if (dp > 1e-9) forward++;
            }
            lastPos = e.pos();
        }
    };
    auto ws  = [&]() { return d.active["M"]; };
    auto rel = [&](int dir) { // Glue::relativeStep on a 4-face ring
        int to = (int)luaMod(ws() - 1 + dir, 4) + 1;
        if (e.active()) { // as Glue::relativeStep, the open cube plans the step (relPlan: never refused, first arrival)
            const int p = e.relPlan(dir);
            if (p > 0)
                to = p;
        }
        e.relStep(dir, to);
        d.active["M"] = to;
        e.workspaceActive(to, false);
        e.clearRelStep();
        lastPos = e.pos();
    };
    auto settle = [&]() { run(4000); d.t += 5000; };
    // 1. a burst over the half: 1 -> 2 -> 3 -> 4 keeps turning forward (+3 faces), never the short way back (-1)
    reset();
    for (int i = 0; i < 3; ++i) { rel(+1); run(30); }
    settle();
    CHECK(!e.active() && ws() == 4 && std::abs(trav - 3) < 0.01 && backward == 0, "B1 burst over half: travel {} back {} ws {}", trav, backward, ws());
    // 2. laps: 11 fast notches forward; the real ws moves one face per notch (luaMod); forward only,
    //    and once the wheel stops the cube stops at that face the first time (at most one round after the last notch)
    reset();
    double travAtLast = 0;
    for (int i = 0; i < 11; ++i) { rel(+1); run(20); travAtLast = trav; }
    run(12000); settle();
    CHECK(!e.active() && ws() == (int)luaMod(4 - 1 + 11, 4) + 1 && (int)luaMod(e.pos(), 4) + 1 == ws(), "B2 laps: ws {} pos {}", ws(), e.pos());
    CHECK(backward == 0 && trav > travAtLast && trav - travAtLast <= 4 + 0.01, "B2 fast: forward only, first arrival after the last notch (<= one round): travel {} at last notch {} back {}", trav, travAtLast, backward);
    // 2b. a slower burst (9 notches, 150 ms apart): the cube keeps up and turns more than two laps, forward only
    reset();
    for (int i = 0; i < 9; ++i) { rel(+1); run(150); }
    run(12000); settle();
    CHECK(backward == 0 && std::abs(trav - 9) < 0.01, "B2b laps: travel {} back {}", trav, backward);
    // 3. reversal: two forward, then three back, all quick. (the opposite way interrupts): the first back
    //    notch goes one face back from where the cube IS (not from the far target), the next ones go on from there;
    //    after the reversal only backward, and the cube lands on the real workspace
    const int w3 = ws();
    reset();
    rel(+1); run(20); rel(+1); run(20);
    const double t3 = trav;
    rel(-1); run(20);
    const int fwdBefore = forward;
    rel(-1); run(20); rel(-1);
    settle();
    // the cube had moved less than one face when the first back notch came: back to w3, then two more faces back
    CHECK(!e.active() && ws() == (int)luaMod(w3 - 1 - 2, 4) + 1 && (int)luaMod(luaRound(e.pos()), 4) + 1 == ws() && std::abs(trav + 2) < 0.01, "B3 reversal: ws {} want {} (front {}), travel {:.2f} want -2", ws(), (int)luaMod(w3 - 1 - 2, 4) + 1, (int)luaMod(luaRound(e.pos()), 4) + 1, trav);
    CHECK(forward == fwdBefore && trav < t3, "B3 after the reversal only backward: fwd {} -> {} travel {}", fwdBefore, forward, trav);
    // 4. tie after a burst: a backward notch 3 -> 2 has landed, then the number 4 (exactly half the ring away)
    // no 1 s window any more: at rest a tie always turns forward
    d.active["M"] = 3; e.workspaceActive(3, false); settle();
    rel(-1); run(700); // landed
    reset();
    d.active["M"] = 4; e.workspaceActive(4, false);
    settle();
    CHECK(std::abs(trav - 2) < 0.01 && forward > 0, "B4 tie after a landed backward burst turns forward: travel {} (want +2)", trav);
    // 5. an absolute switch after a burst still takes the short way (nearestPos): no leaked relative step
    rel(+1); run(30); rel(+1); settle();
    const int w5 = (int)luaMod(ws() - 1 - 1, 4) + 1;
    reset();
    d.active["M"] = w5; e.workspaceActive(w5, false);
    settle();
    CHECK(std::abs(trav + 1) < 0.01, "B5 absolute short way: travel {} (want -1)", trav);
}

// no lap cap on relative steps: every notch = one face in the wheel direction (the real workspace
// moves one face per notch, wrapping). ("Wheel"): after the wheel stops the cube stops at the
// target the FIRST time it gets there - no extra rounds, so a burst never leaves more than one round to turn (relPlan
// first arrival). No catch-up speed-up - never faster than one plain turn over that one round. A number takes
// over at once (shortest way from where the cube is), reverse notches interrupt, a drag takes over.
static void specWheelUnlimited() {
    SDesk       d;
    SFakeHost   h(d);
    SMotionOpts o;
    CEngine     e("M", h, o);
    h.onOwnSwitch = [&](int ws) { e.workspaceActive(ws, true); };
    double lastPos = 0, trav = 0, vmax = 0;
    int    backward = 0;
    auto   reset = [&]() { lastPos = e.pos(), trav = 0, backward = 0, vmax = 0; };
    const double frameMs = 1000.0 / 60;
    auto   run   = [&](double ms) {
        for (double end = d.t + ms; d.t < end;) {
            d.t += frameMs;
            e.frame();
            const double dp = e.pos() - lastPos;
            if (e.active() && std::abs(dp) < 2) {
                trav += dp;
                if (dp < -1e-9) backward++;
                vmax = std::max(vmax, std::abs(dp) / frameMs);
            }
            lastPos = e.pos();
        }
    };
    auto ws  = [&]() { return d.active["M"]; };
    auto rel = [&](int dir) {
        int to = (int)luaMod(ws() - 1 + dir, 4) + 1;
        if (e.active()) { // as Glue::relativeStep, the open cube plans the step (relPlan: never refused, first arrival)
            const int p = e.relPlan(dir);
            if (p > 0)
                to = p;
        }
        e.relStep(dir, to);
        d.active["M"] = to;
        e.workspaceActive(to, false);
        e.clearRelStep();
        lastPos = e.pos();
    };
    auto settle = [&](double ms) { run(ms); d.t += 5000; };
    // the longest absolute turn's peak speed (easeOut start = 2 x average) bounds every relative backlog
    // the most a burst can leave is one round (first arrival), so the bound is a plain turn over one round
    // (easeOut start = 2 x average over duration_max_ms)
    const double ring = 4, vPeak = 2 * ring / std::max(o.duration_max_ms, o.duration_ms);
    double       travAtLast = 0;
    // U1: 17 fast notches -> ws = 1 + 17 mod 4, forward only, stops on first arrival (<= one ring after last notch)
    d.active["M"] = 1; e.workspaceActive(1, false); settle(4000);
    reset();
    const int w0 = ws();
    for (int i = 0; i < 17; ++i) { rel(+1); travAtLast = trav; run(20); }
    settle(30000);
    CHECK(!e.active() && backward == 0 && ws() == (int)luaMod(w0 - 1 + 17, 4) + 1 && trav - travAtLast <= ring + 0.01 && std::abs(trav - std::round(trav)) < 0.01,
          "U1 17 notches: every notch counts (ws {} want {}), forward only (back {}), stops the first time: {:.2f} faces after the last notch (<= {})",
          ws(), (int)luaMod(w0 - 1 + 17, 4) + 1, backward, trav - travAtLast, ring);
    CHECK(vmax <= vPeak * 1.05, "U1 no catch-up speedup: vmax {:.5f} faces/ms <= {:.5f}", vmax, vPeak);
    // U2: 40 notches (10 laps of notches) -> ws = 1 + 40 mod 4, forward only, stops on first arrival, never faster than the longest absolute turn
    reset();
    const int w2 = ws();
    for (int i = 0; i < 40; ++i) { rel(+1); travAtLast = trav; run(15); }
    settle(60000);
    CHECK(!e.active() && backward == 0 && ws() == (int)luaMod(w2 - 1 + 40, 4) + 1 && trav - travAtLast <= ring + 0.01,
          "U2 40 notches (10 laps of notches): ws {} want {}, back {}, {:.2f} faces after the last notch (<= {})", ws(), (int)luaMod(w2 - 1 + 40, 4) + 1, backward, trav - travAtLast, ring);
    CHECK(vmax <= vPeak * 1.05, "U2 no catch-up speedup: vmax {:.5f} <= {:.5f}", vmax, vPeak);
    // U3: reverse notches interrupt ("Wheel"): 12 forward then 5 back, quick -> after the first back notch the
    //     cube only turns backward, and it lands on the real workspace
    reset();
    for (int i = 0; i < 12; ++i) { rel(+1); run(20); }
    const double t12 = trav;
    double       tRev = 0;
    for (int i = 0; i < 5; ++i) { rel(-1); run(20); if (i == 0) tRev = trav; }
    const int b0 = backward;
    (void)b0;
    settle(30000);
    CHECK(!e.active() && (int)luaMod(luaRound(e.pos()), 4) + 1 == ws() && trav < tRev && tRev <= t12 + 1, "U3 12 fwd 5 back: interrupted (travel {:.2f} after 12, {:.2f} at the first back notch, {:.2f} at the end), lands on ws {} front {}", t12, tRev, trav, ws(), (int)luaMod(luaRound(e.pos()), 4) + 1);
    // U4: a number during a long spin takes over at once: 30 notches, 300 ms later the number 3 (held): the cube
    //     goes the short way from where it is (<= half the ring more) and stays on 3
    reset();
    for (int i = 0; i < 30; ++i) { rel(+1); run(10); }
    run(300);
    const double travAtKey = trav;
    // the real ws is already luaMod(target) = the face of the last notch; the number is another face (U4) / that same face (U4b)
    {
        const int other = (int)luaMod(ws() - 1 + 1, 4) + 1;
        h.heldKeys = {{other + 1, other}}; // was the trigger
        d.active["M"] = other; e.workspaceActive(other, false); e.noteHold(other + 1, other);
        run(1500);
        CHECK(std::abs(trav - travAtKey) <= 2 + 0.01 && (int)luaMod(luaRound(e.pos()), 4) + 1 == other, "U4 number (other face) takes over: {:.2f} faces after the key (<= 2), front {} want {}",
              trav - travAtKey, (int)luaMod(luaRound(e.pos()), 4) + 1, other);
        h.heldKeys = {}; e.keyReleased(other + 1);
        settle(4000);
        CHECK(!e.active() && ws() == other && trav - travAtKey <= 2 + 0.01, "U4 lands on {} (no backlog left after the number): ws {} {:.2f} faces after the key", other, ws(), trav - travAtKey);
    }
    reset();
    for (int i = 0; i < 30; ++i) { rel(+1); run(10); }
    run(300);
    {
        const double tk = trav;
        const int    same = ws();
        h.heldKeys = {{same + 1, same}}; // was the trigger
        e.sameSwitch(same); e.noteHold(same + 1, same); // the number of the face the spin already heads for (native no-op)
        run(1500);
        CHECK(std::abs(trav - tk) <= 2 + 0.01 && (int)luaMod(luaRound(e.pos()), 4) + 1 == same, "U4b number (same face) takes over: {:.2f} faces after the key (<= 2), front {} want {}",
              trav - tk, (int)luaMod(luaRound(e.pos()), 4) + 1, same);
        h.heldKeys = {}; e.keyReleased(same + 1);
        settle(4000);
        CHECK(!e.active() && ws() == same && trav - tk <= 2 + 0.01, "U4b lands on {} (no backlog left after the number): {:.2f} faces after the key", same, trav - tk);
    }
    // U5: a drag during a long spin takes over: 30 notches, 300 ms later a drag; while the hand rests the cube stays
    reset();
    for (int i = 0; i < 30; ++i) { rel(+1); run(10); }
    run(300);
    e.beginDrag();
    e.dragTo(0, 0);
    const double pAt = e.pos();
    run(600);
    CHECK(std::abs(e.pos() - pAt) < 0.05, "U5 drag takes over: the cube does not spin on under a resting drag ({:.3f} -> {:.3f})", pAt, e.pos());
    e.endDrag();
    const double tEnd = trav;
    settle(6000);
    CHECK(!e.active() && std::abs(trav - tEnd) <= 1 + 0.01, "U5 after the drag the backlog is gone: {:.2f} faces after the drag (<= 1, the snap)", trav - tEnd);
}

// ---------------------------------------------------------------- regression checks (each failed before its fix)
static int frontOf(const std::string& st) { // 7th field of CEngine::state()
    int i = 0;
    size_t p = 0;
    for (; i < 6 && p != std::string::npos; ++i)
        p = st.find(' ', p + 1);
    return p == std::string::npos ? -1 : std::atoi(st.c_str() + p + 1);
}
static void specRegressions() {
    auto rig = [](auto&& body) {
        SDesk       d;
        SFakeHost   h(d);
        SMotionOpts o;
        CEngine     e("M", h, o);
        h.onOwnSwitch = [&](int ws) { e.workspaceActive(ws, true); };
        auto run = [&](double ms) {
            for (double end = d.t + ms; d.t < end;) {
                d.t += 1000.0 / 60;
                e.frame();
            }
        };
        e.workspaceActive(1, false);
        body(d, h, e, run);
    };
    // button held, number 3 held, number 4 tapped (its release glides back to 3): the button must still hold the cube
    rig([](SDesk& d, SFakeHost& h, CEngine& e, auto& run) {
        d.btns = 1, h.heldKeys = {{40, 3}}, d.active["M"] = 3; // held keys at their own face
        e.workspaceActive(3, false); // Alt+3 with the button down
        run(800);
        h.heldKeys = {{40, 3}, {41, 4}}, d.active["M"] = 4;
        e.noteHold(41, 4); // in an open cube a number goes through goToFace, which notes its hold first (Input.cpp goToFace)
        e.workspaceActive(4, false); // 4 pressed
        run(300);
        h.heldKeys = {{40, 3}};
        e.keyReleased(41); // 4 up: back to 3
        run(800);
        h.heldKeys = {};
        e.keyReleased(40); // 3 up, the button still down
        run(1500);
        CHECK(e.active() && d.active["M"] == 3, "after both numbers are up the held button still holds the cube (open {}, ws {}): {}", e.active(), d.active["M"], e.state());
        d.btns = 0;
        e.buttonReleased();
        run(1500);
        CHECK(!e.active() && d.active["M"] == 3, "... and the button's release lands it on 3: {}", e.state());
    });
    // a drag (button held), number 3 held, then 5 held; 5 up: back to the still-held 3
    rig([](SDesk& d, SFakeHost& h, CEngine& e, auto& run) {
        d.btns = 1;
        e.beginDrag();
        run(200);
        h.heldKeys = {{40, 3}}; // was the trigger
        e.noteHold(40, 3);
        e.retakeHeld(); // the number takes the drag's cube
        run(800);
        h.heldKeys = {{40, 3}, {42, 5}};
        e.noteHold(42, 5);
        e.retakeHeld();
        run(800);
        const int at5 = d.active["M"];
        h.heldKeys = {{40, 3}};
        e.keyReleased(42);
        run(800);
        CHECK(at5 == 5 && d.active["M"] == 3 && frontOf(e.state()) == 3, "in a drag, releasing the newest number (5) goes back to the held 3 (ws {} -> {}, front {})", at5, d.active["M"], frontOf(e.state()));
    });
    // a jump inside a drag; the hand moves 1 px: the jump stops at once (the cube does not run on to the target)
    rig([](SDesk& d, SFakeHost&, CEngine& e, auto& run) {
        d.btns = 1;
        e.beginDrag();
        run(100);
        e.noteHold(40, 4);
        e.retakeHeld(); // jump 1 -> 4
        run(100);
        { // The jump really runs before the pixel (else "it stopped" proves nothing)
            const double m0 = e.pos();
            run(20);
            CHECK(std::abs(e.pos() - m0) > 1e-3, "the jump is moving before the pixel (pos {:.4f} -> {:.4f})", m0, e.pos());
        }
        e.dragTo(-1, 0); // 1 px
        const double p0 = e.pos();
        run(400);
        CHECK(std::abs(e.pos() - p0) < 0.01, "1 px of hand motion stops a running jump at once (pos {:.3f} -> {:.3f})", p0, e.pos());
    });
    // An up / down pixel stops a running jump too (any motion)
    rig([](SDesk& d, SFakeHost&, CEngine& e, auto& run) {
        d.btns = 1;
        e.beginDrag();
        run(100);
        e.noteHold(40, 4);
        e.retakeHeld(); // jump 1 -> 4
        run(100);
        { // The jump really runs before the pixel (else "it stopped" proves nothing)
            const double m0 = e.pos();
            run(20);
            CHECK(std::abs(e.pos() - m0) > 1e-3, "the jump is moving before the pixel (pos {:.4f} -> {:.4f})", m0, e.pos());
        }
        e.dragTo(0, -1); // 1 px up
        const double p0 = e.pos();
        run(400);
        CHECK(std::abs(e.pos() - p0) < 0.01, "1 px of vertical hand motion stops a running jump at once (pos {:.3f} -> {:.3f})", p0, e.pos());
    });
    // A switch Hyprland refuses (the face is shown on another monitor) leaves the cube on the face really shown
    rig([](SDesk& d, SFakeHost&, CEngine& e, auto& run) {
        d.otherMon[3] = "N";
        d.btns        = 1;
        e.beginDrag();
        run(100);
        e.noteHold(40, 3);
        e.retakeHeld(); // asks for 3: refused
        run(600);
        CHECK(d.active["M"] == 1 && frontOf(e.state()) == 1, "refused switch: front stays on the shown workspace (ws {}, front {})", d.active["M"], frontOf(e.state()));
        e.endDrag();
        d.btns = 0;
        run(300);
        e.keyReleased(40);
        run(1500);
        CHECK(!e.active() && d.active["M"] == 1 && (int)luaMod(luaRound(e.pos()), e.ring()) + 1 == 1, "... and the cube lands on that face (ws {}, pos {:.3f})", d.active["M"], e.pos());
    });
    // press order: 5 pressed before 3 (both held before the cube opened): the newest (3) steers first, then 5
    rig([](SDesk& d, SFakeHost& h, CEngine& e, auto& run) {
        h.heldKeys = {{42, 5}, {40, 3}}; // 5 first, then 3
        d.active["M"] = 2;
        e.workspaceActive(2, false); // something switched (the pick after Alt+Tab); both numbers still held
        e.retakeHeld();              // as Input's kbBackRetake does then (the held number takes over)
        run(800);
        const int first = d.active["M"]; // the newest held (3) steers first
        CHECK(first == 3 && frontOf(e.state()) == 3, "press order: with 5 then 3 held, the newest (3) steers first (ws {}, front {})", first, frontOf(e.state()));
        h.heldKeys = {{42, 5}};
        e.keyReleased(40); // the newest (3) up: to the older held 5
        run(1200);
        const int after3 = d.active["M"];
        CHECK(after3 == 5, "press order: newest held (3) released -> the older held 5 steers (ws {})", after3);
    });
    // B3: opening a closed cube via beginDrag while a face key (3) is held captures it; endDrag glides to 3 and stays open
    rig([](SDesk& d, SFakeHost& h, CEngine& e, auto& run) {
        d.btns = 1;
        h.heldKeys = {{40, 3}};
        e.beginDrag();
        e.dragTo(100, 0);
        run(150);
        d.btns = 0;
        e.endDrag();
        run(1000);
        CHECK(e.active() && d.active["M"] == 3, "B3: beginDrag with held key 3 stays open on 3 after endDrag (open {}, ws {}): {}", e.active(), d.active["M"], e.state());
        h.heldKeys = {};
        e.keyReleased(40);
        run(1000);
        CHECK(!e.active() && d.active["M"] == 3, "B3: releasing key 3 lands on 3: {}", e.state());
    });
    // backward wheel step skipping face 4 (owned by another screen) on a 4-face ring at face 1 -> face 3 must turn BACKWARD (not forward tie)
    rig([](SDesk& d, SFakeHost&, CEngine& e, auto& run) {
        d.active["M"] = 3;
        e.relStep(-1, 3);
        e.workspaceActive(3, false);
        e.clearRelStep();
        run(200);
        // -0.01: after 200 ms of the eased turn the pos is about -0.037; the bug (a forward tie) gives a positive pos
        CHECK(e.pos() < -0.01, "S2: backward wheel skipping face 4 turns backward (pos {:.4f} < -0.01)", e.pos());
        run(2000);
        CHECK(!e.active() && (int)luaMod(luaRound(e.pos()), 4) + 1 == 3, "S2: lands on face 3: {}", e.state());
    });

    // ---------------------------------------------------------------- drag landing duration & curves
    // 1. Still drag release (d = 0) takes turnDuration(0) = 325 ms, and scales with duration_ms (180 -> 90 ms)
    rig([](SDesk& d, SFakeHost&, CEngine& e, auto& run) {
        d.btns = 1;
        e.beginDrag();
        run(400);
        d.btns = 0;
        const double t0 = d.t;
        e.endDrag();
        d.t = t0 + 324.0;
        e.frame();
        CHECK(e.active(), "drag land d=0: still active at 324 ms: {}", e.state());
        d.t = t0 + 326.0;
        e.frame();
        CHECK(!e.active(), "drag land d=0: landed by 326 ms (turnDuration(0) = 325 ms): {}", e.state());
    });
    { // duration_ms = 180: turnDuration(0) = 90 ms
        SDesk       d;
        SFakeHost   h(d);
        SMotionOpts o;
        o.duration_ms = 180;
        CEngine e("M", h, o);
        h.onOwnSwitch = [&](int ws) { e.workspaceActive(ws, true); };
        e.workspaceActive(1, false);
        d.btns = 1;
        e.beginDrag();
        for (int i = 0; i < 20; ++i) {
            d.t += 16.0;
            e.frame();
        }
        d.btns = 0;
        const double t0 = d.t;
        e.endDrag();
        d.t = t0 + 89.0;
        e.frame();
        CHECK(e.active(), "drag land duration_ms=180: still active at 89 ms: {}", e.state());
        d.t = t0 + 91.0;
        e.frame();
        CHECK(!e.active(), "drag land duration_ms=180: landed by 91 ms (turnDuration(0) = 90 ms): {}", e.state());
    }
    // 2. 0.5-face drag snap takes turnDuration(0.5) = 487.5 ms (at duration_ms = 650)
    rig([](SDesk& d, SFakeHost&, CEngine& e, auto& run) {
        d.btns = 1;
        e.beginDrag();
        run(400);
        e.dragTo(-250, 0); // pos = 0.5 -> luaRound(0.5) = 1.0, d = 0.5 -> turnDuration(0.5) = 487.5 ms
        d.btns = 0;
        const double t0 = d.t;
        e.endDrag();
        d.t = t0 + 487.0;
        e.frame();
        CHECK(e.active(), "drag land 0.5-face snap: still active at 487 ms: {}", e.state());
        d.t = t0 + 489.0;
        e.frame();
        CHECK(!e.active() && d.active["M"] == 2, "drag land 0.5-face snap: landed on ws 2 by 489 ms (487.5 ms): {}", e.state());
    });
    // 3. >1-face refused-face / multi-monitor fallback uses turnDuration(d) (does not slam into 250 ms)
    rig([](SDesk& d, SFakeHost&, CEngine& e, auto& run) {
        d.used        = {1, 6}; // explicit 6-face ring (hi=6, not full -> ring=6, longest=3)
        d.otherMon[2] = "N";    // ws 2 (pos 1) on another monitor
        d.otherMon[3] = "N";    // ws 3 (pos 2) on another monitor
        d.otherMon[4] = "N";    // ws 4 (pos 3) on another monitor
        d.btns        = 1;
        e.beginDrag();
        run(400);
        CHECK(e.ring() == 6, "drag land >1-face fallback: 6-face ring established (got {})", e.ring());
        e.dragTo(-700, 0); // pos = 1.4, luaRound=1 (ws 2 blocked), k=1 tries 2 (ws 3 blocked) then 0 (ws 1 free): d = 1.4 -> turnDuration(1.4) = 814.49 ms
        d.btns = 0;
        const double t0 = d.t;
        e.endDrag();
        d.t = t0 + 813.0;
        e.frame();
        CHECK(e.active(), "drag land >1-face fallback: still active at 813 ms (turnDuration ~814.49 ms): {}", e.state());
        d.t = t0 + 816.0;
        e.frame();
        CHECK(!e.active() && d.active["M"] == 1, "drag land >1-face fallback: landed on ws 1 by 816 ms: {}", e.state());
    });
    // 4. In-drag wheel/number jump: settle lasts max(turnDuration(d), remaining jump time), never cut short.
    // The remaining jump time must WIN here: a same-direction (easeOutQuad) 2-face jump of ~1200 ms, released halfway:
    // pos = 2 x easeOutQuad(0.5) = 1.5, d = 0.5 -> turnDuration(0.5) = 487.5 ms < remaining ~600 ms
    rig([](SDesk& d, SFakeHost&, CEngine& e, auto& run) {
        d.btns = 1;
        e.beginDrag();
        run(400);
        d.active["M"] = 2;
        e.workspaceActive(2, false); // 1-face jump starts (easeIO): it gives the next jump its direction
        d.t += 1.0;
        e.frame(); // pos ~ 4 x (1/650)^3, about 0
        d.active["M"] = 3;
        e.workspaceActive(3, false); // same direction -> easeOutQuad, m_jDur = turnDuration(~2) = ~1200 ms
        const double jT0 = d.t;
        d.t = jT0 + 600.0; // ts ~ 0.5: pos ~ 1.5, remaining ~ 600 ms
        e.frame();
        d.btns = 0;
        const double t0 = d.t;
        e.endDrag();
        d.t = t0 + 590.0;
        e.frame();
        CHECK(e.active(), "drag land in-drag jump: still active at 590 ms (remaining ~600 ms beats turnDuration 487.5 ms): {}", e.state());
        d.t = t0 + 602.0;
        e.frame();
        CHECK(!e.active() && d.active["M"] == 3, "drag land in-drag jump: landed on ws 3 by 602 ms: {}", e.state());
    });
    // 5. Mid-settle pos (easeOut), zoom (easeIO), and tilt (easeOut) curves match unified landing curves
    {
        SDesk       d;
        SFakeHost   h(d);
        SMotionOpts o;
        CEngine     e("M", h, o);
        h.onOwnSwitch = [&](int ws) { e.workspaceActive(ws, true); };
        e.workspaceActive(1, false);
        d.btns = 1;
        e.beginDrag();
        for (int i = 0; i < 50; ++i) { // 800 ms: drag zoom reaches full 1.0
            d.t += 16.0;
            e.frame();
        }
        e.dragTo(-150, 100); // pos = 0.3 (d = 0.3 -> turnDuration(0.3) = 422.5 ms), tilt = 10.0, zoom = 1.0
        d.btns = 0;
        e.endDrag();
        d.log.clear();
        d.t += 84.5; // t = 84.5 / 422.5 = 0.2: easeOut(0.2) = 0.488, easeIO(0.2) = 0.032
        e.frame();
        double sp = -1, st = -1, sz = -1;
        for (auto it = d.log.rbegin(); it != d.log.rend(); ++it) {
            if (it->rfind("set M ", 0) == 0) {
                std::sscanf(it->c_str(), "set M %lf %lf %lf", &sp, &st, &sz);
                break;
            }
        }
        const double expPos  = 0.3 * (1.0 - 0.488);
        const double expTilt = 10.0 * (1.0 - 0.488);
        const double expZoom = 1.0 * (1.0 - 0.032);
        CHECK(std::abs(sp - expPos) < 1e-4, "drag land curve pos (easeOut at t=0.2): got {:.6f}, want {:.6f}", sp, expPos);
        CHECK(std::abs(st - expTilt) < 1e-4, "drag land curve tilt (easeOut at t=0.2): got {:.6f}, want {:.6f}", st, expTilt);
        CHECK(std::abs(sz - expZoom) < 1e-4, "drag land curve zoom (easeIO at t=0.2): got {:.6f}, want {:.6f}", sz, expZoom);
    }
    // 6. Key-release landing (LANDSEG) zooms in on the same easeIO curve as SETTLE: 250 ms, at t = 0.2 zoom = 1 - 0.032
    rig([](SDesk& d, SFakeHost& h, CEngine& e, auto& run) {
        h.heldKeys = {{40, 3}}, d.active["M"] = 3;
        e.workspaceActive(3, false); // 3 held: turn there, zoomed out, at rest
        run(1500);
        h.heldKeys = {};
        e.keyReleased(40); // LANDSEG from rest: zoomFrom = 1, kLandMs = 250
        d.log.clear();
        d.t += 50.0; // t = 50 / 250 = 0.2
        e.frame();
        double sp = -1, st = -1, sz = -1;
        for (auto it = d.log.rbegin(); it != d.log.rend(); ++it) {
            if (it->rfind("set M ", 0) == 0) {
                std::sscanf(it->c_str(), "set M %lf %lf %lf", &sp, &st, &sz);
                break;
            }
        }
        CHECK(std::abs(sz - (1.0 - 0.032)) < 1e-4, "key land curve zoom (easeIO at t=0.2): got {:.6f}, want {:.6f}", sz, 1.0 - 0.032);
    });
    // 7. A drag landing (SETTLE) after a turn-carrying key landing (m_lsTurn stays set) runs on its own pos curve, not the stale m_lsFrom/m_lsT0
    rig([](SDesk& d, SFakeHost& h, CEngine& e, auto& run) {
        auto lastPos = [&] { double p = -1, t, z; for (auto it = d.log.rbegin(); it != d.log.rend(); ++it) if (it->rfind("set M ", 0) == 0 && std::sscanf(it->c_str(), "set M %lf %lf %lf", &p, &t, &z) == 3) break; return p; };
        h.heldKeys = {{40, 2}}, d.active["M"] = 2;
        e.workspaceActive(2, false); // 1 -> 2 turn, 650 ms
        run(600);
        CHECK(e.mode() == CEngine::ANIM, "settle after turn landing: turn still running at 600 ms: {}", e.state());
        h.heldKeys = {};
        e.keyReleased(40); // released at 600 of 650 ms: LANDSEG with m_lsTurn = true
        run(100);
        CHECK(e.active(), "settle after turn landing: still landing 100 ms later: {}", e.state());
        run(1400);
        d.btns = 1;
        e.beginDrag();
        run(800);
        e.dragTo(-150, 100);
        e.frame();
        const double p0 = lastPos();
        d.btns = 0;
        e.endDrag(); // SETTLE, 422.5 ms
        d.log.clear();
        d.t += 84.5; // t = 0.2: easeOut = 0.488
        e.frame();
        const double pm = lastPos();
        run(1500);
        const double p1 = lastPos(), exp = p0 + (p1 - p0) * 0.488;
        CHECK(std::abs(pm - exp) < 1e-3 && std::abs(p1 - p0) > 0.1, "settle after turn landing: pos {:.6f}, want {:.6f} (from {:.6f} to {:.6f})", pm, exp, p0, p1);
    });
}

int main() {
    specChecks();
    specWheelB();
    specWheelUnlimited();
    specRegressions();
    std::printf("spec checks: %d/%d ok\n", g_checks - g_fail, g_checks);
    return g_fail ? 1 : 0;
}
