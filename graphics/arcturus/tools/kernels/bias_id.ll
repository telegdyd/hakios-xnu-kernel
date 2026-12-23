; bias_id, a kernel with a buffer it reads only when the pipeline says so:
; the LLVM IR a Metal compiler would emit for
;
;     constant bool add_bias [[function_constant(0)]];
;     kernel void bias_id(device uint *out        [[buffer(0)]],
;                         device const uint *bias [[buffer(1)]],
;                         uint gid                [[thread_position_in_grid]])
;     {
;       uint v = gid * 3;
;       if (add_bias) v += bias[gid];
;       out[gid] = v;
;     }
;
; A pipeline made with add_bias false leaves buffer 1 unbound, as a neural
; network's layer without a bias does: the dispatch must be taken all the same.
;
; Hand-written, ours, MIT: nothing in it comes from Apple; only the SHAPE of the
; metadata is Apple's convention (tools/kernels/fill_id.ll, tri_fc_fs.ll).

source_filename = "bias_id"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@add_bias.MTL_FC_INIT_0_b = internal addrspace(2) externally_initialized constant i8 undef, section "air.fc_initializer", align 1

define void @bias_id(ptr addrspace(1) %out, ptr addrspace(1) %bias, i32 %gid) local_unnamed_addr {
  %t = zext i32 %gid to i64
  %v = mul i32 %gid, 3
  %fb = load i8, ptr addrspace(2) @add_bias.MTL_FC_INIT_0_b, align 1
  %none = icmp eq i8 %fb, 0
  br i1 %none, label %store, label %add

add:
  %pb = getelementptr inbounds i32, ptr addrspace(1) %bias, i64 %t
  %bv = load i32, ptr addrspace(1) %pb, align 4
  %sum = add i32 %v, %bv
  br label %store

store:
  %r = phi i32 [ %v, %0 ], [ %sum, %add ]
  %po = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %t
  store i32 %r, ptr addrspace(1) %po, align 4
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}
!air.function_constants = !{!8}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @bias_id, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"bias"}
!7 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
!8 = !{ptr addrspace(2) @add_bias.MTL_FC_INIT_0_b, !"bool", !"add_bias", i32 0, i1 true}
