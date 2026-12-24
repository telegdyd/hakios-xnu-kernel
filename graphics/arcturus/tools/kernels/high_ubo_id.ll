; high_ubo_id: a kernel whose constant buffers are at the top of Metal's table, as MPS has a convolution's:
;
;     kernel void high_ubo_id(device uint *out [[buffer(0)]], constant uint *a [[buffer(28)]], constant uint *b [[buffer(29)]],
;                             constant uint &c [[buffer(30)]], uint gid [[thread_position_in_grid]])
;     {
;       out[gid] = a[c + gid] + 1000 * b[c + gid];
;     }
;
; a and b are read through UBO descriptors (an index ir3 cannot push), c from the constants. The compiler numbers the three
; 0, 1 and 2 (compiler.cpp: packUbos). Hand-written, ours, MIT; the metadata's shape is Apple's convention, as in fill_id.ll.

source_filename = "high_ubo_id"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define void @high_ubo_id(ptr addrspace(1) %out, ptr addrspace(2) %a, ptr addrspace(2) %b, ptr addrspace(2) %c, i32 %gid) local_unnamed_addr {
  %first = load i32, ptr addrspace(2) %c, align 4
  %i = add i32 %first, %gid
  %at = zext i32 %i to i64
  %pa = getelementptr inbounds i32, ptr addrspace(2) %a, i64 %at
  %va = load i32, ptr addrspace(2) %pa, align 4
  %pb = getelementptr inbounds i32, ptr addrspace(2) %b, i64 %at
  %vb = load i32, ptr addrspace(2) %pb, align 4
  %x = mul i32 %vb, 1000
  %v = add i32 %va, %x
  %g = zext i32 %gid to i64
  %po = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %g
  store i32 %v, ptr addrspace(1) %po, align 4
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @high_ubo_id, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7, !8, !9}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 28, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"a"}
!7 = !{i32 2, !"air.buffer", !"air.location_index", i32 29, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"b"}
!8 = !{i32 3, !"air.buffer", !"air.buffer_size", i32 4, !"air.location_index", i32 30, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"c"}
!9 = !{i32 4, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
