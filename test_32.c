#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/time.h>
#include <time.h>

static int64_t ts_ns(const struct timespec *ts) {
    return (int64_t)ts->tv_sec * 1000000000LL + (int64_t)ts->tv_nsec;
}

int main(void) {
    struct timespec m0, m1, b0, b1, slp;
    struct timeval tv0, tv1;
    volatile int i;

    if (clock_gettime(CLOCK_MONOTONIC, &m0) != 0) {
        printf("ERR mono0 errno=%d\n", errno);
        return 1;
    }
    clock_gettime(CLOCK_BOOTTIME, &b0);
    gettimeofday(&tv0, NULL);

    /* Sleep 200ms in 5 x 40ms TIMER_ABSTIME steps (tests 32-bit clock_gettime + clock_nanosleep ABSTIME) */
    for (i = 0; i < 5; i++) {
        clock_gettime(CLOCK_MONOTONIC, &slp);
        slp.tv_nsec += 40000000L;
        if (slp.tv_nsec >= 1000000000L) {
            slp.tv_sec += 1;
            slp.tv_nsec -= 1000000000L;
        }
        int r = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &slp, NULL);
        if (r != 0 && r != EINTR) {
            printf("ERR nanosleep=%d\n", r);
            return 2;
        }
    }

    clock_gettime(CLOCK_MONOTONIC, &m1);
    clock_gettime(CLOCK_BOOTTIME, &b1);
    gettimeofday(&tv1, NULL);

    double dm_ms = (double)(ts_ns(&m1) - ts_ns(&m0)) / 1e6;
    double db_ms = (double)(ts_ns(&b1) - ts_ns(&b0)) / 1e6;
    double dtv_ms = ((double)(tv1.tv_sec - tv0.tv_sec) * 1e3) +
                    ((double)(tv1.tv_usec - tv0.tv_usec) / 1e3);
    printf("TEST32_OK dm=%.2fms db=%.2fms dtv=%.2fms\n", dm_ms, db_ms, dtv_ms);
    return 0;
}
