#include <IOKit/IOKitLib.h>
#include <assert.h>
#include "../../drivers/v3d71/v3d_jobs.h"

static size_t length = sizeof(MalumGpuInfo);
static unsigned words = MALUM_QUEUE_WORDS, version;
static int status;

static int info_reply(unsigned selector, MalumGpuInfo *out, size_t *size) {
    assert(selector == MALUM_GPU_INFO && *size == sizeof(*out));
    *out = (MalumGpuInfo){.ver=version, .iprev=7, .total_qpus=16};
    *size = length;
    return KERN_SUCCESS;
}
static int queue_reply(unsigned selector, uint64_t *stats, uint32_t *count) {
    assert(stats && selector == MALUM_QUERY_QUEUE && *count == MALUM_QUEUE_WORDS);
    *count = words;
    return status;
}
#define IOConnectCallStructMethod(c,s,p,n,o,size) info_reply(s,o,size)
#define IOConnectCallScalarMethod(c, s, p, n, o, count) ((void)(p), queue_reply(s, o, count))
#include "v3d/iokit_probe.h"
#undef IOConnectCallScalarMethod
#undef IOConnectCallStructMethod
#include "v3d/iokit_bo.h"
#include "v3d/gpu_caps.h"
#include <string.h>

int main(void) {
    MalumGpuInfo info;
    version = V3D_VERSION;
    assert(!strcmp(MALUM_GPU_ARCH_NAME, version == 42 ? "broadcom_v3d42" : "broadcom_v3d71"));
    assert(!strcmp(MALUM_GPU_FAMILY_NAME, version == 42 ? "VideoCore VI" : "VideoCore VII"));
    assert(MALUM_GPU_HAS_V3D_RENDERER == (version == 71));
    assert(MALUM_GPU_WS_TEXTURE_IN_BO(80, 1, 32, 32, 4096, 4) == (version == 42));
    assert(!MALUM_GPU_WS_TEXTURE_IN_BO(80, 1, 32, 32, 4096, 0));
    assert(MALUM_GPU_WS_TEXTURE_IN_BO(80, 1, 64, 64, 16384, 0));
    assert(malum_probe_gpu(1, &info));
    status = kIOReturnUnsupported;
    assert(!malum_probe_gpu(1, &info));
    status = 0;
    --words;
    assert(!malum_probe_gpu(1, &info));
    ++words;
    --length;
    assert(!malum_probe_gpu(1, &info));
    ++length;
    version = V3D_VERSION == 42 ? 71 : 42;
    assert(!malum_probe_gpu(1, &info));
}
