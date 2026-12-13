/* Spot On: the view. A small web server at the lowest priority of our processes. It serves the
 * page (view.html) and the gate's record, mapped read-only from shared memory, so a browser can
 * replay the run: the eye, the planned spots, each shot landing, and every hold with its reason.
 * It drops to its own user after opening its port, and it can only read.
 * Usage: spoton-view [-p port] [-f view.html] [-u uid]. Simulation, not a medical device. */
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include "spoton.h"

static const spoton_state_t *S;
static char  *buf;
static size_t blen, bcap;

static void put(const char *fmt, ...)
{
    va_list ap;
    for (;;) {
        va_start(ap, fmt);
        int n = vsnprintf(buf + blen, bcap - blen, fmt, ap);
        va_end(ap);
        if (n >= 0 && (size_t)n < bcap - blen) {
            blen += (size_t)n;
            return;
        }
        char *nb = realloc(buf, bcap * 2);
        if (!nb)
            return;
        buf = nb;
        bcap *= 2;
    }
}

/* A one-line text file as a JSON string. */
static void put_file_str(const char *path)
{
    char line[512] = "";
    FILE *f = fopen(path, "r");
    if (f) {
        if (!fgets(line, sizeof line, f))
            line[0] = 0;
        fclose(f);
    }
    put("\"");
    for (char *p = line; *p; p++)
        if (*p == '"' || *p == '\\')
            put("\\%c", *p);
        else if ((unsigned char)*p >= 0x20)
            put("%c", *p);
    put("\"");
}

static int map_state(void)
{
    struct stat st;
    if (S)
        return 0;
    int fd = shm_open(SHM_NAME, O_RDONLY, 0);
    if (fd == -1)
        return -1;
    if (fstat(fd, &st) == -1 || (size_t)st.st_size < sizeof *S) {
        close(fd);
        return -1;
    }
    void *p = mmap(NULL, sizeof *S, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (p == MAP_FAILED)
        return -1;
    S = p;
    return 0;
}

static double ms(int64_t t)
{
    return (t - S->t_first) / 1e6;
}

/* The record as JSON. Times are ms from the first eye frame; -1 means "not yet". */
static void timeline(void)
{
    blen = 0;
    if (map_state() != 0 || S->magic != STATE_MAGIC) {
        put("{\"ready\":false}");
        return;
    }
    int n = S->nplan;
    uint32_t nf = S->nframes, ne = S->nevents;
    __sync_synchronize();                   /* counts first, then the entries they cover */
    int alive = S->gate_pid > 0 && (kill(S->gate_pid, 0) == 0 || errno == EPERM);
    put("{\"ready\":true,\"n\":%d,\"tol_um\":%d,\"frame_ms\":%lld,\"gate_starts\":%d,"
        "\"gate_alive\":%d,\"complete\":%d,\"now\":%.2f,", n, TOL_UM, FRAME_NS / 1000000,
        S->gate_starts, alive, S->complete, S->t_first ? ms(now_ns()) : -1.0);
    put("\"plan\":[");
    for (int i = 0; i < n; i++)
        put("%s%d,%d", i ? "," : "", S->plan[i].x, S->plan[i].y);
    put("],\"fire\":[");
    for (int i = 0; i < n; i++)
        put(S->rec[i].fired ? "%s%.2f" : "%s-1", i ? "," : "", ms(S->rec[i].fire_t));
    put("],\"age_us\":[");
    for (int i = 0; i < n; i++)
        put("%s%d", i ? "," : "", S->rec[i].fired ? S->rec[i].age_us : -1);
    put("],\"held\":[");
    for (int i = 0; i < n; i++)
        put(S->held[i] ? "%s%.2f" : "%s-1", i ? "," : "", ms(S->held_t[i]));
    put("],\"frames\":[");
    for (uint32_t k = 0; k < nf; k++) {
        const tl_frame_t *f = &S->frames[k];
        put("%s%.2f,%d,%d,%d,%d", k ? "," : "", ms(f->t_ns), f->x, f->y, f->valid, f->stale);
    }
    put("],\"events\":[");
    for (uint32_t k = 0; k < ne; k++) {
        const tl_event_t *e = &S->events[k];
        put("%s[%.2f,%d,%d,%d,%d]", k ? "," : "", ms(e->t_ns), e->kind, e->reason, e->shot, e->arg);
    }
    put("],\"reasons\":[");
    for (int r = 0; r < R_N; r++)
        put("%s\"%s\"", r ? "," : "", reason_text(r));
    put("],\"score\":");
    put_file_str(SPOTON_DIR "/score.txt");
    put(",\"super\":");
    put_file_str(SPOTON_DIR "/super.txt");
    put("}");
}

static void send_all(int c, const char *status, const char *type, const char *body, size_t len)
{
    char head[256];
    int h = snprintf(head, sizeof head, "HTTP/1.0 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                     "Cache-Control: no-store\r\nConnection: close\r\n\r\n", status, type, len);
    if (write(c, head, (size_t)h) != h)
        return;
    while (len > 0) {
        ssize_t w = write(c, body, len);
        if (w <= 0)
            return;
        body += w;
        len -= (size_t)w;
    }
}

static void serve(int c, const char *page)
{
    char req[2048], path[256] = "/";
    size_t got = 0;
    while (got < sizeof req - 1) {          /* read the request head */
        ssize_t r = read(c, req + got, sizeof req - 1 - got);
        if (r <= 0)
            break;
        got += (size_t)r;
        req[got] = 0;
        if (strstr(req, "\r\n\r\n"))
            break;
    }
    req[got] = 0;
    if (sscanf(req, "GET %255s", path) != 1) {
        send_all(c, "405 Method Not Allowed", "text/plain", "GET only\n", 9);
        return;
    }
    char *q = strchr(path, '?');
    if (q)
        *q = 0;
    if (strcmp(path, "/timeline") == 0) {
        timeline();
        send_all(c, "200 OK", "application/json", buf, blen);
    } else if (strcmp(path, "/") == 0 || strcmp(path, "/index.html") == 0) {
        FILE *f = fopen(page, "r");
        blen = 0;
        if (f) {
            size_t r;
            char chunk[4096];
            while ((r = fread(chunk, 1, sizeof chunk, f)) > 0)
                put("%.*s", (int)r, chunk);
            fclose(f);
            send_all(c, "200 OK", "text/html; charset=utf-8", buf, blen);
        } else {
            send_all(c, "500 Internal Server Error", "text/plain", "page missing\n", 13);
        }
    } else {
        send_all(c, "404 Not Found", "text/plain", "not found\n", 10);
    }
}

int main(int argc, char **argv)
{
    int port = 8080, uid = VIEW_UID, opt;
    const char *page = "view.html";

    while ((opt = getopt(argc, argv, "p:f:u:")) != -1) {
        switch (opt) {
        case 'p': port = atoi(optarg); break;
        case 'f': page = optarg; break;
        case 'u': uid = atoi(optarg); break;
        default:
            fprintf(stderr, "usage: spoton-view [-p port] [-f view.html] [-u uid]\n");
            return 2;
        }
    }
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);
    bcap = 1 << 20;
    buf = malloc(bcap);
    int s = socket(AF_INET, SOCK_STREAM, 0), one = 1;
    struct sockaddr_in a;
    memset(&a, 0, sizeof a);
    a.sin_family = AF_INET;
    a.sin_port = htons((uint16_t)port);
    a.sin_addr.s_addr = htonl(INADDR_ANY);
    if (!buf || s == -1)
        return 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(s, (struct sockaddr *)&a, sizeof a) == -1 || listen(s, 8) == -1) {
        perror("view: bind");
        return 1;
    }
    if (uid >= 0 && setuid((uid_t)uid) == -1) {     /* its own user from here on */
        perror("view: setuid");
        return 1;
    }
    struct sched_param sp = { .sched_priority = VIEW_PRIO };
    pthread_setschedparam(pthread_self(), SCHED_RR, &sp);
    printf("view: pid %d uid %d, port %d, priority %d (below the tracker and the gate); "
           "reads the gate's record, never writes it\n", getpid(), (int)getuid(), port, VIEW_PRIO);
    for (;;) {
        int c = accept(s, NULL, NULL);
        if (c == -1) {
            if (errno != EINTR)
                usleep(10000);
            continue;
        }
        serve(c, page);
        close(c);
    }
}
