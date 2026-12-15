/* fatrun.c - QNX-FAT test runner: acceptance-tests a cause-and-effect matrix
 * against the live control logic and writes a machine-readable result.
 *
 * Matrix CSV (see config/matrix.csv):
 *   id,preset,cause,cause_value,effect,effect_value,max_ms,description
 * For every row: inputs cleared -> preset applied -> logic settles -> cause is
 * toggled -> the response time is read from timestamps taken INSIDE fatio.
 *
 *   -d   kill -9 drill: SIGKILL the logic process, measure time-to-safe-state,
 *        wait for the supervisor to restart it, re-test row 1.
 *   -f   kernel flight recorder: tracelogger in ring mode keeps the latest
 *        kernel events in RAM; TraceEvent() markers tag every test step. On
 *        the first miss the trace is frozen with TraceEvent(_NTO_TRACE_STOP)
 *        and written to <shmem>/fat_flight.kev together with a pidin snapshot.
 *        On a clean pass the ring is dropped. The drill always keeps its own
 *        trace (<shmem>/fat_flight_drill.kev).
 *   -L n:prio  CPU hogs (loadgen) during the matrix rows (n=0: one per CPU).
 *              The load is stopped before the drill.
 *
 * Exit status: 0 = all PASS, 1 = at least one FAIL/ERROR, 2 = setup problem.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <ctype.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <signal.h>
#include <sched.h>
#include <pthread.h>
#include <sys/wait.h>
#include <sys/utsname.h>
#include "fat_proto.h"

#define MAXROWS 64
enum { V_PASS = 0, V_FAIL = 1, V_ERROR = 2 };
static const char *VNAME[] = { "PASS", "FAIL", "ERROR" };

typedef struct {
    int    id;
    char   preset[64];
    int    cause, cval, effect, eval;
    double max_ms;
    char   desc[96];
    double lat_ms;             /* < 0: no response seen */
    int    verdict;
    char   note[120];
} row_t;

typedef struct {
    pid_t pid;                 /* running tracelogger, 0 if none */
    char  path[160];
    int   frozen;              /* trace was kept because of a miss */
    int   first_miss;
} flight_t;

typedef struct {
    int    ran, killed_pid, outputs_safe, tripped, restarted, post_ok, verdict;
    double safe_ms, limit_ms, recovery_ms;
    char   note[200];
} drill_t;

static int   fd_in = -1;
static int   settle_ms = 120;
static pid_t load_pid;
static int   flight_ok;                /* tracelogger could be started */
static char  flight_reason[160];       /* why the recorder is unavailable */
static char  kevdir[128];

/* ---- small helpers ------------------------------------------------------ */
static void sleep_ms(int ms)
{
    struct timespec ts = { ms / 1000, (long)(ms % 1000) * 1000000L };
    while (nanosleep(&ts, &ts) == -1 && errno == EINTR) { }
}

static char *trim(char *s)
{
    while (isspace((unsigned char)*s)) s++;
    char *e = s + strlen(s);
    while (e > s && isspace((unsigned char)e[-1])) *--e = 0;
    return s;
}

static int parse_bit(const char *s, char want)
{
    if (!s || toupper((unsigned char)s[0]) != want || !isdigit((unsigned char)s[1])) return -1;
    int v = atoi(s + 1);
    return (v >= 0 && v < FAT_NBITS) ? v : -1;
}

static int get_state(fat_state_t *s) { return devctl(fd_in, FAT_DCMD_GET_STATE, s, sizeof *s, NULL); }

static int set_in(int bit, int val)
{
    fat_setbit_t sb = { (uint32_t)bit, (uint32_t)val };
    return devctl(fd_in, FAT_DCMD_SET_IN, &sb, sizeof sb, NULL);
}

static void clear_inputs(void)
{
    fat_state_t st;
    if (get_state(&st)) return;
    for (int b = 0; b < FAT_NBITS; b++)
        if ((st.in_mask >> b) & 1u) set_in(b, 0);
}

static void apply_preset(const char *preset)
{
    char buf[64], *save = NULL, *tok;
    if (!preset[0] || !strcmp(preset, "-")) return;
    snprintf(buf, sizeof buf, "%s", preset);
    for (tok = strtok_r(buf, ";", &save); tok; tok = strtok_r(NULL, ";", &save)) {
        char *eq = strchr(tok, '=');
        if (!eq) continue;
        *eq = 0;
        int bit = parse_bit(trim(tok), 'X');
        if (bit >= 0) set_in(bit, atoi(eq + 1) ? 1 : 0);
    }
}

static void json_str(FILE *f, const char *s)
{
    fputc('"', f);
    for (; *s; s++) {
        if (*s == '"' || *s == '\\') { fputc('\\', f); fputc(*s, f); }
        else if ((unsigned char)*s < 32) fputc(' ', f);
        else fputc(*s, f);
    }
    fputc('"', f);
}

static void json_num(FILE *f, double v)
{
    if (v < 0) fputs("null", f);
    else fprintf(f, "%.3f", v);
}

/* ---- matrix ------------------------------------------------------------- */
static int load_matrix(const char *path, row_t *rows, int max)
{
    FILE *f = fopen(path, "r");
    char line[512];
    int n = 0;
    if (!f) { fprintf(stderr, "fatrun: cannot open matrix %s: %s\n", path, strerror(errno)); return -1; }
    while (fgets(line, sizeof line, f) && n < max) {
        char *p = trim(line), *fld[8], *q = p;
        int nf = 0;
        if (!*p || *p == '#' || !strncmp(p, "id,", 3)) continue;
        for (; nf < 7; nf++) {
            char *c = strchr(q, ',');
            if (!c) break;
            *c = 0; fld[nf] = q; q = c + 1;
        }
        if (nf < 7) { fprintf(stderr, "fatrun: malformed matrix line ignored: %s\n", p); continue; }
        fld[7] = q;
        row_t *r = &rows[n];
        memset(r, 0, sizeof *r);
        r->id = atoi(trim(fld[0]));
        snprintf(r->preset, sizeof r->preset, "%s", trim(fld[1]));
        r->cause  = parse_bit(trim(fld[2]), 'X');
        r->cval   = atoi(trim(fld[3])) ? 1 : 0;
        r->effect = parse_bit(trim(fld[4]), 'Y');
        r->eval   = atoi(trim(fld[5])) ? 1 : 0;
        r->max_ms = atof(trim(fld[6]));
        snprintf(r->desc, sizeof r->desc, "%s", trim(fld[7]));
        r->lat_ms = -1;
        if (r->cause < 0 || r->effect < 0 || r->max_ms <= 0) {
            fprintf(stderr, "fatrun: bad row %d ignored (cause Xn, effect Yn, max_ms > 0)\n", r->id);
            continue;
        }
        n++;
    }
    fclose(f);
    return n;
}

/* ---- kernel flight recorder -------------------------------------------- */
static pid_t start_tracelogger(const char *path, int wide)
{
    char *argv_w[] = { "tracelogger", "-w", "-r", "-b", "128", "-f", (char *)path, NULL };
    char *argv_n[] = { "tracelogger", "-r", "-b", "64", "-f", (char *)path, NULL };
    pid_t pid = fat_spawn("tracelogger", wide ? argv_w : argv_n, 58, 1);
    if (pid < 0) return -1;
    sleep_ms(500);                                /* let it configure the kernel */
    int st;
    if (waitpid(pid, &st, WNOHANG) == pid) { errno = ECHILD; return 0; }   /* died */
    return pid;
}

static int flight_start(flight_t *f, const char *path)
{
    memset(f, 0, sizeof *f);
    snprintf(f->path, sizeof f->path, "%s", path);
    unlink(path);
    pid_t pid = start_tracelogger(path, 1);       /* wide mode keeps full marker strings */
    if (pid == 0) pid = start_tracelogger(path, 0);
    if (pid < 0) {
        snprintf(flight_reason, sizeof flight_reason, "cannot start tracelogger: %s", strerror(errno));
        return -1;
    }
    if (pid == 0) {
        snprintf(flight_reason, sizeof flight_reason,
                 "tracelogger exited at start (needs root and an instrumented procnto)");
        return -1;
    }
    f->pid = pid;
    return 0;
}

/* keep=1: freeze with TraceEvent(_NTO_TRACE_STOP); tracelogger writes the
 * ring to disk and exits. keep=0: SIGINT, then delete the file (clean pass). */
static void flight_stop(flight_t *f, int keep)
{
    int st = 0, i;
    if (f->pid <= 0) return;
    if (keep) TraceEvent(_NTO_TRACE_STOP);
    else kill(f->pid, SIGINT);
    for (i = 0; i < 100; i++) {
        if (waitpid(f->pid, &st, WNOHANG) == f->pid) break;
        sleep_ms(50);
        if (i == 40) kill(f->pid, SIGINT);        /* nudge if STOP alone did not end it */
    }
    if (i == 100) { kill(f->pid, SIGKILL); waitpid(f->pid, &st, 0); }
    f->pid = 0;
    if (!keep) unlink(f->path);
}

static void capture_pidin(void)
{
    char cmd[200];
    snprintf(cmd, sizeof cmd, "pidin > %s/fat_pidin.txt 2>&1", kevdir);
    if (system(cmd) == -1) perror("fatrun: pidin");
}

/* ---- one matrix row ------------------------------------------------------ */
static void run_row(row_t *r, flight_t *fl)
{
    fat_state_t st;
    int64_t t_row = fat_now_ns();

    fat_trace_mark("FAT_ROW_START id=%d cause=X%d=%d effect=Y%d=%d limit_ms=%.1f",
                   r->id, r->cause, r->cval, r->effect, r->eval, r->max_ms);
    clear_inputs();
    apply_preset(r->preset);
    sleep_ms(settle_ms);

    r->lat_ms = -1;
    r->note[0] = 0;
    if (get_state(&st)) { r->verdict = V_ERROR; snprintf(r->note, sizeof r->note, "cannot read driver state"); return; }

    if (((st.in_mask >> r->cause) & 1u) == (uint32_t)r->cval) {
        r->verdict = V_ERROR;
        snprintf(r->note, sizeof r->note, "cause already at target before test (fix preset)");
        return;
    }
    if (((st.out_mask >> r->effect) & 1u) == (uint32_t)r->eval) {
        /* the logic did not establish the starting state within the settle time */
        r->verdict = V_FAIL;
        snprintf(r->note, sizeof r->note,
                 "precondition not reached: Y%d already %d (logic not responding?)", r->effect, r->eval);
    } else {
        double limit = r->max_ms;
        int64_t timeout_ns = (int64_t)((limit * 5 > 300 ? limit * 5 : 300) * 1e6);
        int seen = 0;

        fat_trace_mark("FAT_ROW_CAUSE id=%d", r->id);
        int64_t t0 = fat_now_ns();
        set_in(r->cause, r->cval);
        for (;;) {
            if (get_state(&st)) break;
            if (((st.out_mask >> r->effect) & 1u) == (uint32_t)r->eval &&
                st.out_ts_ns[r->effect] >= st.in_ts_ns[r->cause]) { seen = 1; break; }
            if (fat_now_ns() - t0 > timeout_ns) break;
            sleep_ms(1);
        }
        if (seen) {
            r->lat_ms = (st.out_ts_ns[r->effect] - st.in_ts_ns[r->cause]) / 1e6;
            if (r->lat_ms <= limit) { r->verdict = V_PASS; return; }
            r->verdict = V_FAIL;
            snprintf(r->note, sizeof r->note, "response %.2f ms exceeds limit %.1f ms", r->lat_ms, limit);
        } else {
            r->verdict = V_FAIL;
            snprintf(r->note, sizeof r->note, "no response within %.0f ms", timeout_ns / 1e6);
        }
    }

    /* failure path: mark the kernel stream and freeze the flight recorder */
    double elapsed_ms = (fat_now_ns() - t_row) / 1e6;
    fat_trace_mark("FAT_ROW_MISS id=%d elapsed_ms=%.2f limit_ms=%.1f lat_ms=%.2f",
                   r->id, elapsed_ms, r->max_ms, r->lat_ms);
    static int pidin_taken;
    if (fl && !pidin_taken) { capture_pidin(); pidin_taken = 1; }  /* evidence even without a trace */
    if (fl && fl->pid > 0 && !fl->frozen) {
        flight_stop(fl, 1);
        fl->frozen = 1;
        fl->first_miss = r->id;
    }
}

/* ---- kill -9 drill ------------------------------------------------------ */
static void run_drill(drill_t *d, double limit_ms, flight_t *fl, row_t *rerun)
{
    fat_state_t st;
    char path[200];
    memset(d, 0, sizeof *d);
    d->ran = 1;
    d->limit_ms = limit_ms;
    d->safe_ms = d->recovery_ms = -1;

    clear_inputs();
    apply_preset("X4=1");                          /* pump running before the kill */
    sleep_ms(settle_ms * 2);
    if (get_state(&st) || st.logic_pid <= 0 || kill(st.logic_pid, 0) != 0) {
        d->verdict = V_ERROR;
        snprintf(d->note, sizeof d->note, "logic process not found (logicd not running?)");
        return;
    }
    pid_t pid = st.logic_pid;
    uint32_t trips0 = st.trips;
    d->killed_pid = pid;

    snprintf(path, sizeof path, "%s/fat_flight_drill.kev", kevdir);
    if (flight_ok) flight_start(fl, path);         /* fresh ring for the drill */

    int64_t t_kill = fat_now_ns();
    fat_trace_mark("FAT_DRILL_KILL pid=%d wall_ns=%lld", (int)pid, (long long)t_kill);
    kill(pid, SIGKILL);

    for (int i = 0; i < 2000; i++) {
        if (get_state(&st)) break;
        if (st.trips > trips0) { d->tripped = 1; break; }
        sleep_ms(1);
    }
    if (d->tripped) {
        d->safe_ms = (st.last_trip_ns - t_kill) / 1e6;
        d->outputs_safe = (st.out_mask == st.safe_mask);
    }
    if (fl->pid > 0) { flight_stop(fl, 1); fl->frozen = 1; }   /* drill always keeps its trace */

    int64_t t_wait = fat_now_ns();
    while ((fat_now_ns() - t_wait) < 4000LL * 1000000LL) {
        if (get_state(&st) == 0 && st.logic_pid > 0 && st.logic_pid != pid) { d->restarted = 1; break; }
        sleep_ms(5);
    }
    if (d->restarted) d->recovery_ms = (fat_now_ns() - t_kill) / 1e6;

    if (d->restarted) {                            /* does the restarted logic pass again? */
        sleep_ms(settle_ms);
        run_row(rerun, NULL);
        d->post_ok = (rerun->verdict == V_PASS);
    }

    d->verdict = (d->tripped && d->outputs_safe && d->safe_ms <= limit_ms &&
                  d->restarted && d->post_ok) ? V_PASS : V_FAIL;
    if (!d->tripped) snprintf(d->note, sizeof d->note, "safe state never forced");
    else if (!d->outputs_safe) snprintf(d->note, sizeof d->note, "outputs not in safe state after kill");
    else if (d->safe_ms > limit_ms) snprintf(d->note, sizeof d->note, "safe state took %.2f ms (limit %.0f)", d->safe_ms, limit_ms);
    else if (!d->restarted) snprintf(d->note, sizeof d->note, "logic not restarted (is supervisor running?)");
    else if (!d->post_ok) snprintf(d->note, sizeof d->note, "row %d failed after restart: %s", rerun->id, rerun->note);
}

/* ---- load generator ------------------------------------------------------ */
static void start_load(const char *spec, const char *bindir)
{
    int n = 0, prio = 10;
    char path[200], ns[16], ps[16];
    if (sscanf(spec, "%d:%d", &n, &prio) != 2) { fprintf(stderr, "fatrun: bad -L spec (n:prio)\n"); return; }
    snprintf(path, sizeof path, "%s/loadgen", bindir);
    snprintf(ns, sizeof ns, "%d", n);
    snprintf(ps, sizeof ps, "%d", prio);
    char *argv[] = { "loadgen", "-n", ns, "-p", ps, "-t", "120", NULL };
    load_pid = fat_spawn(path, argv, 0, 0);
    if (load_pid < 0) { fprintf(stderr, "fatrun: cannot start %s: %s\n", path, strerror(errno)); load_pid = 0; }
    sleep_ms(300);
}

static void stop_load(void)
{
    int st;
    if (load_pid > 0) { kill(load_pid, SIGKILL); waitpid(load_pid, &st, 0); load_pid = 0; }
}

static void on_signal(int s) { stop_load(); signal(s, SIG_DFL); raise(s); }

int main(int argc, char **argv)
{
    const char *matrix = "/tmp/fat/matrix.csv", *outpath = "results.json";
    const char *label = "run", *cfg = "", *loadspec = NULL, *bindir = "/tmp/fat";
    int do_drill = 0, do_flight = 0, prio = 60, c;
    double drill_limit = 100.0;

    snprintf(kevdir, sizeof kevdir, "%s", fat_shmem());
    while ((c = getopt(argc, argv, "m:o:l:c:L:B:P:S:D:K:df")) != -1) {
        switch (c) {
        case 'm': matrix = optarg; break;
        case 'o': outpath = optarg; break;
        case 'l': label = optarg; break;
        case 'c': cfg = optarg; break;
        case 'L': loadspec = optarg; break;
        case 'B': bindir = optarg; break;
        case 'P': prio = atoi(optarg); break;
        case 'S': settle_ms = atoi(optarg); break;
        case 'D': drill_limit = atof(optarg); break;
        case 'K': snprintf(kevdir, sizeof kevdir, "%s", optarg); break;
        case 'd': do_drill = 1; break;
        case 'f': do_flight = 1; break;
        default:
            fprintf(stderr, "usage: fatrun -m matrix.csv -o results.json [-d] [-f] [-L n:prio] "
                            "[-P prio] [-S settle_ms] [-D drill_limit_ms] [-K tracedir] [-B bindir] [-l label] [-c text]\n");
            return 2;
        }
    }
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = prio;
    int prc = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    if (prc != 0)
        fprintf(stderr, "fatrun: warning: could not set SCHED_FIFO %d: %s\n", prio, strerror(prc));

    static row_t rows[MAXROWS];
    int n = load_matrix(matrix, rows, MAXROWS);
    if (n <= 0) { fprintf(stderr, "fatrun: no valid rows in %s\n", matrix); return 2; }

    fd_in = open(FAT_DEV_IN, O_RDWR);
    if (fd_in < 0) { perror("fatrun: open " FAT_DEV_IN " (is fatio running?)"); return 2; }

    flight_t rows_fl, drill_fl;
    memset(&rows_fl, 0, sizeof rows_fl);
    memset(&drill_fl, 0, sizeof drill_fl);
    if (do_flight) {
        char kev1[200];
        snprintf(kev1, sizeof kev1, "%s/fat_flight.kev", kevdir);
        if (flight_start(&rows_fl, kev1) == 0) flight_ok = 1;
        else fprintf(stderr, "fatrun: flight recorder unavailable: %s\n", flight_reason);
    }

    if (loadspec) start_load(loadspec, bindir);

    printf("QNX-FAT: %d rows from %s [%s]%s%s\n", n, matrix, label,
           loadspec ? "  load=" : "", loadspec ? loadspec : "");
    int fails = 0;
    for (int i = 0; i < n; i++) {
        row_t *r = &rows[i];
        run_row(r, &rows_fl);
        printf("  row %2d  %-5s  ", r->id, VNAME[r->verdict]);
        if (r->lat_ms >= 0) printf("%7.2f ms (limit %3.0f)", r->lat_ms, r->max_ms);
        else printf("     --    (limit %3.0f)", r->max_ms);
        printf("  %s%s%s\n", r->desc, r->note[0] ? "  <- " : "", r->note);
        fflush(stdout);
        if (r->verdict != V_PASS) fails++;
    }
    clear_inputs();
    stop_load();                                   /* drill runs on an unloaded system */

    /* rows phase over: a clean pass leaves no trace behind */
    if (rows_fl.pid > 0 && !rows_fl.frozen) flight_stop(&rows_fl, 0);
    if (rows_fl.frozen)
        printf("  flight recorder: frozen at row %d -> %s/fat_flight.kev\n", rows_fl.first_miss, kevdir);

    drill_t drill;
    memset(&drill, 0, sizeof drill);
    if (do_drill) {
        row_t again = rows[0];                     /* re-test proves function is back; */
        if (again.max_ms < drill_limit) again.max_ms = drill_limit;   /* timing is the matrix's job */
        sleep_ms(settle_ms * 2);                   /* let the logic catch up after the load */
        run_drill(&drill, drill_limit, &drill_fl, &again);
        printf("  drill   %-5s  killed pid %d: safe state in %.2f ms (limit %.0f), restart %s, re-test %s%s%s\n",
               VNAME[drill.verdict], drill.killed_pid, drill.safe_ms, drill.limit_ms,
               drill.restarted ? "ok" : "NO", drill.post_ok ? "PASS" : "FAIL",
               drill.note[0] ? "  <- " : "", drill.note);
        if (drill.verdict != V_PASS) fails++;
        clear_inputs();
    }

    fat_state_t st;
    memset(&st, 0, sizeof st);
    get_state(&st);

    struct utsname un;
    uname(&un);
    time_t now = time(NULL);
    char tbuf[40], un_s[400];
    strftime(tbuf, sizeof tbuf, "%Y-%m-%dT%H:%M:%SZ", gmtime(&now));
    snprintf(un_s, sizeof un_s, "%s %s %s %s %s", un.sysname, un.nodename, un.release, un.version, un.machine);

    FILE *f = fopen(outpath, "w");
    if (!f) { perror("fatrun: cannot write results"); return 2; }
    fprintf(f, "{\n  \"tool\": \"qnx-fat\", \"version\": \"1.0\",\n  \"label\": ");
    json_str(f, label);
    fprintf(f, ",\n  \"timestamp_utc\": \"%s\",\n  \"config\": ", tbuf);
    json_str(f, cfg);
    fprintf(f, ",\n  \"matrix\": ");
    json_str(f, matrix);
    fprintf(f, ",\n  \"uname\": ");
    json_str(f, un_s);
    fprintf(f, ",\n  \"rows\": [\n");
    int pass = 0;
    for (int i = 0; i < n; i++) {
        row_t *r = &rows[i];
        if (r->verdict == V_PASS) pass++;
        fprintf(f, "    {\"id\": %d, \"desc\": ", r->id);
        json_str(f, r->desc);
        fprintf(f, ", \"preset\": ");
        json_str(f, r->preset);
        fprintf(f, ", \"cause\": \"X%d=%d\", \"effect\": \"Y%d=%d\", \"max_ms\": %.1f, \"latency_ms\": ",
                r->cause, r->cval, r->effect, r->eval, r->max_ms);
        json_num(f, r->lat_ms);
        fprintf(f, ", \"verdict\": \"%s\", \"note\": ", VNAME[r->verdict]);
        json_str(f, r->note);
        fprintf(f, "}%s\n", i + 1 < n ? "," : "");
    }
    fprintf(f, "  ],\n  \"summary\": {\"total\": %d, \"pass\": %d, \"fail\": %d},\n", n, pass, n - pass);
    fprintf(f, "  \"logic\": {\"pid\": %d, \"scans\": %llu, \"overruns\": %u, \"late\": %u, \"max_gap_ms\": %.3f},\n",
            st.logic_pid, (unsigned long long)st.logic_scans, st.logic_overruns, st.logic_late,
            st.logic_max_gap_ns / 1e6);
    fprintf(f, "  \"drill\": {\"ran\": %s, \"killed_pid\": %d, \"safe_ms\": ", drill.ran ? "true" : "false", drill.killed_pid);
    json_num(f, drill.safe_ms);
    fprintf(f, ", \"limit_ms\": %.1f, \"outputs_safe\": %s, \"restarted\": %s, \"recovery_ms\": ",
            drill.limit_ms, drill.outputs_safe ? "true" : "false", drill.restarted ? "true" : "false");
    json_num(f, drill.recovery_ms);
    fprintf(f, ", \"post_restart_row_ok\": %s, \"verdict\": \"%s\", \"note\": ",
            drill.post_ok ? "true" : "false", drill.ran ? VNAME[drill.verdict] : "SKIPPED");
    json_str(f, drill.note);
    fprintf(f, "},\n  \"flight\": {\"requested\": %s, \"available\": %s, \"frozen_at_row\": %d, "
               "\"drill_trace\": %s, \"reason\": ",
            do_flight ? "true" : "false", flight_ok ? "true" : "false", rows_fl.first_miss,
            drill_fl.frozen ? "true" : "false");
    json_str(f, flight_reason);
    fprintf(f, "},\n  \"verdict\": \"%s\"\n}\n", fails ? "FAIL" : "PASS");
    fclose(f);

    printf("QNX-FAT: %s  (%d/%d rows pass%s)  -> %s\n", fails ? "FAIL" : "PASS", pass, n,
           do_drill ? (drill.verdict == V_PASS ? ", drill PASS" : ", drill FAIL") : "", outpath);
    return fails ? 1 : 0;
}
