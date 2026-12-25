; place_by_hand: a kernel that makes its place in the grid of its threadgroup's number, that one's size and its place in it,
; as MetalPerformanceShaders' convolutions do, in 16 bits as they do; and takes its slice by its place alone.
;
;     kernel void place_by_hand(device uint *out [[buffer(0)]], ushort3 lid [[thread_position_in_threadgroup]],
;                               ushort3 tg [[threadgroup_position_in_grid]], ushort3 size [[threads_per_threadgroup]])
;     {
;       ushort2 at = tg.xy * size.xy + lid.xy;
;       out[at.y * 256 + at.x] = lid.z;
;     }
;
; Hand-written, ours, MIT.

source_filename = "place_by_hand"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define void @place_by_hand(ptr addrspace(1) %out, <3 x i16> %lid, <3 x i16> %tg, <3 x i16> %size) local_unnamed_addr {
  %lx = extractelement <3 x i16> %lid, i64 0
  %ly = extractelement <3 x i16> %lid, i64 1
  %lz = extractelement <3 x i16> %lid, i64 2
  %gx = extractelement <3 x i16> %tg, i64 0
  %gy = extractelement <3 x i16> %tg, i64 1
  %sx = extractelement <3 x i16> %size, i64 0
  %sy = extractelement <3 x i16> %size, i64 1
  %cx = mul i16 %sx, %gx
  %x = add i16 %cx, %lx
  %cy = mul i16 %sy, %gy
  %y = add i16 %cy, %ly
  %x32 = zext i16 %x to i32
  %y32 = zext i16 %y to i32
  %row = mul i32 %y32, 256
  %i = add i32 %row, %x32
  %t = zext i32 %i to i64
  %v = zext i16 %lz to i32
  %p = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %t
  store i32 %v, ptr addrspace(1) %p, align 4
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @place_by_hand, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7, !8}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!6 = !{i32 1, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"ushort3", !"air.arg_name", !"lid"}
!7 = !{i32 2, !"air.threadgroup_position_in_grid", !"air.arg_type_name", !"ushort3", !"air.arg_name", !"tg"}
!8 = !{i32 3, !"air.threads_per_threadgroup", !"air.arg_type_name", !"ushort3", !"air.arg_name", !"size"}
