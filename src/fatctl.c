/* fatctl.c - command line client for fatio (poke the simulated field I/O).
 *
 *   fatctl state             show inputs, outputs, trips, logic statistics
 *   fatctl in  <bit> <0|1>   set simulated input Xn
 *   fatctl out <bit> <0|1>   drive output Yn (becomes a "logic" client:
 *                            exiting trips the safe state - try it!)
 *   fatctl events            last driver events with timestamps
 *   fatctl reset             clear inputs / events, outputs -> safe state
 *   fatctl watch             live mimic, refreshed 10x per second
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include "fat_proto.h"

static const char *XN[FAT_NBITS] = { "HH_LEVEL", "ESTOP", "LOW_LEVEL", "OVERLOAD", "START_CMD" };
static const char *YN[FAT_NBITS] = { "PUMP_RUN", "INLET_VALVE", "HORN", "TRIP_LAMP" };

static int get_state(int fd, fat_state_t *s)
{
    return devctl(fd, FAT_DCMD_GET_STATE, s, sizeof *s, NULL);
}

static void print_state(const fat_state_t *s, int clear)
{
    if (clear) printf("\033[H\033[J");
    printf("QNX-FAT driver state\n");
    printf("  inputs  :");
    for (int i = 0; i < 6; i++)
        printf("  X%d %-9s %s", i, XN[i] ? XN[i] : "-", (s->in_mask >> i) & 1 ? "[ON ]" : "[off]");
    printf("\n  outputs :");
    for (int i = 0; i < 4; i++)
        printf("  Y%d %-12s %s", i, YN[i] ? YN[i] : "-", (s->out_mask >> i) & 1 ? "[ON ]" : "[off]");
    printf("\n  in=0x%04x out=0x%04x safe=0x%04x trips=%u\n", s->in_mask, s->out_mask, s->safe_mask, s->trips);
    printf("  logic   : pid=%d scans=%llu overruns=%u late=%u max_gap=%.2f ms\n",
           s->logic_pid, (unsigned long long)s->logic_scans, s->logic_overruns,
           s->logic_late, s->logic_max_gap_ns / 1e6);
    fflush(stdout);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        fprintf(stderr, "usage: fatctl state|watch|events|reset|in <bit> <0|1>|out <bit> <0|1>\n");
        return 2;
    }
    const char *cmd = argv[1];
    int is_out = !strcmp(cmd, "out");
    int fd = open(is_out ? FAT_DEV_OUT : FAT_DEV_IN, O_RDWR);
    if (fd < 0) { perror("open /dev/fat (is fatio running?)"); return 1; }

    if (!strcmp(cmd, "state")) {
        fat_state_t s;
        if (get_state(fd, &s)) { perror("devctl"); return 1; }
        print_state(&s, 0);
    } else if (!strcmp(cmd, "watch")) {
        for (;;) {
            fat_state_t s;
            if (get_state(fd, &s)) { perror("devctl"); return 1; }
            print_state(&s, 1);
            struct timespec ts = { 0, 100 * 1000 * 1000 };
            nanosleep(&ts, NULL);
        }
    } else if (!strcmp(cmd, "in") && argc == 4) {
        fat_setbit_t sb = { (uint32_t)atoi(argv[2]), (uint32_t)atoi(argv[3]) };
        int rc = devctl(fd, FAT_DCMD_SET_IN, &sb, sizeof sb, NULL);
        if (rc) { fprintf(stderr, "devctl: %s\n", strerror(rc)); return 1; }
        printf("X%u = %u\n", sb.bit, sb.value);
    } else if (is_out && argc == 4) {
        fat_setmask_t sm = { 1u << atoi(argv[2]), (uint32_t)atoi(argv[3]) << atoi(argv[2]) };
        int rc = devctl(fd, FAT_DCMD_SET_OUT, &sm, sizeof sm, NULL);
        if (rc) { fprintf(stderr, "devctl: %s\n", strerror(rc)); return 1; }
        printf("Y%s = %s  (fatctl now owns the output; exiting trips the safe state)\n", argv[2], argv[3]);
    } else if (!strcmp(cmd, "events")) {
        fat_events_t e;
        if (devctl(fd, FAT_DCMD_GET_EVENTS, &e, sizeof e, NULL)) { perror("devctl"); return 1; }
        printf("%u events (showing last %u)\n", e.total, e.count);
        for (uint32_t i = 0; i < e.count; i++) {
            const char *k = e.ev[i].kind == FAT_EV_IN ? "IN " : e.ev[i].kind == FAT_EV_OUT ? "OUT" : "TRIP";
            printf("  %14lld ns  %-4s bit=%u value=%u\n", (long long)e.ev[i].ts_ns, k, e.ev[i].bit, e.ev[i].value);
        }
    } else if (!strcmp(cmd, "reset")) {
        int dummy = 0;
        int rc = devctl(fd, FAT_DCMD_RESET, &dummy, sizeof dummy, NULL);
        if (rc) { fprintf(stderr, "devctl: %s\n", strerror(rc)); return 1; }
        printf("reset done\n");
    } else {
        fprintf(stderr, "bad command\n");
        return 2;
    }
    return 0;
}
