// Host test: SpriteKit on the plug-in's device, without any V3D (the accelerator is the stand-in of webgl_host_test.m, so
// shaders are compiled and command lists are written, but no pixel is drawn). An SKView is made, which unwraps the device
// for as long as it has an -originalObject, and SpriteKit draws scenes of 0 and of 200 moving sprites.
// "control" as second argument runs the same on this Mac's own device and also looks at the pixels.
#import <AppKit/AppKit.h>
#import <Metal/Metal.h>
#import <SpriteKit/SpriteKit.h>
#include <dlfcn.h>
#include <mach/mach.h>
#import <objc/message.h>
#import <objc/runtime.h>
#include <signal.h>
#include <unistd.h>
static int fails;
#define CHECK(c, ...)                                                                                        \
    do {                                                                                                     \
        const BOOL ok_ = (c);                                                                                \
        printf(ok_ ? "ok   " : "FAIL ");                                                                     \
        printf(__VA_ARGS__);                                                                                 \
        printf("\n");                                                                                        \
        if (!ok_) ++fails;                                                                                   \
    } while (0)
extern mach_port_t gWebGLHostAccelerator;
extern id<MTLDevice> gWebGLHostDevice;
extern unsigned gWebGLHostJobs[4], gWebGLHostStray;
enum { SIDE = 512, FRAMES = 5 };
static const char *gStep = "start";

static void late(int sig) {
    (void)sig;
    dprintf(1, "FAIL no end after 60 s: %s\n", gStep);
    _exit(1);
}

static SKScene *scene_of(unsigned sprites) {
    SKScene *s = [SKScene sceneWithSize:CGSizeMake(SIDE, SIDE)];
    s.backgroundColor = NSColor.blackColor;
    for (unsigned i = 0; i < sprites; ++i) {
        SKSpriteNode *n = [SKSpriteNode spriteNodeWithColor:NSColor.greenColor size:CGSizeMake(12, 12)];
        n.position = CGPointMake(16 + i % 20 * 25, 16 + i / 20 * 50);
        [n runAction:[SKAction repeatActionForever:[SKAction rotateByAngle:1 duration:1]]];
        [s addChild:n];
    }
    return s;
}

// The sprites that can be seen, from the green pixels of the last frame.
static unsigned lit(id<MTLTexture> t) {
    static uint32_t px[SIDE * SIDE];
    unsigned n = 0;
    [t getBytes:px bytesPerRow:SIDE * 4 fromRegion:MTLRegionMake2D(0, 0, SIDE, SIDE) mipmapLevel:0];
    for (unsigned i = 0; i < SIDE * SIDE; ++i)
        n += (px[i] >> 8 & 0xff) > 128 && (px[i] >> 16 & 0xff) < 128;
    return n / (12 * 12);
}

static void draw(id<MTLDevice> dev, unsigned sprites, BOOL control) {
    gStep = "drawing a scene";
    SKRenderer *r = [SKRenderer rendererWithDevice:dev];
    r.scene = scene_of(sprites);
    r.showsDrawCount = NO;
    MTLTextureDescriptor *td =
        [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                           width:SIDE
                                                          height:SIDE
                                                       mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    td.storageMode = MTLStorageModeShared;
    id<MTLTexture> t = [dev newTextureWithDescriptor:td];
    id<MTLCommandQueue> q = [dev newCommandQueue];
    const unsigned jobs = gWebGLHostJobs[0];
    unsigned done = 0;
    for (unsigned f = 0; f < FRAMES; ++f) {
        [r updateAtTime:1.0 + f / 60.0];
        MTLRenderPassDescriptor *p = [MTLRenderPassDescriptor renderPassDescriptor];
        p.colorAttachments[0].texture = t;
        p.colorAttachments[0].loadAction = MTLLoadActionClear;
        p.colorAttachments[0].storeAction = MTLStoreActionStore;
        id<MTLCommandBuffer> b = [q commandBuffer];
        [r renderWithViewport:CGRectMake(0, 0, SIDE, SIDE) commandBuffer:b renderPassDescriptor:p];
        [b commit];
        [b waitUntilCompleted];
        done += b.status == MTLCommandBufferStatusCompleted && !b.error;
    }
    CHECK(done == FRAMES, "%u sprites: %u of %u frames completed", sprites, done, FRAMES);
    if (control)
        CHECK(lit(t) >= sprites * 9 / 10 && lit(t) <= sprites * 11 / 10, "about %u sprites can be seen",
              lit(t));
    else
        CHECK(gWebGLHostJobs[0] - jobs >= FRAMES, "%u render jobs", gWebGLHostJobs[0] - jobs);
}

int main(int argc, char **argv) {
    setbuf(stdout, NULL);
    const BOOL control = argc > 2 && !strcmp(argv[2], "control");
    @autoreleasepool {
        id<MTLDevice> dev;
        if (control) {
            dev = MTLCreateSystemDefaultDevice();
        } else {
            if (argc < 2 || !dlopen(argv[1], RTLD_NOW)) {
                printf("dlopen failed: %s\n", dlerror());
                return 2;
            }
            mach_port_allocate(mach_task_self(), MACH_PORT_RIGHT_RECEIVE, &gWebGLHostAccelerator);
            dev = ((id(*)(id, SEL, mach_port_t))objc_msgSend)([objc_getClass(MALUM_DEVICE_CLASS) alloc],
                                                              sel_registerName("initWithAcceleratorPort:"),
                                                              gWebGLHostAccelerator);
            gWebGLHostDevice = dev;
        }
        if (!dev) return 1;
        CHECK(![dev respondsToSelector:sel_registerName("originalObject")], "the device wraps no other one");
        signal(SIGALRM, late);
        alarm(60);
        gStep = "making an SKView";
        SKView *v = [[SKView alloc] initWithFrame:NSMakeRect(0, 0, SIDE, SIDE)];
        CHECK(v != nil, "an SKView");
        gStep = "presenting a scene";
        [v presentScene:scene_of(200)];
        CHECK(v.scene.children.count == 200, "it takes a scene of 200 sprites");
        draw(dev, 0, control);
        draw(dev, 200, control);
        [v presentScene:nil];
        if (!control) CHECK(!gWebGLHostStray, "no job names a buffer that is gone (%u)", gWebGLHostStray);
        printf("%s\n", fails ? "FAILED" : "PASSED");
    }
    return fails != 0;
}
