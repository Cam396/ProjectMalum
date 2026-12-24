// Vertex attributes that the pipeline describes and the vertex function declares but never reads, alone and between
// others that it reads, with and without [[vertex_id]] and [[instance_id]]. On V3D the binning and the rendering shader
// each have to read at least one value; without it the render job hangs until the kernel resets the GPU. A value that
// is loaded but not counted would shift the others. So every case is drawn twice: with the attributes, and with a
// function that computes the same values from the two ids. All pixels are compared. This program passes on an M1.
//
// Known on V3D: vertex_id and instance_id are wrong if attribute 0 isn't read while another one is (known() below).
// The compiler has to count a value for attribute 0 there. Until it does, those pictures are listed as KNOWN and don't
// fail the test; a hang or an error does. With the argument "known" only those are drawn, with "strict" none is excused.
// clang -O2 -fobjc-arc -framework Metal -framework Foundation unread_attributes.m -o unread_attributes
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { SIDE = 128, INSTANCES = 3 };

// One letter per attribute. Per vertex: - never read, v for the position and the colour, c for the colour only (the
// binning shader doesn't read it), t the same with three components. Per instance: =, i and j.
static const struct {
    const char *attributes;
    bool vertex_id, instance_id;
} kCases[] = {
    {"-", true, false},
    {"---", true, false},
    {"=", true, true},
    {"-=-", true, true},
    {"v", false, false},
    {"v", true, false},
    {"c", true, false},
    {"-v", false, false},
    {"-v", true, false},
    {"-c", true, false},
    {"--v", true, false},
    {"v-", true, false},
    {"v-v", false, false},
    {"v-v", true, false},
    {"c-c", true, false},
    {"v--c", false, false},
    {"-v-c-", true, false},
    {"-i", true, true},
    {"-j", true, true},
    {"-i", true, false},
    {"-iv", false, true},
    {"-jv", false, true},
    {"-jc", true, true},
    {"=vi", false, true},
    {"i-v", false, true},
    {"j-c", true, true},
    {"--j-v", false, true},
    {"=i=v=", true, true},
    // with the ids 8, 12 and 16 values, whole sectors of the vertex memory for the first and the last
    {"-ct", true, false},
    {"-cct", true, false},
    {"-jctt", true, true},
};

static bool per_instance(char c) {
    return c == '=' || c == 'i' || c == 'j';
}
static bool is_read(char c) {
    return c != '-' && c != '=';
}
static bool known(const char *a, bool ids) {
    if (!ids || is_read(a[0])) return false;
    while (*a && !is_read(*a))
        a++;
    return *a;
}

// place() and corner() are the same in the shader and here
static void place(unsigned i, float *p) {
    p[0] = i % 3 == 1 ? .75f : -.75f;
    p[1] = (i % 3 == 2 ? .5f : 0) + .5f * (i / 3) - .75f;
}
static void corner(unsigned n, float *p) {
    p[0] = n & 1 ? .5f : -.5f;
    p[1] = n & 2 ? .5f : -.5f;
}
static NSString *const kHead =
    @"#include <metal_stdlib>\nusing namespace metal;\n"
     "struct Out { float4 p [[position]]; float4 c; };\n"
     "static float2 place(uint i) { return float2(i % 3 == 1 ? .75 : -.75, (i % 3 == 2 ? .5 : 0) + .5 * (i / "
     "3) - .75); }\n"
     "static float2 corner(uint n) { return float2(n & 1 ? .5 : -.5, n & 2 ? .5 : -.5); }\n"
     "fragment float4 colour(Out in [[stage_in]]) { return in.c; }\n";

static NSString *function(const char *name, const char *attributes, bool vid, bool iid, bool reference) {
    NSMutableString *in = [NSMutableString stringWithString:@"struct In {"], *body = [NSMutableString string];
    unsigned at_vertex = vid, at_instance = iid;
    for (unsigned k = 0; attributes[k]; k++) {
        const char c = attributes[k];
        // what is never read has different sizes
        [in appendFormat:@" float%u a%u [[attribute(%u)]];", c == 't' ? 3 : is_read(c) ? 4 : 2 + k % 3, k, k];
        if (!is_read(c)) continue;
        NSString *v = reference ? [NSString stringWithFormat:@"float4(%s, %u / 16., (%s + 1) / 16.)",
                                                             per_instance(c) ? "corner(n)" : "place(i)",
                                                             k + 1, per_instance(c) ? "n" : "i"]
                                : [NSString stringWithFormat:c == 't' ? @"in.a%u.xyzz" : @"in.a%u", k];
        [body appendFormat:@" { float4 v = %@; c.x += v.z;%s%s }", v, c == 't' ? "" : " c.y += v.w;",
                           c == 'v'   ? " p += v.xy;"
                           : c == 'i' ? " q += v.xy;"
                                      : ""];
        at_vertex += c == 'v';
        at_instance += c == 'i';
    }
    [in appendString:@" };\n"];
    if (vid) [body appendString:@" p += place(i); c.z += i / 32.;"];
    if (iid) [body appendString:@" q += corner(n); c.z += n / 8.;"];
    return [NSString
        stringWithFormat:@"%@%@vertex Out %s(%s%s%s) { float2 p = 0, q = 0; float3 c = 0;%@"
                          " return {float4(p / %u * .4 + q / %u, .5, 1), float4(.5 + c * .5, 1)}; }\n",
                         kHead, reference ? @"" : in, name, reference ? "" : "In in [[stage_in]]",
                         vid || reference ? (reference ? "uint i [[vertex_id]]" : ", uint i [[vertex_id]]")
                                          : "",
                         iid || reference ? ", uint n [[instance_id]]" : "", body, at_vertex ?: 1,
                         at_instance ?: 1];
}

static id<MTLDevice> gDevice;
static id<MTLCommandQueue> gQueue;
static id<MTLTexture> gTarget;

static bool draw(NSString *source, const char *attributes, bool lines, uint8_t *px, NSString **why) {
    NSError *err = nil;
    id<MTLLibrary> lib = [gDevice newLibraryWithSource:source options:nil error:&err];
    if (!lib) return *why = err.localizedDescription, false;
    MTLRenderPipelineDescriptor *d = [MTLRenderPipelineDescriptor new];
    d.vertexFunction = [lib newFunctionWithName:@"vert"];
    d.fragmentFunction = [lib newFunctionWithName:@"colour"];
    d.colorAttachments[0].pixelFormat = gTarget.pixelFormat;
    const unsigned count = attributes ? (unsigned)strlen(attributes) : 0;
    id<MTLBuffer> data[2] = {nil, nil};
    if (count) {
        MTLVertexDescriptor *vd = [MTLVertexDescriptor vertexDescriptor];
        for (unsigned k = 0; k < count; k++) {
            const bool inst = per_instance(attributes[k]);
            static const MTLVertexFormat formats[3] = {MTLVertexFormatFloat2, MTLVertexFormatFloat3,
                                                       MTLVertexFormatFloat4};
            vd.attributes[k].format = attributes[k] == 't'     ? MTLVertexFormatFloat3
                                      : is_read(attributes[k]) ? MTLVertexFormatFloat4
                                                               : formats[k % 3];
            vd.attributes[k].offset = 16 * k;
            vd.attributes[k].bufferIndex = inst;
            vd.layouts[inst].stride = 16 * count;
            vd.layouts[inst].stepFunction =
                inst ? MTLVertexStepFunctionPerInstance : MTLVertexStepFunctionPerVertex;
            if (!data[inst])
                data[inst] = [gDevice newBufferWithLength:4096 options:MTLResourceStorageModeShared];
            for (unsigned n = 0; n < 9; n++) {
                float *v = (float *)data[inst].contents + (n * count + k) * 4;
                if (!is_read(attributes[k])) { // must not turn up anywhere
                    v[0] = v[1] = v[2] = v[3] = 77;
                    continue;
                }
                (inst ? corner : place)(n, v);
                v[2] = (k + 1) / 16.f;
                v[3] = (n + 1) / 16.f;
            }
        }
        d.vertexDescriptor = vd;
    }
    id<MTLRenderPipelineState> pso = [gDevice newRenderPipelineStateWithDescriptor:d error:&err];
    if (!pso) return *why = err.localizedDescription, false;
    MTLRenderPassDescriptor *rp = [MTLRenderPassDescriptor renderPassDescriptor];
    rp.colorAttachments[0].texture = gTarget;
    rp.colorAttachments[0].loadAction = MTLLoadActionClear;
    rp.colorAttachments[0].clearColor = MTLClearColorMake(0, 0, 0, 0);
    rp.colorAttachments[0].storeAction = MTLStoreActionStore;
    id<MTLCommandBuffer> cb = [gQueue commandBuffer];
    id<MTLRenderCommandEncoder> e = [cb renderCommandEncoderWithDescriptor:rp];
    [e setRenderPipelineState:pso];
    for (int i = 0; i < 2; i++)
        if (data[i]) [e setVertexBuffer:data[i] offset:0 atIndex:i];
    [e drawPrimitives:lines ? MTLPrimitiveTypeLine : MTLPrimitiveTypeTriangle
          vertexStart:0
          vertexCount:lines ? 6 : 9
        instanceCount:INSTANCES];
    [e endEncoding];
    [cb commit];
    [cb waitUntilCompleted];
    if (cb.status != MTLCommandBufferStatusCompleted)
        return *why = cb.error.localizedDescription ?: @"not completed", false;
    [gTarget getBytes:px bytesPerRow:SIDE * 4 fromRegion:MTLRegionMake2D(0, 0, SIDE, SIDE) mipmapLevel:0];
    return true;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        setvbuf(stdout, NULL, _IOLBF, 0);
        gDevice = MTLCreateSystemDefaultDevice();
        gQueue = [gDevice newCommandQueue];
        printf("device %s\n", gDevice.name.UTF8String);
        MTLTextureDescriptor *td =
            [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
                                                               width:SIDE
                                                              height:SIDE
                                                           mipmapped:NO];
        td.usage = MTLTextureUsageRenderTarget;
        td.storageMode = MTLStorageModeShared;
        gTarget = [gDevice newTextureWithDescriptor:td];
        static uint8_t got[SIDE * SIDE * 4], want[SIDE * SIDE * 4];
        const bool only_known = argc > 1 && !strcmp(argv[1], "known"),
                   strict = argc > 1 && !strcmp(argv[1], "strict");
        const bool v3d = [gDevice.name containsString:@"V3D"];
        int bad = 0, cases = 0, excused = 0;
        for (unsigned t = 0; t < sizeof(kCases) / sizeof(kCases[0]); t++) {
            const char *a = kCases[t].attributes;
            const bool vid = kCases[t].vertex_id, iid = kCases[t].instance_id;
            const bool is_known = known(a, vid || iid);
            if (only_known && !is_known) continue;
            for (int lines = 0; lines < 2; lines++, cases++) {
                NSString *why = nil;
                unsigned drawn = 0, wrong = 0, sum = 2166136261u;
                bool ok = draw(function("vert", a, vid, iid, true), NULL, lines, want, &why) &&
                          draw(function("vert", a, vid, iid, false), a, lines, got, &why);
                for (unsigned i = 0; ok && i < SIDE * SIDE; i++) {
                    int most = 0;
                    for (int c = 0; c < 4; c++)
                        most = MAX(most, abs(got[i * 4 + c] - want[i * 4 + c]));
                    drawn += want[i * 4 + 2] != 0;
                    wrong += most > 1;
                }
                for (unsigned i = 0; ok && i < sizeof(got); i++)
                    sum = (sum ^ got[i]) * 16777619;
                const bool excuse = ok && drawn && wrong && is_known && v3d && !strict;
                ok = ok && drawn && !wrong;
                bad += !ok && !excuse;
                excused += excuse;
                printf("%s %-6s%s%s, %s: %u pixels, %u wrong, sum %08x%s%s\n",
                       ok       ? "ok   "
                       : excuse ? "KNOWN"
                                : "BAD  ",
                       a, vid ? " vertex_id" : "", iid ? " instance_id" : "", lines ? "lines" : "triangles",
                       drawn, wrong, sum, why ? ", " : "", why.UTF8String ?: "");
            }
        }
        printf("%s %d/%d, %d known\n", bad ? "FAIL" : "PASS", cases - bad - excused, cases, excused);
        return bad != 0;
    }
}
