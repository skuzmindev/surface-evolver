/* What the se_api*.c files share beyond se_api.h. Not part of the C API. */
#ifndef SE_API_INTERNAL_H
#define SE_API_INTERNAL_H

#include "include.h"    /* pulls in every SE header transitively */
#include "se_api.h"

/* Set by se_init() (se_api.c). Accessors refuse work before it, except the
 * scalar stats, which read `web` unguarded and return 0. */
extern int se_initialized;

#endif
