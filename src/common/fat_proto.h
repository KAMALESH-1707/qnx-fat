/* fat_proto.h - protocol shared by fatio (driver), logicd, fatrun and fatctl.
 *
 * Everything here is QNX Neutrino 8.0 specific:
 *   - devctl() command encoding (__DIOT / __DIOF) towards a resource manager
 *   - ClockCycles() based timestamps (system-wide cycle counter -> ns)
 *   - TraceEvent() user markers inserted into the kernel event stream
 */
#ifndef FAT_PROTO_H
#define FAT_PROTO_H

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <errno.h>
#include <sched.h>
#include <spawn.h>
#include <sys/types.h>
#include <sys/neutrino.h>
#include <sys/syspage.h>
#include <sys/trace.h>
#include <devctl.h>

#define FAT_NBITS   16                 /* X0..X15 inputs, Y0..Y15 outputs */
#define FAT_DEV_IN  "/dev/fat/in"
#define FAT_DEV_OUT "/dev/fat/out"
#define FAT_EV_MAX  32                 /* events returned per GET_EVENTS */

enum { FAT_EV_IN = 1, FAT_EV_OUT = 2, FAT_EV_TRIP = 3 };

/* set one input bit */
typedef struct { uint32_t bit;  uint32_t value; } fat_setbit_t;
/* masked write of the output word (used only by the logic process) */
typedef struct { uint32_t mask; uint32_t value; } fat_setmask_t;
/* scan statistics pushed by logicd into the driver */
typedef struct {
    uint64_t scans;
    uint32_t overruns;
    uint32_t late;
    int64_t  max_gap_ns;
    int32_t  pid;
    int32_t  pad;
} fat_stats_t;

/* complete driver state; all timestamps are taken INSIDE fatio */
typedef struct {
    int64_t  in_ts_ns[FAT_NBITS];      /* time of last change of each input  */
    int64_t  out_ts_ns[FAT_NBITS];     /* time of last change of each output */
    int64_t  last_trip_ns;             /* time the safe state was last forced */
    int64_t  now_ns;                   /* driver clock when state was read    */
    int64_t  logic_max_gap_ns;
    uint64_t logic_scans;
    uint32_t in_mask, out_mask, safe_mask, trips;
    uint32_t logic_overruns, logic_late;
    int32_t  logic_pid, pad;
} fat_state_t;

typedef struct {
    int64_t  ts_ns;
    uint32_t kind, bit, value, pad;
} fat_event_t;

typedef struct {
    uint32_t    count;                 /* valid entries in ev[] (oldest first) */
    uint32_t    total;                 /* events seen since start               */
    fat_event_t ev[FAT_EV_MAX];
} fat_events_t;

#define FAT_DCMD_SET_IN     __DIOT (_DCMD_MISC, 0x40, fat_setbit_t)
#define FAT_DCMD_SET_OUT    __DIOT (_DCMD_MISC, 0x41, fat_setmask_t)
#define FAT_DCMD_GET_STATE  __DIOF (_DCMD_MISC, 0x42, fat_state_t)
#define FAT_DCMD_GET_EVENTS __DIOF (_DCMD_MISC, 0x43, fat_events_t)
#define FAT_DCMD_SET_STATS  __DIOT (_DCMD_MISC, 0x44, fat_stats_t)
#define FAT_DCMD_RESET      __DIOT (_DCMD_MISC, 0x45, int)

/* ---- time: ClockCycles() -> nanoseconds -------------------------------- */
static inline int64_t fat_cycles_to_ns(uint64_t c)
{
    uint64_t cps = SYSPAGE_ENTRY(qtime)->cycles_per_sec;
    return (int64_t)((c / cps) * 1000000000ULL + ((c % cps) * 1000000000ULL) / cps);
}

static inline int64_t fat_now_ns(void)
{
#ifdef FAT_USE_CLOCKTIME   /* fallback if cycle counters are not synchronised */
    uint64_t t;
    ClockTime(CLOCK_MONOTONIC, NULL, &t);
    return (int64_t)t;
#else
    return fat_cycles_to_ns(ClockCycles());
#endif
}

/* ---- kernel trace markers (flight recorder) ----------------------------- */
#ifndef _NTO_TRACE_USERFIRST
#define _NTO_TRACE_USERFIRST 0
#endif

/* Inserts a user string event into the kernel event stream. Build with
 * -DFAT_NO_TRACE to compile it out. Errors are ignored on purpose: tracing is
 * a diagnostic aid and must never change test behaviour. */
static inline void fat_trace_mark(const char *fmt, ...)
{
#ifndef FAT_NO_TRACE
    char buf[120];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    TraceEvent(_NTO_TRACE_INSERTUSRSTREVENT, _NTO_TRACE_USERFIRST, buf);
#else
    (void)fmt;
#endif
}

/* ---- shared-memory scratch dir (traces, pidin snapshot, logs) -------- */
/* /dev/shmem is QNX's RAM filesystem. FAT_SHMEM overrides it (used by the
 * Linux emulation harness in sim/, where the equivalent is /dev/shm). */
static inline const char *fat_shmem(void)
{
    const char *d = getenv("FAT_SHMEM");
    return (d && *d) ? d : "/dev/shmem";
}

/* ---- process creation: posix_spawn with an explicit SCHED_FIFO priority -
 * prio <= 0: inherit the caller's scheduling. If the explicit priority is
 * refused, retry with inherited scheduling so the tool still works.
 * Returns the pid, or -1 with errno set. */
extern char **environ;
static inline pid_t fat_spawn(const char *file, char *const argv[], int prio, int use_path)
{
    pid_t pid = -1;
    int rc = -1;
    if (prio > 0) {
        posix_spawnattr_t a;
        struct sched_param sp;
        memset(&sp, 0, sizeof sp);
        sp.sched_priority = prio;
        posix_spawnattr_init(&a);
        posix_spawnattr_setflags(&a, POSIX_SPAWN_SETSCHEDULER);
        posix_spawnattr_setschedpolicy(&a, SCHED_FIFO);
        posix_spawnattr_setschedparam(&a, &sp);
        rc = use_path ? posix_spawnp(&pid, file, NULL, &a, argv, environ)
                      : posix_spawn(&pid, file, NULL, &a, argv, environ);
        posix_spawnattr_destroy(&a);
        if (rc == 0) return pid;
        if (rc == ENOENT) { errno = rc; return -1; }
    }
    rc = use_path ? posix_spawnp(&pid, file, NULL, NULL, argv, environ)
                  : posix_spawn(&pid, file, NULL, NULL, argv, environ);
    if (rc != 0) { errno = rc; return -1; }
    return pid;
}

#endif /* FAT_PROTO_H */
