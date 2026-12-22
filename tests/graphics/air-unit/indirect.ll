; Buffers reached through an argument buffer, as ANGLE's shaders read WebGL 2 uniform blocks:
;   struct Blocks {
;       constant Transform *transform [[id(1)]];
;       constant Block *one [[id(3)]];
;       array<constant Block *, 2> many [[id(4)]];
;   };
; at [[buffer(24)]]. The ids have gaps, so an id is not the pointer's place in the structure.
; @indirect_dynamic chooses a member of 'many' at run time, @indirect_value reads the pointer's bits.
; @samples_fragment writes get_num_samples() as its colour.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v128:128:128-n8:16:32"
target triple = "air64_v29-apple-macosx27.2.0"

%block = type { <4 x float> }
%transform = type { <4 x float>, <4 x float> }
%array = type { [2 x ptr addrspace(2)] }
%blocks = type { ptr addrspace(2), ptr addrspace(2), %array }

define <4 x float> @indirect_vertex(ptr addrspace(2) %b, <4 x float> %p) {
  %at = getelementptr inbounds %blocks, ptr addrspace(2) %b, i64 0, i32 0
  %t = load ptr addrspace(2), ptr addrspace(2) %at, align 8
  %scale = load <4 x float>, ptr addrspace(2) %t, align 16
  %oat = getelementptr inbounds %transform, ptr addrspace(2) %t, i64 0, i32 1
  %offset = load <4 x float>, ptr addrspace(2) %oat, align 16
  %s = fmul <4 x float> %p, %scale
  %r = fadd <4 x float> %s, %offset
  ret <4 x float> %r
}

define <4 x float> @indirect_fragment(ptr addrspace(2) %b, ptr addrspace(2) %k) {
  %at1 = getelementptr inbounds %blocks, ptr addrspace(2) %b, i64 0, i32 1
  %one = load ptr addrspace(2), ptr addrspace(2) %at1, align 8
  %c1 = load <4 x float>, ptr addrspace(2) %one, align 16
  %at2 = getelementptr inbounds %blocks, ptr addrspace(2) %b, i64 0, i32 2, i32 0, i64 1
  %two = load ptr addrspace(2), ptr addrspace(2) %at2, align 8
  %c2 = load <4 x float>, ptr addrspace(2) %two, align 16
  %again = load ptr addrspace(2), ptr addrspace(2) %at1, align 8
  %c3 = load <4 x float>, ptr addrspace(2) %again, align 16
  %f = load <4 x float>, ptr addrspace(2) %k, align 16
  %m = fmul <4 x float> %c2, %f
  %s = fadd <4 x float> %m, %c1
  %r = fadd <4 x float> %s, %c3
  ret <4 x float> %r
}

define <4 x float> @indirect_dynamic(ptr addrspace(2) %b, ptr addrspace(2) %k) {
  %i = load i32, ptr addrspace(2) %k, align 4
  %w = zext i32 %i to i64
  %at = getelementptr inbounds %blocks, ptr addrspace(2) %b, i64 0, i32 2, i32 0, i64 %w
  %p = load ptr addrspace(2), ptr addrspace(2) %at, align 8
  %c = load <4 x float>, ptr addrspace(2) %p, align 16
  ret <4 x float> %c
}

define <4 x float> @indirect_value(ptr addrspace(2) %b, ptr addrspace(2) %k) {
  %v = load <4 x float>, ptr addrspace(2) %b, align 16
  ret <4 x float> %v
}

define <4 x float> @samples_fragment() {
  %n = call i32 @air.get_num_samples.i32(i32 0)
  %f = call float @air.convert.f.f32.u.i32(i32 %n)
  %v = insertelement <4 x float> zeroinitializer, float %f, i64 0
  ret <4 x float> %v
}

declare i32 @air.get_num_samples.i32(i32)
declare float @air.convert.f.f32.u.i32(i32)

!air.vertex = !{!0}
!air.fragment = !{!10, !11, !12, !13}

!0 = !{ptr @indirect_vertex, !1, !2}
!1 = !{!3}
!2 = !{!20, !4}
!3 = !{!"air.position", !"air.arg_type_name", !"float4"}
!4 = !{i32 1, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"p"}

!10 = !{ptr @indirect_fragment, !14, !15}
!11 = !{ptr @indirect_dynamic, !14, !15}
!12 = !{ptr @indirect_value, !14, !15}
!13 = !{ptr @samples_fragment, !14, !16}
!14 = !{!17}
!15 = !{!20, !18}
!16 = !{}
!17 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!18 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 17, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"k"}

!20 = !{i32 0, !"air.indirect_buffer", !"air.buffer_size", i32 32, !"air.location_index", i32 24, i32 1, !"air.read", !"air.address_space", i32 2, !"air.struct_type_info", !21, !"air.arg_type_size", i32 32, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"Blocks", !"air.arg_name", !"b"}
!21 = !{i32 0, i32 8, i32 0, !"Transform", !"transform", !"air.indirect_argument", !22, i32 8, i32 8, i32 0, !"Block", !"one", !"air.indirect_argument", !23, !"air.struct_type_info", !24, i32 16, i32 16, i32 0, !"metal::array", !"many", !"air.indirect_argument", i32 4}
!22 = !{i32 0, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"Transform", !"air.arg_name", !"transform"}
!23 = !{i32 1, !"air.buffer", !"air.location_index", i32 3, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"Block", !"air.arg_name", !"one"}
!24 = !{i32 0, i32 8, i32 2, !"Block", !"__elems", !"air.indirect_argument", !25}
!25 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_name", !"Block", !"air.arg_name", !"__elems"}
