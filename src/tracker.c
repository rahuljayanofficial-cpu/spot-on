/* Spot On: the simulated eye tracker. 500 times a second it samples the simulated eye, adds
 * camera noise and sends the pupil position to the gate by message passing. It runs as its own
 * user (TRACKER_UID): the gate accepts eye frames from that user only. If the gate goes away,
 * the tracker keeps looking for it (a restarted gate writes its new address) and carries on.
 * Fault options: -x crash at a given time (only a tracker started before then crashes, so a
 * restarted one runs on); -s stall: send nothing for a while; -z freeze: keep resending one
 * old frame for a while. Simulation, not a medical device. */
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/netmgr.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>
#include "spoton.h"
#include "eye.h"

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static uint64_t rng_state;
static volatile int *volatile crash_ptr;   /* NULL: writing through it crashes the process */
static volatile sig_atomic_t stop;
static int gate_pid = -1;

static void on_term(int sig)
{
    (void)sig;
    stop = 1;
}

static double urand(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return ((rng_state >> 11) + 0.5) / 9007199254740992.0;
}

static double gauss(void)
{
    double u1 = urand(), u2 = urand();
    return sqrt(-2.0 * log(u1)) * cos(2.0 * M_PI * u2);
}

/* Connects to the gate named in GATE_ADDR_FILE; -1 if it is not there (yet). */
static int connect_gate(void)
{
    int pid, chid, lchid, ok;
    FILE *f = fopen(GATE_ADDR_FILE, "r");
    if (!f)
        return -1;
    ok = fscanf(f, "%d %d %d", &pid, &chid, &lchid) == 3;
    fclose(f);
    if (!ok)
        return -1;
    int coid = ConnectAttach(ND_LOCAL_NODE, pid, chid, _NTO_SIDE_CHANNEL, 0);
    if (coid != -1)
        gate_pid = pid;
    return coid;
}

static void window(const char *s, double *at, double *dur)
{
    if (sscanf(s, "%lf:%lf", at, dur) != 2)
        *at = -1;
}

int main(int argc, char **argv)
{
    const char *world_path = SPOTON_DIR "/world";
    double crash_ms = -1, freeze_ms = -1, freeze_dur = 0, stall_ms = -1, stall_dur = 0;
    double noise_um = 4.0;
    int uid = TRACKER_UID, opt;

    while ((opt = getopt(argc, argv, "w:x:z:s:u:n:")) != -1) {
        switch (opt) {
        case 'w': world_path = optarg; break;
        case 'x': crash_ms = atof(optarg); break;
        case 'z': window(optarg, &freeze_ms, &freeze_dur); break;
        case 's': window(optarg, &stall_ms, &stall_dur); break;
        case 'u': uid = atoi(optarg); break;
        case 'n': noise_um = atof(optarg); break;
        default:
            fprintf(stderr, "usage: spoton-tracker [-w world] [-x crash_ms] [-s stall_ms:dur_ms] "
                            "[-z freeze_ms:dur_ms] [-u uid] [-n noise_um]\n");
            return 2;
        }
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGTERM, on_term);

    world_t w;
    if (world_load(world_path, &w) != 0) {
        fprintf(stderr, "tracker: cannot read %s\n", world_path);
        return 1;
    }
    struct sched_param sp = { .sched_priority = TRACKER_PRIO };
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (uid >= 0 && setuid((uid_t)uid) == -1) {      /* become the tracker's own user */
        perror("tracker: setuid");
        return 1;
    }

    int64_t t = now_ns(), next = w.t0_ns;
    if (t > next)                                     /* restarted: join the frame grid */
        next = w.t0_ns + ((t - w.t0_ns) / FRAME_NS + 1) * FRAME_NS;
    rng_state = 0x9E3779B97F4A7C15ULL ^ (uint64_t)t;
    int armed = crash_ms >= 0 && (t - w.t0_ns) / 1e6 < crash_ms;
    printf("tracker: pid %d uid %d, 500 frames a second, noise %.1f um%s\n", getpid(),
           (int)getuid(), noise_um, armed ? "; set to crash on purpose" : "");

    frame_msg_t fr;
    memset(&fr, 0, sizeof fr);
    fr.type = MSG_FRAME;
    unsigned sent = 0, unsent = 0, skipped = 0, refused = 0, tries = 0;
    int coid = -1, in_stall = 0, in_freeze = 0;
    uint32_t seq = 0;
    while (!stop) {
        struct timespec ts = { .tv_sec = next / 1000000000LL, .tv_nsec = next % 1000000000LL };
        while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR && !stop)
            ;
        int64_t tn = now_ns();
        double ms = (tn - w.t0_ns) / 1e6;
        if (armed && ms >= crash_ms) {
            printf("tracker: crashing now, %.0f ms into the scenario (injected fault)\n", ms);
            fflush(stdout);
            *crash_ptr = 1;                           /* a real crash: SIGSEGV */
        }
        int stalled = stall_ms >= 0 && ms >= stall_ms && ms < stall_ms + stall_dur;
        int frozen = freeze_ms >= 0 && ms >= freeze_ms && ms < freeze_ms + freeze_dur && seq > 0;
        if (stalled != in_stall || frozen != in_freeze)
            printf("tracker: %.0f ms into the scenario: %s (injected fault)\n", ms,
                   stalled ? "stalling, sending nothing" :
                   frozen ? "frozen, resending one old frame" : "back to fresh frames");
        in_stall = stalled;
        in_freeze = frozen;
        if (!frozen) {
            double x, y;
            int vis;
            eye_at(&w, tn, &x, &y, &vis);
            fr.valid = (uint16_t)vis;
            fr.seq = ++seq;
            fr.t_ns = tn;
            fr.x_um = (int32_t)lround(x + noise_um * gauss());
            fr.y_um = (int32_t)lround(y + noise_um * gauss());
        }                                             /* frozen: resend the old frame as it was */
        if (coid == -1 && tries++ % 5 == 0 && (coid = connect_gate()) != -1)
            printf("tracker: sending to the gate, pid %d\n", gate_pid);
        if (stalled || coid == -1) {
            unsent++;
        } else if (MsgSend(coid, &fr, sizeof fr, NULL, 0) == -1) {
            if (errno == EPERM) {
                refused++;
            } else {
                printf("tracker: lost the gate (%s); looking for it again\n", strerror(errno));
                ConnectDetach(coid);
                coid = -1;
                unsent++;
            }
        } else {
            sent++;
        }
        next += FRAME_NS;
        int64_t after = now_ns();
        if (after >= next) {                          /* fell behind: skip to the next free slot */
            int64_t k = (after - next) / FRAME_NS + 1;
            skipped += (unsigned)k;
            next += k * FRAME_NS;
        }
    }
    printf("tracker: sent %u frames, %u not sent (stalled or no gate), skipped %u late slots, "
           "%u refused\n", sent, unsent, skipped, refused);
    return 0;
}
