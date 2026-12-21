/* x86spin [SECONDS] [THREADS]: busy x86_64 threads for cpuload to find. Runs under Rosetta 2.
 * Build: clang -O1 -arch x86_64 x86spin.c -o x86spin */
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static double g_secs;

static void *spin(void *arg) {
    volatile uint64_t x = (uint64_t)(uintptr_t)arg + 1u;
    struct timespec t0, t;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (;;) {
        for (int i = 0; i < 100000; i++)
            x = x * 6364136223846793005ULL + (x > 12345u ? 1442695040888963407ULL : 7u);
        clock_gettime(CLOCK_MONOTONIC, &t);
        if ((t.tv_sec - t0.tv_sec) + (t.tv_nsec - t0.tv_nsec) / 1e9 >= g_secs) break;
    }
    return (void *)(uintptr_t)x;
}

int main(int argc, char **argv) {
    g_secs = argc > 1 ? atof(argv[1]) : 5.0;
    int n = argc > 2 ? atoi(argv[2]) : 1;
    pthread_t th[16];
    if (n < 1 || n > 16) return 1;
    for (int i = 0; i < n; i++)
        pthread_create(&th[i], NULL, spin, (void *)(uintptr_t)i);
    uint64_t sum = 0;
    for (int i = 0; i < n; i++) {
        void *r;
        pthread_join(th[i], &r);
        sum ^= (uint64_t)(uintptr_t)r;
    }
    printf("x86spin %d threads done %016llx\n", n, (unsigned long long)sum);
    return 0;
}
