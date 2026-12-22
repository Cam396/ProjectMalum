; air2nir unit cases: large thread arrays, and threadgroup memory whose claimed alignment is wrong.
;  @big_loop:    65,536 floats a thread (256 KiB), of which two loops of nine turns use nine:
;                out[tid] = the sum of in[tid + 0..8]
;  @big_runtime: 8,192 ints a thread, indexed with a value read from a buffer. Must be refused.
;  @tg_apart_20: float4s 20 bytes apart in threadgroup memory, which the code calls 16-byte aligned
;  @tg_apart_16: float4s 16 bytes apart, aligned as the code says
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

@tg = internal addrspace(3) global [1280 x i8] undef, align 16

define void @big_loop(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {
entry:
  %a = alloca [65536 x float], align 4
  br label %fill

fill:
  %i = phi i32 [ 0, %entry ], [ %i1, %fill ]
  %at = add i32 %tid, %i
  %at64 = zext i32 %at to i64
  %pin = getelementptr inbounds float, ptr addrspace(1) %in, i64 %at64
  %v = load float, ptr addrspace(1) %pin, align 4
  %i64 = zext i32 %i to i64
  %pa = getelementptr inbounds [65536 x float], ptr %a, i64 0, i64 %i64
  store float %v, ptr %pa, align 4
  %i1 = add nuw nsw i32 %i, 1
  %more = icmp ult i32 %i1, 9
  br i1 %more, label %fill, label %sum

sum:
  %j = phi i32 [ 0, %fill ], [ %j1, %sum ]
  %s = phi float [ 0.0, %fill ], [ %s1, %sum ]
  %j64 = zext i32 %j to i64
  %pb = getelementptr inbounds [65536 x float], ptr %a, i64 0, i64 %j64
  %w = load float, ptr %pb, align 4
  %s1 = fadd float %s, %w
  %j1 = add nuw nsw i32 %j, 1
  %again = icmp ult i32 %j1, 9
  br i1 %again, label %sum, label %done

done:
  %t = zext i32 %tid to i64
  %pout = getelementptr inbounds float, ptr addrspace(1) %out, i64 %t
  store float %s1, ptr addrspace(1) %pout, align 4
  ret void
}

define void @big_runtime(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {
  %a = alloca [8192 x i32], align 4
  %t = zext i32 %tid to i64
  %pin = getelementptr inbounds i32, ptr addrspace(1) %in, i64 %t
  %k = load i32, ptr addrspace(1) %pin, align 4
  %m = and i32 %k, 8191
  %k64 = zext i32 %m to i64
  %pa = getelementptr inbounds [8192 x i32], ptr %a, i64 0, i64 %k64
  store i32 %tid, ptr %pa, align 4
  %n = lshr i32 %k, 16
  %l = and i32 %n, 8191
  %l64 = zext i32 %l to i64
  %pb = getelementptr inbounds [8192 x i32], ptr %a, i64 0, i64 %l64
  %v = load i32, ptr %pb, align 4
  %pout = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %t
  store i32 %v, ptr addrspace(1) %pout, align 4
  ret void
}

define void @tg_apart_20(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {
  %k = and i32 %tid, 63
  %t = zext i32 %k to i64
  %pin = getelementptr inbounds <4 x float>, ptr addrspace(1) %in, i64 %t
  %v = load <4 x float>, ptr addrspace(1) %pin, align 16
  %o = mul nuw nsw i64 %t, 20
  %p = getelementptr inbounds i8, ptr addrspace(3) @tg, i64 %o
  store <4 x float> %v, ptr addrspace(3) %p, align 16
  %q0 = xor i64 %t, 1
  %q1 = mul nuw nsw i64 %q0, 20
  %q = getelementptr inbounds i8, ptr addrspace(3) @tg, i64 %q1
  %w = load <4 x float>, ptr addrspace(3) %q, align 16
  %pout = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 %t
  store <4 x float> %w, ptr addrspace(1) %pout, align 16
  ret void
}

define void @tg_apart_16(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {
  %k = and i32 %tid, 63
  %t = zext i32 %k to i64
  %pin = getelementptr inbounds <4 x float>, ptr addrspace(1) %in, i64 %t
  %v = load <4 x float>, ptr addrspace(1) %pin, align 16
  %p = getelementptr inbounds <4 x float>, ptr addrspace(3) @tg, i64 %t
  store <4 x float> %v, ptr addrspace(3) %p, align 16
  %q0 = xor i64 %t, 1
  %q = getelementptr inbounds <4 x float>, ptr addrspace(3) @tg, i64 %q0
  %w = load <4 x float>, ptr addrspace(3) %q, align 16
  %pout = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 %t
  store <4 x float> %w, ptr addrspace(1) %pout, align 16
  ret void
}

!air.kernel = !{!0, !1, !2, !3}
!0 = !{ptr @big_loop, !4, !5}
!1 = !{ptr @big_runtime, !4, !5}
!2 = !{ptr @tg_apart_20, !4, !5}
!3 = !{ptr @tg_apart_16, !4, !5}
!4 = !{}
!5 = !{!6, !7, !8}
!6 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"in"}
!7 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!8 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
