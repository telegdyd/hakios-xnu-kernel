; ycbcr_rgb, a two-plane YCbCr picture into an RGBA texture, written as the LLVM IR a Metal compiler would emit for
;
;     kernel void ycbcr_rgb(texture2d<float, access::read>  luma   [[texture(0)]],
;                           texture2d<float, access::read>  chroma [[texture(1)]],
;                           texture2d<half, access::write>  out    [[texture(2)]],
;                           constant float4 *rows                  [[buffer(0)]],
;                           uint2 gid                              [[thread_position_in_grid]])
;     {
;       float4 v = float4(luma.read(gid).x, chroma.read(gid / 2).xy, 1);
;       out.write(half4(dot(rows[0], v), dot(rows[1], v), dot(rows[2], v), 1), gid);
;     }
;
; Hand-written, ours, MIT (tex_copy.ll says what of its shape is Apple's convention). The window server's copy of a video
; surface is made by it (runtime/ArcturusEngineCA.m, -hakiosDrawYCbCr): ROWS are the matrix and the range, the fourth
; column the constant term.

source_filename = "ycbcr_rgb"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, i32, i32)
declare void @air.write_texture_2d.v4f16(ptr addrspace(1), <2 x i32>, <4 x half>, i32, i32)

define void @ycbcr_rgb(ptr addrspace(1) %luma, ptr addrspace(1) %chroma, ptr addrspace(1) %out, ptr addrspace(2) %rows, <2 x i32> %gid) local_unnamed_addr {
  %half = lshr <2 x i32> %gid, <i32 1, i32 1>
  %lr = tail call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %luma, <2 x i32> %gid, i32 0, i32 0)
  %uv = tail call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %chroma, <2 x i32> %half, i32 0, i32 0)
  %l = extractvalue { <4 x float>, i8 } %lr, 0
  %c = extractvalue { <4 x float>, i8 } %uv, 0
  %y = extractelement <4 x float> %l, i32 0
  %u = extractelement <4 x float> %c, i32 0
  %v = extractelement <4 x float> %c, i32 1
  %pr = getelementptr inbounds <4 x float>, ptr addrspace(2) %rows, i64 0
  %mr = load <4 x float>, ptr addrspace(2) %pr, align 16
  %mr0 = extractelement <4 x float> %mr, i32 0
  %mr1 = extractelement <4 x float> %mr, i32 1
  %mr2 = extractelement <4 x float> %mr, i32 2
  %mr3 = extractelement <4 x float> %mr, i32 3
  %ar = fmul float %mr0, %y
  %br = fmul float %mr1, %u
  %cr = fmul float %mr2, %v
  %dr = fadd float %ar, %br
  %er = fadd float %dr, %cr
  %fr = fadd float %er, %mr3
  %hr = fptrunc float %fr to half
  %pg = getelementptr inbounds <4 x float>, ptr addrspace(2) %rows, i64 1
  %mg = load <4 x float>, ptr addrspace(2) %pg, align 16
  %mg0 = extractelement <4 x float> %mg, i32 0
  %mg1 = extractelement <4 x float> %mg, i32 1
  %mg2 = extractelement <4 x float> %mg, i32 2
  %mg3 = extractelement <4 x float> %mg, i32 3
  %ag = fmul float %mg0, %y
  %bg = fmul float %mg1, %u
  %cg = fmul float %mg2, %v
  %dg = fadd float %ag, %bg
  %eg = fadd float %dg, %cg
  %fg = fadd float %eg, %mg3
  %hg = fptrunc float %fg to half
  %pb = getelementptr inbounds <4 x float>, ptr addrspace(2) %rows, i64 2
  %mb = load <4 x float>, ptr addrspace(2) %pb, align 16
  %mb0 = extractelement <4 x float> %mb, i32 0
  %mb1 = extractelement <4 x float> %mb, i32 1
  %mb2 = extractelement <4 x float> %mb, i32 2
  %mb3 = extractelement <4 x float> %mb, i32 3
  %ab = fmul float %mb0, %y
  %bb = fmul float %mb1, %u
  %cb = fmul float %mb2, %v
  %db = fadd float %ab, %bb
  %eb = fadd float %db, %cb
  %fb = fadd float %eb, %mb3
  %hb = fptrunc float %fb to half
  %o0 = insertelement <4 x half> undef, half %hr, i32 0
  %o1 = insertelement <4 x half> %o0, half %hg, i32 1
  %o2 = insertelement <4 x half> %o1, half %hb, i32 2
  %o3 = insertelement <4 x half> %o2, half 0xH3C00, i32 3
  tail call void @air.write_texture_2d.v4f16(ptr addrspace(1) %out, <2 x i32> %gid, <4 x half> %o3, i32 0, i32 0)
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @ycbcr_rgb, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7, !8, !9}
!5 = !{i32 0, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, read>", !"air.arg_name", !"luma"}
!6 = !{i32 1, !"air.texture", !"air.location_index", i32 1, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, read>", !"air.arg_name", !"chroma"}
!7 = !{i32 2, !"air.texture", !"air.location_index", i32 2, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<half, write>", !"air.arg_name", !"out"}
!8 = !{i32 3, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"rows"}
!9 = !{i32 4, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}
