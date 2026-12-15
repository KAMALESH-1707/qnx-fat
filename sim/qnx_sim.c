/* qnx_sim.c - QNX-FAT Linux emulation harness. NOT QNX.
 *
 * Maps the handful of QNX Neutrino services the target programs use onto
 * Linux so the whole system can be built and run end-to-end in CI or on a
 * laptop without a QNX target:
 *   resource manager + devctl()  -> Unix stream sockets (one per path)
 *   client death -> close_ocb()  -> socket EOF
 *   channels + pulses            -> pipes
 *   timer_create(SIGEV_PULSE)    -> timerfd + helper thread
 *   ClockCycles()                -> CLOCK_MONOTONIC ns
 *   TraceEvent()                 -> unsupported (flight recorder reports "unavailable")
 * Real-time behaviour (priorities, starvation) is NOT emulated faithfully.
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <stdarg.h>
#include <unistd.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/stat.h>
#include <sys/timerfd.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <sys/trace.h>
#include <sys/dispatch.h>
#include <devctl.h>
#undef open                     /* we need the real one here */
#undef timer_create
#undef timer_settime
#undef timer_getoverrun

/* ---- system page / clock -------------------------------------------------- */
struct fat_sim_qtime fat_sim_qtime = { 1000000000ULL };
static struct fat_sim_syspage sp_;
struct fat_sim_syspage *_syspage_ptr = &sp_;
__attribute__((constructor)) static void sim_init(void)
{
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    sp_.num_cpu = n > 0 ? (int)n : 1;
}

uint64_t ClockCycles(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
}

int ClockTime(int id, const uint64_t *nw, uint64_t *old)
{
    (void)id; (void)nw;
    if (old) *old = ClockCycles();
    return 0;
}

int TraceEvent(int cmd, ...) { (void)cmd; errno = ENOSYS; return -1; }

/* ---- path -> socket ----------------------------------------------------- */
static void sock_path(const char *path, char *out, size_t n)
{
    const char *dir = getenv("FAT_SIM_DIR");
    char tmp[64];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp; *p; p++) if (*p == '/') *p = '_';
    snprintf(out, n, "%s/%s.sock", dir && *dir ? dir : "/tmp/fatsim", tmp);
}

int fat_sim_open(const char *path, int flags, ...)
{
    if (strncmp(path, "/dev/fat/", 9) != 0) {
        mode_t m = 0;
        if (flags & O_CREAT) { va_list ap; va_start(ap, flags); m = va_arg(ap, int); va_end(ap); }
        return open(path, flags, m);
    }
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    sock_path(path, a.sun_path, sizeof a.sun_path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) return -1;
    if (connect(fd, (struct sockaddr *)&a, sizeof a) < 0) { int e = errno; close(fd); errno = e == ECONNREFUSED ? ENOENT : e; return -1; }
    return fd;
}

static int rd_all(int fd, void *b, size_t n)
{
    char *p = b;
    while (n) { ssize_t r = read(fd, p, n); if (r <= 0) { if (r < 0 && errno == EINTR) continue; return -1; } p += r; n -= (size_t)r; }
    return 0;
}
static int wr_all(int fd, const void *b, size_t n)
{
    const char *p = b;
    while (n) { ssize_t r = send(fd, p, n, MSG_NOSIGNAL); if (r <= 0) { if (r < 0 && errno == EINTR) continue; return -1; } p += r; n -= (size_t)r; }
    return 0;
}

int devctl(int fd, int dcmd, void *data, size_t nbytes, int *info)
{
    int32_t hdr[2] = { dcmd, (int32_t)nbytes }, rep[2];
    if (wr_all(fd, hdr, sizeof hdr) || (nbytes && wr_all(fd, data, nbytes))) return errno ? errno : EIO;
    if (rd_all(fd, rep, sizeof rep)) return EIO;
    if (rep[1] > 0) {
        char buf[4096];
        if (rep[1] > (int32_t)sizeof buf || rd_all(fd, buf, (size_t)rep[1])) return EIO;
        if ((dcmd & DEVDIR_FROM) && data) memcpy(data, buf, (size_t)rep[1] < nbytes ? (size_t)rep[1] : nbytes);
    }
    if (info) *info = 0;
    return rep[0];
}

/* ---- channels, pulses, timers ------------------------------------------- */
#define MAXCH 8
static int ch_pipe[MAXCH][2];
static int nch;

int ChannelCreate(unsigned flags)
{
    (void)flags;
    if (nch >= MAXCH || pipe(ch_pipe[nch]) < 0) return -1;
    return nch++;
}
int ConnectAttach(uint32_t nd, pid_t pid, int chid, unsigned index, int flags)
{
    (void)nd; (void)pid; (void)index; (void)flags;
    return (chid >= 0 && chid < nch) ? 1000 + chid : -1;
}
int MsgReceivePulse(int chid, void *pulse, size_t bytes, void *info)
{
    (void)info;
    if (chid < 0 || chid >= nch) { errno = EINVAL; return -1; }
    struct _pulse p;
    ssize_t r = read(ch_pipe[chid][0], &p, sizeof p);
    if (r != (ssize_t)sizeof p) return -1;
    memcpy(pulse, &p, bytes < sizeof p ? bytes : sizeof p);
    return 0;
}

typedef struct { int tfd, chid, code; volatile int overrun; pthread_t th; } simtimer_t;
static simtimer_t timers[MAXCH];
static int ntimers;

static void *timer_thread(void *arg)
{
    simtimer_t *t = arg;
    for (;;) {
        uint64_t exp;
        if (read(t->tfd, &exp, sizeof exp) != sizeof exp) continue;
        if (exp > 1) t->overrun += (int)(exp - 1);
        struct _pulse p;
        memset(&p, 0, sizeof p);
        p.code = (int8_t)t->code;
        if (write(ch_pipe[t->chid][1], &p, sizeof p) < 0) { }
    }
    return NULL;
}

int fat_sim_timer_create(clockid_t c, struct sigevent *ev, timer_t *tid)
{
    if (!ev || ev->sigev_notify != FAT_SIM_SIGEV_PULSE || ntimers >= MAXCH) { errno = EINVAL; return -1; }
    simtimer_t *t = &timers[ntimers];
    t->tfd = timerfd_create(c, 0);
    t->chid = ev->sigev_signo - 1000;
    t->code = ev->sigev_value.sival_int;
    if (t->tfd < 0 || t->chid < 0 || t->chid >= nch) { errno = EINVAL; return -1; }
    pthread_create(&t->th, NULL, timer_thread, t);
    *tid = (timer_t)(intptr_t)ntimers++;
    return 0;
}
int fat_sim_timer_settime(timer_t tid, int flags, const struct itimerspec *v, struct itimerspec *o)
{
    return timerfd_settime(timers[(intptr_t)tid].tfd, flags, v, o);
}
int fat_sim_timer_getoverrun(timer_t tid)
{
    simtimer_t *t = &timers[(intptr_t)tid];
    int o = t->overrun;
    t->overrun = 0;
    return o;
}

/* ---- resource manager emulation ----------------------------------------- */
#define MAXATT 4
#define MAXCLI 64
typedef struct { int lfd; resmgr_io_funcs_t *io; iofunc_attr_t *attr; } att_t;
typedef struct { int fd; int att; pid_t pid; iofunc_ocb_t *ocb; } cli_t;
struct _sim_dispatch { att_t att[MAXATT]; int natt; cli_t cli[MAXCLI]; int ncli; };

int fat_sim_reply(resmgr_context_t *ctp, void *p, size_t n) { ctp->rptr = p; ctp->rlen = n; return FAT_SIM_REPLY; }
void iofunc_func_init(unsigned nc, resmgr_connect_funcs_t *c, unsigned ni, resmgr_io_funcs_t *io)
{
    memset(c, 0, sizeof *c); memset(io, 0, sizeof *io);
    c->nfuncs = nc; io->nfuncs = ni;
}
void iofunc_attr_init(iofunc_attr_t *a, mode_t mode, iofunc_attr_t *d, void *info)
{
    (void)d; (void)info;
    memset(a, 0, sizeof *a);
    a->mode = mode;
}
int iofunc_devctl_default(resmgr_context_t *c, io_devctl_t *m, iofunc_ocb_t *o) { (void)c; (void)m; (void)o; return _RESMGR_DEFAULT; }
int iofunc_close_ocb_default(resmgr_context_t *c, void *r, iofunc_ocb_t *o)
{
    (void)c; (void)r;
    iofunc_mount_t *mt = o->attr ? o->attr->mount : NULL;
    if (mt && mt->funcs && mt->funcs->ocb_free) mt->funcs->ocb_free(o);
    else free(o);
    return 0;
}

dispatch_t *dispatch_create(void)
{
    signal(SIGPIPE, SIG_IGN);
    const char *dir = getenv("FAT_SIM_DIR");
    mkdir(dir && *dir ? dir : "/tmp/fatsim", 0777);
    return calloc(1, sizeof(dispatch_t));
}

int resmgr_attach(dispatch_t *d, resmgr_attr_t *ra, const char *path, int ftype, unsigned flags,
                  resmgr_connect_funcs_t *cf, resmgr_io_funcs_t *io, iofunc_attr_t *attr)
{
    (void)ra; (void)ftype; (void)flags; (void)cf;
    if (d->natt >= MAXATT) { errno = ENOMEM; return -1; }
    struct sockaddr_un a;
    memset(&a, 0, sizeof a);
    a.sun_family = AF_UNIX;
    sock_path(path, a.sun_path, sizeof a.sun_path);
    unlink(a.sun_path);
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0 || bind(fd, (struct sockaddr *)&a, sizeof a) < 0 || listen(fd, 16) < 0) return -1;
    chmod(a.sun_path, 0666);
    d->att[d->natt] = (att_t){ fd, io, attr };
    return d->natt++;
}

dispatch_context_t *dispatch_context_alloc(dispatch_t *d)
{
    resmgr_context_t *c = calloc(1, sizeof *c);
    c->priv = d;
    return c;
}

dispatch_context_t *dispatch_block(dispatch_context_t *c)
{
    dispatch_t *d = c->priv;
    struct pollfd p[MAXATT + MAXCLI];
    int n = 0;
    for (int i = 0; i < d->natt; i++) p[n++] = (struct pollfd){ d->att[i].lfd, POLLIN, 0 };
    for (int i = 0; i < d->ncli; i++) p[n++] = (struct pollfd){ d->cli[i].fd, POLLIN, 0 };
    while (poll(p, (nfds_t)n, -1) < 0) if (errno != EINTR) return NULL;
    return c;
}

static void drop_client(resmgr_context_t *c, dispatch_t *d, int i)
{
    cli_t *cl = &d->cli[i];
    att_t *at = &d->att[cl->att];
    c->info.pid = cl->pid;
    if (at->io->close_ocb) at->io->close_ocb(c, NULL, (void *)cl->ocb);
    else iofunc_close_ocb_default(c, NULL, cl->ocb);
    close(cl->fd);
    d->cli[i] = d->cli[--d->ncli];
}

int dispatch_handler(dispatch_context_t *c)
{
    dispatch_t *d = c->priv;
    struct pollfd p;
    /* new connections */
    for (int i = 0; i < d->natt; i++) {
        p = (struct pollfd){ d->att[i].lfd, POLLIN, 0 };
        if (poll(&p, 1, 0) > 0 && d->ncli < MAXCLI) {
            int fd = accept4(d->att[i].lfd, NULL, NULL, SOCK_CLOEXEC);
            if (fd < 0) continue;
            struct ucred cr; socklen_t l = sizeof cr;
            pid_t pid = getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cr, &l) == 0 ? cr.pid : 0;
            iofunc_attr_t *at = d->att[i].attr;
            iofunc_ocb_t *ocb = (at->mount && at->mount->funcs && at->mount->funcs->ocb_calloc)
                                ? (iofunc_ocb_t *)at->mount->funcs->ocb_calloc(c, at)
                                : calloc(1, sizeof(iofunc_ocb_t));
            ocb->attr = at;
            d->cli[d->ncli++] = (cli_t){ fd, i, pid, ocb };
        }
    }
    /* requests / disconnects */
    for (int i = 0; i < d->ncli; i++) {
        cli_t *cl = &d->cli[i];
        p = (struct pollfd){ cl->fd, POLLIN, 0 };
        if (poll(&p, 1, 0) <= 0) continue;
        int32_t hdr[2];
        union { io_devctl_t m; char raw[4096]; } buf;
        if (rd_all(cl->fd, hdr, sizeof hdr) || hdr[1] < 0 ||
            hdr[1] > (int32_t)(sizeof buf - sizeof(io_devctl_t)) ||
            (hdr[1] && rd_all(cl->fd, buf.raw + sizeof(io_devctl_t), (size_t)hdr[1]))) {
            drop_client(c, d, i--);                /* EOF: client closed or died */
            continue;
        }
        memset(&buf.m, 0, sizeof buf.m);
        buf.m.i.dcmd = hdr[0];
        buf.m.i.nbytes = hdr[1];
        c->info.pid = cl->pid;
        c->rptr = NULL; c->rlen = 0;
        resmgr_io_funcs_t *io = d->att[cl->att].io;
        int rc = io->devctl ? io->devctl(c, &buf.m, (void *)cl->ocb) : ENOSYS;
        int32_t rep[2] = { 0, 0 };
        const char *payload = NULL;
        if (rc == FAT_SIM_REPLY) {
            rep[1] = (int32_t)(c->rlen > sizeof(io_devctl_t) ? c->rlen - sizeof(io_devctl_t) : 0);
            payload = (const char *)c->rptr + sizeof(io_devctl_t);
        } else rep[0] = (rc == _RESMGR_DEFAULT) ? ENOSYS : rc;
        if (wr_all(cl->fd, rep, sizeof rep) || (rep[1] && wr_all(cl->fd, payload, (size_t)rep[1])))
            drop_client(c, d, i--);
    }
    return 0;
}
