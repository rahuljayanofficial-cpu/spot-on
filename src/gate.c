/* Spot On: the shot gate. The only process that can make the (simulated) laser fire.
 *
 * - Eye frames arrive by message passing on the gate's public channel. The kernel tells the
 *   gate who sent each message (ConnectClientInfo); frames from any user but the tracker's
 *   are refused, and so is every "fire now" request.
 * - The laser's trigger sits behind a private channel inside this process (_NTO_CHF_PRIVATE);
 *   the laser thread also refuses any sender whose pid, stamped by the kernel, is not the gate's.
 * - A planned shot fires only if the newest eye position is under one frame (2 ms) old, the eye
 *   is still and has stayed still for SETTLE_FRAMES frames, and the predicted landing error is
 *   within 0.1 mm. Otherwise it is held; held shots fire once the eye settles.
 * - A 2 ms timer pulse notices when the tracker goes silent (stalled or crashed): nothing fires
 *   until fresh frames return.
 * Simulation, not a medical device. */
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
#include <sys/stat.h>
#include <unistd.h>
#include "spoton.h"

#define HIST            8
#define VEL_WINDOW      5           /* frames used to estimate eye speed (8 ms span) */
#define SETTLE_FRAMES   10          /* still frames needed after any movement: 20 ms */
#define STILL_UM_PER_MS 6.0         /* "still" = under 6 mm/s */
#define NOISE_BOUND_UM  20.0        /* tracker noise allowance in the landing prediction */
#define SHOT_NS         (2 * FRAME_NS)  /* nominal laser rate: 250 shots a second */
#define PULSE_TICK      (_PULSE_CODE_MINAVAIL + 1)

enum { R_NONE, R_SILENT, R_STALE, R_BLINK, R_MOVING, R_SETTLING, R_PREDICTED, R_N };
static const char *reason_name[R_N] = {
    "none", "tracker silent", "stale frame", "blink: pupil not seen",
    "eye moving", "eye settling", "predicted off-spot"
};

typedef struct { int32_t x, y; } pt_t;
typedef struct {
    int      fired;
    uint32_t seq;
    int64_t  frame_t, fire_t;
    int32_t  aim_x, aim_y, age_us;
} shot_rec_t;

static pt_t       *plan;
static shot_rec_t *rec;
static uint8_t    *held;
static int         nplan;
static int         laser_chid, laser_coid;

/* counts kept by the laser thread */
static volatile unsigned laser_fired, laser_refused_sender, laser_refused_stale;

/* gate state, main thread only */
static frame_msg_t hist[HIST];
static unsigned    nhist, settle, episode_periods;
static int         have_frame, holding, cur_reason, done, complete, next_shot, marked_upto;
static int64_t     t_first, t_sched0, t_launch, timeout_ns;
static unsigned    hold_count[R_N], hold_episodes, shots_held, fired_after_settling,
                   refused_frames, refused_fire_requests, laser_errors, kernel_disconnects,
                   frames_accepted;

#define LOG(t, ...) do { printf("%9.1f ms  ", t_first ? ((t) - t_first) / 1e6 : 0.0); \
                         printf(__VA_ARGS__); printf("\n"); } while (0)

static void set_prio(int prio)
{
    struct sched_param sp = { .sched_priority = prio };
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
}

/* The simulated laser. In a real device this is the laser's trigger; here it records each
 * shot: when it fired, where it was aimed, and which eye frame aimed it. */
static void *laser_thread(void *arg)
{
    union { struct _pulse pulse; laser_fire_t fire; } m;
    struct _msg_info info;
    pid_t me = getpid();
    (void)arg;
    set_prio(LASER_PRIO);
    for (;;) {
        rcvid_t rcvid = MsgReceive(laser_chid, &m, sizeof m, &info);
        if (rcvid <= 0)
            continue;                                   /* pulse or error */
        if (info.pid != me || m.fire.type != MSG_LASER_FIRE || m.fire.shot >= (uint32_t)nplan) {
            laser_refused_sender++;                     /* the kernel stamped the sender's pid */
            MsgError(rcvid, EPERM);
            continue;
        }
        int64_t t = now_ns();
        int64_t age = t - m.fire.frame_t_ns;
        if (age >= FRAME_NS) {                          /* aimed with a stale frame: no shot */
            laser_refused_stale++;
            MsgError(rcvid, ETIMEDOUT);
            continue;
        }
        shot_rec_t *r = &rec[m.fire.shot];
        r->fired = 1;
        r->seq = m.fire.seq;
        r->frame_t = m.fire.frame_t_ns;
        r->fire_t = t;
        r->aim_x = m.fire.aim_x_um;
        r->aim_y = m.fire.aim_y_um;
        r->age_us = (int32_t)(age / 1000);
        laser_fired++;
        MsgReply(rcvid, EOK, NULL, 0);
    }
    return NULL;
}

static const frame_msg_t *hist_at(unsigned back)
{
    return &hist[(nhist - 1 - back) % HIST];
}

/* Eye speed in um per ms over the last VEL_WINDOW frames; -1 if too few or any was a blink. */
static double eye_speed(void)
{
    if (nhist < VEL_WINDOW)
        return -1;
    for (unsigned k = 0; k < VEL_WINDOW; k++)
        if (!hist_at(k)->valid)
            return -1;
    const frame_msg_t *a = hist_at(0), *b = hist_at(VEL_WINDOW - 1);
    double dt = (a->t_ns - b->t_ns) / 1e6;
    if (dt <= 0)
        return -1;
    return hypot(a->x_um - b->x_um, a->y_um - b->y_um) / dt;
}

/* How many shots are due by time t, on the nominal laser schedule. */
static int due_count(int64_t t)
{
    if (!t_sched0)
        return 0;
    int64_t k = (t - t_sched0) / SHOT_NS + 1;
    return k > nplan ? nplan : (int)k;
}

static void hold(int reason, int64_t t)
{
    int d = due_count(t);
    for (int i = next_shot > marked_upto ? next_shot : marked_upto; i < d; i++)
        if (!held[i]) {
            held[i] = 1;
            shots_held++;
        }
    if (d > marked_upto)
        marked_upto = d;
    hold_count[reason]++;
    if (!holding) {
        hold_episodes++;
        episode_periods = 0;
        LOG(t, "HOLD  shot %d: %s", next_shot, reason_name[reason]);
    } else if (reason != cur_reason) {
        LOG(t, "      shot %d still held: %s", next_shot, reason_name[reason]);
    }
    holding = 1;
    cur_reason = reason;
    episode_periods++;
}

static void fire(int64_t t)
{
    const frame_msg_t *f = hist_at(0);
    laser_fire_t lf;
    memset(&lf, 0, sizeof lf);
    lf.type = MSG_LASER_FIRE;
    lf.shot = (uint32_t)next_shot;
    lf.seq = f->seq;
    lf.frame_t_ns = f->t_ns;
    lf.aim_x_um = plan[next_shot].x + f->x_um;     /* the scanner follows the tracked eye */
    lf.aim_y_um = plan[next_shot].y + f->y_um;
    if (MsgSend(laser_coid, &lf, sizeof lf, NULL, 0) == -1) {
        laser_errors++;
        LOG(t, "laser refused shot %d (%s); it stays next", next_shot, strerror(errno));
        return;
    }
    if (holding) {
        LOG(t, "FIRE  resumed at shot %d after %u held periods; %d shots waiting",
            next_shot, episode_periods, due_count(t) - next_shot);
        holding = 0;
    }
    if (held[next_shot])
        fired_after_settling++;
    if (++next_shot == nplan) {
        LOG(now_ns(), "DONE  all %d planned shots fired", nplan);
        done = complete = 1;
    }
}

static void decide(int64_t t)
{
    const frame_msg_t *f = hist_at(0);
    int64_t age = t - f->t_ns;
    double v = eye_speed();
    int reason;

    if (done)
        return;
    if (age >= FRAME_NS)
        reason = R_STALE;
    else if (!f->valid)
        reason = R_BLINK;
    else if (v > STILL_UM_PER_MS)
        reason = R_MOVING;
    else if (v < 0 || settle < SETTLE_FRAMES)
        reason = R_SETTLING;
    else {
        double predicted = NOISE_BOUND_UM + v * (double)(age + FRAME_NS) / 1e6;
        reason = predicted > TOL_UM ? R_PREDICTED : R_NONE;
    }
    if (!t_sched0) {                    /* wait for a settled eye before shot 0 */
        if (reason != R_NONE)
            return;
        t_sched0 = t;
        LOG(t, "START eye settled; %d planned shots at %lld a second", nplan,
            1000000000LL / SHOT_NS);
    }
    if (next_shot >= due_count(t))      /* no shot due this frame */
        return;
    if (reason != R_NONE)
        hold(reason, t);
    else
        fire(t);
}

static void on_frame(const frame_msg_t *f, int64_t t)
{
    hist[nhist % HIST] = *f;
    nhist++;
    have_frame = 1;
    frames_accepted++;
    if (!t_first) {
        t_first = t;
        LOG(t, "first frame from the tracker");
    }
    double v = eye_speed();
    if (f->valid && v >= 0 && v <= STILL_UM_PER_MS && t - f->t_ns < FRAME_NS)
        settle++;
    else
        settle = 0;
    decide(t);
}

static void on_tick(int64_t t)
{
    if (t - t_launch > timeout_ns) {
        LOG(t, "TIMEOUT pattern not finished");
        done = 1;
        return;
    }
    if (!t_sched0 || done)
        return;
    if (have_frame && t - hist_at(0)->t_ns < 2 * FRAME_NS)
        return;                         /* frames are still arriving */
    settle = 0;                         /* an outage restarts the settling count */
    if (next_shot < due_count(t))
        hold(R_SILENT, t);
}

static int load_plan(const char *path)
{
    if (path) {
        FILE *f = fopen(path, "r");
        char line[128];
        int cap = 64, x, y;
        if (!f) {
            perror(path);
            return -1;
        }
        nplan = 0;
        plan = malloc(cap * sizeof *plan);
        while (plan && fgets(line, sizeof line, f))
            if (sscanf(line, "%d,%d", &x, &y) == 2) {
                if (nplan == cap)
                    plan = realloc(plan, (cap *= 2) * sizeof *plan);
                if (!plan)
                    break;
                plan[nplan].x = x;
                plan[nplan].y = y;
                nplan++;
            }
        fclose(f);
    } else {
        plan = malloc(nplan * sizeof *plan);
        for (int i = 0; plan && i < nplan; i++) {  /* an even spiral over a 6 mm zone */
            double r = 3000.0 * sqrt((i + 0.5) / nplan), th = i * 2.399963229728653;
            plan[i].x = (int32_t)lround(r * cos(th));
            plan[i].y = (int32_t)lround(r * sin(th));
        }
    }
    if (!plan || nplan <= 0) {
        fprintf(stderr, "gate: empty plan\n");
        return -1;
    }
    rec = calloc(nplan, sizeof *rec);
    held = calloc(nplan, 1);
    return rec && held ? 0 : -1;
}

int main(int argc, char **argv)
{
    const char *out = SPOTON_DIR "/run", *plan_file = NULL;
    double timeout_s = 30;
    int opt;

    nplan = 100;
    while ((opt = getopt(argc, argv, "n:p:o:T:")) != -1) {
        switch (opt) {
        case 'n': nplan = atoi(optarg); break;
        case 'p': plan_file = optarg; break;
        case 'o': out = optarg; break;
        case 'T': timeout_s = atof(optarg); break;
        default:
            fprintf(stderr, "usage: spoton-gate [-n shots | -p plan.csv] [-o out_prefix] [-T timeout_s]\n");
            return 2;
        }
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir(SPOTON_DIR, 0755);
    if (load_plan(plan_file) != 0)
        return 1;

    set_prio(GATE_PRIO);
    /* Public channel: fixed priority, so serving the lower-priority tracker never lowers the
     * gate; disconnect pulses, so the kernel tells the gate when a sender goes away. */
    int chid = ChannelCreate(_NTO_CHF_FIXED_PRIORITY | _NTO_CHF_DISCONNECT);
    /* Private channel: the laser's trigger, for this process only. */
    laser_chid = ChannelCreate(_NTO_CHF_PRIVATE | _NTO_CHF_FIXED_PRIORITY);
    if (chid == -1 || laser_chid == -1) {
        perror("gate: ChannelCreate");
        return 1;
    }
    pthread_t lt;
    if (pthread_create(&lt, NULL, laser_thread, NULL) != 0) {
        perror("gate: pthread_create");
        return 1;
    }
    laser_coid = ConnectAttach(ND_LOCAL_NODE, 0, laser_chid, _NTO_SIDE_CHANNEL, 0);
    int self_coid = ConnectAttach(ND_LOCAL_NODE, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (laser_coid == -1 || self_coid == -1) {
        perror("gate: ConnectAttach");
        return 1;
    }

    struct sigevent ev;
    timer_t tm;
    struct itimerspec its;
    SIGEV_PULSE_INIT(&ev, self_coid, GATE_PRIO, PULSE_TICK, 0);
    if (timer_create(CLOCK_MONOTONIC, &ev, &tm) == -1) {
        perror("gate: timer_create");
        return 1;
    }
    its.it_value.tv_sec = 0;
    its.it_value.tv_nsec = FRAME_NS;
    its.it_interval = its.it_value;
    timer_settime(tm, 0, &its, NULL);

    FILE *a = fopen(GATE_ADDR_FILE ".tmp", "w");
    if (!a) {
        perror("gate: " GATE_ADDR_FILE);
        return 1;
    }
    fprintf(a, "%d %d %d\n", getpid(), chid, laser_chid);
    fclose(a);
    rename(GATE_ADDR_FILE ".tmp", GATE_ADDR_FILE);

    t_launch = now_ns();
    timeout_ns = (int64_t)(timeout_s * 1e9);
    printf("gate: pid %d, public channel %d, private laser channel %d; %d planned shots; a shot fires "
           "only on a still eye, a frame under %lld ms old and a predicted landing within %d um. "
           "Simulation, not a medical device.\n",
           getpid(), chid, laser_chid, nplan, FRAME_NS / 1000000, TOL_UM);

    union { struct _pulse pulse; uint16_t type; frame_msg_t frame; fire_req_t req; } msg;
    struct _msg_info info;
    while (!done) {
        rcvid_t rcvid = MsgReceive(chid, &msg, sizeof msg, &info);
        int64_t t = now_ns();
        if (rcvid == -1)
            continue;
        if (rcvid == 0) {
            if (msg.pulse.code == PULSE_TICK) {
                on_tick(t);
            } else if (msg.pulse.code == _PULSE_CODE_DISCONNECT) {
                ConnectDetach(msg.pulse.scoid);
                kernel_disconnects++;
                LOG(t, "KERNEL a sender's connection closed (its process exited or crashed)");
            }
            continue;
        }
        struct _client_info ci;
        int have_ci = ConnectClientInfo(info.scoid, &ci, 0) != -1;
        int uid = have_ci ? (int)ci.cred.euid : -1;
        if (msg.type == MSG_FRAME && (size_t)info.msglen >= sizeof msg.frame && uid == TRACKER_UID) {
            MsgReply(rcvid, EOK, NULL, 0);
            on_frame(&msg.frame, t);
        } else if (msg.type == MSG_FRAME) {
            refused_frames++;
            if (refused_frames <= 3 || refused_frames % 100 == 0)
                LOG(t, "REFUSED eye frame #%u from pid %d uid %d: not the tracker (sender from the kernel)",
                    refused_frames, info.pid, uid);
            MsgError(rcvid, EPERM);
        } else if (msg.type == MSG_FIRE_REQ) {
            refused_fire_requests++;
            LOG(t, "REFUSED fire request from pid %d uid %d: only the gate decides when the laser fires",
                info.pid, uid);
            MsgError(rcvid, EPERM);
        } else {
            MsgError(rcvid, ENOSYS);
        }
    }

    printf("SUMMARY planned=%d fired=%u shots_held=%u fired_after_settling=%u hold_episodes=%u "
           "held_periods_silent=%u held_periods_stale=%u held_periods_blink=%u held_periods_moving=%u "
           "held_periods_settling=%u held_periods_predicted=%u refused_frames=%u refused_fire_requests=%u "
           "laser_refused_sender=%u laser_refused_stale=%u laser_errors=%u kernel_disconnects=%u "
           "frames_accepted=%u complete=%s\n",
           nplan, laser_fired, shots_held, fired_after_settling, hold_episodes,
           hold_count[R_SILENT], hold_count[R_STALE], hold_count[R_BLINK], hold_count[R_MOVING],
           hold_count[R_SETTLING], hold_count[R_PREDICTED], refused_frames, refused_fire_requests,
           laser_refused_sender, laser_refused_stale, laser_errors, kernel_disconnects,
           frames_accepted, complete ? "yes" : "no");

    char path[256];
    snprintf(path, sizeof path, "%s.shots.csv", out);
    FILE *c = fopen(path, "w");
    if (c) {
        fprintf(c, "shot,plan_x_um,plan_y_um,aim_x_um,aim_y_um,frame_seq,frame_t_ns,fire_t_ns,frame_age_us,held\n");
        for (int i = 0; i < nplan; i++)
            if (rec[i].fired)
                fprintf(c, "%d,%d,%d,%d,%d,%u,%lld,%lld,%d,%d\n", i, plan[i].x, plan[i].y,
                        rec[i].aim_x, rec[i].aim_y, rec[i].seq, (long long)rec[i].frame_t,
                        (long long)rec[i].fire_t, rec[i].age_us, held[i]);
        fclose(c);
    }
    return complete ? 0 : 1;
}
