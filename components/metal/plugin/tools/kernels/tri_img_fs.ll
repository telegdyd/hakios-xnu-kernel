; tri_img_fs, a fragment function that stores into a texture as an image -- what CoreAnimation's inplace_copy_lph does
; through its texture 3 on the Apple4 path: the LLVM IR a Metal compiler would emit for
;
;     fragment float4 tri_img_fs(float4 pos [[position]], texture2d<float, access::write> out [[texture(1)]])
;     {
;       out.write(float4(0.25, 0.5, 0.75, 1), uint2(pos.xy));
;       return float4(1, 0, 0, 1);
;     }
;
; Its image is IBO num_ssbos + 1 (ir3_image.c:50-52) of the 3D pipeline's one table: compiled for a program whose
; vertex stage has IBOs of its own, it moves past them (compileStage's iboBase), and the draw puts the texture's
; storage view there (render.cpp: gfxIbos).
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the metadata and of the intrinsic's
; signature is Apple's convention.

source_filename = "tri_img_fs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare void @air.write_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, <4 x float>, i32, i32)

define <4 x float> @tri_img_fs(<4 x float> %pos, ptr addrspace(1) %out) local_unnamed_addr {
  %px = extractelement <4 x float> %pos, i32 0
  %py = extractelement <4 x float> %pos, i32 1
  %x = fptoui float %px to i32
  %y = fptoui float %py to i32
  %c0 = insertelement <2 x i32> undef, i32 %x, i32 0
  %c = insertelement <2 x i32> %c0, i32 %y, i32 1
  tail call void @air.write_texture_2d.v4f32(ptr addrspace(1) %out, <2 x i32> %c, <4 x float> <float 2.500000e-01, float 5.000000e-01, float 7.500000e-01, float 1.000000e+00>, i32 0, i32 0)
  ret <4 x float> <float 1.000000e+00, float 0.000000e+00, float 0.000000e+00, float 1.000000e+00>
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.fragment = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tri_img_fs, !3, !5}
!3 = !{!4}
!4 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4"}
!5 = !{!6, !7}
!6 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"pos"}
!7 = !{i32 1, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, write>", !"air.arg_name", !"out"}
