/* supervisor.c - restarts the logic process when it dies.
 *
 * Usage: supervisor [-n max_restarts] [-d delay_ms] -- <program> [args...]
 *
 * This is the user-space half of the fault-isolation story: fatio forces the
 * outputs safe the instant the logic dies; the supervisor brings the logic
 * back; the logic re-asserts its outputs on its next scan. Every event is
 * logged to stdout and <FAT_SHMEM or /dev/shmem>/supervisor.log.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <unistd.h>
#include <signal.h>
#include <time.h>
#include <sys/wait.h>
#include "fat_proto.h"

static volatile sig_atomic_t stop_flag;
static void on_term(int s) { (void)s; stop_flag = 1; }

static void logf_(const char *fmt, ...)
{
    char buf[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    printf("supervisor: %s\n", buf);
    fflush(stdout);
    char path[160];
    snprintf(path, sizeof path, "%s/supervisor.log", fat_shmem());
    FILE *f = fopen(path, "a");
    if (f) { fprintf(f, "%lld %s\n", (long long)fat_now_ns(), buf); fclose(f); }
}

int main(int argc, char **argv)
{
    int max_restarts = 100, delay_ms = 20, i, c;
    char **child = NULL;

    for (i = 1; i < argc; i++)
        if (!strcmp(argv[i], "--")) { child = &argv[i + 1]; argv[i] = NULL; argc = i; break; }
    while ((c = getopt(argc, argv, "n:d:")) != -1) {
        if (c == 'n') max_restarts = atoi(optarg);
        else if (c == 'd') delay_ms = atoi(optarg);
    }
    if (!child || !child[0]) {
        fprintf(stderr, "usage: supervisor [-n max] [-d ms] -- program [args]\n");
        return 2;
    }
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);

    int restarts = 0;
    while (!stop_flag) {
        int64_t t_spawn = fat_now_ns();
        pid_t pid = fat_spawn(child[0], child, 0, 1);
        if (pid < 0) { logf_("spawn %s failed: %s", child[0], strerror(errno)); sleep(1); continue; }
        logf_("started %s pid=%d (restart #%d)", child[0], (int)pid, restarts);

        int status = 0;
        pid_t r;
        while ((r = waitpid(pid, &status, 0)) < 0 && errno == EINTR && !stop_flag) { }
        if (stop_flag) { kill(pid, SIGTERM); waitpid(pid, &status, 0); break; }

        int64_t t_exit = fat_now_ns();
        logf_("child pid=%d exited status=0x%x after %.1f ms", (int)pid, status,
              (t_exit - t_spawn) / 1e6);
        if (++restarts > max_restarts) { logf_("restart limit reached"); break; }
        struct timespec ts = { delay_ms / 1000, (delay_ms % 1000) * 1000000L };
        nanosleep(&ts, NULL);
        logf_("respawning %.1f ms after exit was detected", (fat_now_ns() - t_exit) / 1e6);
    }
    return 0;
}
