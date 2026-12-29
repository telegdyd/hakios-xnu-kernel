; tri_gl_vs, a vertex function as OpenGL ES's GLSL becomes one: the LLVM IR for
;
;     attribute vec4 at; attribute float size;
;     void main() { gl_Position = at; gl_PointSize = size; }
;
; gl_PointSize is mediump in GLSL ES, so the result's point size is a half, which Metal's own shaders never have. The
; rasterizer reads it as a 32-bit float (air_to_nir.c: translate_output).
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the metadata is Apple's convention.

source_filename = "tri_gl_vs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define { half, <4 x float> } @tri_gl_vs(<4 x float> %at, half %size) local_unnamed_addr {
  %r0 = insertvalue { half, <4 x float> } undef, <4 x float> %at, 1
  %r1 = insertvalue { half, <4 x float> } %r0, half %size, 0
  ret { half, <4 x float> } %r1
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.vertex = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"OpenGL ES GLSL", i32 1, i32 0, i32 0}
!2 = !{ptr @tri_gl_vs, !3, !6}
!3 = !{!4, !5}
!4 = !{!"air.point_size"}
!5 = !{!"air.position"}
!6 = !{!7, !8}
!7 = !{i32 0, !"air.vertex_input", !"air.location_index", i32 0, i32 1, !"air.arg_type_name", !"float4", !"air.arg_name", !"at"}
!8 = !{i32 1, !"air.vertex_input", !"air.location_index", i32 1, i32 1, !"air.arg_type_name", !"half", !"air.arg_name", !"size"}
