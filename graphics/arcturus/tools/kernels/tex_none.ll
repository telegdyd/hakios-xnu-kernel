; tex_none, the AIR side: a texture the program may leave unbound, asked whether it is there, as the LLVM IR a Metal
; compiler emits for
;
;     kernel void tex_none(texture2d<uint, access::read>  in  [[texture(1)]],
;                          texture2d<uint, access::write> out [[texture(0)]],
;                          uint2 gid                          [[thread_position_in_grid]])
;     {
;       out.write(is_null_texture(in) ? uint4(7) : in.read(gid), gid);
;     }
;
; Hand-written, ours, MIT: only the SHAPE of the metadata and of the intrinsic signatures is Apple's convention.
;
; Why it exists: only the GPU knows. Portrait's disparityMasks asks it of the person's mask.
source_filename = "tex_none"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare i1 @air.is_null_texture_2d(ptr addrspace(1))
declare { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, i32, i32)
declare void @air.write_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, <4 x i32>, i32, i32)

define void @tex_none(ptr addrspace(1) %in, ptr addrspace(1) %out, <2 x i32> %gid) local_unnamed_addr {
  %none = tail call i1 @air.is_null_texture_2d(ptr addrspace(1) %in)
  br i1 %none, label %write, label %read
read:
  %r = tail call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(ptr addrspace(1) %in, <2 x i32> %gid, i32 0, i32 0)
  %v = extractvalue { <4 x i32>, i8 } %r, 0
  br label %write
write:
  %p = phi <4 x i32> [ %v, %read ], [ <i32 7, i32 7, i32 7, i32 7>, %0 ]
  tail call void @air.write_texture_2d.u.v4i32(ptr addrspace(1) %out, <2 x i32> %gid, <4 x i32> %p, i32 0, i32 0)
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tex_none, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7}
!5 = !{i32 0, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<uint, read>", !"air.arg_name", !"in"}
!6 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<uint, write>", !"air.arg_name", !"out"}
!7 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
