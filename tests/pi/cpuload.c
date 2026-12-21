/* cpuload [SECONDS]: busy percentage of each CPU over the interval, from host_processor_info().
 * With x86spin running it shows which CPU Rosetta 2 threads are bound to (malum_rosetta_cpu).
 * Build: clang -O2 -arch arm64 cpuload.c -o cpuload */
#include <mach/mach.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

static int sample(processor_cpu_load_info_t *out, natural_t *n) {
    mach_msg_type_number_t cnt;
    processor_info_array_t info;
    if (host_processor_info(mach_host_self(), PROCESSOR_CPU_LOAD_INFO, n, &info, &cnt) != KERN_SUCCESS)
        return -1;
    *out = (processor_cpu_load_info_t)info;
    return 0;
}

int main(int argc, char **argv) {
    int secs = argc > 1 ? atoi(argv[1]) : 3;
    processor_cpu_load_info_t a, b;
    natural_t n, m;
    if (sample(&a, &n)) return 1;
    sleep((unsigned)secs);
    if (sample(&b, &m) || m != n) return 1;
    for (natural_t i = 0; i < n; i++) {
        unsigned long busy = 0, tot = 0;
        for (int s = 0; s < CPU_STATE_MAX; s++) {
            unsigned long d = b[i].cpu_ticks[s] - a[i].cpu_ticks[s];
            tot += d;
            if (s != CPU_STATE_IDLE) busy += d;
        }
        printf("cpu%u %3lu%%%s", i, tot ? busy * 100 / tot : 0, i + 1 < n ? "  " : "\n");
    }
    return 0;
}
