/* Judges every answer from the car, so that a connection that goes wrong is ended at once (car_link.h). Pure C, no ESP-IDF:
   tests/host/test_car_guard.c. */
#pragma once
#include <stdbool.h>
#include <stddef.h>

typedef enum {
    CG_OK,          /* the answer that was asked for */
    CG_NODATA,      /* the car has nothing to say to this request */
    CG_QUIET,       /* the adapter never finished its answer */
    CG_BAD,         /* an answer that does not belong to the request, or not one at all */
    CG_BUS,         /* the adapter reports trouble on the car's network, or its own supply */
} cg_verdict_t;

typedef struct { int nodata, quiet, bad; } cg_t;    /* each in a row; zero it for a new connection */

/* cmd: the request ("010C"); resp: elm_transact()'s text with headers off; timed_out: no prompt came. */
cg_verdict_t cg_judge(const char *cmd, const char *resp, bool timed_out);
/* Counts it. NULL: go on. Otherwise stop now, and this is why (for the screen). */
const char  *cg_step(cg_t *g, cg_verdict_t v);
/* The VIN from the answer to 0902. True only for exactly one computer's complete, well-formed VIN. */
bool         cg_vin(const char *resp, char out[18]);
