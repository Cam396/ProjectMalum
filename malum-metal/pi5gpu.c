/* pi5gpu — Native macOS ARM64 Raspberry Pi 5 VideoCore VII (V3D 7.1) GPU,
 * Overclocking, Thermal Telemetry & Hardware Benchmark Utility.
 *
 * Talks directly to IOService:/IOResources/RavynV3DAccelerator via
 * IOAccelV3DUserClient (selectors 0..7 + zero-copy BO mapping).
 */
#include <stddef.h>
#include <stdint.h>

typedef int kern_return_t;
typedef uint32_t mach_port_t;
typedef mach_port_t task_port_t;
typedef mach_port_t io_object_t;
typedef io_object_t io_service_t;
typedef io_object_t io_connect_t;
typedef uint64_t mach_vm_address_t;
typedef uint64_t mach_vm_size_t;
typedef void *CFMutableDictionaryRef;
typedef void *pthread_t;
typedef struct { uint32_t numer; uint32_t denom; } mach_timebase_info_data_t;

#define KERN_SUCCESS 0
#define IO_OBJECT_NULL ((io_object_t)0)
#define kIOMapAnywhere 0x00000001u

extern void *__stderrp;
#define stderr __stderrp
extern int printf(const char *fmt, ...);
extern int fprintf(void *stream, const char *fmt, ...);
extern int strcmp(const char *a, const char *b);
extern int atoi(const char *s);
extern void *memset(void *p, int c, size_t n);
extern mach_port_t mach_task_self_;
#define mach_task_self() mach_task_self_
extern uint64_t mach_absolute_time(void);
extern kern_return_t mach_timebase_info(mach_timebase_info_data_t *info);
extern int pthread_create(pthread_t *th, const void *attr, void *(*fn)(void *), void *arg);
extern int pthread_join(pthread_t th, void **ret);

extern const mach_port_t kIOMasterPortDefault;
extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern io_service_t IOServiceGetMatchingService(mach_port_t masterPort, CFMutableDictionaryRef matching);
extern kern_return_t IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type, io_connect_t *connect);
extern kern_return_t IOServiceClose(io_connect_t connect);
extern kern_return_t IOObjectRelease(io_object_t object);
extern kern_return_t IOConnectCallMethod(io_connect_t conn, uint32_t sel,
    const uint64_t *in, uint32_t inCnt, const void *inStruct, size_t inStructCnt,
    uint64_t *out, uint32_t *outCnt, void *outStruct, size_t *outStructCnt);
extern kern_return_t IOConnectCallStructMethod(io_connect_t conn, uint32_t sel,
    const void *inStruct, size_t inStructCnt, void *outStruct, size_t *outStructCnt);
extern kern_return_t IOConnectCallScalarMethod(io_connect_t conn, uint32_t sel,
    const uint64_t *in, uint32_t inCnt, uint64_t *out, uint32_t *outCnt);
extern kern_return_t IOConnectMapMemory64(io_connect_t conn, uint32_t memoryType,
    task_port_t intoTask, mach_vm_address_t *atAddress, mach_vm_size_t *ofSize, uint32_t options);

struct RavynV3dInfoOut {
    uint32_t hubIdent0, hubIdent1, hubIdent2, hubIdent3;
    uint32_t coreIdent0, coreIdent1, coreIdent2;
    uint32_t ver, iprev, totalQpus, vaWidth, paWidth, boardRev;
    uint32_t armCurHz, armMeasHz, armMaxHz;
    uint32_t v3dCurHz, v3dMeasHz, v3dMaxHz;
    uint32_t tempMilliC, throttled;
    uint32_t selfTestPass, selfTestMBps;
    uint32_t csdSelfTestPass, csdGflopsX10;
    uint32_t fbBlitAvgUs;
    uint64_t fbBlits, tfuJobs, clJobs, csdJobs;
};

struct V3dTfuJobReq {
    uint32_t icfg, iia, iis, ica, iua, ioa, ios, ioc;
    uint32_t coef[4];
};

struct V3dCsdJobReq {
    uint32_t cfg[7];
    uint32_t cfg7;
};

static double now_sec(void) {
    static mach_timebase_info_data_t tb = {0, 0};
    if (!tb.denom) mach_timebase_info(&tb);
    uint64_t t = mach_absolute_time();
    return (double)t * (double)tb.numer / ((double)tb.denom * 1e9);
}

static io_connect_t open_v3d(void) {
    io_service_t svc = IOServiceGetMatchingService(kIOMasterPortDefault,
                                                   IOServiceMatching("RavynV3DAccelerator"));
    if (!svc) {
        fprintf(stderr, "error: RavynV3DAccelerator not found in IORegistry\n");
        return IO_OBJECT_NULL;
    }
    io_connect_t conn = IO_OBJECT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "error: IOServiceOpen(RavynV3DAccelerator) failed: 0x%x\n", kr);
        return IO_OBJECT_NULL;
    }
    return conn;
}

static int get_info(io_connect_t conn, struct RavynV3dInfoOut *out) {
    size_t outSz = sizeof(*out);
    memset(out, 0, outSz);
    kern_return_t kr = IOConnectCallStructMethod(conn, 0, NULL, 0, out, &outSz);
    return kr == KERN_SUCCESS ? 0 : -1;
}

static void print_info(const struct RavynV3dInfoOut *in) {
    printf("=== Raspberry Pi 5 (BCM2712) + VideoCore VII (V3D %u.%u.%u) ===\n",
           in->ver / 10, in->ver % 10, in->iprev);
    printf("  Board Rev       : 0x%06x\n", in->boardRev);
    printf("  GPU Silicon     : HUB_ID0=0x%08x  QPUs=%u (%u SIMD16 FP32 lanes)  MMU=%u-bit VA/%u-bit PA\n",
           in->hubIdent0, in->totalQpus, in->totalQpus * 16, in->vaWidth, in->paWidth);
    printf("  ARM CPU Clock   : %u MHz (measured %u MHz, ceiling %u MHz)\n",
           in->armCurHz / 1000000, in->armMeasHz / 1000000, in->armMaxHz / 1000000);
    printf("  V3D GPU Clock   : %u MHz (measured %u MHz, ceiling %u MHz)\n",
           in->v3dCurHz / 1000000, in->v3dMeasHz / 1000000, in->v3dMaxHz / 1000000);
    printf("  Die Temperature : %u.%u C  (throttled=0x%x)\n",
           in->tempMilliC / 1000, (in->tempMilliC % 1000) / 100, in->throttled);
    printf("  Boot Self-Tests : TFU=%s (%u MB/s R+W) | 16-QPU CSD=%s (%u.%u GFLOPS)\n",
           in->selfTestPass ? "PASS" : "FAIL", in->selfTestMBps,
           in->csdSelfTestPass ? "PASS" : "FAIL",
           in->csdGflopsX10 / 10, in->csdGflopsX10 % 10);
    printf("  HW Scanout      : %llu WindowServer frames via V3D TFU (avg %u us/frame)\n",
           in->fbBlits, in->fbBlitAvgUs);
    printf("  Job Totals      : TFU=%llu  CL=%llu  CSD=%llu\n",
           in->tfuJobs, in->clJobs, in->csdJobs);
}

/* 4-core NEON FP32 FMA CPU benchmark thread */
struct CpuBenchArg {
    uint64_t iters;
    float sink;
};

static void *cpu_fma_worker(void *p) {
    struct CpuBenchArg *a = (struct CpuBenchArg *)p;
    typedef float v4f __attribute__((vector_size(16)));
    v4f v0 = {1.0001f, 1.0002f, 1.0003f, 1.0004f};
    v4f v1 = {0.9999f, 0.9998f, 0.9997f, 0.9996f};
    v4f v2 = {1.0005f, 1.0006f, 1.0007f, 1.0008f};
    v4f v3 = {0.9995f, 0.9994f, 0.9993f, 0.9992f};
    v4f m  = {1.000001f, 1.000001f, 1.000001f, 1.000001f};
    v4f c  = {0.000001f, 0.000001f, 0.000001f, 0.000001f};
    for (uint64_t i = 0; i < a->iters; ++i) {
        v0 = v0 * m + c;
        v1 = v1 * m + c;
        v2 = v2 * m + c;
        v3 = v3 * m + c;
    }
    v4f s = v0 + v1 + v2 + v3;
    a->sink = s[0] + s[1] + s[2] + s[3];
    return NULL;
}

static int run_bench(io_connect_t conn) {
    struct RavynV3dInfoOut info;
    if (get_info(conn, &info) != 0) return 1;
    print_info(&info);
    printf("\n--- Running Hardware Benchmarks ---\n");

    /* 1. 4-Core Cortex-A76 NEON FP32 FMA */
    {
        const int nthr = 4;
        const uint64_t iters = 25000000ULL; /* 4 vec * 4 lanes * 2 FLOP = 32 FLOPs/iter -> 3.2 GFLOPs total */
        pthread_t th[4];
        struct CpuBenchArg args[4];
        double t0 = now_sec();
        for (int i = 0; i < nthr; ++i) {
            args[i].iters = iters;
            pthread_create(&th[i], NULL, cpu_fma_worker, &args[i]);
        }
        float sink = 0;
        for (int i = 0; i < nthr; ++i) {
            pthread_join(th[i], NULL);
            sink += args[i].sink;
        }
        double dt = now_sec() - t0;
        double gflops = (double)(nthr * iters * 32ULL) / (dt * 1e9);
        printf("[CPU 4x Cortex-A76 NEON FP32] 3.20 GFLOP in %.3f s -> %.2f GFLOPS (chk=%.2f)\n",
               dt, gflops, sink);
    }

    /* 2. V3D 7.1 Hardware TFU 1024x768 BGRA8888 2D Blit (120 frames = 720 MiB R+W) */
    {
        const uint32_t W = 1024, H = 768, BYTES = W * H * 4;
        uint64_t in1 = BYTES, out3[3] = {0, 0, 0};
        uint32_t outCnt = 3;
        kern_return_t kr1 = IOConnectCallScalarMethod(conn, 2, &in1, 1, out3, &outCnt);
        uint32_t srcH = (uint32_t)out3[0], srcVa = (uint32_t)out3[1];
        outCnt = 3;
        kern_return_t kr2 = IOConnectCallScalarMethod(conn, 2, &in1, 1, out3, &outCnt);
        uint32_t dstH = (uint32_t)out3[0], dstVa = (uint32_t)out3[1];
        if (kr1 == KERN_SUCCESS && kr2 == KERN_SUCCESS) {
            mach_vm_address_t srcMap = 0, dstMap = 0;
            mach_vm_size_t srcSz = 0, dstSz = 0;
            IOConnectMapMemory64(conn, srcH, mach_task_self(), &srcMap, &srcSz, kIOMapAnywhere);
            IOConnectMapMemory64(conn, dstH, mach_task_self(), &dstMap, &dstSz, kIOMapAnywhere);
            uint32_t *sp = (uint32_t *)(uintptr_t)srcMap;
            uint32_t *dp = (uint32_t *)(uintptr_t)dstMap;
            for (uint32_t i = 0; i < W * H; ++i) { sp[i] = 0xFF112233u ^ i; dp[i] = 0; }
            uint64_t sSync = srcH, dSync = dstH;
            IOConnectCallScalarMethod(conn, 7, &sSync, 1, NULL, NULL);
            IOConnectCallScalarMethod(conn, 7, &dSync, 1, NULL, NULL);

            struct V3dTfuJobReq tfu;
            memset(&tfu, 0, sizeof(tfu));
            tfu.iia  = srcVa;
            tfu.iis  = W;
            tfu.ioa  = dstVa;
            tfu.ios  = (H << 16) | W;
            tfu.ioc  = (0u << 12) | (W << 16);
            tfu.icfg = (0u << 23) | (101u << 16);

            const int N = 120;
            uint64_t hwUsTotal = 0;
            double t0 = now_sec();
            for (int f = 0; f < N; ++f) {
                uint64_t dtUs = 0; uint32_t oc = 1;
                IOConnectCallMethod(conn, 4, NULL, 0, &tfu, sizeof(tfu), &dtUs, &oc, NULL, NULL);
                hwUsTotal += dtUs;
            }
            double wall = now_sec() - t0;
            IOConnectCallScalarMethod(conn, 7, &dSync, 1, NULL, NULL);
            uint32_t bad = 0;
            for (uint32_t i = 0; i < W * H; ++i) if (dp[i] != sp[i]) bad++;
            double fps = (double)N / wall;
            double mbps = ((double)N * BYTES * 2.0) / (wall * 1e6);
            printf("[GPU V3D 7.1 TFU HW BLIT]     %d x 1024x768 BGRA8 in %.3f s -> %.1f FPS | %.0f MB/s R+W (hw avg %.0f us, err=%u)\n",
                   N, wall, fps, mbps, (double)hwUsTotal / N, bad);
            uint64_t f1 = srcH, f2 = dstH;
            IOConnectCallScalarMethod(conn, 3, &f1, 1, NULL, NULL);
            IOConnectCallScalarMethod(conn, 3, &f2, 1, NULL, NULL);
        }
    }

    /* 3. V3D 7.1 Hardware 16-QPU SIMD16 FP32 Compute Shader (CSD) */
    {
        uint64_t sz1 = 16384, sz2 = 4096, out3[3] = {0, 0, 0};
        uint32_t oc = 3;
        IOConnectCallScalarMethod(conn, 2, &sz1, 1, out3, &oc);
        uint32_t shH = (uint32_t)out3[0], shVa = (uint32_t)out3[1];
        oc = 3;
        IOConnectCallScalarMethod(conn, 2, &sz2, 1, out3, &oc);
        uint32_t unH = (uint32_t)out3[0], unVa = (uint32_t)out3[1];

        mach_vm_address_t shMap = 0; mach_vm_size_t shSz = 0;
        IOConnectMapMemory64(conn, shH, mach_task_self(), &shMap, &shSz, kIOMapAnywhere);
        uint64_t *code = (uint64_t *)(uintptr_t)shMap;
        const uint32_t kFma = 512, kWgs = 1024, kBatchesPerWg = 16, kTotalBatches = kWgs * kBatchesPerWg;
        uint32_t n = 0;
        for (uint32_t i = 0; i < kFma; ++i) {
            uint64_t b = (i & 3u) * 4u;
            uint64_t ra = b, rb = b + 1, rc = b + 2, rd = b + 3;
            code[n++] = (21ULL << 58) | (rc << 38) | (ra << 32) | (5ULL << 24) |
                        (rc << 18) | (rd << 12) | (ra << 6) | rb;
        }
        code[n++] = 0x38200000bb03f000ULL;
        code[n++] = 0x38200000bb03f000ULL;
        code[n++] = 0x38000000bb03f000ULL;
        code[n++] = 0x38000000bb03f000ULL;
        code[n++] = 0x38000000bb03f000ULL;
        code[n++] = 0x38000000bb03f000ULL;
        uint64_t sSync = shH;
        IOConnectCallScalarMethod(conn, 7, &sSync, 1, NULL, NULL);

        struct V3dCsdJobReq csd;
        memset(&csd, 0, sizeof(csd));
        csd.cfg[0] = (kWgs << 16);
        csd.cfg[1] = (1u << 16);
        csd.cfg[2] = (1u << 16);
        csd.cfg[3] = (1u << 26) | (15u << 20) | ((kBatchesPerWg - 1u) << 12) | (1u << 8) | 0u;
        csd.cfg[4] = (info.iprev >= 6u) ? kTotalBatches : (kTotalBatches - 1u);
        csd.cfg[5] = shVa | 0x6u;
        csd.cfg[6] = unVa;

        const int D = 16; /* 16 * 268.4M = 4.295 GFLOPs */
        uint64_t hwUs = 0;
        double t0 = now_sec();
        for (int d = 0; d < D; ++d) {
            uint64_t dt = 0; uint32_t outc = 1;
            IOConnectCallMethod(conn, 6, NULL, 0, &csd, sizeof(csd), &dt, &outc, NULL, NULL);
            hwUs += dt;
        }
        double wall = now_sec() - t0;
        double totalFlops = (double)D * kTotalBatches * 16.0 * kFma * 2.0;
        printf("[GPU V3D 7.1 16-QPU CSD FP32] %.2f GFLOP in %.3f s -> %.1f GFLOPS (wall) | %.1f GFLOPS (GPU hw %.1f ms)\n",
               totalFlops / 1e9, wall, totalFlops / (wall * 1e9),
               totalFlops / ((double)hwUs * 1e3), (double)hwUs / 1000.0);

        uint64_t f1 = shH, f2 = unH;
        IOConnectCallScalarMethod(conn, 3, &f1, 1, NULL, NULL);
        IOConnectCallScalarMethod(conn, 3, &f2, 1, NULL, NULL);
    }

    get_info(conn, &info);
    printf("\nPost-Bench Thermal: %u.%u C | ARM=%u MHz | V3D=%u MHz | throttled=0x%x\n",
           info.tempMilliC / 1000, (info.tempMilliC % 1000) / 100,
           info.armMeasHz / 1000000, info.v3dMeasHz / 1000000, info.throttled);
    return 0;
}

int main(int argc, char **argv) {
    io_connect_t conn = open_v3d();
    if (!conn) return 1;

    int rc = 0;
    if (argc < 2 || strcmp(argv[1], "info") == 0) {
        struct RavynV3dInfoOut info;
        if (get_info(conn, &info) == 0) print_info(&info);
        else rc = 1;
    } else if (strcmp(argv[1], "bench") == 0) {
        rc = run_bench(conn);
    } else if (strcmp(argv[1], "oc") == 0 && argc >= 4) {
        uint64_t in2[2] = { (uint64_t)atoi(argv[2]), (uint64_t)atoi(argv[3]) };
        uint64_t out2[2] = { 0, 0 };
        uint32_t oc = 2;
        kern_return_t kr = IOConnectCallScalarMethod(conn, 1, in2, 2, out2, &oc);
        if (kr == KERN_SUCCESS) {
            printf("SET_CLOCKS OK -> ARM=%llu MHz  V3D=%llu MHz\n", out2[0], out2[1]);
        } else {
            fprintf(stderr, "SET_CLOCKS failed: 0x%x\n", kr);
            rc = 1;
        }
    } else {
        fprintf(stderr, "usage: pi5gpu [info | bench | oc <arm_mhz> <v3d_mhz>]\n");
        rc = 2;
    }

    IOServiceClose(conn);
    return rc;
}
