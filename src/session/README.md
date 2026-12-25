# Session worker (P1-06b/P1-07a)

`src/session` is the product boundary between the SSH session, the terminal
model and the Win32 UI. A single `SessionWorker` owns one `SshSession` and one
`ScreenModel` on one worker thread; the UI only receives immutable
`FrameSnapshot` values.

The public headers intentionally expose no libssh2, libvterm, Win32 or
`HWND` types. `SessionObserver` notifications must be turned into a UI wake-up
by the app; they never carry a frame or draw anything themselves.

## Current status

**b-1: worker and input queue.** `SessionWorkerImpl` runs one `SshSession` and
one `ScreenModel` on a dedicated thread. It owns the bounded input queue, the
latest-value resize slot and the two-frame publication mailbox. `Start()` is
asynchronous after its synchronous validation; connect/authenticate/open-shell
failures surface through `status()` and `kStateChanged`. The fake-session
contract covers startup order, secret clearing, input delivery, resize,
queue limits, stop priority and destruction; `sutty.exe` is still not linked
to this library.

**b-2: publication throttle, notification coalescing and backpressure.**
Initial, resize and final frames bypass the `kPublishIntervalMs` throttle;
ordinary stdout updates are coalesced and retried through `repaint_pending_`.
`kFrameReady` is sent at most once per unconsumed frame, and the mailbox pauses
`Poll/ReadStdout` when its two slots are full. `SessionFrameGate` rejects zero,
duplicate/older generations and dimension-mismatched frames; `Reset()` keeps the
generation watermark.

**b-3: AppWindow integration.** `AppWindow` owns one worker and one
`SessionFrameGate`; observer callbacks only post `WM_APP + 1` to the UI thread.
The UI takes the latest frame, rejects stale generations/old grids, and applies
it with `SetScreenSnapshot`. `WM_SIZE` posts the new grid only after layout;
`WM_CLOSE` stops input, calls `RequestStop()` and waits asynchronously before
destroying the worker/HWND. Basic `WM_CHAR`/control-key input is retained in a
bounded retry buffer. `sutty.exe` now links this library; the environment-only
`SUTTY_SSH_*` bootstrap accepts public-key sessions.

**b-4: real environment acceptance.** An optional
`app_window_real_session_test` drives a hidden `AppWindow` with the real
`SessionWorker` and real SSH: first frame, `WM_CHAR` input marker, `WM_SIZE`
resize with matching worker/UI grid and advancing generation, a post-resize
input marker, and asynchronous `WM_CLOSE`. Missing `SUTTY_TEST_SSH_*` prints
`real=0` and is an explicit skip. Host Release/Debug and Win7 SP1 x64 real runs
all pass; `.pub` must sit next to the configured private key.

**P1-07a-1: scroll view contract.** `FrameSnapshot::scroll_max_offset` reports
the retained primary-screen history range; it is always 0 on the alternate
screen. `SessionWorker::PostScroll()` is a latest-wins request (0 follows the
bottom, positive offsets select history); the worker snapshots with
`SnapshotAt()` off the bottom, keeps a scrolled view anchored across output
pushes, and clamps to the top, alternate screen and resize. The UI still never
touches `ScreenModel`; AppWindow consumes the published range and offset.

**P1-07a-2: window scroll input.** `AppWindow` stores the latest
`scroll_max_offset`/target, consumes 3-line wheel notches with remainder
accumulation, and maps `Shift+PageUp/PageDown` plus `Ctrl+Home/End` only on the
primary screen with retained history. Unmodified Page/Home/End keys keep their
P1-06b terminal-input path; Ctrl+wheel is left for P3-05. A rejected
`PostScroll` retains its target for the next worker wake-up, and alt/stop/
resize paths clear the view state.

P1-06b freezes:

- `FrameSnapshot` with monotonic `generation`;
- `SessionFrameGate` for strict generation/dimension acceptance;
- bounded input limits (256 commands / 64 KiB);
- a two-frame publication mailbox with read backpressure;
- roughly 60 Hz ordinary publication with forced initial/resize/final frames;
- asynchronous stop and `kClosed`/`kFailed` terminal states;
- no credentials or terminal bytes in `SessionError`.

See `docs/phase-1/p1-06b-plan.md` for the full contracts and sub-batches.
