/* Spot On: the simulated eye. A fixating eye drifts slowly and trembles a little;
 * a jump (saccade) follows a minimum-jerk path and wobbles briefly after landing;
 * a blink hides the pupil. All of it is a pure function of the scenario clock,
 * so a restarted tracker sees the same eye, and the scorer can replay it exactly. */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "eye.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

int world_load(const char *path, world_t *w)
{
    FILE *f = fopen(path, "r");
    char line[256], kind[16];
    long long t0;
    if (!f)
        return -1;
    memset(w, 0, sizeof *w);
    while (fgets(line, sizeof line, f)) {
        eye_event_t e = {0};
        if (sscanf(line, "t0_ns %lld", &t0) == 1) {
            w->t0_ns = t0;
        } else if (sscanf(line, "%15s", kind) == 1 && w->n < 16) {
            if (!strcmp(kind, "jump") &&
                sscanf(line, "jump %lf %lf %lf %lf", &e.t_ms, &e.dx_um, &e.dy_um, &e.dur_ms) == 4) {
                e.kind = EV_JUMP;
                w->ev[w->n++] = e;
            } else if (!strcmp(kind, "blink") &&
                       sscanf(line, "blink %lf %lf", &e.t_ms, &e.dur_ms) == 2) {
                e.kind = EV_BLINK;
                w->ev[w->n++] = e;
            }
        }
    }
    fclose(f);
    return w->t0_ns ? 0 : -1;
}

int world_save(const char *path, const world_t *w)
{
    FILE *f = fopen(path, "w");
    if (!f)
        return -1;
    fprintf(f, "t0_ns %lld\n", (long long)w->t0_ns);
    for (int i = 0; i < w->n; i++) {
        const eye_event_t *e = &w->ev[i];
        if (e->kind == EV_JUMP)
            fprintf(f, "jump %.1f %.1f %.1f %.1f\n", e->t_ms, e->dx_um, e->dy_um, e->dur_ms);
        else
            fprintf(f, "blink %.1f %.1f\n", e->t_ms, e->dur_ms);
    }
    return fclose(f);
}

void eye_at(const world_t *w, int64_t t_ns, double *x_um, double *y_um, int *visible)
{
    double t = (double)(t_ns - w->t0_ns) / 1e6;      /* ms since the scenario started */
    double x = 0.02 * t;                               /* slow drift, 20 um/s */
    double y = 0.0;
    int vis = 1;

    x += 1.5 * sin(2 * M_PI * 0.080 * t);              /* tremor, about 1.5 um at 80 Hz */
    y += 1.5 * cos(2 * M_PI * 0.086 * t);

    for (int i = 0; i < w->n; i++) {
        const eye_event_t *e = &w->ev[i];
        if (e->kind == EV_JUMP && t > e->t_ms) {
            double tau = (t - e->t_ms) / e->dur_ms;
            if (tau > 1.0)
                tau = 1.0;
            double s = tau * tau * tau * (10.0 - 15.0 * tau + 6.0 * tau * tau);
            x += e->dx_um * s;
            y += e->dy_um * s;
            double te = t - (e->t_ms + e->dur_ms);    /* wobble after landing */
            if (te > 0) {
                double a = 0.05 * exp(-te / 8.0) * sin(2 * M_PI * 0.030 * te);
                x += e->dx_um * a;
                y += e->dy_um * a;
            }
        } else if (e->kind == EV_BLINK && t >= e->t_ms && t < e->t_ms + e->dur_ms) {
            vis = 0;
        }
    }
    *x_um = x;
    *y_um = y;
    *visible = vis;
}
