/* Spot On: the supervisor. Starts the gate, the tracker and the view, and starts any of them
 * again if it dies. The gate keeps its record in shared memory, so a restarted gate carries on
 * at the first spot that has not fired. When the gate finishes the pattern, the supervisor stops
 * the tracker and keeps the view up for a while so the run can be replayed.
 * Usage: spoton-super [-o logdir] [-l linger_s] -g "gate command" [-t "tracker command"]
 *                     [-v "view command"]
 * Each child's output goes to <logdir>/<gate|tracker|view>.log. Simulation, not a medical device. */
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <spawn.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#include "spoton.h"

#define MAX_RESTARTS 5

extern char **environ;

typedef struct {
    const char *name;
    char       *argv[24];
    pid_t       pid;
    int         restarts;
} child_t;

static child_t kids[3] = { { .name = "gate" }, { .name = "tracker" }, { .name = "view" } };
static const char *logdir = SPOTON_DIR;
static int64_t t0;
static volatile sig_atomic_t stop;

static void on_term(int sig)
{
    (void)sig;
    stop = 1;
}

static void say(const char *fmt, ...)
{
    va_list ap;
    printf("%9.1f ms  supervisor: ", (now_ns() - t0) / 1e6);
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
}

static void split(child_t *c, char *cmd)
{
    int n = 0;
    for (char *s = strtok(cmd, " "); s && n < 23; s = strtok(NULL, " "))
        c->argv[n++] = s;
    c->argv[n] = NULL;
}

static void write_file(const char *name, const char *fmt, ...)
{
    char path[128];
    va_list ap;
    snprintf(path, sizeof path, SPOTON_DIR "/%s", name);
    FILE *f = fopen(path, "w");
    if (!f)
        return;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fclose(f);
}

static void write_counts(void)
{
    write_file("super.txt", "gate_restarts=%d tracker_restarts=%d view_restarts=%d\n",
               kids[0].restarts, kids[1].restarts, kids[2].restarts);
}

static void start(child_t *c)
{
    char path[256], pidname[32];
    posix_spawn_file_actions_t fa;
    snprintf(path, sizeof path, "%s/%s.log", logdir, c->name);
    posix_spawn_file_actions_init(&fa);
    posix_spawn_file_actions_addopen(&fa, 1, path, O_WRONLY | O_CREAT | O_APPEND, 0644);
    posix_spawn_file_actions_adddup2(&fa, 1, 2);
    int e = posix_spawn(&c->pid, c->argv[0], &fa, NULL, c->argv, environ);
    posix_spawn_file_actions_destroy(&fa);
    if (e) {
        c->pid = -1;
        say("cannot start the %s: %s", c->name, strerror(e));
        return;
    }
    snprintf(pidname, sizeof pidname, "%s.pid", c->name);
    write_file(pidname, "%d\n", c->pid);
    say("started the %s, pid %d", c->name, c->pid);
}

static void drop_pid(const child_t *c)    /* a child that has ended keeps no pid file */
{
    char path[128];
    snprintf(path, sizeof path, SPOTON_DIR "/%s.pid", c->name);
    unlink(path);
}

static void stop_all(void)
{
    for (int i = 0; i < 3; i++)
        if (kids[i].pid > 0)
            kill(kids[i].pid, SIGTERM);
}

int main(int argc, char **argv)
{
    int linger = 600, opt;
    char *cmd[3] = { NULL, NULL, NULL };

    while ((opt = getopt(argc, argv, "o:l:g:t:v:")) != -1) {
        switch (opt) {
        case 'o': logdir = optarg; break;
        case 'l': linger = atoi(optarg); break;
        case 'g': cmd[0] = optarg; break;
        case 't': cmd[1] = optarg; break;
        case 'v': cmd[2] = optarg; break;
        default:
            fprintf(stderr, "usage: spoton-super [-o logdir] [-l linger_s] -g \"gate command\" "
                            "[-t \"tracker command\"] [-v \"view command\"]\n");
            return 2;
        }
    }
    if (!cmd[0]) {
        fprintf(stderr, "spoton-super: the gate command (-g) is needed\n");
        return 2;
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    t0 = now_ns();
    signal(SIGHUP, SIG_IGN);                /* outlive the shell that started us; children too */
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_term;                /* no SA_RESTART: waitpid() returns on SIGTERM */
    sigaction(SIGTERM, &sa, NULL);
    struct sched_param sp = { .sched_priority = SUPER_PRIO };
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    for (int i = 0; i < 3; i++)
        if (cmd[i])
            split(&kids[i], cmd[i]);
    write_file("super.pid", "%d\n", getpid());
    write_counts();
    say("pid %d, priority %d; restarts any child that dies, at most %d times each",
        getpid(), SUPER_PRIO, MAX_RESTARTS);

    start(&kids[0]);
    usleep(300000);                         /* let the gate publish its address */
    for (int i = 1; i < 3; i++)
        if (kids[i].argv[0])
            start(&kids[i]);

    int finished = 0;
    while (!stop && !finished) {
        int st;
        pid_t p = waitpid(-1, &st, 0);
        if (p == -1) {
            if (errno == EINTR)
                continue;
            break;                          /* no children left */
        }
        child_t *c = NULL;
        for (int i = 0; i < 3; i++)
            if (kids[i].pid == p)
                c = &kids[i];
        if (!c)
            continue;
        c->pid = -1;
        drop_pid(c);
        char how[64];
        if (WIFEXITED(st))
            snprintf(how, sizeof how, "exited with status %d", WEXITSTATUS(st));
        else if (WIFSIGNALED(st))
            snprintf(how, sizeof how, "was ended by signal %d (%s)", WTERMSIG(st),
                     WTERMSIG(st) == SIGSEGV ? "SIGSEGV" : WTERMSIG(st) == SIGKILL ? "SIGKILL" : "other");
        else
            snprintf(how, sizeof how, "stopped");
        if (c == &kids[0] && WIFEXITED(st) && WEXITSTATUS(st) == 0) {
            say("the gate %s: the pattern is complete", how);
            write_file("done", "1\n");
            finished = 1;
            break;
        }
        if (c->restarts >= MAX_RESTARTS) {
            say("the %s %s; no restarts left, stopping everything", c->name, how);
            stop_all();
            return 1;
        }
        c->restarts++;
        write_counts();
        say("the %s %s; starting it again in 200 ms (restart %d)", c->name, how, c->restarts);
        usleep(200000);
        start(c);
    }
    if (kids[1].pid > 0) {                  /* the pattern is done: stop the tracker */
        int st;
        kill(kids[1].pid, SIGTERM);
        waitpid(kids[1].pid, &st, 0);
        say("stopped the tracker");
        drop_pid(&kids[1]);
        kids[1].pid = -1;
    }
    if (finished && kids[2].pid > 0) {
        say("keeping the view up for %d s so the run can be replayed", linger);
        for (int s = 0; s < linger && !stop; s++)
            sleep(1);
    }
    stop_all();
    say("stopped");
    return finished ? 0 : 1;
}
