/* Clean-room Raspberry Pi 5 macOS 27 live framebuffer & WindowServer pixel inspector.
 *
 * Opens RavynV3DAccelerator (IOAccelV3DUserClient), queries selector 9 (GET_FB_INFO),
 * maps the live 1024x768x32 HDMI/fallback framebuffer via clientMemoryForType(0xFB00),
 * reports non-black pixel coverage & unique colors, and optionally writes a PPM/BGRA dump.
 */
#include <stddef.h>
#include <stdint.h>

extern void *dlopen(const char *path, int mode);
extern void *dlsym(void *handle, const char *symbol);
extern int printf(const char *fmt, ...);
extern int strcmp(const char *a, const char *b);
extern void *fopen(const char *path, const char *mode);
extern size_t fwrite(const void *ptr, size_t sz, size_t n, void *fp);
extern int fclose(void *fp);
extern int fprintf(void *fp, const char *fmt, ...);

#define RTLD_NOW 2
#define kIOMapAnywhere 1u

typedef uint32_t mach_port_t;
typedef uint32_t io_object_t;
typedef int kern_return_t;
typedef uint64_t mach_vm_address_t;
typedef uint64_t mach_vm_size_t;
typedef void *CFMutableDictionaryRef;

extern mach_port_t mach_task_self_;

typedef CFMutableDictionaryRef (*fn_IOServiceMatching_t)(const char *);
typedef io_object_t (*fn_IOServiceGetMatchingService_t)(mach_port_t, CFMutableDictionaryRef);
typedef kern_return_t (*fn_IOServiceOpen_t)(io_object_t, mach_port_t, uint32_t, io_object_t *);
typedef kern_return_t (*fn_IOConnectCallScalarMethod_t)(io_object_t, uint32_t, const uint64_t *, uint32_t, uint64_t *, uint32_t *);
typedef kern_return_t (*fn_IOConnectMapMemory64_t)(io_object_t, uint32_t, mach_port_t, mach_vm_address_t *, mach_vm_size_t *, uint32_t);
typedef kern_return_t (*fn_IOServiceClose_t)(io_object_t);
typedef kern_return_t (*fn_IOObjectRelease_t)(io_object_t);

int main(int argc, char **argv) {
    void *io = dlopen("/System/Library/Frameworks/IOKit.framework/IOKit", RTLD_NOW);
    if (!io) { printf("[fb_inspect] dlopen IOKit failed\n"); return 1; }
    fn_IOServiceMatching_t pMatch = (fn_IOServiceMatching_t)dlsym(io, "IOServiceMatching");
    fn_IOServiceGetMatchingService_t pGet = (fn_IOServiceGetMatchingService_t)dlsym(io, "IOServiceGetMatchingService");
    fn_IOServiceOpen_t pOpen = (fn_IOServiceOpen_t)dlsym(io, "IOServiceOpen");
    fn_IOConnectCallScalarMethod_t pScalar = (fn_IOConnectCallScalarMethod_t)dlsym(io, "IOConnectCallScalarMethod");
    fn_IOConnectMapMemory64_t pMap = (fn_IOConnectMapMemory64_t)dlsym(io, "IOConnectMapMemory64");
    fn_IOServiceClose_t pClose = (fn_IOServiceClose_t)dlsym(io, "IOServiceClose");
    fn_IOObjectRelease_t pRel = (fn_IOObjectRelease_t)dlsym(io, "IOObjectRelease");

    io_object_t svc = pGet(0, pMatch("RavynV3DAccelerator"));
    if (!svc) { printf("[fb_inspect] RavynV3DAccelerator not found\n"); return 2; }
    io_object_t conn = 0;
    kern_return_t kr = pOpen(svc, mach_task_self_, 0, &conn);
    pRel(svc);
    if (kr != 0) { printf("[fb_inspect] IOServiceOpen failed: 0x%x\n", kr); return 3; }

    uint64_t out[5] = {0};
    uint32_t oc = 5;
    kr = pScalar(conn, 9, (const uint64_t *)0, 0, out, &oc);
    if (kr != 0) { printf("[fb_inspect] GET_FB_INFO failed: 0x%x\n", kr); pClose(conn); return 4; }

    uint64_t pa = out[0];
    uint32_t w = (uint32_t)out[1], h = (uint32_t)out[2], stride = (uint32_t)out[3], sz = (uint32_t)out[4];
    printf("[fb_inspect] FB pa=0x%llx %ux%u stride=%u size=%u\n",
           (unsigned long long)pa, w, h, stride, sz);

    mach_vm_address_t addr = 0;
    mach_vm_size_t map_sz = 0;
    kr = pMap(conn, 0xFB00u, mach_task_self_, &addr, &map_sz, kIOMapAnywhere);
    if (kr != 0 || !addr) {
        printf("[fb_inspect] IOConnectMapMemory64(0xFB00) failed: 0x%x\n", kr);
        pClose(conn);
        return 5;
    }

    const uint8_t *fb = (const uint8_t *)(uintptr_t)addr;
    uint64_t non_black = 0, total = (uint64_t)w * (uint64_t)h;
    uint64_t sum_r = 0, sum_g = 0, sum_b = 0;
    uint32_t crc = 0x811c9dc5u;
    for (uint32_t y = 0; y < h; ++y) {
        const uint8_t *row = fb + (size_t)y * stride;
        for (uint32_t x = 0; x < w; ++x) {
            uint8_t b = row[x * 4 + 0];
            uint8_t g = row[x * 4 + 1];
            uint8_t r = row[x * 4 + 2];
            if (r | g | b) ++non_black;
            sum_r += r; sum_g += g; sum_b += b;
            if ((x & 7) == 0 && (y & 7) == 0) {
                crc ^= ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
                crc *= 0x01000193u;
            }
        }
    }
    printf("[fb_inspect] non_black=%llu/%llu (%llu%%) avg_rgb=(%llu,%llu,%llu) fnv=0x%08x\n",
           (unsigned long long)non_black, (unsigned long long)total,
           total ? (unsigned long long)(non_black * 100ULL / total) : 0ULL,
           total ? (unsigned long long)(sum_r / total) : 0ULL,
           total ? (unsigned long long)(sum_g / total) : 0ULL,
           total ? (unsigned long long)(sum_b / total) : 0ULL,
           crc);

    if (argc >= 3 && strcmp(argv[1], "ppm") == 0) {
        void *fp = fopen(argv[2], "wb");
        if (fp) {
            fprintf(fp, "P6\n%u %u\n255\n", w, h);
            for (uint32_t y = 0; y < h; ++y) {
                const uint8_t *row = fb + (size_t)y * stride;
                uint8_t rgb[1024 * 3];
                uint32_t cw = w > 1024 ? 1024 : w;
                for (uint32_t x = 0; x < cw; ++x) {
                    rgb[x * 3 + 0] = row[x * 4 + 2];
                    rgb[x * 3 + 1] = row[x * 4 + 1];
                    rgb[x * 3 + 2] = row[x * 4 + 0];
                }
                fwrite(rgb, 3, cw, fp);
            }
            fclose(fp);
            printf("[fb_inspect] Wrote %s\n", argv[2]);
        }
    }
    pClose(conn);
    return 0;
}
