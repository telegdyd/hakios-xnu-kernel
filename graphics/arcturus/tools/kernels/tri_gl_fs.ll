; tri_gl_fs, a fragment function as OpenGL ES's GLSL becomes one: the LLVM IR for
;
;     precision mediump float;
;     void main() { gl_FragColor = vec4(gl_FragCoord.xy / 64.0, gl_PointCoord); }
;
; gl_FragCoord and gl_PointCoord are mediump in GLSL ES, so they arrive as half4 and half2, which Metal's own shaders
; never ask for: a float narrowed, not an integer converted (air_to_nir.c: fit).
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the metadata is Apple's convention.

source_filename = "tri_gl_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define { <4 x half> } @tri_gl_fs(<4 x half> %at, <2 x half> %pc) local_unnamed_addr {
  %xy = shufflevector <4 x half> %at, <4 x half> undef, <2 x i32> <i32 0, i32 1>
  %n = fdiv <2 x half> %xy, <half 0xH5400, half 0xH5400>
  %v = shufflevector <2 x half> %n, <2 x half> %pc, <4 x i32> <i32 0, i32 1, i32 2, i32 3>
  %r = insertvalue { <4 x half> } undef, <4 x half> %v, 0
  ret { <4 x half> } %r
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"OpenGL ES GLSL", i32 1, i32 0, i32 0}
!2 = !{ptr @tri_gl_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0}
!5 = !{!6, !7}
!6 = !{i32 0, !"air.position", !"air.arg_type_name", !"half4"}
!7 = !{i32 1, !"air.point_coord", !"air.arg_type_name", !"half2"}
