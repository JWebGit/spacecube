// SpaceCube input (Input.hpp). BSD-3-Clause.
// MAP FOR THE NEXT READER. Everything the cube does with keys, buttons, pointer motion and the wheel is here.
// THE RULES (lean cube):
//   R1 closed cube: it opens on ANY workspace change (bind, script, dock, Alt+Tab) and by its own entries, which need
//      EXACTLY the option `mod` (default Alt) held and nothing else: mod+drag, mod+face key, mod+wheel (vertical or
//      horizontal), a held drag button (option drag_buttons, default left) + mod, a held face key + mod, mod during Hyprland's own window drag (carry). Other modifier combos stay
//      the user's / Omarchy's binds; the cube knows none of them, it only follows the workspace change they cause
//      ("no specific shortcuts").
//   R2 open cube: every key / click / scroll is the cube's (navigation: drag, wheel, face keys with any modifiers) or
//      nobody's (no bind, no app). Exceptions: pass_keys combos (Alt+Tab), releases of presses made before it opened
//      (they go where their press went), a window already in Hyprland's move drag, a file drag already held
//      (horizontal / disabled wheel included).
//   R3 the cube stays open exactly while something physically held keeps it (a face key, a drag button) or a turn
//      is still running; then it lands. Physically held = on a keyboard other than the input method's (userHolds).
//      The hold guard drops a key whose release never came (guardHolds).
//   R4 another program holding the keyboard (switcher, launcher: m_exclusiveKeyboardLSes) = the cube takes no input at all
//      (kbAway).
//   R5 no timers except kSteerStillMs (100 ms: a still-held number takes the steering back after the mouse / wheel
//      stood still). Everything else runs on events or once at loop idle (SIdleOnce / armIdle).
// WHERE (top to bottom): kbAway; open cubes + refocus; SIdleOnce; trigger (setTrigger: which input caused the next
// workspace change); hold guard; capture state machine IDLE/PENDING/PINNED/FOLLOW (drag_threshold read from
// Hyprland's binds:drag_threshold); modifiers (heldMods / exactGrab, one bitmask helper); face-key
// entry test (faceKeyModsOk); the drag rules G (dragButton = mod+press, dragKey = mod during a window drag, heldButtonKey
// = mod while the left button is held, dragNative = carry start, look() = edge detection); hooks: hkDropDrag (file drag held over the cube), seat gate hkSendKey / hkSendAxis / hkSendButton
// (nothing reaches an app while shown), hkMouseDown (lean gate for clicks), hkUnified (no focus-follows-mouse under a
// turning cube), hkChangeWs (every workspace change: same-workspace rule, carry), hkMoveToWs (a follow move carries the moved window), hkMove (pointer pinned while the hand
// turns the cube); steering (Steer, the 100 ms retake); goToFace / tryFaceKey / heldFaceKey; giveBackEatenMods; kbEdge;
// listeners onKey / onButton / onAxis (fixed order of steps per event: keys / buttons down and the trigger first, then
// the capture / drag part); init / exit.
#include "Input.hpp"
#include "Common.hpp"
#include "Hypr.hpp"
#include "Config.hpp"
#include "Glue.hpp"
#include <hyprland/src/Compositor.hpp>
#include <hyprland/src/event/EventBus.hpp>
#include <hyprland/src/output/Monitor.hpp>
#include <hyprland/src/workspace/HLWorkspace.hpp>
#include <hyprland/src/desktop/view/window/Window.hpp>
#include <hyprland/src/desktop/state/FocusState.hpp>
#include <hyprland/src/desktop/state/ViewHitTester.hpp>
#include <hyprland/src/state/MonitorState.hpp>
#include <hyprland/src/state/WorkspaceState.hpp>
#include <hyprland/src/state/WorkspaceQuery.hpp>
#include <hyprland/src/config/ConfigValue.hpp>
#include <hyprland/src/config/shared/actions/ConfigActions.hpp>
#include <hyprland/src/managers/SessionLockManager.hpp>
#include <hyprland/src/managers/SeatManager.hpp>
#include <hyprland/src/keybinds/Manager.hpp>
#include <hyprland/src/keybinds/InputState.hpp>
#include <hyprland/src/layout/LayoutManager.hpp>
#include <hyprland/src/managers/input/InputManager.hpp>
#include <hyprland/src/managers/fullscreen/FullscreenController.hpp>
#include <hyprland/src/render/decorations/DecorationPositioner.hpp>
#include <hyprland/src/devices/IKeyboard.hpp>
#include <xkbcommon/xkbcommon.h>
#include <hyprland/src/protocols/core/DataDevice.hpp>
#include <hyprland/src/protocols/InputMethodV2.hpp>
#include <hyprland/src/devices/IPointer.hpp>
#include <hyprland/src/pointer/PointerManager.hpp>
#include <hyprland/src/protocols/RelativePointer.hpp>
#include <hyprland/src/devices/Tablet.hpp>
#include <hyprland/src/devices/ITouch.hpp>
#include <hyprland/src/helpers/math/Math.hpp>
#include "InputGates.hpp"
#include <hyprland/src/layout/target/Target.hpp>
#include <hyprland/src/layout/supplementary/DragController.hpp>
#include <hyprland/src/desktop/rule/matchEngine/RegexMatchEngine.hpp>
#include <linux/input-event-codes.h>
#include <cmath>
#include <map>
#include <set>
#include <algorithm>
#include <vector>

using namespace SpaceCube;

namespace {
    bool                        g_ready = false;
    CHyprSignalListener         g_lKey, g_lBtn, g_lAxis, g_lSwipeBegin, g_lSwipeUpdate, g_lSwipeEnd, g_lPinchBegin, g_lPinchUpdate, g_lPinchEnd;
    SpaceCube::Gates::SGestureGate g_swipe, g_pinch; // touchpad swipes / pinches begun under an open cube (InputGates.hpp)

    bool locked() { // session lock: no cube input while the lock screen is up
        return g_pSessionLockManager && g_pSessionLockManager->isSessionLocked();
    }
    bool nativeMoveDrag() { // Hyprland's own window move drag (Super+drag, a title-bar drag)
        auto& dc = g_layoutManager->dragController();
        return dc && dc->target() && dc->mode() == MBIND_MOVE;
    }
    // KEYBOARD RULE (replaces ALL earlier Alt+Tab code: g_switcher.
    // isSwitcherKey, g_tabArm / "Tab keeps the cube open", the Alt give-back at Tab and the stuck-mode Tab path).
    // While another program holds the keyboard exclusively - a wlr layer with keyboard_interactivity = exclusive, which
    // Hyprland keeps in InputManager::m_exclusiveKeyboardLSes (LayerSurface.cpp:188 map, :385 commit, :230 unmap) - the cube
    // takes NO input: no face key, no grab, no wheel, no gate; keys / buttons / motion / wheel all go to Hyprland and
    // that program. Held input is dropped once when the keyboard goes (kbEdge). Workspace changes are still followed
    // (hkChangeWs has no kbAway check) and the cube still lands; a carry continues only until landing (cubeClosed).
    // When the keyboard comes back, the still-held buttons / face keys are read again (kbEdge, held-input rule).
    // WHY Hyprland's list and not a key: every switcher / launcher takes the keyboard this way (layer-shell switchers with exclusive keyboard focus, hyprshell, rofi, wofi, fuzzel, walker, Quickshell panels); a key list knew only Alt+Tab
    // and the Enter argument made any Tab rule inconsistent. WHY read on every use: it also holds BEFORE
    // entry (no Alt+drag / Alt+N / Alt+wheel opens a cube while the switcher is up) and can never get stuck (the old
    // g_switcher flag could).
    bool kbAway() {
        return g_pInputManager && !g_pInputManager->m_exclusiveKeyboardLSes.empty();
    }
    // ================= open cubes, refocus
    // WHY a flag set by the engine and not the drawn state: a turn's first frame is drawn at rest (zoom 0 at t = 0),
    // so the drawn state alone would let that first key through.
    std::set<std::string> g_open;
    bool                  g_ffmPending = false;
    bool                  cubeShown(const PHLMONITOR& m) { // engine has marked this monitor open (g_open), not just drawn zoom>0
        return m && g_open.contains(m->m_name);
    }
    bool anyShown() { // any monitor's cube is open; only the held number's 100 ms takeback clock uses this
        if (g_open.empty())
            return false; // the common case (nothing open) costs one size check per input event
        for (auto const& m : State::monitorState()->monitors())
            if (cubeShown(m))
                return true;
        return false;
    }
    bool shownAtPointer() {
        if (g_open.empty())
            return false; // runs on every pointer motion: no coordinate lookups while nothing is open
        const auto p = g_pInputManager->getMouseCoordsInternal();
        for (auto const& m : State::monitorState()->monitors())
            if (m && m->logicalBox().containsPoint(p) && cubeShown(m))
                return true;
        return false;
    }
    // per screen: the cube
    // blocks input only on its own screen; mouse input where the pointer is, keys where the focus is. WHY: with anyShown() a cube
    // turning on screen 2 (a program switched it) blocked typing, clicking and scrolling on screen 1.
    PHLMONITOR pointerMon() {
        return State::monitorState()->query().vec(g_pInputManager->getMouseCoordsInternal()).run();
    }
    PHLMONITOR pointerOrFocused() {
        auto pm = pointerMon();
        return pm ? pm : Desktop::focusState()->monitor();
    }
    bool shownAtFocus() {
        return !g_open.empty() && cubeShown(Desktop::focusState()->monitor());
    }
    int refocusCb(void*) { // the held-back pointer focus, once nothing spins under it
        if (!g_ffmPending || shownAtPointer())
            return 0;
        g_ffmPending = false;
        g_pInputManager->simulateMouseMovement();
        return 0;
    }
    // (replaces the 1 ms timers): run fn once when the event loop has drained the events it is
    // dispatching now (a wl idle source). Same "after this dispatch" order as the old 1 ms timer, without a wall-clock
    // delay. Arming again before it ran is a no-op (one run per slot per loop turn); exit() removes a pending one.
    struct SIdleOnce {
        wl_event_source* src = nullptr;
        void (*fn)()         = nullptr;
    };
    SIdleOnce g_idleRefocus, g_idleLook, g_idleRelease, g_idleKeyDrag, g_idleKb, g_idleTrig, g_idleRetake; // + key-drag forget, keyboard rule; + trigger; + kbBack retake
    void armIdle(SIdleOnce& slot, void (*fn)()) {
        if (slot.src || !g_pCompositor || !g_pCompositor->m_wlEventLoop)
            return;
        slot.fn  = fn;
        slot.src = wl_event_loop_add_idle(g_pCompositor->m_wlEventLoop, [](void* d) {
            auto* sl = (SIdleOnce*)d;
            sl->src  = nullptr; // libwayland frees an idle source after it ran
            sl->fn();
        }, &slot);
    }
    void dropIdle(SIdleOnce& slot) {
        if (slot.src)
            wl_event_source_remove(slot.src);
        slot.src = nullptr;
    }
    // Apply the pointer focus we held back while the cube spun under it (refocusCb), on the next idle.
    void scheduleRefocus() {
        if (!g_ffmPending)
            return;
        armIdle(g_idleRefocus, [] { refocusCb(nullptr); }); // not from inside a render / dispatch
    }

    // ================= trigger
    // (nothing is remembered per key): the trigger no longer gives any key a face; a held face key always counts for
    // its own face (Engine::captureKeyHolds reads only heldFaceKeys). The trigger is kept only for same.lua (changeWs):
    // a same-workspace request counts only while the key / button press that caused it is `fresh` (until the loop goes
    // idle after the press); a key stops being the trigger on its release, a button at idle.
    std::set<uint32_t> g_keysDown, g_btnsDown; // key codes evdev + 8 / evdev button codes
    // press order; "the last pressed steers", when each key in g_keysDown went down (a
    // counter), so "the newest held key" is the one pressed last, not the one with the highest key code (std::set order: 3
    // always beat 5)
    std::map<uint32_t, uint64_t> g_keySeq;
    uint64_t                     g_keySeqN = 0;
    std::vector<uint32_t> keysByPress() { // g_keysDown, oldest press first
        std::vector<uint32_t> v(g_keysDown.begin(), g_keysDown.end());
        std::stable_sort(v.begin(), v.end(), [](uint32_t a, uint32_t b) { return g_keySeq[a] < g_keySeq[b]; });
        return v;
    }
    int                g_trigKind = 0;         // 0 none, 1 key, 2 button
    uint32_t           g_trigCode = 0;
    bool               g_trigFresh = false;
    void dropPending();
    bool userHolds(uint32_t evdev); // the ONE test for "physically held" (defined with the listeners below)
    // Remember the key/button that last navigated (kind 1=key, 2=button) until it is released or replaced.
    void setTrigger(int kind, uint32_t code) {
        g_trigKind = kind, g_trigCode = code, g_trigFresh = true;
        // Next loop idle: the press is no longer "fresh" (a same-workspace request counts only from the press being
        // handled now), and a button stops being the trigger: the shared SIdleOnce helper.
        armIdle(g_idleTrig, [] {
            g_trigFresh = false;
            if (g_trigKind == 2)
                g_trigKind = 0;
        });
    }

    // ================= hold guard (always on).
    // WHAT: at the start of every key / button / wheel event, a key we still count as held (g_keysDown) that the user no
    // longer physically holds (userHolds: the keyboards' own pressed lists, the input method's virtual keyboard excluded)
    // is released as if its release had come. WHY: a release Hyprland never delivered (keyboard unplugged, a grab
    // elsewhere) would otherwise keep the cube open until that key is pressed again; the lean rule is "only what is
    // physically held keeps the cube open". Same definition of "held" as the echo filter in onKey (before it also
    // asked fcitx5's virtual keyboard, so a key stuck there could hold). also one idle step after a keyboard's
    // destroy (watchKeyboards). NOT on pointer motion: with the
    // destroy re-check no real case is left that only motion catches (a removed keyboard always sends destroy; a keyboard
    // still present updates its own pressed list, which is what userHolds reads, before any event). The gap left: a wireless keyboard that loses its link while
    // its receiver stays plugged (the kernel still reports the key down). `except` = the key of the event being handled.
    // an unplugged keyboard does not close the cube while the left (drag) button is held: only keys
    // are released here; the button keeps holding.
    std::set<uint32_t> g_eatKeys;                      // evdev codes of presses the capture took (their release is ours too)
    std::set<uint32_t> g_keysBlocked, g_btnBlocked;    // seat gate: presses made while open never reach an app, nor their releases
    std::set<uint32_t> g_keysGated, g_btnSwallowed;    // lean gate: presses cancelled before Hyprland's binds, and so their releases
    std::set<uint32_t> g_givenBack;                    // eaten modifiers given back to Hyprland whose release still goes to the seat

    void guardHolds(uint32_t except) {
        // Prune keys from unplugged keyboards even while closed (else a ghost face key sticks the next
        // cube open forever) and drop their gated/eaten/given-back/blocked entries (else later releases on another
        // keyboard are swallowed).
        if (g_keysDown.empty())
            return;
        std::vector<uint32_t> gone;
        for (auto k : g_keysDown)
            if (k != except && !userHolds(k - 8))
                gone.push_back(k);
        for (auto k : gone) {
            g_keysDown.erase(k);
            g_keySeq.erase(k);
            g_keysGated.erase(k - 8);
            g_eatKeys.erase(k - 8);
            g_givenBack.erase(k - 8);
            g_keysBlocked.erase(k - 8);
            if (g_trigKind == 1 && g_trigCode == k)
                g_trigKind = 0;
            if (!g_open.empty())
                Glue::keyReleased((int)k);
        }
    }
    // A keyboard that is unplugged holds nothing open: a keyboard that goes away without sending its releases (a killed virtual keyboard, a
    // client dying mid-hold) no longer keeps the cube open until the next key / click / wheel. WHAT: every keyboard's own
    // destroy signal re-runs the hold guard ONE IDLE STEP later (armIdle: an event, no timer). WHY the idle step:
    // Hyprland drops the keyboard from m_keyboards (what userHolds reads) in its own destroy listener, which may run after
    // ours. Keyboards are watched from onKey, BEFORE its echo filter. WHY before: a second keyboard whose first press is a
    // key already held on another one is an "echo" there; watched only after the filter, its unplug kept the cube open.
    // The left button keeps holding: the guard releases keys only.
    SIdleOnce g_idleKbGone;
    std::vector<std::pair<WP<IKeyboard>, CHyprSignalListener>> g_lKbs;
    void watchKeyboards() {
        std::erase_if(g_lKbs, [](auto& p) { return p.first.expired(); });
        if (!g_pInputManager)
            return;
        for (auto const& kb : g_pInputManager->m_keyboards)
            if (kb && std::none_of(g_lKbs.begin(), g_lKbs.end(), [&](auto& p) { return p.first.lock() == kb; }))
                g_lKbs.emplace_back(kb, kb->m_events.destroy.listen([] { armIdle(g_idleKbGone, [] { guardHolds(0); }); }));
    }

    // ================= capture: the hand's relative motion while the pointer stays put
    enum eState { IDLE, PENDING, PINNED, FOLLOW } g_state = IDLE;
    bool                   g_inDispatch = false, g_startedInDispatch = false;
    double                 g_threshold = 0;
    Vector2D               g_acc;
    IPointer::SButtonEvent g_press;
    uint32_t               g_takenBtn = 0; // 0 = none (evdev code)
    bool                   g_wasDrag = false;

    // Last input that actually navigated the cube. Mouse ownership is MOTION, not a stale button.
    enum class Steer { None, Mouse, Number, Wheel, External };
    Steer    g_steer = Steer::None;
    // value120 units of a part-notch carried between axis events (hi-res / free-spin wheels, touchpads).
    // no 500 ms pause any more; the part-notch is dropped only on events: a reversal
    // (wheelSteps), a finger lift / scroll stop (onAxis), another input taking over (takeSteer, and an external
    // workspace switch: releaseHandAfterExternalWs) and the cube closing (takeSteer None). NOT on letting go of Alt:
    // once in the cube, Alt can be released and the cube still turns; no Alt-release code clears it.
    double   g_wheelAcc = 0;
    bool     g_inWheelStep = false; // inside wheelSteps' own (synchronous) workspace switches: not an external steer
    // every change of steering goes through here: anything but the wheel (a number, the mouse, an external switch,
    // None = the cube closed) ends the wheel's scroll, so its part-notch goes with it
    void takeSteer(Steer s) {
        if (s != Steer::Wheel)
            g_wheelAcc = 0;
        g_steer = s;
    }
    bool     g_carrySession = false; // one carry identity until the cube finally closes
    // The monitor whose cube the carry entered (with two cubes, carrying ends when its own cube lands): when THAT cube
    // lands the carry ends, even if the other screen's cube is still open.
    std::string g_carryMon;
    PHLWINDOWREF g_carryWin;
    bool         g_carryPicked = false; // the session's window was picked (it may have closed since)
    bool     g_inCarryFollow = false; // followCarryTo's own move must not follow again

    // The window a carry should take: the window in Hyprland's move drag, else none.
    // one window at most, the one in your hand when you entered (rememberCarryWindow: once per session).
    // ("only windows which are currently dragged"): no fall-back to the focused
    // window any more (the follow-move carry sets g_carryWin itself). WHERE it mattered: followCarryTo's rememberCarryWindow
    // (no drag) in a carry session that has no window picked yet; there the old code took the focused window.
    // No other window moves because of this rule.
    PHLWINDOW pickCarryWindow() {
        return g_layoutManager && nativeMoveDrag() ? g_layoutManager->dragController()->target()->window() : nullptr;
    }
    // the window that was in Hyprland's move drag when the key being handled now was pressed (onKey).
    // empty again once that key event is done (g_idleKeyDrag). hkChangeWs carries it.
    PHLWINDOWREF g_keyDragWin;
    // WHY once per session: the carry is the window in hand when the cube was entered. If it closes mid-carry, the
    // window that gets the focus next must not become a new carry (a mouse grab inside a carry stamps the session again).
    void rememberCarryWindow() {
        if (g_carryPicked)
            return;
        if (auto w = pickCarryWindow())
            g_carryWin = w, g_carryPicked = true;
    }
    // WHY: a carried window that closed or was parked on a special workspace by itself (a script) is no longer carried:
    // the next turn must not pull it back out.
    PHLWINDOW liveCarry() {
        auto w = g_carryWin.lock();
        return w && w->mapped() && !(w->m_workspace && Hypr::wsSpecial(w->m_workspace)) ? w : nullptr;
    }
    // workspace id, created on the focused monitor if it does not exist yet (null without a focused monitor)
    PHLWORKSPACE wsOrCreate(int id) {
        if (auto ws = Hypr::wsFind(id))
            return ws;
        const auto M = Desktop::focusState()->monitor();
        return Hypr::wsCreate(id, M);
    }
    // Move the remembered carry window onto workspace id without starting a new native drag (logical follow).
    // no snapshot or restore: going away and back is Hyprland's normal behaviour, and the lift
    // on the starting face stays as you entered.
    void followCarryTo(int id) {
        if (!g_carrySession || g_inCarryFollow || nativeMoveDrag() || id < 1)
            return;
        rememberCarryWindow();
        auto w = liveCarry();
        if (!w)
            return;
        if (w->m_workspace && (int)Hypr::wsNum(w->m_workspace) == id)
            return;
        const auto fm = Desktop::focusState()->monitor();
        if (!fm)
            return;
        // a workspace that does not exist yet would be made on the focused screen; if that is not the carry's screen
        // (the focus jumped mid-carry) the move below is refused anyway, so it is not made at all (it would stay unready)
        if (!g_carryMon.empty() && fm->m_name != g_carryMon && !Hypr::wsFind(id))
            return;
        const auto ws = wsOrCreate(id);
        if (!ws)
            return;
        // a carried window stays in the cube it entered; a workspace change on another screen does not take it along
        if (w->m_workspace && w->m_workspace->m_monitor.lock() != ws->m_monitor.lock())
            return;
        // also when that screen steals the focus
        if (const auto wm = ws->m_monitor.lock(); !g_carryMon.empty() && (!wm || wm->m_name != g_carryMon))
            return;
        g_inCarryFollow = true;
        // not silent - Hyprland's own move-and-follow (moveToWorkspace, silent = false), so the
        // carried window is focused on its face and still focused after landing (the silent move left it without focus)
        (void)::Config::Actions::moveToWorkspace(ws, false, w);
        ws->ready(); // after the move, as Hyprland's own moveToWorkspace string action does (a no-op for an existing workspace)
        g_inCarryFollow = false;
    }

    // ================= modifiers (ONE bitmask implementation; the drag.lua string port mods() / isGrabMod /
    // modOfKey / heldGrab and its key set g_modKeys are gone). grabModMask = option `mod` parsed by Config (any spelling).
    uint32_t grabModMask() {
        return Opts::get().mod_mask;
    }
    bool canGo(int n);
    bool faceKeyHeld() { // only a face key that can navigate here (canGo) counts as held
        // ... or one an open cube already holds (the focus may have moved to a screen without that
        // face meanwhile: the key still holds its own cube, so its 100 ms takeback must still run).
        for (auto k : g_keysDown)
            if (canGo(Opts::faceOfEvdev((uint32_t)(k - 8))) || Glue::heldByOther("", (int)k))
                return true;
        return false;
    }
    // ("a variable, not a hard coded thing, the left click, just like the face bindings"): the
    // cube's drag button is the option drag_buttons (default mouse:272 = left; Config parses it into drag_btns). Every
    // place that meant "the left button" (rawmotion filter {272}, held button + mod, the motion takeover, what holds the
    // open cube, the re-read when the keyboard comes back) asks these two. Other buttons do nothing in the cube: no entry,
    // no hold, no drag (the seat / lean gates still keep their press from apps and binds while it is shown). Not for
    // Hyprland's own window drag (carry): that is Hyprland's bind and button; the cube only takes the window along.
    bool isDragBtn(uint32_t b) {
        const auto& v = Opts::get().drag_btns;
        return std::find(v.begin(), v.end(), b) != v.end();
    }
    bool dragBtnHeld() { // a configured drag button is held now (g_btnsDown: every button press / release seen, also while kbAway)
        if (g_btnsDown.empty())
            return false; // the common case (nothing held) reads no option
        return std::any_of(g_btnsDown.begin(), g_btnsDown.end(), isDragBtn);
    }
    uint32_t modBit(uint32_t k) { // evdev modifier key -> its ::Input::HL_MODIFIER_* bit, 0 = not a modifier key
        switch (k) {
            case KEY_LEFTALT: case KEY_RIGHTALT: return (uint32_t)::Input::HL_MODIFIER_ALT;
            case KEY_LEFTMETA: case KEY_RIGHTMETA: return (uint32_t)::Input::HL_MODIFIER_META;
            case KEY_LEFTCTRL: case KEY_RIGHTCTRL: return (uint32_t)::Input::HL_MODIFIER_CTRL;
            case KEY_LEFTSHIFT: case KEY_RIGHTSHIFT: return (uint32_t)::Input::HL_MODIFIER_SHIFT;
            default: return 0;
        }
    }
    bool isMod(uint32_t k) { // evdev codes of the modifier keys (used when deciding a grab vs a click)
        return modBit(k) != 0;
    }
    // The modifiers the user physically holds now (::Input::HL_MODIFIER_* bits): a modifier key down on a keyboard other than the
    // input method's own (userHolds, the same test as for every key). WHY not Hyprland's merged mask
    // getModsFromAllKBs: a keyboard that missed a release can keep a bit there.
    // AltGr: WHICH modifier a modifier key is comes from that keyboard's own layout, in its current layout
    // group, as Hyprland's binds see it: on a German layout the right Alt key is AltGr (Mod5, ISO_Level3_Shift), not Alt,
    // so AltGr+7 ("{") is typed and never enters the cube. A scratch xkb state on the keyboard's keymap with only this
    // key down. WHY not the keyboard's live state: Hyprland emits the key event before it updates that state
    // (Keyboard.cpp), and the key may be held on another keyboard. No keymap: the key-code table (modBit).
    // WHY one scratch state per keyboard, kept: every key, button and wheel event asks this for up to 8 modifier keys, and a
    // fresh xkb_state each time was a heap allocation per key and keyboard. The kept state holds a reference to its keymap,
    // so that keymap's address cannot be reused while kept: a new keymap (config reload, layout change) is a different
    // pointer and the state is made again. A gone keyboard's state is freed on the next call, all of them on unload.
    // Each use sets every modifier and the layout first and lets the key go after, so the answer is the fresh state's.
    struct SKbScratch {
        WP<IKeyboard> kb;
        xkb_state*    st = nullptr;
    };
    std::vector<SKbScratch> g_kbScratch;
    xkb_state*              scratchFor(const SP<IKeyboard>& kb) {
        std::erase_if(g_kbScratch, [&](const SKbScratch& e) {
            const auto k    = e.kb.lock();
            const bool drop = !k || (k == kb && xkb_state_get_keymap(e.st) != kb->m_xkbKeymap);
            if (drop)
                xkb_state_unref(e.st);
            return drop;
        });
        for (auto const& e : g_kbScratch)
            if (e.kb.lock() == kb)
                return e.st;
        xkb_state* st = xkb_state_new(kb->m_xkbKeymap);
        if (st)
            g_kbScratch.push_back({kb, st});
        return st;
    }
    uint32_t kbKeyMods(const SP<IKeyboard>& kb, uint32_t evdev) {
        if (!kb || !kb->m_xkbKeymap)
            return modBit(evdev);
        xkb_state* st = scratchFor(kb);
        if (!st)
            return modBit(evdev);
        xkb_state_update_mask(st, 0, 0, 0, 0, 0, kb->m_xkbState ? xkb_state_serialize_layout(kb->m_xkbState, XKB_STATE_LAYOUT_EFFECTIVE) : 0);
        xkb_state_update_key(st, evdev + 8, XKB_KEY_DOWN);
        const xkb_mod_mask_t mm = xkb_state_serialize_mods(st, XKB_STATE_MODS_DEPRESSED);
        xkb_state_update_key(st, evdev + 8, XKB_KEY_UP);
        uint32_t m = 0;
        for (size_t i = 0; i < kb->m_modIndexes.size(); ++i)
            if (kb->m_modIndexes[i] != XKB_MOD_INVALID && (mm & (1u << kb->m_modIndexes[i])))
                m |= 1u << i; // IKeyboard::getModifiers: index i = HL_MODIFIER bit i
        return m;
    }
    // the modifiers key evdev gives: on the keyboards that hold it now; not held (its release): on any keyboard
    uint32_t keyMods(uint32_t evdev) {
        if (!g_pInputManager)
            return modBit(evdev);
        uint32_t any = 0, held = 0;
        bool     seen = false;
        for (auto const& kb : g_pInputManager->m_keyboards) {
            if (!kb || (kb->isVirtual() && g_pInputManager->shouldIgnoreVirtualKeyboard(kb)))
                continue;
            const uint32_t m = kbKeyMods(kb, evdev);
            any |= m;
            if (kb->getPressed(evdev))
                held |= m, seen = true;
        }
        return seen ? held : (any ? any : modBit(evdev));
    }
    uint32_t heldMods() {
        uint32_t m = 0;
        for (uint32_t k : {KEY_LEFTALT, KEY_RIGHTALT, KEY_LEFTMETA, KEY_RIGHTMETA, KEY_LEFTCTRL, KEY_RIGHTCTRL, KEY_LEFTSHIFT, KEY_RIGHTSHIFT})
            if (userHolds(k))
                m |= keyMods(k) & ~(uint32_t)(::Input::HL_MODIFIER_CAPS | ::Input::HL_MODIFIER_MOD2);
        return m;
    }
    // Closed-cube entry needs EXACTLY the mod (Alt+drag, Alt+N, Alt+wheel, held button / number + Alt): with another
    // modifier the combo is the user's / Omarchy's bind (e.g. Super+Alt+wheel = Omarchy "next window in group"); the cube
    // knows none of them. for Alt+N, for the wheel (before: Alt + anything + wheel entered).
    bool exactGrab() {
        return heldMods() == grabModMask();
    }
    bool isGrabModKey(uint32_t evdev) { // this modifier key is part of `mod` (on its keyboard's layout)
        return isMod(evdev) && (keyMods(evdev) & grabModMask()) != 0;
    }
    // (generalises "Super is ignored next to Alt during a Super-drag"): the modifiers that were
    // held when Hyprland's window drag began belong to that drag's own bind (Omarchy: SUPER + mouse:272) and are ignored
    // for an entry during it. Recorded at every button press (g_pressMods) and taken over when the drag starts (look()).
    uint32_t g_pressMods = 0, g_dragMods = 0;
    // Hyprland's merged modifier mask without Caps / NumLock. Used only where Hyprland's own view counts: pass_keys
    // combos (matched like Hyprland matches a bind) and the m_pressedKeys records of given-back modifiers.
    uint32_t kbMods() {
        if (!g_pInputManager)
            return 0;
        return (uint32_t)g_pInputManager->getModsFromAllKBs() & ~(uint32_t)(::Input::HL_MODIFIER_CAPS | ::Input::HL_MODIFIER_MOD2);
    }
    // Face-key modifiers on a CLOSED cube (entry): exactly the grab mod (Alt) is required. With extra modifiers the key
    // is the user's own bind; the cube only sees the workspace change it causes.
    // an OPEN cube no longer asks (tryFaceKey).
    bool faceKeyModsOk() {
        if (!g_pInputManager)
            return false;
        const uint32_t grab = grabModMask();
        uint32_t       mods = heldMods();
        if (nativeMoveDrag())
            mods &= ~(g_dragMods & ~grab); // the drag's own modifiers (Super of a Super-drag) do not count
        // (same result as the old "rest / hasGrab / hasShift" form: exactly the mod)
        // (removes the exception "a window in hand: a bare number enters too"): only the
        // entry mod enters, window in hand or not. WHY: a number without Alt is the app's or the user's bind; dragging a
        // window must not turn it into a cube key. A bare number (or Super+N) during a drag goes to the app / the user's
        // bind like without a drag; if that changes the workspace, the cube opens as for any other change.
        // Alt+3 during the drag enters the cube and carries the window, unchanged.
        return mods == grab;
    }
    std::string carryMonNow(); // (after the hand G)
    void stampCarrySession(const std::string& mon = {}) {
        if (!g_carrySession) {
            g_carrySession = true;
            // use the caller's cube monitor when known so another screen's active hand never steals g_carryMon.
            g_carryMon     = !mon.empty() ? mon : carryMonNow();
        }
        rememberCarryWindow();
    }
    // A non-mouse steer (number, wheel, external) takes over: drop PINNED so the pointer can travel.
    void unpinToFollow(Steer why) {
        if (why != Steer::None)
            takeSteer(why);
        if (g_state == PENDING && g_takenBtn) {
            dropPending(); // a number / wheel / external switch turned the cube: the press was the cube's
            return;
        }
        if (g_state == PINNED)
            g_state = FOLLOW; // keep G / begun: next mouse motion reacquires without Alt
    }

    // ================= the drag rules: the hand G
    struct SHand {
        std::string mon; // the engine's monitor (looked up on use: a removed monitor's engine is gone)
        bool        begun = false, carry = false;
        double      dx = 0, dy = 0;
    } G;
    bool     g_handSet = false;
    std::string carryMonNow() { // the cube a carry enters: the hand's, else the focused monitor's (a follow move focuses its target)
        if (g_handSet)
            return G.mon;
        // a window in Hyprland's move drag belongs to ITS screen's cube, not to the
        // screen a script focused.
        if (const auto w = pickCarryWindow(); w && w->m_monitor.lock())
            return w->m_monitor->m_name;
        const auto FM = Desktop::focusState()->monitor();
        return FM ? FM->m_name : std::string{};
    }
    CEngine* handEngine() { // the engine this pointer hand is turning, or null if no hand is set
        return g_handSet ? Glue::engine(G.mon, false) : nullptr;
    }
    void dragBegin() { // first real motion of a grab: mouse owns steering and the engine starts a drag (maybe a carry)
        G.begun = true;
        if (const auto hm = Glue::monByName(G.mon); hm && Desktop::focusState()->monitor() != hm)
            Desktop::focusState()->rawMonitorFocus(hm); // keep Hyprland's changeWorkspace from warping the pointer off G.mon
        takeSteer(Steer::Mouse);
        if (G.carry)
            stampCarrySession(G.mon); // a native carry is the window in hand only once the hand really moved
        if (auto* c = handEngine())
            c->beginDrag();
    }
    void dragStopped() {
        CEngine*   c     = handEngine();
        const bool begun = G.begun;
        G = {}, g_handSet = false;
        if (c && begun)
            c->endDrag();
    }
    void dragDelta(Vector2D d) {
        if (!g_handSet)
            return;
        if (!G.begun)
            dragBegin(); // past the threshold: the first delta is the way so far
        G.dx += d.x, G.dy += d.y;
        if (auto* c = handEngine())
            c->dragTo(G.dx, G.dy); // same cube navigation with or without a carried window (tilt is not a separate carry mode)
    }

    void stop() { // end the current capture and tell the engine the drag stopped (mouse-up / last key up)
        if (g_state == IDLE)
            return;
        g_state    = IDLE;
        g_takenBtn = 0;
        dragStopped();
    }
    // capture{threshold}: false while locked or a capture runs. The pointer
    // is pinned (the hand only turns the cube); with a threshold the press waits for that much motion (PENDING).
    // a drag press passes Hyprland's own binds:drag_threshold (default 0: the first real motion opens; a press
    // with zero motion never does); a grab without a threshold (nullopt) is pinned at once
    WP<CWLSurfaceResource> g_pressSurf;
    bool capture(std::optional<double> threshold) {
        if (g_state != IDLE || locked())
            return false;
        g_threshold = threshold.value_or(0), g_takenBtn = 0, g_acc = {};
        if (g_inDispatch)
            g_startedInDispatch = true; // the listener takes the event and its release
        g_state = threshold ? PENDING : PINNED;
        if (threshold) // the window the withheld press was for
            g_pressSurf = g_pSeatManager->m_state.pointerFocus;
        return true;
    }
    double dragThreshold() { // Hyprland's binds:drag_threshold (px), the same rule as its mouse binds
        static auto PDRAG = CConfigValue<::Config::INTEGER>("binds:drag_threshold");
        return std::max<double>(0, *PDRAG);
    }
    // (build it): `at` = the cube to grab (the one shown under the pointer), else the focused one
    bool takeHand(bool carry, CEngine* at = nullptr) { // G = { c = focusedCube(), carry }
        auto* c = at ? at : Glue::focused();
        if (!c)
            return false;
        if (g_carrySession)
            carry = true;
        G = {.mon = c->monitor(), .carry = carry}, g_handSet = true; // a carry is stamped on the first real motion (dragBegin)
        return true;
    }
    // monitor M shows no ring workspace (1..64)
    bool excluded(const PHLMONITOR& M) {
        const auto ws = M ? M->m_activeWorkspace : nullptr;
        // the ring reaches 64; counted from this monitor's first workspace (Glue::faceOf)
        return !ws || Hypr::wsSpecial(ws) || Glue::faceOf(M->m_name, Hypr::wsNum(ws)) > kMaxFaces;
    }
    // A press on a window's reserved decoration (title bar, reserved extents) is left to
    // Hyprland and whoever owns that decoration: they start the native move drag, then
    // startNativeCarry can take over. Hit-test uses Hyprland's reserved extents and stack
    // (floating first). The reserved *size* comes from the window's own reserved / decoration
    // extents, not from another plugin's config. INPUT_EXTENTS includes the decoration
    // input region, so a body-vs-reserved windowAt comparison is not enough.
    bool onReservedDeco(const PHLMONITOR& M) {
        const auto ws = M ? M->m_activeWorkspace : nullptr;
        if (!ws)
            return false;
        const auto              p = g_pInputManager->getMouseCoordsInternal();
        Desktop::CViewHitTester hit{*Desktop::viewState()};
        const auto              w = hit.windowAt(p, Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS | Desktop::View::ALLOW_FLOATING);
        if (!w || !w->mapped() || !w->m_workspace || Hypr::wsNum(w->m_workspace) != Hypr::wsNum(ws) || w->isHidden() ||
            (uint8_t)Fullscreen::controller()->getFullscreenModes(w).internal != 0)
            return false;
        SBoxExtents ext = w->getFullWindowReservedArea();
        if (g_pDecorationPositioner)
            ext.addExtents(g_pDecorationPositioner->getWindowDecorationReserved(w));
        const double L = ext.topLeft.x, T = ext.topLeft.y, R = ext.bottomRight.x, B = ext.bottomRight.y;
        if (T <= 0 && L <= 0 && R <= 0 && B <= 0)
            return false;
        const auto pa = w->position(Desktop::View::IGeometric::GEOMETRIC_GOAL);
        const auto ps = w->size(Desktop::View::IGeometric::GEOMETRIC_GOAL);
        const double ax = pa.x, ay = pa.y, sx = ps.x, sy = ps.y;
        const bool inOuter = p.x >= ax - L && p.x < ax + sx + R && p.y >= ay - T && p.y < ay + sy + B;
        const bool inBody  = p.x >= ax && p.x < ax + sx && p.y >= ay && p.y < ay + sy;
        return inOuter && !inBody;
    }
    // Per-app exclusion for mod+drag (Alt+drag is Photoshop's / Krita's / Blender's / an editor's
    // own gesture). Option exclude: one regex in Hyprland's windowrule syntax (match:class), matched by Hyprland's own
    // matcher (CRegexMatchEngine: RE2 full match, "negative:" prefix), against the class of the window under the pointer
    // at the press (`hyprctl clients` shows it). WHY class + regex: AltSnap/AltDrag blacklist by process / window class,
    // easystroke by application, KWin and mutter have only a global modifier (no per-app); a Hyprland user already
    // writes these regexes for windowrules. WHY at the press: that is the window the press would go to; no state, no
    // events. An open cube, a window already in Hyprland's drag and the carry (Alt during a Super-drag) are not the app's
    // input. (below) turns every closed-cube entry off over such a window, not only the Alt+drag grab. Invalid regex = RE2 logs it, nothing
    // matches.
    // An empty exclude is off.
    // ("over an excluded app the cube should not exist for Alt"): over a matching window EVERY
    // cube-own entry of a CLOSED cube is off - mod+drag (dragButton), mod+face key (tryFaceKey), mod+wheel (onAxis) and
    // mod pressed with the button already held (heldButtonKey), with whatever mod / face_keys the config maps. The key or notch
    // goes to Hyprland's binds and the app exactly as without the plugin. WHY all of them: those apps use Alt+number /
    // Alt+wheel / Alt+drag themselves (Firefox Alt+1..9, Blender / GIMP Alt+wheel). Still the cube's: an open cube (its
    // keys are the cube's wherever the pointer is), any workspace change from a shortcut or script (opens the cube as
    // always), Hyprland's own window drag and its carry (Alt during a Super-drag: the app gets no input there anyway).
    // WHY the pointer window, also for keys: it is the app the user points at (AltSnap's rule); checked at the press.
    // A remapped face key / mod is excluded the same way; a shortcut (Super+3) over the excluded app still opens the cube.
    // the compiled exclude regex, rebuilt when the option changes; freed on unload (Input::exit)
    std::string                                         s_rx;
    std::unique_ptr<Desktop::Rule::CRegexMatchEngine> s_m;
    bool appExcluded() {
        const std::string& rx = Opts::get().exclude;
        if (rx.empty())
            return false;
        if (!s_m || s_rx != rx)
            s_m = std::make_unique<Desktop::Rule::CRegexMatchEngine>(rx), s_rx = rx;
        Desktop::CViewHitTester hit{*Desktop::viewState()};
        const auto              w = hit.windowAt(g_pInputManager->getMouseCoordsInternal(), Desktop::View::RESERVED_EXTENTS | Desktop::View::INPUT_EXTENTS | Desktop::View::ALLOW_FLOATING);
        if (!w || !s_m->match(w->metadata().appID()))
            return false;
        return true;
    }
    // The drag button handling (option drag_buttons, default left).
    void dragButton() {
        if (g_state != IDLE || nativeMoveDrag())
            return;
        const auto pm = State::monitorState()->query().vec(g_pInputManager->getMouseCoordsInternal()).run();
        auto*      pc = pm ? Glue::engine(pm->m_name, false) : nullptr;
        if (pc && pc->active()) { // spinning at the pointer: grab at once
            // grab THAT cube, not the focused monitor's (the pointer can rest on a shown cube of an
            // unfocused screen: hkUnified holds focus-follows-mouse back there). The screen under the pointer gets the focus first:
            // Hyprland's changeWorkspace warps the pointer to the middle when the workspace's monitor is not the focused one
            // (ConfigActions.cpp:963-972).
            if (Desktop::focusState()->monitor() != pm)
                Desktop::focusState()->rawMonitorFocus(pm);
            auto* c = pc;
            if (c && capture(std::nullopt) && takeHand(false, pc)) {
                dragBegin();
                if (auto* h = handEngine())
                    h->dragTo(0, 0);
            }
        } else if (const auto M = pm ? pm : Desktop::focusState()->monitor(); !locked() && exactGrab() && !excluded(M) && !onReservedDeco(M) && !appExcluded()) {
            // The press is withheld (the app must not see the start of a drag that becomes a cube turn). If it never moves
            // past binds:drag_threshold it was a click: replayClick hands press + release to the surface under the pointer
            // (replay="app"), straight to the seat so no mouse bind runs a second time.
            // A closed-cube mouse drag targets the screen under the pointer.
            auto* c = Glue::liveMon(M) ? Glue::engine(M->m_name, true) : nullptr;
            if (c && capture(dragThreshold()))
                takeHand(false, c);
        }
    }
    // Start a cube carry from Hyprland's native move drag (Alt pressed mid-drag, or Alt already held).
    // ("it should behave exactly like Alt+drag without a window does, just that the window goes along"):
    // the very same trigger as Alt+drag on the desktop (dragButton): capture(dragThreshold()) + takeHand. The press
    // only arms the hand; the cube opens on the first motion past binds:drag_threshold (hkMove -> dragDelta -> dragBegin),
    // exactly when Alt+drag opens it. The only difference is carry = true: the window goes along (dragBegin stamps
    // the carry session, hkChangeWs moves the window with each face). A release before that: no cube, no carry.
    bool startNativeCarry() {
        if (locked())
            return false;
        const auto w = pickCarryWindow();
        const auto M = (w && w->m_monitor.lock()) ? w->m_monitor.lock() : pointerOrFocused();
        auto*      c = Glue::liveMon(M) ? Glue::engine(M->m_name, true) : nullptr;
        return c && capture(dragThreshold()) && takeHand(true, c); // the grab key is taken with its release
    }
    // Alt during Super+drag carries
    void dragKey(uint32_t code) {
        if (!isGrabModKey(code - 8) || g_state != IDLE || !nativeMoveDrag())
            return;
        startNativeCarry();
    }
    // letting go of Alt while the button is still down keeps the entry armed (capture() runs to the
    // threshold; nothing here ends it on Alt's release).
    // ("Alt with the button already down is Alt+drag, whatever is going on"):
    // the grab mod pressed while a drag button (option drag_buttons, default left) is already held arms
    // the cube exactly like Alt+drag and like Alt during a window drag (startNativeCarry): capture with
    // binds:drag_threshold; the cube opens on the first motion past it and turns with the hand; the button's release
    // ends the hand (onButton: a key-started capture stops with the last button). General on purpose: no file branch.
    // Over a running file drag (wl_data_device DnD) this is how a file enters the cube: the file stays bound to the
    // pointer, its release is held while the cube is open and it drops on the next click after landing (hkDropDrag).
    // Hyprland's own window drag keeps its carry path (dragKey). The press already went to its app; the Alt
    // press is ours (eaten, onKey g_startedInDispatch), so no bind and no app key event. Caveat: GTK reads the keyboard
    // modifier state for a drag action (GTK3: Alt = ask), the source may still see Alt in the modifiers. Alt first, then
    // a press on a file stays plain Alt+drag (the press is the cube's, no file drag starts). Not
    // over an excluded app (exclude, pointer window), not on a workspace off the ring, not while another program
    // has the keyboard (onKey returns before).
    // A button held on a window, then Alt, then motion: the cube; over an excluded app: no cube.
    void heldButtonKey(uint32_t code) {
        // exactly the mod (Ctrl+LMB held, then Alt: Ctrl is held too, so this is no entry - as Ctrl+Alt+drag is none)
        if (!isGrabModKey(code - 8) || !exactGrab() || g_state != IDLE || shownAtPointer() || nativeMoveDrag() || !dragBtnHeld()) // a drag button.
            return;
        const auto M = pointerOrFocused();
        if (locked() || excluded(M) || appExcluded()) // as dragButton (pointer screen)
            return;
        if (auto* c = Glue::liveMon(M) ? Glue::engine(M->m_name, true) : nullptr; c && capture(dragThreshold()))
            (void)takeHand(false, c);
    }
    // A move drag that starts with the grab key held carries too; a carry
    // ends when Hyprland's drag ends, whatever ended it.
    void dragNative(bool active) {
        if (active) {
            // all of `mod` held; other modifiers are allowed here because they belong to the drag's own bind.
            // not while another program holds the keyboard (kbAway): its Alt is that program's, so no
            // carry may arm. WHY here: look() runs on every input before the kbAway returns (onKey, hkMove), and this is
            // the one place a carry starts from it.
            if (kbAway() || g_handSet || g_state != IDLE || (heldMods() & grabModMask()) != grabModMask())
                return;
            startNativeCarry();
            return;
        }
        if (!(g_handSet && G.carry))
            return;
        stop();
    }

    // seen on every input path: Hyprland's move drag changed; a lock ends a capture
    void look() {
        if (const bool drag = nativeMoveDrag(); drag != g_wasDrag) {
            g_wasDrag  = drag;
            g_dragMods = drag && !g_btnsDown.empty() ? g_pressMods : 0; // the modifiers its press was made with
            dragNative(drag);
        }
        if (g_state != IDLE && locked())
            stop();
    }
    // After Hyprland has handled a button release (a native move drag ends there): finish our turn bookkeeping.
    // a held-back press handed to the surface under the pointer (rawmotion replay="app"; it did not move)
    void replayClick(const IPointer::SButtonEvent* rel) {
        g_pSeatManager->sendPointerButton(g_press.timeMs, g_press.button, WL_POINTER_BUTTON_STATE_PRESSED);
        g_pSeatManager->sendPointerFrame();
        if (rel) {
            g_pSeatManager->sendPointerButton(rel->timeMs, rel->button, WL_POINTER_BUTTON_STATE_RELEASED);
            g_pSeatManager->sendPointerFrame();
        }
    }
    // the one rule for the withheld press: it is never flushed or interrupted.
    // When it ends it is decided: the cube opened / turned meanwhile -> the press belonged to the cube, the app gets
    // nothing (dropPending); otherwise its own release brings the whole click (onButton, replayClick(&e)). A reload keeps
    // it withheld (resetDrag); only a real unload sends press + release at once (clickPendingNow in exit). WHY this
    // replaces the old flush (a click to the app as soon as anything else happened, a stored button plus an extra release):
    // Alt+press then Alt+wheel / Alt+number gave the app a click while the cube turned. Hyprland never
    // saw the press (cancelled on the bus), so it drops the later physical release by itself (Hyprland
    // src/managers/input/InputManager.cpp: a cancelled press, then "not held -> return"): nothing stays pressed.
    void dropPending() {
        if (g_state == PENDING && g_takenBtn)
            stop();
    }
    void clickPendingNow() { // unload only (exit): the plugin and its hooks go away, so the press cannot stay withheld
        if (g_state != PENDING || !g_takenBtn)
            return;
        // (as onButton's release): only to the same window; if a program moved the pointer focus onto
        // another window meanwhile the click is dropped (Hyprland never saw the press).
        if (g_pressSurf.lock() != g_pSeatManager->m_state.pointerFocus.lock())
            return;
        replayClick(nullptr);
        g_pSeatManager->sendPointerButton(g_press.timeMs, g_press.button, WL_POINTER_BUTTON_STATE_RELEASED);
        g_pSeatManager->sendPointerFrame();
    }


    // ================= hooks
    CFunctionHook *g_hkSendKey = nullptr, *g_hkSendAxis = nullptr, *g_hkSendButton = nullptr, *g_hkMouseDown = nullptr, *g_hkUnified = nullptr, *g_hkChangeWs = nullptr,
                  *g_hkMoveToWs = nullptr, *g_hkMove = nullptr, *g_hkMouseButton = nullptr, *g_hkRelMotion = nullptr;

    // file drag-and-drop through the cube. Hyprland ends a wl_data_device drag in
    // CWLDataDeviceProtocol::dropDrag (called from its own mouse/touch/tablet release listeners; event-bus
    // listeners cannot stop each other). While a cube is open, or for the release of a press made while it was
    // open, the drop is held back: the drag stays active (icon on the pointer, offers and motion as normal) and the
    // next click made after the cube has closed drops it. A drop on a surface that did not accept is Hyprland's
    // own abort (the source app cancels, as for a normal miss); Escape keeps aborting (KeybindManager). Optional hook:
    // if it is missing the cube works and file drops behave as stock Hyprland.
    // the file stays on the mouse even if you let go; after landing it drops only on the next left
    // click, and a new cube entry before that click keeps it bound. the dock and the Alt+Tab
    // switcher do not handle file drags, so there is no drop hold-back for them; this hook knows no app.
    // no Esc code. The note "a drop is held back" lives only as long as Hyprland's drag does:
    // however the drag ended (Esc, the source app cancelling or crashing), dndHeld() drops the note at the next look
    // (every button press, the drop itself, the status), so a later drag never inherits it.
    CFunctionHook* g_hkDropDrag   = nullptr;
    bool           g_dndHeld      = false; // a drop was held back; the drag is still Hyprland's active drag
    bool           g_pressInCube  = false; // the latest button press happened while a cube was open
    uint32_t       g_dndBtn       = 0;     // the button of the latest press / release (onButton)
    bool           dndHeld() {
        if (g_dndHeld && !(PROTO::data && PROTO::data->dndActive()))
            g_dndHeld = false; // the held drag ended without a drop (Esc, the source went away)
        return g_dndHeld;
    }
    void hkDropDrag(CWLDataDeviceProtocol* self) {
        using F = void (*)(CWLDataDeviceProtocol*);
        const bool active = self && self->dndActive();
        // "files drop only on the next LEFT click": a held drop stays held through any other button
        // (right / middle, also a middle drag_button turning the cube); only a left click made with no cube open drops it
        if (active && (shownAtPointer() || (dndHeld() && (g_pressInCube || g_dndBtn != BTN_LEFT)))) { // the drop's screen
            g_dndHeld    = true;
            g_ffmPending = true; // landing refocuses: the drop target under the pointer gets its enter/offer
            return;
        }
        g_dndHeld = false;
        ((F)g_hkDropDrag->m_original)(self);
    }

    // Seat gate: a press under an open cube never reaches the app, nor does its later release; a key already down when
    // the cube opened still gets its release.
    using FSendKey = void (*)(CSeatManager*, uint32_t, uint32_t, wl_keyboard_key_state);
    // There are no special Alt+Tab rules here: the keyboard rule (kbAway) covers every program that takes the keyboard.
    void hkSendKey(CSeatManager* self, uint32_t timeMs, uint32_t key, wl_keyboard_key_state state) {
        if (state == WL_KEYBOARD_KEY_STATE_PRESSED) {
            if (shownAtFocus() && !kbAway()) { // while another program has the keyboard, its keys are its own.
                g_keysBlocked.insert(key);
                return;
            }
            g_keysBlocked.erase(key);
        } else if (g_keysBlocked.erase(key)) {
            return;
        }
        ((FSendKey)g_hkSendKey->m_original)(self, timeMs, key, state);
    }

    using FSendAxis = void (*)(CSeatManager*, uint32_t, wl_pointer_axis, double, int32_t, int32_t, wl_pointer_axis_source, wl_pointer_axis_relative_direction);
    // Seat gate for the wheel: once the cube is shown, clients do not also scroll (onAxis turned the cube).
    void hkSendAxis(CSeatManager* self, uint32_t timeMs, wl_pointer_axis axis, double value, int32_t discrete, int32_t value120, wl_pointer_axis_source source,
                    wl_pointer_axis_relative_direction rel) {
        if (shownAtPointer() && !kbAway()) { // the app gets nothing (the exclusive program gets it).
            return;
        }
        ((FSendAxis)g_hkSendAxis->m_original)(self, timeMs, axis, value, discrete, value120, source, rel);
    }
    using FSendButton = void (*)(CSeatManager*, uint32_t, uint32_t, wl_pointer_button_state);
    // Seat gate for pointer buttons, same rule as hkSendKey: press under an open cube is blocked, and so is its release.
    void hkSendButton(CSeatManager* self, uint32_t timeMs, uint32_t button, wl_pointer_button_state state) {
        if (state == WL_POINTER_BUTTON_STATE_PRESSED) {
            if (shownAtPointer() && !kbAway()) {
                g_btnBlocked.insert(button);
                return;
            }
            g_btnBlocked.erase(button);
        } else if (g_btnBlocked.erase(button)) {
            return;
        }
        ((FSendButton)g_hkSendButton->m_original)(self, timeMs, button, state);
    }
    // lean: a press under an open cube reaches nothing (no mouse bind, no click focus; the cube's own grab already took
    // its press in onButton). An older rule, "a press first finishes running workspace slides", is gone: with the
    // cube the workspace slide is off (Omarchy looknfeel: animation workspaces off) and the engine finishes slides itself when it opens (finishSlides);
    // warping someone's slide on every click, cube closed or not, was a Hyprland override (live: slideFinished=0).
    using FMouseDown = void (*)(CInputManager*, const IPointer::SButtonEvent&, SP<IPointer>);
    void hkMouseDown(CInputManager* self, const IPointer::SButtonEvent& e, SP<IPointer> mouse) {
        const bool pressed = e.state == WL_POINTER_BUTTON_STATE_PRESSED;
        // lean: swallowed with its release. A release of a press made before the cube opened passes: it ends the
        // window drag that was in hand (Hyprland's own path).
        // while another program holds the keyboard its clicks reach it (a switcher tile over a landing cube)
        if ((pressed && shownAtPointer() && !kbAway()) || (!pressed && g_btnSwallowed.erase(e.button))) {
            if (pressed)
                g_btnSwallowed.insert(e.button);
            return;
        }
        ((FMouseDown)g_hkMouseDown->m_original)(self, e, mouse);
    }
    // while a cube spins under the pointer nothing under it reacts (no focus follows mouse); a native window drag
    // still moves; caught up after landing (refocusCb). No grab check: a pinned capture never
    // lets motion reach Hyprland (hkMove), and a carry is a native move drag.
    // Still emit mouse.move so listeners see a free pointer while the cube is
    // held by a non-mouse source. Skipping the rest of mouseMoveUnified is what blocks FFM / surface
    // focus under the cube — not the motion notification itself.
    using FUnified = void (*)(CInputManager*, uint32_t, bool, bool, std::optional<Vector2D>, bool);
    void hkUnified(CInputManager* self, uint32_t time, bool refocus, bool mouse, std::optional<Vector2D> overridePos, bool pointerOnly) {
        if (!g_open.empty()) // the pointer is hidden only on a screen whose cube is shown (Glue syncPointer); nothing while all are closed
            Glue::pointerMoved();
        if (!refocus && !nativeMoveDrag() && !kbAway() && shownAtPointer()) {
            g_ffmPending = true;
            Event::SCallbackInfo info;
            Event::bus()->m_events.input.mouse.move.emit(g_pInputManager->getMouseCoordsInternal().floor(), info);
            return;
        }
        ((FUnified)g_hkUnified->m_original)(self, time, refocus, mouse, overridePos, pointerOnly);
    }
    // ("it is not a real drag but a workspace change of the window"): a window carried with the mouse
    // (Alt + Super-drag / title-bar drag, or a number pressed with a window in hand) is, at the first workspace change
    // the cube turns for, taken out of Hyprland's move drag: MBIND_MOVE ends (the window goes back into its layout) and
    // the carry session moves it with Hyprland's move-and-follow (followCarryTo: non-silent move into the new workspace's layout at once, every
    // face). The hand keeps turning the cube; the release lands it (stop -> endDrag); the window is already in place.
    // Outside the cube (a workspace off the ring, cube disabled, locked) the move drag stays Hyprland's.
    bool cubeTurnsFor(const PHLWORKSPACE& ws) { // up to 64; a face of the monitor it is on
        const auto M = ws ? ws->m_monitor.lock() : nullptr;
        return M && !locked() && !Hypr::wsSpecial(ws) && Glue::faceOf(M->m_name, Hypr::wsNum(ws)) <= kMaxFaces;
    }
    // A narrow rule to keep the window in the cube it entered: a workspace change takes the window in Hyprland's move drag
    // only when it happens on the monitor that window is on. WHY: a change on the other screen took the dragged window
    // across, while a carry already in the cube never follows another screen (followCarryTo). So during a Super-drag on
    // screen 1 the window stays in the drag on screen 1.
    bool onDragMonitor(const PHLWORKSPACE& ws) {
        auto&      dc = g_layoutManager->dragController();
        const auto w  = dc && dc->target() ? dc->target()->window() : nullptr;
        const auto wm = w && w->m_workspace ? w->m_workspace->m_monitor.lock() : nullptr;
        return !wm || (ws && ws->m_monitor.lock() == wm);
    }
    void dropNativeCarry(const std::string& mon = {}) {
        stampCarrySession(mon); // the drag target (pickCarryWindow) is the carry
        g_layoutManager->endDragTarget();
        g_wasDrag = nativeMoveDrag(); // our own end of the move drag: look() must not take it for the carry's end
    }
    // same workspace: Config::Actions::changeWorkspace(PHLWORKSPACE) is
    // where every workspace request ends (binds, hyprctl, Lua hl.dsp.focus); same.lua answers only a fresh trigger
    bool g_own      = false;
    // releaseHandAfterExternalWs (below) ran during this hkChangeWs call; declared here, next to its two users
    bool g_handReleased = false;
    using FChangeWs = ::Config::Actions::ActionResult (*)(PHLWORKSPACE);
    ::Config::Actions::ActionResult hkChangeWs(PHLWORKSPACE ws) {
        if (g_inCarryFollow) // followCarryTo's own (non-silent) move: plain Hyprland, nothing of ours again
            return ((FChangeWs)g_hkChangeWs->m_original)(ws);
        static auto PBACKANDFORTH = CConfigValue<::Config::INTEGER>("binds:workspace_back_and_forth");
        const auto  M             = Desktop::focusState()->monitor();
        const bool same = !g_own && ws && !Hypr::wsSpecial(ws) && M && M->m_activeWorkspace == ws && ws->m_monitor == M && !*PBACKANDFORTH;
        // The pointer: the cube never moves it. Without a window in hand Hyprland's
        // warp_on_change_workspace puts it. (keep that jump as it is): with a carried window the jump comes from Hyprland's move-and-follow in followCarryTo
        // (moveToWorkspace non-silent focuses the window and warps the pointer to it, ConfigActions.cpp:362, Window.cpp:1617-1619),
        // chosen for the focus after landing, like Alt+Shift+number ("plain Omarchy, no special drag code").
        // ANY change to a workspace the cube turns for while a window is in Hyprland's
        // move drag carries it (also a script / IPC switch during a Super or title-bar drag: before only the hand's or a
        // face key's own change did, so a script switch left the window behind in Hyprland's drag)
        const auto        wsMon     = ws ? ws->m_monitor.lock() : nullptr;
        const std::string wsMonName = wsMon ? wsMon->m_name : std::string{};
        // Compare against ws's own monitor (not the focused monitor M) so focusing an already-active workspace on
        // another screen does not falsely look like a workspace switch.
        const bool wsChanged = ws && (wsMon ? ws != wsMon->m_activeWorkspace : (M && ws != M->m_activeWorkspace));
        const bool hadCarry  = g_carrySession;
        const bool inHand    = nativeMoveDrag();
        const bool dropped   = ws && inHand && wsChanged && cubeTurnsFor(ws) && onDragMonitor(ws); // only on the monitor the dragged window is on
        if (dropped)
            dropNativeCarry(wsMonName);
        // ("a workspace change during a window drag takes the window, also from Super+N"):
        // Hyprland ended its move drag on the key (ensureMouseBindState) a moment before this bind runs, so there is no
        // window in hand any more; the window onKey remembered for this key event becomes the carry and followCarryTo
        // below moves it with the workspace change (Hyprland's non-silent move, focused on its face). The
        // still-held button then holds the cube and its motion turns it (held-button rule, hkMove takeover). A key that
        // changes no workspace (a bare number without a bind) carries nothing: Hyprland's drag ended, as stock.
        // Not for the cube's own switches (g_own), a workspace the cube does not turn for, another screen's switch, or an existing carry.
        if (!inHand && !g_own && ws && !g_carrySession && cubeTurnsFor(ws) && (wsChanged || (same && g_trigKind != 0 && g_trigFresh)))
            if (const auto kw = g_keyDragWin.lock(); kw && kw->mapped()) {
                const auto kwMon = kw->m_workspace ? kw->m_workspace->m_monitor.lock() : nullptr;
                // a dragged window only carries on its own screen's cube.
                if (!kwMon || !wsMon || kwMon == wsMon) {
                    g_carryWin = kw, g_carryPicked = true;
                    stampCarrySession(wsMonName);
                    g_keyDragWin.reset();
                }
            }
        // no pointer put-back any more. The case left (Hyprland's own move drag goes on to a workspace the
        // cube is not involved in: special, no face, locked) is plain Hyprland / Omarchy (never move the pointer).
        g_handReleased = false; // set by releaseHandAfterExternalWs (below)
        auto       r    = ((FChangeWs)g_hkChangeWs->m_original)(ws);
        if (same && r.has_value() && M->m_activeWorkspace == ws && !M->m_activeSpecialWorkspace) {
            if (g_trigKind != 0 && g_trigFresh)
                if (auto* c = Glue::engine(M->m_name, true))
                    c->sameSwitch(Glue::faceOf(M->m_name, Hypr::wsNum(ws)));
        }
        // if we stamped a carry for this switch but no cube actually opened on g_carryMon (e.g. Hyprland
        // refused or made no switch), drop the uncommitted carry so it cannot teleport the window later.
        if (!hadCarry && g_carrySession && !g_open.contains(g_carryMon)) {
            g_carrySession = false;
            g_carryMon.clear();
            g_carryWin.reset();
            g_carryPicked = false;
        }
        // Number keys, hyprctl, Lua, other plugins, etc. all land here with g_own == false.
        // The cube's own mouse rotation uses switchTo (g_own == true) and must not self-release.
        // Same-workspace requests have no workspace.active, so this is the only hook they hit.
        // only when the ONE place for it, Glue's workspace.active listener, did not run
        // inside the call above (a same-workspace request; a workspace on another monitor only moves the focus). Was:
        // every external switch released the hand twice (both places). a plain flag, not the status counter.
        if (!g_own && g_state != IDLE && r.has_value() && !g_handReleased)
            if (const auto wm = ws ? ws->m_monitor.lock() : nullptr)
                SpaceCube::Input::releaseHandAfterExternalWs(wm->m_name);
        // the carried window follows in the workspace.active listener (workspaceShown), once per change
        return r;
    }
    // Carrying a window: a window moved with follow rides along in the cube until it lands, silent
    // moves never carry. Hyprland's moveToWorkspace is the one signal that names the moved window and says silent or follow
    // (the event bus has neither); every follow move lands here (binds, Lua, hyprctl, scripts), no shortcut is named. The target
    // is read BEFORE the call (the given window, else the focused one: what Hyprland moves). It becomes the carry only if it
    // really changed workspace and a cube turned for it: an action that moved nothing also returns success. Not for silent
    // moves, the cube's own follow (followCarryTo), or while a carry exists (the window in hand stays the one).
    using FMoveToWs = ::Config::Actions::ActionResult (*)(PHLWORKSPACE, bool, std::optional<PHLWINDOW>);
    ::Config::Actions::ActionResult hkMoveToWs(PHLWORKSPACE ws, bool silent, std::optional<PHLWINDOW> w) {
        const PHLWINDOW t   = w.has_value() && *w ? *w : Desktop::focusState()->window();
        const auto      was = t ? t->m_workspace : nullptr;
        auto            r   = ((FMoveToWs)g_hkMoveToWs->m_original)(ws, silent, w);
        if (!silent && !g_inCarryFollow && r.has_value() && t && t->mapped() && ws && was != ws && t->m_workspace == ws && cubeTurnsFor(ws) &&
            cubeShown(ws->m_monitor.lock())) {
            if (!g_carryPicked)
                g_carryWin = t, g_carryPicked = true;
            const auto wm = ws->m_monitor.lock();
            stampCarrySession(wm ? wm->m_name : std::string{});
        }
        return r;
    }
    // relative pointer motion: Pointer::CPointerManager::move gets every relative step after
    // acceleration / touchpad flips; absolute moves (Hyprland's warps) never pass here. Never moves the pointer
    // itself: pinned or pending, the step is simply not handed on.
    using FMove = void (*)(Pointer::CPointerManager*, const Vector2D&);
    // with a face key held, mouse motion takes the cube; the held number takes it back only when the mouse
    // STOPS: no motion for kSteerStillMs (the deadline moves with every motion event, so a slow smooth move - sparse small
    // events - counts as one continuous move). The old retake ran one event-loop tick after EVERY motion event
    // (125-1000 Hz), so the number pulled the cube back between all small steps of a slow drag (the cube barely
    // moved). Also: a button release (endDrag glides to the held number) or a new number.
    // the same 100 ms rule for the wheel: a notch takes control; the number retakes after 100 ms with
    // neither wheel nor motion. armSteerStill is shared (re-armed on motion and on wheel).
    constexpr int    kSteerStillMs = 100;
    wl_event_source* g_steerStill  = nullptr;
    void armSteerStill() {
        if (!g_pCompositor || !g_pCompositor->m_wlEventLoop)
            return;
        if (!g_steerStill)
            g_steerStill = wl_event_loop_add_timer(g_pCompositor->m_wlEventLoop, [](void*) -> int {
                // Mouse or Wheel — the number retakes after 100 ms of standstill (no motion, no wheel)
                if (g_steer != Steer::Number && faceKeyHeld() && anyShown()) {
                    takeSteer(Steer::Number);
                    Glue::retakeHeld();
                }
                return 0;
            }, nullptr);
        wl_event_source_timer_update(g_steerStill, kSteerStillMs);
    }
    void noteMouseMotion(const Vector2D& d) { // mouse steers only while it moves; the held face key retakes after 100 ms still
        if ((d.x != 0.0 || d.y != 0.0) && shownAtPointer() && faceKeyHeld()) {
            takeSteer(Steer::Mouse);
            armSteerStill();
        }
    }
    // A left button the user pressed
    // BEFORE the cube took it (its press reached Hyprland's binds and the app: a window-management plugin's press bind, a text
    // selection) becomes the cube's steering here. From now on it is the cube's, so Hyprland lets go of it exactly as it
    // does itself when the workspace changes under a held button (CMonitor::changeWorkspace -> releaseAllMouseButtons):
    // the app / layer loses the press (see below), and the real release later finds no held button and reaches no bind
    // (InputManager.cpp onMouseButton). WHY here and not in such a plugin: the cube turn usually changes the workspace and
    // Hyprland already does this; only a turn that came back to the same face (no workspace change) left the press
    // open, and its release then fired that bind's release half (toggle). WHY not for Hyprland's own window drag
    // dragKey carry: that drag ends with its button the stock way (dropNativeCarry). The cube still sees the
    // real release (the bus event comes first) and lands as before.
    // The surface under the press first loses the pointer (wl_pointer.leave), then Hyprland drops its held buttons;
    // the release then goes to no surface (sendPointerButton needs a pointer focus). WHY leave instead of a release: an
    // app / layer that acts on RELEASE (a window-management plugin's click surface toggles on any release) would take
    // the delivered release as a click (measured: a delivered release still toggled it). A leave
    // while a button is held is how Wayland takes a press away (toolkits end their implicit grab / cancel, no click). The
    // pointer focus comes back when the cube has landed (refocusCb -> simulateMouseMovement, FFM held while it spins).
    // Qt has no click cancel on Wayland (qtbase wayland pointer_leave only drops its button state; the next move becomes
    // a release), so a Qt surface that acts on release needs its own "a press that lost the pointer is no click" rule:
    // such a plugin got it in (measured: the leave alone still toggled it sometimes, with that rule never).
    // Binds (any mouse release bind) need nothing more: the real release finds no held button.
    void handOverHeldButtons() {
        if (nativeMoveDrag() || !dragBtnHeld() || (PROTO::data && PROTO::data->dndActive())) // a drag button took over
            return;
        g_pSeatManager->setPointerFocus(nullptr, {});
        g_pInputManager->releaseAllMouseButtons();
        g_ffmPending = true; // give the surface under the pointer its enter back after the landing (refocusCb)
    }
    // ONE motion rule for relative (hkMove) and absolute (hkWarpAbs) pointers: d is the logical motion; pass() hands the
    // event to Hyprland unchanged (the pointer moves). PENDING / PINNED never call it: the pointer stays where it is.
    template <typename P>
    void motion(const Vector2D& d0, P&& pass) {
        const Vector2D d{!std::isfinite(d0.x) ? 0.0 : d0.x, !std::isfinite(d0.y) ? 0.0 : d0.y};
        look();
        if (kbAway()) { // keyboard rule: the pointer is Hyprland's / the exclusive program's
            pass();
            return;
        }
        switch (g_state) {
            case PINNED:
                dragDelta(d);
                noteMouseMotion(d);
                return;
            case PENDING:
                g_acc = g_acc + d;
                if (std::hypot(g_acc.x, g_acc.y) > g_threshold) {
                    g_state = PINNED; // past the threshold: the way so far is the first step
                    if (!g_takenBtn) // a key-started capture (heldButtonKey): the held button was pressed before
                        handOverHeldButtons();
                    dragDelta(g_acc);
                    noteMouseMotion(g_acc);
                }
                return;
            case FOLLOW:
                pass();
                if (g_steer == Steer::Mouse) {
                    dragDelta(d);
                    noteMouseMotion(d);
                    return;
                }
                // Visible cube: the next real mouse motion takes steering immediately.
                // No pixel dead-zone: binds:drag_threshold applies only to an Alt+press
                // becoming a grab (a click vs a drag). A stale LMB without motion is not a takeover.
                if (dragBtnHeld() && shownAtPointer() && (d.x != 0.0 || d.y != 0.0)) { // a drag button, not only left.
                    const auto pm = pointerMon();
                    auto*      pc = pm ? Glue::engine(pm->m_name, false) : nullptr;
                    // grab the open cube under the pointer (not focused) without stealing another cube's button.
                    if (!g_handSet && (!pc || !pc->active() || Glue::heldByOther(pm->m_name, 0)))
                        return;
                    if (!g_handSet && Desktop::focusState()->monitor() != pm)
                        Desktop::focusState()->rawMonitorFocus(pm);
                    takeSteer(Steer::Mouse);
                    g_state = PINNED;
                    if (!g_pressInCube) // pressed before the cube opened: its press reached Hyprland / the app
                        handOverHeldButtons();
                    if (!g_handSet)
                        takeHand(g_carrySession, pc);
                    dragDelta(d);
                    noteMouseMotion(d);
                }
                return;
            default:
                // A held button always keeps the cube open AND navigates, no matter when it was pressed: a left button pressed before the cube opened (on a window, a file drag, a held button through
                // Alt+Tab) takes the cube with its first real motion, as a button pressed in the open cube does (the FOLLOW
                // takeover above); its release ends the drag (onButton: stop with the last button). Not for Hyprland's own
                // window drag (its carry rules stay). WHY: before, such a button held the cube but motion did nothing.
                if (dragBtnHeld() && shownAtPointer() && !nativeMoveDrag() && (d.x != 0.0 || d.y != 0.0)) {
                    const auto pm = pointerMon();
                    auto*      pc = pm ? Glue::engine(pm->m_name, false) : nullptr;
                    // target the open cube under the pointer; hand over a pre-open press so
                    // releasing LMB does not deliver a click to the surface beneath.
                    if (pc && pc->active() && !Glue::heldByOther(pm->m_name, 0) && capture(std::nullopt)) {
                        if (Desktop::focusState()->monitor() != pm)
                            Desktop::focusState()->rawMonitorFocus(pm);
                        if (!g_pressInCube)
                            handOverHeldButtons();
                        takeHand(g_carrySession, pc);
                        dragDelta(d);
                        noteMouseMotion(d);
                        return;
                    }
                }
                pass();
        }
    }

    void hkMove(Pointer::CPointerManager* self, const Vector2D& d0) {
        motion(d0, [&] { ((FMove)g_hkMove->m_original)(self, d0); });
    }

    // VM / remote absolute pointers (and, by Hyprland's code, graphics tablets: Tablets.cpp calls the same function; only
    // virtual pointers were tested) reach Hyprland as CPointerManager::warpAbsolute (InputManager.cpp onMouseWarp), never as move(), so Alt+drag did
    // nothing with them. Here they follow the same rule as the mouse (motion above): the motion is the difference of
    // two absolute positions of the same device, mapped to logical pixels exactly as warpAbsolute maps them
    // (absToLogical), the first event of a device or of a new phase only sets the start (Gates::SAbsTrack), and while
    // the cube holds the pointer (PENDING / PINNED) the warp is dropped, so the pointer never moves and is never moved
    // back. Nothing open and nothing pressed: the warp passes untouched with no extra work.
    using FWarpAbs = void (*)(Pointer::CPointerManager*, Vector2D, SP<IHID>, WP<Aquamarine::IOutput>);
    Gates::SAbsTrack g_abs;
    // Hyprland 0.57.2 CPointerManager::warpAbsolute (PointerManager.cpp:932-1027), its mapping part only
    Vector2D absToLogical(Vector2D abs, const SP<IHID>& dev, const WP<Aquamarine::IOutput>& output) {
        const auto& MONITORS = State::monitorState()->monitors();
        if (!std::isnan(abs.x))
            abs.x = std::clamp(abs.x, 0.0, 1.0);
        if (!std::isnan(abs.y))
            abs.y = std::clamp(abs.y, 0.0, 1.0);
        Vector2D topLeft = MONITORS.at(0)->m_position, bottomRight = MONITORS.at(0)->m_position + MONITORS.at(0)->m_size;
        for (size_t i = 1; i < MONITORS.size(); ++i) {
            const auto EXTENT = MONITORS[i]->logicalBox().extent();
            const auto POS    = MONITORS[i]->logicalBox().pos();
            bottomRight.x     = std::max(bottomRight.x, EXTENT.x);
            bottomRight.y     = std::max(bottomRight.y, EXTENT.y);
            topLeft.x         = std::min(topLeft.x, POS.x);
            topLeft.y         = std::min(topLeft.y, POS.y);
        }
        CBox                mappedArea{topLeft, bottomRight - topLeft};
        wl_output_transform transform = WL_OUTPUT_TRANSFORM_NORMAL;
        bool                toSource  = false;
        auto                outputArea = [&mappedArea](const std::string& o) {
            if (o == "current") {
                if (const auto PM = Desktop::focusState()->monitor(); PM)
                    return PM->logicalBox();
            } else if (const auto PM = State::monitorState()->query().relativeTo(Desktop::focusState()->monitor()).configString(o).run(); PM)
                return PM->logicalBox();
            return mappedArea;
        };
        switch (dev->getType()) {
            case HID_TYPE_TABLET: {
                auto* TAB = rc<CTablet*>(dev.get());
                if (!TAB->m_boundOutput.empty()) {
                    mappedArea = outputArea(TAB->m_boundOutput);
                    mappedArea.translate(TAB->m_boundBox.pos());
                } else if (TAB->m_absolutePos) {
                    mappedArea.x = TAB->m_boundBox.x;
                    mappedArea.y = TAB->m_boundBox.y;
                } else
                    mappedArea.translate(TAB->m_boundBox.pos());
                if (!TAB->m_boundBox.empty()) {
                    mappedArea.w = TAB->m_boundBox.w;
                    mappedArea.h = TAB->m_boundBox.h;
                }
                break;
            }
            case HID_TYPE_TOUCH: {
                auto* T = rc<ITouch*>(dev.get());
                if (!T->m_boundOutput.empty())
                    mappedArea = outputArea(T->m_boundOutput);
                break;
            }
            case HID_TYPE_POINTER: {
                auto* P = rc<IPointer*>(dev.get());
                if (!P->m_boundOutput.empty())
                    mappedArea = outputArea(P->m_boundOutput);
                break;
            }
            default: break;
        }
        if (const auto SRC = output.lock(); SRC)
            for (const auto& m : MONITORS)
                if (m->m_output == SRC) {
                    mappedArea = m->logicalBox(), transform = m->m_transform, toSource = true;
                    break;
                }
        if (std::isnan(abs.x) || std::isnan(abs.y)) // an axis without a value keeps the last one
            { // the last position of this track, or where the pointer is when the track was reset (never a stale one)
            const Vector2D P    = Pointer::mgr()->position();
            const auto [lx, ly] = g_abs.lastOr(P.x, P.y);
            return {std::isnan(abs.x) ? lx : mappedArea.x + mappedArea.w * abs.x, std::isnan(abs.y) ? ly : mappedArea.y + mappedArea.h * abs.y};
        }
        const auto MAPPED = Math::mapNormalizedToBox(abs, mappedArea, transform);
        return toSource ? mappedArea.closestPoint(MAPPED) : MAPPED;
    }
    CFunctionHook* g_hkWarpAbs = nullptr;
    void hkWarpAbs(Pointer::CPointerManager* self, Vector2D abs, SP<IHID> dev, WP<Aquamarine::IOutput> output) {
        if ((g_state == IDLE && g_open.empty() && !dragBtnHeld()) || !dev || State::monitorState()->monitors().empty()) {
            g_abs.reset(); // nothing open, nothing pressed: untouched
            ((FWarpAbs)g_hkWarpAbs->m_original)(self, abs, dev, output);
            return;
        }
        const Vector2D p     = absToLogical(abs, dev, output);
        const uint64_t phase = (uint64_t)g_state | ((uint64_t)g_open.size() << 8) | ((uint64_t)kbAway() << 16) | ((uint64_t)dragBtnHeld() << 17);
        const auto [dx, dy]  = g_abs.step(p.x, p.y, dev.get(), phase);
        motion({dx, dy}, [&] { ((FWarpAbs)g_hkWarpAbs->m_original)(self, abs, dev, output); });
    }

    // raw (relative) motion for pointer-locked apps (games, Blender, browser pointer lock). WHY: Hyprland 0.57.2 sends it
    // in CInputManager::onMouseMoved BEFORE Pointer::mgr()->move (InputManager.cpp:155-158), so hkMove never saw it and
    // a pointer-locked game kept turning its camera while Alt+drag turned the cube on its screen. Same gate as the
    // other pointer gates: nothing reaches an app under an open cube; another program holding the keyboard keeps it.
    using FRelMotion = void (*)(CRelativePointerProtocol*, uint64_t, const Vector2D&, const Vector2D&);
    void hkRelMotion(CRelativePointerProtocol* self, uint64_t time, const Vector2D& d, const Vector2D& du) {
        if (shownAtPointer() && !kbAway())
            return;
        ((FRelMotion)g_hkRelMotion->m_original)(self, time, d, du);
    }

    CFunctionHook** const HOOKS[] = {&g_hkSendKey, &g_hkSendAxis, &g_hkSendButton, &g_hkMouseDown, &g_hkUnified, &g_hkChangeWs, &g_hkMoveToWs, &g_hkMove, &g_hkMouseButton, &g_hkRelMotion, &g_hkWarpAbs};
    void                  unhookAll() { // unload: drop every hooked Hyprland function (all or none)
        if (g_hkDropDrag) // a held drag stays Hyprland's; its next release drops it the stock way
            HyprlandAPI::removeFunctionHook(PHANDLE, g_hkDropDrag);
        g_hkDropDrag = nullptr;
        g_dndHeld    = false;
        for (auto** hk : HOOKS) {
            if (*hk)
                HyprlandAPI::removeFunctionHook(PHANDLE, *hk);
            *hk = nullptr;
        }
    }

    // Turn to face n for a held face key (key8 = evdev + 8, the hold's id). On the
    // face already shown: sameSwitch (the engine's same-workspace request: a closed cube opens and lands back). Otherwise
    // Hyprland's own workspace change (wsOrCreate: a missing workspace is made as `workspace n` would); a window in
    // Hyprland's move drag is carried along as with any workspace change (hkChangeWs / workspaceShown).
    // THE one "can the cube go to face n of monitor M" check, used by
    // every switch path (tryFaceKey, heldFaceKey, goToFace, switchTo) and by what counts as a held face key (faceKeyHeld,
    // heldFaceKeys). Face n is one of this monitor's faces (Glue::faceLimit: its 10 slots, on every monitor,
    // then the guests' faces) and its workspace, if it exists, belongs to THIS monitor (ownership,
    // shown or hidden: Hyprland's workspace change focuses a workspace's owner monitor and warps the pointer whenever the
    // workspace belongs to another monitor, shown there or not). WHY one check: the paths
    // had different gates: number first then Alt did nothing on a workspace without a face while Alt then number worked
    // (number first now enters like mod+that key, same limits), a face key went to a workspace on the other monitor
    // (Hyprland focused that monitor and warped the pointer there, against the rule that the pointer is never moved)
    // while the drag refused it (and the wheel), and a face key above monitor 1's block was gated but still held the cube
    // open (only a held face KEY holds; a key that cannot navigate here is not one).
    bool canGo(const PHLMONITOR& M, int n) {
        if (!M || n < 1 || n > Glue::faceLimit(M->m_name) + (int)Glue::guests(M->m_name).size()) // or a guest's face
            return false;
        const auto ws = Hypr::wsFind(Glue::wsOf(M->m_name, n));
        return !ws || ws->m_monitor == M;
    }
    bool canGo(int n) { // on the focused monitor
        return canGo(Desktop::focusState()->monitor(), n);
    }
    // "Yes, Alt+3 should pull it back like Super+3": a face KEY may also go to a face of this monitor's block
    // whose workspace is on another monitor; goToFace brings it back as Omarchy's Super+n does. The wheel and the drag
    // (switchTo) still use canGo only.
    bool canGoKey(int n) {
        const auto M = Desktop::focusState()->monitor();
        return canGo(M, n) || (M && Glue::onOtherMonitor(M->m_name, n));
    }
    void goToFace(uint32_t key8, int n) {
        if (!canGoKey(n)) // callers check first (they decide whether the key is consumed); this keeps goToFace safe alone
            return;
        Glue::noteHold((int)key8, n);
        const auto M   = Desktop::focusState()->monitor();
        const int  cur = (M && M->m_activeWorkspace) ? Glue::faceOf(M->m_name, Hypr::wsNum(M->m_activeWorkspace)) : 0;
        if (cur == n) {
            if (auto* c = Glue::focused())
                c->sameSwitch(n);
        } else if (M && Glue::onOtherMonitor(M->m_name, n)) {
            (void)Glue::omarchyFocus(n); // Omarchy's Super+n; a window in hand is carried as with any workspace change (workspaceShown)
        } else if (M) {
            // face n of this monitor = its workspace base + n (Omarchy's numbering: Alt+3 on the second
            // monitor = workspace 13, like Super+3 there)
            if (const auto ws = wsOrCreate((int)Glue::wsOf(M->m_name, n))) {
                (void)::Config::Actions::changeWorkspace(ws);
                ws->ready(); // after the switch, as Hyprland's own changeWorkspace string action does (a no-op for an existing workspace)
            }
        }
    }

    // A configured face key (default 1..0): on an open cube, bare or with the grab mod; on a
    // closed cube, only with the grab mod when entry is on. Take Number steering and switch
    // (or sameSwitch when already on that workspace). Returns true if the event was consumed.
    // evdev is the raw keycode; evdev8 is evdev+8.
    bool tryFaceKey(uint32_t evdev, uint32_t evdev8, Event::SCallbackInfo& info) {
        const int n = Opts::faceOfEvdev(evdev);
        if (!canGoKey(n) || kbAway()) // keyboard rule; the shared canGo (a face of this monitor, not owned by another monitor; or pulled back)
            return false;
        const bool open = shownAtFocus(); // a number acts at the focus
        // Once in the cube a valid cube navigation key counts, whether or not it was part of a
        // shortcut; the shortcut is blocked: in an OPEN cube every face key navigates whatever modifiers are held
        // (Super, Alt, Shift, Ctrl, any combo); it is cancelled here, so no bind and no app sees it. WHY: Super+3, 3 kept
        // down, Super+4 while the cube still turned was gated (not a face key) and the cube landed on 3. Closed cube
        // unchanged: entry only with exactly the grab mod (faceKeyModsOk); other combos stay the user's binds.
        // never behind the lock screen (the key is the lock screen's: "{" of a password; the engine never opens
        // a cube in front of it either). Alt+number
        // also works from a workspace that has no face on this cube: it goes to
        // face n of this monitor. Alt+wheel there stays off (no face to step from).
        if (!open && (locked() || !faceKeyModsOk() || appExcluded())) // exclude covers Alt+N
            return false;
        dropPending(); // Alt+number belongs to the cube
        info.cancelled = true;
        g_keysGated.insert(evdev); // its release is ours too (the press reached neither a bind nor an app)
        takeSteer(Steer::Number);
        // a number in an open cube unpins the hand as in Alt+drag, window in hand or not
        if (open)
            unpinToFollow(Steer::Number);
        goToFace(evdev8, n);
        return true;
    }

    // The held-input rule for face keys: the grab mod pressed while a face key is already held (pressed before the
    // mod, so its press went to the app / Hyprland / the input method) enters like mod+that key now: the cube turns to its face and the held key holds it. Its release still goes where its press went (onKey
    // release rule) and ends the hold (Glue::keyReleased), so the cube lands once none of its inputs is held. Same limits
    // as a mod+face_key entry: mods = only the grab mod, not locked / excluded / exclude / another program
    // holding the keyboard / a cube already shown / a window drag in hand (that is dragKey's).
    // Checked with the number first, both release orders, short and long holds, also through an input method (fcitx5).
    void heldFaceKey(uint32_t code) {
        if (!isGrabModKey(code - 8) || g_state != IDLE || shownAtFocus() || nativeMoveDrag() || kbAway())
            return;
        if (!exactGrab())
            return; // another modifier held: that chord is the user's own bind
        // (a face key that cannot navigate here is not a held face key):
        // the newest held face key that CAN go here (was: the newest face key, then canGo: an F1 above the block held after 3
        // made number-first do nothing)
        uint32_t key8 = 0;
        for (auto kd : keysByPress()) // the newest press, not the highest key code (no trigger shortcut, it picked the same key)
            if (canGoKey(Opts::faceOfEvdev(kd - 8)))
                key8 = kd;
        // enters like mod+that key: number first then Alt on a workspace without a face goes to face n of this
        // monitor, like Alt then number
        if (!key8 || locked() || appExcluded())
            return;
        const int n = Opts::faceOfEvdev(key8 - 8);
        if (!canGoKey(n)) // the shared check (as tryFaceKey)
            return;
        takeSteer(Steer::Number);
        goToFace(key8, n);
    }
    // an eaten modifier goes back to Hyprland as its own press (see onKey: the key Hyprland sees next)
    // g_givenBack tracks modifiers given back to Hyprland's binds (below) whose release has not come yet. Hyprland's seat never saw their
    // press (the listener had cancelled it), and it only sends a release for a press it sent (InputManager.cpp:1664-1670,
    // m_pressed), so their release would reach no program: the cube sends it to the seat itself (onKey).
    // HYPRLAND ABI TOUCHPOINTS (check these first after a Hyprland / Omarchy update): giveBackEatenMods
    // writes g_pKeybindManager->m_pressedKeys; the key handler removes our records from it (onKey, m_pressedKeys cleanup);
    // shadowKeybinds / releasePending; the hooks by exact mangled name (init: hookMangled, all or none). Hyprland changes
    // there break the cube silently, so they stay in these few places.
    // drop Hyprland's record of key k's press COMPLETELY, as its own release does (keybinds/Manager.cpp onKeyEvent:
    // CInputState::release, then shadowBinds). WHY: a bind whose key is still recorded as held stays shadowed, so a
    // record left behind made the next Alt+Tab match no bind (Alt+Tab, Alt let go first, then Tab).
    void dropKeyRecord(uint32_t k) {
        auto& st = Keybinds::mgr()->inputState();
        std::vector<std::pair<Keybinds::SResolvedKey, SP<IHID>>> gone;
        for (const auto& p : st.pressed())
            if (p.key.code == k && !p.key.event)
                gone.emplace_back(p.key, p.device.lock());
        for (const auto& [key, dev] : gone)
            st.release(key, dev);
        Keybinds::mgr()->shadowBinds();
    }
    void giveBackEatenMods() {
        for (uint32_t a : std::vector<uint32_t>(g_eatKeys.begin(), g_eatKeys.end())) {
            if (!isMod(a))
                continue;
            xkb_keysym_t sym = 0;
            switch (a) {
                case KEY_LEFTALT: sym = XKB_KEY_Alt_L; break;
                case KEY_RIGHTALT: sym = XKB_KEY_Alt_R; break;
                case KEY_LEFTMETA: sym = XKB_KEY_Super_L; break;
                case KEY_RIGHTMETA: sym = XKB_KEY_Super_R; break;
                case KEY_LEFTCTRL: sym = XKB_KEY_Control_L; break;
                case KEY_RIGHTCTRL: sym = XKB_KEY_Control_R; break;
                case KEY_LEFTSHIFT: sym = XKB_KEY_Shift_L; break;
                case KEY_RIGHTSHIFT: sym = XKB_KEY_Shift_R; break;
            }
            g_eatKeys.erase(a);
            g_givenBack.insert(a); // its release goes to the seat too (onKey)
            // Hyprland 0.57 keeps held keys in Keybinds::CInputState (keybinds/InputState.hpp), keyed by the resolved key and
            // the keyboard, as onKeyEvent records a press (keybinds/Manager.cpp): its release then finds this record.
            // the keyboard that holds the key: Hyprland releases a record only for the same device (CInputState), and the seat
            // keyboard is updated after the key event, so with two keyboards it can be the other one. None holds it: the seat
            // keyboard. No keyboard at all: no record (one without a device is never released).
            SP<IKeyboard> kb;
            if (g_pInputManager)
                for (auto const& k : g_pInputManager->m_keyboards)
                    if (k && k->getPressed(a)) {
                        kb = k;
                        break;
                    }
            if (!kb)
                kb = g_pSeatManager->m_keyboard.lock();
            if (!kb)
                continue;
            Keybinds::mgr()->inputState().press({.key = {.sym = sym, .code = a + 8, .modifier = ::Input::eKeyboardModifiers(modBit(a))}, .modifiersAtPress = ::Input::ModifierMask(kbMods()), .forwarded = true, .actionCode = a + 8, .device = kb});
        }
    }
    // keyboard rule, the two edges (see kbAway). Runs from the keyboard-focus signal (at idle: not inside
    // Hyprland's focus code) and at the start of every key / button / wheel event, so it is event-driven only.
    // Keyboard gone: as if nothing were held - a grab in hand ends (its drag settles), held numbers / buttons drop
    // (WHY: nothing held from before may keep a cube open behind that program), and the releases of modifiers
    // pressed in the open cube reach that program (the switcher activates on Alt's release; the seat gate had
    // blocked their presses from the app only). Keyboard back: what is still physically held counts again - a held
    // button or face key holds a cube still on screen (sameSwitch on the shown face = the capture a press there makes;
    // only the cube's own inputs; a held left button re-holds the cube it picked).
    bool g_kbWasAway = false;
    bool g_retakeArmed = false; // keyboard back with numbers held; ends at the next switch or number press / release
    void kbBackRetake() {
        if (!g_retakeArmed || !shownAtFocus() || kbAway())
            return;
        const auto M = Desktop::focusState()->monitor();
        if (!M || !M->m_activeWorkspace)
            return;
        const auto hk = SpaceCube::Input::heldFaceKeys(M->m_name);
        if (hk.empty()) {
            g_retakeArmed = false;
            return;
        }
        if (hk.back().second != Glue::faceOf(M->m_name, Hypr::wsNum(M->m_activeWorkspace))) {
            takeSteer(Steer::Number);
            Glue::retakeHeld();
        }
    }
    void kbSync() {
        const bool away = kbAway();
        if (away == g_kbWasAway)
            return;
        g_kbWasAway = away;
        if (away) {
            g_retakeArmed = false;
            if (g_steerStill) // the keyboard went to another program: no takeback afterwards (no own test, see cubeClosed)
                wl_event_source_timer_update(g_steerStill, 0);
            stop();
            Glue::releaseHolds();
            std::erase_if(g_keysBlocked, [](uint32_t k) { return isMod(k); });
            return;
        }
        // A number still held takes over also an Alt+Tab switch or a dock workspace switch: the newest still-held number
        // steers again: the cube goes to its face (before: it stayed on the switcher's pick and the lowest key code steered). The switcher's pick can switch the workspace
        // (and open the cube again) just after the keyboard came back: armed until that switch (workspaceShown)
        g_retakeArmed = !SpaceCube::Input::heldFaceKeys("").empty();
        // the held input re-holds the cube it belongs to (sameSwitch on its shown face = the capture a press there makes).
        // a held face key is the keyboard's, so the focused screen's cube; a held drag button (only a
        // drag button, any button before) is the mouse's, so the cube under the pointer (the hand's while it drags). WHY
        // apart: with the focus on a closed screen 1 and the button holding screen 2's cube, a quick launcher dismiss
        // re-held nothing and screen 2 landed under the held button.
        const auto rehold = [](const PHLMONITOR& M) {
            if (M && M->m_activeWorkspace && cubeShown(M))
                if (auto* c = Glue::engine(M->m_name, false))
                    c->sameSwitch(Glue::faceOf(M->m_name, Hypr::wsNum(M->m_activeWorkspace)));
        };
        const auto FM = Desktop::focusState()->monitor();
        if (faceKeyHeld() && cubeShown(FM)) {
            rehold(FM);
            kbBackRetake();
        }
        if (dragBtnHeld())
            if (const auto BM = g_handSet ? Glue::monByName(G.mon) : pointerMon(); BM && (BM != FM || !faceKeyHeld()))
                rehold(BM);
    }
    CHyprSignalListener g_lKbFocus;

    // ================= listeners: companion part first, rawmotion / drag part second (see the file header)
    // k (evdev) is pressed on a keyboard other than the input method's own virtual keyboard (see onKey)
    bool userHolds(uint32_t evdev) {
        if (!g_pInputManager)
            return true;
        for (auto const& kb : g_pInputManager->m_keyboards) {
            if (!kb || (kb->isVirtual() && g_pInputManager->shouldIgnoreVirtualKeyboard(kb)))
                continue;
            if (kb->getPressed(evdev))
                return true;
        }
        return false;
    }
    void onKey(IKeyboard::SKeyEvent e, Event::SCallbackInfo& info) {
        const bool     pressed = e.state == WL_KEYBOARD_KEY_STATE_PRESSED;
        const uint32_t k       = e.keycode + 8;
        // (number first, then Alt: entered, never landed). ONE PRESS = ONE CHANGE OF WHAT THE USER
        // HOLDS. the input method fcitx5 holds the keyboard grab: every key reaches this listener from the real
        // keyboard and again from hl-virtual-keyboard-fcitx5 when fcitx5 forwards it, and fcitx5 REPEATS a held key
        // itself (press/release pairs on its virtual keyboard, ~40/s; observed: the cube never landed). Hyprland emits this event before its IME split (InputManager.cpp:1629) and SKeyEvent names no
        // device, but every keyboard updates its own pressed list before it emits (Keyboard.cpp:32, VirtualKeyboard.cpp:25).
        // So: the user holds k = k is pressed on a keyboard other than the input method's own (Hyprland's own test,
        // shouldIgnoreVirtualKeyboard). An event that does not change that (a forward, a repeat, an echo of a release)
        // is not a new input: no face key, no gate, no hold; while the cube is shown its presses reach no app. WHY: the
        // repeated "3" (first pressed without Alt, so the app's / fcitx5's) became a fresh cube face key ~40 times a
        // second once Alt was down and held the cube forever.
        watchKeyboards(); // the destroy re-check, for every keyboard that sent a key (also an echo, see watchKeyboards)
        const bool wasDown  = g_keysDown.contains(k);
        const bool userDown = userHolds(e.keycode);
        if (pressed == wasDown || pressed != userDown) {
            // an echo goes on as Hyprland sends it, press AND release. The IME's
            // own keyboard runs no binds (InputManager.cpp:1623 DISALLOWACTION); the seat gate (hkSendKey) keeps the press
            // from the app while the cube is shown and frees its release when the keyboard focus moves. WHY: Hyprland only
            // sends a release to the seat for a press it sent (InputManager.cpp:1664-1670, m_pressed). A cancelled forward
            // of Alt (pressed in the open cube) left no press there, so fcitx5's forward of Alt's release was dropped and
            // the switcher opened by Alt+Tab never got it: submap stuck at alttab (an old 100 ms poll hid this until
            // it was removed).
            return;
        }
        kbSync();
        guardHolds(k);
        // keys down, trigger; hold.lua: a release reaches the engines at once while a cube is open
        if (Opts::faceOfEvdev(k - 8) > 0)
            g_retakeArmed = false; // a number pressed or let go steers by itself
        if (pressed) {
            g_keysDown.insert(k);
            g_keySeq[k] = ++g_keySeqN;
            setTrigger(1, k);
        } else {
            g_keysDown.erase(k);
            g_keySeq.erase(k);
            if (g_trigKind == 1 && g_trigCode == k)
                g_trigKind = 0; // a released key triggers nothing more
        }
        if (!g_open.empty() && !pressed) {
            Glue::keyReleased((int)k);
        }
        // The grab mod's press runs look() as part of
        // its own dispatch. WHY: with binds:drag_threshold 0 Hyprland drags from the click on (Super+click, no motion yet), but
        // the cube notices a drag only at its next input event; when that event is this Alt, look() starts the carry and the
        // key must be eaten like dragKey's, else Hyprland ends its drag on the key (ensureMouseBindState) and drops the window.
        // Event-based, no timer, whatever started the drag (button or key bind).
        g_inDispatch        = pressed && isGrabModKey(e.keycode);
        g_startedInDispatch = false;
        look();
        const bool lookTook = g_startedInDispatch;
        g_inDispatch        = false;
        // WHY: Super-drag, Alt (eaten: it arms the carry),
        // Super up, Tab (Alt given back, switcher opens), Alt up: Hyprland ran the release binds but dropped the seat release
        // (no press there), so the switcher never closed. A given-back modifier's release now also goes to the seat: to the
        // switcher when it holds the keyboard, else through the seat gate.
        const bool gaveBack = pressed ? (g_givenBack.erase(e.keycode), false) : g_givenBack.erase(e.keycode) > 0;
        const bool sentBack = gaveBack && (kbAway() || !shownAtFocus());
        if (sentBack)
            g_pSeatManager->sendKeyboardKey(e.timeMs, e.keycode, WL_KEYBOARD_KEY_STATE_RELEASED);
        if (!pressed) {
            // the press was ours (taken by a capture, a face key, or gated): so is its release
            if (g_eatKeys.erase(e.keycode) | g_keysGated.erase(e.keycode)) {
                info.cancelled = true;
                return;
            }
            // lean: a key pressed before the cube opened (Alt of Alt+N, Super of a Super-drag) and released while
            // it is open. Its app still gets the release (it got the press); Hyprland does not see it, so no release
            // bind runs (Super tap = menu) and a key event does not end the window drag in hand. Hyprland's record
            // of the press is dropped as its own release would.
            // also while an Alt carry of the window in hand waits for its first motion (startNativeCarry, cube not
            // open yet): releasing Super there must not end the move drag the carry is about to take.
            // not while another program holds the keyboard (kbAway): the release is Hyprland's and that program's
            // (the switcher activates on Alt's release and Hyprland leaves its submap on it).
            if (!kbAway() && (shownAtFocus() || (g_handSet && G.carry && g_state == PENDING && nativeMoveDrag()))) {
                info.cancelled = true;
                dropKeyRecord(k);
                // release rule: the release goes where the press went. With an input method holding the keyboard
                // grab the press went to it (InputManager.cpp:1660 IME->sendKey), so the release does too - fcitx5
                // forwards it to the app (its echo is a no-change event above). Without one: the seat, as before.
                // a given-back key released while a carry waits for its first motion (cube not shown) was sent
                // above already; sending it here too gave the app the same release twice.
                if (gaveBack) { // no press at the IME or the seat; the seat gets the release (see g_givenBack)
                    if (!sentBack)
                        g_pSeatManager->sendKeyboardKey(e.timeMs, e.keycode, WL_KEYBOARD_KEY_STATE_RELEASED);
                } else if (const auto IME = g_pInputManager->m_relay.m_inputMethod.lock(); IME && IME->hasGrab()) {
                    IME->sendKey(e.timeMs, e.keycode, WL_KEYBOARD_KEY_STATE_RELEASED);
                } else
                    g_pSeatManager->sendKeyboardKey(e.timeMs, e.keycode, WL_KEYBOARD_KEY_STATE_RELEASED);
            }
            return;
        }
        // keyboard rule: while another program holds the keyboard every key is Hyprland's / that program's
        // (no face key, no grab, no gate). Tracked above (g_keysDown) so the held-input rule can read it when the
        // keyboard comes back (kbSync).
        if (kbAway()) {
            return;
        }
        g_inDispatch        = true;
        g_startedInDispatch = lookTook; // a carry look() started for this key eats it (see above)
        if (isMod(e.keycode) && nativeMoveDrag()) // Alt during a window drag carries
            dragKey(k);
        else if (isMod(e.keycode)) {
            heldButtonKey(k); // Alt with the left button already held = Alt+drag (also a file drag)
            heldFaceKey(k);   // Alt with a face key already held = Alt+that key (same held-input rule)
        }
        g_inDispatch = false;
        // A decoration may start MBIND_MOVE from this same modifier event, after this listener: look() again at idle:
        // by then the move is active and startNativeCarry runs (zero-motion title-bar hold, then Alt).
        if (isGrabModKey(e.keycode))
            armIdle(g_idleLook, [] { look(); });
        if (g_startedInDispatch) {
            info.cancelled = true;
            g_eatKeys.insert(e.keycode);
            return;
        }
        if (tryFaceKey(e.keycode, k, info))
            return;
        // lean gate: nothing else reaches a bind while a cube is open (the seat gate keeps it from apps). Alt
        // itself passes (no bind fires on a bare Alt; the seat gate still keeps it from the app): Hyprland must have
        // seen the press, or it drops the release that ends a switcher opened inside the cube.
        // (replaces "with Alt any non-cube key reaches Hyprland's binds"): in an open cube
        // ONLY the cube's own keys work (face keys, handled above in tryFaceKey). Every other key and shortcut is
        // gated, with or without Alt - Alt+Esc, Alt+F9, Super+N... never fire. The single exception: a
        // combo listed in pass_keys (default ALT + TAB) reaches Hyprland's binds; Tab alone does
        // nothing, so Alt+Tab opens the switcher; from
        // then on the keyboard rule (kbAway) hands every key to the switcher. WHY one config list and not a Tab
        // special case: the exception is named once (Config pass_keys), the gate only asks "is it in the list".
        // pass_keys lists full combos ("ALT + TAB, ALT + SHIFT + TAB"); a key passes when it is a combo's
        // key and exactly that combo's modifiers are held (Hyprland's own merged mask, the one its bind matching uses), no
        // matter what mod is.
        // Efficiency: the options and the merged modifiers are read only while a cube is shown at the
        // focus; a closed cube (every keystroke while typing) skips the gate as before, now without reading them.
        if (shownAtFocus()) {
            const auto&    opts    = Opts::get();
            const uint32_t held    = kbMods();
            const bool     passKey = !isMod(e.keycode) &&
                std::any_of(opts.pass_combos.begin(), opts.pass_combos.end(), [&](const auto& c) { return c.evdev == e.keycode && c.mods == held; });
            // the configured grab modifier's own key passes: Hyprland must see it held for
            // mod+pass_key (the switcher waits for its release); a bare modifier fires no bind and the seat gate keeps it
            // from the app. With mod = SUPER, Super+Tab works the same way.
            // likewise a modifier used by a pass combo (Shift of Alt+Shift+Tab, Super of a Super+Space combo): Hyprland sees
            // what is held for that combo; a bare modifier fires no bind and the seat gate keeps it from the app.
            if (!isGrabModKey(e.keycode) && !(modBit(e.keycode) & opts.pass_mods) && !passKey) {
                info.cancelled = true;
                g_keysGated.insert(e.keycode);
                return;
            }
        }
        if (isMod(e.keycode))
            return;
        // this key reaches Hyprland's binds now: a closed cube (every key, as stock) or a pass key (Alt+Tab) in an open one
        // (replaces Alt give-back at Tab; "the switcher jumped to its pick"): a modifier we
        // ate (the Alt that armed a carry during a window / file drag: g_startedInDispatch, because any key event
        // Hyprland sees ends its move drag, KeybindManager::ensureMouseBindState) goes back to Hyprland before a key that
        // Hyprland is going to see anyway: recorded as its own press, so binds and hl.is_key_down see it held (the
        // switcher stays in its held mode) and its release passes as usual. Any key, not only Tab.
        // KEPT because Alt+Tab needs it: without this call the switcher
        // opened by the Tab after a Super-drag + Alt does not see Alt held and jumps straight to its pick.
        giveBackEatenMods();
        // remember the window in Hyprland's move drag for this key event. Hyprland ends
        // that drag on this key before its bind runs (KeybindManager.cpp:389 ensureMouseBindState, bind at :409); if
        // the bind changes to a workspace the cube turns for, hkChangeWs carries the window.
        // Forgotten when this key event is done (idle: the bind ran synchronously).
        if (nativeMoveDrag()) {
            g_keyDragWin = pickCarryWindow();
            armIdle(g_idleKeyDrag, [] { g_keyDragWin.reset(); });
        }
    }
    // Pointer button events: track buttonsDown / trigger, end a button hold, and feed the drag/capture path.
    void onButton(IPointer::SButtonEvent e, Event::SCallbackInfo& info) {
        const bool pressed = e.state == WL_POINTER_BUTTON_STATE_PRESSED;
        g_dndBtn           = e.button;
        kbSync();
        guardHolds(0);
        // buttons down, trigger; hold.lua: the last button up ends a button hold (not a drag's)
        if (pressed) {
            dndHeld();                  // a drag that ended since leaves no note for the drag this press may start
            g_pressInCube = shownAtPointer(); // a held drop waits for a press made with no cube open.
            g_pressMods   = heldMods(); // a window drag this press starts keeps these as its own modifiers
            g_btnsDown.insert(e.button);
            setTrigger(2, e.button);
        } else {
            g_btnsDown.erase(e.button);
        }
        // the button hold ends when the last DRAG button goes up (before: the last of any buttons); other buttons
        // never hold, so their release changes nothing
        if (!g_open.empty() && !pressed && isDragBtn(e.button) && !dragBtnHeld()) {
            Glue::buttonReleased();
        }
        // rawmotion onButton. WHY no button set of its own:
        // a replay goes straight to the seat (replay="app") and never comes back here, so it equals g_btnsDown
        if (pressed) {
            if (g_state == PENDING && g_takenBtn) { // a second press while one is withheld
                if (!isDragBtn(e.button))
                    return; // another button is not the cube's: the withheld press stays as it is (g_press untouched)
                dropPending(); // a second drag button belongs to the cube
            }
            g_press             = e;
            g_inDispatch        = true;
            g_startedInDispatch = false;
            if (isDragBtn(e.button) && !kbAway())
                dragButton();
            g_inDispatch = false;
            if (g_startedInDispatch) {
                info.cancelled = true;
                g_takenBtn     = e.button;
            }
            return;
        }
        if (g_state != IDLE && g_state != PENDING && e.button == g_takenBtn && dragBtnHeld()) {
            // Seamless multi-button hold: past the threshold the drag belongs to every configured drag
            // button, so letting go of the one that started it while another is still held keeps turning; the drag ends
            // only with the last one (!dragBtnHeld(): the branch below). Before the threshold (PENDING) the click stays
            // with the button that pressed it, so a plain click is never lost.
            info.cancelled = true; // its press was the cube's, so is its release
            for (uint32_t b : g_btnsDown)
                if (isDragBtn(b)) {
                    g_takenBtn = b;
                    break;
                }
        } else if (g_state != IDLE && e.button == g_takenBtn) {
            info.cancelled = true;
            if (g_state == PENDING) { // never went past the threshold: a click, handed on as it happened
                g_state = IDLE;
                // Replay the click only if the pointer is still on the window that was pressed: a workspace change during the
                // press can move the pointer onto another window (the other screen); then the click is dropped, never sent
                // to the wrong window.
                if (g_pressSurf.lock() == g_pSeatManager->m_state.pointerFocus.lock())
                    replayClick(&e);
                g_state = PENDING; // so stop() reports the end
            }
            stop();
        } else if (g_state != IDLE && !g_takenBtn && isDragBtn(e.button) && !dragBtnHeld())
            stop(); // key started: ends with the last held drag button (the release itself still reaches binds / apps)
        armIdle(g_idleLook, [] { look(); }); // after Hyprland handled the release (a move drag ends there)
        // a mouse drag ends with its button. Every non-internal workspace change (Super+N, Alt+N, a number key,
        // the wheel) runs CMonitor::changeWorkspace -> releaseAllMouseButtons, which empties Hyprland's held-button
        // list; the real release later finds no held button and is dropped before the keybind manager, so a Super-drag
        // carried to another face kept following the pointer with no button down. Same rule
        // as Hyprland's own release path: no button down any more -> the move / resize drag ends (then look() lands
        // a carry the usual way). Key-held drags are untouched: this runs only on a button release.
        if (g_btnsDown.empty() && g_layoutManager->dragController() && g_layoutManager->dragController()->target())
            armIdle(g_idleRelease, [] {
                auto& dc = g_layoutManager->dragController();
                if (!g_btnsDown.empty() || !dc || !dc->target())
                    return;
                g_layoutManager->endDragTarget();
                look();
            });
    }
    // steps from one signed scroll value (value120 units; > 0 = down = the next face). Vertical and
    // horizontal scrolling both end here, so both have the same no-limit / reversal rules (one notch = one face, wraps;
    // a reversal starts a new sum, the engine interrupts the old direction).
    void wheelSteps(double v, bool open) {
        if (g_wheelAcc * v < 0)
            g_wheelAcc = 0; // a reversal: the part-notch belonged to the other way
        g_wheelAcc += v;
        const int steps = (int)(g_wheelAcc / 120.0); // toward zero
        g_wheelAcc -= steps * 120.0;
        if (steps == 0) {
            if (open && faceKeyHeld()) {
                takeSteer(Steer::Wheel);
                armSteerStill(); // a partial is still wheel activity, so the 100 ms clock restarts
            }
            return;
        }
        const int dir = steps > 0 ? 1 : -1;
        g_inWheelStep = true;
        for (int i = 0, n = std::abs(steps); i < n; ++i)
            Glue::wheel(dir);
        g_inWheelStep = false;
        takeSteer(Steer::Wheel);
        if (open)
            unpinToFollow(Steer::Wheel);
        // `open` is from before the step; a notch that OPENED the cube
        // (Alt + a held number, then the wheel) must start the number's 100 ms takeback too.
        if ((open || anyShown()) && faceKeyHeld())
            armSteerStill(); // only while a face key is held (the clock is the number's takeback)
    }
    // horizontal scrolling turns the cube like the wheel, inside the open cube
    // and with the mod to enter. INVERTED, like pushing: scroll left = the face on the right (the next face, as a drag to
    // the left), scroll right = the one on the left. ONE AXIS PER SCROLL FRAME: a tilt wheel sends left / right as their
    // own events, but a ball / round scroller or a touchpad sends both axes in one frame when moved diagonally; only the
    // stronger axis of that frame counts (|vertical| >= |horizontal| -> vertical), the other is dropped, so a diagonal
    // turns the cube once, never twice. WHY a frame: Hyprland emits one bus event per axis (aquamarine splits libinput's
    // scroll event, then sends pointer.frame, which is not on the event bus); the axes of one frame carry the same time,
    // so the frame is collected until an axis event with another time comes or the loop goes idle (SIdleOnce, no timer).
    // Both axes of a frame that is the cube's are cancelled (no bind, no app).
    struct SScrollFrame {
        bool     pending = false, open = false;
        uint32_t timeMs  = 0;
        double   v = 0, h = 0; // value120 units per axis, as the system delivers them (natural scrolling followed)
    } g_scroll;
    SIdleOnce g_idleScroll;
    void flushScroll() {
        if (!g_scroll.pending)
            return;
        const SScrollFrame f = g_scroll;
        g_scroll             = {};
        if (kbAway()) // keyboard rule (another program took the keyboard within this loop turn)
            return;
        wheelSteps(std::abs(f.v) >= std::abs(f.h) ? f.v : -f.h, f.open); // horizontal inverted
    }
    // Wheel: over an open cube always; on a closed cube, only with exactly the grab mod (no wheel / entry options).
    // no wheel pause any more (wheel_hold_ms removed). The cube lands when the last turn ends.
    // a still-held face key retakes after 100 ms with no further wheel or motion (same timer as the mouse).
    void onAxis(IPointer::SAxisEvent e, Event::SCallbackInfo& info) {
        kbSync();
        guardHolds(0);
        look();
        if (e.delta == 0 && e.deltaDiscrete == 0) {
            // a zero value is libinput's scroll stop (fingers lifted from a touchpad, the end of a continuous
            // scroll; a wheel never sends one): the scroll is over, its part-notch with it, whoever gets the event
            flushScroll();
            g_wheelAcc = 0;
        }
        if (kbAway()) // keyboard rule: the scroll is Hyprland's / the exclusive program's
            return;
        const bool open = shownAtPointer(); // the wheel acts under the pointer
        // entry needs exactly the mod (as Alt+N / Alt+drag): Super+Alt+wheel stays Omarchy's "next window in
        // group", Alt+Shift/Ctrl+wheel go to the app. Before: Alt + any other modifiers + wheel entered.
        // the same for horizontal scrolling (Alt+scroll left / right enters; before it went to Hyprland's binds).
        // Alt+wheel is allowed while dragging with Super, also sideways; without a drag it stays
        // Omarchy's group switch. The wheel asks what the number asks (faceKeyModsOk):
        // during a real window drag the drag's own modifiers (Super of a Super-drag) do not count; without a drag it is
        // exactGrab as before, so Super+Alt+wheel stays Omarchy's group switch.
        if (!open && !faceKeyModsOk())
            return;
        // not behind the lock screen (the scroll is the lock screen's; the engine never opens a cube in
        // front of it), not on a workspace without a face (no face to step from; the scroll stays the app's)
        if (!open && (locked() || excluded(pointerOrFocused())))
            return;
        if (!open && appExcluded()) // exclude covers Alt+wheel (the app scrolls)
            return;
        // whole steps from value120 (120 per notch; hi-res / free-spin wheels send fractions) summed per burst,
        // remainder carried; smooth sources (touchpad) send only a delta, 15 units = one notch (as the old
        // cube's wheel steps). A reversal starts a new sum (no pause rule). Before, a fraction gave 0 steps
        // (integer division) and every delta-only event counted as a full step.
        double v = e.deltaDiscrete != 0 ? (double)e.deltaDiscrete : e.delta * 8.0;
        // a touchpad scroll is scaled by Hyprland's / Omarchy's own touchpad scroll
        // speed (input:touchpad:scroll_factor, Omarchy 0.4), as Hyprland scales it for apps (it applies the factor only
        // after this event, InputManager onMouseWheel). The mouse wheel is unchanged: one notch = one face.
        static auto PTPFACTOR = CConfigValue<::Config::FLOAT>("input:touchpad:scroll_factor");
        if (e.source == WL_POINTER_AXIS_SOURCE_FINGER && *PTPFACTOR > 0)
            v *= *PTPFACTOR;
        // (scroll direction follows the system setting; both axes):
        // the cube scrolls the way the system does. Was: natural scrolling was undone here (relativeDirection INVERTED -> v = -v),
        // so the cube always went wheel-down = next face. Now libinput's value counts as it comes (as apps get it): with
        // natural_scroll on, both axes turn the other way, together. The horizontal "push" mapping (flushScroll,
        // -f.h) stays as decided for natural_scroll off and is NOT inverted a second time. With the setting off
        // (input / touchpad natural_scroll false) nothing changes. The inverted path needs a real libinput device and was
        // not tested in a nested session.
        dropPending(); // the cube's wheel; the press belonged to the cube
        info.cancelled = true; // the cube's scroll (also a zero / stop event and the weaker axis of a frame)
        if (v == 0 || !std::isfinite(v)) // a broken device's NaN / inf would poison the notch sum (no step limit: one notch = one face)
            return;
        if (g_scroll.pending && g_scroll.timeMs != e.timeMs)
            flushScroll(); // a new frame: the previous one is complete
        if (!g_scroll.pending)
            g_scroll = {.pending = true, .open = open, .timeMs = e.timeMs};
        (e.axis == WL_POINTER_AXIS_HORIZONTAL_SCROLL ? g_scroll.h : g_scroll.v) += v;
        armIdle(g_idleScroll, flushScroll);
    }
    // ================= which mouse holds a button (mouse unplugged mid-hold)
    // WHAT: every button a mouse presses is noted with that mouse (g_ptrHolds) until the same mouse lets it go. When a
    // mouse goes away, the buttons only it held are released one idle step later as if their release had come
    // (onButton), so the cube lands, the drag ends and the pointer is free again. A button another mouse still holds
    // stays held, and an idle mouse that goes away changes nothing (it holds no button).
    // WHY: an unplugged mouse sends no release, and Hyprland's mouse.button event does not say which mouse sent it (its
    // held-button list is not per mouse either), so the cube stayed open with the pointer pinned until a drag button was
    // clicked again on another mouse. CInputManager::onMouseButton does get the mouse (hooked below); the mouse's own
    // destroy signal says when it goes. This replaces that "click again" fallback; nothing else in the cube changes.
    // WHY one idle step (as for keyboards, watchKeyboards): the release runs outside the device's destroy signal,
    // which may still be emitting to Hyprland's own listener; the listener of the entry is dropped there too, not
    // inside its own call. WHY a withheld click is dropped, not clicked: its mouse is gone, the click never finished.
    // Its gate entries go with it (else a later release of that button on another mouse would be swallowed, as
    // guardHolds does for keys). Nothing runs while no button is held (empty list); exit() drops every listener.
    struct SPtrHold {
        uint32_t            button = 0;
        WP<IPointer>        ptr;
        CHyprSignalListener gone;
        bool                unplugged = false;
    };
    std::vector<SPtrHold> g_ptrHolds;
    SIdleOnce             g_idlePtrGone;
    void releaseGoneMice() {
        std::vector<uint32_t> btns;
        for (auto& h : g_ptrHolds)
            if (h.unplugged || h.ptr.expired())
                btns.push_back(h.button);
        std::erase_if(g_ptrHolds, [](const SPtrHold& h) { return h.unplugged || h.ptr.expired(); });
        for (auto b : btns) {
            if (std::any_of(g_ptrHolds.begin(), g_ptrHolds.end(), [b](const SPtrHold& h) { return h.button == b; }))
                continue; // another mouse still holds it
            if (!g_btnsDown.contains(b))
                continue;
            if (g_takenBtn == b)
                dropPending();
            g_btnSwallowed.erase(b);
            g_btnBlocked.erase(b);
            Event::SCallbackInfo info;
            onButton({.timeMs = (uint32_t)Time::millis(Time::steadyNow()), .button = b, .state = WL_POINTER_BUTTON_STATE_RELEASED, .mouse = true}, info);
        }
    }
    void notePointerButton(const IPointer::SButtonEvent& e, const SP<IPointer>& mouse) {
        if (!mouse)
            return;
        const auto same = [&](const SPtrHold& h) { return h.button == e.button && h.ptr.lock() == mouse; };
        if (e.state != WL_POINTER_BUTTON_STATE_PRESSED) {
            std::erase_if(g_ptrHolds, same);
            return;
        }
        if (std::any_of(g_ptrHolds.begin(), g_ptrHolds.end(), same))
            return;
        auto& h = g_ptrHolds.emplace_back(SPtrHold{.button = e.button, .ptr = mouse});
        h.gone  = mouse->m_events.destroy.listen([w = WP<IPointer>(mouse)] {
            for (auto& x : g_ptrHolds)
                if (x.ptr == w)
                    x.unplugged = true;
            armIdle(g_idlePtrGone, releaseGoneMice);
        });
    }
    using FMouseButton = void (*)(CInputManager*, IPointer::SButtonEvent, SP<IPointer>);
    void hkMouseButton(CInputManager* self, IPointer::SButtonEvent e, SP<IPointer> mouse) {
        ((FMouseButton)g_hkMouseButton->m_original)(self, e, mouse);
        notePointerButton(e, mouse);
    }
}

namespace SpaceCube::Input {
    // hook all eleven functions of HOOKS (dropDrag is optional) and listen for key/button/axis; if any hook is missing, unhook all and return false.
    bool init() {
        g_hkSendKey    = hookMangled("sendKeyboardKey", "_ZN12CSeatManager15sendKeyboardKeyEjj21wl_keyboard_key_state", (void*)hkSendKey);
        g_hkSendAxis   = hookMangled("sendPointerAxis", "_ZN12CSeatManager15sendPointerAxisEj15wl_pointer_axisdii22wl_pointer_axis_source34wl_pointer_axis_relative_direction",
                                     (void*)hkSendAxis);
        g_hkSendButton = hookMangled("sendPointerButton", "_ZN12CSeatManager17sendPointerButtonEjj23wl_pointer_button_state", (void*)hkSendButton);
        g_hkMouseDown  = hookMangled("processMouseDownNormal", "_ZN13CInputManager22processMouseDownNormalERKN8IPointer12SButtonEventEN9Hyprutils6Memory14CSharedPointerIS0_EE",
                                     (void*)hkMouseDown);
        g_hkUnified    = hookMangled("mouseMoveUnified", "_ZN13CInputManager16mouseMoveUnifiedEjbbSt8optionalIN9Hyprutils4Math8Vector2DEEb", (void*)hkUnified);
        g_hkChangeWs   = hookMangled("changeWorkspace", "_ZN6Config7Actions15changeWorkspaceEN9Hyprutils6Memory14CSharedPointerIN9Workspace12CHLWorkspaceEEE", (void*)hkChangeWs);
        g_hkMoveToWs   = hookMangled("moveToWorkspace", "_ZN6Config7Actions15moveToWorkspaceEN9Hyprutils6Memory14CSharedPointerIN9Workspace12CHLWorkspaceEEEbSt8optionalINS3_IN7Desktop4View7CWindowEEEE",
                                     (void*)hkMoveToWs); // a follow move carries the moved window
        g_hkMove       = hookMangled("move", "_ZN7Pointer15CPointerManager4moveERKN9Hyprutils4Math8Vector2DE", (void*)hkMove);
        g_hkMouseButton = hookMangled("onMouseButton", "_ZN13CInputManager13onMouseButtonEN8IPointer12SButtonEventEN9Hyprutils6Memory14CSharedPointerIS0_EE",
                                      (void*)hkMouseButton); // which mouse pressed (notePointerButton)
        g_hkRelMotion   = hookMangled("sendRelativeMotion", "_ZN24CRelativePointerProtocol18sendRelativeMotionEmRKN9Hyprutils4Math8Vector2DES4_",
                                      (void*)hkRelMotion); // raw motion for pointer-locked apps
        g_hkWarpAbs     = hookMangled("warpAbsolute",
                                      "_ZN7Pointer15CPointerManager12warpAbsoluteEN9Hyprutils4Math8Vector2DENS1_6Memory14CSharedPointerI4IHIDEENS4_12CWeakPointerIN10Aquamarine7IOutputEEE",
                                      (void*)hkWarpAbs); // VM / remote absolute pointers drag the cube like the mouse
        for (auto** hk : HOOKS)
            if (!*hk) {
                unhookAll();
                return false;
            }
        g_hkDropDrag = hookMangled("dropDrag", "_ZN21CWLDataDeviceProtocol8dropDragEv", (void*)hkDropDrag); // optional
        g_lKey      = Event::bus()->m_events.input.keyboard.key.listen([](IKeyboard::SKeyEvent e, Event::SCallbackInfo& i) { onKey(e, i); });
        g_lBtn      = Event::bus()->m_events.input.mouse.button.listen([](IPointer::SButtonEvent e, Event::SCallbackInfo& i) { onButton(e, i); });
        g_lAxis     = Event::bus()->m_events.input.mouse.axis.listen([](IPointer::SAxisEvent e, Event::SCallbackInfo& i) { onAxis(e, i); });
        // 3- / 4-finger touchpad swipes: a swipe that begins while the cube is shown under the pointer is the cube's
        // (nothing: no menu, console or fullscreen gesture, no app), begin to end (Gates::SGestureGate says why). WHY the
        // bus and not a hook: CInputManager::onSwipeBegin / Update / End emit these first and return when cancelled,
        // before CTrackpadGestures and the pointer-gestures protocol; listeners go with the plugin (reset in exit).
        // No gesture-type code: every swipe is treated the same; other screens stay free (shownAtPointer).
        g_lSwipeBegin  = Event::bus()->m_events.gesture.swipe.begin.listen([](IPointer::SSwipeBeginEvent, Event::SCallbackInfo& i) {
            if (g_swipe.begin(shownAtPointer() && !kbAway()))
                i.cancelled = true;
        });
        g_lSwipeUpdate = Event::bus()->m_events.gesture.swipe.update.listen([](IPointer::SSwipeUpdateEvent, Event::SCallbackInfo& i) {
            if (g_swipe.update())
                i.cancelled = true;
        });
        g_lSwipeEnd    = Event::bus()->m_events.gesture.swipe.end.listen([](IPointer::SSwipeEndEvent, Event::SCallbackInfo& i) {
            if (g_swipe.end())
                i.cancelled = true;
        });
        // pinches: the same rule, begin to end (Hyprland 0.57.2 onPinchBegin / Update / End emit and return the same way)
        g_lPinchBegin  = Event::bus()->m_events.gesture.pinch.begin.listen([](IPointer::SPinchBeginEvent, Event::SCallbackInfo& i) {
            if (g_pinch.begin(shownAtPointer() && !kbAway()))
                i.cancelled = true;
        });
        g_lPinchUpdate = Event::bus()->m_events.gesture.pinch.update.listen([](IPointer::SPinchUpdateEvent, Event::SCallbackInfo& i) {
            if (g_pinch.update())
                i.cancelled = true;
        });
        g_lPinchEnd    = Event::bus()->m_events.gesture.pinch.end.listen([](IPointer::SPinchEndEvent, Event::SCallbackInfo& i) {
            if (g_pinch.end())
                i.cancelled = true;
        });
        // Release rule, seat side: the seat gate withholds a release only from the surface it withheld the press
        // from. A new keyboard focus got every key still down in wl_keyboard.enter (SeatManager.cpp:215-235,
        // getKeysFromAllKBs), so their releases are now that surface's: forget the blocked presses at once (synchronous,
        // not at idle: the release can be the next event). WHY: Alt pressed while the cube was shown
        // (blocked from the app), then Alt+Tab opened the switcher; Alt's release was dropped here, Hyprland's release
        // bind / Quickshell onReleased never ran and the submap stayed alttab. Now: Alt+Tab in an open cube, Alt up ->
        // submap default at once.
        g_lKbFocus  = g_pSeatManager->m_events.keyboardFocusChange.listen([] {
            g_keysBlocked.clear();
            armIdle(g_idleKb, [] { kbSync(); });
        });
        g_kbWasAway = kbAway();
        g_wasDrag   = nativeMoveDrag();
        g_ready     = true;
        return true;
    }

    // Unhook and drop timers. Glue::landAll already ran, so we do not emit a stop event into a dying engine.
    void exit() {
        clickPendingNow(); // unload sends the withheld click whole (press + release)
        g_state = IDLE; // no stop event (the engines are landed by Glue::landAll before)
        G = {}, g_handSet = false;
        g_lKey.reset();
        g_lBtn.reset();
        g_lAxis.reset();
        g_lSwipeBegin.reset();
        g_lSwipeUpdate.reset();
        g_lSwipeEnd.reset();
        g_lPinchBegin.reset();
        g_lPinchUpdate.reset();
        g_lPinchEnd.reset();
        g_swipe = {}, g_pinch = {};
        s_m.reset(), s_rx.clear();
        g_abs.reset();
        g_lKbFocus.reset();
        g_lKbs.clear(); // keyboard destroy listeners
        for (auto& e : g_kbScratch) // the kept xkb scratch states (kbKeyMods)
            xkb_state_unref(e.st);
        g_kbScratch.clear();
        g_ptrHolds.clear(); // mouse destroy listeners (which mouse holds a button)
        unhookAll();
        // a held-back pointer focus is applied now, not dropped with the idle work (focus waited for a move)
        if (g_idleRefocus.src) {
            dropIdle(g_idleRefocus);
            refocusCb(nullptr);
        }
        for (auto* sl : {&g_idleRefocus, &g_idleLook, &g_idleRelease, &g_idleKeyDrag, &g_idleKb, &g_idleTrig, &g_idleScroll, &g_idleRetake, &g_idleKbGone, &g_idlePtrGone}) // + scroll frame; + retake; + keyboard / mouse gone
            dropIdle(*sl);
        g_scroll = {};
        if (g_steerStill) // the one timer (kSteerStillMs)
            wl_event_source_remove(g_steerStill);
        g_steerStill = nullptr;
        g_open.clear();
        g_ready = false;
    }

    bool ready() { // hooks installed; main.cpp skips Glue/PageNumber and reload landing when this is false (inert)
        return g_ready;
    }

    // the last open cube is gone (setOpen / landed): the carry session ends with it
    static void cubeClosed() {
        // the 100 ms takeback clock ends with the cube; a cube opened again within 100 ms
        // must not get the old clock's retake (the timer's own anyShown / faceKeyHeld check stays the guard).
        if (g_steerStill)
            wl_event_source_timer_update(g_steerStill, 0);
        g_carrySession = false, g_carryMon.clear();
        g_carryWin.reset(), g_carryPicked = false;
        takeSteer(Steer::None);
    }

    // A screen that goes away ends its drag at once and
    // frees the pointer. WHY: Glue::forget lands the removed screen's cube and drops its engine, but the hand kept its name:
    // the capture stayed ("follow"), and once another screen's cube opened the still-held button pinned the pointer and turned
    // nothing ("inside the cube a pressed mouse behaves like a pressed mouse", whenever it was pressed).
    // Only a hand on that screen ends; a drag on another screen goes on.
    void monitorGone(const std::string& mon) {
        if (g_handSet && G.mon == mon)
            stop();
    }

    void setOpen(const std::string& mon, bool open) {
        if (open) {
            g_open.insert(mon);
            // a cube that opens for any reason while a face key is still held turns to
            // that key's face at once (kbBackRetake, at loop idle). Skip when a wheel step or drag on this screen opened
            // it: gives the wheel / mouse the 100 ms standstill takeback instead of yanking back at 0 ms.
            if (!g_inWheelStep && !(g_state == PINNED && g_handSet && G.mon == mon) && !SpaceCube::Input::heldFaceKeys(mon).empty()) {
                g_retakeArmed = true;
                armIdle(g_idleRetake, [] {
                    kbBackRetake();
                    g_retakeArmed = false;
                });
            }
            return;
        }
        g_open.erase(mon);
        if (auto M = Glue::monByName(mon))
            M->m_blurFBDirty = true; // as when landing: the first frame after the cube rebuilds the blur cache
        scheduleRefocus();
        // a cube forced to land (a workspace
        // moved screens, lock, a switch it does not turn for) ends a drag on it; the pointer must not stay pinned on a closed cube.
        // engine->land() set it IDLE before this call, so stop()'s endDrag does nothing there.
        if (g_handSet && G.mon == mon && G.begun)
            stop();
        if (g_carrySession && mon == g_carryMon) { // the carry's own cube landed: the carry ends here (see g_carryMon)
            g_carrySession = false;
            g_carryMon.clear();
            g_carryWin.reset(), g_carryPicked = false;
        }
        // a landing clears the leftover part-notch, also while another screen's cube stays open (it
        // was cleared only with the last cube, so half a notch from the landed screen added to the next scroll on the other
        // one).
        g_wheelAcc = 0;
        if (g_open.empty())
            cubeClosed();
    }

    // `mon` = the monitor of the engine that asks (Glue sends a workspace change to the
    // workspace owner's engine, which need not be the focused monitor); "" = the focused monitor (Input's own callers).
    static PHLMONITOR monOrFocused(const std::string& mon) {
        return mon.empty() ? Desktop::focusState()->monitor() : Glue::monByName(mon);
    }
    // IHost: a pointer button is still down (button hold); none during Alt+Tab. (Rule,
    // in short: a held button always keeps the cube open, no matter when it was pressed): g_btnStale (a button held THROUGH Alt+Tab never
    // held the pick's cube) is gone. WHY: an Alt+Tab pick with the button still down landed under the hand, and a file
    // drag dropped on that release.
    bool buttonsDown(const std::string& mon) { // a held drag button (option drag_buttons), no other button
        if (!dragBtnHeld() || kbAway())
            return false;
        // the button holds only the
        // cube it drags (the hand's), else the one under the pointer, and never a second one: a cube a program opens on the other
        // screen lands by itself
        const auto pm = pointerMon();
        return (g_handSet ? G.mon == mon : (pm && pm->m_name == mon)) && !Glue::heldByOther(mon, 0);
    }
    // (same rule for numbers): every face key down now, {evdev + 8, its face}, also one pressed before the cube
    // opened or during Alt+Tab; none while the switcher is up. Engine::captureKeyHolds holds them.
    std::vector<std::pair<int, int>> heldFaceKeys(const std::string& mon) {
        std::vector<std::pair<int, int>> v; // oldest press first (the engine keeps that order: the newest steers)
        const auto M = monOrFocused(mon);
        if (!kbAway())
            for (auto k : keysByPress())
                if (const int f = Opts::faceOfEvdev(k - 8); canGo(M, f) && M && !Glue::heldByOther(M->m_name, (int)k)) // only keys that can navigate here hold.
                    v.emplace_back((int)k, f);
        return v;
    }
    bool locked() { // IHost: session locked (wrappers the file-local locked())
        return ::locked();
    }
    bool own() { // the workspace change about to run was asked for by the engine itself
        return g_own;
    }

    // workspace.active (Glue): the one place a carry follows. A window still in Hyprland's move drag is taken
    // out of it for a workspace the cube turns for (paths that change the workspace without changeWorkspace, e.g.
    // focusing a window elsewhere); then the carried window moves there, exactly once per change.
    void workspaceShown(const PHLWORKSPACE& ws) {
        if (g_inCarryFollow || !ws || Hypr::wsSpecial(ws))
            return;
        // a window in Hyprland's move drag rides along whatever made the change, also a path that
        // never runs changeWorkspace (a program's follow move of another window, focusing a window elsewhere); its own screen
        // only (onDragMonitor). WHY: this was limited to the cube's own changes (hand, carry, face key), so such a
        // switch left the window behind, still in Hyprland's drag.
        if (nativeMoveDrag() && cubeTurnsFor(ws) && onDragMonitor(ws))
            dropNativeCarry();
        if (g_carrySession)
            followCarryTo((int)Hypr::wsNum(ws));
        // a held number takes over an Alt+Tab or dock workspace switch while the cube is open: the pick
        // switches, then the newest held number turns the cube back to its face (intended, not a bug)
        if (g_retakeArmed && !g_own)
            armIdle(g_idleRetake, [] {
                kbBackRetake();
                g_retakeArmed = false;
            });
        // (back to the number exactly the same way as a workspace change, triggered only once): any other
        // workspace switch on the screen whose open cube a number holds (a program's IPC dispatch, focusing a window there,
        // xdg-activation) turns the cube there, then the newest held number takes over again after the held number's 100 ms
        // takeback (armSteerStill), as after a briefly tapped second number. WHY: before only the keyboard coming back (Alt+Tab)
        // re-armed it; a program switch left the cube on the program's workspace. Only while the number
        // steers (the mouse and the wheel have their own takeback), not the cube's own switch, not while another program has
        // the keyboard (kbSync), and only that screen (heldFaceKeys(mon) skips keys another screen's cube holds, so
        // a switch on the other screen does not pull this one).
        else if (const auto M = ws->m_monitor.lock(); !g_own && !g_inWheelStep && g_steer == Steer::Number && cubeShown(M))
            if (const auto hk = SpaceCube::Input::heldFaceKeys(M->m_name); !hk.empty() && hk.back().second != Glue::faceOf(M->m_name, Hypr::wsNum(ws))) {
                takeSteer(Steer::External);
                armSteerStill();
            }
    }
    void releaseHandAfterExternalWs(const std::string& mon) {
        g_handReleased = true; // hkChangeWs need not run it again for the same change
        // A switch on another screen
        // neither unpins the hand nor drops a withheld click there; only a switch on the hand's own screen does
        if (g_handSet && G.mon != mon)
            return;
        if (!g_inWheelStep)
            g_wheelAcc = 0; // another input switched the workspace (a bind, Alt+Tab, a script): the scroll is over
        // a non-mouse workspace change takes steering (numbers, wheel, binds, Alt+Tab)
        // and frees the pointer. It must not end the logical cube gesture or the carry.
        // While Hyprland's own move drag (MBIND_MOVE) is still held the capture stays as it is: that drag and its button
        // are Hyprland's (its carry rules). Without a held button, numbers unpin.
        if (nativeMoveDrag())
            return;
        if (g_state == IDLE && g_steer == Steer::Mouse)
            takeSteer(Steer::External);
        if (g_state != IDLE)
            unpinToFollow(g_steer == Steer::Wheel ? Steer::Wheel : (g_steer == Steer::Number ? Steer::Number : Steer::External));
    }

    bool switchTo(const std::string& mon, int id) { // the real workspace switch (companion of luaSwitchTo)
        const auto M = Glue::monByName(mon);
        if (!M)
            return false;
        if (M->m_activeWorkspace && Hypr::wsNum(M->m_activeWorkspace) == id)
            return true;
        if (!canGo(M, Glue::faceOf(mon, id))) // the shared check (one of this monitor's faces, not owned by another monitor)
            return false;
        auto ws = Hypr::wsFind(id);
        if (!ws)
            ws = Hypr::wsCreate(id, M);
        if (!ws || ws->m_monitor != M)
            return false;
        // hkChangeWs moves a carried window along
        g_own  = true;
        auto r = ::Config::Actions::changeWorkspace(ws);
        g_own  = false;
        ws->ready(); // after the switch, as Hyprland's own changeWorkspace does (a no-op for an existing workspace)
        return r.has_value() && M->m_activeWorkspace == ws;
    }

    void resetDrag() { // preReload: drop any in-flight hand so a new config does not inherit a stale grab
        // a withheld press is not a stale grab; nothing of it depends on the config (press, hand and
        // button are kept; engines are looked up by monitor name, so Glue::reloaded's fresh ones are found). It ends as
        // always: its release = the click, the cube turning = the cube's.
        if (g_state == PENDING && g_takenBtn)
            return;
        G = {}, g_handSet = false;
        // and the capture with it: a reload mid-drag left PINNED, so hkMove ate every motion until release
        g_state = IDLE, g_takenBtn = 0, g_acc = {};
    }

    void landed() { // the open set is cleared at once, the held-back focus caught up
        g_open.clear();
        scheduleRefocus();
        cubeClosed();
    }

}
