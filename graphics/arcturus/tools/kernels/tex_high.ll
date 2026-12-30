; tex_high: a texture past slot 15, which an instruction can name only through a register: its size at a constant level, and a
; texel at a constant level and at a place the thread makes. Each has a full register's alias and the slot's half one, and
; the two must not have the same number (tools/mesa/ir3-alias-numbers.patch).
;
;     kernel void tex_high(texture2d<float> in [[texture(22)]], device float4 *out [[buffer(0)]],
;                          uint2 at [[thread_position_in_grid]])
;     {
;       out[at.x] = in.read(at + uint2(3, 2), 1) * float(in.get_width(1));
;     }
;
; Hand-written, ours, MIT.

source_filename = "tex_high"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

declare { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1), <2 x i32>, i32, i32)
declare i32 @air.get_width_texture_2d(ptr addrspace(1), i32)

define void @tex_high(ptr addrspace(1) %in, ptr addrspace(1) %out, <2 x i32> %at) local_unnamed_addr {
  %place = add <2 x i32> %at, <i32 3, i32 2>
  %r = tail call { <4 x float>, i8 } @air.read_texture_2d.v4f32(ptr addrspace(1) %in, <2 x i32> %place, i32 1, i32 1)
  %c = extractvalue { <4 x float>, i8 } %r, 0
  %w = tail call i32 @air.get_width_texture_2d(ptr addrspace(1) %in, i32 1)
  %wf = uitofp i32 %w to float
  %w0 = insertelement <4 x float> undef, float %wf, i32 0
  %ws = shufflevector <4 x float> %w0, <4 x float> undef, <4 x i32> zeroinitializer
  %v = fmul <4 x float> %c, %ws
  %x = extractelement <2 x i32> %at, i64 0
  %i = zext i32 %x to i64
  %p = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 %i
  store <4 x float> %v, ptr addrspace(1) %p, align 16
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @tex_high, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7}
!5 = !{i32 0, !"air.texture", !"air.location_index", i32 22, i32 1, !"air.sample", !"air.arg_type_name", !"texture2d<float, sample>", !"air.arg_name", !"in"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!7 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"at"}
