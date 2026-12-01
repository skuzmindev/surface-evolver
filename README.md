# Surface Evolver Desktop [![License: Apache 2.0](https://img.shields.io/badge/License-Apache_2.0-blue.svg)](https://www.apache.org/licenses/LICENSE-2.0)

A native desktop app for macOS and Linux that wraps Ken Brakke's [Surface Evolver](https://facstaff.susqu.edu/brakke/evolver/evolver.html) — a 190,000-line C engine for minimizing the energy of constrained surfaces — in one window: a datafile editor, a command line, and a live WebGL viewer. It exists because the original ships as a terminal program with an X11 graphics window, which is a hard sell in 2026 for the researchers who depend on it.

**[Live Demo / Downloads](https://surface-evolver.vercel.app)**

---

## Preview

<picture>
  <source media="(prefers-color-scheme: dark)" srcset="docs/screenshot-dark.png">
  <img alt="Surface Evolver desktop app: .fe datafile editor on the left, command log below, and a cube evolved into a sphere in the 3D viewer" src="docs/screenshot-light.png">
</picture>

*`cube.fe` refined three times and evolved to a sphere under its volume constraint — energy and area update live in the titlebar, mesh counts in the viewer.*

## Features

Everything below is what the **desktop app** adds. The original engine's full command language is preserved verbatim — nothing was taken away.

- **Live WebGL viewer**: Three.js rendering with solid / wireframe / X-ray modes, native SE per-element colors, an edge overlay, orbit controls and auto-fit camera, in a neutral light or dark theme that follows the OS. The original offers a basic X11/OpenGL window that many users never get working.
- **Periodic (torus) surfaces**: foam and crystal models wrap around a periodic cell. A C accessor exposes SE's per-edge wrap codes so wrapped edges are hidden instead of drawn as long lines across the view — *measured:* 103 of 368 edges in `phelanc.fe`. Non-destructive, unlike the engine's own `detorus`. Facets that cross the cell boundary are drawn unwrapped, whole and next to their neighbours, the way SE's own "connected" view does ([#17](../../issues/17)).
- **Syntax-highlighted datafile editor** with Save & Reload, so you edit geometry and reload it in one click without leaving the app.
- **Click-to-inspect vertices**: click any vertex for its id, coordinates, constraints and attribute flags, plus body center-of-mass markers. In the original this is a `print` statement and a wall of numbers.
- **Topology operations from the Run menu** with structured feedback: refine, equiangulate, vertex-average and pop, each reporting element deltas, named topology counters (pops, edgeswaps, dissolves) and ΔE — where the engine prints raw text you have to read.
- **A Stop button that keeps your work**: Stop interrupts a long `g N` mid-run and keeps the surface as far as it evolved. Only if the engine doesn't respond does Stop end the worker process; the app and the tab stay open either way ([#35](../../issues/35)).
- **Crash isolation**: the engine runs in a separate process. An engine segfault or an `exit()` on an unrecoverable error costs you a session, not the application.
- **Session auto-restore**: the surface is snapshotted in the background after every mutating command, so your *evolved* state — not the original datafile — comes back when you relaunch the app.
- **Bundled datafile library**: 20 curated examples, all of which load and mesh (checked in CI), loadable in one click, plus upload of your own `.fe` files.
- **Export** the current surface as `.fe` or an exact-state `.dmp`, straight to Downloads.
- **Installers for macOS and Linux**, rebuilt as a rolling [`latest`](../../releases/tag/latest) release from every commit that passes CI — no compiler, no X11, no build step for end users. Windows is not supported.

## Tech Stack

- **Core engine**: C — Ken Brakke's Surface Evolver (115 `.c`/`.h` files, flat upstream layout), built headless as a shared library
- **C API**: `engine/bindings/se_api.{h,c}` — a 29-function anti-corruption facade that captures the engine's output streams
- **Worker sidecar**: Rust — 345 KB binary, `libloading` (`dlopen`) + `serde_json`
- **Backend**: Rust — Tauri v2, single `rpc(method, params)` command over 14 methods
- **Frontend**: React + Vite, Zustand, Three.js / @react-three/fiber, Tailwind + daisyUI
- **Build**: CMake (engine), Cargo (app + sidecar), Bun (frontend), Tauri bundler; GitHub Actions matrix for macOS / Linux on pinned runner images
- **Testing**: CTest (C facade), `cargo test` (worker protocol and app layer, against the shipped release worker), Vitest + Testing Library with Tauri's own `mockIPC`, ESLint

## Getting Started

### Prerequisites

- **Rust** (stable) and **Bun**
- **CMake** and a C compiler — Clang or GCC
- **Linux only**: `libwebkit2gtk-4.1-dev libgtk-3-dev libayatana-appindicator3-dev librsvg2-dev libxdo-dev libssl-dev`

Just want to run it? Grab an installer from the [latest build](../../releases/tag/latest) instead — no toolchain needed.

### Installation

1. Clone the repository:
   ```bash
   git clone https://github.com/sersergious/surface-evolver.git
   cd surface-evolver
   ```
2. Install frontend dependencies:
   ```bash
   bun install
   ```
3. Start the development app. Each run first builds the headless engine into `cmake-build-release/` and the worker sidecar, then starts Vite:
   ```bash
   bun run dev
   ```

There is no `.env` file — the app resolves everything from the bundle. Four optional variables override that for development (paths shown for macOS):

```env
SE_LIB_PATH=/path/to/libse.dylib     # engine shared library
SE_WORKER_PATH=/path/to/se-worker    # worker sidecar binary
SE_FE_DIR=/path/to/fe                # bundled .fe datafiles
SE_STATE_DIR=~/.surface-evolver      # session snapshot location
```

### Build a distributable

```bash
bun run build   # → src-tauri/target/release/bundle/
```

### Tests

Run from the repository root, after `bun run dev` or `bun run build` has built the engine and the worker once:

```bash
export SE_LIB_PATH=$PWD/cmake-build-release/libse.dylib    # .so on Linux
ctest --test-dir cmake-build-release --output-on-failure   # C API suite, 98 checks
(cd src-tauri/worker && cargo test)                        # FFI guard + smoke + fixtures, 18 tests
(cd src-tauri && cargo test)                               # rpc.rs unit + integration tests, 33 tests
(cd ui && bun run lint && bunx tsc --noEmit && bun run test)  # lint, types, 78 tests
pytest python                                              # Python package, 10 tests (pip install -e 'python[test]' first)
```

To drive the engine from Python or Jupyter, see [`python/README.md`](python/README.md).

Without `SE_LIB_PATH`, the worker and app integration tests print "skipping" and still count as passed locally. In CI (`CI` set) they fail instead, so a misconfigured run can't pass silently.

## Challenges & Learnings

**Challenge — Driving a 1990s C engine that was never designed to be embedded.**
Surface Evolver assumes it *is* the process: its globals cannot be initialised twice, unrecoverable errors call `exit()`, it installs process-wide signal handlers, and a failed file open can drop into an interactive stdin prompt. Every one of those is fatal inside a GUI application.

**Solution** — Rather than fight the constraint, I made it the architecture: one engine instance per process, in a throwaway sidecar the backend spawns and kills. Loading a new file kills the old worker. That turned a liability into three features for free — crash isolation, a kill switch behind Stop, and a guaranteed-clean engine state on every load. I also kept the engine source pristine and put all coupling in a single C facade, which paid off directly: re-forking the engine from upstream later broke only three files.

**Challenge — FFI, where a mistake is undefined behavior rather than an error.**
Calling C from a managed runtime means hand-writing signatures the compiler cannot check, and passing raw buffers into code that trusts you about their size. For instance, a variable stride where the implementation always wrote three doubles — sizing a buffer from it would have silently overflowed the heap on 2-D models.

**Solution** — A test that parses the C header and the Rust declarations and asserts they agree, so drift fails CI instead of corrupting memory. I mutation-tested it, because a guard that has never been seen to fail is worth nothing. Buffer lengths are now clamped to what was actually allocated rather than trusting the C return value.

**Challenge — IPC and RPC between three languages in two processes.**
The UI is TypeScript in a webview, the backend is Rust, the engine is C in a *different* process. Every user action crosses all of it and has to come back.

**Solution** — Line-delimited JSON over stdin/stdout to the sidecar, and a single `rpc(method, params)` command as the only frontend-backend seam. Keeping it narrow was the highest-leverage decision in the project: when I migrated the entire desktop framework, the frontend change was one 17-line file. I later ported the sidecar itself from a 58 MB bun/TypeScript binary to 345 KB of Rust, verified by driving both implementations with identical command sequences and diffing the parsed responses.

**Challenge — Owning the whole stack**
Full-stack here spans four languages and a rendering pipeline, and the interesting bugs live *between* the layers — a race between session restore and a user-initiated load, a persistence call blocking the command path, a build script using a shell builtin that does not exist on Windows.

**Solution** — Put a test on every seam, then reduce the number of seams. The C facade carries its own suite (98 checks), the FFI boundary has the signature guard described above, and the worker protocol is exercised by tests that drive the real binary over stdin the way the backend does. When I replaced the sidecar wholesale, I kept the old implementation building alongside the new one and diffed their parsed responses command by command instead of trusting the rewrite.

The other half was refusing to grow. The C facade went from 49 exports to 28 (29 today, with the periodic-facet accessor) and the worker from 10 commands to 6, because anything already reachable through the engine's own command language did not need a second structured path to keep correct. Narrowing the models the app *claims* to support — rejecting the two it could never draw honestly — took the bundled library from 17 of 27 datafiles rendering to 20 of 20 loading and meshing. Less surface, fewer places for the layers to disagree.

## Design decisions & constraints

- **Soapfilm model only.** `STRING` and `SIMPLEX` datafiles are rejected at load with an explanation. Neither model's cells can be expressed by the triangulated-facet mesh API, so they used to render as a bare edge web or as nothing at all. Rejecting beats drawing a lie — the engine still computes them, and `se_run` reaches them.
- **One live session at a time**, a direct consequence of one-engine-per-process. Open files are tabs; switching reloads.
- **macOS and Linux only.** Windows support was dropped: its native build crashed on every recoverable engine error, and no user runs Windows. Shipping nothing beats shipping a broken installer.
- **The C facade is kept to what the app calls.** Accessors built for removed features were deleted rather than left to rot; they are recoverable from git history.
- **Structured API only where it earns its place.** The physics and named-quantity panels were removed because `set gravity_constant 980`, `print body[1].volume` and `v` already do the job through the command line — a structured duplicate is a second thing to keep correct.
- **Power features are CLI-only** (they work, there are just no buttons): Hessian/eigenvalue stability analysis, `edgeswap`, `dissolve`, `jiggle`, `optimize`, `conj_grad`, `saddle`.
- **Known rough edges**: curved Lagrange patches render as straight edges; macOS builds are ad-hoc signed, not notarized, so first launch needs right-click → Open. Windows is not supported. Everything known is tracked in the [issues](../../issues).

## Architecture

One worker subprocess owns exactly one `libse` instance. A request threads from the webview down to the C engine and back:

```mermaid
flowchart LR
    UI["React + Three.js<br/>ui/"] -->|"Tauri invoke — rpc(method, params)"| RPC["Rust backend<br/>src-tauri/src/rpc.rs"]
    RPC --> Mgr["worker.rs<br/>lifecycle + mutex"]
    Mgr <-->|"line-delimited JSON<br/>stdin/stdout"| W["se-worker sidecar<br/>src-tauri/worker/"]
    W <-->|"dlopen + FFI"| Facade["se_api.c<br/>29-function facade"]
    Facade --> Engine["Surface Evolver<br/>C engine, 115 files"]
```

## License

Distributed under the Apache License 2.0. See [`LICENSE`](LICENSE) for details.

The engine is Ken Brakke's original Surface Evolver; this repository is a wrapper around it, built as a capstone and out of personal interest. It is not production-grade — if you plan to rely on it for research, test the functionality you need first. Anyone is welcome to fork it or take it further.

## Note on AI Use in the Project

This project utilized AI to generate code, however all the final decisions and calls were made by me - the developer.

One takeaway from this project when it comes to AI assistance is it is easy to get carried away and lose track of the code being produced. That was my main mistake at first. When I developed the prototype for this project, I heavily relied on AI judgement of what was best. However, not all decisions that AI made were necessarily most optimal. Subsequently, many bugs followed that affected the overall quality of the app and its code.

To recover, I had to change my ways. My main approach to resolving most of the bugs was simply adopting a more thorough code review and incremental workflow. This in turn has helped to reduce the overall amount bugs that came with the initial "vibe coded" app.

