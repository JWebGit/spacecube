# Changelog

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
