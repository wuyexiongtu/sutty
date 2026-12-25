# Terminal model (libvterm)

P1-06a owns the product terminal model. The implementation is split into:

- `VTermEngine`: libvterm lifetime, parser feed, resize and screen callbacks.
- `ScreenModel`: single-threaded owner of the engine and compact scrollback.
- `Scrollback`: UTF-8 lines plus style runs, bounded by line count and bytes.
- `ScreenSnapshot`: a value-only visible-row snapshot for the UI.

`src/vterm` only depends on `sutty::vterm` and the C++ standard library. It
must not include `vterm.h` in public headers or depend on `src/ssh`,
`src/render` or Win32. The AppWindow adapter converts a `ScreenSnapshot` to
`render::TextSnapshot`; the SSH worker owns the model from P1-06b onward.

Current status: **P1-06a complete**. `VTermEngine` owns libvterm and
`ScreenModel` exposes real feed/resize/reset, cursor/mode, damage,
`Snapshot(0)` and `SnapshotAt(top_offset)`. `Scrollback` stores compact
UTF-8 rows with per-cell widths/lengths and compressed style runs, capped at
5,000 rows / 8 MiB by default and 20,000 rows / 32 MiB hard limits. Primary
line ids are monotonic; `ED 3` clears history without resetting them; alt
screen content never enters history. `AppWindow::SetScreenSnapshot` converts a
completed `ScreenSnapshot` into `render::TextSnapshot`; the real Ubuntu SSH
pump passes on host and Win7, and the product worker/asynchronous publication
remain P1-06b.

See `docs/phase-1/p1-06a-plan.md` for the frozen contracts and test matrix,
and `docs/phase-1/p1-06a-build.md` for build/test evidence.
