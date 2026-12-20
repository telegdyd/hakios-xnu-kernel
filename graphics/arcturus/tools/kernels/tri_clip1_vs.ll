; tri_clip1_vs, a vertex function with one clip distance: the LLVM IR a Metal compiler would emit for
;
;     struct P { float4 position [[position]]; float clip [[clip_distance]] [1]; };
;     vertex P tri_clip1_vs(uint vid [[vertex_id]])
;     {
;       const float2 at[3] = { float2(-1, -1), float2(1, -1), float2(-1, 1) };
;       return P{ float4(at[vid], 0, 1), { at[vid].x + 0.5 } };
;     }
;
; The triangle of tri_flat_vs's first three vertices, cut at x = -0.5: the shape of VectorKit's elevatedFill_vertex.
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the metadata is Apple's convention (the
; member is an array, and air.arg_type_name on it says float).

source_filename = "tri_clip1_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <{ <4 x float>, [1 x float] }> @tri_clip1_vs(i32 %vid) local_unnamed_addr {
  %c2 = icmp eq i32 %vid, 2
  %c1 = icmp eq i32 %vid, 1
  %p2 = select i1 %c2, <4 x float> <float -1.000000e+00, float 1.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> <float -1.000000e+00, float -1.000000e+00, float 0.000000e+00, float 1.000000e+00>
  %p = select i1 %c1, <4 x float> <float 1.000000e+00, float -1.000000e+00, float 0.000000e+00, float 1.000000e+00>, <4 x float> %p2
  %x = extractelement <4 x float> %p, i64 0
  %y = extractelement <4 x float> %p, i64 1
  %d0 = fadd float %x, 5.000000e-01
  %r0 = insertvalue <{ <4 x float>, [1 x float] }> undef, <4 x float> %p, 0
  %r1 = insertvalue <{ <4 x float>, [1 x float] }> %r0, float %d0, 1, 0
  ret <{ <4 x float>, [1 x float] }> %r1
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tri_clip1_vs, !3, !4}
!3 = !{!10, !11}
!4 = !{!5}
!5 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
!10 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!11 = !{!"air.clip_distance", !"air.arg_type_name", !"float", !"air.arg_name", !"clip"}
