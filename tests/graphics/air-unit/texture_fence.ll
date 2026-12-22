; A kernel that reads a texel, writes it, fences and reads it again.
; expected: every texel ends as (2 * old + 1) + old, component by component.
;
; SPDX-License-Identifier: MIT
;
;     kernel void fence_twice(texture2d<uint, access::read_write> t [[texture(0)]],
;                             uint2 gid [[thread_position_in_grid]]) {
;         uint4 old = t.read(gid); t.write(2 * old + 1, gid); t.fence();
;         t.write(t.read(gid) + old, gid); }
source_filename = "texture_fence"
target triple = "air64-apple-darwin16.5.0"

declare ptr addrspace(2) @air.get_read_sampler()
declare { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1), ptr addrspace(2), <2 x i32>, <2 x i32>, i32, i32)
declare void @air.write_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, <4 x i32>, i32, i32)
declare void @air.fence_texture_2d(ptr addrspace(1))

define void @fence_twice(ptr addrspace(1) %t, <2 x i32> %gid) {
  %s = call ptr addrspace(2) @air.get_read_sampler()
  %r0 = call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x i32> %gid, <2 x i32> zeroinitializer, i32 0, i32 3)
  %old = extractvalue { <4 x i32>, i8 } %r0, 0
  %twice = shl <4 x i32> %old, <i32 1, i32 1, i32 1, i32 1>
  %new = add <4 x i32> %twice, <i32 1, i32 1, i32 1, i32 1>
  call void @air.write_texture_2d.u.v4i32(ptr addrspace(1) %t, <2 x i32> %gid, <4 x i32> %new, i32 0, i32 3)
  call void @air.fence_texture_2d(ptr addrspace(1) %t)
  %r1 = call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %t, ptr addrspace(2) %s, <2 x i32> %gid, <2 x i32> zeroinitializer, i32 0, i32 3)
  %back = extractvalue { <4 x i32>, i8 } %r1, 0
  %sum = add <4 x i32> %back, %old
  call void @air.write_texture_2d.u.v4i32(ptr addrspace(1) %t, <2 x i32> %gid, <4 x i32> %sum, i32 0, i32 3)
  ret void
}

!air.kernel = !{!3}
!air.version = !{!1}
!air.language_version = !{!2}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @fence_twice, !4, !5}
!4 = !{}
!5 = !{!6, !7}
!6 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.arg_type_name", !"texture2d<uint, read_write>", !"air.arg_name", !"t"}
!7 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
