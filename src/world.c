/* Spot On: writes a scenario for the simulated eye: when it starts, and any jumps or blinks.
 * usage: spoton-world <file> <lead_ms> [jump <t_ms> <dx_um> <dy_um> <dur_ms>] [blink <t_ms> <dur_ms>] ...
 * Simulation, not a medical device. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "spoton.h"
#include "eye.h"

int main(int argc, char **argv)
{
    world_t w;
    memset(&w, 0, sizeof w);
    if (argc < 3)
        goto usage;
    w.t0_ns = now_ns() + (int64_t)(atof(argv[2]) * 1e6);
    for (int i = 3; i < argc;) {
        eye_event_t e;
        memset(&e, 0, sizeof e);
        if (!strcmp(argv[i], "jump") && i + 4 < argc && w.n < 16) {
            e.kind = EV_JUMP;
            e.t_ms = atof(argv[i + 1]);
            e.dx_um = atof(argv[i + 2]);
            e.dy_um = atof(argv[i + 3]);
            e.dur_ms = atof(argv[i + 4]);
            i += 5;
        } else if (!strcmp(argv[i], "blink") && i + 2 < argc && w.n < 16) {
            e.kind = EV_BLINK;
            e.t_ms = atof(argv[i + 1]);
            e.dur_ms = atof(argv[i + 2]);
            i += 3;
        } else {
            goto usage;
        }
        w.ev[w.n++] = e;
    }
    if (world_save(argv[1], &w) != 0) {
        perror(argv[1]);
        return 1;
    }
    printf("world: scenario starts in %s ms, %d events\n", argv[2], w.n);
    return 0;
usage:
    fprintf(stderr, "usage: spoton-world <file> <lead_ms> [jump <t_ms> <dx_um> <dy_um> <dur_ms>] [blink <t_ms> <dur_ms>] ...\n");
    return 2;
}
