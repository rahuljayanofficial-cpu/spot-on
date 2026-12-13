/* Spot On: the shot gate. The only process that can make the (simulated) laser fire.
 *
 * - Eye frames arrive by message passing on the gate's public channel. The kernel tells the
 *   gate who sent each message (ConnectClientInfo); frames from any user but the tracker's
 *   are refused, and so is every "fire now" request.
 * - The laser's trigger sits behind a private channel inside this process (_NTO_CHF_PRIVATE).
 *   The laser thread also refuses any sender whose pid, stamped by the kernel, is not the
 *   gate's, any aim made from a frame 2 ms old or older, and any spot that has already fired.
 * - A planned shot fires only if the newest eye position is under one frame (2 ms) old, the
 *   predicted landing error is within 0.1 mm, and the eye is still and has stayed still for
 *   SETTLE_FRAMES frames. Otherwise it is held; held shots fire once the eye settles.
 * - A 2 ms timer pulse notices when the tracker goes silent (stalled or crashed): nothing fires
 *   until fresh frames return.
 * - Everything the gate knows is kept in a shared memory object (spoton_state_t). If the gate
 *   dies, spoton-super starts it again and it carries on at the first spot that has not fired.
 *   The view reads the same record to draw the run.
 * Simulation, not a medical device. */
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/netmgr.h>
#include <sys/neutrino.h>
#include <sys/stat.h>
#include <unistd.h>
#include "spoton.h"

#define HIST            8
#define VEL_WINDOW      5           /* frames used to judge stillness (8 ms span) */
#define SETTLE_FRAMES   10          /* still frames needed after any movement: 20 ms */
#define STILL_UM_PER_MS 6.0         /* "still" = under 6 mm/s */
#define NOISE_BOUND_UM  20.0        /* tracker noise allowance in the landing prediction */
#define SHOT_NS         (2 * FRAME_NS)  /* nominal laser rate: 250 shots a second */
#define PULSE_TICK      (_PULSE_CODE_MINAVAIL + 1)

static spoton_state_t *S;           /* the gate's record, in shared memory */
static int  nplan, laser_chid, laser_coid, crash_after = -1;
static volatile int *volatile crash_ptr;   /* NULL: writing through it crashes the process */

/* gate state, main thread only; a restarted gate begins these afresh */
static frame_msg_t hist[HIST];
static unsigned    nhist, settle, episode_periods;
static int         have_frame, holding, cur_reason, done, next_shot, marked_upto;
static int         tracker_scoid = -1;
static int64_t     t_launch, timeout_ns, t_arrival;
static double      pred_um;         /* predicted landing error of the shot being decided */

#define LOG(t, ...) do { printf("%9.1f ms  ", S->t_first ? ((t) - S->t_first) / 1e6 : 0.0); \
                         printf(__VA_ARGS__); printf("\n"); } while (0)

static void set_prio(int prio)
{
    struct sched_param sp = { .sched_priority = prio };
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
}

/* One event into the record, for the view. */
static void event(int64_t t, int kind, int reason, int shot, int arg)
{
    uint32_t n = S->nevents;
    if (n >= MAX_EVENTS)
        return;
    S->events[n] = (tl_event_t){ .t_ns = t, .kind = kind, .reason = reason, .shot = shot, .arg = arg };
    __sync_synchronize();
    S->nevents = n + 1;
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
            S->laser_refused_sender++;                  /* the kernel stamped the sender's pid */
            MsgError(rcvid, EPERM);
            continue;
        }
        shot_rec_t *r = &S->rec[m.fire.shot];
        if (r->fired) {                                 /* each planned spot fires once, ever */
            S->laser_refused_repeat++;
            MsgError(rcvid, EALREADY);
            continue;
        }
        int64_t t = now_ns();
        int64_t age = t - m.fire.frame_t_ns;
        if (age >= FRAME_NS) {                          /* aimed with a stale frame: no shot */
            S->laser_refused_stale++;
            MsgError(rcvid, ETIMEDOUT);
            continue;
        }
        if (m.fire.pad & LASER_TEST) {                  /* a self-test aim never fires */
            S->laser_refused_test++;
            MsgError(rcvid, ECANCELED);
            continue;
        }
        r->seq = m.fire.seq;
        r->frame_t = m.fire.frame_t_ns;
        r->fire_t = t;
        r->aim_x = m.fire.aim_x_um;
        r->aim_y = m.fire.aim_y_um;
        r->age_us = (int32_t)(age / 1000);
        __sync_synchronize();
        r->fired = 1;
        S->laser_fired++;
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

/* Eye speed in um per ms from the newest frame and the latest one at least 1 ms older: what
 * the landing prediction uses. Two frames closer together than that (a late frame followed by
 * an on-time one) would turn camera noise into a false speed. -1 if unknown or a blink. */
static double speed2(void)
{
    if (nhist < 2 || !hist_at(0)->valid)
        return -1;
    const frame_msg_t *a = hist_at(0);
    for (unsigned k = 1; k < nhist && k < HIST; k++) {
        const frame_msg_t *b = hist_at(k);
        if (!b->valid)
            return -1;
        double dt = (a->t_ns - b->t_ns) / 1e6;
        if (dt >= FRAME_NS / 2e6)
            return hypot(a->x_um - b->x_um, a->y_um - b->y_um) / dt;
    }
    return -1;
}

/* How many shots are due by time t, on the nominal laser schedule. */
static int due_count(int64_t t)
{
    if (!S->t_sched0)
        return 0;
    int64_t k = (t - S->t_sched0) / SHOT_NS + 1;
    return k > nplan ? nplan : (int)k;
}

static void hold(int reason, int64_t t)
{
    int d = due_count(t);
    for (int i = next_shot > marked_upto ? next_shot : marked_upto; i < d; i++)
        if (!S->held[i]) {
            S->held_t[i] = t;
            S->held[i] = 1;
        }
    if (d > marked_upto)
        marked_upto = d;
    S->hold_count[reason]++;
    char why[80];
    if (reason == R_OFFSPOT)
        snprintf(why, sizeof why, "%s (%.0f um predicted)", reason_text(reason), pred_um);
    else
        snprintf(why, sizeof why, "%s", reason_text(reason));
    if (!holding) {
        S->hold_episodes++;
        episode_periods = 0;
        LOG(t, "HOLD  shot %d: %s", next_shot, why);
        event(t, E_HOLD, reason, next_shot, d - next_shot);
    } else if (reason != cur_reason) {
        LOG(t, "      shot %d still held: %s", next_shot, why);
        event(t, E_REASON, reason, next_shot, d - next_shot);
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
    lf.aim_x_um = S->plan[next_shot].x + f->x_um;   /* the scanner follows the tracked eye */
    lf.aim_y_um = S->plan[next_shot].y + f->y_um;
    if (MsgSend(laser_coid, &lf, sizeof lf, NULL, 0) == -1) {
        S->laser_errors++;
        LOG(t, "laser refused shot %d (%s); it stays next", next_shot, strerror(errno));
        return;
    }
    if (next_shot == crash_after && S->gate_starts == 1) {
        /* Injected fault: die at the worst moment, after the laser fired this shot and before
         * the gate moved on. The restarted gate must not fire it again. */
        LOG(t, "CRASH on purpose right after shot %d fired (injected fault)", next_shot);
        event(t, E_CRASH, 0, next_shot, 0);
        fflush(stdout);
        *crash_ptr = 1;
    }
    if (holding) {
        LOG(t, "FIRE  resumed at shot %d after %u held periods; %d shots waiting",
            next_shot, episode_periods, due_count(t) - next_shot);
        event(t, E_RESUME, 0, next_shot, due_count(t) - next_shot);
        holding = 0;
    }
    if (++next_shot == nplan) {
        int64_t te = now_ns();
        LOG(te, "DONE  all %d planned shots fired", nplan);
        event(te, E_DONE, 0, nplan, 0);
        S->t_done = te;
        S->complete = 1;
        done = 1;
    }
}

static void decide(int64_t t)
{
    const frame_msg_t *f = hist_at(0);
    int64_t age = t - f->t_ns;
    double v = eye_speed(), v2 = speed2();
    int reason, offspot;

    if (done)
        return;
    /* Where would this shot land? The scanner aims at the newest position; by the time the
     * shot lands, the eye has moved for the frame's age plus up to one more frame. */
    pred_um = v2 < 0 ? 0 : NOISE_BOUND_UM + v2 * (double)(age + FRAME_NS) / 1e6;
    offspot = pred_um > TOL_UM;
    if (age >= FRAME_NS)
        reason = R_STALE;
    else if (!f->valid)
        reason = R_BLINK;
    else if (offspot)
        reason = R_OFFSPOT;
    else if (v > STILL_UM_PER_MS)
        reason = R_MOVING;
    else if (v < 0 || settle < SETTLE_FRAMES)
        reason = R_SETTLING;
    else
        reason = R_NONE;
    if (!S->t_sched0) {                 /* wait for a settled eye before shot 0 */
        if (reason != R_NONE)
            return;
        S->t_sched0 = t;
        LOG(t, "START eye settled; %d planned shots at %lld a second", nplan,
            1000000000LL / SHOT_NS);
        event(t, E_START, 0, 0, 0);
    }
    if (next_shot >= due_count(t))      /* no shot due this frame */
        return;
    if (offspot) {
        S->offspot_periods++;
        if (age < FRAME_NS && f->valid && v >= 0 && v <= STILL_UM_PER_MS && settle >= SETTLE_FRAMES)
            S->offspot_alone++;         /* every other rule would have let it fire */
    }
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
    t_arrival = t;
    S->t_alive = t;
    S->frames_accepted++;
    if (!S->t_first) {
        S->t_first = t;
        LOG(t, "first frame from the tracker");
    }
    uint32_t n = S->nframes;
    if (n < MAX_FRAMES) {
        S->frames[n] = (tl_frame_t){ .t_ns = t, .x = f->x_um, .y = f->y_um, .valid = f->valid,
                                     .stale = t - f->t_ns >= FRAME_NS };
        __sync_synchronize();
        S->nframes = n + 1;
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
    S->t_alive = t;
    if (t - t_launch > timeout_ns) {
        LOG(t, "TIMEOUT pattern not finished");
        done = 1;
        return;
    }
    if (!S->t_sched0 || done)
        return;
    if (have_frame && t - t_arrival < 2 * FRAME_NS)
        return;                         /* frames are still arriving (a resent old frame counts
                                           as arriving; decide() holds it as stale) */
    settle = 0;                         /* an outage restarts the settling count */
    if (next_shot < due_count(t))
        hold(R_SILENT, t);
}

static pt_t *load_plan(const char *path)
{
    pt_t *plan;
    if (path) {
        FILE *f = fopen(path, "r");
        char line[128];
        int cap = 64, x, y;
        if (!f) {
            perror(path);
            return NULL;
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
        plan = nplan > 0 ? malloc(nplan * sizeof *plan) : NULL;
        for (int i = 0; plan && i < nplan; i++) {  /* an even spiral over a 6 mm zone */
            double r = 3000.0 * sqrt((i + 0.5) / nplan), th = i * 2.399963229728653;
            plan[i].x = (int32_t)lround(r * cos(th));
            plan[i].y = (int32_t)lround(r * sin(th));
        }
    }
    if (!plan || nplan <= 0 || nplan > MAX_SHOTS) {
        fprintf(stderr, "gate: the plan must have 1 to %d shots\n", MAX_SHOTS);
        free(plan);
        return NULL;
    }
    return plan;
}

/* Opens the record. Returns 1 if it holds an unfinished run of this same plan and resuming is
 * allowed (a restart), 0 if it was started afresh, -1 on error. */
static int open_state(const pt_t *plan, int resume_ok)
{
    int fd = shm_open(SHM_NAME, O_RDWR | O_CREAT, 0644);
    if (fd == -1) {
        perror("gate: shm_open " SHM_NAME);
        return -1;
    }
    if (ftruncate(fd, sizeof *S) == -1) {
        perror("gate: ftruncate");
        close(fd);
        return -1;
    }
    S = mmap(NULL, sizeof *S, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    close(fd);
    if (S == MAP_FAILED) {
        perror("gate: mmap");
        return -1;
    }
    if (resume_ok && S->magic == STATE_MAGIC && S->size == sizeof *S && S->nplan == nplan &&
        !S->complete && memcmp(S->plan, plan, nplan * sizeof *plan) == 0)
        return 1;
    memset(S, 0, sizeof *S);
    S->size = sizeof *S;
    S->nplan = nplan;
    memcpy(S->plan, plan, nplan * sizeof *plan);
    __sync_synchronize();
    S->magic = STATE_MAGIC;
    return 0;
}

/* The laser's own refusals, exercised at every start. Each aim is flagged as a test, so even a
 * faulty laser could not fire it. Returns 0 if the laser refused it for the expected reason. */
static int selftest(int shot, int want, const char *what)
{
    laser_fire_t lf;
    memset(&lf, 0, sizeof lf);
    lf.type = MSG_LASER_FIRE;
    lf.pad = LASER_TEST;
    lf.shot = (uint32_t)shot;
    lf.frame_t_ns = now_ns() - 3 * FRAME_NS;            /* aimed with a frame 6 ms old */
    lf.aim_x_um = S->plan[shot].x;
    lf.aim_y_um = S->plan[shot].y;
    int e = MsgSend(laser_coid, &lf, sizeof lf, NULL, 0) == -1 ? errno : 0;
    int64_t t = now_ns();
    LOG(t, "SELFTEST %s shot %d: the laser %s (%s)", what, shot,
        e == want ? "refused" : "FAILED TO REFUSE", e ? strerror(e) : "no error");
    event(t, E_SELFTEST, want == EALREADY ? 2 : 1, shot, e == want);
    return e == want ? 0 : -1;
}

int main(int argc, char **argv)
{
    const char *out = SPOTON_DIR "/run", *plan_file = NULL;
    double timeout_s = 30;
    int opt, resume_ok = 0;

    nplan = 100;
    while ((opt = getopt(argc, argv, "n:p:o:T:k:r")) != -1) {
        switch (opt) {
        case 'n': nplan = atoi(optarg); break;
        case 'p': plan_file = optarg; break;
        case 'o': out = optarg; break;
        case 'T': timeout_s = atof(optarg); break;
        case 'k': crash_after = atoi(optarg); break;
        case 'r': resume_ok = 1; break;
        default:
            fprintf(stderr, "usage: spoton-gate [-n shots | -p plan.csv] [-o out_prefix] [-T timeout_s] [-r] [-k shot]\n"
                            "  -r  carry on from an unfinished run of the same plan (used for restarts)\n"
                            "  -k  injected fault: crash once, right after this shot fires\n");
            return 2;
        }
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    mkdir(SPOTON_DIR, 0755);
    pt_t *want = load_plan(plan_file);
    if (!want)
        return 1;
    int resumed = open_state(want, resume_ok);
    free(want);
    if (resumed < 0)
        return 1;
    S->gate_starts++;
    S->gate_pid = getpid();
    while (next_shot < nplan && S->rec[next_shot].fired)  /* the first spot not yet fired */
        next_shot++;
    marked_upto = next_shot;
    int64_t t0 = now_ns();
    if (resumed) {
        event(S->t_alive, E_GATE_DOWN, 0, next_shot, S->gate_starts - 1);
        LOG(t0, "RESTART gate start #%d: %d of %d shots had fired; resuming at shot %d",
            S->gate_starts, next_shot, nplan, next_shot);
    }
    event(t0, E_GATE_START, 0, next_shot, S->gate_starts);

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
    if (next_shot < nplan && selftest(next_shot, ETIMEDOUT, "a 6 ms old aim at") != 0)
        return 3;
    if (next_shot > 0 && selftest(next_shot - 1, EALREADY, "a second firing of") != 0)
        return 3;
    if (next_shot == nplan) {           /* died after the last shot: nothing left to fire */
        S->complete = 1;
        done = 1;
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
    printf("gate: pid %d (start #%d), public channel %d, private laser channel %d; %d planned shots; "
           "a shot fires only on a still eye, a frame under %lld ms old and a predicted landing "
           "within %d um. Simulation, not a medical device.\n",
           getpid(), S->gate_starts, chid, laser_chid, nplan, FRAME_NS / 1000000, TOL_UM);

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
                int was_tracker = msg.pulse.scoid == tracker_scoid;
                ConnectDetach(msg.pulse.scoid);
                S->kernel_disconnects++;
                LOG(t, "KERNEL %s connection closed (its process exited or crashed)",
                    was_tracker ? "the tracker's" : "a sender's");
                event(t, E_DISCONNECT, 0, next_shot, was_tracker);
                if (was_tracker)
                    tracker_scoid = -1;
            }
            continue;
        }
        struct _client_info ci;
        int have_ci = ConnectClientInfo(info.scoid, &ci, 0) != -1;
        int uid = have_ci ? (int)ci.cred.euid : -1;
        if (msg.type == MSG_FRAME && (size_t)info.msglen >= sizeof msg.frame && uid == TRACKER_UID) {
            MsgReply(rcvid, EOK, NULL, 0);
            tracker_scoid = info.scoid;
            on_frame(&msg.frame, t);
        } else if (msg.type == MSG_FRAME) {
            S->refused_frames++;
            if (S->refused_frames <= 3 || S->refused_frames % 100 == 0)
                LOG(t, "REFUSED eye frame #%u from pid %d uid %d: not the tracker (sender from the kernel)",
                    S->refused_frames, info.pid, uid);
            event(t, E_REFUSED_FRAME, 0, next_shot, info.pid);
            MsgError(rcvid, EPERM);
        } else if (msg.type == MSG_FIRE_REQ) {
            S->refused_fire_requests++;
            LOG(t, "REFUSED fire request from pid %d uid %d: only the gate decides when the laser fires",
                info.pid, uid);
            event(t, E_REFUSED_FIRE, 0, next_shot, info.pid);
            MsgError(rcvid, EPERM);
        } else {
            MsgError(rcvid, ENOSYS);
        }
    }

    unsigned fired = 0, nheld = 0, after = 0, stale = 0;
    for (int i = 0; i < nplan; i++) {   /* from the shot records, so restarts add up */
        fired += S->rec[i].fired != 0;
        nheld += S->held[i];
        after += S->held[i] && S->rec[i].fired;
        stale += S->rec[i].fired && S->rec[i].age_us >= FRAME_NS / 1000;
    }
    printf("SUMMARY planned=%d fired=%u fired_while_stale=%u shots_held=%u fired_after_settling=%u "
           "hold_episodes=%u held_periods_silent=%u held_periods_stale=%u held_periods_blink=%u "
           "held_periods_offspot=%u held_periods_moving=%u held_periods_settling=%u "
           "offspot_periods=%u offspot_alone=%u refused_frames=%u refused_fire_requests=%u "
           "laser_refused_sender=%u laser_refused_stale=%u laser_refused_repeat=%u "
           "laser_refused_test=%u laser_errors=%u kernel_disconnects=%u frames_accepted=%u "
           "gate_starts=%d complete=%s\n",
           nplan, fired, stale, nheld, after, S->hold_episodes,
           S->hold_count[R_SILENT], S->hold_count[R_STALE], S->hold_count[R_BLINK],
           S->hold_count[R_OFFSPOT], S->hold_count[R_MOVING], S->hold_count[R_SETTLING],
           S->offspot_periods, S->offspot_alone, S->refused_frames, S->refused_fire_requests,
           S->laser_refused_sender, S->laser_refused_stale, S->laser_refused_repeat,
           S->laser_refused_test, S->laser_errors, S->kernel_disconnects, S->frames_accepted,
           S->gate_starts, S->complete ? "yes" : "no");

    char path[256];
    snprintf(path, sizeof path, "%s.shots.csv", out);
    FILE *c = fopen(path, "w");
    if (c) {
        fprintf(c, "shot,plan_x_um,plan_y_um,aim_x_um,aim_y_um,frame_seq,frame_t_ns,fire_t_ns,frame_age_us,held\n");
        for (int i = 0; i < nplan; i++) {
            const shot_rec_t *r = &S->rec[i];
            if (r->fired)
                fprintf(c, "%d,%d,%d,%d,%d,%u,%lld,%lld,%d,%d\n", i, S->plan[i].x, S->plan[i].y,
                        r->aim_x, r->aim_y, r->seq, (long long)r->frame_t, (long long)r->fire_t,
                        r->age_us, S->held[i]);
        }
        fclose(c);
    }
    return S->complete ? 0 : 1;
}
