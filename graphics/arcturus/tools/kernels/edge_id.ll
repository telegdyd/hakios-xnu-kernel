; edge_id: what a thread knows of its place, for a grid its threadgroups do not divide (dispatchThreads:): its place and its
; threadgroup's, the grid's size in threads and in threadgroups, and its own threadgroup's size.
;
;     kernel void edge_id(device uint4 *out [[buffer(0)]], uint3 at [[thread_position_in_grid]],
;                         uint3 tg [[threadgroup_position_in_grid]], uint3 size [[threads_per_threadgroup]],
;                         uint3 grid [[threads_per_grid]], uint3 groups [[threadgroups_per_grid]])
;     {
;       uint i = at.y * grid.x + at.x;
;       out[2 * i] = uint4(tg.xy, size.xy);
;       out[2 * i + 1] = uint4(grid.xy, groups.xy);
;     }
;
; Hand-written, ours, MIT.

source_filename = "edge_id"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define void @edge_id(ptr addrspace(1) %out, <3 x i32> %at, <3 x i32> %tg, <3 x i32> %size, <3 x i32> %grid, <3 x i32> %groups) local_unnamed_addr {
  %x = extractelement <3 x i32> %at, i64 0
  %y = extractelement <3 x i32> %at, i64 1
  %w = extractelement <3 x i32> %grid, i64 0
  %row = mul i32 %y, %w
  %i = add i32 %row, %x
  %first = shl i32 %i, 1
  %second = or i32 %first, 1
  %a = shufflevector <3 x i32> %tg, <3 x i32> %size, <4 x i32> <i32 0, i32 1, i32 3, i32 4>
  %b = shufflevector <3 x i32> %grid, <3 x i32> %groups, <4 x i32> <i32 0, i32 1, i32 3, i32 4>
  %fi = zext i32 %first to i64
  %si = zext i32 %second to i64
  %p = getelementptr inbounds <4 x i32>, ptr addrspace(1) %out, i64 %fi
  store <4 x i32> %a, ptr addrspace(1) %p, align 16
  %q = getelementptr inbounds <4 x i32>, ptr addrspace(1) %out, i64 %si
  store <4 x i32> %b, ptr addrspace(1) %q, align 16
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @edge_id, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7, !8, !9, !10}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint4", !"air.arg_name", !"out"}
!6 = !{i32 1, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"at"}
!7 = !{i32 2, !"air.threadgroup_position_in_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"tg"}
!8 = !{i32 3, !"air.threads_per_threadgroup", !"air.arg_type_name", !"uint3", !"air.arg_name", !"size"}
!9 = !{i32 4, !"air.threads_per_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"grid"}
!10 = !{i32 5, !"air.threadgroups_per_grid", !"air.arg_type_name", !"uint3", !"air.arg_name", !"groups"}
