/*************************************************************
*  Surface Evolver C API  —  se_api.c
*
*  Provides a clean, FFI-friendly facade over the SE runtime for
*  any foreign caller (the app's Rust se-worker dlopen()s it).
*
*  Compilation note
*  ────────────────
*  This file must be compiled together with all other SE object
*  files: the CMake target `se` builds libse.dylib / libse.so.
*
*  Output produced by SE (via outstring / erroutstring) is
*  silently redirected to in-memory streams.  Call se_pop_output()
*  and se_pop_errout() to retrieve it after each operation.
*************************************************************/

#include "include.h"    /* pulls in every SE header transitively */
#include "se_api.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <signal.h>
#include <setjmp.h>

/* ── output capture ───────────────────────────────────────────────────── */
/*
 * open_memstream gives us an in-memory FILE* whose buffer/size we can read
 * directly.
 *
 * The engine's kb_error bailout (userio.c, `bailout:`) fclose()s outfd and
 * erroutfd, which are these streams, and points them back at stdout/stderr
 * before it longjmps. From then on cap_out_fd/cap_err_fd dangle: nothing may
 * fflush or fclose them. A stream is "closed by the bailout" when SE's
 * pointer no longer matches ours; cap_recover_after_bailout() salvages what
 * it held and reopens it. fclose() leaves open_memstream's buffer and size
 * holding the final contents, so the salvage needs no FILE* at all.
 */

static char   *cap_out_buf  = NULL;
static size_t  cap_out_size = 0;
static FILE   *cap_out_fd   = NULL;

static char   *cap_err_buf  = NULL;
static size_t  cap_err_size = 0;
static FILE   *cap_err_fd   = NULL;

/* Copy up to outmax captured bytes of a live stream into out. Buffer and size
 * are read through pointers after fflush: open_memstream updates both on a
 * flush and may move the buffer, so values taken before it can be stale. */
static size_t cap_copy(FILE *fd, char *const *membuf, const size_t *memsize,
                       char *out, size_t outmax)
{
    size_t n;
    fflush(fd);
    n = *memsize < outmax ? *memsize : outmax;
    memcpy(out, *membuf, n);
    return n;
}

/* Copy what a stream held when the bailout closed it, then free its buffer
 * (ours once the stream is closed). */
static size_t cap_take_closed(char **buf, size_t *size, char *out, size_t outmax)
{
    size_t n = 0;
    if (out && *buf) {
        n = *size < outmax ? *size : outmax;
        memcpy(out, *buf, n);
    }
    free(*buf);
    *buf  = NULL;
    *size = 0;
    return n;
}

/* Last API-level error description (not the same as SE's errmsg). */
static char se_errmsg_buf[4096];

static int se_initialized = 0;

/* Open (or re-open) both capture streams and point SE's global FILE*
 * pointers at them. */
static void open_capture_streams(void)
{
    cap_out_fd = open_memstream(&cap_out_buf, &cap_out_size);
    cap_err_fd = open_memstream(&cap_err_buf, &cap_err_size);
    outfd    = cap_out_fd;
    erroutfd = cap_err_fd;
}

/* Flush, close, free, and reopen a single capture stream.
 * *global_fd is updated so SE's outfd / erroutfd stay valid. A stream the
 * bailout already closed is not closed again (that was a double fclose). */
static void reset_cap(FILE **fd, char **buf, size_t *sz, FILE **global_fd)
{
    if (*global_fd == *fd)
        fclose(*fd);
    cap_take_closed(buf, sz, NULL, 0);
    *fd = open_memstream(buf, sz);
    *global_fd = *fd;
}

/* After a longjmp from kb_error's bailout: copy what errout held into `out`
 * (if non-NULL), drop what stdout held, and reopen whichever streams the
 * bailout closed, without touching their dangling FILE*s. Returns the bytes
 * copied. Safe to call when nothing was closed. */
static size_t cap_recover_after_bailout(char *out, size_t outmax)
{
    size_t n = 0;
    if (erroutfd != cap_err_fd) {
        n = cap_take_closed(&cap_err_buf, &cap_err_size, out, outmax);
        cap_err_fd = open_memstream(&cap_err_buf, &cap_err_size);
        erroutfd = cap_err_fd;
    } else if (out) {
        n = cap_copy(cap_err_fd, &cap_err_buf, &cap_err_size, out, outmax);
    }
    if (outfd != cap_out_fd) {
        cap_take_closed(&cap_out_buf, &cap_out_size, NULL, 0);
        cap_out_fd = open_memstream(&cap_out_buf, &cap_out_size);
        outfd = cap_out_fd;
    }
    return n;
}

/* Copy a salvaged message into se_errmsg_buf without trailing newlines, or
 * `fallback` if nothing was captured. */
static void set_errmsg_from(int n, const char *fallback, const char *arg)
{
    while (n > 0 && (se_errmsg_buf[n-1] == '\n' || se_errmsg_buf[n-1] == '\r'))
        n--;
    se_errmsg_buf[n] = '\0';
    if (n == 0)
        snprintf(se_errmsg_buf, sizeof(se_errmsg_buf), fallback, arg ? arg : "(null)");
}

/* ── SIGINT (Stop) ────────────────────────────────────────────────────── */
/*
 * SE's own catcher (utility.c) longjmps out of the signal handler, via
 * kb_error(RECOVERABLE_QUIET), whenever the engine is not iterating: into
 * jumpbuf[0], whose se_run frame has usually returned. That is undefined
 * behaviour, and hangs the worker when Stop's SIGINT lands during a mesh
 * fetch. This handler keeps only catcher's safe half: during an iteration
 * (or a Hessian iteration) ask it to break, which makes SE abort the command
 * with ERROR 2073 and keep the surface; at any other moment, do nothing.
 * Async-signal-safe: plain stores to ints, no output, no jump.
 */
static void se_sigint(int sig)
{
    (void)sig;
    if (iterate_flag == 1 || iterate_flag == 2) {
        breakflag = BREAKFULL;
        iterate_flag = 0;            /* exactly what catcher does */
    } else if (hessian_iterate_flag == 1) {
        breakflag = BREAKFULL;
    }
}

/* ── se_init ──────────────────────────────────────────────────────────── */
/*
 * Performs the initialisation SE's own main() does, in the same order, minus
 * anything that reads argv or drives the terminal: message buffer, parser ctype
 * tables, machine-epsilon constants, output capture, integration coefficients,
 * the single-thread data structure, and the signal handlers.
 *
 * Idempotent by the `se_initialized` flag, and it has to be: calling the
 * underlying SE initialisers twice corrupts the heap, which is why one process
 * hosts exactly one engine for its whole life.
 *
 * Note the side effects on the process, not just on this library — SIGINT (see
 * se_sigint) and friends are captured globally, and stdout/stderr are redirected to in-memory
 * streams. A host application cannot undo either; it isolates them by keeping
 * the engine in a subprocess.
 */
int se_init(void)
{
    if (se_initialized)
        return 0;

    /* message buffer used by SE's sprintf-based output helpers */
    msgmax = 2000;
    if (!msg)
        msg = my_list_calloc(1, msgmax, ETERNAL_BLOCK);

    set_ctypes();   /* ctype tables used by the parser */

    /* compute machine epsilon, precision constants */
    { REAL eps, one = 1.0;
      for (eps = 1.0; one + eps != one; eps /= 2.0);
      machine_eps      = 2.0 * eps;
      root8machine_eps = sqrt(sqrt(sqrt((double)machine_eps)));
      DPREC            = (int)floor(-log((double)machine_eps) / log(10.0));
      DWIDTH           = DPREC + 3;
    }

    if (sizeof(element_id) > sizeof(REAL)) {
        snprintf(se_errmsg_buf, sizeof(se_errmsg_buf),
                 "Bad datatype sizes: element_id (%zu bytes) > REAL (%zu bytes)",
                 sizeof(element_id), sizeof(REAL));
        return -1;
    }

    /* redirect SE output to in-memory buffers */
    open_capture_streams();

    /* SE internal initializations that main() performs */
    print_express(NULL, 0);   /* initialise string-expression allocation */
    find_cpu_speed();
    scoeff_init();            /* 1-D Gaussian integration coefficients   */
    vcoeff_init();            /* volume integration coefficients          */

    /* set up single-thread data structure (non-threaded path) */
    if (!thread_data_ptrs) {
        thread_data_ptrs    = &default_thread_data_ptr;
        thread_data_ptrs[0] = &default_thread_data;
    }

    /* signal handlers – mirrors what main() installs */
    {   /* SIGINT gets the facade's handler, not catcher (see se_sigint).
         * SA_RESTART so a blocked read() in the host just resumes. */
        struct sigaction sa;
        memset(&sa, 0, sizeof(sa));
        sa.sa_handler = se_sigint;
        sigemptyset(&sa.sa_mask);
        sa.sa_flags = SA_RESTART;
        sigaction(SIGINT, &sa, NULL);
    }
#ifdef SIGUSR1
    signal(SIGUSR1, catcher);
#endif
#ifdef SIGTERM
    signal(SIGTERM, catcher);
#endif
#ifdef SIGHUP
    signal(SIGHUP, catcher);
#endif
#ifdef SIGPIPE
    signal(SIGPIPE, catcher);
#endif

    /* prime the error-recovery jump target so kb_error longjmps land
     * somewhere safe rather than into uninitialised stack memory */
    subshell_depth = 0;
    setjmp(jumpbuf[0]);

    se_errmsg_buf[0] = '\0';
    se_initialized   = 1;
    return 0;
}

/* ── se_load ──────────────────────────────────────────────────────────── */
/*
 * Parses a .fe datafile into the global `web` and computes its initial energy.
 *
 * Failure is detected three different ways, because SE reports it three ways:
 * a recoverable-class error (datafile, parse) longjmps out of startup() via
 * kb_error's bailout (caught below), a parse error can instead write to the
 * captured stderr while leaving zero vertices, and an unsupported model parses
 * cleanly but cannot be drawn. Each sets se_last_error() and returns -1. An
 * UNRECOVERABLE error calls exit(): nothing here can catch that, which is one
 * reason the engine lives in a disposable worker process.
 *
 * On failure the engine is left in a half-initialised state that no subsequent
 * call can clean up — the caller must discard the process rather than retry.
 */
int se_load(const char *filename)
{
    if (!se_initialized)
        return -1;

    /* Recoverable-class kb_error()s longjmp to jumpbuf[subshell_depth].
     * Catch them here so the caller gets a clean error return. */
    subshell_depth = 0;
    if (setjmp(jumpbuf[0]) != 0) {
        /* The bailout closed both capture streams: salvage the engine's own
         * error text and reopen them, or later output leaks to stdout. */
        int n = (int)cap_recover_after_bailout(se_errmsg_buf, sizeof(se_errmsg_buf) - 1);
        set_errmsg_from(n, "Error loading '%s'", filename);
        return -1;
    }

    /* startup() resets global web state, opens and parses the .fe file */
    startup((char *)filename);

    /* ensure energy / area / volumes are computed */
    recalc();

    /* If startup produced error output and loaded no vertices, report failure */
    fflush(cap_err_fd);   /* brings cap_err_size up to date */
    if (cap_err_size > 0 && web.skel[VERTEX].count == 0) {
        int n = (int)cap_copy(cap_err_fd, &cap_err_buf, &cap_err_size,
                              se_errmsg_buf, sizeof(se_errmsg_buf) - 1);
        while (n > 0 && (se_errmsg_buf[n-1] == '\n' || se_errmsg_buf[n-1] == '\r'))
            n--;
        se_errmsg_buf[n] = '\0';
        return -1;
    }

    /* Soapfilm only. STRING facets are polygons with any number of edges and
     * SIMPLEX cells are k-simplices; se_get_facets() can express neither, so
     * those surfaces would draw as a bare edge web or as nothing at all.
     * Reject at load rather than render a lie. `se_run("...")` is unaffected —
     * this gate is about what we can *draw*, not what the engine can compute. */
    if (web.representation != SOAPFILM) {
        snprintf(se_errmsg_buf, sizeof(se_errmsg_buf),
                 "Unsupported model: this build renders the soapfilm "
                 "(2-D triangulated) model only, but '%s' declares %s.",
                 filename ? filename : "(null)",
                 web.representation == STRING ? "STRING" : "SIMPLEX");
        return -1;
    }

    /* The datafile's `read` section: SE's own main() runs it after loading
     * (exec_commands until the command file is exhausted), and its setup and
     * procedures are part of the model (phelanc.fe's `set body target 1`,
     * every file's `gogo`). se_init pushes no stdin, so the datafile is the
     * only command source and exec_commands stops when it pops. Lines are
     * not echoed; the commands' own output is captured as usual.
     * Like main(), a failing command abandons the rest of the section (the
     * bailout pops the command file) but keeps the loaded surface: its
     * message goes back on errout for the caller instead of failing the load. */
    {
        volatile int old_quiet = quiet_load_flag;
        if (setjmp(jumpbuf[0]) == 0) {
            quiet_load_flag = 1;
            exec_commands(NULL, "");
        } else {
            char msg[2048];
            size_t n = cap_recover_after_bailout(msg, sizeof(msg) - 1);
            fwrite(msg, 1, n, cap_err_fd);
        }
        quiet_load_flag = old_quiet;
    }

    se_errmsg_buf[0] = '\0';
    return 0;
}

/* ── se_run ───────────────────────────────────────────────────────────── */
/*
 * Runs one command through SE's own interpreter, so the entire command language
 * stays reachable without this facade having to model any of it.
 *
 * Two error paths, nested. command() has its own setjmp for ordinary parse and
 * runtime errors; anything that escapes it lands in the jumpbuf established
 * here. The second path needs care: the engine's bailout closes our capture
 * streams and repoints outfd/erroutfd at the real stdout/stderr, so the error
 * text has to be salvaged before the streams are reopened, or it is lost.
 *
 * Blocking; SIGINT aborts an iteration (see se_sigint and se_api.h).
 */
int se_run(const char *cmd)
{
    if (!se_initialized || !cmd)
        return -1;

    /* Establish a fresh jumpbuf[0] so that RECOVERABLE errors (which call
     * longjmp(jumpbuf[subshell_depth], 1) from kb_error's bailout path)
     * land here rather than in a stale stack frame from se_load().
     * kb_error's bailout also closes our capture streams and resets
     * outfd/erroutfd to stdout/stderr, so we must re-open them on error. */
    subshell_depth = 0;
    se_errmsg_buf[0] = '\0';   /* a success must not leave an older failure */
    last_error = 0;            /* every kb_error() sets it; see below */
    if (setjmp(jumpbuf[0]) != 0) {
        /* A RECOVERABLE error escaped command()'s cmdbuf handler. The bailout
         * closed both capture streams; salvage the error text from what they
         * held, then reopen them. */
        int n = (int)cap_recover_after_bailout(se_errmsg_buf, sizeof(se_errmsg_buf) - 1);
        set_errmsg_from(n, "SE error during command: %s", cmd);
        return -1;
    }

    /* SE's `load` command longjmps to loadjumpbuf, which only the standalone
     * main() sets: in libse it is zeroed, and the jump would crash the process.
     * Catch it and turn it into an ordinary RECOVERABLE error, whose bailout
     * does the cleanup and lands in the jumpbuf[0] handler above.
     * Refused rather than performed: the host owns which file a session has. */
    if (setjmp(loadjumpbuf) != 0)
        kb_error(9001, "The load command is not available here: "
                       "use File > Open to open another datafile.\n",
                 RECOVERABLE);

    /* old_menu() calls command() which has its own cmdbuf setjmp for
     * parse/command errors, then calls recalc() if change_flag is set.
     * command() returns 1 on normal success, 0 on parse/runtime error,
     * END_COMMANDS on quit.  Normalise to POSIX: 0 = success, -1 = error.
     * command() also returns 0 for input with nothing to run (blank, comment
     * only); that path raises no kb_error(), so last_error is still 0. */
    int retval = old_menu((char *)cmd);
    if (retval == 1 || last_error == 0)
        return 0;
    /* Ordinary error, caught by command()'s own handler: copy (not drain) the
     * engine's message so se_last_error() describes this failure. */
    int n = (int)cap_copy(cap_err_fd, &cap_err_buf, &cap_err_size,
                          se_errmsg_buf, sizeof(se_errmsg_buf) - 1);
    while (n > 0 && (se_errmsg_buf[n-1] == '\n' || se_errmsg_buf[n-1] == '\r'))
        n--;
    se_errmsg_buf[n] = '\0';
    if (n == 0)
        snprintf(se_errmsg_buf, sizeof(se_errmsg_buf),
                 "SE error %d during command: %s", last_error, cmd);
    return -1;
}

/* ── scalar state accessors ───────────────────────────────────────────── */
/* Unguarded reads of the `web` global — no se_initialized check, so these
 * return 0 rather than an error before a surface is loaded. Deliberate: they
 * are called on every stats refresh and have no failure mode worth a branch.
 * The contract is in se_api.h. */

double se_get_energy(void) { return (double)web.total_energy; }
double se_get_area(void)   { return (double)web.total_area;   }
double se_get_scale(void)  { return (double)web.scale;        }

int se_get_sdim(void)         { return web.sdim; }
int se_get_vertex_count(void) { return (int)web.skel[VERTEX].count; }
int se_get_edge_count(void)   { return (int)web.skel[EDGE].count;   }
int se_get_facet_count(void)  { return (int)web.skel[FACET].count;  }
int se_get_body_count(void)   { return web.bodycount;               }

/* ── se_get_vertices ──────────────────────────────────────────────────── */

int se_get_vertices(double *out, int max_count)
{
    vertex_id v_id;
    int sdim = web.sdim;
    int n    = 0;

    if (!se_initialized || !out || max_count <= 0)
        return -1;

    /* Always emit exactly 3 components per vertex so the stride-3 caller is
       correct for any space dimension: pad z=0 for sdim<3 (2-D models render
       flat), keep the first 3 coords for sdim>3 (e.g. simplex sdim=4). */
    FOR_ALL_VERTICES(v_id) {
        REAL *x = get_coord(v_id);
        int j;
        if (n >= max_count)
            break;
        for (j = 0; j < 3; j++)
            out[n * 3 + j] = (j < sdim) ? (double)x[j] : 0.0;
        n++;
    }
    return n;
}

/* ── se_get_vertex_ids ────────────────────────────────────────────────── */
/* The inverse of the ordinal→position map se_get_facets builds: given a row in
 * the vertex buffer, the SE ordinal to quote back at the user or at a command.
 * Ordinals are not row indices — deletions leave gaps. */
int se_get_vertex_ids(int *ids, int max_count)
{
    vertex_id v_id;
    int n = 0;

    if (!se_initialized || !ids || max_count <= 0)
        return -1;

    FOR_ALL_VERTICES(v_id) {
        if (n >= max_count)
            break;
        ids[n++] = ordinal(v_id) + 1;  /* 1-based, matching SE display */
    }
    return n;
}

/* ── se_get_facets ────────────────────────────────────────────────────── */
/*
 * Triangle vertex indices, as positions into the se_get_vertices() buffer.
 *
 * The translation is the whole point: SE identifies vertices by ordinal, which
 * has gaps after deletions, while a GPU index buffer needs dense 0-based rows.
 * So a scratch ordinal→position table is built per call from the same
 * FOR_ALL_VERTICES walk se_get_vertices uses, guaranteeing the two agree.
 * Rebuilt every call rather than cached because any topology command
 * invalidates it, and a stale map produces silently wrong geometry.
 */
int se_get_facets(int *out, int max_count)
{
    facet_id f_id;
    vertex_id v_id;
    int n = 0;
    int max_ord = 0;
    int *ord_to_pos = NULL;
    int pos;

    if (!se_initialized || !out || max_count <= 0)
        return -1;
    /* STRING/SIMPLEX models carry no triangulated facets — report zero
     * (not an error) so curve files render via se_get_edges() instead. */
    if (web.representation != SOAPFILM)
        return 0;

    /* Build ordinal→position map so indices match se_get_vertices() order.
     * Ordinals can have gaps after vertex deletions. */
    FOR_ALL_VERTICES(v_id) {
        int ord = ordinal(v_id);
        if (ord > max_ord) max_ord = ord;
    }
    ord_to_pos = (int *)calloc(max_ord + 1, sizeof(int));
    if (!ord_to_pos)
        return -1;
    pos = 0;
    FOR_ALL_VERTICES(v_id) {
        ord_to_pos[ordinal(v_id)] = pos++;
    }

    FOR_ALL_FACETS(f_id) {
        facetedge_id fe;
        int verts[3];
        int k;

        if (n >= max_count)
            break;
        if (inverted(f_id))
            continue;

        fe = get_facet_fe(f_id);
        if (!valid_id(fe))
            continue;

        for (k = 0; k < 3; k++) {
            int ord = ordinal(get_fe_tailv(fe));
            verts[k] = ord_to_pos[ord];  /* sequential position in vertex buf */
            fe = get_next_edge(fe);      /* next edge around this facet */
        }
        out[n * 3 + 0] = verts[0];
        out[n * 3 + 1] = verts[1];
        out[n * 3 + 2] = verts[2];
        n++;
    }
    free(ord_to_pos);
    return n;
}

/* ── se_get_edges ─────────────────────────────────────────────────────── */
/*
 * Two vertex positions per edge, packed [t0,h0, t1,h1, ...].  Positions are
 * sequential indices matching se_get_vertices() row order (same ordinal→pos
 * map se_get_facets uses).  Works for every representation — this is the only
 * geometry the STRING (1-D) model produces, so no SOAPFILM guard here.
 */
int se_get_edges(int *out, int max_count)
{
    edge_id   e_id;
    vertex_id v_id;
    int n = 0, max_ord = 0, pos;
    int *ord_to_pos = NULL;

    if (!se_initialized || !out || max_count <= 0)
        return -1;

    FOR_ALL_VERTICES(v_id) {
        int ord = ordinal(v_id);
        if (ord > max_ord) max_ord = ord;
    }
    ord_to_pos = (int *)calloc((size_t)(max_ord + 1), sizeof(int));
    if (!ord_to_pos)
        return -1;
    pos = 0;
    FOR_ALL_VERTICES(v_id)
        ord_to_pos[ordinal(v_id)] = pos++;

    FOR_ALL_EDGES(e_id) {
        vertex_id tv, hv;
        if (n >= max_count)
            break;
        tv = get_edge_tailv(e_id);
        hv = get_edge_headv(e_id);
        if (!valid_id(tv) || !valid_id(hv))
            continue;
        out[n * 2 + 0] = ord_to_pos[ordinal(tv)];
        out[n * 2 + 1] = ord_to_pos[ordinal(hv)];
        n++;
    }
    free(ord_to_pos);
    return n;
}

/* ── se_get_facet_colors ──────────────────────────────────────────────── */
/* SE colour-table index for each facet's front and back, in the same row order
 * as se_get_facets (non-inverted facets only).  Either array may be NULL.
 * Returns facet count written, or -1.  Colour CLEAR is -1. */
int se_get_facet_colors(int *front, int *back, int max_count)
{
    facet_id f_id;
    int n = 0;
    if (!se_initialized || max_count <= 0)
        return -1;
    /* 0 = "not applicable to this representation", kept apart from the -1
     * argument check above: a wrong model is not a caller error. */
    if (web.representation != SOAPFILM)
        return 0;
    FOR_ALL_FACETS(f_id) {
        facetedge_id fe;
        if (inverted(f_id)) continue;
        fe = get_facet_fe(f_id);
        if (!valid_id(fe)) continue;
        if (n >= max_count) break;
        if (front) front[n] = get_facet_frontcolor(f_id);
        if (back)  back[n]  = get_facet_backcolor(f_id);
        n++;
    }
    return n;
}


/* ── se_get_edge_colors ───────────────────────────────────────────────── */
/* Iterates edges in se_get_edges() row order, using the identical FOR_ALL_EDGES
 * walk and valid-endpoint filter so row i is the same edge in both. */
int se_get_edge_colors(int *out, int max_count)
{
    edge_id e_id;
    int n = 0;
    if (!se_initialized || !out || max_count <= 0)
        return -1;
    FOR_ALL_EDGES(e_id) {
        if (!valid_id(get_edge_tailv(e_id)) || !valid_id(get_edge_headv(e_id))) continue;
        if (n >= max_count) break;
        out[n++] = get_edge_color(e_id);
    }
    return n;
}

/* ── periodicity ──────────────────────────────────────────────────────── */
/*
 * Per-edge wrap code, in se_get_edges() row order (same FOR_ALL_EDGES walk and
 * the same validity filter, so index i lines up across all three accessors).
 *
 * 0 means the edge does not cross a period boundary.  Non-zero packs 6 bits
 * per dimension (see torus.c); callers that only need "is this edge wrapped"
 * can test against 0 and ignore the encoding.
 *
 * Returns the number written, 0 if the surface is not periodic, -1 on error.
 *
 * The gate is web.symmetry_flag rather than web.torus_flag on purpose:
 * E_WRAP_ATTR is only given storage by expand_attribute(EDGE,...) when a
 * symmetry group is in effect (lexinit.c), so calling get_edge_wrap() on a
 * plain surface reads a zero-length attribute slot.
 */
int se_get_edge_wraps(int *out, int max_count)
{
    edge_id e_id;
    int n = 0;
    if (!se_initialized || !out || max_count <= 0)
        return -1;
    if (!web.symmetry_flag)
        return 0;
    FOR_ALL_EDGES(e_id) {
        if (!valid_id(get_edge_tailv(e_id)) || !valid_id(get_edge_headv(e_id))) continue;
        if (n >= max_count) break;
        out[n++] = (int)get_edge_wrap(e_id);
    }
    return n;
}


/* ── se_get_facet_coords ──────────────────────────────────────────────── */
/*
 * Facet corner coordinates with each facet unwrapped across period
 * boundaries, so a facet that crosses the cell is returned whole, next to its
 * first vertex, instead of with corners on opposite sides of the domain.
 * Same walk as SE's own "connected" display (graphgen.c): start at the first
 * corner with the identity wrap and compose each edge's wrap going round.
 *
 * 9 doubles per facet (3 corners x stride 3, z = 0 below sdim 3), in exactly
 * the se_get_facets order and filter, so row i is the same facet in both.
 * Returns 0 if the surface is not periodic (callers use se_get_facets alone),
 * gated on symmetry_flag for the reason given at se_get_edge_wraps.
 */
int se_get_facet_coords(double *out, int max_count)
{
    facet_id f_id;
    int n = 0;
    if (!se_initialized || !out || max_count <= 0)
        return -1;
    if (web.representation != SOAPFILM || !web.symmetry_flag)
        return 0;
    FOR_ALL_FACETS(f_id) {
        facetedge_id fe;
        WRAPTYPE wrap = 0;   /* identity: no period crossed yet */
        int k, j;
        if (n >= max_count)
            break;
        if (inverted(f_id))
            continue;
        fe = get_facet_fe(f_id);
        if (!valid_id(fe))
            continue;
        for (k = 0; k < 3; k++) {
            REAL y[MAXCOORD];
            (*sym_wrap)(get_coord(get_fe_tailv(fe)), y, wrap);
            for (j = 0; j < 3; j++)
                out[n * 9 + k * 3 + j] = j < SDIM ? (double)y[j] : 0.0;
            wrap = (*sym_compose)(wrap, get_fe_wrap(fe));
            fe = get_next_edge(fe);
        }
        n++;
    }
    return n;
}


/* ── se_get_bounding_box ──────────────────────────────────────────────── */
/*
 * Axis-aligned bounds of the current surface, min[] and max[] over sdim
 * coordinates.  Computed directly from vertex positions.
 *
 * The engine has its own bounding_box global, but it is filled by graphgen()
 * (graphgen.c:269, 955-1024), and nothing in this facade ever calls graphgen —
 * so it stays at its initial value.  Note the graphics pipeline *is* linked
 * into libse: CMakeLists builds SE_GRAPHICS_COMMON unconditionally and
 * SE_HEADLESS only swaps the backend (xgraph.c -> nulgraph.c).  Linked but
 * never invoked, which is not the same as absent.
 *
 * Returns sdim on success, -1 on error, 0 if no vertices.
 */
int se_get_bounding_box(double *out_min, double *out_max)
{
    vertex_id v_id;
    int sdim = web.sdim;
    int j, any = 0;

    if (!se_initialized || !out_min || !out_max)
        return -1;

    for (j = 0; j < sdim; j++) {
        out_min[j] =  1e30;
        out_max[j] = -1e30;
    }

    FOR_ALL_VERTICES(v_id) {
        REAL *x = get_coord(v_id);
        any = 1;
        for (j = 0; j < sdim; j++) {
            double c = (double)x[j];
            if (c < out_min[j]) out_min[j] = c;
            if (c > out_max[j]) out_max[j] = c;
        }
    }
    if (!any) {
        for (j = 0; j < sdim; j++) { out_min[j] = 0.0; out_max[j] = 0.0; }
        return 0;
    }
    return sdim;
}

/* ── se_get_lagrange_order ────────────────────────────────────────────── */
/* Polynomial order of elements.  >1 means edge-midpoint control vertices are
 * present and the linear-triangle render is geometrically wrong — UI should
 * warn.  Returns web.lagrange_order, or -1 if uninitialised. */
int se_get_lagrange_order(void)
{
    if (!se_initialized)
        return -1;
    return web.lagrange_order;
}


/* ── se_get_body_volumes ──────────────────────────────────────────────── */
/* Both quantities come from the same body walk, so they are fetched together
 * and either output may be NULL — a caller wanting only volumes pays one pass,
 * not two. Values are whatever the last recalc() left; se_run() triggers that
 * itself when a command sets change_flag. */
int se_get_body_volumes(double *volumes, double *pressures, int max_count)
{
    body_id b_id;
    int n = 0;

    if (!se_initialized || max_count <= 0)
        return -1;

    FOR_ALL_BODIES(b_id) {
        if (n >= max_count)
            break;
        if (volumes)   volumes[n]   = (double)get_body_volume(b_id);
        if (pressures) pressures[n] = (double)get_body_pressure(b_id);
        n++;
    }
    return n;
}

/* ── se_get_topo_counts ───────────────────────────────────────────────── */
/* Cumulative topology-operation counters (they accumulate over the session;
 * diff before/after a command for per-command deltas).  Fixed order:
 *   0 equi  1 edge_refine  2 facet_refine  3 vertex_dissolve  4 edge_dissolve
 *   5 facet_dissolve  6 vertex_pop  7 edge_pop  8 edgeswap  9 fix  10 unfix
 * Returns number written (<= SE_TOPO_COUNT), or -1 on error. */
int se_get_topo_counts(int *out, int max_count)
{
    int vals[SE_TOPO_COUNT];
    int i, n;
    if (!se_initialized || !out || max_count <= 0)
        return -1;
    vals[0]  = web.equi_count;
    vals[1]  = web.edge_refine_count;
    vals[2]  = web.facet_refine_count;
    vals[3]  = web.vertex_dissolve_count;
    vals[4]  = web.edge_dissolve_count;
    vals[5]  = web.facet_dissolve_count;
    vals[6]  = web.vertex_pop_count;
    vals[7]  = web.edge_pop_count;
    vals[8]  = web.edgeswap_count;
    vals[9]  = web.fix_count;
    vals[10] = web.unfix_count;
    n = (max_count < SE_TOPO_COUNT) ? max_count : SE_TOPO_COUNT;
    for (i = 0; i < n; i++)
        out[i] = vals[i];
    return n;
}

/* On a torus, the wrap that puts each of a body's vertices in one periodic
 * copy, indexed by vertex ordinal: breadth-first from the first corner,
 * composing edge wraps round each facet (se_get_facet_coords' walk, across the
 * whole body). Facet i has corner ordinals vo[3i..3i+2], and ew[3i+k] is the
 * wrap of its edge from corner k to corner k+1. Caller frees; NULL on
 * allocation failure, or when no such placement exists: the walk missed a
 * corner (a surface in pieces, e.g. a cell with a bubble inside, whose pieces
 * may be stored in different copies) or an edge disagrees with the shifts it
 * joins (a body that wraps round the torus into itself, e.g. a slab). */
static WRAPTYPE *body_vertex_wraps(const int *vo, const WRAPTYPE *ew, int nf)
{
    size_t nv = (size_t)web.skel[VERTEX].max_ord + 1;
    int i, k, v, head = 0, tail = 0;
    WRAPTYPE *wrap = (WRAPTYPE *)calloc(nv, sizeof(WRAPTYPE));
    char *placed   = (char *)calloc(nv, 1);
    int *first     = (int *)calloc(nv + 1, sizeof(int));
    int *inc       = (int *)malloc(((size_t)nf * 3 + 1) * sizeof(int));
    int *queue     = (int *)malloc(nv * sizeof(int));

    if (wrap && placed && first && inc && queue) {
        /* inc[first[v] .. first[v+1]-1]: the corners (3i+k) at vertex v */
        for (i = 0; i < nf * 3; i++) first[vo[i] + 1]++;
        for (v = 0; v < (int)nv; v++) first[v + 1] += first[v];
        for (i = 0; i < nf * 3; i++) inc[first[vo[i]]++] = i;
        for (v = (int)nv; v > 0; v--) first[v] = first[v - 1];
        first[0] = 0;

        if (nf > 0) { placed[vo[0]] = 1; queue[tail++] = vo[0]; }
        while (head < tail) {
            v = queue[head++];
            for (i = first[v]; i < first[v + 1]; i++) {
                int c = inc[i], f = c - c % 3;
                for (k = 0; k < 2; k++) {       /* the facet's next two corners */
                    int from = f + (c - f + k) % 3, to = f + (c - f + k + 1) % 3;
                    if (placed[vo[to]]) continue;
                    wrap[vo[to]] = (*sym_compose)(wrap[vo[from]], ew[from]);
                    placed[vo[to]] = 1;
                    queue[tail++] = vo[to];
                }
            }
        }
        for (i = 0; i < nf * 3 && wrap; i++) {
            int to = i - i % 3 + (i % 3 + 1) % 3;
            if (!placed[vo[i]] || wrap[vo[to]] != (*sym_compose)(wrap[vo[i]], ew[i])) {
                free(wrap);
                wrap = NULL;
            }
        }
    } else {
        free(wrap);
        wrap = NULL;
    }
    free(placed); free(first); free(inc); free(queue);
    return wrap;
}

/* ── se_get_body_cm ───────────────────────────────────────────────────── */
/*
 * Volume-weighted centre of mass of the body at ordinal `body_idx`.
 *
 * The engine's bptr->cm field is written only by graphgen() (graphgen.c:2467),
 * which this facade never calls, so we compute it directly: decompose the
 * body's bounding surface into tetrahedra (origin, a, b, c) per oriented facet.
 *   signed tet volume  v = a·(b×c)/6
 *   tet centroid          (a+b+c)/4
 *   body centroid = Σ v·centroid / Σ v
 * Each facet bounds get_facet_body(f) on one side and the inverse on the other;
 * contributions are signed so only the net (closed) body volume survives.
 * On a torus the body's vertices are first placed in one periodic copy (a cell
 * crossing the boundary would otherwise average opposite sides of the domain),
 * and the result is reduced into the periodic cell.
 * SOAPFILM + sdim 3 only.  Fills out_xyz[0..2]; returns 3, 0 if the surface is
 * not SOAPFILM/sdim-3 (not applicable, not an error), or -1 on bad arguments /
 * out-of-range / degenerate (near-zero volume) / a cell touching its own
 * periodic copy / on a torus, a body in pieces or wrapping into itself / a body
 * its facets don't enclose.
 */
int se_get_body_cm(int body_idx, double *out_xyz)
{
    body_id  target = NULLID, b_id;
    facet_id f_id;
    vertex_id *vid;
    WRAPTYPE *ew;
    double *sgn;
    int *vo, n = 0, nf = 0, nf_all, i, k;
    double V = 0.0, M[3] = {0, 0, 0};
    WRAPTYPE *wrap = NULL;

    if (!se_initialized || !out_xyz || body_idx < 0)
        return -1;
    if (web.representation != SOAPFILM || web.sdim != 3)
        return 0;   /* not applicable — see the convention note above */

    FOR_ALL_BODIES(b_id) {
        if (n == body_idx) { target = b_id; break; }
        n++;
    }
    if (!valid_id(target))
        return -1;
    /* The body's facets, the side of each it lies on, and their corners and
     * edge wraps, in one scan. */
    nf_all = web.skel[FACET].count;
    vid = (vertex_id *)malloc(((size_t)nf_all * 3 + 1) * sizeof(vertex_id));
    vo  = (int *)malloc(((size_t)nf_all * 3 + 1) * sizeof(int));
    ew  = (WRAPTYPE *)malloc(((size_t)nf_all * 3 + 1) * sizeof(WRAPTYPE));
    sgn = (double *)malloc(((size_t)nf_all + 1) * sizeof(double));
    if (!vid || !vo || !ew || !sgn) { free(vid); free(vo); free(ew); free(sgn); return -1; }
    FOR_ALL_FACETS(f_id) {
        facetedge_id fe;
        int front, back;
        if (inverted(f_id)) continue;
        fe = get_facet_fe(f_id);
        if (!valid_id(fe)) continue;
        front = equal_id(get_facet_body(f_id), target);
        back  = equal_id(get_facet_body(inverse_id(f_id)), target);
        if (!front && !back) continue;
        if (front && back) {
            /* The cell touches its own periodic copy: its surface holds this
             * facet twice, in two copies, so one shift per vertex can't place
             * it and there is no single centre to report. */
            free(vid); free(vo); free(ew); free(sgn);
            return -1;
        }
        if (nf == nf_all) break;   /* count out of step: don't overrun */
        for (k = 0; k < 3; k++, fe = get_next_edge(fe)) {
            vid[nf * 3 + k] = get_fe_tailv(fe);
            vo[nf * 3 + k]  = ordinal(vid[nf * 3 + k]);
            ew[nf * 3 + k]  = web.symmetry_flag ? get_fe_wrap(fe) : 0;
        }
        sgn[nf++] = front ? 1.0 : -1.0;
    }
    /* Raw coordinates of a cell that crosses the period boundary come from
     * opposite sides of the domain, and their average lands mid-cell. Walked
     * even when no edge wraps: a body in pieces can store each in another copy. */
    if (web.symmetry_flag && !(wrap = body_vertex_wraps(vo, ew, nf))) {
        free(vid); free(vo); free(ew); free(sgn);
        return -1;
    }

    for (i = 0; i < nf; i++) {
        REAL p[3][MAXCOORD];
        double a[3], b[3], c[3], cross[3], v;

        for (k = 0; k < 3; k++) {
            vertex_id tv = vid[i * 3 + k];
            if (wrap) (*sym_wrap)(get_coord(tv), p[k], wrap[vo[i * 3 + k]]);
            else memcpy(p[k], get_coord(tv), sizeof(REAL) * 3);
        }
        for (k = 0; k < 3; k++) { a[k] = (double)p[0][k]; b[k] = (double)p[1][k]; c[k] = (double)p[2][k]; }

        cross[0] = b[1]*c[2] - b[2]*c[1];
        cross[1] = b[2]*c[0] - b[0]*c[2];
        cross[2] = b[0]*c[1] - b[1]*c[0];
        v = sgn[i] * (a[0]*cross[0] + a[1]*cross[1] + a[2]*cross[2]) / 6.0;

        V += v;
        for (k = 0; k < 3; k++)
            M[k] += v * (a[k] + b[k] + c[k]) / 4.0;
    }

    free(vid); free(vo); free(ew); free(sgn);
    free(wrap);
    if (fabs(V) < 1e-15)
        return -1;
    /* The facets must enclose the whole body. One closed partly by a constraint
     * wall (`content` integrals) or a volconst has volume they don't see, and
     * its centre can't be had from them. Curved-element facets miss the
     * engine's volume by up to ~37% even closed, so they skip the check.
     * shortcut: a curved body closed by a wall gets a wrong centre again;
     * detect volconst / content-integral constraints directly if that matters. */
    if (web.modeltype == LINEAR &&
        fabs(V - (double)get_body_volume(target)) > 1e-3 * fabs((double)get_body_volume(target)))
        return -1;
    for (k = 0; k < 3; k++)
        out_xyz[k] = M[k] / V;
    if (web.torus_flag) {
        /* Into the periodic cell the surface is drawn in: the unit-cell
         * coordinate along period i is inverse_periods[i]·x (graphgen.c's
         * convention), and sym_wrap applies the integer shifts. */
        REAL x[MAXCOORD], y[MAXCOORD];
        WRAPTYPE w = 0;
        int i;
        for (k = 0; k < 3; k++) x[k] = out_xyz[k];
        for (i = SDIM - 1; i >= 0; i--) {
            w <<= TWRAPBITS;
            w |= (WRAPTYPE)(-(int)floor(SDIM_dot(web.inverse_periods[i], x))) & WRAPMASK;
        }
        (*sym_wrap)(x, y, w);
        for (k = 0; k < 3; k++) out_xyz[k] = (double)y[k];
    }
    return 3;
}

/* ── se_get_vertex_info (element inspector) ────────────────────────────── */
/*
 * Detail for the vertex at sequential position `vpos` (matching se_get_vertices
 * row order).  out_id ← 1-based SE ordinal; out_xyz ← ALWAYS 3 doubles, zero-
 * padded above sdim exactly as se_get_vertices does (NOT sdim coords — sizing
 * this buffer from se_get_sdim() would under-allocate on 2-D files);
 * out_attr ← the attribute bitmap (FIXED 0x40, BOUNDARY 0x80, CONSTRAINT 0x400,
 * …); out_cons ← active constraint indices (up to cons_max).  Any out param may
 * be NULL.  Returns the number of constraints on the vertex, which may exceed
 * cons_max — the count is the true total, the buffer holds only what fit.
 * Returns -1 on error / out-of-range.
 */
int se_get_vertex_info(int vpos, int *out_id, double *out_xyz, int *out_attr,
                       int *out_cons, int cons_max)
{
    vertex_id v_id = NULLID;
    int n = 0, sdim = web.sdim, j, found = 0;
    conmap_t *cm;
    int count, w;

    if (!se_initialized || vpos < 0)
        return -1;
    FOR_ALL_VERTICES(v_id) {
        if (n == vpos) { found = 1; break; }
        n++;
    }
    if (!found || !valid_id(v_id))
        return -1;

    if (out_id)  *out_id  = ordinal(v_id) + 1;
    if (out_xyz) { REAL *x = get_coord(v_id); for (j = 0; j < 3; j++) out_xyz[j] = (j < sdim) ? (double)x[j] : 0.0; }
    if (out_attr) *out_attr = (int)get_attr(v_id);

    cm    = get_v_constraint_map(v_id);
    count = (int)cm[0];
    for (j = 1, w = 0; j <= count; j++, w++) {
        if (out_cons && w < cons_max)
            out_cons[w] = (int)(cm[j] & CONMASK);
    }
    return count;
}

/* ── se_get_constraint_name ───────────────────────────────────────────── */
/* Name of constraint `con_idx` (1..web.highcon) → buf.  Returns 0, or -1 on
 * out-of-range / error. */
int se_get_constraint_name(int con_idx, char *buf, int size)
{
    if (!se_initialized || !buf || size <= 0 || con_idx < 1 || con_idx > web.highcon)
        return -1;
    strncpy(buf, GETCONSTR(con_idx)->name, (size_t)size - 1);
    buf[size - 1] = '\0';
    return 0;
}


/* ── output capture helpers ───────────────────────────────────────────── */
/*
 * "Pop" is literal: each call drains the stream and reopens an empty one, so
 * output is delivered exactly once and a long session does not accumulate an
 * unbounded buffer. The reopen is what makes the reset safe — SE writes through
 * the global outfd/erroutfd pointers, so reset_cap() repoints them at the fresh
 * stream rather than leaving the engine holding a closed FILE*.
 *
 * Anything past bufsize-1 bytes is dropped, not retained for a second call.
 */
int se_pop_output(char *buf, int bufsize)
{
    int n;
    if (!buf || bufsize <= 0)
        return -1;
    n = (int)cap_copy(cap_out_fd, &cap_out_buf, &cap_out_size,
                      buf, (size_t)(bufsize - 1));
    buf[n] = '\0';
    reset_cap(&cap_out_fd, &cap_out_buf, &cap_out_size, &outfd);
    return n;
}

int se_pop_errout(char *buf, int bufsize)
{
    int n;
    if (!buf || bufsize <= 0)
        return -1;
    n = (int)cap_copy(cap_err_fd, &cap_err_buf, &cap_err_size,
                      buf, (size_t)(bufsize - 1));
    buf[n] = '\0';
    reset_cap(&cap_err_fd, &cap_err_buf, &cap_err_size, &erroutfd);
    return n;
}

/* Borrowed pointer into the static buffer above — never NULL, never freed by
 * the caller, overwritten by the next se_init/se_load/se_run that fails. */
const char *se_last_error(void)
{
    return se_errmsg_buf;
}
