# SpaceCube

[![License: BSD-3-Clause](https://img.shields.io/badge/license-BSD--3--Clause-blue.svg)](LICENSE)

**Your workspaces, turning on a desktop cube.**

A desktop-cube workspace switcher plugin for Hyprland 0.57 (Lua config) on Omarchy 4.6. Written from scratch.
The cube's faces are your workspaces, drawn live, and the real workspace always follows the front face.
The behaviour in detail is in [docs/BEHAVIOUR.md](docs/BEHAVIOUR.md).

![SpaceCube turning between two workspaces: a video playing on one face, code and a spectrum on the next, in front of the nebula wallpaper](preview.png)

![SpaceCube demo: workspace changes turn the cube, then an Alt+drag spins it with a slight tilt while the video keeps playing on its face](docs/demo.webp)

Version `1.0.3`.

## In short
- Any workspace change, whatever caused it (a bind, a script, `hyprctl`, a program), opens the cube and
  turns it there.
- The cube's own ways in use the entry modifier (`mod`, Alt by default): Alt+number, Alt+left-drag, Alt+wheel.
- Inside the open cube only the cube's navigation works: the face keys, left-drag (turn and tilt), the
  wheel (one notch = one face), and `pass_keys` (Alt+Tab by default). Everything else on that screen is blocked.
- The cube stays open while a face key or a drag button is held, or while the wheel is turning, and
  lands once nothing is held and it reached its target.
- One cube per screen. The mouse works on the screen under the pointer, the keyboard on the screen with the focus.

## Requirements
- **Omarchy 4.6** with **Hyprland 0.57.2** and its Lua config (`~/.config/hypr/hyprland.lua`). Tested on exactly
  Hyprland `0.57.2`; a plugin must be built against the exact Hyprland it runs in, so another version needs a rebuild
  (see [After a Hyprland update](#after-a-hyprland-update)).
- Omarchy's per-monitor workspace blocks (`~/.local/state/omarchy/monitors/workspaces`); without that file each
  monitor simply uses faces 1..10.
- A GPU and driver with OpenGL ES 3.2 (the cube draws with `GLES3/gl32.h`).

## Install

SpaceCube is a native Hyprland plugin, so it is built by `hyprpm`.

**1. hyprpm.** `hyprpm` is a separate package on Omarchy and is not installed by default. If `hyprpm` is
missing, install it with:

```bash
omarchy pkg add hyprpm
```

(or Install → Package in the Omarchy menu). It installs only the hyprpm package and does not upgrade Hyprland.

**2. Build dependencies.** hyprpm clones and builds the plugin on your machine, which needs `git`, `cmake`, `cpio`,
`pkg-config`, `make`, `gcc` and `g++` (a C++23 compiler), plus the `hyprland` package with its headers
(`pkg-config hyprland` must work). The plugin itself is built against the headers of `pixman`, `libdrm`, `pango`/`cairo`, `libinput`,
`libudev`, `wayland`, `libxkbcommon`, the GLES library of Mesa and the Lua headers, which the `hyprland` package
already pulls in on Omarchy. hyprpm may ask for your password.

**3. SpaceCube.**

```bash
hyprpm update   # first time only: builds the headers of your Hyprland version (a few minutes, once)
hyprpm add https://github.com/JWebGit/spacecube
hyprpm enable spacecube
```

Without that first `hyprpm update`, `hyprpm add` stops with "Headers outdated" / "Headers missing" on a fresh system.

It builds with `make hyprpm` (always from clean objects) and loads straight away, with no reload or logout.

To load it at every login, add this to `~/.config/hypr/hyprland.lua`:

```lua
hl.on("hyprland.start", function()
    hl.exec_cmd("hyprpm reload -n")
end)
```

**4. Omarchy plugin listing (optional).** This only lists SpaceCube in Omarchy's plugin catalog; the cube itself is
the Hyprland plugin from step 3.

```bash
omarchy plugin add https://github.com/JWebGit/spacecube --enable
```

From a script or any other non-interactive terminal, add `--yes` to `omarchy plugin add` and `omarchy plugin remove`.

SpaceCube does not create or overwrite any config file of yours. With no options set it uses its built-in
defaults; the only thing you may add is an `hl.config({ plugin = { spacecube = { ... } } })` line of your own
(see [Options](#options)).

By hand, without hyprpm:

```bash
make N=<n>        # -> build/spacecube-<n>.so (refuses to overwrite: use a new N for every build you load)
hyprctl plugin load /abs/path/build/spacecube-<n>.so
```

### After a Hyprland update
A plugin built for another Hyprland version refuses to load. After every Hyprland update run:

```bash
hyprpm remove https://github.com/JWebGit/spacecube
hyprpm update
hyprpm add https://github.com/JWebGit/spacecube
hyprpm enable spacecube
```

`hyprpm update` rebuilds every hyprpm plugin for the Hyprland you are now running. If SpaceCube has not been ported
to your new Hyprland version yet, the build fails and the cube stays off; stay on a version in the table below.

### Pinned commits per Hyprland version
`hyprpm.toml` pins the SpaceCube commit to build for each Hyprland version:

| Hyprland | SpaceCube |
|---|---|
| 0.57.2 | tag `v1.0.3` (commit pinned in `hyprpm.toml` at release) |

## Update

```bash
hyprpm update
omarchy plugin update io.github.jwebgit.spacecube   # only if you added the catalog entry
```

## Turn it off, on, or remove it

```bash
hyprpm disable spacecube                                  # off, stays installed
hyprpm enable spacecube                                   # on again
hyprpm remove https://github.com/JWebGit/spacecube        # off and uninstalled
omarchy plugin remove io.github.jwebgit.spacecube         # only if you added the catalog entry
```

Each command takes effect at once. Then delete the `hyprpm reload -n` login hook and any `plugin.spacecube` options
you added to your Hyprland config. Nothing else is left behind: SpaceCube writes no files outside hyprpm's own
plugin folder. `hyprpm` itself is a separate package; remove it with `omarchy pkg drop hyprpm` if nothing else uses it.

## Options
Only these six exist. A missing line uses the built-in default; everything else is fixed.

| Option | Default | What it does |
|---|---|---|
| `mod` | `"ALT"` | The modifiers for the cube's own ways in (drag, face key, wheel), e.g. `"SUPER"` or `"SUPER + ALT"`. Exactly these must be held, no others. |
| `drag_buttons` | `"mouse:272"` (left) | Mouse buttons that drag the cube, Hyprland bind style, comma list (e.g. `"mouse:272, mouse:274"`). With several, a drag goes on as long as any of them is held. Other buttons do nothing in the cube. |
| `face_keys` | `"1,2,3,4,5,6,7,8,9,0"` | Keys that pick a face. A list (position = face) and/or `KEY=N` pairs, e.g. `"F5=5"`. Several keys may point to one face; a key given twice keeps its first entry. |
| `pass_keys` | `"ALT + TAB"` | Shortcuts that still reach Hyprland's binds while the cube is open, bindings.lua style, comma list. A combo passes only with exactly its modifiers held. |
| `exclude` | `""` (none) | A window-class regex (Hyprland windowrule `match:class` syntax). Over those apps the cube's mod entries are off; workspace changes from shortcuts still open it. |
| `wallpaper_live` | `true` | An animated wallpaper keeps moving behind and on the cube (the backdrop is redrawn when a background or bottom layer changes, at most once per frame). |

Example (Lua config):

    hl.config({ plugin = { spacecube = { mod = "SUPER", face_keys = "1,2,3,4,5,6,7,8,9,0,F5=5" } } })

## Status and tests
- `hyprctl spacecube [-j]` prints the plugin's version (and why the cube is off, if a required hook was missing).
- `make test` builds and runs the three unit test suites, no extra dependencies: the motion engine
  (`unit/engine-test.cpp`), the bounded file reader (`unit/statefile-test.cpp`) and the input gates (`unit/input-test.cpp`).

## Omarchy plugin listing
`manifest.json` and `Service.qml` list SpaceCube in Omarchy's plugin catalog. The service does nothing at runtime;
the cube itself is the Hyprland plugin above. `omarchy plugin add / disable / enable / remove` only manage that
catalog entry; they do not load or unload the Hyprland plugin (use `hyprpm` for that).

## Known limits
- More in [docs/BEHAVIOUR.md](docs/BEHAVIOUR.md#known-limits).

## Origin
Written from scratch. The old cube (Jakob's patched build) was first only run in a hidden test instance and
screenshotted; later its source was read for its exact numbers and formulas (reimplemented, no code copied).
The page number's digit code (`src/PageNumber.*`) is Jakob Widmann's own code from his patch set. Only
Hyprland's own headers (BSD-3) and its public plugin API are used as references.
