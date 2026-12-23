; Loads beside an element whose index is only known at run time: at i - 1, i and i + 1, of bytes and of 16 bits, as an
; index and from a pointer, and beside a word that four loads fill. The V3D compiler joins loads and splits them again;
; an offset of -1 must stay in the 32 bits of the address. The Metal source is in tests/metal/neighbour_loads.m.
;
; SPDX-License-Identifier: MIT
source_filename = "neighbours"
target triple = "air64-apple-darwin16.5.0"

define void @index_byte(ptr addrspace(1) %out, ptr addrspace(1) %in, ptr addrspace(1) %at, i32 %g) {
entry:
  %idxprom = zext i32 %g to i64
  %arrayidx = getelementptr inbounds i32, ptr addrspace(1) %at, i64 %idxprom
  %0 = load i32, ptr addrspace(1) %arrayidx, align 4
  %sub = add i32 %0, -1
  %idxprom1 = zext i32 %sub to i64
  %arrayidx2 = getelementptr inbounds i8, ptr addrspace(1) %in, i64 %idxprom1
  %1 = load i8, ptr addrspace(1) %arrayidx2, align 1
  %conv = zext i8 %1 to i32
  %idxprom3 = zext i32 %0 to i64
  %arrayidx4 = getelementptr inbounds i8, ptr addrspace(1) %in, i64 %idxprom3
  %2 = load i8, ptr addrspace(1) %arrayidx4, align 1
  %conv5 = zext i8 %2 to i32
  %add = add i32 %0, 1
  %idxprom7 = zext i32 %add to i64
  %arrayidx8 = getelementptr inbounds i8, ptr addrspace(1) %in, i64 %idxprom7
  %3 = load i8, ptr addrspace(1) %arrayidx8, align 1
  %conv9 = zext i8 %3 to i32
  %4 = insertelement <4 x i32> <i32 poison, i32 poison, i32 poison, i32 0>, i32 %conv, i64 0
  %5 = insertelement <4 x i32> %4, i32 %conv5, i64 1
  %vecinit11 = insertelement <4 x i32> %5, i32 %conv9, i64 2
  %arrayidx13 = getelementptr inbounds <4 x i32>, ptr addrspace(1) %out, i64 %idxprom
  store <4 x i32> %vecinit11, ptr addrspace(1) %arrayidx13, align 16
  ret void
}

define void @index_short(ptr addrspace(1) %out, ptr addrspace(1) %in, ptr addrspace(1) %at, i32 %g) {
entry:
  %idxprom = zext i32 %g to i64
  %arrayidx = getelementptr inbounds i32, ptr addrspace(1) %at, i64 %idxprom
  %0 = load i32, ptr addrspace(1) %arrayidx, align 4
  %sub = add i32 %0, -1
  %idxprom1 = zext i32 %sub to i64
  %arrayidx2 = getelementptr inbounds i16, ptr addrspace(1) %in, i64 %idxprom1
  %1 = load i16, ptr addrspace(1) %arrayidx2, align 2
  %conv = zext i16 %1 to i32
  %idxprom3 = zext i32 %0 to i64
  %arrayidx4 = getelementptr inbounds i16, ptr addrspace(1) %in, i64 %idxprom3
  %2 = load i16, ptr addrspace(1) %arrayidx4, align 2
  %conv5 = zext i16 %2 to i32
  %add = add i32 %0, 1
  %idxprom7 = zext i32 %add to i64
  %arrayidx8 = getelementptr inbounds i16, ptr addrspace(1) %in, i64 %idxprom7
  %3 = load i16, ptr addrspace(1) %arrayidx8, align 2
  %conv9 = zext i16 %3 to i32
  %4 = insertelement <4 x i32> <i32 poison, i32 poison, i32 poison, i32 0>, i32 %conv, i64 0
  %5 = insertelement <4 x i32> %4, i32 %conv5, i64 1
  %vecinit11 = insertelement <4 x i32> %5, i32 %conv9, i64 2
  %arrayidx13 = getelementptr inbounds <4 x i32>, ptr addrspace(1) %out, i64 %idxprom
  store <4 x i32> %vecinit11, ptr addrspace(1) %arrayidx13, align 16
  ret void
}

define void @pointer_byte(ptr addrspace(1) %out, ptr addrspace(1) %in, ptr addrspace(1) %at, i32 %g) {
entry:
  %idxprom = zext i32 %g to i64
  %arrayidx = getelementptr inbounds i32, ptr addrspace(1) %at, i64 %idxprom
  %0 = load i32, ptr addrspace(1) %arrayidx, align 4
  %idx.ext = zext i32 %0 to i64
  %add.ptr = getelementptr inbounds i8, ptr addrspace(1) %in, i64 %idx.ext
  %arrayidx1 = getelementptr inbounds i8, ptr addrspace(1) %add.ptr, i64 -1
  %1 = load i8, ptr addrspace(1) %arrayidx1, align 1
  %conv = zext i8 %1 to i32
  %2 = load i8, ptr addrspace(1) %add.ptr, align 1
  %conv3 = zext i8 %2 to i32
  %arrayidx5 = getelementptr inbounds i8, ptr addrspace(1) %add.ptr, i64 1
  %3 = load i8, ptr addrspace(1) %arrayidx5, align 1
  %conv6 = zext i8 %3 to i32
  %4 = insertelement <4 x i32> <i32 poison, i32 poison, i32 poison, i32 0>, i32 %conv, i64 0
  %5 = insertelement <4 x i32> %4, i32 %conv3, i64 1
  %vecinit8 = insertelement <4 x i32> %5, i32 %conv6, i64 2
  %arrayidx10 = getelementptr inbounds <4 x i32>, ptr addrspace(1) %out, i64 %idxprom
  store <4 x i32> %vecinit8, ptr addrspace(1) %arrayidx10, align 16
  ret void
}

define void @pointer_short(ptr addrspace(1) %out, ptr addrspace(1) %in, ptr addrspace(1) %at, i32 %g) {
entry:
  %idxprom = zext i32 %g to i64
  %arrayidx = getelementptr inbounds i32, ptr addrspace(1) %at, i64 %idxprom
  %0 = load i32, ptr addrspace(1) %arrayidx, align 4
  %idx.ext = zext i32 %0 to i64
  %add.ptr = getelementptr inbounds i16, ptr addrspace(1) %in, i64 %idx.ext
  %arrayidx1 = getelementptr inbounds i16, ptr addrspace(1) %add.ptr, i64 -1
  %1 = load i16, ptr addrspace(1) %arrayidx1, align 2
  %conv = zext i16 %1 to i32
  %2 = load i16, ptr addrspace(1) %add.ptr, align 2
  %conv3 = zext i16 %2 to i32
  %arrayidx5 = getelementptr inbounds i16, ptr addrspace(1) %add.ptr, i64 1
  %3 = load i16, ptr addrspace(1) %arrayidx5, align 2
  %conv6 = zext i16 %3 to i32
  %4 = insertelement <4 x i32> <i32 poison, i32 poison, i32 poison, i32 0>, i32 %conv, i64 0
  %5 = insertelement <4 x i32> %4, i32 %conv3, i64 1
  %vecinit8 = insertelement <4 x i32> %5, i32 %conv6, i64 2
  %arrayidx10 = getelementptr inbounds <4 x i32>, ptr addrspace(1) %out, i64 %idxprom
  store <4 x i32> %vecinit8, ptr addrspace(1) %arrayidx10, align 16
  ret void
}

define void @word_byte(ptr addrspace(1) %out, ptr addrspace(1) %in, ptr addrspace(1) %at, i32 %g) {
entry:
  %idxprom = zext i32 %g to i64
  %arrayidx = getelementptr inbounds i32, ptr addrspace(1) %at, i64 %idxprom
  %0 = load i32, ptr addrspace(1) %arrayidx, align 4
  %mul = shl i32 %0, 2
  %idx.ext = zext i32 %mul to i64
  %add.ptr = getelementptr inbounds i8, ptr addrspace(1) %in, i64 %idx.ext
  %arrayidx1 = getelementptr inbounds i8, ptr addrspace(1) %add.ptr, i64 -1
  %1 = load i8, ptr addrspace(1) %arrayidx1, align 1
  %conv = zext i8 %1 to i32
  %vecinit = insertelement <4 x i32> undef, i32 %conv, i64 0
  %2 = load i8, ptr addrspace(1) %add.ptr, align 1
  %conv3 = zext i8 %2 to i32
  %vecinit4 = insertelement <4 x i32> %vecinit, i32 %conv3, i64 1
  %arrayidx5 = getelementptr inbounds i8, ptr addrspace(1) %add.ptr, i64 1
  %3 = load i8, ptr addrspace(1) %arrayidx5, align 1
  %conv6 = zext i8 %3 to i32
  %vecinit7 = insertelement <4 x i32> %vecinit4, i32 %conv6, i64 2
  %arrayidx8 = getelementptr inbounds i8, ptr addrspace(1) %add.ptr, i64 2
  %4 = load i8, ptr addrspace(1) %arrayidx8, align 1
  %conv9 = zext i8 %4 to i32
  %arrayidx10 = getelementptr inbounds i8, ptr addrspace(1) %add.ptr, i64 3
  %5 = load i8, ptr addrspace(1) %arrayidx10, align 1
  %conv11 = zext i8 %5 to i32
  %shl = shl i32 %conv11, 16
  %or = or i32 %shl, %conv9
  %vecinit12 = insertelement <4 x i32> %vecinit7, i32 %or, i64 3
  %arrayidx14 = getelementptr inbounds <4 x i32>, ptr addrspace(1) %out, i64 %idxprom
  store <4 x i32> %vecinit12, ptr addrspace(1) %arrayidx14, align 16
  ret void
}

define void @word_short(ptr addrspace(1) %out, ptr addrspace(1) %in, ptr addrspace(1) %at, i32 %g) {
entry:
  %idxprom = zext i32 %g to i64
  %arrayidx = getelementptr inbounds i32, ptr addrspace(1) %at, i64 %idxprom
  %0 = load i32, ptr addrspace(1) %arrayidx, align 4
  %mul = shl i32 %0, 2
  %idx.ext = zext i32 %mul to i64
  %add.ptr = getelementptr inbounds i16, ptr addrspace(1) %in, i64 %idx.ext
  %arrayidx1 = getelementptr inbounds i16, ptr addrspace(1) %add.ptr, i64 -1
  %1 = load i16, ptr addrspace(1) %arrayidx1, align 2
  %conv = zext i16 %1 to i32
  %vecinit = insertelement <4 x i32> undef, i32 %conv, i64 0
  %2 = load i16, ptr addrspace(1) %add.ptr, align 2
  %conv3 = zext i16 %2 to i32
  %vecinit4 = insertelement <4 x i32> %vecinit, i32 %conv3, i64 1
  %arrayidx5 = getelementptr inbounds i16, ptr addrspace(1) %add.ptr, i64 1
  %3 = load i16, ptr addrspace(1) %arrayidx5, align 2
  %conv6 = zext i16 %3 to i32
  %vecinit7 = insertelement <4 x i32> %vecinit4, i32 %conv6, i64 2
  %arrayidx8 = getelementptr inbounds i16, ptr addrspace(1) %add.ptr, i64 2
  %4 = load i16, ptr addrspace(1) %arrayidx8, align 2
  %conv9 = zext i16 %4 to i32
  %arrayidx10 = getelementptr inbounds i16, ptr addrspace(1) %add.ptr, i64 3
  %5 = load i16, ptr addrspace(1) %arrayidx10, align 2
  %conv11 = zext i16 %5 to i32
  %shl = shl i32 %conv11, 16
  %or = or i32 %shl, %conv9
  %vecinit12 = insertelement <4 x i32> %vecinit7, i32 %or, i64 3
  %arrayidx14 = getelementptr inbounds <4 x i32>, ptr addrspace(1) %out, i64 %idxprom
  store <4 x i32> %vecinit12, ptr addrspace(1) %arrayidx14, align 16
  ret void
}

!air.kernel = !{!3, !4, !5, !6, !7, !8}
!air.version = !{!1}
!air.language_version = !{!2}
!1 = !{i32 2, i32 5, i32 0}
!2 = !{!"Metal", i32 3, i32 0, i32 0}
!3 = !{ptr @index_byte, !9, !10}
!4 = !{ptr @index_short, !9, !11}
!5 = !{ptr @pointer_byte, !9, !10}
!6 = !{ptr @pointer_short, !9, !11}
!7 = !{ptr @word_byte, !9, !10}
!8 = !{ptr @word_short, !9, !11}
!9 = !{}
!10 = !{!12, !13, !15, !16}
!11 = !{!12, !14, !15, !16}
!12 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint4", !"air.arg_name", !"out"}
!13 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 1, !"air.arg_type_align_size", i32 1, !"air.arg_type_name", !"uchar", !"air.arg_name", !"in"}
!14 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 2, !"air.arg_type_align_size", i32 2, !"air.arg_type_name", !"ushort", !"air.arg_name", !"in"}
!15 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"at"}
!16 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"g"}
