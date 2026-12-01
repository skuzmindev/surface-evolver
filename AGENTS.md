# AGENTS.md

Guidance for AI coding agents working in this repository. Vendor-neutral and
canonical — `.claude/CLAUDE.md` points here rather than duplicating it.

## What this is

A desktop app wrapping the **Surface Evolver** C engine (a ~190,000-line
scientific codebase from the 1990s) in an interactive UI: file picker → 3D
viewer → command line. Native window via **Tauri v2** (Rust backend + system
webview).

The ratio matters: roughly 4,000 lines of app code over a 190,000-line vendored
C engine. Most design decisions here are answers to *"how do we not own 190K
lines of 1990s C"*. When something looks over-cautious, that is usually why.

**Scope is deliberately narrow.** This is a geometry viewer, not a physics UI.
The structured physics/named-quantity API was removed on purpose; all of it
stays reachable as raw Surface Evolver commands through `se_run`. See
*Landmine 8*.

## Setup

```bash
# 1. C engine — headless shared library. Required; nothing works without it.
cmake -B cmake-build-release -DCMAKE_BUILD_TYPE=Release -DSE_HEADLESS=ON
cmake --build cmake-build-release

# 2. JS workspaces
bun install

# 3. Run
bun run dev      # tauri dev — stages libse + worker sidecar, then Vite
bun run build    # → .app + .dmg under src-tauri/target/release/bundle/
```

`bun run dev`/`build` run step 1 themselves (`scripts/build-native.ts` always
builds `cmake-build-release`), so the manual step matters only for running the
C tests first. `SE_HEADLESS` does not change `libse`, which always links
`nulgraph.c`; it only decides whether the standalone CLI executable uses X11,
and so whether configure requires X11. Other build directories you may find
locally (`build`, `cmake-build-debug`) are IDE leftovers; nothing uses them.

Requires: `cmake`, a C toolchain, `rustc`/`cargo`, `bun`. Bun is expected on
PATH — do **not** add it as an npm dependency (see *Landmine 10*).

## Verification gates — run these before claiming done

```bash
# C API tests (needs built libse)
ctest --test-dir cmake-build-release --output-on-failure          # 98 checks

# Worker sidecar: FFI-signature guard, stdin/stdout smoke tests, and a fixture
# test that loads every bundled .fe file and checks it meshes (automates the
# end-to-end claim below). Without SE_LIB_PATH everything but the signature
# guard skips.
# All commands below run from the repo root. Use libse.so on Linux.
export SE_LIB_PATH=$PWD/cmake-build-release/libse.dylib
(cd src-tauri/worker && cargo test)                                 # 18 tests
# SE_WORKER_PATH=<path to se-worker> points both Rust suites at a specific
# binary; CI uses it to test the shipped release build (panic = "abort", LTO).

# Rust app. `cargo check` is the fast gate; `cargo test` additionally runs
# rpc.rs's own unit tests plus src-tauri/tests/{dispatch,manager}.rs, which
# drive a real se-worker/libse through the app layer (33 tests total) — set
# SE_LIB_PATH and either build the worker first or set SE_WORKER_PATH, or
# those two integration-test binaries skip themselves rather than fail.
(cd src-tauri && cargo check && cargo test)                         # 33 tests

# Frontend: ESLint (typescript-eslint + the two classic react-hooks rules;
# warnings fail), type-check, then a real Vitest suite (jsdom + Testing
# Library): 78 tests across 12 files covering the RPC client, API wrapper
# contracts, the components and file browser, the store, the menu-action hook,
# the native menu routes and the session lifecycle. Tauri IPC is faked once per
# file by Tauri's own mockIPC (ui/src/test/ipc.ts), so tests assert what
# crosses the IPC boundary. All of it runs in CI.
(cd ui && bun run lint && bunx tsc --noEmit && bun run test)        # 78 tests

# Python package (python/): drives the release worker over the same JSON
# protocol. Needs `pip install -e 'python[test]'`; skips without a built worker
# unless CI is set.
pytest python                                                       # 10 tests
```

Locally, a skipped integration test prints `SE_LIB_PATH unset — skipping …` and
still counts as passed, so check the output, not just the totals. Under CI
(`CI` set) a missing `SE_LIB_PATH` or worker binary fails the test instead.

CI runner images and the bun version are **pinned** (`ubuntu-26.04`,
`macos-26`, bun `1.4.4`, in both workflows). Floating labels broke `main` twice
without a code change: `ubuntu-latest` moving to GCC 15, and the `macos-14`
retirement. Bump them on purpose, in both files.

**macOS and Linux only.** Windows support was dropped on purpose (no CI job, no
installer, no `_WIN32` code in `engine/bindings/`): its native `longjmp` back
into the C facade crashed on every recoverable engine error, for a platform no
user runs. Don't add Windows branches back. The vendored `engine/src/` keeps
its own `WIN32` ifdefs untouched (Landmine 2).

The end-to-end claim worth re-checking after engine or worker changes: **all 20
bundled `.fe` datafiles load and produce facets.** This is now enforced by
`worker/tests/fixtures.rs::every_bundled_fe_file_loads_and_meshes` as part of
the worker's `cargo test` above — a regression fails CI instead of waiting for
someone to run a loop by hand. To reproduce a single-file failure directly
(still the fastest debugging loop on the project), drive the worker yourself:

```bash
cargo build --release --manifest-path src-tauri/worker/Cargo.toml
export SE_LIB_PATH=$PWD/cmake-build-release/libse.dylib
for f in fe/*.fe; do
  printf '{"cmd":"load","path":"%s/%s"}\n{"cmd":"mesh"}\n' "$PWD" "$f" \
    | ./src-tauri/worker/target/release/se-worker 2>/dev/null | tail -1 \
    | grep -q '"ok":true' || echo "FAIL $f"
done
```

Driving the worker directly like this is also the fastest way to reproduce any
engine-level bug without going through the UI.

To check a UI change in the real app (the viewer included) without taking over
the screen, start it with the dev-only `webdriver` feature and drive it with
`scripts/wd.ts`. Clicks are JS clicks and screenshots come from the webview
itself, so the mouse never moves and the window can sit behind others:

```bash
SE_WEBDRIVER_GHOST=1 bun run tauri dev --features webdriver   # WebDriver on 127.0.0.1:4445
bun scripts/wd.ts /tmp/shots \
  "click://button[@aria-label='Add .fe file']" \
  "click://div[@role='dialog']//button[normalize-space()='cube.fe']" wait:3 \
  "click://input[@aria-label='Surface Evolver command']" "keys:g 5\n" wait:2 shot:cube
```

Type with `keys:` (W3C key actions), never WebDriver's element send-keys: that
sets the input's value behind React's back, so state stays empty and Enter runs
nothing. The feature also turns off WKWebView's occlusion detection (a private
WebKit setting): without it a covered window gets 0 frames per second and the
viewer freezes on its last frame, and `backgroundThrottling` doesn't help.
`SE_WEBDRIVER_GHOST=1` keeps the window out of the user's way entirely: no Dock
icon, never takes focus, fully transparent and click-through, still rendering at
60 fps. Leave it off to watch a run. (A hidden window stops rendering, and macOS
pulls an off-screen one back into view; main.rs has the details.)
Never enable the feature in a release build; the server has no auth.

## Architecture

```
React + Vite (ui/)
       ↕ invoke("rpc", { method, params })   ← ONE Tauri command, 14 methods
src-tauri/src/rpc.rs           ← dispatch: sessions, files, persistence
src-tauri/src/worker.rs        ← worker lifecycle + two mutexes
       ↕ line-delimited JSON on stdin/stdout (spawns a sidecar process)
se-worker  (src-tauri/worker/) ← separate Rust crate, 6 commands
       ↕ libloading dlopen
libse-<os>-<arch>.dylib/.so    ← the C engine as a shared library
       ↕ direct calls
engine/bindings/se_api.c     ← C API facade, 29 exports  ← OURS
       ↕ internal calls
engine/src/                    ← Surface Evolver upstream, 115 files, flat ← VENDORED
```

**IPC protocol.** stdin takes `{"cmd": …}` — one of `load`, `run`, `mesh`,
`topo`, `vertex_info`, `dump`. stdout returns
`{"type":"result","ok":true|false,…}`, or `{"type":"fatal","error":…}` if
dlopen/`se_init` fails at startup. There is no `iterate` command — the Run menu
sends `g N` through `run`. Only JSON ever reaches stdout: the worker replies on
a private dup of the pipe and points fd 1 at stderr, so engine `printf`s (e.g.
`itdebug on`) land in the app log. Likewise requests are read from a private
dup of fd 0, and fd 0 points at `/dev/null`: an engine `prompt()` reached any
way (`j; g`, a procedure) gets EOF instead of blocking on, or swallowing, the
next request (#41). Errors that end the session are prefixed
`Session ended:` by `rpc.rs` (see Landmine 1).

**RPC methods** (`rpc.rs`): `getRestore` `listFiles` `createSession` `cancel`
`uploadFile` `readFile` `exportDmp` `exportFe` `updateFile` `saveExport`
`runCommand` `getMesh` `vertexInfo` `topo`. `readFile` needs no session: the
editor gets a file's text from disk, so a file that fails to load can still
be fixed and saved.

**Frontend.** No router. `App.tsx` renders four panes — FilePane (open files +
browser modal), EditorPane (CodeMirror `.fe` editor), ViewerPane (Three.js
mesh), CliPane (commands + output log). `ui/src/store/useStore.ts` (Zustand) is
the single source of truth. Native menu clicks arrive as a Tauri `se-menu`
event, re-dispatched in `client.ts` as `CustomEvent('se-menu')`, routed by
`useMenuAction`. Hooks: `useMesh`, `useMenuAction`, `useThemeColors`.

---

## Landmines

Non-obvious constraints. Each one has cost someone real time.

### 1. `libse` cannot be initialised twice in one process

The engine keeps all its state in globals, calls `exit()` on unrecoverable
errors, installs process-wide signal handlers, and has no way to reset itself.
(`se_init()` guards against a second call and returns 0, but nothing can unload
a surface.) This is why there is a sidecar process at all: each `se-worker` owns
exactly one `libse`. Loading a new file kills the previous worker and spawns a
fresh one.

`worker.rs` uses two mutexes on purpose — `io` for request/response, `proc` for
the process handle. `kill()` takes only `proc`, so it can terminate a worker
that is blocked holding `io`. That is the *only* escape from a hung `se_run`.
**Do not merge these mutexes.**

A *failed* load kills its worker, because engine state after a failed
`se_load` is undefined. Any RPC failure that leaves no worker alive (a failed
load, or a worker death) also clears `rpc.rs`'s session record and prefixes the
error `Session ended:`; `ui/src/api/client.ts` clears the frontend session on
that prefix ([#16](https://github.com/sersergious/surface-evolver/issues/16)).
The prefix is a contract between the two files — change both or neither.

### 2. `engine/src/` is vendored upstream — never reformat it

Only `engine/bindings/` is ours. An IDE reformat of `web.h` once produced a
356-line diff that `git diff -w` reduced to five cosmetic lines. There is
deliberately **no `.clang-format`**: one tuned to 1990s SE style would start
reformatting the other 114 files. If your editor formats on save, exclude
`engine/src/`.

Real bug fixes are allowed, kept minimal and marked `local patch` in place:
`evalmore.c` (the `<sys/wait.h>` include GCC 15 requires) and `query.c`
(`catfulltext` read one byte before its buffer on an empty line, which a
datafile's `read` section and `se_run("")` both reach).

### 3. `src-tauri/worker/` is NOT a Cargo workspace member

It lives inside `src-tauri/` but carries a bare `[workspace]` table to stay
standalone. Two reasons, the second decisive:

- A workspace root would relocate `src-tauri/target/`, which CI artifact paths
  and Tauri's bundle output hard-code.
- **Cargo ignores `[profile]` in workspace members.** Per-package overrides can
  carry `opt-level`/`codegen-units`/`strip` but **not `lto` or `panic`**. A
  shared workspace would force `panic = "abort"` onto the Tauri app — a
  panicking RPC would kill the whole application instead of returning `Err`, and
  `worker.rs`'s mutex-poison recovery would become dead code. The 345 KB sidecar
  depends on exactly those settings.

The worker must **never** depend on `tauri`. Its only deps are `libloading` and
`serde_json`.

### 4. `ffi.rs` must stay in lockstep with `se_api.h`

`src-tauri/worker/src/ffi.rs` declares unchecked `unsafe extern "C"` signatures.
A mismatch is **undefined behaviour, not a compile error**.

`src-tauri/worker/tests/ffi_signatures.rs` guards this **bidirectionally** — it
fails if either side has a function the other lacks, so a half-finished API
change cannot pass. Two known blind spots: any pointer that is not `double*` or
`char*` is assumed `int*`, and `*const` vs `*mut` is decided by a substring
search for `"const"` in the parameter text.

### 5. Mesh buffers are always stride 3

`se_get_vertices` (and `se_get_vertex_info`'s `out_xyz`) writes a **fixed 3
doubles per vertex**, zero-padding beyond `sdim` and truncating above it — *not*
`sdim` components. Size buffers by `count * 3`. Sizing from `sdim` overflows the
heap on 2-D files.

### 6. Return-value convention in the C facade

Documented at the top of `se_api.h` and applied uniformly:

| value | meaning |
|---|---|
| `-1` | bad arguments, or a genuine failure |
| `0` | "not applicable to this surface" — **not** an error |
| `>0` | number of elements written |

### 7. Only the SOAPFILM model is supported

`se_load` **rejects** `STRING` and `SIMPLEX_REPRESENTATION` datafiles with an
`se_last_error()` message. STRING facets are arbitrary polygons and SIMPLEX
cells are k-simplices; `se_get_facets` can express neither, so those files used
to render as a bare edge web or nothing at all. Rejecting beats drawing a lie.
The per-accessor SOAPFILM guards remain as a safety net for callers driving the
engine another way.

**Periodicity: edges by omission, facets by unwrapping.** `se_get_edge_wraps`
reports each edge's wrap code in `se_get_edges` row order; the worker drops
wrapped edges and reports `wrapped_edges_hidden`, which the viewer surfaces in
its stat badge. `se_get_facet_coords` returns each facet's corners unwrapped
(SE's own "connected" walk), in `se_get_facets` row order; the worker appends a
duplicate vertex for every shifted corner and lists their engine positions in
`unwrap_source`, which the viewer uses to resolve a pick. Both return 0 on a
non-periodic surface.
Gate on `web.symmetry_flag`, **not** `web.torus_flag` — `E_WRAP_ATTR` only gets
storage when a symmetry group is in effect (`engine/src/lexinit.c:2481`), so
reading it on a plain surface would read a zero-length slot.

This is read-only. SE's `detorus` genuinely unwraps geometry but is
**irreversible** (`tordup.c:1546` wipes the flags and period expressions), so it
stays a `run` escape hatch — never something the renderer does silently.

### 8. `se_run` is the escape hatch — do not remove it

The structured physics/named-quantity API was deliberately cut (C exports 37 →
28, worker 10 → 6 commands, two UI panels deleted). **No capability was lost**:
`set gravity_constant 980`, `print body[1].volume`, and `v` (lists every named
quantity with target and actual value) all still work from the CLI pane.

That is what makes aggressive trimming safe. Delete the CLI and every past and
future cut becomes irreversible capability loss. Also note `appendLog` is
currently the app's **only** error channel.

### 9. No progress events; cancel is SIGINT first, kill last

`{"type":"progress",…}` is reserved but **nothing emits it**. `se_run` is a
blocking FFI call and the worker handles requests serially, so `g 1000` returns
one result and nothing in between. Chunking on the caller side is the only way
to get intermediate feedback.

Stop (`cancel`) sends the worker SIGINT and keeps doing so every 250 ms until
the running request finishes (`Manager::interrupt`): SE aborts the iteration
with "ERROR 2073: Command aborted due to user interrupt" and keeps the worker
and the partly evolved surface. Only if the command doesn't stop within
`CANCEL_GRACE` (10 s) does it fall back to killing the worker, then reload the
file's last auto-snapshot into a new session
([#35](https://github.com/sersergious/surface-evolver/issues/35),
[#22](https://github.com/sersergious/surface-evolver/issues/22)).

**Never restore SE's own SIGINT handler.** `catcher` (utility.c) longjmps out
of the signal handler whenever the engine is *not* iterating (during a mesh
fetch, or idle), into a jump buffer whose frame is gone. `se_init` installs
`se_sigint` instead, which only sets the break flag mid-iteration and ignores
the signal otherwise. That is what makes the repeated SIGINTs safe.

### 10. Build scripts run under Bun Shell

`scripts/*.ts` use Bun Shell (`$`), whose cross-platform builtins are only:
`cd ls rm echo pwd bun cat touch mkdir which mv exit true false yes seq dirname
basename`. Anything else falls through to PATH. Prefer `node:fs`
(`copyFileSync`, `mkdirSync`) to shelling out.

Bun itself must come from PATH or CI's `oven-sh/setup-bun`. Do **not** add `bun`
to `dependencies` — that pulls a ~90 MB platform binary and undoes the entire
point of the Rust sidecar port.

### 11. Generated files that must not be committed

`src-tauri/binaries/` (the staged sidecar), `src-tauri/gen/`, `build-native/`
and both `target/` directories are regenerated on every dev and build run and
are gitignored. Tailwind has no output file any more: Vite compiles
`ui/src/styles/global.css` (Tailwind 4 + daisyUI 5, themes included) itself.

---

## Repository layout

```
surface-evolver/
├── engine/
│   ├── src/                    # Surface Evolver upstream — VENDORED, never reformat
│   └── bindings/               # se_api.h / se_api.c — the C facade (ours)
├── src-tauri/                  # ALL Rust lives here
│   ├── src/{main,lib,rpc,worker,menu}.rs   # lib.rs: library target so tests/ can link in
│   ├── tests/{dispatch,manager}.rs         # app-layer integration tests, real worker+libse
│   ├── worker/                 # se-worker sidecar — SEPARATE crate (see Landmine 3)
│   │   ├── src/{main,ffi,handlers}.rs
│   │   └── tests/{ffi_signatures,fixtures,smoke}.rs
│   ├── capabilities/           # Tauri ACL
│   └── tauri.conf.json
├── ui/src/
│   ├── components/             # FilePane, EditorPane, ViewerPane, CliPane — each with a *.test.tsx
│   ├── store/useStore.ts       # Zustand — single source of truth (+ useStore.test.ts)
│   ├── api/                    # client.ts (rpc wrapper) + per-resource modules (+ *.test.ts)
│   └── hooks/                  # useMesh, useMenuAction, useThemeColors
├── python/                     # surface_evolver: Jupyter client over se-worker (own README, pytest suite)
├── fe/                         # 20 bundled .fe datafiles + OCTA.WLF
├── tests/c/test_se_api.c       # CTest suite for the C facade
├── scripts/                    # build-native, tauri-before, make-icons, wd (Bun)
├── landing/                    # gitignored clone of the project site (separate repo)
├── ARCHITECTURE.md             # diagrams + detailed design, known limitations
└── CHANGELOG.md                # the app's history, stage by stage
```

`landing/` is an ordinary clone of
[surface-evolver-landing](https://github.com/sersergious/surface-evolver-landing),
the Next.js site Vercel deploys from that repo's `main`, and `.gitignore`
excludes it, so this repo neither tracks nor displays it. It is only here for
local convenience; nothing in the app's build, tests or CI reads it. Work on
the site happens *inside* `landing/`, committed and pushed to its own repo.
On a fresh checkout, get it with:
`git clone https://github.com/sersergious/surface-evolver-landing.git landing`.
It is deliberately not a submodule: GitHub always renders a submodule as a
link to the other repo.

`fe/OCTA.WLF` is the bundle's only cross-file dependency — `crystal.fe` loads it
via `Wulff "OCTA.WLF"`. Keep the reference's case matching the file on disk;
a mismatch is silent on a case-insensitive filesystem (macOS) but
fails the load on Linux CI.

## Environment variables

Paths resolve automatically in `rpc.rs`. These are explicit overrides only:

| Var | Purpose |
|---|---|
| `SE_LIB_PATH` | Compiled shared library (`libse.dylib` / `.so`) |
| `SE_FE_DIR` | Directory of bundled `.fe` datafiles |
| `SE_WORKER_PATH` | Worker sidecar binary |
| `SE_STATE_DIR` | Session-persistence dir (default `~/.surface-evolver`) |
| `TAURI_WEBDRIVER_PORT` | WebDriver port with `--features webdriver` (default 4445) |
| `SE_WEBDRIVER_GHOST` | `1` with `--features webdriver`: invisible, unfocusable window (still renders) |

Uploads and editor saves go to `~/.surface-evolver/fe/`; user files shadow
bundled ones of the same name, because the bundled `fe/` may be read-only in a
packaged app.

## Conventions

- **Commits**: Conventional Commits. `CHANGELOG.md` summarises the
  app's evolution in dated stages, no versions — add to the latest stage (or
  start a new one) when something user-visible changes.
- **No version tags.** A push to `main` that passes CI updates the rolling
  `latest` release in place (`build.yml`, triggered by `workflow_run`). Don't
  create `v*` tags; nothing consumes them.
- **`ARCHITECTURE.md`** carries the detailed design (with diagrams) plus a
  measured "Known limitations & constraints" section — foam/cellular gaps,
  the 2026-08-09 architecture audit, known bugs, and ideas assessed and
  rejected. There is no backlog or roadmap file: this project has no planned
  evolution, so that section is a snapshot of current edges, not a to-do
  list. Findings there are *measured*, not estimated — keep it that way.
- **Bugs live in GitHub issues** (#15 onward, on the "Surface Evolver — bugs"
  project board with a Severity field). Check there before re-auditing, and
  close the issue in the change that fixes it.
- **Comments**: a doc comment (`///`, `/** */`) on each item whose name doesn't
  tell the whole story, saying what it does and why; inline comments only for a
  one-line why the code can't show. No issue numbers, dates or "used to"
  history in code — git and the issues hold that. Warnings that prevent a bug
  (lock order, FFI buffer contracts, "must match") always stay. A deliberate
  shortcut with a known limit reads `shortcut: <the limit>, <when to upgrade>`.
- **Prefer deleting to adding.** Several rounds of trimming got this codebase to
  its current size; the `se_run` escape hatch is what makes that safe.
- **Update the docs in the same change.** This repo has repeatedly shipped
  stale documentation — numbers in `CHANGELOG.md`/`ARCHITECTURE.md`/this file
  are load-bearing for the next agent.

## Where to look next

- `ARCHITECTURE.md` — diagrams of every major flow, plus what is known-broken,
  what was assessed and deliberately not built. Read before proposing work.
- `CHANGELOG.md` — how the app evolved, stage by stage; `git log` for detail.
- `engine/bindings/se_api.h` — the entire C surface, 29 functions, documented.
- Official Surface Evolver manual: <https://kenbrakke.com/evolver/html/evolver.htm>
