// Host test of object lifetimes and ordering around command buffers, through the loaded plug-in.
// No V3D is needed: the command buffers hold no GPU work.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdio.h>
#include <unistd.h>
#include "mfcs.h"

static int fails;
#define CHECK(c, ...)                                                                                        \
    do {                                                                                                     \
        const BOOL good = (c);                                                                               \
        printf(good ? "ok   " : "FAIL ");                                                                    \
        printf(__VA_ARGS__);                                                                                 \
        printf("\n");                                                                                        \
        fails += !good;                                                                                      \
    } while (0)

static BOOL waitFor(BOOL (^condition)(void)) {
    for (int i = 0; i < 5000; ++i) {
        if (condition()) return YES;
        usleep(1000);
    }
    return condition();
}

static void *ivar(id object, const char *name) {
    Ivar v = class_getInstanceVariable(object_getClass(object), name);
    return v ? (uint8_t *)(__bridge void *)object + ivar_getOffset(v) : NULL;
}

// An app may keep only the command buffer: it must keep its queue.
static void queue_outlives_its_buffers(id<MTLDevice> dev) {
    id<MTLCommandBuffer> cb;
    __weak id<MTLCommandQueue> weakQueue;
    @autoreleasepool {
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        weakQueue = queue;
        cb = [queue commandBuffer];
    }
    @autoreleasepool {
        id<MTLCommandQueue> queue = weakQueue;
        CHECK(queue != nil, "the queue lives as long as its command buffer");
        if (!queue) return; // cb points to freed memory
        CHECK(cb.commandQueue == queue, "the command buffer returns its queue");
        queue = nil;
        [cb commit];
        CHECK(cb.status == MTLCommandBufferStatusCompleted, "it can still be committed");
        cb = nil;
    }
    CHECK(weakQueue == nil, "the queue goes with its last command buffer");
}

// The same with work that waits: here the queue's own list holds the last reference while it runs.
static void queue_freed_by_its_last_buffer(id<MTLDevice> dev) {
    id<MTLSharedEvent> event = [dev newSharedEvent];
    __weak id<MTLCommandQueue> weakQueue;
    __block int done = 0;
    @autoreleasepool {
        id<MTLCommandQueue> queue = [dev newCommandQueue];
        weakQueue = queue;
        id<MTLCommandBuffer> cb = [queue commandBuffer];
        [cb encodeWaitForEvent:event value:1];
        [cb addCompletedHandler:^(id<MTLCommandBuffer> c) {
          done = c.status == MTLCommandBufferStatusCompleted ? 1 : -1;
        }];
        [cb commit];
    }
    CHECK(done == 0 && weakQueue != nil, "a waiting command buffer keeps its queue");
    event.signaledValue = 1;
    CHECK(waitFor(^{
            return (BOOL)(done != 0);
          }) &&
              done == 1,
          "it completes after the signal");
    CHECK(waitFor(^{
            @autoreleasepool {
                return (BOOL)(weakQueue == nil);
            }
          }),
          "then the queue is freed");
}

// QuartzCore's buffer pools reuse memory once an event has its value: never before the commit.
static void signals_wait_for_commit(id<MTLDevice> dev, BOOL deferred) {
    enum { kEvents = 40 };
    id<MTLCommandQueue> queue = [dev newCommandQueue];
    id<MTLCommandBuffer> cb = [queue commandBuffer];
    id<MTLSharedEvent> gate = [dev newSharedEvent];
    id<MTLSharedEvent> events[kEvents];
    for (int i = 0; i < kEvents; ++i) {
        events[i] = [dev newSharedEvent];
        [cb encodeSignalEvent:events[i] value:(uint64_t)i + 1];
    }
    if (deferred) [cb encodeWaitForEvent:gate value:1];
    int early = 0, missing = 0;
    for (int i = 0; i < kEvents; ++i)
        early += events[i].signaledValue != 0;
    CHECK(!early, "%s: no signal before the commit (%d of %d early)", deferred ? "waiting" : "plain", early,
          kEvents);
    [cb commit];
    for (int i = 0; i < kEvents; ++i)
        missing += events[i].signaledValue != (uint64_t)i + 1;
    CHECK(!missing, "%s: every signal after the commit (%d missing)", deferred ? "waiting" : "plain",
          missing);
    gate.signaledValue = 1;
    [cb waitUntilCompleted];
}

// Command buffers committed behind an unreached wait make the queue look at that wait again. Each look
// asked for one more wake-up, and each wake-up holds the event.
static void one_wakeup_per_wait(id<MTLDevice> dev) {
    id<MTLSharedEvent> event = [dev newSharedEvent];
    id<MTLCommandQueue> queue = [dev newCommandQueue];
    __block int done = 0;
    const int later = 50;
    CFIndex before = 0, after = 0;
    @autoreleasepool {
        id<MTLCommandBuffer> first = [queue commandBuffer];
        [first encodeWaitForEvent:event value:1];
        [first commit];
    }
    before = CFGetRetainCount((__bridge CFTypeRef)event);
    for (int i = 0; i < later; ++i)
        @autoreleasepool {
            id<MTLCommandBuffer> cb = [queue commandBuffer];
            [cb addCompletedHandler:^(id<MTLCommandBuffer> c) {
              (void)c;
              __atomic_add_fetch(&done, 1, __ATOMIC_RELAXED);
            }];
            [cb commit];
        }
    after = CFGetRetainCount((__bridge CFTypeRef)event);
    CHECK(done == 0 && after == before, "one wake-up for one wait (%ld more after %d commits)",
          (long)(after - before), later);
    event.signaledValue = 1;
    CHECK(waitFor(^{
            return (BOOL)(__atomic_load_n(&done, __ATOMIC_RELAXED) == later);
          }),
          "all %d command buffers complete", later);
}

// The size of a binding is what a shader may read: it must end with the buffer.
static void offset_keeps_the_end(void) {
    id<MTLRenderCommandEncoder> pass = class_createInstance(objc_getClass("MalumV3DAppRenderEncoder"), 0);
    id<MTLBuffer> buffer = class_createInstance(objc_getClass("MalumV3DBuffer"), 0);
    const struct mfrp_draw_state *state = ivar(pass, "_st");
    uint32_t *handle = ivar(buffer, "_boHandle"), *va = ivar(buffer, "_gpuVa");
    NSUInteger *length = ivar(buffer, "_length");
    if (!state || !handle || !va || !length) {
        CHECK(NO, "encoder and buffer fields");
        return;
    }
    *handle = 7;
    *va = 0x10000;
    *length = 256;
    [pass setVertexBuffer:buffer offset:64 atIndex:3];
    [pass setFragmentBuffer:buffer offset:0 atIndex:3];
    const struct mfcs_buffer *vs = &state->vs.buffers[3], *fs = &state->fs.buffers[3];
    CHECK(vs->offset == 64 && vs->size == 192 && fs->size == 256, "bound: the rest of the buffer");
    [pass setVertexBufferOffset:128 atIndex:3];
    [pass setFragmentBufferOffset:256 atIndex:3];
    CHECK(vs->offset == 128 && vs->size == 128 && fs->size == 0, "moved: the rest of the buffer");
    [pass setVertexBufferOffset:4096 atIndex:3];
    [pass setVertexBufferOffset:0 atIndex:3];
    [pass setFragmentBufferOffset:32 atIndex:3];
    CHECK(vs->offset == 0 && vs->size == 256, "back from past the end: the whole buffer (%u bytes)",
          vs->size);
    CHECK(fs->offset == 32 && fs->size == 224, "the fragment stage has its own binding");
    *handle = 0;
}

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    @autoreleasepool {
        if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) {
            printf("dlopen failed: %s\n", dlerror());
            return 2;
        }
        id<MTLDevice> dev =
            (__bridge id)CFBridgingRetain(class_createInstance(objc_getClass(MALUM_DEVICE_CLASS), 0));
        signals_wait_for_commit(dev, NO);
        signals_wait_for_commit(dev, YES);
        one_wakeup_per_wait(dev);
        offset_keeps_the_end();
        queue_freed_by_its_last_buffer(dev);
        queue_outlives_its_buffers(dev);
    }
    puts(fails ? "FAILED" : "PASSED");
    return fails != 0;
}
