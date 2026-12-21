; A visible function for linked_fs.ll that takes the first of the two arguments passed to it, as a stitched function whose
; graph names fewer inputs than RenderBox's custom effects pass does. Hand-written.
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define <4 x float> @custom_fn(<2 x float> %p) local_unnamed_addr {
  %r = shufflevector <2 x float> %p, <2 x float> undef, <4 x i32> <i32 0, i32 1, i32 0, i32 1>
  ret <4 x float> %r
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.visible = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @custom_fn, !3, !5}
!3 = !{!4}
!4 = !{!"air.visible_output", !"air.arg_type_name", !"float4"}
!5 = !{!6}
!6 = !{i32 0, !"air.visible_input", !"air.arg_type_name", !"float2", !"air.arg_name", !"position"}
