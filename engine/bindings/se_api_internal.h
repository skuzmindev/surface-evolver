/* What the se_api*.c files share beyond se_api.h. Not part of the C API. */
#ifndef SE_API_INTERNAL_H
#define SE_API_INTERNAL_H

#include "include.h"    /* pulls in every SE header transitively */
#include "se_api.h"

/* Set by se_init() (se_api.c). Accessors refuse work before it, except the
 * scalar stats, which read `web` unguarded and return 0. */
extern int se_initialized;

/* The row filters every reader shares, so row i is the same element in all of
 * them: a facet that is not an inverted handle and has an edge loop; an edge
 * with both ends. */
static inline int facet_row(facet_id f) { return !inverted(f) && valid_id(get_facet_fe(f)); }
static inline int edge_row(edge_id e)
{
    return valid_id(get_edge_tailv(e)) && valid_id(get_edge_headv(e));
}

/* A point as exactly 3 doubles, the stride every coordinate buffer uses:
 * z = 0 below sdim 3, the first 3 coordinates above it. */
static inline void coord3(const REAL *x, double *out)
{
    int j;
    for (j = 0; j < 3; j++) out[j] = j < web.sdim ? (double)x[j] : 0.0;
}

#endif
