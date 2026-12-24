#include <metal_stdlib>
using namespace metal;

// The last element of a buffer of constants, at an offset that is the same for every thread.
kernel void last_compute(constant uint4 *in [[buffer(0)]], constant uint &at [[buffer(1)]],
                         device uint4 *out [[buffer(2)]], uint i [[thread_position_in_grid]]) {
    out[i] = in[at];
}

vertex float4 whole(uint v [[vertex_id]]) {
    return float4(v == 1 ? 3.0 : -1.0, v == 2 ? 3.0 : -1.0, 0.0, 1.0);
}
fragment uint4 last_fragment(constant uint4 *in [[buffer(0)]], constant uint &at [[buffer(1)]]) {
    return in[at];
}
