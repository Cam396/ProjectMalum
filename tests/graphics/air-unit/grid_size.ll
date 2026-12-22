; Kernels that store one of the dispatch's sizes per thread: out[(g.z * 64 + g.y) * 64 + g.x] = value.
;
; SPDX-License-Identifier: MIT
;
;     kernel void grid(device packed_uint3 *out [[buffer(0)]] (16 bytes apart), uint3 v [[threads_per_grid]],
;                      uint3 g [[thread_position_in_grid]])
source_filename = "grid_size"
target triple = "air64-apple-darwin16.5.0"

define void @grid(ptr addrspace(1) %out, <3 x i32> %v, <3 x i32> %g) {
  %x = extractelement <3 x i32> %g, i32 0
  %y = extractelement <3 x i32> %g, i32 1
  %z = extractelement <3 x i32> %g, i32 2
  %slice = shl i32 %z, 6
  %row = add i32 %slice, %y
  %rows = shl i32 %row, 6
  %at = add i32 %rows, %x
  %wide = zext i32 %at to i64
  %p = getelementptr [4 x i32], ptr addrspace(1) %out, i64 %wide
  %v0 = extractelement <3 x i32> %v, i32 0
  %p0 = getelementptr i32, ptr addrspace(1) %p, i64 0
  store i32 %v0, ptr addrspace(1) %p0, align 4
  %v1 = extractelement <3 x i32> %v, i32 1
  %p1 = getelementptr i32, ptr addrspace(1) %p, i64 1
  store i32 %v1, ptr addrspace(1) %p1, align 4
  %v2 = extractelement <3 x i32> %v, i32 2
  %p2 = getelementptr i32, ptr addrspace(1) %p, i64 2
  store i32 %v2, ptr addrspace(1) %p2, align 4
  ret void
}

define void @group(ptr addrspace(1) %out, <3 x i32> %v, <3 x i32> %g) {
  %x = extractelement <3 x i32> %g, i32 0
  %y = extractelement <3 x i32> %g, i32 1
  %z = extractelement <3 x i32> %g, i32 2
  %slice = shl i32 %z, 6
  %row = add i32 %slice, %y
  %rows = shl i32 %row, 6
  %at = add i32 %rows, %x
  %wide = zext i32 %at to i64
  %p = getelementptr [4 x i32], ptr addrspace(1) %out, i64 %wide
  %v0 = extractelement <3 x i32> %v, i32 0
  %p0 = getelementptr i32, ptr addrspace(1) %p, i64 0
  store i32 %v0, ptr addrspace(1) %p0, align 4
  %v1 = extractelement <3 x i32> %v, i32 1
  %p1 = getelementptr i32, ptr addrspace(1) %p, i64 1
  store i32 %v1, ptr addrspace(1) %p1, align 4
  %v2 = extractelement <3 x i32> %v, i32 2
  %p2 = getelementptr i32, ptr addrspace(1) %p, i64 2
  store i32 %v2, ptr addrspace(1) %p2, align 4
  ret void
}

define void @nominal(ptr addrspace(1) %out, <3 x i32> %v, <3 x i32> %g) {
  %x = extractelement <3 x i32> %g, i32 0
  %y = extractelement <3 x i32> %g, i32 1
  %z = extractelement <3 x i32> %g, i32 2
  %slice = shl i32 %z, 6
  %row = add i32 %slice, %y
  %rows = shl i32 %row, 6
  %at = add i32 %rows, %x
  %wide = zext i32 %at to i64
  %p = getelementptr [4 x i32], ptr addrspace(1) %out, i64 %wide
  %v0 = extractelement <3 x i32> %v, i32 0
  %p0 = getelementptr i32, ptr addrspace(1) %p, i64 0
  store i32 %v0, ptr addrspace(1) %p0, align 4
  %v1 = extractelement <3 x i32> %v, i32 1
  %p1 = getelementptr i32, ptr addrspace(1) %p, i64 1
  store i32 %v1, ptr addrspace(1) %p1, align 4
  %v2 = extractelement <3 x i32> %v, i32 2
  %p2 = getelementptr i32, ptr addrspace(1) %p, i64 2
  store i32 %v2, ptr addrspace(1) %p2, align 4
  ret void
}

define void @index(ptr addrspace(1) %out, i32 %v, <3 x i32> %g) {
  %x = extractelement <3 x i32> %g, i32 0
  %y = extractelement <3 x i32> %g, i32 1
  %z = extractelement <3 x i32> %g, i32 2
  %slice = shl i32 %z, 6
  %row = add i32 %slice, %y
  %rows = shl i32 %row, 6
  %at = add i32 %rows, %x
  %wide = zext i32 %at to i64
  %p = getelementptr [4 x i32], ptr addrspace(1) %out, i64 %wide
  store i32 %v, ptr addrspace(1) %p, align 4
  ret void
}

!air.kernel = !{!3, !4, !5, !6}
!air.version = !{!1}
!air.language_version = !{!2}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @grid, !7, !8}
!4 = !{ptr @group, !7, !9}
!5 = !{ptr @nominal, !7, !10}
!6 = !{ptr @index, !7, !11}
!7 = !{}
!8 = !{!12, !13, !17}
!9 = !{!12, !14, !17}
!10 = !{!12, !15, !17}
!11 = !{!12, !16, !17}
!12 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!13 = !{i32 1, !"air.threads_per_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"v"}
!14 = !{i32 1, !"air.threads_per_threadgroup", !"air.arg_type_name", !"uint3", !"air.arg_name", !"v"}
!15 = !{i32 1, !"air.dispatch_threads_per_threadgroup", !"air.arg_type_name", !"uint3", !"air.arg_name", !"v"}
!16 = !{i32 1, !"air.thread_index_in_threadgroup", !"air.arg_type_name", !"uint", !"air.arg_name", !"v"}
!17 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"g"}
