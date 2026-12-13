/* Spot On: the shot gate of an eye-surgery laser, on QNX 8.0.
 * A simulation, not a medical device.
 * Shared constants and the messages that travel between processes. */
#ifndef SPOTON_H
#define SPOTON_H

#include <stdint.h>
#include <time.h>
#include <sys/neutrino.h>

#define SPOTON_DIR      "/tmp/spoton"
#define GATE_ADDR_FILE  SPOTON_DIR "/gate.addr"   /* "pid public_chid laser_chid" */

#define FRAME_NS        2000000LL   /* one tracker frame: 2 ms, 500 frames a second */
#define TOL_UM          100         /* a shot must land within 0.1 mm of its planned spot */
#define TRACKER_UID     501         /* the only user whose eye frames the gate accepts */
#define ROGUE_UID       666         /* an ordinary user, for the refusal test */

#define TRACKER_PRIO    30
#define GATE_PRIO       40
#define LASER_PRIO      41

enum {
    MSG_FRAME      = 0x5301,   /* tracker -> gate: one eye position */
    MSG_FIRE_REQ   = 0x5302,   /* anyone -> gate: "fire now" (always refused) */
    MSG_LASER_FIRE = 0x5303    /* gate -> laser, over the gate's private channel */
};

typedef struct {
    uint16_t type;              /* MSG_FRAME */
    uint16_t valid;             /* 1 = pupil found, 0 = blink or pupil lost */
    uint32_t seq;               /* frame number */
    int64_t  t_ns;              /* capture time, CLOCK_MONOTONIC */
    int32_t  x_um, y_um;        /* pupil centre, micrometres */
} frame_msg_t;

typedef struct {
    uint16_t type;              /* MSG_FIRE_REQ */
    uint16_t pad;
    int32_t  x_um, y_um;
} fire_req_t;

typedef struct {
    uint16_t type;              /* MSG_LASER_FIRE */
    uint16_t pad;
    uint32_t shot;              /* index in the plan */
    uint32_t seq;               /* the frame used to aim */
    uint32_t pad2;
    int64_t  frame_t_ns;        /* capture time of that frame */
    int32_t  aim_x_um, aim_y_um;
} laser_fire_t;

#define VIEW_UID        502         /* the view runs as its own user and can only read */
#define SUPER_PRIO      35
#define VIEW_PRIO       10          /* lowest of ours: the view can never delay the gate */
#define LASER_TEST      1           /* laser_fire_t.pad flag: a self-test aim, never fired */

/* Why a shot is held. When several rules fail, the first in this order is the one shown. */
enum { R_NONE, R_SILENT, R_STALE, R_BLINK, R_OFFSPOT, R_MOVING, R_SETTLING, R_N };

static inline const char *reason_text(int r)
{
    switch (r) {
    case R_SILENT:   return "tracker silent";
    case R_STALE:    return "stale eye position";
    case R_BLINK:    return "blink: pupil not seen";
    case R_OFFSPOT:  return "would land off-spot";
    case R_MOVING:   return "eye moving";
    case R_SETTLING: return "eye settling";
    default:         return "none";
    }
}

/* Events kept for the view; view.html uses the same numbers. */
enum { E_GATE_START = 1, E_GATE_DOWN, E_SELFTEST, E_START, E_HOLD, E_REASON, E_RESUME, E_DONE,
       E_REFUSED_FRAME, E_REFUSED_FIRE, E_DISCONNECT, E_CRASH };

typedef struct { int32_t x, y; } pt_t;
typedef struct {
    int      fired;             /* written last: a record is whole or absent */
    uint32_t seq;
    int64_t  frame_t, fire_t;
    int32_t  aim_x, aim_y, age_us;
} shot_rec_t;
typedef struct { int64_t t_ns; int32_t x, y, valid, stale; } tl_frame_t;
typedef struct { int64_t t_ns; int32_t kind, reason, shot, arg; } tl_event_t;

/* The gate's record, in a shared memory object. Only the gate writes it. A restarted gate
 * carries on from it; the view maps it read-only to draw the run. */
#define SHM_NAME        "/spoton_state"
#define STATE_MAGIC     0x53504f54u
#define MAX_SHOTS       4096
#define MAX_FRAMES      16384
#define MAX_EVENTS      2048

typedef struct {
    uint32_t   magic, size;
    int32_t    nplan, gate_starts, gate_pid, complete;
    int64_t    t_first, t_sched0, t_alive, t_done;
    uint32_t   hold_count[R_N], hold_episodes, offspot_periods, offspot_alone;
    uint32_t   refused_frames, refused_fire_requests, kernel_disconnects, frames_accepted;
    uint32_t   laser_fired, laser_refused_sender, laser_refused_stale, laser_refused_repeat,
               laser_refused_test, laser_errors;
    uint32_t   nframes, nevents;
    pt_t       plan[MAX_SHOTS];
    shot_rec_t rec[MAX_SHOTS];
    uint8_t    held[MAX_SHOTS];
    int64_t    held_t[MAX_SHOTS];
    tl_frame_t frames[MAX_FRAMES];
    tl_event_t events[MAX_EVENTS];
} spoton_state_t;

static inline int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

#endif
