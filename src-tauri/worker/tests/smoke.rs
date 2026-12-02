//! Drives the built worker over stdin/stdout, as the app does, and checks the
//! reply contract. Skipped unless SE_LIB_PATH points at a built libse:
//!
//!   SE_LIB_PATH=$PWD/../cmake-build-debug/libse.dylib cargo test

mod common;
use common::{cube, drive, drive_env, repo, skip, load};

#[test]
fn every_command_round_trips() {
    if skip() { return }
    let msgs = drive(&[
        cube(),
        r#"{"cmd":"run","command":"r; g 20"}"#.into(),
        r#"{"cmd":"mesh","colors":true}"#.into(),
        r#"{"cmd":"topo","op":"refine"}"#.into(),
        r#"{"cmd":"vertex_info","vpos":0}"#.into(),
        r#"{"cmd":"dump"}"#.into(),
    ]);
    assert_eq!(msgs.len(), 6, "one reply per command");
    for (i, m) in msgs.iter().enumerate() {
        assert_eq!(m["type"], "result", "msg{i} missing type");
        assert_eq!(m["ok"], true, "msg{i} not ok: {m}");
    }

    // load
    assert_eq!(msgs[0]["sdim"], 3);
    assert_eq!(msgs[0]["vertex_count"], 14);
    assert!(msgs[0]["bbox_min"].is_array());

    // run: the cube evolved toward a sphere
    let e = msgs[1]["energy"].as_f64().unwrap();
    assert!(e > 4.8 && e < 6.0, "energy after evolve looks wrong: {e}");

    // mesh: colours present because requested, and every facet index in range.
    let mesh = &msgs[2];
    let verts = mesh["vertices"].as_array().unwrap();
    let facets = mesh["facets"].as_array().unwrap();
    assert!(!verts.is_empty() && !facets.is_empty());
    assert_eq!(mesh["facet_colors"].as_array().unwrap().len(), facets.len());
    for f in facets {
        for idx in f.as_array().unwrap() {
            let i = idx.as_u64().unwrap() as usize;
            assert!(i < verts.len(), "facet index {i} out of range ({} verts)", verts.len());
        }
    }
    for v in verts {
        assert_eq!(v.as_array().unwrap().len(), 3, "vertices are always stride 3");
    }
    assert!(mesh["body_volumes"].is_object());

    // topo reports deltas
    assert!(msgs[3]["counts"].is_object());
    assert!(msgs[3]["energy_delta"].is_f64());

    // dump returns a reloadable datafile
    let content = msgs[5]["content"].as_str().unwrap();
    assert!(content.contains("vertices"), "dump does not look like a datafile");
}

#[test]
fn mesh_omits_colours_unless_requested() {
    if skip() { return }
    let msgs = drive(&[cube(), r#"{"cmd":"mesh"}"#.into()]);
    let mesh = &msgs[1];
    // Absent, not null: the frontend tells them apart.
    assert!(mesh.get("facet_colors").is_none(), "facet_colors must be absent");
    assert!(mesh.get("edge_colors").is_none(), "edge_colors must be absent");
}

/// se_load accepts SOAPFILM only: STRING facets are arbitrary polygons the mesh
/// API can't express.
#[test]
fn string_model_is_rejected_at_load() {
    if skip() { return }
    let dir = std::env::temp_dir().join(format!("se-smoke-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let path = dir.join("string_tri.fe");
    std::fs::write(&path, concat!(
        "STRING\n",
        "space_dimension 2\n\n",
        "vertices\n1  0.0 0.0\n2  1.0 0.0\n3  0.5 1.0\n\n",
        "edges\n1   1 2\n2   2 3\n3   3 1\n",
    )).unwrap();

    let msgs = drive(&[load(&path)]);
    let _ = std::fs::remove_dir_all(&dir);

    assert_eq!(msgs[0]["ok"], false, "STRING datafile must not load");
    let err = msgs[0]["se_error"].as_str().unwrap_or_default().to_lowercase();
    assert!(
        err.contains("soapfilm") && err.contains("string"),
        "error must name both the supported model and the rejected one, got: {err}"
    );
}

#[test]
fn bad_input_is_reported_not_fatal() {
    if skip() { return }
    let msgs = drive(&[
        "{ not json".into(),
        r#"{"cmd":"totally_unknown"}"#.into(),
        cube(),
        r#"{"cmd":"topo","op":"nonsense"}"#.into(),
        r#"{"cmd":"run","command":"f"}"#.into(),
        r#"{"cmd":"vertex_info","vpos":99999999}"#.into(),
        r#"{"cmd":"mesh"}"#.into(),   // still alive afterwards
    ]);
    assert_eq!(msgs.len(), 7, "worker must answer every line and stay up");
    assert_eq!(msgs[0]["error"], "invalid JSON");
    assert!(msgs[1]["error"].as_str().unwrap().starts_with("unknown cmd:"));
    // A bad parameter to a known command, not an unknown command.
    assert_eq!(msgs[3]["ok"], false);
    assert!(msgs[3]["error"].as_str().unwrap().starts_with("unknown topology op:"));
    // Interactive commands report through se_error, which the app shows.
    assert!(msgs[4]["se_error"].as_str().unwrap().contains("interactive"));
    assert_eq!(msgs[5]["ok"], false);
    assert_eq!(msgs[6]["ok"], true, "worker survived the bad input above");
}

#[test]
fn blank_lines_get_no_reply() {
    if skip() { return }
    let msgs = drive(&["".into(), "   ".into(), cube()]);
    assert_eq!(msgs.len(), 1, "blank lines must not produce a response");
}

/// On a periodic surface (phelanc.fe) an edge crossing a period boundary would
/// span the domain, so the mesh omits it and reports how many, without
/// mutating the surface.
#[test]
fn periodic_wrap_edges_are_hidden() {
    if skip() { return }
    let path = repo().join("fe/phelanc.fe");
    let msgs = drive(&[
        load(&path),
        r#"{"cmd":"mesh","colors":true}"#.into(),
    ]);
    let total = msgs[0]["edge_count"].as_u64().unwrap();
    let mesh = &msgs[1];

    let hidden = mesh["wrapped_edges_hidden"].as_u64().expect("periodic file must report it");
    let edges = mesh["edges"].as_array().unwrap();
    assert!(hidden > 0);
    assert_eq!(edges.len() as u64 + hidden, total, "drawn + hidden must equal every edge");
    assert_eq!(
        mesh["edge_colors"].as_array().unwrap().len(),
        edges.len(),
        "edge_colors must stay index-aligned with the filtered edges"
    );

    // No edge left that is many times the median length.
    let verts: Vec<Vec<f64>> = mesh["vertices"].as_array().unwrap().iter()
        .map(|v| v.as_array().unwrap().iter().map(|c| c.as_f64().unwrap()).collect())
        .collect();
    let mut lens: Vec<f64> = edges.iter().map(|e| {
        let (a, b) = (e[0].as_u64().unwrap() as usize, e[1].as_u64().unwrap() as usize);
        (0..3).map(|k| (verts[a][k] - verts[b][k]).powi(2)).sum::<f64>().sqrt()
    }).collect();
    lens.sort_by(|a, b| a.partial_cmp(b).unwrap());
    let (median, max) = (lens[lens.len() / 2], *lens.last().unwrap());
    assert!(max < median * 5.0, "edge spanning the domain still drawn: max {max} vs median {median}");
}

/// On a plain surface the wrap check hides nothing, and must not touch
/// E_WRAP_ATTR, which has no storage without a symmetry group.
#[test]
fn non_periodic_mesh_hides_nothing() {
    if skip() { return }
    let msgs = drive(&[cube(), r#"{"cmd":"mesh","colors":true}"#.into()]);
    let mesh = &msgs[1];
    assert!(mesh.get("wrapped_edges_hidden").is_none(), "key must be absent, not 0");
    assert_eq!(
        mesh["edges"].as_array().unwrap().len() as u64,
        msgs[0]["edge_count"].as_u64().unwrap(),
        "no edge may be dropped from a non-periodic surface"
    );
}

/// `U` with a fixed scale succeeds with WARNING 1639, which belongs in its own
/// reply, not in the next failure's.
#[test]
fn warnings_reply_with_their_command_not_the_next_failure() {
    if skip() { return }
    let msgs = drive(&[
        cube(),
        r#"{"cmd":"run","command":"m 0.1"}"#.into(),
        r#"{"cmd":"run","command":"U"}"#.into(),
        r#"{"cmd":"run","command":"foo := 1/0"}"#.into(),
    ]);
    assert_eq!(msgs[2]["ok"], true);
    assert!(msgs[2]["output"].as_str().unwrap().contains("WARNING 1639"), "{}", msgs[2]);
    let err = msgs[3]["se_error"].as_str().unwrap();
    assert!(err.contains("Divide by zero") && !err.contains("WARNING"), "got: {err}");
}

/// A refined mesh lists far more than the 256 KB capture buffer holds.
#[test]
fn oversized_output_says_it_was_truncated() {
    if skip() { return }
    let msgs = drive(&[
        cube(),
        r#"{"cmd":"run","command":"r; r; r; r; r; list vertices"}"#.into(),
    ]);
    let out = msgs[1]["output"].as_str().unwrap();
    assert!(out.len() > 200_000, "test needs output bigger than the buffer, got {} bytes", out.len());
    assert!(out.ends_with("[output truncated at 256 KB]\n"), "tail: {:?}", &out[out.len() - 120..]);
}

/// With itdebug on, SE printf()s straight to fd 1. Every stdout line must still
/// be a JSON reply (`drive` panics otherwise), and the session must survive.
#[test]
fn engine_printf_does_not_corrupt_the_json_pipe() {
    if skip() { return }
    let msgs = drive(&[
        cube(),
        r#"{"cmd":"run","command":"itdebug on"}"#.into(),
        r#"{"cmd":"run","command":"g 2"}"#.into(),
        r#"{"cmd":"mesh"}"#.into(),
    ]);
    assert_eq!(msgs.len(), 4, "one reply per command, nothing else");
    assert!(msgs.iter().all(|m| m["ok"] == true), "{msgs:?}");
}

/// A facet crossing the cell boundary comes back unwrapped: every facet side is
/// about as long as an ordinary edge, and no facet is dropped.
#[test]
fn periodic_facets_are_drawn_unwrapped() {
    if skip() { return }
    let path = repo().join("fe/phelanc.fe");
    let msgs = drive(&[
        load(&path),
        r#"{"cmd":"mesh","colors":true}"#.into(),
    ]);
    let mesh = &msgs[1];
    let verts: Vec<Vec<f64>> = mesh["vertices"].as_array().unwrap().iter()
        .map(|v| v.as_array().unwrap().iter().map(|c| c.as_f64().unwrap()).collect())
        .collect();
    let facets = mesh["facets"].as_array().unwrap();
    assert_eq!(facets.len() as u64, msgs[0]["facet_count"].as_u64().unwrap(), "no facet may be dropped");
    assert_eq!(mesh["facet_colors"].as_array().unwrap().len(), facets.len());

    // Every appended duplicate maps back to a real engine vertex, for picking.
    let engine_n = msgs[0]["vertex_count"].as_u64().unwrap() as usize;
    let src = mesh["unwrap_source"].as_array().expect("periodic mesh must report unwrap_source");
    assert_eq!(verts.len(), engine_n + src.len());
    assert_eq!(mesh["vertex_ids"].as_array().unwrap().len(), verts.len());
    assert!(src.iter().all(|p| (p.as_u64().unwrap() as usize) < engine_n));

    let dist = |a: usize, b: usize| (0..3).map(|k| (verts[a][k] - verts[b][k]).powi(2)).sum::<f64>().sqrt();
    let mut edge_lens: Vec<f64> = mesh["edges"].as_array().unwrap().iter()
        .map(|e| dist(e[0].as_u64().unwrap() as usize, e[1].as_u64().unwrap() as usize))
        .collect();
    edge_lens.sort_by(|a, b| a.partial_cmp(b).unwrap());
    let median = edge_lens[edge_lens.len() / 2];
    for f in facets {
        let i: Vec<usize> = f.as_array().unwrap().iter().map(|x| x.as_u64().unwrap() as usize).collect();
        let longest = dist(i[0], i[1]).max(dist(i[1], i[2])).max(dist(i[2], i[0]));
        assert!(longest < median * 5.0, "facet {i:?} spans the domain: side {longest} vs median edge {median}");
    }
}

/// The dump path goes into an SE string literal, where `\x` is an escape.
#[test]
fn dump_works_when_the_temp_path_has_backslashes() {
    if skip() { return }
    let tmp = std::env::temp_dir().join(format!("se-bs\\dir-{}", std::process::id()));
    std::fs::create_dir_all(&tmp).unwrap();
    let msgs = drive_env(&[cube(), r#"{"cmd":"dump"}"#.into()], &[("TMPDIR", &tmp), ("TEMP", &tmp), ("TMP", &tmp)]);
    let _ = std::fs::remove_dir_all(&tmp);
    assert_eq!(msgs[1]["ok"], true, "{}", msgs[1]);
    assert!(msgs[1]["content"].as_str().unwrap().contains("vertices"));
}

/// `j; g` slips past the guard on bare `j` and reaches a prompt, which must get
/// EOF instead of blocking on the IPC pipe and swallowing the next request.
/// Requests go one at a time, as the app sends them; sent all at once, the
/// reader would buffer them.
#[test]
fn an_engine_prompt_cannot_read_the_ipc_pipe() {
    if skip() { return }
    use std::io::{BufRead, BufReader, Write};
    let mut child = std::process::Command::new(common::worker_bin())
        .env("SE_LIB_PATH", std::env::var("SE_LIB_PATH").unwrap())
        .stdin(std::process::Stdio::piped())
        .stdout(std::process::Stdio::piped())
        .stderr(std::process::Stdio::null())
        .spawn()
        .unwrap();
    let mut stdin = child.stdin.take().unwrap();
    let (tx, rx) = std::sync::mpsc::channel::<String>();
    let stdout = child.stdout.take().unwrap();
    std::thread::spawn(move || {
        for line in BufReader::new(stdout).lines().map_while(Result::ok) { let _ = tx.send(line); }
    });
    let mut ask = |req: &str| -> Option<serde_json::Value> {
        writeln!(stdin, "{req}").unwrap();
        rx.recv_timeout(std::time::Duration::from_secs(5)).ok().map(|l| serde_json::from_str(&l).unwrap())
    };

    // A prompt reads the datafile's leftover lines before stdin, so a hang would
    // show after a few prompts, not the first.
    assert!(ask(&cube()).is_some());
    let mut replies = 0;
    for _ in 0..40 {
        if ask(r#"{"cmd":"run","command":"j; g"}"#).is_none() { break }
        replies += 1;
    }
    let next = if replies == 40 { ask(r#"{"cmd":"run","command":"print 4242"}"#) } else { None };
    let _ = child.kill();
    assert_eq!(replies, 40, "a `j; g` never replied: its prompt blocked on the IPC pipe");
    assert!(next.unwrap()["output"].as_str().unwrap_or_default().contains("4242"));
}

/// se_load runs the datafile's `read` section, as standalone SE does, and what it
/// prints (or a failure in it) comes back with the load.
#[test]
fn load_runs_the_read_section_and_reports_its_output() {
    if skip() { return }
    let dir = std::env::temp_dir().join(format!("se-readsec-{}", std::process::id()));
    std::fs::create_dir_all(&dir).unwrap();
    let path = dir.join("readsec.fe");
    std::fs::write(&path, concat!(
        "vertices\n1 0 0 0\n2 1 0 0\n3 0 1 0\n",
        "edges\n1 1 2\n2 2 3\n3 3 1\n",
        "faces\n1 1 2 3\n",
        "read\n",
        "print 9119\n",
    )).unwrap();
    let msgs = drive(&[load(&path), r#"{"cmd":"run","command":"print 1"}"#.into()]);
    let _ = std::fs::remove_dir_all(&dir);
    assert_eq!(msgs[0]["ok"], true);
    assert!(msgs[0]["output"].as_str().unwrap_or_default().contains("9119"), "{}", msgs[0]);
    assert!(!msgs[1]["output"].as_str().unwrap().contains("9119"), "load output leaked into the next reply");
}

/// A prompt after loading phelanc.fe must not crash the worker.
#[test]
fn a_prompt_on_phelanc_no_longer_crashes_the_worker() {
    if skip() { return }
    let msgs = drive(&[
        load(&repo().join("fe/phelanc.fe")),
        r#"{"cmd":"run","command":"j; g"}"#.into(),
        r#"{"cmd":"run","command":"print 4242"}"#.into(),
    ]);
    assert_eq!(msgs.len(), 3, "the worker died: {msgs:?}");
    assert!(msgs[2]["output"].as_str().unwrap_or_default().contains("4242"));
}

/// Replies say whether what the viewer draws (positions, facets, edges,
/// colours) differs from the mesh last sent. Colours count: `set facet color`
/// leaves the energy alone but changes the picture.
#[test]
fn replies_say_whether_the_drawn_geometry_changed() {
    if skip() { return }
    let msgs = drive(&[
        cube(),
        r#"{"cmd":"mesh","colors":true}"#.into(),
        r#"{"cmd":"run","command":"print total_energy"}"#.into(),
        r#"{"cmd":"run","command":"g 1"}"#.into(),
        r#"{"cmd":"mesh","colors":true}"#.into(),
        r#"{"cmd":"run","command":"set facet[1] color red"}"#.into(),
        r#"{"cmd":"mesh","colors":true}"#.into(),
        r#"{"cmd":"topo","op":"refine"}"#.into(),
    ]);
    assert_eq!(msgs[2]["geometry_changed"], false, "print: {}", msgs[2]);
    assert_eq!(msgs[3]["geometry_changed"], true, "g 1: {}", msgs[3]);
    assert_eq!(msgs[5]["geometry_changed"], true, "colour: {}", msgs[5]);
    assert_eq!(msgs[7]["geometry_changed"], true, "refine: {}", msgs[7]);
}

/// The fingerprint covers colours even when `mesh` wasn't asked to send them,
/// and the engine's facets, not the ones rewritten to periodic duplicates.
#[test]
fn geometry_changed_holds_for_colourless_and_periodic_meshes() {
    if skip() { return }
    let msgs = drive(&[
        cube(),
        r#"{"cmd":"mesh"}"#.into(),
        r#"{"cmd":"run","command":"print total_energy"}"#.into(),
        r#"{"cmd":"run","command":"set edge[1] color red"}"#.into(),
        r#"{"cmd":"mesh"}"#.into(),
        r#"{"cmd":"run","command":"set facet[1] color red"}"#.into(),
    ]);
    assert_eq!(msgs[2]["geometry_changed"], false, "print: {}", msgs[2]);
    assert_eq!(msgs[3]["geometry_changed"], true, "edge colour: {}", msgs[3]);
    assert_eq!(msgs[5]["geometry_changed"], true, "facet colour: {}", msgs[5]);

    let msgs = drive(&[
        load(&repo().join("fe/phelanc.fe")),
        r#"{"cmd":"mesh","colors":true}"#.into(),
        r#"{"cmd":"run","command":"print total_energy"}"#.into(),
    ]);
    assert!(msgs[1]["unwrap_source"].is_array(), "phelanc should unwrap: {}", msgs[1]);
    assert_eq!(msgs[2]["geometry_changed"], false, "periodic print: {}", msgs[2]);
}

/// A topology reply counts what that op did. The engine's counters hold the
/// last command's count, not a running total, so diffing against the op before
/// reported an 18-edge equiangulation after a 20-edge one as -2.
#[test]
fn topo_counts_report_each_op_not_the_change_since_the_last() {
    if skip() { return }
    let msgs = drive(&[
        cube(),
        r#"{"cmd":"run","command":"refine edge where id < 4; refine edge where id < 4; refine edge where id < 4; r"}"#.into(),
        r#"{"cmd":"topo","op":"equi"}"#.into(),
        r#"{"cmd":"topo","op":"equi"}"#.into(),
    ]);
    for m in &msgs[2..] {
        let output = m["output"].as_str().unwrap();
        let printed: i64 = output.split("equiangulation:").nth(1)
            .and_then(|s| s.split_whitespace().next()).and_then(|n| n.parse().ok())
            .unwrap_or_else(|| panic!("no equiangulation count printed: {output}"));
        assert!(printed > 0, "the fixture must switch edges: {output}");
        assert_eq!(m["counts"]["equi"].as_i64().unwrap_or(0), printed, "{m}");
    }
}

/// The body markers the viewer draws: on a torus each cell's centre of mass
/// must be its own (phelanc.fe's cells are Voronoi cells of the sites in its
/// header), and inside the periodic box the foam is drawn in. Averaging wrapped
/// coordinates put 7 of 8 near the box's middle.
#[test]
fn periodic_body_centres_sit_on_their_cells_inside_the_box() {
    if skip() { return }
    let msgs = drive(&[load(&repo().join("fe/phelanc.fe")), r#"{"cmd":"mesh"}"#.into()]);
    let sites = [[0., 0., 0.], [1., 1., 1.], [0.5, 0., 1.], [1.5, 0., 1.],
                 [0., 1., 0.5], [0., 1., 1.5], [1., 0.5, 0.], [1., 1.5, 0.]];
    let wrapped = |a: f64, b: f64| { let d = (a - b).abs() % 2.0; d.min(2.0 - d) };
    let mut used = [false; 8];
    for cm in msgs[1]["body_cms"].as_array().unwrap() {
        let cm: Vec<f64> = cm.as_array().unwrap().iter().map(|x| x.as_f64().unwrap()).collect();
        assert!(cm.iter().all(|&x| (-1e-3..=2.0 + 1e-3).contains(&x)), "outside the box: {cm:?}");
        let s = sites.iter().position(|s| (0..3).all(|k| wrapped(cm[k], s[k]) < 5e-3))
            .unwrap_or_else(|| panic!("not on any cell's site: {cm:?}"));
        used[s] = true;
    }
    assert!(used.iter().all(|&u| u), "each cell once: {used:?}");
}
