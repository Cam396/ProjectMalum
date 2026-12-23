// Exercise retained textures through the loaded plug-in's Metal selectors.
// No Pi or Metal device is needed for encoder ownership checks.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <objc/runtime.h>
#include <assert.h>
#include <dlfcn.h>
#include <stdio.h>

static id<MTLTexture> texture(void) {
    return class_createInstance(objc_getClass("MalumV3DTexture"), 0);
}

static id<MTLRenderCommandEncoder> encoder(void) {
    return class_createInstance(objc_getClass("MalumV3DRenderCommandEncoder"), 0);
}

static void direct(void) {
    id<MTLRenderCommandEncoder> pass = encoder();
    __weak id first, second, clipped;
    @autoreleasepool {
        id<MTLTexture> textures[] = {texture(), texture(), texture()};
        first = textures[0];
        second = textures[1];
        clipped = textures[2];
        [pass setFragmentTextures:textures withRange:NSMakeRange(30, 3)];
        [pass setVertexTextures:textures withRange:NSMakeRange(15, 3)];
        [pass setFragmentTexture:textures[1] atIndex:31];
        [pass setVertexTexture:textures[2] atIndex:16];
    }
    @autoreleasepool {
        assert(first && second && !clipped);
        [pass setFragmentTexture:nil atIndex:30];
        [pass setFragmentTexture:(id)[NSObject new] atIndex:31];
    }
    @autoreleasepool {
        assert(first && !second);
        [pass setVertexTexture:nil atIndex:15];
    }
    assert(!first);
}

static void overflow(void) {
    id<MTLRenderCommandEncoder> pass = encoder();
    __weak id original, replacement;
    @autoreleasepool {
        id<MTLTexture> pair[] = {texture(), texture()};
        original = pair[0];
        replacement = pair[1];
        [pass setFragmentTexture:pair[0] atIndex:0];
        [pass setFragmentTextures:pair withRange:NSMakeRange(NSUIntegerMax, 2)];
    }
    @autoreleasepool {
        assert(original && !replacement);
        [pass setFragmentTexture:nil atIndex:0];
    }
    assert(!original);
}

static void references(void) {
    __weak id first, last, excess, unrelated;
    @autoreleasepool {
        id<MTLRenderCommandEncoder> pass = encoder();
        @autoreleasepool {
            id<MTLResource> resources[33];
            for (unsigned i = 0; i < 33; ++i) resources[i] = texture();
            first = resources[0];
            last = resources[31];
            excess = resources[32];
            id other = [NSObject new];
            unrelated = other;
            [pass useResource:other usage:MTLResourceUsageRead stages:MTLRenderStageVertex];
            [pass useResource:resources[0] usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
            [pass useResources:resources count:33 usage:MTLResourceUsageRead stages:MTLRenderStageFragment];
        }
        assert(first && last && !excess && !unrelated);
        [pass setVertexTexture:nil atIndex:0];
    }
    assert(!first && !last);
}

// The encoder apps get: taking a texture out of a slot is legal, and so is a slot that never had one.
static void app_slots(void) {
    id<MTLRenderCommandEncoder> pass = class_createInstance(objc_getClass("MalumV3DAppRenderEncoder"), 0);
    id<MTLTexture> none[] = {nil, nil};
    assert(pass);
    [pass setVertexTexture:nil atIndex:0];
    [pass setFragmentTexture:nil atIndex:0];
    [pass setVertexTextures:none withRange:NSMakeRange(0, 2)];
    [pass setFragmentTextures:none withRange:NSMakeRange(0, 2)];
    [pass setFragmentTexture:(id)[NSObject new] atIndex:0];
    [pass setFragmentTexture:nil atIndex:0];
}

int main(int argc, char **argv) {
    @autoreleasepool {
        assert(argc == 2 && dlopen(argv[1], RTLD_NOW));
        direct();
        overflow();
        references();
        app_slots();
        puts("PASSED texture slots, range clipping, indirect reference limits and release");
    }
}
