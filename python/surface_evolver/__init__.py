"""Drive the Surface Evolver engine from Python and Jupyter.

Each session runs the app's own ``se-worker`` sidecar as a subprocess and
speaks its line-delimited JSON protocol. The engine keeps global state, calls
``exit()`` on fatal errors and can't be loaded twice in one process, so it
must never be loaded into the Python kernel itself: a crash costs the session,
not the notebook.

    import surface_evolver as se
    with se.load("fe/cube.fe") as s:
        s.run("g 10")
        print(s.energy)
        se.plot(s.mesh())
"""

from __future__ import annotations

import json
import os
import select
import signal
import subprocess
import sys
import time
from pathlib import Path
from typing import NamedTuple

import numpy as np

__all__ = ["load", "plot", "Session", "Mesh", "SEError", "SessionEnded"]

_REPO = Path(__file__).resolve().parents[2]
_LIB_NAME = "libse.dylib" if sys.platform == "darwin" else "libse.so"
#: How long an interrupted command gets to stop before the worker is killed,
#: as in the app.
CANCEL_GRACE = 10.0


class SEError(RuntimeError):
    """The engine rejected a command or a datafile. The session stays usable."""


class SessionEnded(SEError):
    """The worker process is gone (closed, crashed, or killed); load again."""


class Mesh(NamedTuple):
    """The mesh the app's viewer draws, as NumPy arrays.

    ``vertices`` is always ``(n, 3)``, zero-padded on 2-D surfaces. On a
    periodic surface, facets that cross the cell are unwrapped: their shifted
    corners are extra vertices appended at the end, ``vertex_ids`` maps every
    row back to its engine vertex id, and edges that wrap are left out.
    Colours are Surface Evolver's 16-colour indices (15 = white, the default).
    """

    vertices: np.ndarray      # (n, 3) float64
    facets: np.ndarray        # (m, 3) int32, rows of `vertices`
    edges: np.ndarray         # (k, 2) int32, rows of `vertices`
    facet_colors: np.ndarray  # (m,) int32
    edge_colors: np.ndarray   # (k,) int32
    vertex_ids: np.ndarray    # (n,) int32


def _default(env: str, fallback: Path) -> str:
    """`env` if set, else the build output in this repository checkout."""
    path = os.environ.get(env) or str(fallback)
    if not Path(path).is_file():
        raise FileNotFoundError(
            f"{path} not found: build it (see python/README.md) or set {env}")
    return path


def load(path: str | os.PathLike, *, worker: str | None = None, lib: str | None = None) -> Session:
    """Starts a worker and loads the datafile at `path` into it.

    `worker` and `lib` default to ``$SE_WORKER_PATH`` / ``$SE_LIB_PATH``, then
    to the build outputs of the repository this package was installed from.
    """
    return Session(path, worker=worker, lib=lib)


class Session:
    """One loaded surface in its own ``se-worker`` process.

    Interrupting the kernel (Jupyter's stop button, Ctrl-C) during a command
    stops the evolution and keeps the partly evolved surface, then re-raises
    ``KeyboardInterrupt``.
    """

    def __init__(self, path, *, worker=None, lib=None):
        worker = worker or _default(
            "SE_WORKER_PATH", _REPO / "src-tauri/worker/target/release/se-worker")
        lib = lib or _default("SE_LIB_PATH", _REPO / "cmake-build-release" / _LIB_NAME)
        # A session of its own: SIGINT reaches the worker only when we send it,
        # never from the terminal or the kernel's process-group interrupt.
        self._proc = subprocess.Popen(
            [worker], stdin=subprocess.PIPE, stdout=subprocess.PIPE, bufsize=0,
            env={**os.environ, "SE_LIB_PATH": lib}, start_new_session=True)
        self._buf = b""
        try:
            # Absolute: the worker changes into the datafile's directory first.
            self.info: dict = self._request(cmd="load", path=os.path.abspath(path))
        except SEError:
            self.close()  # engine state after a failed load is undefined
            raise
        self.output: str = self.info.pop("output")
        self.energy: float = self.info.pop("energy")
        self.area: float = self.info.pop("area")

    def run(self, command: str) -> str:
        """Runs Surface Evolver commands (e.g. ``"g 10"``, ``"r; u"``) and
        returns their text output. Raises `SEError` if the engine rejects them."""
        reply = self._request(cmd="run", command=command)
        return reply["output"]

    def stats(self) -> dict:
        """Energy, area and element counts of the current surface."""
        out = self.run("print vertex_count; print edge_count; print facet_count; print body_count")
        counts = dict(zip(("vertices", "edges", "facets", "bodies"), map(int, out.split())))
        return {"energy": self.energy, "area": self.area, **counts}

    def mesh(self) -> Mesh:
        """The current mesh, as the app's viewer gets it."""
        r = self._request(cmd="mesh", colors=True)
        ints = lambda key, w: np.asarray(r[key], dtype=np.int32).reshape(-1, w)
        return Mesh(
            vertices=np.asarray(r["vertices"], dtype=np.float64).reshape(-1, 3),
            facets=ints("facets", 3), edges=ints("edges", 2),
            facet_colors=ints("facet_colors", 1).ravel(),
            edge_colors=ints("edge_colors", 1).ravel(),
            vertex_ids=ints("vertex_ids", 1).ravel())

    def plot(self, **kwargs):
        """`plot(self.mesh())`."""
        return plot(self.mesh(), **kwargs)

    def close(self) -> None:
        """Ends the worker. Safe to call twice."""
        proc, self._proc = self._proc, None
        if proc is None:
            return
        proc.stdin.close()  # EOF: the worker's request loop ends and it exits
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:  # still inside a command
            proc.kill()
            proc.wait()
        proc.stdout.close()

    def __enter__(self) -> Session:
        return self

    def __exit__(self, *exc) -> None:
        self.close()

    # ── protocol ────────────────────────────────────────────────────────────

    def _request(self, **req) -> dict:
        if self._proc is None:
            raise SessionEnded("session is closed")
        try:
            self._proc.stdin.write(json.dumps(req).encode() + b"\n")
            line = self._readline()
        except KeyboardInterrupt:
            try:
                line = self._stop()
                self._reply(line)
                self._request(cmd="run", command="")  # refreshes energy and area
            except BaseException:
                self._kill()
                raise
            raise
        except BrokenPipeError:
            self._kill()
            raise SessionEnded("the worker has exited") from None
        except BaseException:
            self._kill()  # half a reply may be unread: the protocol is out of step
            raise
        reply = self._reply(line)
        if not reply.get("ok"):
            raise SEError((reply.get("se_error") or reply.get("error") or "failed").strip())
        return reply

    def _reply(self, line: bytes) -> dict:
        reply = json.loads(line)
        if reply.get("type") == "fatal":
            self._kill()
            raise SessionEnded(reply.get("error", "worker failed to start"))
        if "energy" in reply:
            self.energy, self.area = reply["energy"], reply["area"]
        return reply

    def _readline(self, timeout: float | None = None) -> bytes | None:
        """One reply line, or None if `timeout` passes first. Reads the raw fd
        so an interrupt can't drop part of a reply."""
        fd = self._proc.stdout.fileno()
        while b"\n" not in self._buf:
            if timeout is not None and not select.select([fd], [], [], timeout)[0]:
                return None
            chunk = os.read(fd, 1 << 20)
            if not chunk:
                code = self._kill()
                raise SessionEnded(f"the worker exited (code {code}); load the file again")
            self._buf += chunk
        line, _, self._buf = self._buf.partition(b"\n")
        return line

    def _stop(self) -> bytes:
        """SIGINT until the running command returns; SE aborts an iteration and
        keeps the surface. Repeated because SE ignores SIGINT between iterations,
        so one can land before the loop starts. Kills the worker after
        `CANCEL_GRACE`."""
        deadline = time.monotonic() + CANCEL_GRACE
        while time.monotonic() < deadline:
            self._proc.send_signal(signal.SIGINT)
            line = self._readline(timeout=0.25)
            if line is not None:
                return line
        self._kill()
        raise SessionEnded(f"the command did not stop within {CANCEL_GRACE:g} s; "
                           "the worker was killed and the surface is lost")

    def _kill(self) -> int | None:
        proc, self._proc = self._proc, None
        if proc is None:
            return None
        proc.kill()
        code = proc.wait()
        proc.stdin.close()
        proc.stdout.close()
        return code


# SE's 16-colour palette, the same table as the app's viewer (MeshGeometry.tsx).
_PALETTE = np.array([
    [0, 0, 0], [0, 0, 1], [0, 1, 0], [0, 1, 1], [1, 0, 0], [1, 0, 1], [.55, .27, .07], [.75, .75, .75],
    [.5, .5, .5], [.5, .5, 1], [.5, 1, .5], [.5, 1, 1], [1, .5, .5], [1, .5, 1], [1, 1, 0], [1, 1, 1],
])


def plot(mesh: Mesh, *, edges: bool = True, surface: str = "#8fb3d9"):
    """An interactive 3-D plotly figure of `mesh`: facets in their SE colours
    (white, the default, drawn as `surface`) and, if `edges`, the edges as lines.
    Needs ``pip install surface-evolver[plot]``."""
    import plotly.graph_objects as go

    rgb = (_PALETTE[np.clip(mesh.facet_colors, 0, 15)] * 255).astype(int)
    colors = [f"rgb({r},{g},{b})" for r, g, b in rgb]
    colors = [surface if c == 15 else s for c, s in zip(mesh.facet_colors, colors)]
    x, y, z = mesh.vertices.T
    i, j, k = mesh.facets.T
    traces = [go.Mesh3d(x=x, y=y, z=z, i=i, j=j, k=k, facecolor=colors,
                        flatshading=True, hoverinfo="skip")]
    if edges and len(mesh.edges):
        # One trace for all edges: segments separated by NaN breaks.
        seg = np.full((len(mesh.edges), 3, 3), np.nan)
        seg[:, :2] = mesh.vertices[mesh.edges]
        ex, ey, ez = seg.reshape(-1, 3).T
        traces.append(go.Scatter3d(x=ex, y=ey, z=ez, mode="lines", hoverinfo="skip",
                                   line=dict(color="#222", width=1.5)))
    fig = go.Figure(traces)
    fig.update_layout(scene=dict(aspectmode="data"), showlegend=False,
                      margin=dict(l=0, r=0, t=0, b=0))
    return fig
