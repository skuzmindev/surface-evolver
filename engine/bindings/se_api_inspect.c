/*************************************************************
*  Surface Evolver C API  —  se_api_inspect.c
*
*  Topology counters and the element inspector: one vertex in
*  detail, constraint names.
*************************************************************/

#include "se_api_internal.h"
#include <string.h>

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
