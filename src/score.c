/* Spot On: scores one run. For every shot the gate let through, it replays the simulated eye at
 * the moment of firing and computes where the shot landed relative to its planned spot.
 * usage: spoton-score <world> <shots.csv> <planned>
 * Simulation, not a medical device. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include "spoton.h"
#include "eye.h"

int main(int argc, char **argv)
{
    world_t w;
    char line[256];
    if (argc < 4 || world_load(argv[1], &w) != 0) {
        fprintf(stderr, "usage: spoton-score <world> <shots.csv> <planned>\n");
        return 2;
    }
    FILE *f = fopen(argv[2], "r");
    if (!f) {
        perror(argv[2]);
        return 1;
    }
    int planned = atoi(argv[3]), fired = 0, on = 0, off = 0, stale = 0, closed = 0, held = 0;
    double worst = 0, sum = 0;
    while (fgets(line, sizeof line, f)) {
        int shot, px, py, ax, ay, age, h;
        unsigned seq;
        long long frame_t, fire_t;
        if (sscanf(line, "%d,%d,%d,%d,%d,%u,%lld,%lld,%d,%d", &shot, &px, &py, &ax, &ay, &seq,
                   &frame_t, &fire_t, &age, &h) != 10)
            continue;                                   /* header */
        double ex, ey;
        int vis;
        eye_at(&w, fire_t, &ex, &ey, &vis);
        double err = hypot((ax - ex) - px, (ay - ey) - py);   /* landing spot vs plan, on the eye */
        fired++;
        held += h;
        sum += err;
        if (err > worst)
            worst = err;
        if (!vis)
            closed++;
        if (age >= FRAME_NS / 1000)
            stale++;
        if (err <= TOL_UM && vis)
            on++;
        else
            off++;
    }
    fclose(f);
    printf("SCORE planned=%d fired=%d on_target=%d off_target=%d fired_while_stale=%d "
           "fired_eye_closed=%d held_then_fired=%d mean_error_um=%.1f max_error_um=%.1f\n",
           planned, fired, on, off, stale, closed, held, fired ? sum / fired : 0.0, worst);
    return (off == 0 && stale == 0 && fired == planned) ? 0 : 1;
}
