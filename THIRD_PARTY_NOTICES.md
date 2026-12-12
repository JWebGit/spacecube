# Third-party notices

SpaceCube contains no third-party source code. It is built against, and links to, these projects at build / run
time (their code is not included in this repository):

- Hyprland (BSD-3-Clause): plugin API and headers, https://github.com/hyprwm/Hyprland
- hyprutils (BSD-3-Clause), aquamarine (BSD-3-Clause): pulled in through Hyprland's headers
- Lua (MIT): its C API (`lua.hpp`), used to read and set Hyprland's Lua config values, https://www.lua.org
- RE2 (BSD-3-Clause): used through Hyprland's window-rule matcher for the `exclude` option
- libxkbcommon (MIT), libinput (MIT), wayland (MIT), pixman (MIT), libdrm (MIT), cairo / pango (LGPL / MPL),
  OpenGL ES (Khronos): system libraries used through Hyprland's headers
