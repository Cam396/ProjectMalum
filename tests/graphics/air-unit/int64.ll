; air2nir unit cases: 64-bit integer arithmetic whose 32-bit result depends on the upper half,
; so a translator must lower it (nir_lower_int64) before a 32-bit GPU such as the V3D.
; Contributed from darwin-pi5 (https://github.com/elkir0/darwin-pi5), MIT.
; Each kernel: one thread per element, tid = thread_position_in_grid, buffers a and b unused.
; Expected values for tid = 0..15 (computed exactly; checked with darwin-pi5's translator in softpipe):
;  @u64_umod: out[tid] = (float)(uint)((ulong)tid % 3)
;    expected: 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0
;  @u64_mulhi: out[tid] = (float)(uint)(((ulong)tid * 6000000000) >> 32)
;    expected: 0, 1, 2, 4, 5, 6, 8, 9, 11, 12, 13, 15, 16, 18, 19, 20
;  @u64_addshr: out[tid] = (float)(uint)(((ulong)tid + 2^33) >> 32)
;    expected: 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

define void @u64_umod(ptr addrspace(1) %a, ptr addrspace(1) %b, ptr addrspace(1) %out, i32 %tid) {
  %t = zext i32 %tid to i64
  %z = urem i64 %t, 3
  %r = trunc i64 %z to i32
  %f = uitofp i32 %r to float
  %po = getelementptr inbounds float, ptr addrspace(1) %out, i64 %t
  store float %f, ptr addrspace(1) %po, align 4
  ret void
}

define void @u64_mulhi(ptr addrspace(1) %a, ptr addrspace(1) %b, ptr addrspace(1) %out, i32 %tid) {
  %t = zext i32 %tid to i64
  %m = mul i64 %t, 6000000000
  %z = lshr i64 %m, 32
  %r = trunc i64 %z to i32
  %f = uitofp i32 %r to float
  %po = getelementptr inbounds float, ptr addrspace(1) %out, i64 %t
  store float %f, ptr addrspace(1) %po, align 4
  ret void
}

define void @u64_addshr(ptr addrspace(1) %a, ptr addrspace(1) %b, ptr addrspace(1) %out, i32 %tid) {
  %t = zext i32 %tid to i64
  %m = add i64 %t, 8589934592
  %z = lshr i64 %m, 32
  %r = trunc i64 %z to i32
  %f = uitofp i32 %r to float
  %po = getelementptr inbounds float, ptr addrspace(1) %out, i64 %t
  store float %f, ptr addrspace(1) %po, align 4
  ret void
}

!air.kernel = !{!0, !1, !2}
!0 = !{ptr @u64_umod, !3, !4}
!1 = !{ptr @u64_mulhi, !3, !4}
!2 = !{ptr @u64_addshr, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7, !8}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"a"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"b"}
!7 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!8 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
