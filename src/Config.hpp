// SpaceCube config options (plugin:spacecube:*). BSD-3-Clause.
// WHAT: every option of the plugin, look and behaviour. The rest of the plugin reads get(),
// which copies Hyprland's live CValues into one snapshot (see get() / read() in Config.cpp).
// config.reloaded (main.cpp) also calls read() and then rebuilds engines; get() must not wait for that
// event, because hl.config updates the CValues without firing it.
// only six options are registered (mod, drag_buttons, face_keys, pass_keys, exclude,
// wallpaper_live); everything else, the page number included, is a fixed value.
// A config that sets an unknown key gets Hyprland's config error for that key.
#pragma once
#include "Engine.hpp"
#include <cstdint>
#include <string>
#include <vector>

namespace SpaceCube::Opts {
    inline constexpr const char* DEFAULT_FACE_KEYS = "1,2,3,4,5,6,7,8,9,0"; // the default and every fallback of face_keys

    // only mod, drag_buttons, face_keys, pass_keys, exclude and wallpaper_live are
    // options (registerAll). Every other value here is FIXED at its former default: nothing reads it from the config.
    struct SOptions {
        float                    zoom               = 0.85f;    // zoomed-out camera: front face at zoom * (1 - gap) of the screen
        float                    pitch              = 18.f;     // degrees looking down on the ring while zoomed out
        float                    pitch_lift         = 0.3f;     // camera rise with the pitch (face half-heights per sin(pitch))
        float                    fov                = 45.f;     // vertical field of view in degrees
        float                    gap                = 0.10f;    // space between faces (fraction of a face)
        float                    window_explode     = 0.035f;   // windows float this far in front of their face (fraction of the face width)
        uint32_t                 panel_color   = 0xb3111111u; // ARGB of the panel behind every face (windows float in front of it); 70% face background (0xb3), each window its own Hyprland opacity, nothing darkens by angle
        float                    edge_aa            = 1.5f;     // outer edges only, 1.5. THE smoothing width in px for every edge on the cube (sheet rims, window outer outlines and rounded corners; nothing inside a window; 0 = off)
        float                    backdrop_blur      = 82.f;     // Gaussian sigma (px at 1920 wide) of the wallpaper backdrop
        float                    backdrop_brightness = 0.8f;
        bool                     wallpaper_live     = true;     // redraw the backdrop when the wallpaper (background/bottom layer) changes

        // ---- behaviour
        SMotionOpts motion;                 // durations, drag feel
        int         min_faces     = 4;
        // a window tagged omarchy-minimized-from-N occupies face N
        std::string mod           = "ALT";  // mod+drag grab, mod+face_key and mod+wheel (closed-cube entry; exactly these modifiers)
        uint32_t    mod_mask      = 0;      // `mod` parsed once into HL_MODIFIER_* bits (read(); ALT if nothing valid)
        std::string face_keys     = DEFAULT_FACE_KEYS; // list (position = face) and/or pairs KEY=N, comma-separated
        // the buttons that are the cube's drag button, Hyprland bind style ("mouse:272" =
        // left, "mouse:274" = middle, "mouse:273" = right; comma list to add more). Only these enter with mod (mod+drag,
        // held button + mod), hold the open cube, drag / turn it and take it over; other buttons do nothing in the cube.
        std::string drag_buttons  = "mouse:272";
        std::vector<uint32_t> drag_btns; // evdev button codes parsed from drag_buttons (left if nothing valid)
        std::string exclude  = "";     // windowrule-style regex on the class under the pointer: every mod entry (drag, face key, wheel, file drag) passes to those apps
        std::vector<std::pair<uint32_t, int>> face_key_map; // {evdev code, face}, built from face_keys
        // full combos in bindings.lua style, comma-separated ("ALT + TAB, ALT + SHIFT + TAB").
        // A combo passes only with exactly its modifiers held, independent of mod (the cube's entry modifier).
        std::string pass_keys     = "ALT + TAB"; // the default, Tab alone passes nothing
        struct PassCombo { uint32_t evdev; uint32_t mods; }; // mods = HL_MODIFIER_* bits
        std::vector<PassCombo> pass_combos; // built from pass_keys
        uint32_t               pass_mods = 0; // union of the combos' modifiers (their keys pass the gate, see Input.cpp)
        // the page number has no options; its fixed values live in PageNumber.hpp SOpts
    };

    void            registerAll();
    void            read(); // copy every registered CValue into g_opts (same object; engines hold &g_opts.motion)
    const SOptions& get();  // read() then return the snapshot — always matches live hl.config / getoption
    // evdev code of a configured face key, or 0; faceOfEvdev returns 0 if unbound
    int             faceOfEvdev(uint32_t evdev);
    void            applyFaceKeys(const std::string& spec); // parse list / pairs into face_key_map
    void            applyPassKeys(const std::string& spec); // parse pass_keys into pass_combos
    uint32_t        modBitOfName(const std::string& upperName); // "ALT" / "SUPER" / ... -> HL_MODIFIER_* bit, 0 = not a modifier
}
