; A fragment function that is told at run time what to draw, by a small configuration buffer of the
; type the driver compiles in per draw (MF_AIR_CONFIG_TYPE):
;  byte 0: 0 = the constant colour in bytes 4..7, 1 = the colour in buffer 1, else a sum over it
;  byte 9: how many colours the sum takes
; @other_fragment is the same code with the buffer's type under another name, @direct_fragment
; what the first one is with byte 0 = 1.
target triple = "air64_v29-apple-macosx27.2.0"

%config = type { i8, i8, i8, i8, <4 x i8>, i8, i8, i8, i8, i32 }

define <4 x float> @config_vertex(<4 x float> %p) {
  ret <4 x float> %p
}

define <4 x float> @config_fragment(ptr addrspace(2) %c, ptr addrspace(2) %colours) {
entry:
  %mode = load i8, ptr addrspace(2) %c, align 4
  switch i8 %mode, label %sum [ i8 0, label %constant
                                i8 1, label %single ]

constant:
  %pb = getelementptr inbounds %config, ptr addrspace(2) %c, i64 0, i32 4
  %b = load <4 x i8>, ptr addrspace(2) %pb, align 4
  %bf = uitofp <4 x i8> %b to <4 x float>
  %bn = fmul <4 x float> %bf, <float 0x3F70101020000000, float 0x3F70101020000000, float 0x3F70101020000000, float 0x3F70101020000000>
  br label %done

single:
  %s = load <4 x float>, ptr addrspace(2) %colours, align 16
  br label %done

sum:
  %pn = getelementptr inbounds %config, ptr addrspace(2) %c, i64 0, i32 6
  %n8 = load i8, ptr addrspace(2) %pn, align 1
  %n = zext i8 %n8 to i64
  br label %loop

loop:
  %i = phi i64 [ 0, %sum ], [ %i1, %loop ]
  %t = phi <4 x float> [ zeroinitializer, %sum ], [ %t1, %loop ]
  %pe = getelementptr inbounds <4 x float>, ptr addrspace(2) %colours, i64 %i
  %e = load <4 x float>, ptr addrspace(2) %pe, align 16
  %t1 = fadd <4 x float> %t, %e
  %i1 = add i64 %i, 1
  %more = icmp ult i64 %i1, %n
  br i1 %more, label %loop, label %done

done:
  %r = phi <4 x float> [ %bn, %constant ], [ %s, %single ], [ %t1, %loop ]
  ret <4 x float> %r
}

define <4 x float> @other_fragment(ptr addrspace(2) %c, ptr addrspace(2) %colours) {
  %r = call <4 x float> @config_fragment(ptr addrspace(2) %c, ptr addrspace(2) %colours)
  ret <4 x float> %r
}

define <4 x float> @direct_fragment(ptr addrspace(2) %colours) {
  %s = load <4 x float>, ptr addrspace(2) %colours, align 16
  ret <4 x float> %s
}

; Half of the red comes from a value at 16, and the rest only if the switch at 0 is on. The byte at 20
; gives green if it is one. The vector at 32 is read whole and only its third part used.
define <4 x float> @values_fragment(ptr addrspace(2) %u) {
entry:
  %switch = load float, ptr addrspace(2) %u, align 4
  %on = fcmp ogt float %switch, 0.0
  br i1 %on, label %yes, label %no

yes:
  %p = getelementptr inbounds i8, ptr addrspace(2) %u, i64 32
  %v = load <4 x float>, ptr addrspace(2) %p, align 16
  %z = extractelement <4 x float> %v, i32 2
  br label %no

no:
  %more = phi float [ 0.0, %entry ], [ %z, %yes ]
  %q = getelementptr inbounds i8, ptr addrspace(2) %u, i64 16
  %h = load half, ptr addrspace(2) %q, align 2
  %f = fpext half %h to float
  %half = fmul float %f, 5.0e-01
  %red = fadd float %half, %more
  %r = getelementptr inbounds i8, ptr addrspace(2) %u, i64 20
  %byte = load i8, ptr addrspace(2) %r, align 1
  %one = icmp eq i8 %byte, 1
  %green = select i1 %one, float 1.0, float 0.0
  %c0 = insertelement <4 x float> <float 0.0, float 0.0, float 0.0, float 1.0>, float %red, i32 0
  %c1 = insertelement <4 x float> %c0, float %green, i32 1
  ret <4 x float> %c1
}

!air.vertex = !{!0}
!0 = !{ptr @config_vertex, !1, !3}
!1 = !{!2}
!2 = !{!"air.position", !"air.arg_type_name", !"float4"}
!3 = !{!4}
!4 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float4"}
!air.fragment = !{!5, !6, !7, !17}
!5 = !{ptr @config_fragment, !8, !10}
!6 = !{ptr @other_fragment, !8, !11}
!7 = !{ptr @direct_fragment, !8, !12}
!8 = !{!9}
!9 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!10 = !{!13, !14}
!11 = !{!15, !14}
!12 = !{!16}
!13 = !{i32 0, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"CA::OGL::Metal::FragmentShaderConfig", !"air.arg_name", !"config"}
!14 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"colours"}
!15 = !{i32 0, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"Other", !"air.arg_name", !"config"}
!16 = !{i32 0, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"colours"}
!17 = !{ptr @values_fragment, !8, !18}
!18 = !{!19}
!19 = !{i32 0, !"air.buffer", !"air.buffer_size", i32 48, !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 48, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"Values"}
