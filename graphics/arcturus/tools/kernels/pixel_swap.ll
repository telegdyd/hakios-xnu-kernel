; pixel_swap: a pixel of four bytes read from one buffer, and written to two: its bytes in another order, and three of them as
; halves.
;
;     kernel void pixel_swap(device const uchar4* in [[buffer(0)]], device uchar4* out [[buffer(1)]], device half3* h [[buffer(2)]],
;                            uint gid [[thread_position_in_grid]])
;     { out[gid] = in[gid].bgra; h[gid] = half3(in[gid].xyz); }
;
; Hand-written, ours, MIT: only the SHAPE of the metadata is Apple's convention.
;
; ir3 cut the four bytes apart, and each was a pair of atomics on the dword they share.
source_filename = "pixel_swap"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define void @pixel_swap(ptr addrspace(1) %in, ptr addrspace(1) %out, ptr addrspace(1) %h, i32 %gid) local_unnamed_addr {
  %ip = getelementptr inbounds <4 x i8>, ptr addrspace(1) %in, i32 %gid
  %p = load <4 x i8>, ptr addrspace(1) %ip, align 4
  %s = shufflevector <4 x i8> %p, <4 x i8> undef, <4 x i32> <i32 2, i32 1, i32 0, i32 3>
  %op = getelementptr inbounds <4 x i8>, ptr addrspace(1) %out, i32 %gid
  store <4 x i8> %s, ptr addrspace(1) %op, align 4
  %x = shufflevector <4 x i8> %p, <4 x i8> undef, <3 x i32> <i32 0, i32 1, i32 2>
  %f = tail call fast <3 x half> @air.convert.f.v3f16.u.v3i8(<3 x i8> %x)
  %hp = getelementptr inbounds <3 x half>, ptr addrspace(1) %h, i32 %gid
  store <3 x half> %f, ptr addrspace(1) %hp, align 8
  ret void
}

declare <3 x half> @air.convert.f.v3f16.u.v3i8(<3 x i8>) local_unnamed_addr

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @pixel_swap, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7, !8}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uchar4", !"air.arg_name", !"in"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uchar4", !"air.arg_name", !"out"}
!7 = !{i32 2, !"air.buffer", !"air.location_index", i32 2, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"half3", !"air.arg_name", !"h"}
!8 = !{i32 3, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
