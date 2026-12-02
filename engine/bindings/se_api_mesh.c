/*************************************************************
*  Surface Evolver C API  —  se_api_mesh.c
*
*  Mesh readers: scalar stats, vertices, facets, edges, colours,
*  periodic wraps, unwrapped facet corners, bounding box.
*************************************************************/

#include "se_api_internal.h"
#include <stdlib.h>
#include <string.h>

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
