# Contributing

- Build: `make N=<n>`; the plugin must be built against the Hyprland it runs in.
- Unit checks: `make test` must pass.
- Keep the cube lean: inside the open cube only its own navigation works (see docs/BEHAVIOUR.md). New options or
  special cases for single apps, shortcuts or keyboards are not taken.
- Every non-obvious value or rule gets a short comment saying why it exists.
- Test behaviour changes in a nested Hyprland first, never only on your live session.
- License: contributions are under the project's BSD-3-Clause license.
