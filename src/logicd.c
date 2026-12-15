/* logicd.c - the control logic under test: a fixed-cycle scan loop.
 *
 * Runs as a SCHED_FIFO thread. A kernel timer delivers a pulse every cycle;
 * the thread blocks in MsgReceivePulse(), so it is released by the kernel at a
 * deterministic priority (no polling, no sleep()).
 *
 * Each scan: read inputs from fatio -> evaluate interlock rules -> write the
 * outputs that differ. Rules file syntax (evaluated left to right, no parens):
 *      Y0 = X4 & !X1 & !X3        # pump runs on START unless ESTOP/overload
 *      Y2 = X0 | X1 | X3
 *
 * Usage: logicd [-p prio] [-c cycle_ms] [-r rules_file] [-v]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <signal.h>
#include <sched.h>
#include <pthread.h>
#include <sys/neutrino.h>
#include <sys/siginfo.h>
#include "fat_proto.h"

#define MAXRULES 16
#define MAXTERMS 12
#define PULSE_TICK (_PULSE_CODE_MINAVAIL + 1)

typedef struct { int in; int neg; int op; } term_t;    /* op: '&' or '|' (0 for first term) */
typedef struct { int out; int nterm; term_t t[MAXTERMS]; } rule_t;

static rule_t rules[MAXRULES];
static int    nrules;
static volatile sig_atomic_t stop_flag;

static void on_term(int sig) { (void)sig; stop_flag = 1; }

static int parse_rules(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[256];
    int ln = 0;
    if (!f) { fprintf(stderr, "logicd: cannot open rules %s: %s\n", path, strerror(errno)); return -1; }
    while (fgets(line, sizeof line, f)) {
        char buf[256], *p = buf, *h;
        int j = 0;
        ln++;
        if ((h = strchr(line, '#'))) *h = 0;
        for (int i = 0; line[i]; i++)
            if (!isspace((unsigned char)line[i])) buf[j++] = line[i];
        buf[j] = 0;
        if (!buf[0]) continue;
        if (nrules >= MAXRULES) { fprintf(stderr, "logicd: too many rules\n"); fclose(f); return -1; }
        rule_t *r = &rules[nrules];
        memset(r, 0, sizeof *r);
        if (*p != 'Y' && *p != 'y') goto bad;
        r->out = (int)strtol(p + 1, &p, 10);
        if (r->out < 0 || r->out >= FAT_NBITS || *p != '=') goto bad;
        p++;
        int op = 0;
        for (;;) {
            term_t *t;
            if (r->nterm >= MAXTERMS) goto bad;
            t = &r->t[r->nterm];
            t->neg = 0;
            if (*p == '!') { t->neg = 1; p++; }
            if (*p != 'X' && *p != 'x') goto bad;
            t->in = (int)strtol(p + 1, &p, 10);
            if (t->in < 0 || t->in >= FAT_NBITS) goto bad;
            t->op = op;
            r->nterm++;
            if (*p == '&' || *p == '|') { op = *p; p++; continue; }
            if (*p == 0) break;
            goto bad;
        }
        nrules++;
        continue;
    bad:
        fprintf(stderr, "logicd: %s line %d: syntax error\n", path, ln);
        fclose(f);
        return -1;
    }
    fclose(f);
    return nrules;
}

static int eval_rule(const rule_t *r, uint32_t in)
{
    int acc = 0;
    for (int i = 0; i < r->nterm; i++) {
        int v = (int)((in >> r->t[i].in) & 1u) ^ r->t[i].neg;
        if (i == 0) acc = v;
        else if (r->t[i].op == '&') acc &= v;
        else acc |= v;
    }
    return acc;
}

static int open_retry(const char *path, int flags)
{
    for (int i = 0; i < 50; i++) {
        int fd = open(path, flags);
        if (fd >= 0) return fd;
        usleep(100000);
    }
    return -1;
}

int main(int argc, char **argv)
{
    int prio = 40, cycle_ms = 10, verbose = 0, c;
    const char *rulefile = "/tmp/fat/logic.rules";

    while ((c = getopt(argc, argv, "p:c:r:v")) != -1) {
        if (c == 'p') prio = atoi(optarg);
        else if (c == 'c') cycle_ms = atoi(optarg);
        else if (c == 'r') rulefile = optarg;
        else if (c == 'v') verbose = 1;
        else { fprintf(stderr, "usage: logicd [-p prio] [-c ms] [-r rules] [-v]\n"); return 2; }
    }
    if (parse_rules(rulefile) <= 0) return 1;

    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);

    /* real-time priority for this thread */
    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = prio;
    int rc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (rc != 0) fprintf(stderr, "logicd: warning: SCHED_FIFO %d failed: %s\n", prio, strerror(rc));

    int fd_in  = open_retry(FAT_DEV_IN,  O_RDWR);
    int fd_out = open_retry(FAT_DEV_OUT, O_RDWR);
    if (fd_in < 0 || fd_out < 0) { fprintf(stderr, "logicd: cannot open fatio devices (is fatio running?)\n"); return 1; }

    /* claim ownership of the outputs (mask 0 changes nothing): from now on,
     * if this process dies, fatio's close_ocb() forces the safe state. */
    fat_setmask_t claim = { 0, 0 };
    if (devctl(fd_out, FAT_DCMD_SET_OUT, &claim, sizeof claim, NULL) != 0)
        fprintf(stderr, "logicd: warning: could not claim outputs\n");

    /* timer -> pulse on our own channel */
    int chid = ChannelCreate(0);
    int coid = ConnectAttach(0, 0, chid, _NTO_SIDE_CHANNEL, 0);
    if (chid < 0 || coid < 0) { perror("channel"); return 1; }

    struct sigevent ev;
    SIGEV_PULSE_INIT(&ev, coid, prio, PULSE_TICK, 0);   /* pulse delivered at our RT priority */
    timer_t tid;
    if (timer_create(CLOCK_MONOTONIC, &ev, &tid) == -1) { perror("timer_create"); return 1; }
    struct itimerspec its;
    memset(&its, 0, sizeof its);
    its.it_value.tv_nsec    = (long)cycle_ms * 1000000L;
    its.it_interval.tv_nsec = (long)cycle_ms * 1000000L;
    if (timer_settime(tid, 0, &its, NULL) == -1) { perror("timer_settime"); return 1; }

    printf("logicd: pid %d, %d rules, cycle %d ms, SCHED_FIFO prio %d\n",
           (int)getpid(), nrules, cycle_ms, prio);
    fflush(stdout);

    uint64_t scans = 0;
    uint32_t overruns = 0, late = 0;
    int64_t last = 0, max_gap = 0;
    const int64_t period_ns = (int64_t)cycle_ms * 1000000LL;
    uint32_t drive_mask = 0;
    for (int i = 0; i < nrules; i++) drive_mask |= 1u << rules[i].out;

    while (!stop_flag) {
        struct _pulse pulse;
        int rcvid = MsgReceivePulse(chid, &pulse, sizeof pulse, NULL);
        if (rcvid != 0) continue;                    /* interrupted / not a pulse */
        if (pulse.code != PULSE_TICK) continue;

        int64_t now = fat_now_ns();
        if (last) {
            int64_t gap = now - last;
            if (gap > max_gap) max_gap = gap;
            if (gap > period_ns * 3 / 2) late++;
        }
        last = now;
        int ov = timer_getoverrun(tid);
        if (ov > 0) overruns += (uint32_t)ov;

        fat_state_t st;
        if (devctl(fd_in, FAT_DCMD_GET_STATE, &st, sizeof st, NULL) == 0) {
            uint32_t want = 0;
            for (int i = 0; i < nrules; i++)
                if (eval_rule(&rules[i], st.in_mask)) want |= 1u << rules[i].out;
            uint32_t diff = (want ^ st.out_mask) & drive_mask;
            if (diff) {
                fat_setmask_t sm = { diff, want };
                devctl(fd_out, FAT_DCMD_SET_OUT, &sm, sizeof sm, NULL);
                if (verbose) printf("logicd: out 0x%x -> 0x%x\n", st.out_mask, want);
            }
        }
        scans++;

        if (scans == 1 || scans % 25 == 0) {
            fat_stats_t s = { scans, overruns, late, max_gap, (int32_t)getpid(), 0 };
            devctl(fd_out, FAT_DCMD_SET_STATS, &s, sizeof s, NULL);
        }
    }
    printf("logicd: stopping after %llu scans\n", (unsigned long long)scans);
    return 0;      /* closing fd_out makes fatio force the safe state */
}
