# Changelog

## 1.0.4
- Releasing a drag now zooms back to the desktop with the same ease-in-out curve as the number-key landing, so the sluggish zoom tail at the end of a drag landing is gone. Drag landing timing is unchanged from 1.0.3.
- Simpler landing code: the separate special-case curve for drag landing was removed.
- New unit tests cover drag landing timing, how the zoom curve behaves during landing, and a regression check for leftover turn state from a number-key release.

## 1.0.3
- Offscreen face and backdrop buffers now attach a per-monitor stencil buffer (cleared per pass with write mask restored), so desktop layers and widgets using `blur` + `ignore_alpha` no longer leave a faint rectangular blur box on cube faces.
- Translucent windows on cube faces now render directly with their own Hyprland opacity so rear cube faces show through cleanly while rotating; desktop window blur returns as soon as the cube closes. Removes 3 offscreen passes and 3 scratch framebuffers per monitor.

## 1.0.2
- Windows with square corners (`rounding = 0`, Omarchy's default) keep square border corners on the cube instead of a small curved notch.
- Safety: the plugin stays off with a clear message when Hyprland does not use its OpenGL renderer; a scroll value that is not a number is ignored; a screen without a size yet is drawn normally, without the cube; with two keyboards, a modifier handed back to Hyprland is recorded for the keyboard that holds it; a carried window no longer leaves an empty workspace behind when the focus jumps to another screen.
- Less work per key press: modifier lookups reuse one keyboard state, and key names in the options are resolved on one keymap per read.
- Omarchy listing description (`manifest.json`) updated.

## 1.0.1
- Hyprland 0.57.2 fixes: a newly created workspace is made ready after the cube's face switch and carry follow, like Hyprland's own actions; the recorded key release matches the key code; windows that suggest no border are drawn without one on the cube.
- `make hyprpm` replaces `spacecube.so` by rename instead of copying over it in place.
- Omarchy listing description updated.

## 1.0.0
First public release.
- A desktop cube for Hyprland 0.57 and Omarchy 4.6: every workspace change turns the cube; Alt+drag, Alt+number
  and Alt+wheel open it.
- One cube per screen, following Omarchy's per-monitor workspace blocks (`~/.local/state/omarchy/monitors/workspaces`):
  at least 4 faces, a spare empty face up to 10, workspaces moved in from another screen added after the 10 slots.
- Six options: `mod`, `drag_buttons`, `face_keys`, `pass_keys`, `exclude`, `wallpaper_live`.
- Install with `hyprpm` (`hyprpm.toml`); Omarchy plugin listing (`manifest.json`, `Service.qml`); status via
  `hyprctl spacecube`; unit tests via `make test` (motion engine, bounded file reader, input gates).
