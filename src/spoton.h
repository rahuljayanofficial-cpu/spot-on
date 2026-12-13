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

static inline int64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

#endif
