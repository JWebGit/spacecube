// SpaceCube rendering: live faces (offscreen, Hyprland's own window rendering), the ring, the backdrop. BSD-3-Clause.
#pragma once
#include <hyprland/src/desktop/DesktopTypes.hpp>
#include <string>
namespace SpaceCube::Draw {
    bool        openGL(); // Hyprland draws with its OpenGL renderer (the cube's drawing needs it)
    bool        init(); // hooks + listeners; false if a hook failed
    void        exit(); // frees GL objects and framebuffers
    void        forgetMonitor(PHLMONITOR m); // a monitor went away: free its face cache
    void        more(PHLMONITOR m);          // the writer's clock runs on: its frame start fires next frame
    inline bool inFrameStart = false; // true while the frame-start writers run (Cube::set: their writes are the tick)
}
