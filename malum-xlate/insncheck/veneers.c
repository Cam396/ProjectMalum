/* SPDX-License-Identifier: MIT
 *
 * veneers: CFINV and RMIF in memory that the program can write to, as a translator of x86 code leaves them there. The kernel
 * replaces each by a branch to a few instructions of its own (malum-kext/flagm_veneers.cpp). Checks the flags for each
 * input, from eight threads that meet new instructions at the same time, and in a child after fork(); prints what one costs.
 *
 *     cc -O2 -o veneers veneers.c && ./veneers */
#include <libkern/OSCacheControl.h>
#include <mach/mach_time.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

enum { FUNCTIONS = 20000, WORDS = 8, THREADS = 8 };
typedef uint64_t (*function)(uint64_t x, uint64_t flags); /* the flags after it */
static uint32_t *code;
static atomic_int wrong, ready;

static const uint32_t forms[] = {
    0xd500401f, /* cfinv */
    0xba00040f, /* rmif x0, #0, #15 */
    0xba000409, /* rmif x0, #0, #9 */
    0xba010402, /* rmif x0, #2, #2 */
};
enum { FORMS = sizeof(forms) / sizeof(*forms) };

static uint64_t expected(unsigned form, uint64_t x, uint64_t flags) {
    static const unsigned mask[] = {0, 15, 9, 2}, shift[] = {0, 0, 0, 2};
    if (form == 0) return flags ^ (1u << 29);
    const uint64_t turned = shift[form] ? x >> shift[form] | x << (64 - shift[form]) : x;
    return ((flags >> 28 & ~(uint64_t)mask[form]) | (turned & mask[form])) << 28;
}

static void write_code(void) {
    pthread_jit_write_protect_np(0);
    for (int i = 0; i < FUNCTIONS; i++) {
        uint32_t *at = code + i * WORDS;
        at[0] = 0xd51b4201; /* msr nzcv, x1 */
        at[1] = forms[i % FORMS];
        at[2] = 0xd53b4200; /* mrs x0, nzcv */
        at[3] = 0xd65f03c0; /* ret */
    }
    sys_icache_invalidate(code, FUNCTIONS * WORDS * 4);
    pthread_jit_write_protect_np(1);
}

static void check(int from, int step) {
    uint64_t x = 0x9e3779b97f4a7c15u + (uint64_t)from;
    for (int n = 0; n < FUNCTIONS; n++) {
        const int i = (from + n * step) % FUNCTIONS;
        x = x * 6364136223846793005u + 1442695040888963407u;
        for (uint64_t flags = 0; flags < 16; flags++)
            if (((function)(code + i * WORDS))(x, flags << 28) != expected(i % FORMS, x, flags << 28))
                wrong++;
    }
}

static void *thread(void *number) {
    ready++;
    while (ready < THREADS) {
    }
    check((int)(long)number % 2, 1); /* all at the same instructions */
    return 0;
}

static double seconds(void) {
    static mach_timebase_info_data_t base;
    if (!base.denom) mach_timebase_info(&base);
    return (double)mach_absolute_time() * base.numer / base.denom * 1e-9;
}

int main(void) {
    code = mmap(0, FUNCTIONS * WORDS * 4, PROT_READ | PROT_WRITE | PROT_EXEC,
                MAP_ANON | MAP_PRIVATE | MAP_JIT, -1, 0);
    if (code == MAP_FAILED) return perror("mmap"), 2;
    write_code();
    pthread_t threads[THREADS];
    const double start = seconds();
    for (long i = 0; i < THREADS; i++)
        pthread_create(threads + i, 0, thread, (void *)i);
    for (int i = 0; i < THREADS; i++)
        pthread_join(threads[i], 0);
    printf("%d instructions first met by %d threads: %.0f ms, %d wrong\n", FUNCTIONS, THREADS,
           (seconds() - start) * 1e3, wrong);
    for (int form = 0; form < FORMS; form++) {
        uint64_t sum = 0;
        const double then = seconds();
        for (int i = 0; i < 2000000; i++)
            sum += ((function)(code + form * WORDS))(sum, sum & 0xf0000000);
        printf("form %d: %.1f ns a call\n", form, (seconds() - then) / 2000000 * 1e9);
    }
    fflush(stdout);
    const pid_t child = fork();
    if (child == 0) {
        check(1, 7);
        write_code(); /* new ones, in the child's own copy */
        check(2, 3);
        _exit(wrong != 0);
    }
    int status = 0;
    waitpid(child, &status, 0);
    check(0, 3);
    printf("child: %s\n", WIFEXITED(status) && !WEXITSTATUS(status) ? "ok" : "WRONG");
    const int bad = wrong || status;
    printf("%s\n", bad ? "WRONG" : "all good");
    return bad;
}
