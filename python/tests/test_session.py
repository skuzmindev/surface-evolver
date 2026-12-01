"""Runs against a real se-worker and libse (see python/README.md for building
them). Skips when they aren't built, unless CI is set."""

import os
import signal
import threading
from pathlib import Path

import numpy as np
import pytest

import surface_evolver as se

FE = Path(__file__).resolve().parents[2] / "fe"

try:
    se._default("SE_WORKER_PATH", se._REPO / "src-tauri/worker/target/release/se-worker")
    se._default("SE_LIB_PATH", se._REPO / "cmake-build-release" / se._LIB_NAME)
except FileNotFoundError as e:
    if os.environ.get("CI"):
        raise
    pytest.skip(f"worker not built: {e}", allow_module_level=True)


@pytest.fixture
def cube():
    with se.load(FE / "cube.fe") as s:
        yield s


def test_load_and_stats(cube):
    assert cube.energy == pytest.approx(6.0)
    assert cube.info["sdim"] == 3
    assert cube.stats() == {"energy": 6.0, "area": 6.0,
                            "vertices": 14, "edges": 36, "facets": 24, "bodies": 1}


def test_run_evolves_and_returns_output(cube):
    out = cube.run("g 5")
    assert "energy" in out
    assert cube.energy < 6.0
    assert cube.area == pytest.approx(cube.energy)


def test_mesh_arrays(cube):
    m = cube.mesh()
    assert m.vertices.shape == (14, 3) and m.vertices.dtype == np.float64
    assert m.facets.shape == (24, 3) and m.facets.max() < 14
    assert m.edges.shape == (36, 2)
    assert m.facet_colors.shape == (24,) and m.edge_colors.shape == (36,)
    assert m.vertex_ids.shape == (14,)


def test_engine_error_keeps_session(cube):
    with pytest.raises(se.SEError, match="ERROR"):
        cube.run("no_such_thing")
    cube.run("g 1")
    assert cube.energy < 6.0


def test_failed_load_raises():
    with pytest.raises(se.SEError):
        se.load(FE / "does-not-exist.fe")


def test_interrupt_keeps_surface(cube):
    cube.run("r; r")
    # What Jupyter's stop button does: SIGINT to the kernel, mid-command.
    timer = threading.Timer(1.0, os.kill, (os.getpid(), signal.SIGINT))
    timer.start()
    with pytest.raises(KeyboardInterrupt):
        cube.run("g 10000000")
    timer.join()
    assert cube.energy < 6.0  # refreshed from the partly evolved surface
    assert cube.stats()["facets"] == 24 * 16
    cube.run("g 1")


def test_close_ends_worker():
    s = se.load(FE / "cube.fe")
    proc = s._proc
    with s:
        pass
    assert proc.poll() is not None
    with pytest.raises(se.SessionEnded):
        s.run("g")
    s.close()


def test_worker_exit_is_reported_not_fatal(cube):
    cube._proc.kill()
    with pytest.raises(se.SessionEnded):
        cube.run("g")


def test_periodic_foam_unwraps():
    with se.load(FE / "phelanc.fe") as s:
        assert s.stats()["bodies"] == 8
        m = s.mesh()
    assert len(m.facets) and m.facets.max() < len(m.vertices)
    assert len(m.vertex_ids) == len(m.vertices)
    # Unwrapped corners are appended copies of engine vertices.
    assert len(m.vertices) > len(np.unique(m.vertex_ids))


def test_plot(cube):
    pytest.importorskip("plotly")
    fig = se.plot(cube.mesh())
    assert [t.type for t in fig.data] == ["mesh3d", "scatter3d"]
    assert len(fig.data[0].i) == 24
