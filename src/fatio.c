/* fatio.c - QNX-FAT simulated field I/O, implemented as a QNX resource manager.
 *
 *   /dev/fat/in   test side: set simulated field inputs (X0..X15)
 *   /dev/fat/out  logic side: drive outputs (Y0..Y15)
 *
 * Why a resource manager: it runs in user space, isolated from the logic
 * process. When the logic process dies (kill -9, crash) the kernel closes its
 * file descriptor and fatio's close_ocb() handler forces the outputs to the
 * configured safe state - the fail-safe behaviour a real I/O module provides.
 *
 * Every state change is timestamped with ClockCycles() inside this process, so
 * the response time of a cause->effect row is measured without any client-side
 * IPC jitter.
 *
 * Usage: fatio [-s safe_mask_hex] [-v]
 */
struct fat_ocb;
#define IOFUNC_OCB_T struct fat_ocb       /* must precede <sys/iofunc.h> */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <sys/iofunc.h>
#include <sys/dispatch.h>
#include "fat_proto.h"

typedef struct fat_ocb {
    iofunc_ocb_t hdr;        /* must be first */
    int          is_logic;   /* this client has written outputs */
} fat_ocb_t;

#define RING 256

static iofunc_attr_t          attr_in, attr_out;
static iofunc_mount_t         fat_mount;
static resmgr_connect_funcs_t connect_funcs;
static resmgr_io_funcs_t      io_funcs;
static fat_state_t            S;
static fat_event_t            ring[RING];
static uint32_t               ring_n;
static int                    verbose;

/* ---- extended OCB allocation ------------------------------------------- */
static IOFUNC_OCB_T *ocb_calloc(resmgr_context_t *ctp, iofunc_attr_t *attr)
{
    (void)ctp; (void)attr;
    return calloc(1, sizeof(fat_ocb_t));
}
static void ocb_free(IOFUNC_OCB_T *ocb) { free(ocb); }
static iofunc_funcs_t ocb_funcs = { _IOFUNC_NFUNCS, ocb_calloc, ocb_free };

/* ---- state helpers ------------------------------------------------------ */
static void ev_add(int64_t ts, uint32_t kind, uint32_t bit, uint32_t val)
{
    fat_event_t *e = &ring[ring_n % RING];
    e->ts_ns = ts; e->kind = kind; e->bit = bit; e->value = val; e->pad = 0;
    ring_n++;
    if (verbose)
        printf("fatio: %lld ns kind=%u bit=%u val=%u\n", (long long)ts, kind, bit, val);
}

static void set_in(uint32_t bit, uint32_t val, int64_t now)
{
    uint32_t cur = (S.in_mask >> bit) & 1u;
    if (cur == (val & 1u)) return;                 /* no change, no event */
    S.in_mask ^= (1u << bit);
    S.in_ts_ns[bit] = now;
    ev_add(now, FAT_EV_IN, bit, val & 1u);
}

static void apply_out(uint32_t mask, uint32_t value, int64_t now)
{
    uint32_t newv = (S.out_mask & ~mask) | (value & mask);
    uint32_t diff = newv ^ S.out_mask;
    for (uint32_t b = 0; b < FAT_NBITS; b++) {
        if (diff & (1u << b)) {
            S.out_ts_ns[b] = now;
            ev_add(now, FAT_EV_OUT, b, (newv >> b) & 1u);
        }
    }
    S.out_mask = newv;
}

static void trip_safe(void)
{
    int64_t now = fat_now_ns();
    apply_out((1u << FAT_NBITS) - 1u, S.safe_mask, now);
    S.trips++;
    S.last_trip_ns = now;
    ev_add(now, FAT_EV_TRIP, 0, S.trips);
    fat_trace_mark("FAT_SAFE_STATE_TRIPPED trips=%u wall_ns=%lld",
                   S.trips, (long long)now);
    printf("fatio: logic client gone -> outputs forced to safe state 0x%x (trip #%u)\n",
           S.safe_mask, S.trips);
    fflush(stdout);
}

/* ---- resource manager handlers ----------------------------------------- */
static int io_devctl(resmgr_context_t *ctp, io_devctl_t *msg, fat_ocb_t *ocb)
{
    int status = iofunc_devctl_default(ctp, msg, &ocb->hdr);
    if (status != _RESMGR_DEFAULT) return status;

    void    *data    = _DEVCTL_DATA(msg->i);
    int      is_out  = (ocb->hdr.attr == &attr_out);
    size_t   nbytes  = 0;
    int64_t  now     = fat_now_ns();

    switch (msg->i.dcmd) {
    case FAT_DCMD_SET_IN: {
        fat_setbit_t *sb = data;
        if (is_out) return EPERM;                      /* inputs: /dev/fat/in only */
        if ((size_t)msg->i.nbytes < sizeof *sb || sb->bit >= FAT_NBITS) return EINVAL;
        set_in(sb->bit, sb->value, now);
        break;
    }
    case FAT_DCMD_SET_OUT: {
        fat_setmask_t *sm = data;
        if (!is_out) return EPERM;                     /* outputs: /dev/fat/out only */
        if ((size_t)msg->i.nbytes < sizeof *sm) return EINVAL;
        ocb->is_logic = 1;
        S.logic_pid = ctp->info.pid;
        apply_out(sm->mask, sm->value, now);
        break;
    }
    case FAT_DCMD_SET_STATS: {
        fat_stats_t *st = data;
        if ((size_t)msg->i.nbytes < sizeof *st) return EINVAL;
        S.logic_scans = st->scans;
        S.logic_overruns = st->overruns;
        S.logic_late = st->late;
        S.logic_max_gap_ns = st->max_gap_ns;
        break;
    }
    case FAT_DCMD_GET_STATE: {
        S.now_ns = now;
        memcpy(data, &S, sizeof S);
        nbytes = sizeof S;
        break;
    }
    case FAT_DCMD_GET_EVENTS: {
        fat_events_t *e = data;
        uint32_t n = ring_n < FAT_EV_MAX ? ring_n : FAT_EV_MAX;
        e->count = n;
        e->total = ring_n;
        for (uint32_t i = 0; i < n; i++)
            e->ev[i] = ring[(ring_n - n + i) % RING];
        nbytes = sizeof *e;
        break;
    }
    case FAT_DCMD_RESET: {
        uint32_t safe = S.safe_mask, trips = S.trips;
        uint64_t scans = S.logic_scans; int32_t lpid = S.logic_pid;
        uint32_t ov = S.logic_overruns, late = S.logic_late; int64_t mg = S.logic_max_gap_ns;
        memset(&S, 0, sizeof S);
        S.safe_mask = safe; S.out_mask = safe; S.trips = trips;
        S.logic_scans = scans; S.logic_pid = lpid;
        S.logic_overruns = ov; S.logic_late = late; S.logic_max_gap_ns = mg;
        ring_n = 0;
        break;
    }
    default:
        return ENOTTY;
    }

    memset(&msg->o, 0, sizeof msg->o);
    msg->o.nbytes = nbytes;
    return _RESMGR_PTR(ctp, &msg->o, sizeof(msg->o) + nbytes);
}

/* Called by the framework when the last connection of an OCB goes away -
 * including when the owning process was killed. */
static int io_close_ocb(resmgr_context_t *ctp, void *reserved, fat_ocb_t *ocb)
{
    if (ocb->is_logic) trip_safe();
    return iofunc_close_ocb_default(ctp, reserved, &ocb->hdr);
}

int main(int argc, char **argv)
{
    int c;
    S.safe_mask = 0x4;                       /* default: Y2 (horn) on, rest off */
    while ((c = getopt(argc, argv, "s:v")) != -1) {
        if (c == 's') S.safe_mask = (uint32_t)strtoul(optarg, NULL, 0);
        else if (c == 'v') verbose = 1;
        else { fprintf(stderr, "usage: fatio [-s safe_mask_hex] [-v]\n"); return 2; }
    }
    S.out_mask = S.safe_mask;

    dispatch_t *dpp = dispatch_create();
    if (!dpp) { perror("dispatch_create"); return 1; }

    resmgr_attr_t rattr;
    memset(&rattr, 0, sizeof rattr);
    rattr.nparts_max   = 1;
    rattr.msg_max_size = 4096;

    iofunc_func_init(_RESMGR_CONNECT_NFUNCS, &connect_funcs,
                     _RESMGR_IO_NFUNCS, &io_funcs);
    io_funcs.devctl    = io_devctl;
    io_funcs.close_ocb = io_close_ocb;

    memset(&fat_mount, 0, sizeof fat_mount);
    fat_mount.funcs = &ocb_funcs;

    iofunc_attr_init(&attr_in,  S_IFCHR | 0666, NULL, NULL);
    iofunc_attr_init(&attr_out, S_IFCHR | 0666, NULL, NULL);
    attr_in.mount  = &fat_mount;
    attr_out.mount = &fat_mount;

    if (resmgr_attach(dpp, &rattr, FAT_DEV_IN, _FTYPE_ANY, 0,
                      &connect_funcs, &io_funcs, &attr_in) == -1 ||
        resmgr_attach(dpp, &rattr, FAT_DEV_OUT, _FTYPE_ANY, 0,
                      &connect_funcs, &io_funcs, &attr_out) == -1) {
        perror("resmgr_attach");
        return 1;
    }

    printf("fatio: ready (%s, %s), safe mask 0x%x\n", FAT_DEV_IN, FAT_DEV_OUT, S.safe_mask);
    fflush(stdout);

    dispatch_context_t *ctp = dispatch_context_alloc(dpp);
    for (;;) {
        ctp = dispatch_block(ctp);
        if (!ctp) { perror("dispatch_block"); return 1; }
        dispatch_handler(ctp);
    }
}
