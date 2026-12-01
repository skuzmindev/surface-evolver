# surface-evolver (Python)

Drive the Surface Evolver engine from Python and Jupyter notebooks.

```python
import surface_evolver as se

with se.load("fe/phelanc.fe") as s:      # a periodic Weaire–Phelan foam
    s.run("g 20")                        # any Surface Evolver command; returns its output
    print(s.energy, s.area, s.stats())   # stats(): energy, area, element counts
    m = s.mesh()                         # NumPy arrays: vertices (n,3), facets (m,3), edges (k,2), colours
    s.plot()                             # interactive 3-D figure (plotly)
```

See [`examples/foam.ipynb`](examples/foam.ipynb) for a walk-through: the cube,
then the Weaire–Phelan foam.

macOS and Linux only.

## How it works

Each `load()` starts the app's own `se-worker` sidecar in a subprocess and
talks to it over the same line-delimited JSON protocol the desktop app uses.
The engine is never loaded into Python: it keeps global state, can't be loaded
twice in one process, and calls `exit()` on some errors. So a crash ends that
session with `SessionEnded`, and your kernel keeps running. Open several
sessions at once if you like; each is its own process.

- `run(cmd)` returns the command's text output and raises `SEError` if the
  engine rejects it. The session stays usable. Everything the engine can do is
  reachable this way: `run("print body[1].volume")`, `run("set gravity_constant 980")`,
  `run("r; u; g 50")`.
- `energy` and `area` are refreshed after every command. `info` keeps what the
  load reported: `sdim`, the starting counts, the bounding box and `scale`.
- `mesh()` returns exactly what the app's viewer draws. `vertices` always has
  three columns (zero-padded on 2-D surfaces). On a periodic surface, facets
  that cross the cell are unwrapped: their shifted corners are extra vertices
  appended at the end, `vertex_ids` maps each row back to its engine vertex,
  and edges that wrap are left out.
- **Stopping**: interrupt the kernel (the ■ button, or Ctrl-C) during a long
  `run("g 100000")`. The evolution stops, the partly evolved surface is kept,
  `energy` is refreshed, and the cell ends with `KeyboardInterrupt`. If the
  command can't be stopped within 10 s, the worker is killed and the session
  ends, as in the app.
- `close()`, or a `with` block, ends the worker. Dropping the session ends it
  too, once Python garbage-collects it.
- `plot(mesh)` / `session.plot()` draws the facets in their Surface Evolver
  colours, with the edges on top. It uses [plotly](https://plotly.com/python/):
  its figures rotate and zoom in JupyterLab, Notebook 7 and VS Code with no
  extension to install, `Mesh3d` takes the facet index arrays as they are, and
  it's a pure-Python wheel. Matplotlib's 3-D is too slow and too static for
  foams of thousands of facets, and PyVista pulls in VTK, a large native
  dependency.

## Install

The package needs a built `se-worker` and `libse`. From the repository root:

```bash
cmake -B cmake-build-release -DCMAKE_BUILD_TYPE=Release -DSE_HEADLESS=ON
```

```bash
cmake --build cmake-build-release
```

```bash
cargo build --release --manifest-path src-tauri/worker/Cargo.toml
```

```bash
pip install -e 'python[plot]'
```

An editable install (`-e`) finds both builds in this checkout by itself.
Otherwise, point it at them:

```bash
export SE_WORKER_PATH=$PWD/src-tauri/worker/target/release/se-worker
export SE_LIB_PATH=$PWD/cmake-build-release/libse.dylib   # libse.so on Linux
```

or pass `se.load(path, worker=..., lib=...)`.

## Tests

The tests drive a real worker, so build it first (above). Without a build they
skip, unless `CI` is set:

```bash
pip install -e 'python[test]'
```

```bash
pytest python
```
