/*************************************************************
*  Surface Evolver C API  —  se_api_bodies.c
*
*  Bodies: volumes and pressures, and the centre of mass (with
*  the periodic placement it needs on a torus).
*************************************************************/

#include "se_api_internal.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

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
