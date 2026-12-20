# SpaceCube behaviour

What the cube does, as decided for the current code (`src`). Options are written with their defaults;
only six options exist (see the README). "Alt" below means the entry modifier `mod`.

## What opens the cube
- Any workspace change opens the cube and turns it there, whatever caused it: a bind, a script, `hyprctl`,
  a program, Omarchy's own workspace keys. The cube knows no specific shortcuts; it only sees the workspace change.
- A request for the workspace that is already shown opens the cube on that face (out and back in).
- The cube's own entries: Alt+face key, Alt+left-drag, Alt+wheel (vertical or horizontal).
- A click without movement never opens it. Any real movement past Hyprland's `binds:drag_threshold` (0 by
  default) does, the same as Alt+drag on an empty desktop.
- Left button pressed first, then Alt: moving then enters the cube, over a window, a file or nothing. Letting
  go of Alt while the button is still down keeps it armed.
- Dragging a window plus a plain number does not open the cube; that needs Alt or another workspace change.
- A silent move (a window sent to another workspace without following) does not turn the cube.
- Over an app matched by `exclude`, all of the cube's Alt entries are off; workspace changes from
  shortcuts still open the cube.
- The cube also turns in fullscreen. It never opens in front of the lock screen.

## Inside the open cube
- Only the cube's navigation works on its screen:
  - a face key (`face_keys`) jumps to its face; modifiers are ignored (Alt+3, Super+3 and 3 all go to face 3);
  - left-drag (`drag_buttons`) turns the cube left/right and tilts it up/down; the mouse takes over at once;
  - the wheel steps through the faces;
  - `pass_keys` (Alt+Tab) still reach Hyprland, so the window switcher works during the animation.
- Everything else on that screen is blocked: other keys and shortcuts (Esc, Alt+Q, Alt+arrows ...), clicks,
  scrolling and typing into apps. Keys and buttons held before the cube appeared are released normally.
- The mouse pointer is hidden while the cube is shown. The cube never moves the pointer.
- Also blocked on that screen: raw pointer motion for pointer-locked apps (games) and touchpad swipes and pinches
  that begin while the cube is open (a gesture begun before it opened finishes normally). Other screens stay free.
- The cube is drawn over an opaque fullscreen window (game, video) too.

## Wheel and touchpad
- One notch moves one face, always in the wheel's direction, with no round limit; the ring wraps.
- Scrolling the other way interrupts. After you stop, the cube stops at its target the first time it gets there.
- Horizontal scroll works too and works like pushing: scroll left goes to the face on the right.
- A two-finger touchpad scroll follows the system's touchpad scroll speed; the mouse wheel stays one notch = one face.
- A leftover part of a notch is cleared on events only: a direction change, a number, a drag or a finger-lift
  taking over, the cube landing or closing.
- A target exactly half the ring away: a running turn keeps its direction; at rest the cube goes forward.

## What keeps it open
- Only a held face key, a held drag button, or the wheel while it is turning. Not Alt, not Super, not Tab,
  not other buttons. It does not matter when the key or button was pressed.
- A held face key takes over again once the mouse has been still for about 100 ms; moving the mouse takes
  over again. A cube opened by a drag with a face key held stays open after the button is let go and turns to
  that key's face.
- When the wheel or a drag opens the cube while a face key is held, the wheel or the drag leads first; once it
  has been still for about 100 ms the held key takes over, the same as inside an open cube.
- When the cube opens any other way while a face key is held (for example a program changes the workspace), it
  turns to that key's face at once.
- Any workspace change on the same screen not made by the cube while a face key is held: the held key takes over again.
- The cube lands once nothing is held and the target is reached. Landing from a held key takes 250 ms; releasing a drag settles over the snap's turn duration.
- Unplugging the keyboard does not close the cube while the left button is held; keys of an unplugged
  keyboard no longer count as held.
- A mouse unplugged while it holds the drag button lets go of it, as if released: the cube lands and the pointer
  is free. A button another mouse still holds keeps holding, and unplugging an idle mouse changes nothing.

## When a program has the keyboard
- While the switcher or any other program holds the keyboard exclusively, the cube takes no input and forgets
  what was held. It still follows workspace changes.
- When the keyboard comes back, the cube reads what is already held (face keys, the drag button) and acts on it.

## Carrying a window
- A window already being dragged (Super+drag, title bar or anything else) when the cube opens rides along;
  numbers and the wheel carry it too. Alt+left-drag on a window body turns the cube and leaves the window where it is.
- A window moved with follow (Alt+Shift+N, Super+Shift+N) rides along until the cube lands. Silent moves never carry.
- In the cube the carried window is not a real drag: each workspace change moves it there, and the layout there
  updates at once. After landing, the window has the focus. One window at most.
- A carried window stays in the cube it entered; a switch on another screen does not take it along.
- No snapshot or restore: going away and back is Hyprland's normal behaviour.

## Files
- A file being dragged when the cube opens stays on the mouse, even if you let go. After landing it drops only
  on the next left click. A new cube entry before that click keeps it bound.

## Two or more screens
- One cube per real, ready screen. A stand-in screen while none is plugged in gets no cube.
- The mouse works on the screen under the pointer, the keyboard on the screen with the focus.
- A held key or button belongs to at most one cube. A switch on screen 2 does not let go of screen 1's hand.
  A cube forced to land ends its drag.
- The cube blocks input only on its own screen; other screens stay free. A cube a program opens on another
  screen lands by itself.
- A held-back Alt+click stays with its own screen and is only ever given to the same window.

## Faces and looks
- At least 4 faces. The ring follows the workspaces in use on this screen up to Omarchy's 10 workspace slots
  per screen, plus one spare empty face only while faces 1..N are all in use with no gap and N < 10; it shrinks again. The same rule
  holds on every screen, also with only one. Workspaces moved in from another screen are added as extra faces
  after the 10 slots (up to 64 faces in all). Minimized windows count for the workspace they came from. `face_keys` do not set the ceiling.
- The faces are live, including the focus border. Behind the cube is the blurred wallpaper; with
  `wallpaper_live` an animated wallpaper keeps moving.
- The view is slightly from above. Face background 70 %; each window shows its own Hyprland opacity. A window
  sits a fixed 0.035 in front of its face. Only outer edges are smoothed.
- The page number sits bottom right, in 3D, while the cube is out. It shows the front face's workspace number
  and flips as the cube turns, also when the ring wraps around from the last face back to the first.
- On a rotated monitor (90, 180, 270 degrees, flipped too) the cube is drawn upright as the screen is seen,
  with the page number bottom right.
- At rest the plugin draws nothing; only the faces whose content changed are drawn again while the cube is out.
- Screenshots of the open cube show exactly the screen.

## Known limits
- With `natural_scroll` on, both scroll axes turn the other way together, as the system does; horizontal
  "push" is decided for `natural_scroll` off.
