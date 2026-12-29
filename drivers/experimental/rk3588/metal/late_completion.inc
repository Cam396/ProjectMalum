// SPDX-License-Identifier: MIT
#ifdef MALUM_RK3588_MALI_METAL
/* The end of a command buffer of WindowServer, without its main thread: one queue waits for the GPU and says that the
 * command buffer is done, and a second one runs the completed handlers. WindowServer's code in them may wait for a lock
 * that the main thread holds while that waits for the first queue. Neither waits for the display: WindowServer may swap
 * to the picture only after they are done. */
extern void *dispatch_queue_attr_make_with_qos_class(void *attr, unsigned qos, int relative);
extern void dispatch_sync_f(MalumDispatchQueue queue, void *ctx, void (*fn)(void *));
static struct {
    MalumDispatchQueue finish, handlers;
    int count;
} gHanded;

static void rv_handed_handlers(void *ctx) {
    struct rv_overlap *o = ctx;
    MalumV3DCommandBuffer *cb = o->cb;
    @autoreleasepool {
        rv_overlap_complete(&cb->_rvOverlap, rv_overlap_handlers, o);
        rv_cb_await_over(cb, 1);
        [cb release];
    }
    free(o);
    __atomic_sub_fetch(&gHanded.count, 1, __ATOMIC_RELEASE);
}

static void rv_handed_finish(void *ctx) {
    struct rv_overlap *o = ctx;
    MalumV3DCommandBuffer *cb = o->cb;
    @autoreleasepool {
        rv_render_barrier(cb);
        rv_cb_send_signals(cb);
        rv_cb_unuse(cb);
        __atomic_store_n(&cb->_status, (NSUInteger)(cb->_rvErr[0] ? 5 : 4), __ATOMIC_RELEASE);
    }
    dispatch_async_f(gHanded.handlers, o, rv_handed_handlers);
}
static void rv_handed_none(void *ctx) {
    (void)ctx;
}
/* Before a command buffer that the main thread finishes itself. */
static void rv_handed_wait(void) {
    if (__atomic_load_n(&gHanded.count, __ATOMIC_ACQUIRE))
        dispatch_sync_f(gHanded.finish, NULL, rv_handed_none);
}

static BOOL rv_can_hand(const MalumV3DCommandBuffer *cb) {
    if (!gIsWindowServer || MALUM_GRAPHICS_DIAGNOSTICS || cb->_rvDrawableCount || !rv_ws_commit_queue())
        return NO;
    return cb->_presentTex || __atomic_load_n(&cb->_renderTicket.queued, __ATOMIC_ACQUIRE) ||
           __atomic_load_n(&gHanded.count, __ATOMIC_ACQUIRE);
}

/* NO: nothing has happened, and the caller has to finish the command buffer. */
static BOOL rv_hand_over(MalumV3DCommandBuffer *cb) {
    static rv_lock_t making;
    os_unfair_lock_lock(&making);
    if (!gHanded.finish) {
        void *const attr = dispatch_queue_attr_make_with_qos_class(NULL, 0x21u /* user interactive */, 0);
        gHanded.handlers = dispatch_queue_create("com.malum.MalumV3DMetal.completed", attr);
        gHanded.finish = dispatch_queue_create("com.malum.MalumV3DMetal.finish", attr);
    }
    os_unfair_lock_unlock(&making);
    struct rv_overlap *o = calloc(1, sizeof(*o));
    if (!o) return NO;
    o->cb = [cb retain];
    o->done = rv_handlers_take(&cb->_completed);
    __atomic_add_fetch(&gHanded.count, 1, __ATOMIC_RELAXED);
    rv_overlap_begin(&cb->_rvOverlap);
    cb->_status = 3;
    rv_handlers_run(rv_handlers_take(&cb->_scheduled), cb, malum_invoke_block1);
    rv_cb_await_over(cb, 0);
    dispatch_async_f(gHanded.finish, o, rv_handed_finish);
    return YES;
}

/* ---- The desktop on the display ----
 * WindowServer draws one frame in one or more command buffers and then swaps to its surface. Only the swap says that the
 * frame is complete, so a commit just leaves the picture for the thread that waits for swaps. */
static inline void malum_present_fit_rect(NSUInteger srcW, NSUInteger srcH, uint32_t fbW, uint32_t fbH,
                                          uint32_t *outX, uint32_t *outY, uint32_t *outW, uint32_t *outH);
extern void *IOSurfaceLookup(uint32_t surface);

static MalumV3DMTLDevice *gShowDevice;
static mach_port_t gShowConn; /* only waits for swaps */

static struct mali_picture rv_picture(MalumV3DTexture *t) {
    (void)malum_tex_ensure_gpu_va(t);
    NSUInteger offset = t->_rvViewBaseOff;
    const uintptr_t base = t->_iosurface ? (uintptr_t)IOSurfaceGetBaseAddress(t->_iosurface) : 0u;
    if (base && (uintptr_t)t->_contents >= base) offset = (uintptr_t)t->_contents - base;
    const BOOL fits = !(gDisplay.mode.pitch & 3u) && offset <= UINT32_MAX && t->_width <= UINT32_MAX &&
                      t->_height <= UINT32_MAX && t->_pitch <= UINT32_MAX;
    struct mali_picture p = {
        .handle = fits ? t->_boHandle : 0u,
        .offset = (uint32_t)offset,
        .width = (uint32_t)t->_width,
        .height = (uint32_t)t->_height,
        .pitch = (uint32_t)t->_pitch,
        .pixel_format = (uint32_t)t->_pixelFormat,
        .surface_id = t->_iosurface ? IOSurfaceGetID(t->_iosurface) : 0u,
        .gpu_clean = (uint8_t)rv_tex_is_gpu_clean(t),
    };
    malum_present_fit_rect(t->_width, t->_height, gDisplay.mode.width, gDisplay.mode.height, &p.fit_x,
                           &p.fit_y, &p.fit_w, &p.fit_h);
    return p;
}

static void rv_show_release(void *object) {
    [(id)object release];
}

/* A surface that WindowServer has not drawn through this plug-in, or long ago. */
static int rv_show_find(uint32_t sid, struct mali_frame *frame) {
    void *surface = IOSurfaceLookup(sid);
    if (!surface) return 0;
    NSUInteger format = 0;
    switch (IOSurfaceGetPixelFormat(surface)) {
    case 0x42475241u:
        format = 80u;
        break; /* BGRA */
    case 0x52474241u:
        format = 70u;
        break; /* RGBA */
    case 0x52476841u:
        format = 115u;
        break; /* RGhA */
    }
    MalumV3DTexture *t = nil;
    const id cls = format ? objc_getClass("MTLTextureDescriptor") : nil;
    id desc = cls ? [[cls alloc] init] : nil;
    if (desc) {
        [desc setTextureType:2u /* MTLTextureType2D */];
        [desc setPixelFormat:format];
        [desc setWidth:IOSurfaceGetWidth(surface)];
        [desc setHeight:IOSurfaceGetHeight(surface)];
        t = [gShowDevice newTextureWithDescriptor:desc iosurface:surface plane:0];
        [desc release];
    }
    CFRelease(surface);
    if (!t) return 0;
    frame->picture = rv_picture(t);
    frame->picture.gpu_clean = 0u;
    frame->texture = t;
    return 1;
}

static int rv_show_copy(const struct mali_frame *frame, int plane) {
    MalumV3DTexture *t = frame->texture;
    const struct mali_picture *p = &frame->picture;
    if (plane > 0) malum_display_plane(&gDisplay, gDev.conn, (unsigned)plane);
    uint8_t *cpu = gDisplay.cpu[plane > 0 ? 1 : 0];
    if (!cpu || !t->_contents) return 0;
    rv_tex_sync_for_cpu(t);
    const MalumBitmap target = {
        cpu, gDisplay.mode.pitch, gDisplay.mode.size, gDisplay.mode.width, gDisplay.mode.height, 80};
    composite_texture(target, t, (MalumLayer){p->fit_x, p->fit_y, p->fit_w, p->fit_h},
                      (MalumClip){0, 0, gDisplay.mode.width, gDisplay.mode.height}, false);
    __sync_synchronize();
    return 1;
}

static const struct mali_show kShow = {rv_show_find, rv_show_copy, rv_show_release};

static void rv_show_swaps(void *unused) {
    (void)unused;
    struct mali_swap swap = {0};
    for (;;) {
        const int swapped = mali_swap_wait(gShowConn, &swap, 1000000u);
        if (swapped < 0) break;
        if (!swapped) continue;
        @autoreleasepool {
            (void)mali_swap_show(gDev.conn, &swap, &kShow);
        }
    }
    malum_public_log(
        "RavynRk3588Metal: the kernel reports no more swaps, so the desktop is not shown any more");
}

/* Once the planes are mapped. From then on the kernel leaves the desktop to us.
 * The wait has a connection of its own: IOKit holds a connection's lock for reading as long as a call is in the kernel,
 * and IOConnectMapMemory needs it for writing. On the shared one, each new buffer waited for the next swap. */
static void rv_show_start(MalumV3DMTLDevice *device) {
    static int started;
    if (!gIsWindowServer || !gDisplay.cpu[0] || __atomic_exchange_n(&started, 1, __ATOMIC_RELAXED)) return;
    if (IOServiceOpen(gDev.accelPort, mach_task_self(), MALUM_MALI_CLIENT_TYPE, &gShowConn) != KERN_SUCCESS) {
        malum_public_log("RavynRk3588Metal: no connection to wait for swaps, so the desktop is not shown");
        return;
    }
    gShowDevice = [device retain];
    void *const attr = dispatch_queue_attr_make_with_qos_class(NULL, 0x21u /* user interactive */, 0);
    dispatch_async_f(dispatch_queue_create("com.malum.MalumV3DMetal.show", attr), NULL, rv_show_swaps);
}

/* Before anything can tell WindowServer that the command buffer is done, and after its passes are queued. */
static void rv_show_commit(MalumV3DCommandBuffer *cb) {
    MalumV3DTexture *t = cb->_presentTex;
    if (!gIsWindowServer || !t) return;
    struct mali_picture p = rv_picture(t);
    if (cb->_cpuWrotePresent) p.gpu_clean = 0u;
    if (cb->_rvErr[0]) __atomic_store_n(&cb->_renderTicket.failed, 1u, __ATOMIC_RELEASE);
    mali_picture_commit(&p, [t retain], [cb retain], &cb -> _renderTicket.failed, &kShow);
    ++gMalumPresentSeq;
    mfcs_perf_take(NULL);
    rv_ws_wait_frame();
    gRvSkipCount = 0;
}
#endif
