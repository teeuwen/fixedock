# fixedock

Keeps the macOS Dock on the primary display.
Required Xcode CLI Tools.

## Usage

```bash
make install
```

Then allow fixedock under System Settings > Privacy & Security > Accessibility.

```bash
./fixedock status
```

```bash
make uninstall
```

`install` copies the binary to `~/Library/Application Support/fixedock`.
The log is `~/Library/Logs/fixedock.log`.

The binary is ad-hoc signed, so macOS ties the permission to that exact build.
After changing the code and reinstalling, remove fixedock from the
Accessibility list and allow it again.

## How it works

- An event tap drops mouse-move events in a 10 pt strip along the bottom edge of
  every non-primary display, so the Dock never sees the pointer ask for it.
- After startup, wake, unlock and display changes, if the Dock is elsewhere, the
  pointer is pushed against the primary display's bottom edge and put back.

## Limitations

- Only does something with the Dock at the bottom and two or more displays.
- Drags are not blocked, so dragging to a bottom edge can still move the Dock.
- Bottom hot corners on non-primary displays do not work: mouse moves there are
  dropped like anywhere else along the edge.

## Credit

The approach follows [DockAnchor](https://github.com/bwya77/DockAnchor)
(MIT License, copyright 2025 Bradley Wyatt).
