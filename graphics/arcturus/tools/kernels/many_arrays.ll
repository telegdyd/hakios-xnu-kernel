; many_arrays: nine small local arrays, 272 bytes together, as AppleCVAPhoto's compositeLightmap has twelve: half4 rows[4] and
; float weights[4] at an index only the run knows, seven half4[4] at constant ones.
;
;     kernel void many_arrays(device half4 *out [[buffer(0)]], constant uint &count [[buffer(1)]], uint gid [[thread_position_in_grid]])
;     {
;       half4 rows[4]; float weights[4]; half4 plain[7][4];   // (nine arrays)
;       rows[n] = plain[k][n] = half4(h); weights[n] = h;     // (n: 0 to 3)
;       for (uint i = 0; i < count; i++) rows[(gid + i) & 3] += plain[0][1] * half(weights[i & 3]) + ... + plain[6][1];
;       out[gid] = rows[gid & 3] + rows[0];
;     }
;
; Hand-written, ours, MIT.

source_filename = "many_arrays"

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define void @many_arrays(ptr addrspace(1) %out, ptr addrspace(2) %count, i32 %gid) local_unnamed_addr {
entry:
  %rows = alloca [4 x <4 x half>], align 8
  %weights = alloca [4 x float], align 4
  %plain0 = alloca [4 x <4 x half>], align 8
  %plain1 = alloca [4 x <4 x half>], align 8
  %plain2 = alloca [4 x <4 x half>], align 8
  %plain3 = alloca [4 x <4 x half>], align 8
  %plain4 = alloca [4 x <4 x half>], align 8
  %plain5 = alloca [4 x <4 x half>], align 8
  %plain6 = alloca [4 x <4 x half>], align 8
  %n = load i32, ptr addrspace(2) %count, align 4
  %s = trunc i32 %gid to i16
  %h = uitofp i16 %s to half
  %f = uitofp i32 %gid to float
  %v0 = insertelement <4 x half> undef, half %h, i32 0
  %v1 = insertelement <4 x half> %v0, half %h, i32 1
  %v2 = insertelement <4 x half> %v1, half %h, i32 2
  %v3 = insertelement <4 x half> %v2, half %h, i32 3
  %r0 = getelementptr inbounds [4 x <4 x half>], ptr %rows, i64 0, i64 0
  store <4 x half> %v3, ptr %r0, align 8
  %w0 = getelementptr inbounds [4 x float], ptr %weights, i64 0, i64 0
  store float %f, ptr %w0, align 4
  %p0_0 = getelementptr inbounds [4 x <4 x half>], ptr %plain0, i64 0, i64 0
  store <4 x half> %v3, ptr %p0_0, align 8
  %p1_0 = getelementptr inbounds [4 x <4 x half>], ptr %plain1, i64 0, i64 0
  store <4 x half> %v3, ptr %p1_0, align 8
  %p2_0 = getelementptr inbounds [4 x <4 x half>], ptr %plain2, i64 0, i64 0
  store <4 x half> %v3, ptr %p2_0, align 8
  %p3_0 = getelementptr inbounds [4 x <4 x half>], ptr %plain3, i64 0, i64 0
  store <4 x half> %v3, ptr %p3_0, align 8
  %p4_0 = getelementptr inbounds [4 x <4 x half>], ptr %plain4, i64 0, i64 0
  store <4 x half> %v3, ptr %p4_0, align 8
  %p5_0 = getelementptr inbounds [4 x <4 x half>], ptr %plain5, i64 0, i64 0
  store <4 x half> %v3, ptr %p5_0, align 8
  %p6_0 = getelementptr inbounds [4 x <4 x half>], ptr %plain6, i64 0, i64 0
  store <4 x half> %v3, ptr %p6_0, align 8
  %r1 = getelementptr inbounds [4 x <4 x half>], ptr %rows, i64 0, i64 1
  store <4 x half> %v3, ptr %r1, align 8
  %w1 = getelementptr inbounds [4 x float], ptr %weights, i64 0, i64 1
  store float %f, ptr %w1, align 4
  %p0_1 = getelementptr inbounds [4 x <4 x half>], ptr %plain0, i64 0, i64 1
  store <4 x half> %v3, ptr %p0_1, align 8
  %p1_1 = getelementptr inbounds [4 x <4 x half>], ptr %plain1, i64 0, i64 1
  store <4 x half> %v3, ptr %p1_1, align 8
  %p2_1 = getelementptr inbounds [4 x <4 x half>], ptr %plain2, i64 0, i64 1
  store <4 x half> %v3, ptr %p2_1, align 8
  %p3_1 = getelementptr inbounds [4 x <4 x half>], ptr %plain3, i64 0, i64 1
  store <4 x half> %v3, ptr %p3_1, align 8
  %p4_1 = getelementptr inbounds [4 x <4 x half>], ptr %plain4, i64 0, i64 1
  store <4 x half> %v3, ptr %p4_1, align 8
  %p5_1 = getelementptr inbounds [4 x <4 x half>], ptr %plain5, i64 0, i64 1
  store <4 x half> %v3, ptr %p5_1, align 8
  %p6_1 = getelementptr inbounds [4 x <4 x half>], ptr %plain6, i64 0, i64 1
  store <4 x half> %v3, ptr %p6_1, align 8
  %r2 = getelementptr inbounds [4 x <4 x half>], ptr %rows, i64 0, i64 2
  store <4 x half> %v3, ptr %r2, align 8
  %w2 = getelementptr inbounds [4 x float], ptr %weights, i64 0, i64 2
  store float %f, ptr %w2, align 4
  %p0_2 = getelementptr inbounds [4 x <4 x half>], ptr %plain0, i64 0, i64 2
  store <4 x half> %v3, ptr %p0_2, align 8
  %p1_2 = getelementptr inbounds [4 x <4 x half>], ptr %plain1, i64 0, i64 2
  store <4 x half> %v3, ptr %p1_2, align 8
  %p2_2 = getelementptr inbounds [4 x <4 x half>], ptr %plain2, i64 0, i64 2
  store <4 x half> %v3, ptr %p2_2, align 8
  %p3_2 = getelementptr inbounds [4 x <4 x half>], ptr %plain3, i64 0, i64 2
  store <4 x half> %v3, ptr %p3_2, align 8
  %p4_2 = getelementptr inbounds [4 x <4 x half>], ptr %plain4, i64 0, i64 2
  store <4 x half> %v3, ptr %p4_2, align 8
  %p5_2 = getelementptr inbounds [4 x <4 x half>], ptr %plain5, i64 0, i64 2
  store <4 x half> %v3, ptr %p5_2, align 8
  %p6_2 = getelementptr inbounds [4 x <4 x half>], ptr %plain6, i64 0, i64 2
  store <4 x half> %v3, ptr %p6_2, align 8
  %r3 = getelementptr inbounds [4 x <4 x half>], ptr %rows, i64 0, i64 3
  store <4 x half> %v3, ptr %r3, align 8
  %w3 = getelementptr inbounds [4 x float], ptr %weights, i64 0, i64 3
  store float %f, ptr %w3, align 4
  %p0_3 = getelementptr inbounds [4 x <4 x half>], ptr %plain0, i64 0, i64 3
  store <4 x half> %v3, ptr %p0_3, align 8
  %p1_3 = getelementptr inbounds [4 x <4 x half>], ptr %plain1, i64 0, i64 3
  store <4 x half> %v3, ptr %p1_3, align 8
  %p2_3 = getelementptr inbounds [4 x <4 x half>], ptr %plain2, i64 0, i64 3
  store <4 x half> %v3, ptr %p2_3, align 8
  %p3_3 = getelementptr inbounds [4 x <4 x half>], ptr %plain3, i64 0, i64 3
  store <4 x half> %v3, ptr %p3_3, align 8
  %p4_3 = getelementptr inbounds [4 x <4 x half>], ptr %plain4, i64 0, i64 3
  store <4 x half> %v3, ptr %p4_3, align 8
  %p5_3 = getelementptr inbounds [4 x <4 x half>], ptr %plain5, i64 0, i64 3
  store <4 x half> %v3, ptr %p5_3, align 8
  %p6_3 = getelementptr inbounds [4 x <4 x half>], ptr %plain6, i64 0, i64 3
  store <4 x half> %v3, ptr %p6_3, align 8
  %none = icmp eq i32 %n, 0
  br i1 %none, label %give, label %add
add:
  %j = phi i32 [ 0, %entry ], [ %j1, %add ]
  %t0 = add i32 %gid, %j
  %t = and i32 %t0, 3
  %u = and i32 %j, 3
  %t64 = zext i32 %t to i64
  %u64 = zext i32 %u to i64
  %pr = getelementptr inbounds [4 x <4 x half>], ptr %rows, i64 0, i64 %t64
  %pw = getelementptr inbounds [4 x float], ptr %weights, i64 0, i64 %u64
  %row = load <4 x half>, ptr %pr, align 8
  %wf = load float, ptr %pw, align 4
  %wh = fptrunc float %wf to half
  %x0 = insertelement <4 x half> %row, half %wh, i32 0
  %sum0 = fadd <4 x half> %row, %x0
  %l0 = load <4 x half>, ptr %p0_1, align 8
  %sum1 = fadd <4 x half> %sum0, %l0
  %l1 = load <4 x half>, ptr %p1_1, align 8
  %sum2 = fadd <4 x half> %sum1, %l1
  %l2 = load <4 x half>, ptr %p2_1, align 8
  %sum3 = fadd <4 x half> %sum2, %l2
  %l3 = load <4 x half>, ptr %p3_1, align 8
  %sum4 = fadd <4 x half> %sum3, %l3
  %l4 = load <4 x half>, ptr %p4_1, align 8
  %sum5 = fadd <4 x half> %sum4, %l4
  %l5 = load <4 x half>, ptr %p5_1, align 8
  %sum6 = fadd <4 x half> %sum5, %l5
  %l6 = load <4 x half>, ptr %p6_1, align 8
  %sum7 = fadd <4 x half> %sum6, %l6
  store <4 x half> %sum7, ptr %pr, align 8
  %j1 = add i32 %j, 1
  %e = icmp eq i32 %j1, %n
  br i1 %e, label %give, label %add
give:
  %g3 = and i32 %gid, 3
  %g64 = zext i32 %g3 to i64
  %pg = getelementptr inbounds [4 x <4 x half>], ptr %rows, i64 0, i64 %g64
  %o0 = load <4 x half>, ptr %pg, align 8
  %o1 = load <4 x half>, ptr %r0, align 8
  %o = fadd <4 x half> %o0, %o1
  %at = zext i32 %gid to i64
  %po = getelementptr inbounds <4 x half>, ptr addrspace(1) %out, i64 %at
  store <4 x half> %o, ptr addrspace(1) %po, align 8
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @many_arrays, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"half4", !"air.arg_name", !"out"}
!6 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 4, !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"count"}
!7 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
