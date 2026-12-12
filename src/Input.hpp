// SpaceCube input: everything the cube needs from the keyboard and pointer. BSD-3-Clause.
// WHAT:
//   * trigger: which key / button fired what is happening now (the hold rule, the same-workspace rule)
//   * gate: while a cube is open nothing reaches apps or binds (keys, buttons, wheel), except the
//               pass_keys combos (default Alt+Tab) and the face keys; the pointer focus is held back and caught
//               up after landing
//   * same: a switch request to the workspace already shown (Hyprland fires no event for it)
//   * drag: Alt + left drag turns the cube with the hand's relative motion; a press on an open cube grabs it;
//               Alt during Hyprland's own window drag carries the window
// HOW: gate, trigger, same-workspace rule, switch, capture state machine and drag rules in one file, with a fixed
// order of steps per event.
// WHY hooks and not only bus cancels: bus cancels miss deco axis input, held-button bookkeeping and
// refocus moves. WHY all eleven hooks or none: a half gate (keys blocked, clicks not) or a drag without the
// motion hook is worse than none; without them the plugin stays inert and says so.
#pragma once
#include <hyprland/src/desktop/DesktopTypes.hpp>
#include <string>
#include <utility>
#include <vector>

namespace SpaceCube::Input {
    bool        init(); // hooks + listeners; false: a hook is missing, nothing installed
    void        exit();
    bool        ready();

    void        setOpen(const std::string& mon, bool open); // the engine opened / landed a cube on mon
    void        monitorGone(const std::string& mon); // a removed monitor ends the drag whose hand is on it
    bool        buttonsDown(const std::string& mon); // hold rule, per screen
    std::vector<std::pair<int, int>> heldFaceKeys(const std::string& mon); // face keys down now that can go on mon ("" = focused) {evdev + 8, face}
    bool        locked();
    bool        own();         // inside our own workspace switch (switchTo)
    void        workspaceShown(const PHLWORKSPACE& ws); // workspace.active: a carried window follows here
    void        releaseHandAfterExternalWs(const std::string& mon); // unpin pointer after a non-mouse navigation (do not end the gesture)
    bool        switchTo(const std::string& mon, int ws);
    void        landed();      // every cube was landed at once (lock, reload, unload)
    void        resetDrag();   // config reload: the drag state starts fresh
}
