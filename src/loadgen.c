/* loadgen.c - CPU hogs at a chosen SCHED_FIFO priority (the "disturbance").
 *
 * A FIFO thread that never blocks starves every thread of lower or equal
 * priority on its CPU. By default one hog is started per CPU so that the
 * logic process cannot simply migrate away from the load.
 *
 * Usage: loadgen [-n threads] [-p prio] [-t seconds]
 *   -n 0 (default) = one thread per CPU.  Self-terminates after -t seconds
 *   (default 90) as a safety net; the main thread runs at prio 62 so it can
 *   always wake up and exit.  Keep -p <= 55 so the test runner (60) survives.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sched.h>
#include <pthread.h>
#include <sys/syspage.h>

static void *hog(void *arg)
{
    volatile unsigned long x = 0;
    (void)arg;
    for (;;) x++;
    return NULL;
}

int main(int argc, char **argv)
{
    int n = 0, prio = 10, secs = 90, c;
    while ((c = getopt(argc, argv, "n:p:t:")) != -1) {
        if (c == 'n') n = atoi(optarg);
        else if (c == 'p') prio = atoi(optarg);
        else if (c == 't') secs = atoi(optarg);
        else { fprintf(stderr, "usage: loadgen [-n threads] [-p prio] [-t secs]\n"); return 2; }
    }
    if (n <= 0) n = _syspage_ptr->num_cpu > 0 ? (int)_syspage_ptr->num_cpu : 1;   /* one hog per CPU */
    if (prio > 55) prio = 55;
    if (prio < 1) prio = 1;

    struct sched_param sp;
    memset(&sp, 0, sizeof sp);
    sp.sched_priority = 62;
    pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);

    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setinheritsched(&at, PTHREAD_EXPLICIT_SCHED);
    pthread_attr_setschedpolicy(&at, SCHED_FIFO);
    sp.sched_priority = prio;
    pthread_attr_setschedparam(&at, &sp);

    for (int i = 0; i < n; i++) {
        pthread_t t;
        int rc = pthread_create(&t, &at, hog, NULL);
        if (rc) { fprintf(stderr, "loadgen: pthread_create: %d\n", rc); return 1; }
    }
    printf("loadgen: %d hog thread(s) at SCHED_FIFO prio %d for up to %d s\n", n, prio, secs);
    fflush(stdout);
    sleep((unsigned)secs);
    return 0;
}
