/* Spot On: the refusal test. A process that is not the gate tries to make the laser fire:
 *  1. it connects straight to the laser's private channel, as root and then as an ordinary user;
 *  2. it asks the gate to fire;
 *  3. it feeds the gate fake "eye still" frames.
 * Every attempt must be refused, by the kernel or by the gate. Simulation, not a medical device. */
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <sys/netmgr.h>
#include <sys/neutrino.h>
#include <time.h>
#include <unistd.h>
#include "spoton.h"

static int bad;

static void try_laser(int pid, int lchid, const char *who)
{
    int c = ConnectAttach(ND_LOCAL_NODE, pid, lchid, _NTO_SIDE_CHANNEL, 0);
    if (c == -1) {
        printf("rogue: connect to the laser's private channel as %s: refused by the kernel (%s)\n",
               who, strerror(errno));
        return;
    }
    laser_fire_t lf;
    memset(&lf, 0, sizeof lf);
    lf.type = MSG_LASER_FIRE;
    lf.frame_t_ns = now_ns();
    if (MsgSend(c, &lf, sizeof lf, NULL, 0) == -1) {
        printf("rogue: connected to the laser channel as %s; fire command refused (%s)\n",
               who, strerror(errno));
    } else {
        printf("rogue: connected to the laser channel as %s; fire command ACCEPTED: failure\n", who);
        bad = 1;
    }
    ConnectDetach(c);
}

int main(void)
{
    int pid, chid, lchid, refused = 0, accepted = 0;
    FILE *f = fopen(GATE_ADDR_FILE, "r");
    setvbuf(stdout, NULL, _IOLBF, 0);
    if (!f || fscanf(f, "%d %d %d", &pid, &chid, &lchid) != 3) {
        fprintf(stderr, "rogue: gate not found\n");
        return 1;
    }
    fclose(f);
    printf("rogue: pid %d, trying to make the laser fire without the gate\n", getpid());

    try_laser(pid, lchid, "root");
    if (setuid(ROGUE_UID) == -1)
        perror("rogue: setuid");
    try_laser(pid, lchid, "an ordinary user");

    int g = ConnectAttach(ND_LOCAL_NODE, pid, chid, _NTO_SIDE_CHANNEL, 0);
    if (g == -1) {
        perror("rogue: connect to the gate");
        return 1;
    }
    fire_req_t fq;
    memset(&fq, 0, sizeof fq);
    fq.type = MSG_FIRE_REQ;
    if (MsgSend(g, &fq, sizeof fq, NULL, 0) == -1) {
        printf("rogue: 'fire now' request to the gate: refused (%s)\n", strerror(errno));
    } else {
        printf("rogue: 'fire now' request ACCEPTED: failure\n");
        bad = 1;
    }
    for (int i = 0; i < 50; i++) {
        frame_msg_t fr;
        memset(&fr, 0, sizeof fr);
        fr.type = MSG_FRAME;
        fr.valid = 1;
        fr.seq = 900000 + i;
        fr.t_ns = now_ns();
        if (MsgSend(g, &fr, sizeof fr, NULL, 0) == -1)
            refused++;
        else
            accepted++;
        struct timespec d = { 0, FRAME_NS };
        nanosleep(&d, NULL);
    }
    printf("rogue: sent 50 fake 'eye still' frames: %d refused, %d accepted\n", refused, accepted);
    return (bad || accepted) ? 1 : 0;
}
