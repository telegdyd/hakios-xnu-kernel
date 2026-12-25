; table_to_tex: a kernel that looks things up in a constant buffer and writes a texture, as a neural network's convolution does its
; weights:
;
;     kernel void table_to_tex(texture2d<uint, access::write> out [[texture(0)]], constant uint4 *in [[buffer(0)]],
;                            uint2 gid [[thread_position_in_grid]])
;     {
;       out.write(in[gid.y * 64 + gid.x], gid);
;     }
;
; Hand-written, ours, MIT.

source_filename = "table_to_tex"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare void @air.write_texture_2d.u.v4i32(ptr addrspace(1), <2 x i32>, <4 x i32>, i32, i32)

define void @table_to_tex(ptr addrspace(1) %out, ptr addrspace(2) %in, <2 x i32> %gid) local_unnamed_addr {
  %gx = extractelement <2 x i32> %gid, i32 0
  %gy = extractelement <2 x i32> %gid, i32 1
  %row = mul i32 %gy, 64
  %i = add i32 %row, %gx
  %t = zext i32 %i to i64
  %p = getelementptr inbounds <4 x i32>, ptr addrspace(2) %in, i64 %t
  %v = load <4 x i32>, ptr addrspace(2) %p, align 16
  tail call void @air.write_texture_2d.u.v4i32(ptr addrspace(1) %out, <2 x i32> %gid, <4 x i32> %v, i32 0, i32 0)
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @table_to_tex, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7}
!5 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<uint, write>", !"air.arg_name", !"out"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint4", !"air.arg_name", !"in"}
!7 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
