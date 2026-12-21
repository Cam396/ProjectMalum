#include <metal_stdlib>
using namespace metal;
// a pointer chosen between two thread arrays, read and written through
kernel void sel_rw(device const uint *in [[buffer(0)]], device uint *out [[buffer(1)]], uint i [[thread_position_in_grid]]) {
  uint a[8], b[8]; for (uint k = 0; k < 8; k++) { a[k] = in[(i + k) & 255]; b[k] = in[(i * 3 + k) & 255] ^ 0x5a5a; }
  thread uint *p = (in[i & 255] & 1) ? a : b; p[i & 7] += 1000; uint s = 0;
  for (uint k = 0; k < 8; k++) s = s * 31 + a[k] * 7 + b[k];
  out[i] = s; }
// two arrays of different sizes swapped round a loop, as in an iterative transform
kernel void phi_swap(device const uint *in [[buffer(0)]], device uint *out [[buffer(1)]], uint i [[thread_position_in_grid]]) {
  uint a[8], b[12]; for (uint k = 0; k < 8; k++) a[k] = in[(i + k) & 255]; for (uint k = 0; k < 12; k++) b[k] = k;
  thread uint *s = a, *d = b; uint n = 1 + (in[i & 255] & 3);
  for (uint r = 0; r < n; r++) { for (uint k = 0; k < 8; k++) d[k] = s[(k + r + i) & 7] * 3 + s[k ^ 1]; thread uint *t = s; s = d; d = t; }
  uint h = 0; for (uint k = 0; k < 8; k++) h = h * 31 + s[k];
  out[i] = h; }
// device buffer pointers kept in two thread arrays, one of them chosen at run time
kernel void sel_ptrs(device const uint *in [[buffer(0)]], device uint *out [[buffer(1)]], device const uint *in2 [[buffer(2)]], uint i [[thread_position_in_grid]]) {
  device const uint *a[2] = {in, in2}, *b[2] = {in2, in};
  device const uint *thread *p = (i & 2) ? a : b;
  out[i] = p[i & 1][i & 255]; }
// four-bit rows unpacked into one of two float blocks, then a dot product
kernel void sel_dot(device const uint *in [[buffer(0)]], device uint *out [[buffer(1)]], uint i [[thread_position_in_grid]]) {
  float4 lo[4], hi[4]; uint w = in[i & 255];
  for (uint k = 0; k < 4; k++) { uint v = in[(i + k) & 255];
    lo[k] = float4(v & 15, (v >> 4) & 15, (v >> 8) & 15, (v >> 12) & 15) - 8; hi[k] = float4((v >> 16) & 15, (v >> 20) & 15, (v >> 24) & 15, v >> 28) - 8; }
  thread const float4 *p = (w & 16) ? hi : lo; float s = 0; for (uint k = 0; k < 4; k++) s += dot(p[(k + w) & 3], lo[k] + 1);
  out[i] = as_type<uint>(s); }
