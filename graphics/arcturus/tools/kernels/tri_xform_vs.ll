; tri_xform_vs, tri_attr_vs with its position transformed by a per-draw constant: the LLVM IR a Metal compiler would
; emit for
;
;     struct In  { float2 position [[attribute(0)]]; float4 color [[attribute(1)]]; };
;     struct Out { float4 position [[position]]; float4 color; };
;     vertex Out tri_xform_vs(In in [[stage_in]], constant float4& xf [[buffer(1)]])
;     {
;       return Out{ float4(in.position * xf.xy + xf.zw, 0, 1), in.color };
;     }
;
; The shape of Maps' map shaders: positions from a vertex buffer, moved by uniforms the draw binds. The read is at a
; fixed offset, so ir3 pushes it into the constant file (tri_cflat_fs's way): a constant range each draw loads. In a
; binned pass the binning pass and every tile must see the same transform, or each bin draws the triangles where the
; other saw them (probe 9maps, "transformed").
;
; Hand-written, ours, MIT: only the SHAPE of the metadata is Apple's convention (tri_attr_vs.ll, tri_cflat_fs.ll).
source_filename = "tri_xform_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <{ <4 x float>, <4 x float> }> @tri_xform_vs(<2 x float> %pos, <4 x float> %color, ptr addrspace(2) %xf) local_unnamed_addr {
  %t = load <4 x float>, ptr addrspace(2) %xf, align 16
  %x = extractelement <2 x float> %pos, i32 0
  %y = extractelement <2 x float> %pos, i32 1
  %sx = extractelement <4 x float> %t, i32 0
  %sy = extractelement <4 x float> %t, i32 1
  %ox = extractelement <4 x float> %t, i32 2
  %oy = extractelement <4 x float> %t, i32 3
  %mx = fmul float %x, %sx
  %my = fmul float %y, %sy
  %px = fadd float %mx, %ox
  %py = fadd float %my, %oy
  %v0 = insertelement <4 x float> <float 0.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00>, float %px, i32 0
  %v1 = insertelement <4 x float> %v0, float %py, i32 1
  %r0 = insertvalue <{ <4 x float>, <4 x float> }> undef, <4 x float> %v1, 0
  %r1 = insertvalue <{ <4 x float>, <4 x float> }> %r0, <4 x float> %color, 1
  ret <{ <4 x float>, <4 x float> }> %r1
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tri_xform_vs, !3, !6}
!3 = !{!4, !5}
!4 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!5 = !{!"air.vertex_output", !"generated(5colorDv4_f)", !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!6 = !{!7, !8, !9}
!7 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float2", !"air.arg_name", !"position"}
!8 = !{i32 1, !"air.vertex_input", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!9 = !{i32 2, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"xf"}
