# Binary IPC instead of JSON: feasibility study

Date: 2026-12-01. Code at `cb9d967e`. Tauri 2.12.7 (`src-tauri/Cargo.lock`), `@tauri-apps/api` ^2.11.1.
Measured on an Apple M4 (16 GB, macOS / Darwin 27.2) and on Linux aarch64 in Docker on that same machine.
Nothing in the repo was changed apart from this file.

## Verdict

**Do the binary transport later, not first.** The brief assumes a fetch costs 0.89 s at 42k vertices and ~3 s at 140k. Those numbers are out of date. They predate `3284ec24` (2026-11-24), which stopped the worker from issuing one `write()` per JSON token.

Today a full `getMesh` measured inside the real WKWebView takes **90 ms at 42k vertices and 368 ms at 163k**. JSON is still the biggest part of that time, about 70–75% of each fetch. But the fetch is no longer the slow part of a command: a single `g 1` takes 200 ms and 760 ms on the same two meshes.

The option that works best is a hybrid frame, used only for `mesh` and across both hops:
- the worker sends a JSON header line followed by the raw little-endian arrays;
- the app passes those bytes through unparsed as a `tauri::ipc::Response`;
- JS wraps the bytes with typed-array views and copies nothing.

It makes a fetch about 4× faster (90 → 23 ms, 368 → 94 ms), uses 4–28× less transient memory, and needs no new dependency.

First, though, there are three small changes that don't touch the protocol (switch the worker to `opt-level=3`, have the app forward the worker's JSON without re-parsing it, reuse the extracted buffers for the fingerprint). Together they should recover roughly 40% of the gain. That figure is added up from the individual measurements, not measured as a combination.

Build the binary frame when real meshes pass about 100k vertices.

**Outcome (2026-12-01): steps 1 and 2 of the plan are done.** In-app `getMesh`, measured before and after on the same machine (two rounds each): 42k vertices 100 / 94 → 54 / 55 ms, 49k vertices 113 / 108 → 57 / 59 ms, 163k vertices 387 / 403 → 229 / 238 ms. That's about 40% faster, in line with the estimate. Step 3 (the binary frame) is still open.

**Re-measured after the body-centre fixes (2026-12-01),** release apps of `main` and the branch, same method, two alternating rounds: 42k 93 / 94 → 59 / 60 ms, 49k 107 / 108 → 59 / 58 ms, 163k 390 / 387 → 245 / 243 ms (36–46% faster). The periodic cases gave back 5–15 ms to the walk that places each periodic cell in one copy before averaging its centre (about 14 ms of body-centre time at 163k); the non-periodic cube is unchanged.

## 1. Where the time goes

Each fetch is one full `getMesh` on the current code path (`rpc.rs:409-416` → `Manager::request`, `worker.rs:177-207` → `handlers.rs:226-362` → `main.rs:53-60` → back through Tauri → `invoke`, `ui/src/api/client.ts:12`).
- Numbers are medians of 7 repetitions after 1 warm-up.
- The worker uses the shipped release profile (`opt-level="z"`, LTO, `src-tauri/worker/Cargo.toml`).
- Times are in ms.

| Stage (macOS arm64) | phelanc ×4 | cube ×6 | phelanc ×5 | How measured |
|---|---|---|---|---|
| Mesh size | 42,447 v / 70,656 f / 99,385 e | 49,154 v / 98,304 f / 147,456 e | 163,247 v / 282,624 f / 404,937 e | vertex counts include periodic duplicates (7,847 and 23,399) |
| Fingerprint inside `mesh` (`geometry_hash`, `handlers.rs:104-130,228`) | 6.1 | 8.3 | 24.8 | timed in worker |
| Engine extraction, all `se_get_*` calls | 10.9 | 5.6 | 50.9 | timed in worker |
| Periodic unwrap + wrapped-edge filter | 2.6 | 2.3 | 10.9 | timed in worker |
| Build the `serde_json::Value` tree | 19.4 | 25.5 | 67.7 | handler total minus the three rows above (derived) |
| JSON encode (`serde_json::to_vec`, `main.rs:55`) | 14.2 | 17.3 | 55.6 | timed in worker |
| Pipe write (`write_all`, blocks while the app reads) | 1.5 | 1.8 | 7.7 | timed in worker |
| **Hop 1 round trip**, as the app sees it | 55.2 | 61.5 | 221.3 | timed in host driver |
| App JSON decode (`from_str` → `Value`, `worker.rs:55-56`) | 10.2 | 13.0 | 43.3 | host driver, with the app's serde_json features |
| Re-encode for Tauri (`serde_json::to_string`, tauri `ipc/mod.rs:181-186`) | 7.9 | 9.4 | 33.0 | host driver |
| Tauri `ipc://` transfer + `response.json()` in WKWebView | ~17 | ~24–48 | ~63 | in-app total minus the Rust side (derived; WKWebView `performance.now()` has 1 ms resolution) |
| **In-app `invoke('rpc', getMesh)`, end to end** | **90** | **106 / 130** (two runs) | **368** | real app, WebDriver, timed in the webview |
| Three.js buffer build (`MeshGeometry.tsx:33-52`, `EdgeOverlay` `:84-90`, `meshRadius` `ViewerPane.tsx:92-99`) | 6.4 + 1.7 normals | 7.2 + 1.7 | 22.1 + 4.7 | **Bun 1.4.5 (JavaScriptCore) stand-in, not WKWebView** |
| Payload, worker → app / app → webview | 5.33 / 5.21 MB | 5.95 / 5.95 MB | 22.3 / 21.9 MB | |
| Worker peak RSS: idle after refine → after fetches | 51 → 258 MB | 62 → 346 MB | 183 → 1,069 MB | `wait4` rusage, one process per variant |
| App-side RSS growth for the fetches | +115 MB | +164 MB | +646 MB | host driver `getrusage` |

The rows above, re-measured on **Linux aarch64** (Docker, same M4) for hop 1 plus the app's Rust side:

| | phelanc ×4 | phelanc ×5 |
|---|---|---|
| fingerprint / extraction / unwrap | 7.0 / 12.9 / 2.7 | 28.1 / 59.7 / 11.1 |
| encode / write | 14.8 / 1.4 | 58.3 / 5.5 |
| hop 1 round trip / app decode / re-encode | 60.6 / 11.3 / 6.0 | 240.3 / 46.4 / 25.7 |
| worker peak RSS (idle → after) | 51 → 186 MB | 180 → 724 MB |

Not measured: Linux x86_64, WebKitGTK (the Linux webview), and GPU upload / first frame on any platform.

**JSON's share.** Adding up the JSON-only stages (building the `Value` tree, encode, app decode, re-encode, transfer plus `response.json()`, and the nested-array overhead in the viewer build) gives about 73 of ~98 ms at 42k vertices and about 278 of ~395 ms at 163k. So JSON is the bottleneck of the fetch.

It is not the bottleneck of the interaction. One `g 1` takes 199 ms (phelanc ×4) and 761 ms (phelanc ×5), and `g 10` takes 1.05 s and 4.6 s (measured in the worker). The app only refetches when `geometry_changed` is true.

The extraction and fingerprint stages are a fixed cost that no encoding change removes: about 17 ms at 42k and 76 ms at 163k.

### How to reproduce

The throwaway harness lives outside the repo, in this session's scratchpad: `/private/tmp/claude-501/-Users-skuzmin-Personal-dev-projects-surface-evolver/78435d45-4532-421f-a584-38f7383cd0d6/scratchpad/bench/`. That directory is temporary, so here is what it does:

1. **Instrumented worker.** Copy `src-tauri/worker/` and add a timing module.
   - Add commands `mesh_flat`, `mesh_flat32`, `mesh_b64`, `mesh_bin` and `mesh_bin64`. Each does the same extraction as `handlers::mesh` into flat buffers, then encodes it its own way.
   - Leave `mesh` itself unchanged except for one timer around the fingerprint.
   - Log the stage timings to stderr.
   - Keep the shipped release profile. Build the `opt-level=3` variant with `CARGO_PROFILE_RELEASE_OPT_LEVEL=3`.
2. **Host driver** (Rust). Spawn the worker and read replies the way `worker.rs:41-68` does.
   - Parse with `serde_json` using the app's resolved features (`unbounded_depth`, `raw_value`, no `preserve_order`; checked with `cargo tree -e features -i serde_json`).
   - Re-encode with `serde_json::to_string`, which is what Tauri's blanket `IpcResponse` impl does.
   - Run `load`, then `run "r;r;r;r"` (and the other refine strings), then 1+7 fetches per variant, each variant in a fresh process.
3. **JS stage.** Bun 1.4.5 decodes the bytes the host would hand to Tauri, then runs the viewer code copied from `MeshGeometry.tsx` and `ViewerPane.tsx` with `three` from `ui/node_modules`.
4. **In-app.** Build a git worktree with one extra command, `mesh_bin`, which returns `tauri::ipc::Response::new(Vec<u8>)`.
   - Build: `cargo build --release --features webdriver,tauri/custom-protocol`. Without `tauri/custom-protocol` the binary loads `devUrl` and the page stays `about:blank`.
   - Run: `SE_STATE_DIR=<tmp> SE_LIB_PATH=… SE_WORKER_PATH=<instrumented worker> SE_FE_DIR=$PWD/fe SE_WEBDRIVER_GHOST=1`.
   - Use WebDriver `execute/async` to `createSession`, `runCommand`, then time `invoke('rpc', getMesh)` and `invoke('mesh_bin')`, interleaved, 1+7 times each.

The previous measurement, in the commit message of `3284ec24`, timed the same end-to-end path at 111 ms for cube ×6 with a different method. The 106–130 ms above is consistent with it.

## 2. Options for each hop

Hop 1 is worker → app (stdio pipe). Hop 2 is app → webview (Tauri).

**What Tauri v2 actually provides (checked in the tauri 2.12.7 source):**
- A command returning `tauri::ipc::Response::new(Vec<u8>)` produces `InvokeResponseBody::Raw` (`src/ipc/mod.rs:99-104,190-205`). It is served on the `ipc://` custom protocol as `application/octet-stream` (`src/ipc/protocol.rs:112-120`).
- The JS side calls `response.arrayBuffer()` for any content type other than JSON or text (`scripts/ipc-protocol.js:44-53`). I confirmed in the running app that `invoke` resolves to an `ArrayBuffer`.
- `new Float32Array(ab, off, n)` and `new Uint32Array(ab, off, n)` are then views with no copy. There is one copy inside WebKit, from the protocol response into the `ArrayBuffer`, and it can't be avoided.
- Values of type `f64` need 8-byte alignment. In the prototype, a frame padded only to 4 bytes threw `RangeError`.
- `ipc::Channel` sends payloads above 8 KB (JSON) or 1 KB (raw) through the same fetch path (`src/ipc/channel.rs:36-38,292-320`). So it only adds something if you want to stream several messages, not for speed.
- There is no shared-memory path into the webview.

**Options matrix.** Latency is given at 42k / 163k vertices. "Rust" means hop 1 plus the app's parse and re-encode. "Webview" means `invoke` measured in the real app. "JS" is the Bun stand-in for the webview's decode plus buffer build.

| Option | Hop | Latency (measured) | Payload | New deps | Files touched | Risk | Cost |
|---|---|---|---|---|---|---|---|
| **Today: nested JSON** | 1+2 | Rust 73 / 297; webview **90 / 368**; JS 18 / 62 | 5.3 / 22.3 MB | – | – | – | – |
| Worker `opt-level=3` | 1 | hop 1 55→37 / 221→165 | same | 0 | `src-tauri/worker/Cargo.toml` | worker grows ~49 KB (403→452 KB, instrumented build) | XS |
| App forwards the worker's JSON text, skipping parse + re-encode | 2 | saves 18 / 76 (sum of the measured parse and re-encode rows; not run end to end) | same | 0 | `src-tauri/src/worker.rs`, `rpc.rs` (a `getMesh` that returns `Response::new(String)`), `main.rs` | must still detect `ok:false` and `fatal` without a full parse | S |
| Hash the buffers `mesh` already extracted | 1 | saves 6 / 25 (the fingerprint row) | same | 0 | `src-tauri/worker/src/handlers.rs` | the hash must stay identical to the one `run`/`topo` compute | S |
| Flat stride-3 arrays in JSON | 1+2 | Rust 52 / 220; JS 9 / 36 (vs 73 / 297 and 18 / 62) | −8% | 0 | `handlers.rs`, `ui/src/api/simulation.ts`, `MeshGeometry.tsx`, `ViewerPane.tsx`, tests | changes the protocol's shape | S |
| f32 coordinates in JSON | 1 | no gain: `serde_json::Value` stores f64, so f32 prints *longer*; with shortest-decimal rounding, −13% bytes on phelanc, 0% on cube | ≤ −13% | 0 | `handlers.rs` | loses precision | reject |
| Base64 body inside the JSON line | 1+2 | Rust 35 / 159; JS 4 / 19 (`Uint8Array.fromBase64`) | 3.8 / 15.2 MB | 0 (hand-written encoder) | same as the raw frame | `fromBase64` on WebKitGTK not checked | M |
| **Raw LE frame (JSON header line + body) → `ipc::Response`** | 1+2 | Rust 20 / 89; webview **23 / 94**; JS 3 / 11 | 2.9 / 11.4 MB (f32), 3.4 / 13.4 (f64) | 0 | see §4 | framing; can't read the log as text | M |
| MessagePack / CBOR of the current shape | 1+2 | not prototyped in the app or JS | 2.9 / 13.4 MB | +1 crate, +1 npm | as for the raw frame | still decodes element by element | reject |
| bincode / postcard | 1 | not measured | ≈ raw | +1 crate; no official JS decoder | as for the raw frame | decoder hand-written in TS | reject |
| FlatBuffers / Cap'n Proto | 1+2 | not measured; zero-copy like the raw frame | ≈ raw | schema compiler + 2 runtimes | as for the raw frame, plus a schema | toolchain in CI | reject for one message |
| Shared memory / mmap | 1 | can save at most the pipe-write row: 1.5 / 7.7 (JSON), 0.5 / 1.7 (binary) | – | `memmap2` or libc shm | worker + app | lifetime and cleanup across a killed worker | reject |
| Compression | 1+2 | the pipe moves 5–22 MB in 1.5–8 ms, so bandwidth isn't the limit; compression only adds CPU | smaller | +1 per language | – | – | reject |
| Send only what changed (positions after `g N`) | 1+2 | not prototyped; positions are 20–37% of the JSON bytes, 0.5 MB as f32 at 42k | −63–80% per iteration | 0 | worker (split fingerprint), app, UI (keep the index buffers) | stale topology if invalidation is wrong | M–L |

The raw frame's memory, measured: worker peak 61 / 238 MB (vs 258 / 1,069); app-side growth +6 / +23 MB (vs +115 / +646).

## 3. Measured gains

These were prototyped and measured end to end; the table in §2 has the full numbers.

| | phelanc ×4 (42k v) | cube ×6 (49k v) | phelanc ×5 (163k v) |
|---|---|---|---|
| Today, in-app `invoke` + build (Bun) | 90 + 8 ≈ **98 ms** | 106–130 + 9 ≈ **115–139 ms** | 368 + 27 ≈ **395 ms** |
| Raw frame, in-app `invoke` + build (Bun) | 23 + 3 ≈ **26 ms** | 19–21 + 4 ≈ **24 ms** | 94 + 11 ≈ **105 ms** |
| Flat JSON (Rust + JS, outside the app; the app's ~17–63 ms transfer not included) | 61 | 61 | 255 |
| Base64 in JSON (Rust + JS, outside the app) | 39 | 44 | 178 |
| Worker peak RSS, today → raw frame | 258 → 61 MB | 346 → 73 MB | 1,069 → 238 MB |

**Can a user see the difference?**
- At 42–49k vertices, today's ~100–140 ms is right at the ~100 ms threshold, so the improvement to ~25 ms is barely noticeable.
- At 163k vertices, ~395 ms is a visible pause after each command, and ~105 ms removes it.
- Memory matters more than speed at large sizes. Today one fetch at 163k vertices briefly needs about 1.7 GB across the two processes, and that grows linearly with the mesh.

## 4. Cost and risk of the raw frame (the recommended binary option)

**Files touched:**
- Worker: `src-tauri/worker/src/main.rs` (a `send_bin` next to `send`, `:53-60`) and `handlers.rs` (`mesh` builds flat buffers instead of a `Value` tree, `:226-362`).
- App: `src-tauri/src/worker.rs` (after the header, `read_exact` the body; `:41-68`, `:177-207`), `rpc.rs` (a binary mesh command or response; `:409-416`) and `main.rs` (register the command).
- UI: `ui/src/api/simulation.ts` (`MeshData` becomes typed arrays plus a decoder) and `ui/src/hooks/useMesh.ts`.
- Viewer: `ui/src/components/ViewerPane/MeshGeometry.tsx` (`:37-90`, `:115`; all the `.flat()` calls go) and `ViewerPane.tsx` (`:64`, `:92-106`, `:180`).
- Tests and docs: listed below, plus the protocol table in `ARCHITECTURE.md` (`:249-262`) and the IPC paragraph in `AGENTS.md` (`:155-164`).

**Dependencies:** none, in Rust and TS alike: the frame is `u32` lengths plus `memcpy`.

**FFI lockstep (Landmine 4, `AGENTS.md:238`):** not affected. No option touches `se_api.h` or `ffi.rs`; the data already comes out of `se_get_*` as flat C buffers.

**Stride 3 (Landmine 5, `AGENTS.md:249`):** this works in the option's favour. Today the worker splits the engine's stride-3 buffers into `[x,y,z]` arrays (`handlers.rs:241`) and the UI flattens them back (`MeshGeometry.tsx:56,66,87,115`, `ViewerPane.tsx:64`). The frame would carry the stride-3 buffer as it is.

**Debuggability.** Today you can read every reply in a log, and `AGENTS.md`'s shell loop greps `{"cmd":"mesh"}` output for `"ok":true`. To keep that, make the binary form opt-in (`{"cmd":"mesh","format":"bin"}`) and leave JSON as the default. The header line stays JSON, so `ok`, errors and counts are still readable, and only the app asks for the body.

**Errors and partial reads.** Today a reply line that isn't valid JSON, or EOF, makes the app kill the worker (`worker.rs:41-68`, `:199-205`; `ARCHITECTURE.md:206-211`), so the protocol can never fall out of step. With a frame:
- A worker that dies mid-body causes `UnexpectedEof` in `read_exact`, and the same `Err` arm kills it.
- A body *shorter* than the header says leaves leftover bytes. The next `read_line` sees them as a non-JSON line and the worker gets killed, one request late.
- A body *longer* than the header says would block `read_exact` until the next reply arrives, then consume it. This is the one new way to hang.
- Mitigation: compute the length from the very buffer being written (as in the prototype), and add a smoke test that cuts the body short.

**SIGINT during a large transfer.**
- `se_sigint` ignores SIGINT outside an iteration (`AGENTS.md:319-323`), so a mesh fetch can't be interrupted, today or with a frame.
- Rust's `write_all` and `read_exact` retry on `EINTR`, so a SIGINT shouldn't cut a frame short. That comes from how the standard library behaves; I didn't test it.
- The frame shortens the window in which Stop waits behind a fetch: `CANCEL_GRACE` says 10 s "covers about 400k vertices" (`rpc.rs:267-270`).

**The stdout-leak guard.** Unchanged, and it's what makes a binary body safe at all. Replies go out on a private copy of the pipe and fd 1 points at stderr (`main.rs:20-34`), so an engine `printf` can never land inside a frame. A stray byte inside a body would go undetected, whereas a stray line in JSON fails to parse.

**Test changes:**
- Worker: `smoke.rs` sends `mesh` at lines 15, 64, 107, 137, 170, 219, 233, 358-363, and `fixtures.rs:25` does too. These keep passing if JSON stays the default. Add frame tests: header and length, the body decodes to the same data as the JSON reply, and a truncated body.
- App: `src-tauri/tests/manager.rs` has 7 `mesh` requests, all unchanged. `dispatch.rs` gains the binary command.
- Frontend: `ui/src/test/ipc.ts` (`mockIPC`) must return an `ArrayBuffer` for the mesh. The fixtures in `ViewerPane.test.tsx` (`:38-177`) move from `number[][]` to typed arrays. Update `wrappers.test.ts:70-73`.

## 5. Scope: is a hybrid enough, and what do the cheap changes buy?

**Yes, a hybrid is enough.** Only `mesh` is large. `load`, `run`, `topo`, `vertex_info` and `dump` replies are small, mostly a few hundred bytes. `dump` is ~45 KB of text, measured in the app log. Those should stay JSON.

The changes, ranked by gain per unit of effort. Gains are at 42k / 163k vertices; "est." means added up from measured stages rather than measured together.

1. **Worker `opt-level=3`**: −18 / −56 ms, by changing one line. The worker binary grows ~12%. Its `Cargo.toml` justifies `"z"` by size (345 KB), so this is a conscious trade-off.
2. **App forwards the worker's JSON text to the webview**: −18 / −76 ms (est.), with no UI change. It also removes the app's `Value` tree, most of the +115 / +646 MB app-side growth (est.).
3. **Hash the already-extracted buffers in `mesh`**: −6 / −25 ms.
4. **Flat arrays in JSON**: about −28 / −100 ms (Rust + JS, measured outside the app). Worker peak memory drops 258→147 / 1,069→561 MB. It changes the reply's shape, so it costs as much UI and test work as the raw frame for less than half the gain. **If you're going to change the shape, go straight to the frame.**
5. **Raw frame for `mesh`, both hops**: −72 / −290 ms measured, and makes 1, 2 and 4 unnecessary for `mesh`.
6. **Positions only after `g N`**: the next lever after the frame, if live updates during long runs become a goal. Not measured.

Rejected, with measurements: f32 coordinates *in JSON* (no gain), compression (the pipe isn't bandwidth-bound), and shared memory (≤ 8 ms to gain). Dropping the two fields the UI never reads (`vertex_ids`, `edge_colors`) is 9–10% of the JSON bytes.

Steps 1–3 combined should take the in-app fetch from ~90 to roughly 50 ms at 42k and from ~368 to roughly 210 ms at 163k (est., not measured together).

## Recommended plan, smallest step first

1. **Worker `opt-level=3`** (XS). Measure in-app again. *Stop here* if real working meshes are ≲50k vertices: the fetch would then be about 70 ms, well under one `g 1`.
2. **Forward the worker's JSON text in the app, and reuse the extracted buffers for the fingerprint** (S, no change to the protocol or UI). *Stop here* if the target meshes stay under about 100k vertices and the 368 → ~210 ms improvement at 163k is enough. Skip this step if you already know step 3 is coming, because step 3 replaces it for `mesh`.
3. **Hybrid frame for `mesh`, opt-in** (M): JSON header line + raw LE body, passed through as `tauri::ipc::Response`, decoded with typed-array views in the UI. JSON stays the default reply for tests and debugging. Do this if meshes ≥100k vertices are real, or if the ~1.7 GB transient memory per fetch at 163k becomes a problem. *Stop here* unless people ask for live updates during long `g N` runs.
4. **Positions-only updates after evolution** (M–L), only if those live updates become a goal.

## Risks and unknowns

| Unknown | How to settle it |
|---|---|
| How large real working meshes are. Everything here depends on it; the brief's "140k vertices, ~3 s" case has no identified source, so I used phelanc ×5 (163k) instead. | Take a representative datafile at its working refinement and rerun the harness on it. |
| Linux x86_64 and WebKitGTK aren't measured (only Linux aarch64, hop 1, in Docker). | Run the in-app WebDriver benchmark on a Linux desktop. Whether `tauri-plugin-webdriver` works on Linux wasn't checked. |
| GPU upload and first frame aren't measured; the buffer-build stage uses Bun/JSC as a stand-in for WKWebView. | Time `getMesh` → next `requestAnimationFrame` after the `MeshGeometry` commit, inside the WebDriver run. |
| In-app timing noise: WKWebView `performance.now()` is coarsened to 1 ms, and two cube ×6 runs gave 106 and 130 ms. | More repetitions; alternate the two paths, as the harness already does. |
| The combined effect of steps 1+2 is added up, not measured. | Measure after step 2. |
| What dominates the 50 ms of extraction at 163k (the periodic `se_get_facet_coords` is the suspect). | Profile the worker with Instruments or `perf` while running `mesh`. |
| A frame whose stated length is too long can hang the app's `read_exact`. | A single code path computes the length from the bytes it writes, plus a truncation smoke test. Optionally, a trailing magic number. |
| SIGINT can't cut a frame short (inferred from `EINTR` retries and `se_sigint`, not tested). | Smoke test: SIGINT the worker repeatedly during a 160k-vertex `mesh` and check the frame. |
| `Uint8Array.fromBase64` on WebKitGTK (base64 option only). | Check the WebKitGTK version the Linux build ships with. |
