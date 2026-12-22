; Vectors of a length NIR does not have (it has 1 to 5, 8 and 16 components), read back by test_air_values.c:
; each kernel moves elements of buffer 0 to buffer 1. LLVM's InstCombine makes such vectors itself: ushort(p.y) of a
; uint3 p (odd_trunc) becomes element 2 of p as <6 x i16>.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

define void @odd_ushort3(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load <3 x i32>, ptr addrspace(2) %in, align 16
  %h = bitcast <3 x i32> %x to <6 x i16>
  %y = shufflevector <6 x i16> %h, <6 x i16> poison, <3 x i32> <i32 0, i32 2, i32 4>
  store <3 x i16> %y, ptr addrspace(1) %out, align 8
  ret void
}

define void @odd_ushort(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load <3 x i32>, ptr addrspace(2) %in, align 16
  %h = bitcast <3 x i32> %x to <6 x i16>
  %y = extractelement <6 x i16> %h, i64 4
  store i16 %y, ptr addrspace(1) %out, align 2
  ret void
}

define void @odd_build(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %p0 = getelementptr inbounds i16, ptr addrspace(2) %in, i64 0
  %e0 = load i16, ptr addrspace(2) %p0, align 2
  %v0 = insertelement <6 x i16> undef, i16 %e0, i64 0
  %p1 = getelementptr inbounds i16, ptr addrspace(2) %in, i64 1
  %e1 = load i16, ptr addrspace(2) %p1, align 2
  %v1 = insertelement <6 x i16> %v0, i16 %e1, i64 1
  %p2 = getelementptr inbounds i16, ptr addrspace(2) %in, i64 2
  %e2 = load i16, ptr addrspace(2) %p2, align 2
  %v2 = insertelement <6 x i16> %v1, i16 %e2, i64 2
  %p3 = getelementptr inbounds i16, ptr addrspace(2) %in, i64 3
  %e3 = load i16, ptr addrspace(2) %p3, align 2
  %v3 = insertelement <6 x i16> %v2, i16 %e3, i64 3
  %p4 = getelementptr inbounds i16, ptr addrspace(2) %in, i64 4
  %e4 = load i16, ptr addrspace(2) %p4, align 2
  %v4 = insertelement <6 x i16> %v3, i16 %e4, i64 4
  %p5 = getelementptr inbounds i16, ptr addrspace(2) %in, i64 5
  %e5 = load i16, ptr addrspace(2) %p5, align 2
  %v5 = insertelement <6 x i16> %v4, i16 %e5, i64 5
  %y = bitcast <6 x i16> %v5 to <3 x i32>
  store <3 x i32> %y, ptr addrspace(1) %out, align 16
  ret void
}

define void @odd_constant(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load <7 x i32>, ptr addrspace(2) %in, align 4
  %y = add <7 x i32> %x, <i32 1, i32 2, i32 3, i32 4, i32 5, i32 6, i32 7>
  store <7 x i32> %y, ptr addrspace(1) %out, align 4
  ret void
}

define void @odd_zero(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load i16, ptr addrspace(2) %in, align 2
  %y = insertelement <6 x i16> zeroinitializer, i16 %x, i64 1
  store <6 x i16> %y, ptr addrspace(1) %out, align 2
  ret void
}

define void @odd_thread(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %a = alloca [4 x i32], align 16
  %x = load <3 x i32>, ptr addrspace(2) %in, align 16
  store <3 x i32> %x, ptr %a, align 16
  %h = load <6 x i16>, ptr %a, align 16
  store <6 x i16> %h, ptr %a, align 16
  %y = load <3 x i32>, ptr %a, align 16
  store <3 x i32> %y, ptr addrspace(1) %out, align 16
  ret void
}

define void @odd_join(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load <3 x i32>, ptr addrspace(2) %in, align 16
  %p = getelementptr inbounds i32, ptr addrspace(2) %in, i64 3
  %z = load <3 x i32>, ptr addrspace(2) %p, align 4
  %a = shufflevector <3 x i32> %x, <3 x i32> %z, <6 x i32> <i32 0, i32 1, i32 2, i32 3, i32 4, i32 5>
  %b = shufflevector <3 x i32> %x, <3 x i32> %z, <6 x i32> <i32 5, i32 4, i32 3, i32 2, i32 1, i32 0>
  %y = shufflevector <6 x i32> %a, <6 x i32> %b, <4 x i32> <i32 5, i32 6, i32 11, i32 1>
  store <4 x i32> %y, ptr addrspace(1) %out, align 16
  ret void
}

define void @odd_long(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load <6 x i64>, ptr addrspace(2) %in, align 8
  %h = lshr <6 x i64> %x, <i64 32, i64 32, i64 32, i64 32, i64 32, i64 32>
  %y = trunc <6 x i64> %h to <6 x i32>
  store <6 x i32> %y, ptr addrspace(1) %out, align 4
  ret void
}

define void @odd_bytes(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load <9 x i8>, ptr addrspace(2) %in, align 1
  store <9 x i8> %x, ptr addrspace(1) %out, align 1
  ret void
}

define void @odd_phi(ptr addrspace(2) %in, ptr addrspace(1) %out) {
entry:
  %x = load <3 x i32>, ptr addrspace(2) %in, align 16
  %h = bitcast <3 x i32> %x to <6 x i16>
  %f = extractelement <3 x i32> %x, i64 0
  %c = icmp eq i32 %f, 0
  br i1 %c, label %then, label %end
then:
  br label %end
end:
  %y = phi <6 x i16> [ zeroinitializer, %then ], [ %h, %entry ]
  store <6 x i16> %y, ptr addrspace(1) %out, align 2
  ret void
}

define void @odd_index(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load <3 x i32>, ptr addrspace(2) %in, align 16
  %h = bitcast <3 x i32> %x to <6 x i16>
  %f = extractelement <3 x i32> %x, i64 0
  %i = and i32 %f, 5
  %y = extractelement <6 x i16> %h, i32 %i
  %w = insertelement <6 x i16> %h, i16 %y, i32 5
  store <6 x i16> %w, ptr addrspace(1) %out, align 2
  ret void
}

define void @odd_trunc(ptr addrspace(2) %in, ptr addrspace(1) %out) {
  %x = load <3 x i32>, ptr addrspace(2) %in, align 16
  %e0 = extractelement <3 x i32> %x, i64 0
  %t0 = trunc i32 %e0 to i16
  %m0 = add i16 %t0, 1
  %w0 = zext i16 %m0 to i32
  %p0 = getelementptr inbounds i32, ptr addrspace(1) %out, i64 0
  store i32 %w0, ptr addrspace(1) %p0, align 4
  %e1 = extractelement <3 x i32> %x, i64 1
  %t1 = trunc i32 %e1 to i16
  %m1 = add i16 %t1, 2
  %w1 = zext i16 %m1 to i32
  %p1 = getelementptr inbounds i32, ptr addrspace(1) %out, i64 1
  store i32 %w1, ptr addrspace(1) %p1, align 4
  %e2 = extractelement <3 x i32> %x, i64 2
  %t2 = trunc i32 %e2 to i16
  %m2 = add i16 %t2, 3
  %w2 = zext i16 %m2 to i32
  %p2 = getelementptr inbounds i32, ptr addrspace(1) %out, i64 2
  store i32 %w2, ptr addrspace(1) %p2, align 4
  ret void
}

!air.kernel = !{!0, !1, !2, !3, !4, !5, !6, !7, !8, !9, !10, !15}
!0 = !{ptr @odd_ushort3, !11, !12}
!1 = !{ptr @odd_ushort, !11, !12}
!2 = !{ptr @odd_build, !11, !12}
!3 = !{ptr @odd_constant, !11, !12}
!4 = !{ptr @odd_zero, !11, !12}
!5 = !{ptr @odd_thread, !11, !12}
!6 = !{ptr @odd_join, !11, !12}
!7 = !{ptr @odd_long, !11, !12}
!8 = !{ptr @odd_bytes, !11, !12}
!9 = !{ptr @odd_phi, !11, !12}
!10 = !{ptr @odd_index, !11, !12}
!11 = !{}
!12 = !{!13, !14}
!13 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"in"}
!14 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!15 = !{ptr @odd_trunc, !11, !12}
