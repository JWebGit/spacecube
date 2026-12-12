// SpaceCube glue: the motion engines on Hyprland. BSD-3-Clause.
// WHAT: one CEngine per monitor (Engine.hpp), its IHost on Hyprland (clock, workspaces, the core's state write,
// open / close), the events that drive it (workspace.active, workspace.moveToMonitor, monitors, lock, reload,
// frame start) and the small rules around it: ring size, pointer hide, Alt+wheel.
// WHY one place: these are the parts that know both the engine and Hyprland; Input.cpp only feeds them input.
#pragma once
#include "Engine.hpp"
#include <hyprland/src/desktop/DesktopTypes.hpp>
#include <string>
#include <vector>

namespace SpaceCube::Glue {
    void        init();     // engines for every monitor, the event listeners, the frame start
    void        exit();
    void        reloaded(); // config.reloaded: fresh engines (as at load)
    CEngine*    engine(const std::string& mon, bool create);
    PHLMONITOR  monByName(const std::string& n); // Hyprland monitor by name, or null
    CEngine*    focused(); // the focused monitor's engine (created if missing; null: no monitor)
    void        keyReleased(int key);
    void        buttonReleased();
    void        releaseHolds();        // another program took the keyboard (keyboard rule): every engine drops its holds as if all were released
    void        noteHold(int key, int ws); // record a navigating key as a hold/steer source
    void        retakeHeld();           // still-held face key takes steering at once (every open cube holding a number)
    bool        heldByOther(const std::string& mon, int key); // another open cube already holds this key (0 = the drag button)
    bool        liveMon(const PHLMONITOR& m); // a real, ready screen: enabled, not Hyprland's fallback
    void        forget(PHLMONITOR m);
    void        landAll();
    void        frameStart(const std::string& mon); // Render.cpp onPre: the engine eases one frame (its write is this frame)
    int         ringSize(const std::string& mon, int a, int b);
    void        wheel(int dir);
    void        pointerMoved(); // the pointer moved while a cube is open: hidden only on a screen whose cube is shown
    // one limit, faceLimit: every monitor has its own faces, as Omarchy
    // numbers its workspaces (monitor-workspaces.lua: block * 10 + slot, kept in $XDG_STATE_HOME/omarchy/monitors/workspaces).
    // Face k on a monitor = workspace base + k, base = that monitor's block * 10 (0 without the file / on one monitor),
    // Omarchy's 10 slots on every monitor (the same rule on every screen), the
    // spare face only while the block is not full. A workspace that sits on this monitor outside that range (a guest: moved in from another
    // monitor and not renumbered) gets a face after the block and goes back with the workspace.
    // Alt+number from a workspace without a face still goes to face n of this monitor.
    int         wsBase(const std::string& mon);
    void        basesStale(); // Omarchy's block file may have changed: check it on the next wsBase (events, no timer)
    int         faceLimit(const std::string& mon); // this monitor's block: Omarchy's 10 slots, on every monitor
    std::vector<long> guests(const std::string& mon); // workspaces on this monitor outside its block, by id (faces faceLimit + 1 ...); frozen while its cube is open
    std::vector<long> liveGuests(const std::string& mon); // the same, always from Hyprland (taken by opened())
    bool        onOtherMonitor(const std::string& mon, int face); // a block face whose workspace is on another monitor
    bool        omarchyFocus(int face); // Omarchy's Super+face (o.workspaces.focus): brings it back and shows it
    int         faceOf(const std::string& mon, long wsId); // 1..kMaxFaces, or > kMaxFaces: no face
    long        wsOf(const std::string& mon, int face);
}
