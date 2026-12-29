/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Panthor-compatible libdrm implementation over Project Malum's RK3588 Mali-G610 IOKit driver
 * (rk3588_mali_uapi.h on RavynRk3588Accelerator).
 *
 * Handle-table / sandbox-fd / Panthor ioctl architecture derived from:
 *   - darwin-drm/drm_darwin.c of https://github.com/Ken-u/MaliMetal (commit ed4d549, BSD-2-Clause-Patent)
 *   - malum-metal/drm-mali/malum_drm_mali.c of https://github.com/MordorMinion/ProjectMalum (BSD-2-Clause-Patent)
 * Adapted to Project Malum's RK3588 IRQ-driven 7-slot CSF scheduler, dynamic macOS RAM BOs,
 * and zero-copy Metal BO aliasing. Group queues and syncobjs live in malum_drm_sync.c.
 */

#include "../mali_gallium_present.h"
#include "malum_drm_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#define STAND_IN "/System/Library/CoreServices/SystemVersion.plist"
#define ACCEL_SERVICE "RavynRk3588Accelerator"

#define MAX_HANDLES 32768u
#define CACHED_MMAP_BIT 0x40000000u
/* In the offsets that BO_MMAP_OFFSET gives out: no file has one there, so a map needs no look at the fd. */
#define BO_MMAP_TAG (1ULL << 55)
#define PRIME_EXT_TOKEN 0x40000000

#ifndef kIOMapCopybackCache
#define kIOMapCopybackCache 0x00000300u
#endif
#ifndef kIOMapWriteCombineCache
#define kIOMapWriteCombineCache 0x00000400u
#endif

pthread_mutex_t g_malum_drm_lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t g_malum_drm_sync_cond = PTHREAD_COND_INITIALIZER;
_Atomic int g_submit_failed = 0;
io_connect_t g_malum_drm_conn = 0;

static MalumMaliPanthorInfo g_info;
static struct stat g_stand_in;

int malum_drm_to_errno(kern_return_t kr) {
    switch (kr) {
    case KERN_SUCCESS:
        return 0;
    case kIOReturnBadArgument:
        return EINVAL;
    case kIOReturnUnsupported:
        return EOPNOTSUPP;
    case kIOReturnNoMemory:
        return ENOMEM;
    case kIOReturnBusy:
        return EBUSY;
    case kIOReturnNotFound:
        return ENOENT;
    case kIOReturnTimeout:
        return ETIMEDOUT;
    case kIOReturnNotPrivileged:
    case kIOReturnNotPermitted:
        return EPERM;
    case kIOReturnAborted:
        return ECANCELED;
    default:
        return EIO;
    }
}

int malum_drm_set_ret(int ret) {
    if (ret < 0) errno = -ret;
    return ret;
}

static int init_conn_locked(io_connect_t conn) {
    if (g_malum_drm_conn) return 0;
    MalumMaliInfo minfo;
    memset(&minfo, 0, sizeof(minfo));
    size_t minfo_sz = sizeof(minfo);
    kern_return_t mkr = IOConnectCallStructMethod(conn, MALUM_MALI_GET_INFO, NULL, 0, &minfo, &minfo_sz);
    if (mkr != KERN_SUCCESS || minfo_sz < sizeof(minfo))
        return -malum_drm_to_errno(mkr != KERN_SUCCESS ? mkr : kIOReturnIOError);
    if (minfo.abi_version != MALUM_MALI_ABI_VERSION) {
        fprintf(stderr, "malum_drm_mali: kernel Mali ABI v%u != required v%u\n", minfo.abi_version,
                (unsigned)MALUM_MALI_ABI_VERSION);
        return -EOPNOTSUPP;
    }
    size_t out_sz = sizeof(g_info);
    MalumMaliPanthorInfo info;
    memset(&info, 0, sizeof(info));
    kern_return_t kr = IOConnectCallStructMethod(conn, MALUM_MALI_GET_PANTHOR_INFO, NULL, 0, &info, &out_sz);
    if (kr != KERN_SUCCESS || out_sz < sizeof(info))
        return -malum_drm_to_errno(kr != KERN_SUCCESS ? kr : kIOReturnIOError);
    if (stat(STAND_IN, &g_stand_in) != 0) return -errno;
    g_info = info;
    g_malum_drm_conn = conn;
    return 0;
}

int malum_drm_open_conn(uint32_t conn) {
    if (!conn) return malum_drm_set_ret(-EINVAL), -1;
    pthread_mutex_lock(&g_malum_drm_lock);
    int ret = init_conn_locked((io_connect_t)conn);
    pthread_mutex_unlock(&g_malum_drm_lock);
    if (ret < 0) return malum_drm_set_ret(ret), -1;
    return open(STAND_IN, O_RDONLY | O_CLOEXEC);
}

int malum_drm_open(void) {
    pthread_mutex_lock(&g_malum_drm_lock);
    if (g_malum_drm_conn) {
        pthread_mutex_unlock(&g_malum_drm_lock);
        return open(STAND_IN, O_RDONLY | O_CLOEXEC);
    }
    io_service_t svc = IOServiceGetMatchingService(MACH_PORT_NULL, IOServiceMatching(ACCEL_SERVICE));
    if (!svc) {
        pthread_mutex_unlock(&g_malum_drm_lock);
        return malum_drm_set_ret(-ENODEV), -1;
    }
    io_connect_t conn = 0;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), MALUM_MALI_CLIENT_TYPE, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) {
        fprintf(stderr, "malum_drm_mali: IOServiceOpen(type=0x%08x ABI v%u) failed (kr=0x%x)\n",
                (unsigned)MALUM_MALI_CLIENT_TYPE, (unsigned)MALUM_MALI_ABI_VERSION, (unsigned)kr);
        pthread_mutex_unlock(&g_malum_drm_lock);
        return malum_drm_set_ret(-malum_drm_to_errno(kr)), -1;
    }
    int ret = init_conn_locked(conn);
    if (ret < 0) IOServiceClose(conn);
    pthread_mutex_unlock(&g_malum_drm_lock);
    if (ret < 0) return malum_drm_set_ret(ret), -1;
    return open(STAND_IN, O_RDONLY | O_CLOEXEC);
}

static int is_drm_fd(int fd) {
    struct stat st;
    return g_malum_drm_conn && fd >= 0 && fstat(fd, &st) == 0 && st.st_dev == g_stand_in.st_dev &&
           st.st_ino == g_stand_in.st_ino;
}

/* ---- Per-process dense DRM BO handle table ---- */

struct drm_bo_entry {
    uint32_t kernel_handle; /* 0 = unused */
    uint64_t size;
    uint64_t surface_key;     /* (pid << 32) | surface_id, 0 if not an IOSurface import */
    uint8_t cached;           /* 1 = copyback cached CPU mapping */
    uint8_t retired;          /* owner gone, Mesa still holds the DRM handle */
    uint8_t external;         /* 1 = owned by MalumV3DMetal.m (never freed by drmCloseBufferHandle) */
    uint8_t is_imported;      /* 1 = imported resource (BO_QUERY_INFO -> DRM_PANTHOR_BO_IS_IMPORTED) */
    uint8_t imported_by_mesa; /* 1 = Mesa's panthor_kmod_bo_import took ownership via drmPrimeFDToHandle */
};

static struct drm_bo_entry g_handles[MAX_HANDLES];
static uint32_t g_free_hint = 1u;
static uint32_t g_handle_end = 1u; /* no slot from here on is used */
static _Atomic uint64_t g_allocated_bytes = 0;
static _Atomic uint32_t g_surface_owner = 0;
static pthread_mutex_t g_handle_lock = PTHREAD_MUTEX_INITIALIZER;

static void free_drm_handle_locked(uint32_t h) {
    memset(&g_handles[h], 0, sizeof(g_handles[h]));
    if (h < g_free_hint) g_free_hint = h;
    while (g_handle_end > 1u && !g_handles[g_handle_end - 1u].kernel_handle)
        --g_handle_end;
}

static uint32_t alloc_drm_handle_locked(uint32_t kernel_handle, uint64_t size, uint8_t cached,
                                        uint8_t external, uint8_t is_imported, uint8_t imported_by_mesa,
                                        uint64_t surface_key) {
    if (!kernel_handle) return 0u;
    uint32_t h = g_free_hint;
    while (h < MAX_HANDLES && g_handles[h].kernel_handle != 0u)
        ++h;
    if (h >= MAX_HANDLES) {
        h = 1u;
        while (h < g_free_hint && g_handles[h].kernel_handle != 0u)
            ++h;
        if (h >= g_free_hint) return 0u;
    }
    g_handles[h] = (struct drm_bo_entry){
        .kernel_handle = kernel_handle,
        .size = size,
        .surface_key = surface_key,
        .cached = cached,
        .external = external,
        .is_imported = is_imported,
        .imported_by_mesa = imported_by_mesa,
    };
    g_free_hint = (h + 1u < MAX_HANDLES) ? (h + 1u) : 1u;
    if (h >= g_handle_end) g_handle_end = h + 1u;
    if (!external && !is_imported) atomic_fetch_add(&g_allocated_bytes, size);
    return h;
}

static uint32_t lookup_kernel_handle(uint32_t drm_handle, uint8_t *out_cached) {
    if (drm_handle == 0u || drm_handle >= MAX_HANDLES) return 0u;
    pthread_mutex_lock(&g_handle_lock);
    uint32_t kh = g_handles[drm_handle].kernel_handle;
    if (out_cached) *out_cached = g_handles[drm_handle].cached;
    pthread_mutex_unlock(&g_handle_lock);
    return kh;
}

int malum_drm_wrap_kernel_bo(uint32_t kernel_handle, uint64_t size_bytes, int cached) {
    if (!g_malum_drm_conn || kernel_handle < MALUM_MALI_BO_HANDLE_BASE || size_bytes == 0u ||
        size_bytes > MALUM_MALI_MAX_BO_BYTES)
        return malum_drm_set_ret(-EINVAL), -1;
    pthread_mutex_lock(&g_handle_lock);
    for (uint32_t h = 1u; h < g_handle_end; ++h) {
        if (g_handles[h].kernel_handle == kernel_handle && g_handles[h].external) {
            if (g_handles[h].retired) continue;
            /* panthor_kmod_bo_import caches size by handle. A larger view needs a fresh binding. */
            if (size_bytes > g_handles[h].size) {
                if (g_handles[h].imported_by_mesa) continue;
                g_handles[h].size = size_bytes;
            }
            pthread_mutex_unlock(&g_handle_lock);
            return PRIME_EXT_TOKEN | (int)h;
        }
    }
    uint32_t h = alloc_drm_handle_locked(kernel_handle, size_bytes, cached ? 1u : 0u, 1u, 1u, 0u, 0u);
    pthread_mutex_unlock(&g_handle_lock);
    if (!h) return malum_drm_set_ret(-ENOMEM), -1;
    return PRIME_EXT_TOKEN | (int)h;
}

void malum_drm_drop_unimported_token(int prime_token) {
    if (prime_token < PRIME_EXT_TOKEN) return;
    uint32_t h = (uint32_t)prime_token & ~(uint32_t)PRIME_EXT_TOKEN;
    if (h == 0u || h >= MAX_HANDLES) return;
    uint32_t free_kh = 0u;
    pthread_mutex_lock(&g_handle_lock);
    struct drm_bo_entry *e = &g_handles[h];
    if (e->kernel_handle != 0u && !e->imported_by_mesa) {
        if (!e->external) free_kh = e->kernel_handle;
        free_drm_handle_locked(h);
    }
    pthread_mutex_unlock(&g_handle_lock);
    if (free_kh) {
        const uint64_t kh = free_kh;
        malum_bo_unmap_unused(g_malum_drm_conn, free_kh);
        (void)IOConnectCallScalarMethod(g_malum_drm_conn, MALUM_MALI_BO_FREE, &kh, 1, NULL, NULL);
    }
}

void malum_drm_forget_kernel_bo(uint32_t kernel_handle) {
    if (!kernel_handle) return;
    pthread_mutex_lock(&g_handle_lock);
    for (uint32_t h = 1u; h < g_handle_end; ++h) {
        if (g_handles[h].kernel_handle == kernel_handle && g_handles[h].external) {
            if (g_handles[h].imported_by_mesa) {
                g_handles[h].retired = 1u;
                continue;
            }
            free_drm_handle_locked(h);
        }
    }
    pthread_mutex_unlock(&g_handle_lock);
}

int mali_scanout_acquire(uint32_t conn, uint64_t *ticket) {
    if (!conn) conn = g_malum_drm_conn;
    *ticket = 0;
    uint64_t out[2] = {0};
    uint32_t count = 2;
    kern_return_t kr = IOConnectCallScalarMethod(conn, MALUM_MALI_ACQUIRE_SCANOUT, NULL, 0, out, &count);
    if (kr == kIOReturnUnsupported) return -1;
    if (kr == kIOReturnBusy) return MALI_SCANOUT_BUSY;
    if (kr || count != 2 || out[0] > 1 || !out[1]) return MALI_SCANOUT_ERROR;
    *ticket = out[1];
    return (int)out[0];
}

int mali_swap_wait(uint32_t conn, struct mali_swap *swap, uint32_t timeout_us) {
    const uint64_t in[2] = {swap->sequence, timeout_us};
    uint64_t out[2] = {0};
    uint32_t count = 2;
    const kern_return_t kr =
        IOConnectCallScalarMethod(conn ? conn : g_malum_drm_conn, MALUM_MALI_WAIT_SWAP, in, 2, out, &count);
    if (kr == kIOReturnTimeout) return 0;
    if (kr || count != 2 || !out[0] || out[0] > UINT32_MAX) return -1;
    *swap = (struct mali_swap){.sequence = out[1], .surface = (uint32_t)out[0]};
    return 1;
}

int mali_scanout_picture(uint32_t conn, uint64_t ticket, uint32_t sid) {
    if (sid) {
        const uint64_t in[] = {ticket, sid};
        kern_return_t rc = IOConnectCallScalarMethod(conn ? conn : g_malum_drm_conn,
                                                     MALUM_MALI_FINISH_PICTURE, in, 2, NULL, NULL);
        if (rc == KERN_SUCCESS) return 0;
        if (rc != kIOReturnUnsupported) {
            (void)mali_scanout_finish(conn, ticket, MALUM_MALI_CANCEL);
            return -1;
        }
    }
    return mali_scanout_finish(conn, ticket, MALUM_MALI_GPU_DONE);
}

int mali_scanout_finish(uint32_t conn, uint64_t ticket, uint32_t action) {
    if (!conn) conn = g_malum_drm_conn;
    uint64_t in[2] = {ticket, action};
    if (!IOConnectCallScalarMethod(conn, MALUM_MALI_FINISH_SCANOUT, in, 2, NULL, NULL)) return 0;
    if (action != MALUM_MALI_CANCEL) {
        in[1] = MALUM_MALI_CANCEL;
        (void)IOConnectCallScalarMethod(conn, MALUM_MALI_FINISH_SCANOUT, in, 2, NULL, NULL);
    }
    return -1;
}

int malum_drm_import_fb(uint32_t *out_w, uint32_t *out_h, uint32_t *out_stride, uint64_t *out_size) {
    return malum_drm_import_fb_plane(UINT32_MAX, out_w, out_h, out_stride, out_size);
}

int malum_drm_import_fb_plane(uint32_t plane, uint32_t *out_w, uint32_t *out_h, uint32_t *out_stride,
                              uint64_t *out_size) {
    if (!g_malum_drm_conn) return malum_drm_set_ret(-ENODEV), -1;
    const uint64_t in[2] = {MALUM_MALI_BO_UNMAPPED | MALUM_MALI_BO_UNCACHED, plane};
    MalumMaliFbBoOut fb;
    memset(&fb, 0, sizeof(fb));
    size_t out_sz = sizeof(fb);
    kern_return_t kr = IOConnectCallMethod(g_malum_drm_conn, MALUM_MALI_BO_IMPORT_FB, in,
                                           plane == UINT32_MAX ? 1 : 2, NULL, 0, NULL, NULL, &fb, &out_sz);
    if (kr != KERN_SUCCESS || !fb.handle)
        return malum_drm_set_ret(-malum_drm_to_errno(kr != KERN_SUCCESS ? kr : kIOReturnIOError)), -1;
    pthread_mutex_lock(&g_handle_lock);
    uint32_t h = alloc_drm_handle_locked(fb.handle, fb.size_bytes, 0u, 0u, 1u, 0u, 0u);
    pthread_mutex_unlock(&g_handle_lock);
    if (!h) {
        uint64_t kh = fb.handle;
        IOConnectCallScalarMethod(g_malum_drm_conn, MALUM_MALI_BO_FREE, &kh, 1, NULL, NULL);
        return malum_drm_set_ret(-ENOMEM), -1;
    }
    if (out_w) *out_w = fb.width;
    if (out_h) *out_h = fb.height;
    if (out_stride) *out_stride = fb.stride;
    if (out_size) *out_size = fb.size_bytes;
    return PRIME_EXT_TOKEN | (int)h;
}

int malum_drm_bo_sync(uint32_t kernel_handle, uint64_t offset, uint64_t length, uint32_t sync_op) {
    if (!g_malum_drm_conn || kernel_handle < MALUM_MALI_BO_HANDLE_BASE) return malum_drm_set_ret(-EINVAL);
    if (sync_op == MALUM_MALI_SYNC_CLEAN_FOR_GPU &&
        malum_bo_clean(g_malum_drm_conn, kernel_handle, offset, length))
        return 0;
    const uint64_t in4[4] = {kernel_handle, offset, length, sync_op};
    kern_return_t kr = IOConnectCallScalarMethod(g_malum_drm_conn, MALUM_MALI_BO_SYNC, in4, 4, NULL, NULL);
    return malum_drm_set_ret(-malum_drm_to_errno(kr));
}

void malum_drm_surface_owner(uint32_t pid) {
    atomic_store(&g_surface_owner, pid);
}
uint64_t malum_drm_memory(void) {
    return g_info.memory_bytes;
}
uint64_t malum_drm_allocated(void) {
    return atomic_load(&g_allocated_bytes);
}

uint64_t malum_drm_surface_size(uint32_t handle) {
    if (handle == 0u || handle >= MAX_HANDLES) return 0u;
    pthread_mutex_lock(&g_handle_lock);
    uint64_t sz = g_handles[handle].size;
    pthread_mutex_unlock(&g_handle_lock);
    return sz;
}

int malum_drm_import_memory(void *memory, size_t size, int read_only) {
    (void)memory;
    (void)size;
    (void)read_only;
    return malum_drm_set_ret(-ENOSYS), -1;
}
uint32_t malum_drm_memory_handle(int number) {
    return (uint32_t)number & ~(uint32_t)PRIME_EXT_TOKEN;
}

int malum_drm_surface_writing(uint32_t surface, int step) {
    if (!g_malum_drm_conn) return malum_drm_set_ret(-ENODEV);
    const MalumMaliSurfaceWriting in = {
        surface, (uint32_t)(step ? MALUM_MALI_SURFACE_WRITE_BEGIN : MALUM_MALI_SURFACE_WRITE_END)};
    kern_return_t kr =
        IOConnectCallStructMethod(g_malum_drm_conn, MALUM_MALI_SURFACE_WRITING, &in, sizeof(in), NULL, NULL);
    return malum_drm_set_ret(-malum_drm_to_errno(kr));
}

int malum_drm_surfaces_wait(const uint32_t *surfaces, unsigned count, unsigned timeout_us) {
    if (!g_malum_drm_conn) return malum_drm_set_ret(-ENODEV);
    if (count == 0u) return 0;
    if (!surfaces || count > MALUM_MALI_MAX_WAIT_SURFACES) return malum_drm_set_ret(-EINVAL);
    MalumMaliSurfaceWait in;
    memset(&in, 0, sizeof(in));
    in.count = count;
    in.timeout_us = timeout_us;
    memcpy(in.surface_ids, surfaces, count * sizeof(uint32_t));
    kern_return_t kr =
        IOConnectCallStructMethod(g_malum_drm_conn, MALUM_MALI_SURFACE_WAIT, &in, sizeof(in), NULL, NULL);
    return malum_drm_set_ret(-malum_drm_to_errno(kr));
}

int drmPrimeFDToHandle(int fd, int prime_fd, uint32_t *handle) {
    (void)fd;
    if (!handle || prime_fd < 0) return malum_drm_set_ret(-EINVAL);
    if (prime_fd >= PRIME_EXT_TOKEN) {
        uint32_t h = (uint32_t)prime_fd & ~(uint32_t)PRIME_EXT_TOKEN;
        if (h == 0u || h >= MAX_HANDLES) return malum_drm_set_ret(-EINVAL);
        pthread_mutex_lock(&g_handle_lock);
        int ok = g_handles[h].kernel_handle != 0u && !g_handles[h].retired;
        if (ok) g_handles[h].imported_by_mesa = 1u;
        pthread_mutex_unlock(&g_handle_lock);
        if (!ok) return malum_drm_set_ret(-EINVAL);
        *handle = h;
        return 0;
    }
    const uint32_t pid = atomic_load(&g_surface_owner) ? atomic_load(&g_surface_owner) : (uint32_t)getpid();
    const uint64_t key = ((uint64_t)pid << 32) | (uint32_t)prime_fd;
    pthread_mutex_lock(&g_handle_lock);
    for (uint32_t h = 1u; h < g_handle_end; ++h) {
        if (g_handles[h].kernel_handle != 0u && g_handles[h].surface_key == key) {
            g_handles[h].imported_by_mesa = 1u;
            *handle = h;
            pthread_mutex_unlock(&g_handle_lock);
            return 0;
        }
    }
    pthread_mutex_unlock(&g_handle_lock);

    const uint64_t in2[2] = {(uint32_t)prime_fd, MALUM_MALI_BO_UNMAPPED};
    uint64_t out3[3] = {0, 0, 0};
    uint32_t oc = 3u;
    kern_return_t kr =
        IOConnectCallScalarMethod(g_malum_drm_conn, MALUM_MALI_BO_IMPORT_IOSURFACE, in2, 2, out3, &oc);
    if (kr != KERN_SUCCESS || !out3[0])
        return malum_drm_set_ret(-malum_drm_to_errno(kr != KERN_SUCCESS ? kr : kIOReturnIOError));

    pthread_mutex_lock(&g_handle_lock);
    uint32_t h = alloc_drm_handle_locked((uint32_t)out3[0], out3[2], 1u, 0u, 1u, 1u, key);
    pthread_mutex_unlock(&g_handle_lock);
    if (!h) {
        uint64_t kh = out3[0];
        IOConnectCallScalarMethod(g_malum_drm_conn, MALUM_MALI_BO_FREE, &kh, 1, NULL, NULL);
        return malum_drm_set_ret(-ENOMEM);
    }
    *handle = h;
    return 0;
}

int drmPrimeHandleToFD(int fd, uint32_t handle, uint32_t flags, int *prime_fd) {
    (void)fd, (void)handle, (void)flags, (void)prime_fd;
    return malum_drm_set_ret(-ENOSYS);
}

int drmCloseBufferHandle(int fd, uint32_t handle) {
    (void)fd;
    if (handle == 0u || handle >= MAX_HANDLES) return malum_drm_set_ret(-EINVAL);
    uint32_t free_kh = 0u;
    pthread_mutex_lock(&g_handle_lock);
    struct drm_bo_entry *e = &g_handles[handle];
    if (!e->kernel_handle) {
        pthread_mutex_unlock(&g_handle_lock);
        return malum_drm_set_ret(-EINVAL);
    }
    if (!e->external) {
        free_kh = e->kernel_handle;
        if (!e->is_imported) atomic_fetch_sub(&g_allocated_bytes, e->size);
    }
    free_drm_handle_locked(handle);
    pthread_mutex_unlock(&g_handle_lock);
    if (free_kh) {
        const uint64_t kh = free_kh;
        malum_bo_unmap_unused(g_malum_drm_conn, free_kh);
        (void)IOConnectCallScalarMethod(g_malum_drm_conn, MALUM_MALI_BO_FREE, &kh, 1, NULL, NULL);
    }
    return 0;
}

/* ---- Mesa os_mmap / os_munmap hooks ---- */

void *malum_drm_mmap(void *address, size_t length, int prot, int flags, int fd, long long offset) {
    if ((uint64_t)offset < BO_MMAP_TAG) return mmap(address, length, prot, flags, fd, (off_t)offset);
    if ((uint64_t)offset >= (uint64_t)DRM_PANTHOR_USER_MMIO_OFFSET) {
        /* LATEST_FLUSH_ID page: zero forces full cache flush before every job on non-coherent RK3588. */
        return mmap(NULL, length, PROT_READ, MAP_PRIVATE | MAP_ANON, -1, 0);
    }
    if (flags & MAP_FIXED) return errno = EINVAL, MAP_FAILED;
    uint32_t raw = (uint32_t)((uint64_t)offset >> 12);
    uint32_t drm_h = raw & ~CACHED_MMAP_BIT;
    uint8_t cached = (raw & CACHED_MMAP_BIT) != 0u;
    uint32_t kh = lookup_kernel_handle(drm_h, NULL);
    if (!kh) return errno = EINVAL, MAP_FAILED;

    mach_vm_address_t at = 0;
    mach_vm_size_t sz = 0;
    uint32_t mode = cached ? kIOMapCopybackCache : kIOMapWriteCombineCache;
    kern_return_t kr = malum_bo_map(g_malum_drm_conn, kh, kIOMapAnywhere | mode, &at, &sz);
    if (kr != KERN_SUCCESS || sz < length) {
        if (kr == KERN_SUCCESS) malum_bo_unmap(g_malum_drm_conn, kh, 0);
        errno = (kr == KERN_SUCCESS) ? ENOMEM : malum_drm_to_errno(kr);
        return MAP_FAILED;
    }
    pthread_mutex_lock(&g_handle_lock);
    const int external = g_handles[drm_h].external;
    pthread_mutex_unlock(&g_handle_lock);
    if (external) malum_bo_mark_external(g_malum_drm_conn, kh);

    return (void *)(uintptr_t)at;
}

int malum_drm_munmap(void *address, size_t length) {
    kern_return_t kr = KERN_SUCCESS;
    if (!address || !malum_bo_unmap_at(g_malum_drm_conn, address, &kr)) return munmap(address, length);
    const int err = malum_drm_to_errno(kr);
    return err ? (errno = err, -1) : 0;
}

/* ---- Panthor IOCTL dispatch ---- */

static int handle_dev_query(struct drm_panthor_dev_query *q) {
    union {
        struct drm_panthor_gpu_info gpu;
        struct drm_panthor_csif_info csif;
        struct drm_panthor_timestamp_info time;
        struct drm_panthor_group_priorities_info prio;
    } u;
    memset(&u, 0, sizeof(u));
    uint32_t sz = 0u;
    switch (q->type) {
    case DRM_PANTHOR_DEV_QUERY_GPU_INFO:
        sz = sizeof(u.gpu);
        u.gpu.gpu_id = g_info.gpu_id;
        u.gpu.gpu_rev = g_info.gpu_rev;
        u.gpu.csf_id = g_info.csf_id;
        u.gpu.l2_features = g_info.l2_features;
        u.gpu.tiler_features = g_info.tiler_features;
        u.gpu.mem_features = g_info.mem_features;
        u.gpu.mmu_features = g_info.mmu_features;
        u.gpu.thread_features = g_info.thread_features;
        u.gpu.max_threads = g_info.max_threads;
        u.gpu.thread_max_workgroup_size = g_info.thread_max_workgroup_size;
        u.gpu.thread_max_barrier_size = g_info.thread_max_barrier_size;
        u.gpu.coherency_features = g_info.coherency_features;
        memcpy(u.gpu.texture_features, g_info.texture_features, sizeof(u.gpu.texture_features));
        u.gpu.as_present = g_info.as_present;
        u.gpu.selected_coherency = DRM_PANTHOR_GPU_COHERENCY_NONE;
        u.gpu.shader_present = g_info.shader_present;
        u.gpu.l2_present = g_info.l2_present;
        u.gpu.tiler_present = g_info.tiler_present;
        u.gpu.core_features = g_info.core_features;
        break;
    case DRM_PANTHOR_DEV_QUERY_CSIF_INFO:
        sz = sizeof(u.csif);
        u.csif.csg_slot_count = g_info.csg_slot_count;
        u.csif.cs_slot_count = g_info.cs_slot_count;
        u.csif.cs_reg_count = g_info.cs_reg_count;
        u.csif.scoreboard_slot_count = g_info.scoreboard_slot_count;
        u.csif.unpreserved_cs_reg_count = g_info.unpreserved_cs_reg_count;
        break;
    case DRM_PANTHOR_DEV_QUERY_TIMESTAMP_INFO:
        sz = sizeof(u.time);
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0" : "=r"(u.time.current_timestamp));
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(u.time.timestamp_frequency));
        break;
    case DRM_PANTHOR_DEV_QUERY_GROUP_PRIORITIES_INFO:
        sz = sizeof(u.prio);
        u.prio.allowed_mask = (1u << PANTHOR_GROUP_PRIORITY_LOW) | (1u << PANTHOR_GROUP_PRIORITY_MEDIUM);
        break;
    default:
        return -EINVAL;
    }
    if (q->pointer) memcpy((void *)(uintptr_t)q->pointer, &u, q->size < sz ? q->size : sz);
    q->size = sz;
    return 0;
}

int malum_drm_unmap(uint64_t va, uint64_t size) {
    const MalumMaliVmBind req = {.gpu_va = va, .size_bytes = size};
    return -malum_drm_to_errno(
        IOConnectCallStructMethod(g_malum_drm_conn, MALUM_MALI_VM_BIND, &req, sizeof(req), NULL, NULL));
}

static int handle_vm_bind(struct drm_panthor_vm_bind *b) {
    if (b->ops.count > 0u && !b->ops.array) return -EINVAL;
    for (uint32_t i = 0u; i < b->ops.count; ++i) {
        struct drm_panthor_vm_bind_op op;
        MALUM_DRM_READ_ELEM(op, b->ops, i);
        const uint32_t type = op.flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;
        const int is_map = (type == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP);
        const int is_unmap = (type == DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP);
        int ret = is_unmap ? malum_drm_unmap_later(&op) : 0;
        if (ret == 1) continue;
        if (!ret) ret = malum_drm_do_sync_waits(&op.syncs, NULL);
        if (type != DRM_PANTHOR_VM_BIND_OP_TYPE_SYNC_ONLY && !is_map && !is_unmap) ret = -EINVAL;
        if (!ret && is_unmap) ret = malum_drm_unmap(op.va, op.size);
        if (!ret && is_map) {
            const uint32_t kh = lookup_kernel_handle(op.bo_handle, NULL);
            if (!kh) {
                ret = -EINVAL;
            } else {
                const MalumMaliVmBind req = {
                    .bo_handle = kh,
                    .flags = op.flags & MALUM_MALI_BIND_VALID_FLAGS,
                    .bo_offset = op.bo_offset,
                    .gpu_va = op.va,
                    .size_bytes = op.size,
                };
                kern_return_t kr = IOConnectCallStructMethod(g_malum_drm_conn, MALUM_MALI_VM_BIND, &req,
                                                             sizeof(req), NULL, NULL);
                ret = -malum_drm_to_errno(kr);
            }
        }
        const struct malum_drm_fence done = {0};
        if (!ret) ret = malum_drm_do_sync_signals(&op.syncs, &done);
        if (ret) {
            b->ops.count = i;
            return ret;
        }
    }
    return 0;
}

static int ioctl_panthor(unsigned long request, void *arg) {
    if (!g_malum_drm_conn) return -ENODEV;
    switch (request) {
    case DRM_IOCTL_PANTHOR_DEV_QUERY:
        return handle_dev_query(arg);
    case DRM_IOCTL_PANTHOR_VM_CREATE: {
        struct drm_panthor_vm_create *a = arg;
        if (a->user_va_range == 0u || a->user_va_range > g_info.user_va_range)
            a->user_va_range = g_info.user_va_range;
        a->id = 1u;
        return 0;
    }
    case DRM_IOCTL_PANTHOR_VM_DESTROY:
        return 0;
    case DRM_IOCTL_PANTHOR_VM_GET_STATE:
        ((struct drm_panthor_vm_get_state *)arg)->state = DRM_PANTHOR_VM_STATE_USABLE;
        return 0;
    case DRM_IOCTL_PANTHOR_VM_BIND:
        return handle_vm_bind(arg);
    case DRM_IOCTL_PANTHOR_BO_CREATE: {
        struct drm_panthor_bo_create *a = arg;
        const int cached = (a->flags & DRM_PANTHOR_BO_WB_MMAP) != 0u;
        const uint64_t bo_flags = MALUM_MALI_BO_UNMAPPED | (cached ? 0u : MALUM_MALI_BO_WC);
        const uint64_t in2[2] = {a->size, bo_flags};
        uint64_t out3[3] = {0, 0, 0};
        uint32_t oc = 3u;
        kern_return_t kr =
            IOConnectCallScalarMethod(g_malum_drm_conn, MALUM_MALI_BO_ALLOC, in2, 2, out3, &oc);
        if (kr != KERN_SUCCESS || !out3[0])
            return -malum_drm_to_errno(kr != KERN_SUCCESS ? kr : kIOReturnNoMemory);
        pthread_mutex_lock(&g_handle_lock);
        uint32_t h = alloc_drm_handle_locked((uint32_t)out3[0], out3[2], cached ? 1u : 0u, 0u, 0u, 1u, 0u);
        pthread_mutex_unlock(&g_handle_lock);
        if (!h) {
            uint64_t kh = out3[0];
            IOConnectCallScalarMethod(g_malum_drm_conn, MALUM_MALI_BO_FREE, &kh, 1, NULL, NULL);
            return -ENOMEM;
        }
        a->handle = h;
        /* Not the 16 KB pages of our kernel: Mesa files a buffer it frees under this size, and looks for one
         * under the size it wants. It would never find its many small ones again. */
        a->size = (a->size + 4095u) & ~4095ULL;
        return 0;
    }
    case DRM_IOCTL_PANTHOR_BO_MMAP_OFFSET: {
        struct drm_panthor_bo_mmap_offset *a = arg;
        uint8_t cached = 0u;
        if (!lookup_kernel_handle(a->handle, &cached)) return -EINVAL;
        a->offset = BO_MMAP_TAG | (uint64_t)(a->handle | (cached ? CACHED_MMAP_BIT : 0u)) << 12;
        return 0;
    }
    case DRM_IOCTL_PANTHOR_BO_QUERY_INFO: {
        struct drm_panthor_bo_query_info *a = arg;
        pthread_mutex_lock(&g_handle_lock);
        if (!a->handle || a->handle >= MAX_HANDLES || !g_handles[a->handle].kernel_handle) {
            pthread_mutex_unlock(&g_handle_lock);
            return -EINVAL;
        }
        a->extra_flags = g_handles[a->handle].is_imported ? DRM_PANTHOR_BO_IS_IMPORTED : 0u;
        a->create_flags = g_handles[a->handle].cached ? DRM_PANTHOR_BO_WB_MMAP : 0u;
        pthread_mutex_unlock(&g_handle_lock);
        return 0;
    }
    case DRM_IOCTL_PANTHOR_BO_SET_LABEL:
        return 0;
    case DRM_IOCTL_PANTHOR_SET_USER_MMIO_OFFSET:
        return (((struct drm_panthor_set_user_mmio_offset *)arg)->offset == DRM_PANTHOR_USER_MMIO_OFFSET)
                   ? 0
                   : -EINVAL;
    case DRM_IOCTL_PANTHOR_GROUP_CREATE:
        return malum_drm_handle_group_create(arg);
    case DRM_IOCTL_PANTHOR_GROUP_DESTROY:
        return malum_drm_handle_group_destroy(((struct drm_panthor_group_destroy *)arg)->group_handle);
    case DRM_IOCTL_PANTHOR_GROUP_SUBMIT: {
        int ret = malum_drm_handle_group_submit(arg);
        if (ret) atomic_store(&g_submit_failed, 1);
        return ret;
    }
    case DRM_IOCTL_PANTHOR_GROUP_GET_STATE:
        return malum_drm_handle_group_get_state(arg);
    case DRM_IOCTL_PANTHOR_TILER_HEAP_CREATE: {
        struct drm_panthor_tiler_heap_create *a = arg;
        uint32_t max_c =
            (a->max_chunks > MALUM_MALI_HEAP_MAX_CHUNKS) ? MALUM_MALI_HEAP_MAX_CHUNKS : a->max_chunks;
        uint32_t init_c = (a->initial_chunk_count > max_c) ? max_c : a->initial_chunk_count;
        const uint64_t in4[4] = {a->chunk_size, init_c, max_c, a->target_in_flight};
        uint64_t out3[3] = {0, 0, 0};
        uint32_t oc = 3u;
        kern_return_t kr =
            IOConnectCallScalarMethod(g_malum_drm_conn, MALUM_MALI_HEAP_CREATE, in4, 4, out3, &oc);
        if (kr != KERN_SUCCESS || !out3[0])
            return -malum_drm_to_errno(kr != KERN_SUCCESS ? kr : kIOReturnNoMemory);
        a->handle = (uint32_t)out3[0];
        a->tiler_heap_ctx_gpu_va = out3[1];
        a->first_heap_chunk_gpu_va = out3[2];
        return 0;
    }
    case DRM_IOCTL_PANTHOR_TILER_HEAP_DESTROY: {
        const uint64_t h = ((struct drm_panthor_tiler_heap_destroy *)arg)->handle;
        kern_return_t kr =
            IOConnectCallScalarMethod(g_malum_drm_conn, MALUM_MALI_HEAP_DESTROY, &h, 1, NULL, NULL);
        return -malum_drm_to_errno(kr);
    }
    default:
        return -ENOTTY;
    }
}

int drmIoctl(int fd, unsigned long request, void *arg) {
    (void)fd;
    return malum_drm_set_ret(ioctl_panthor(request, arg)) ? -1 : 0;
}

int drmGetCap(int fd, uint64_t capability, uint64_t *value) {
    (void)fd;
    *value = (capability == DRM_CAP_SYNCOBJ || capability == DRM_CAP_SYNCOBJ_TIMELINE) ? 1u : 0u;
    return 0;
}

drmVersionPtr drmGetVersion(int fd) {
    drmVersionPtr v = is_drm_fd(fd) ? calloc(1, sizeof(*v)) : NULL;
    if (!v) return NULL;
    v->version_major = 1;
    v->version_minor = 7;
    v->name = strdup("panthor");
    v->date = strdup("2026");
    v->desc = strdup("MalumRk3588Mali");
    if (!v->name || !v->date || !v->desc) {
        drmFreeVersion(v);
        return NULL;
    }
    v->name_len = (int)strlen(v->name);
    v->date_len = (int)strlen(v->date);
    v->desc_len = (int)strlen(v->desc);
    return v;
}

void drmFreeVersion(drmVersionPtr v) {
    if (!v) return;
    free(v->name);
    free(v->date);
    free(v->desc);
    free(v);
}
