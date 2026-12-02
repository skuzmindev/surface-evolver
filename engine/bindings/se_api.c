/*************************************************************
*  Surface Evolver C API  —  se_api.c
*
*  Provides a clean, FFI-friendly facade over the SE runtime for
*  any foreign caller (the app's Rust se-worker dlopen()s it).
*  This file: session lifecycle (se_init, se_load, se_run), Stop
*  (SIGINT), output capture and errors. The readers live in
*  se_api_mesh.c, se_api_bodies.c and se_api_inspect.c.
*
*  Compilation note
*  ────────────────
*  These files must be compiled together with all other SE object
*  files: the CMake target `se` builds libse.dylib / libse.so.
*
*  Output produced by SE (via outstring / erroutstring) is
*  silently redirected to in-memory streams.  Call se_pop_output()
*  and se_pop_errout() to retrieve it after each operation.
*************************************************************/

#include "se_api_internal.h"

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

int se_initialized = 0;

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
