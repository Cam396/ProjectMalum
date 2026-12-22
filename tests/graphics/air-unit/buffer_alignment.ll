; float4s read and written through float pointers, as MetalPerformanceShaders' convolutions do. The code calls
; every one of them 16-byte aligned.
;  @device_apart_20, @constant_apart_20: they are 20 bytes apart, so most cross a multiple of 16
;  @device_apart_16: they are 16 bytes apart, aligned as the code says
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

define void @device_apart_20(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {
  %k = and i32 %tid, 63
  %t = zext i32 %k to i64
  %i0 = xor i64 %t, 1
  %i = mul nuw nsw i64 %i0, 5
  %pin = getelementptr inbounds float, ptr addrspace(1) %in, i64 %i
  %v = load <4 x float>, ptr addrspace(1) %pin, align 16
  %o = mul nuw nsw i64 %t, 5
  %pout = getelementptr inbounds float, ptr addrspace(1) %out, i64 %o
  store <4 x float> %v, ptr addrspace(1) %pout, align 16
  ret void
}

define void @constant_apart_20(ptr addrspace(2) %in, ptr addrspace(1) %out, i32 %tid) {
  %k = and i32 %tid, 63
  %t = zext i32 %k to i64
  %i0 = xor i64 %t, 1
  %i = mul nuw nsw i64 %i0, 5
  %pin = getelementptr inbounds float, ptr addrspace(2) %in, i64 %i
  %v = load <4 x float>, ptr addrspace(2) %pin, align 16
  %o = mul nuw nsw i64 %t, 5
  %pout = getelementptr inbounds float, ptr addrspace(1) %out, i64 %o
  store <4 x float> %v, ptr addrspace(1) %pout, align 16
  ret void
}

define void @device_apart_16(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %tid) {
  %k = and i32 %tid, 63
  %t = zext i32 %k to i64
  %i0 = xor i64 %t, 1
  %i = mul nuw nsw i64 %i0, 4
  %pin = getelementptr inbounds float, ptr addrspace(1) %in, i64 %i
  %v = load <4 x float>, ptr addrspace(1) %pin, align 16
  %o = mul nuw nsw i64 %t, 4
  %pout = getelementptr inbounds float, ptr addrspace(1) %out, i64 %o
  store <4 x float> %v, ptr addrspace(1) %pout, align 16
  ret void
}

!air.kernel = !{!0, !1, !2}
!0 = !{ptr @device_apart_20, !3, !4}
!1 = !{ptr @constant_apart_20, !3, !5}
!2 = !{ptr @device_apart_16, !3, !4}
!3 = !{}
!4 = !{!6, !8, !9}
!5 = !{!7, !8, !9}
!6 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"in"}
!7 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"in"}
!8 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"float", !"air.arg_name", !"out"}
!9 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"tid"}
