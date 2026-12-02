//! Command handlers, one per worker command, each returning its JSON reply.

use crate::ffi::Se;
use serde_json::{json, Map, Value};

pub const OUT_BUF_SIZE: usize = 256 * 1024;
const NAME_SIZE: i32 = 128;
const MAX_CONS: i32 = 32;
const TOPO_COUNT: i32 = 11;

/// Must match SE_TOPO_COUNT / se_get_topo_counts ordering in se_api_inspect.c.
const TOPO_NAMES: [&str; 11] = [
    "equi", "edge_refine", "facet_refine", "vertex_dissolve", "edge_dissolve",
    "facet_dissolve", "vertex_pop", "edge_pop", "edgeswap", "fix", "unfix",
];

/// Bare single-letter SE commands that prompt for keyboard input, refused with a
/// clear message. A compound like "f; g" escapes this check; its prompt gets EOF
/// instead (see `take_ipc_input` in main.rs).
const INTERACTIVE_CMDS: [&str; 18] = [
    "a", "b", "f", "G", "J", "j", "k", "K", "l", "m", "n", "p", "t", "w", "W", "y", "Z", "F",
];

pub struct Worker {
    pub se: Se,
    pub out_buf: Vec<u8>,
    pub err_buf: Vec<u8>,
    pub loaded_file: Option<String>,
    /// `geometry_hash` of the mesh last sent, so a reply can say whether the
    /// viewer needs a new one.
    pub last_mesh_hash: Option<u64>,
}

/// NUL-terminated bytes for a C string argument.
fn cstring(s: &str) -> Vec<u8> {
    let mut v = Vec::with_capacity(s.len() + 1);
    v.extend_from_slice(s.as_bytes());
    v.push(0);
    v
}

/// `s` as an SE string literal. SE's lexer reads `\x` as an escape (`\\` is a
/// backslash, `\q` a double quote, anything else drops the backslash), so both
/// are escaped. The paths passed here never end in a backslash, which would make
/// the lexer read the closing quote as escaped.
fn se_quote(s: &str) -> String {
    format!("\"{}\"", s.replace('\\', "\\\\").replace('"', "\\q"))
}

/// Decodes a C buffer up to its NUL, lossily: SE writes raw bytes with no UTF-8
/// guarantee.
fn cstr(buf: &[u8]) -> String {
    let end = buf.iter().position(|&b| b == 0).unwrap_or(buf.len());
    String::from_utf8_lossy(&buf[..end]).into_owned()
}

/// FNV-1a over the engine's raw buffers: vertex positions, facets, facet
/// colours, edges, edge colours, in that order.
fn hash_buffers(v: &[f64], f: &[i32], fc: &[i32], e: &[i32], ec: &[i32]) -> u64 {
    fn fold(h: &mut u64, bytes: &[u8]) {
        for b in bytes { *h ^= *b as u64; *h = h.wrapping_mul(0x0100_0000_01b3); }
    }
    let mut h: u64 = 0xcbf2_9ce4_8422_2325;
    for x in v { fold(&mut h, &x.to_bits().to_le_bytes()); }
    for x in f.iter().chain(fc).chain(e).chain(ec) { fold(&mut h, &x.to_le_bytes()); }
    h
}

impl Worker {
    /// Drains captured stdout. A full buffer means the rest was dropped, and the
    /// API can't say how much, so the text says it was truncated.
    fn pop_output(&mut self) -> String {
        let n = unsafe { (self.se.pop_output)(self.out_buf.as_mut_ptr(), OUT_BUF_SIZE as i32) };
        if n <= 0 { return String::new() }
        let mut s = String::from_utf8_lossy(&self.out_buf[..n as usize]).into_owned();
        // shortcut: output of exactly OUT_BUF_SIZE-1 bytes is flagged as truncated too.
        if n as usize >= OUT_BUF_SIZE - 1 {
            s.push_str("\n… [output truncated at 256 KB]\n");
        }
        s
    }

    /// What a successful command printed, plus any warnings it raised. SE writes
    /// those to errout, where they'd otherwise end up in the next failure's message.
    fn command_output(&mut self) -> String {
        let mut s = self.pop_output();
        s.push_str(&self.pop_errout());
        s
    }

    fn pop_errout(&mut self) -> String {
        let n = unsafe { (self.se.pop_errout)(self.err_buf.as_mut_ptr(), OUT_BUF_SIZE as i32) };
        if n > 0 { String::from_utf8_lossy(&self.err_buf[..n as usize]).into_owned() } else { String::new() }
    }

    fn last_error(&self) -> String {
        let p = unsafe { (self.se.last_error)() };
        if p.is_null() { return String::new() }
        unsafe { std::ffi::CStr::from_ptr(p) }.to_string_lossy().into_owned()
    }

    /// The best error message available: errout, else the API's last error, else
    /// `fallback`. An empty message falls through to the next.
    fn se_error(&mut self, fallback: &str) -> String {
        let e = self.pop_errout();
        if !e.is_empty() { return e }
        let l = self.last_error();
        if !l.is_empty() { return l }
        fallback.to_string()
    }

    /// A cheap fingerprint of exactly what the viewer draws: vertex positions,
    /// facets, edges and their colours. FNV-1a over the raw buffers, far cheaper
    /// than sending the mesh. Energy alone wouldn't do: `set facet color` changes
    /// the picture but not the energy.
    fn geometry_hash(&self) -> u64 {
        unsafe {
            let nv = (self.se.get_vertex_count)().max(0);
            let mut v = vec![0f64; nv as usize * 3];
            if nv > 0 { (self.se.get_vertices)(v.as_mut_ptr(), nv); }
            let nf = (self.se.get_facet_count)().max(0);
            let (mut f, mut fc) = (vec![0i32; nf as usize * 3], vec![0i32; nf as usize]);
            if nf > 0 {
                (self.se.get_facets)(f.as_mut_ptr(), nf);
                (self.se.get_facet_colors)(fc.as_mut_ptr(), std::ptr::null_mut(), nf);
            }
            let ne = (self.se.get_edge_count)().max(0);
            let (mut e, mut ec) = (vec![0i32; ne as usize * 2], vec![0i32; ne as usize]);
            if ne > 0 {
                (self.se.get_edges)(e.as_mut_ptr(), ne);
                (self.se.get_edge_colors)(ec.as_mut_ptr(), ne);
            }
            hash_buffers(&v, &f, &fc, &e, &ec)
        }
    }

    /// Whether what the viewer draws differs from the mesh last sent.
    fn geometry_changed(&self) -> bool {
        self.last_mesh_hash != Some(self.geometry_hash())
    }

    // ── load ────────────────────────────────────────────────────────────────

    pub fn load(&mut self, req: &Value) -> Value {
        let path = match req["path"].as_str() {
            Some(p) => p.to_string(),
            None => return json!({ "ok": false, "error": "path is required" }),
        };
        // The engine opens relative includes (crystal.fe's `Wulff "octa.wlf"`)
        // against the CWD, so move to the datafile's directory. Failure is ignored.
        if let Some(dir) = std::path::Path::new(&path).parent() {
            let _ = std::env::set_current_dir(dir);
        }

        let ret = unsafe { (self.se.load)(cstring(&path).as_ptr()) };
        if ret != 0 {
            let msg = self.se_error("se_load() failed");
            return json!({ "ok": false, "se_error": msg });
        }
        self.loaded_file = Some(path);
        // The `read` section's output, popped now so it belongs to this reply.
        let output = self.command_output();

        let sdim = unsafe { (self.se.get_sdim)() };
        // The one sdim-wide buffer: a non-positive sdim must not size an allocation.
        let (bbox_min, bbox_max) = if sdim > 0 {
            let mut lo = vec![0f64; sdim as usize];
            let mut hi = vec![0f64; sdim as usize];
            let n = unsafe { (self.se.get_bounding_box)(lo.as_mut_ptr(), hi.as_mut_ptr()) };
            if n > 0 { (json!(lo), json!(hi)) } else { (Value::Null, Value::Null) }
        } else {
            (Value::Null, Value::Null)
        };

        unsafe {
            json!({
                "ok": true,
                "output": output,
                "energy": (self.se.get_energy)(),
                "area": (self.se.get_area)(),
                "scale": (self.se.get_scale)(),
                "sdim": sdim,
                "vertex_count": (self.se.get_vertex_count)(),
                "edge_count": (self.se.get_edge_count)(),
                "facet_count": (self.se.get_facet_count)(),
                "lagrange_order": (self.se.get_lagrange_order)(),
                "bbox_min": bbox_min,
                "bbox_max": bbox_max,
            })
        }
    }

    // ── run ─────────────────────────────────────────────────────────────────

    pub fn run(&mut self, req: &Value) -> Value {
        let cmd = match req["command"].as_str() {
            Some(c) => c,
            None => return json!({ "ok": false, "error": "command is required" }),
        };
        let trimmed = cmd.trim();
        if INTERACTIVE_CMDS.contains(&trimmed) {
            return json!({
                "ok": false,
                "se_error": format!(
                    "Command \"{trimmed}\" requires interactive keyboard input, which this UI does not support."
                ),
            });
        }
        let ret = unsafe { (self.se.run)(cstring(cmd).as_ptr()) };
        if ret != 0 {
            let msg = self.se_error("se_run() failed");
            return json!({ "ok": false, "se_error": msg });
        }
        let output = self.command_output();
        let geometry_changed = self.geometry_changed();
        unsafe {
            json!({
                "ok": true,
                "output": output,
                "energy": (self.se.get_energy)(),
                "area": (self.se.get_area)(),
                "geometry_changed": geometry_changed,
            })
        }
    }

    // ── mesh ────────────────────────────────────────────────────────────────

    /// The mesh the viewer draws: vertices, facets, visible edges, body data, and
    /// colours when asked.
    pub fn mesh(&mut self, req: &Value) -> Value {
        let want_colors = req["colors"].as_bool().unwrap_or(false);

        // se_get_vertices always writes stride 3, whatever sdim: don't size by sdim.
        let vcount = unsafe { (self.se.get_vertex_count)() };
        let mut vertices: Vec<Value> = Vec::new();
        let mut vertex_ids: Vec<i32> = Vec::new();
        let mut vbuf = vec![0f64; vcount.max(0) as usize * 3];
        let mut idbuf = vec![0i32; vcount.max(0) as usize];
        if vcount > 0 {
            // Clamp to the buffer: an out-of-range return would index past it and abort.
            let vn = unsafe { (self.se.get_vertices)(vbuf.as_mut_ptr(), vcount) }.clamp(0, vcount);
            unsafe { (self.se.get_vertex_ids)(idbuf.as_mut_ptr(), vcount) };
            for i in 0..vn.max(0) as usize {
                vertices.push(json!([vbuf[i * 3], vbuf[i * 3 + 1], vbuf[i * 3 + 2]]));
                vertex_ids.push(idbuf[i]);
            }
        }

        let fcount = unsafe { (self.se.get_facet_count)() };
        let mut facets: Vec<Value> = Vec::new();
        let mut unwrap_source: Vec<usize> = Vec::new();
        let mut fbuf = vec![0i32; fcount.max(0) as usize * 3];
        // Read even when not sent: the fingerprint covers colours.
        let mut fcolors = vec![0i32; fcount.max(0) as usize];
        let mut fcn = 0;
        if fcount > 0 {
            let mut back = vec![0i32; fcount as usize];
            fcn = unsafe {
                (self.se.get_facet_colors)(fcolors.as_mut_ptr(), back.as_mut_ptr(), fcount)
            }.clamp(0, fcount) as usize;
            let fn_ = unsafe { (self.se.get_facets)(fbuf.as_mut_ptr(), fcount) }.clamp(0, fcount);
            // Periodic surfaces: a facet crossing the cell would span the domain.
            // A corner whose unwrapped position differs from its vertex becomes an
            // appended duplicate, mapped back through `unwrap_source` for picking.
            // shortcut: one duplicate per facet corner, not shared between facets;
            // dedupe by (vertex, shift) if mesh size ever matters.
            let mut cbuf = vec![0f64; fcount as usize * 9];
            let cn = unsafe { (self.se.get_facet_coords)(cbuf.as_mut_ptr(), fcount) }.clamp(0, fn_) as usize;
            for i in 0..fn_.max(0) as usize {
                let mut tri = [fbuf[i * 3], fbuf[i * 3 + 1], fbuf[i * 3 + 2]];
                for (k, idx) in tri.iter_mut().enumerate() {
                    let v = *idx as usize;
                    if i >= cn || v >= vertex_ids.len() { continue }
                    let c = &cbuf[i * 9 + k * 3..i * 9 + k * 3 + 3];
                    if (0..3).all(|j| (c[j] - vbuf[v * 3 + j]).abs() < 1e-9) { continue }
                    *idx = vertices.len() as i32;
                    vertices.push(json!([c[0], c[1], c[2]]));
                    vertex_ids.push(idbuf[v]);
                    unwrap_source.push(v);
                }
                facets.push(json!(tri));
            }
        }

        let ecount = unsafe { (self.se.get_edge_count)() };
        // Periodic surfaces: an edge crossing a period boundary has no honest
        // straight-line form, so it is dropped rather than drawn across the domain.
        let mut wraps = vec![0i32; ecount.max(0) as usize];
        let wn = if ecount > 0 {
            unsafe { (self.se.get_edge_wraps)(wraps.as_mut_ptr(), ecount) }.clamp(0, ecount)
        } else {
            0
        };
        let mut wrapped_hidden = 0usize;
        let mut edges: Vec<Value> = Vec::new();
        let mut ebuf = vec![0i32; ecount.max(0) as usize * 2];
        let mut ecolors = vec![0i32; ecount.max(0) as usize];
        let mut ecn = 0;
        if ecount > 0 {
            ecn = unsafe { (self.se.get_edge_colors)(ecolors.as_mut_ptr(), ecount) }
                .clamp(0, ecount) as usize;
            let en = unsafe { (self.se.get_edges)(ebuf.as_mut_ptr(), ecount) }.clamp(0, ecount);
            for i in 0..en.max(0) as usize {
                if wn > 0 && wraps[i] != 0 {
                    wrapped_hidden += 1;
                    continue;
                }
                edges.push(json!([ebuf[i * 2], ebuf[i * 2 + 1]]));
            }
        }
        // The engine's buffers as read, before unwrapping: what geometry_hash sees.
        self.last_mesh_hash = Some(hash_buffers(&vbuf, &fbuf, &fcolors, &ebuf, &ecolors));

        // Volumes and pressures keyed by 1-based body number, in body order
        // (serde_json's preserve_order keeps "9" before "10"); body_cms is a 0-based
        // array in the same order.
        let bcount = unsafe { (self.se.get_body_count)() };
        let mut body_volumes = Map::new();
        let mut body_pressures = Map::new();
        let mut body_cms: Vec<Value> = Vec::new();
        if bcount > 0 {
            let mut vol = vec![0f64; bcount as usize];
            let mut pre = vec![0f64; bcount as usize];
            unsafe { (self.se.get_body_volumes)(vol.as_mut_ptr(), pre.as_mut_ptr(), bcount) };
            let mut cm = [0f64; 3];
            for i in 0..bcount {
                let k = (i + 1).to_string();
                body_volumes.insert(k.clone(), json!(vol[i as usize]));
                body_pressures.insert(k, json!(pre[i as usize]));
                let r = unsafe { (self.se.get_body_cm)(i, cm.as_mut_ptr()) };
                body_cms.push(if r == 3 { json!([cm[0], cm[1], cm[2]]) } else { Value::Null });
            }
        }

        let mut out = Map::new();
        out.insert("ok".into(), json!(true));
        out.insert("vertices".into(), json!(vertices));
        out.insert("vertex_ids".into(), json!(vertex_ids));
        out.insert("facets".into(), json!(facets));
        out.insert("edges".into(), json!(edges));
        out.insert("body_volumes".into(), Value::Object(body_volumes));
        out.insert("body_pressures".into(), Value::Object(body_pressures));
        out.insert("body_cms".into(), json!(body_cms));

        // Colour keys are absent unless requested, not null.
        if want_colors {
            let facet_colors = &fcolors[..fcn];
            // Same skip as `edges`, so the two stay aligned.
            let edge_colors: Vec<i32> = (0..ecn)
                .filter(|&i| !(wn > 0 && wraps[i] != 0))
                .map(|i| ecolors[i])
                .collect();
            out.insert("facet_colors".into(), json!(facet_colors));
            out.insert("edge_colors".into(), json!(edge_colors));
        }
        if !unwrap_source.is_empty() {
            out.insert("unwrap_source".into(), json!(unwrap_source));
        }
        // Reported so the UI can show that edges were hidden.
        if wrapped_hidden > 0 {
            out.insert("wrapped_edges_hidden".into(), json!(wrapped_hidden));
        }
        Value::Object(out)
    }

    // ── topo ────────────────────────────────────────────────────────────────

    fn topo_counts(&self) -> [i32; 11] {
        let mut buf = [0i32; 11];
        unsafe { (self.se.get_topo_counts)(buf.as_mut_ptr(), TOPO_COUNT) };
        buf
    }

    fn element_counts(&self) -> (i32, i32, i32, i32) {
        unsafe {
            (
                (self.se.get_vertex_count)(),
                (self.se.get_edge_count)(),
                (self.se.get_facet_count)(),
                (self.se.get_body_count)(),
            )
        }
    }

    /// Runs one topology operation and reports what it changed: element counts
    /// and the engine's topology counters, as non-zero deltas.
    pub fn topo(&mut self, req: &Value) -> Value {
        let op = match req["op"].as_str() {
            Some(o) => o,
            None => return json!({ "ok": false, "error": "op is required" }),
        };
        let n = match req["n"].as_f64() {
            Some(v) if v > 0.0 => v.floor() as i64,
            _ => 1,
        };
        // `pop` needs a generator — bare `pop` is a syntax error.
        let cmd = match op {
            "refine" => "r".to_string(),
            "equi" => format!("u {n}"),
            "vertex_avg" => "V".to_string(),
            "pop" => "pop vertices".to_string(),
            other => return json!({ "ok": false, "error": format!("unknown topology op: {other}") }),
        };

        let e0 = self.element_counts();
        let energy_start = unsafe { (self.se.get_energy)() };

        // The engine's counters hold the last command's count, not a running
        // total, so zero them first and read them afterwards rather than diffing.
        let ret = unsafe { (self.se.run)(cstring(&format!("reset_counts; {cmd}")).as_ptr()) };
        if ret != 0 {
            let msg = self.se_error("topology op failed");
            return json!({ "ok": false, "se_error": msg });
        }

        let c = self.topo_counts();
        let e1 = self.element_counts();

        // Element deltas first, then the named counters in TOPO_NAMES order.
        let mut counts = Map::new();
        for (name, a, b) in [
            ("vertices", e0.0, e1.0), ("edges", e0.1, e1.1),
            ("facets", e0.2, e1.2), ("bodies", e0.3, e1.3),
        ] {
            if a != b { counts.insert(name.into(), json!(b - a)); }
        }
        for i in 0..TOPO_COUNT as usize {
            if c[i] != 0 { counts.insert(TOPO_NAMES[i].into(), json!(c[i])); }
        }

        let output = self.command_output();
        let energy = unsafe { (self.se.get_energy)() };
        unsafe {
            json!({
                "ok": true,
                "output": output,
                "counts": Value::Object(counts),
                "energy": energy,
                "energy_delta": energy - energy_start,
                "area": (self.se.get_area)(),
                "geometry_changed": self.geometry_changed(),
            })
        }
    }

    // ── vertex_info ─────────────────────────────────────────────────────────

    pub fn vertex_info(&mut self, req: &Value) -> Value {
        let vpos = match req["vpos"].as_i64() {
            Some(v) if v >= 0 => v as i32,
            _ => return json!({ "ok": false, "error": "vpos is required" }),
        };
        let mut id = 0i32;
        let mut xyz = [0f64; 3]; // fixed 3, like se_get_vertices
        let mut attr = 0i32;
        let mut cons = [0i32; MAX_CONS as usize];

        let nc = unsafe {
            (self.se.get_vertex_info)(
                vpos, &mut id, xyz.as_mut_ptr(), &mut attr, cons.as_mut_ptr(), MAX_CONS,
            )
        };
        if nc < 0 {
            return json!({ "ok": false, "error": "invalid vertex position" });
        }

        let mut name = vec![0u8; NAME_SIZE as usize];
        let mut constraints: Vec<Value> = Vec::new();
        for &ci in &cons[..nc.min(MAX_CONS) as usize] {
            let r = unsafe { (self.se.get_constraint_name)(ci, name.as_mut_ptr(), NAME_SIZE) };
            constraints.push(json!({ "idx": ci, "name": if r == 0 { cstr(&name) } else { String::new() } }));
        }
        json!({
            "ok": true, "id": id, "xyz": [xyz[0], xyz[1], xyz[2]],
            "attr": attr, "constraints": constraints,
        })
    }

    // ── dump ────────────────────────────────────────────────────────────────

    pub fn dump(&mut self) -> Value {
        if self.loaded_file.is_none() {
            return json!({ "ok": false, "error": "No file loaded" });
        }
        // An explicit temp path: a bare `dump` writes next to the datafile, whose
        // directory can be read-only (a translocated .app).
        let path = std::env::temp_dir().join(format!("se-dump-{}.dmp", std::process::id()));
        let p = path.to_string_lossy().into_owned();

        let ret = unsafe { (self.se.run)(cstring(&format!("dump {}", se_quote(&p))).as_ptr()) };
        if ret != 0 {
            let msg = self.se_error("dump failed");
            let _ = std::fs::remove_file(&path);
            return json!({ "ok": false, "se_error": msg });
        }
        self.command_output(); // drained so warnings don't reach the next reply

        let out = match std::fs::read(&path) {
            Ok(bytes) => json!({ "ok": true, "content": String::from_utf8_lossy(&bytes) }),
            Err(e) => json!({ "ok": false, "error": format!("Could not read dump file at {p}: {e}") }),
        };
        let _ = std::fs::remove_file(&path);
        out
    }
}
