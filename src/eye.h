/* Spot On: the simulated eye (the "world"). Only the tracker and the scorer use it;
 * the gate never sees the true eye, only the tracker's frames. */
#ifndef SPOTON_EYE_H
#define SPOTON_EYE_H

#include <stdint.h>

enum { EV_JUMP = 1, EV_BLINK = 2 };

typedef struct {
    int    kind;            /* EV_JUMP or EV_BLINK */
    double t_ms;            /* start, ms after the scenario starts */
    double dur_ms;          /* duration */
    double dx_um, dy_um;    /* jump size (EV_JUMP only) */
} eye_event_t;

typedef struct {
    int64_t     t0_ns;      /* scenario start, CLOCK_MONOTONIC */
    int         n;
    eye_event_t ev[16];
} world_t;

int  world_load(const char *path, world_t *w);
int  world_save(const char *path, const world_t *w);

/* True pupil position at time t (CLOCK_MONOTONIC ns), and whether it is visible. */
void eye_at(const world_t *w, int64_t t_ns, double *x_um, double *y_um, int *visible);

#endif
