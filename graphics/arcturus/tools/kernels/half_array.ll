; half_array: four half4 kept in a local array, filled by one loop and stored by another at an index only the loop knows
; (the count is the buffer's, so that nothing unrolls it), as MetalPerformanceShaders' upscalers keep the pixels they sum.
;
;     kernel void half_array(device half4 *out [[buffer(0)]], constant uint &count [[buffer(1)]], uint gid [[thread_position_in_grid]])
;     {
;       half4 sums[4];
;       for (uint i = 0; i < 4; i++) sums[i] = half4(half(ushort(gid + i)));
;       for (uint i = 0; i < count; i++) sums[(gid + i) & 3] += sums[i & 3];
;       for (uint i = 0; i < 4; i++) out[gid * 4 + i] = sums[i];
;     }
;
; Hand-written, ours, MIT.

source_filename = "half_array"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define void @half_array(ptr addrspace(1) %out, ptr addrspace(2) %count, i32 %gid) local_unnamed_addr {
entry:
  %sums = alloca [4 x <4 x half>], align 8
  %n = load i32, ptr addrspace(2) %count, align 4
  br label %fill
fill:
  %i = phi i32 [ 0, %entry ], [ %i1, %fill ]
  %g = add i32 %gid, %i
  %s = trunc i32 %g to i16
  %h = uitofp i16 %s to half
  %v0 = insertelement <4 x half> undef, half %h, i32 0
  %v1 = insertelement <4 x half> %v0, half %h, i32 1
  %v2 = insertelement <4 x half> %v1, half %h, i32 2
  %v3 = insertelement <4 x half> %v2, half %h, i32 3
  %i64 = zext i32 %i to i64
  %p = getelementptr inbounds [4 x <4 x half>], ptr %sums, i64 0, i64 %i64
  store <4 x half> %v3, ptr %p, align 8
  %i1 = add i32 %i, 1
  %d = icmp eq i32 %i1, 4
  br i1 %d, label %head, label %fill
head:
  %none = icmp eq i32 %n, 0
  br i1 %none, label %give, label %add
add:
  %j = phi i32 [ 0, %head ], [ %j1, %add ]
  %t0 = add i32 %gid, %j
  %t = and i32 %t0, 3
  %f = and i32 %j, 3
  %t64 = zext i32 %t to i64
  %f64 = zext i32 %f to i64
  %pt = getelementptr inbounds [4 x <4 x half>], ptr %sums, i64 0, i64 %t64
  %pf = getelementptr inbounds [4 x <4 x half>], ptr %sums, i64 0, i64 %f64
  %a = load <4 x half>, ptr %pt, align 8
  %b = load <4 x half>, ptr %pf, align 8
  %c = fadd <4 x half> %a, %b
  store <4 x half> %c, ptr %pt, align 8
  %j1 = add i32 %j, 1
  %e = icmp eq i32 %j1, %n
  br i1 %e, label %give, label %add
give:
  %k = phi i32 [ 0, %head ], [ 0, %add ], [ %k1, %give ]
  %k64 = zext i32 %k to i64
  %pk = getelementptr inbounds [4 x <4 x half>], ptr %sums, i64 0, i64 %k64
  %o = load <4 x half>, ptr %pk, align 8
  %row = mul i32 %gid, 4
  %at = add i32 %row, %k
  %at64 = zext i32 %at to i64
  %po = getelementptr inbounds <4 x half>, ptr addrspace(1) %out, i64 %at64
  store <4 x half> %o, ptr addrspace(1) %po, align 8
  %k1 = add i32 %k, 1
  %z = icmp eq i32 %k1, 4
  br i1 %z, label %end, label %give
end:
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @half_array, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"half4", !"air.arg_name", !"out"}
!6 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 4, !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"count"}
!7 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
