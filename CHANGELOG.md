# Changelog

How the app got to where it is, stage by stage, summarised from the git
history. There are no version numbers: every push to `main` that passes CI
becomes the rolling [`latest`](../../releases/tag/latest) build. For a single
change, see `git log`.

## Feb–Mar 2026 — Taming the engine

- Imported Ken Brakke's Surface Evolver sources, manual and examples, and
  dropped the VNC Docker setup in favour of running against a host X server.
- Wrote the `se_api` C facade, the one place that knows both the engine's
  internals and what an FFI caller needs, and stripped unused code from the
  vendored engine.
- Added a CMake build, C and Python API tests, a Python `ctypes` wrapper, and
  CI. Wrote the first system-design notes and a call-graph analysis tool.

## Mar–Apr 2026 — A web app

- Built a FastAPI backend and a React + Three.js frontend, both in Docker,
  with the engine in a worker subprocess and rate limiting in front of it.
- Restyled the UI with Tailwind and served the Surface Evolver manual from the
  frontend.
- Tried a Docusaurus docs site and removed it the same day, then moved
  everything under `app/`.

## Jun 2026 — Bun backend

- Replaced the FastAPI backend with Bun/TypeScript, dropping the Python
  bindings and tests along with it.

## Late Jun – early Jul 2026 — Electrobun desktop app

- Ported the app to an Electrobun desktop shell. The web server and the
  async-iterate machinery became dead code and were deleted.
- Grew the C facade substantially: edges, bounding box, topology counters,
  named quantities, per-element colours, normals and user attributes.
- New viewer features: edge rendering, colormaps, an "SE colours" render mode,
  click-to-pick vertices, body centre-of-mass markers, and light/dark themes
  that follow the OS.
- A native macOS menu bar drives the whole app. Session persistence and a
  file-browser modal arrived, and user `.fe` files shadow bundled ones.
- Fixed scrambled geometry on 2-D and 4-D datafiles by always passing vertices
  three coordinates wide, and stopped interactive commands from hanging the
  worker.
- Added the "SE" app icon and a release workflow producing macOS and Linux
  archives. Windows was dropped at this stage.

## Jul 2026 — Tauri v2

- Ported the desktop app from Electrobun to Tauri v2 with a Rust backend
  behind a single `rpc` command, and flattened the repository layout.
- Brought Windows back (the engine built with MinGW). Linux ships as a `.deb`
  after AppImage packaging failed on the bun sidecar.
- Cleaned up dead code and fixed CI for the new layout.

## Late Jul – mid Aug 2026 — Hardening and narrowing

- Fixed a session-restore race, broken state after a failed load, and
  persistence blocking the command path.
- Audited the foam/cellular models, with measured findings.
- Ported the worker sidecar from bun:ffi to Rust: 58 MB down to 345 KB. Added
  an FFI signature guard and smoke tests, and fixed a build step that would
  have broken on Windows.
- Narrowed the app to what it can draw honestly. Periodic surfaces hide their
  wrapped edges. STRING and SIMPLEX datafiles are rejected at load, and the
  bundle went from 115 files to 21, all of which load. The physics and
  named-quantity panels went too, since the command line covers them. The C
  facade shrank from 49 exports to 28.
- Recorded an architecture assessment and started this changelog.

## Late Aug – Sep 2026 — Documentation and tests

- Rewrote the README, added `AGENTS.md` as the canonical guide for coding
  agents, and documented the C facade's contract.
- Filled the testing gaps: a fixture test that loads and meshes every bundled
  file, app-layer integration tests driving a real worker, and a 47-test
  Vitest suite for the frontend.
- Fixed `crystal.fe` failing on Linux (a case mismatch in its `OCTA.WLF`
  reference) and folded the backlog into `ARCHITECTURE.md`.

## Oct 2026 — Audit and cleanup

- Audited the whole codebase and filed every confirmed bug as a GitHub issue
  on a project board.
- Cleaned up the git history: accurate commit messages, split commits that hid
  changes, and purged committed build output (90 MB → 8 MB clone).
- Retired version tags. Releases are now a rolling `latest` build that is
  published only after CI passes on `main`.
- Gave the app a neutral theme matching the project site. This fixed viewer
  colours that came out white in Chromium-based webviews (Windows), and
  replaced the sidebar icon with the standard solid one.
- Brought the README, `AGENTS.md`, `ARCHITECTURE.md` and code comments back in
  line with the code.

## Nov 2026 — Fixing the audit's bugs, test first

- Fixed the four high-severity bugs: ⌘S with no edits no longer reloads and
  discards the evolved surface; a failed load or a worker crash now ends the
  session cleanly instead of leaving the UI on a dead one; periodic foam
  facets are drawn unwrapped instead of across the whole cell; and engine
  debug output can no longer corrupt the worker's JSON pipe.
- Fixed typing `load` in the CLI crashing the worker, silently truncated
  output, and stale or misattributed command errors and warnings.
- Closed test gaps: Stop unblocking a running command, the native menu
  routes, and Tauri's own `mockIPC` for frontend tests. Integration tests now
  fail under CI instead of skipping.
- Fixed CI after GitHub moved its runners (GCC 15, the macos-14 retirement);
  pinned runner images and bun, added ESLint, and upgraded the test and build
  tooling.
- Smoke-tested the real app and fixed what it found: a bad Save & Reload no
  longer locks you out of the file (the editor reads it from disk and stays
  mounted, so it is never blank-but-dirty), facet colours survive switching
  render modes, wireframe is visible in the dark theme, the vertex count no
  longer includes unwrapped duplicates, and Stop no longer reports a crash.
- Stop keeps your work: it interrupts the running command and keeps the
  evolved surface, falling back to ending the engine only if it doesn't
  respond. Along the way, replaced the engine's own SIGINT handler, which
  jumped out of the signal handler whenever the engine wasn't iterating.
- Save & Reload no longer rebuilds the editor, so undo history, the cursor
  and the scroll position survive a save.
- Fixed the remaining stuck states: an engine prompt reached through a
  compound command (`j; g`) can no longer block the worker or swallow the
  next request, closing a tab mid-command stops the command, the "Loading"
  badge clears when a session ends mid-fetch, and on Linux the Run menu's
  shortcuts no longer fire while you type.
- Datafiles load the way Surface Evolver loads them: their `read` section now
  runs, so the setup it does (e.g. phelanc.fe's body volume targets) and the
  procedures it defines (`gogo` and friends) are there, and what it prints
  shows in the log. Fixed an engine overflow on empty command lines found
  along the way.
- Commands no longer reset the view or re-download the mesh: the camera is
  framed once per file, and the mesh is refetched only when what the viewer
  draws actually changed (a 7 ms fingerprint against ~1 s of mesh transfer
  on a refined foam).
- Dropped Windows. A Windows CI job showed the native installer crashing on
  every recoverable engine error, and no user runs Windows, so the app now
  ships for macOS and Linux only.
- Opening a file at startup no longer waits for the previous session's
  surface to finish restoring: the restore gives way to the file you open.
- A crash in one pane (viewer, editor, file list or command line) now
  replaces only that pane, with a "Try again" that brings it back without
  losing the session. The whole-window Reload stays as the last resort and
  no longer revives a session that had already been replaced.
- When Stop has to end an unresponsive engine, the file's last auto-saved
  surface is reloaded straight away, instead of leaving you to reopen the
  file (which also overwrote that snapshot).
- The file tabs, the file library and its dialog work from the keyboard and
  read properly to a screen reader: real buttons, focus kept inside the
  dialog, Escape to close. The command line keeps focus while a command
  runs, and Escape in it stops the command.
- Refined surfaces fetch 8–9× faster: the worker wrote each mesh reply one
  JSON token per system call. A 98,000-facet mesh now reaches the viewer in
  about 0.1 s instead of 0.9 s, still as JSON; binary transport was measured
  and judged not worth it at that size.
- Opening another file frames the camera on that file, not on the previous
  one's bounds (phelanc.fe after cube.fe used to open inside the foam).
- Moved to React 19 and react-three-fiber 9, Tailwind 4 and daisyUI 5, and
  Tauri 2.12, and dropped drei, heroicons, autoprefixer and postcss: a clean
  install went from 543 packages to 329. Both themes were checked by eye.
- The `latest` release is now updated in place, so a failed publish can no
  longer leave the download missing.
- For development: the app can be driven and screenshotted over WebDriver,
  invisibly, without touching the mouse (`--features webdriver`); comments
  were trimmed to doc comments that state what and why; stale files went.

## Dec 2026 — Faster mesh fetches, two foam fixes

- A mesh reaches the viewer 36–46% faster (42k vertices: ~94 → 60 ms;
  49k: ~108 → 59 ms; 163k: ~388 → 244 ms, measured in the release app): the worker is built for speed
  rather than size (409 KB instead of 345 KB), the app passes the worker's
  mesh reply to the webview without parsing and re-encoding it, and the mesh
  fetch fingerprints the buffers it already read instead of reading them
  twice. Still JSON; `docs/research/binary-ipc.md` says when binary pays off.
- Body centre markers on periodic foams sit on their cells: a cell crossing
  the period boundary averaged coordinates from opposite sides of the domain,
  so 7 of phelanc.fe's 8 centres landed near the middle of the box. Bodies
  whose centre can't be computed from their facets (liquid held by a tank
  wall, as in tankex.fe; a cell touching its own periodic copy; a cell
  holding a bubble, or a slab wrapping round the box) now show no marker
  instead of a wrong one.
- Run-menu topology operations report what they did: the engine's counters
  hold the last command's count, not a running total, so a second
  equiangulation of 18 edges after one of 20 was reported as -2.
