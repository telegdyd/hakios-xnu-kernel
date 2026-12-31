; crowded: sixteen float4 summed up one way and then the other, so that all of them are kept at once: more registers than a
; threadgroup of 1024 threads, which wait at the barrier together, leaves a thread (CompiledKernel::few).
;
;     kernel void crowded(device float4 *out [[buffer(0)]], constant float4 *in [[buffer(1)]], uint gid [[thread_position_in_grid]])
;     {
;       float4 v[16];
;       for (uint i = 0; i < 16; i++) v[i] = in[gid + i * 3];
;       threadgroup_barrier(mem_flags::mem_device);
;       float4 s = v[0]; for (uint i = 1; i < 16; i++) s = s * v[i] + v[i].wzyx;
;       for (uint i = 0; i < 16; i++) s = s * v[i] + v[i].wzyx;
;       out[gid] = s;
;     }
;
; Hand-written, ours, MIT.

source_filename = "crowded"

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define void @crowded(ptr addrspace(1) %out, ptr addrspace(2) %in, i32 %gid) local_unnamed_addr {
entry:
  %a0 = add i32 %gid, 0
  %w0 = zext i32 %a0 to i64
  %p0 = getelementptr inbounds <4 x float>, ptr addrspace(2) %in, i64 %w0
  %v0 = load <4 x float>, ptr addrspace(2) %p0, align 16
  %a1 = add i32 %gid, 3
  %w1 = zext i32 %a1 to i64
  %p1 = getelementptr inbounds <4 x float>, ptr addrspace(2) %in, i64 %w1
  %v1 = load <4 x float>, ptr addrspace(2) %p1, align 16
  %a2 = add i32 %gid, 6
  %w2 = zext i32 %a2 to i64
  %p2 = getelementptr inbounds <4 x float>, ptr addrspace(2) %in, i64 %w2
  %v2 = load <4 x float>, ptr addrspace(2) %p2, align 16
  %a3 = add i32 %gid, 9
  %w3 = zext i32 %a3 to i64
  %p3 = getelementptr inbounds <4 x float>, ptr addrspace(2) %in, i64 %w3
  %v3 = load <4 x float>, ptr addrspace(2) %p3, align 16
  %a4 = add i32 %gid, 12
  %w4 = zext i32 %a4 to i64
  %p4 = getelementptr inbounds <4 x float>, ptr addrspace(2) %in, i64 %w4
  %v4 = load <4 x float>, ptr addrspace(2) %p4, align 16
  %a5 = add i32 %gid, 15
  %w5 = zext i32 %a5 to i64
  %p5 = getelementptr inbounds <4 x float>, ptr addrspace(2) %in, i64 %w5
  %v5 = load <4 x float>, ptr addrspace(2) %p5, align 16
  %a6 = add i32 %gid, 18
  %w6 = zext i32 %a6 to i64
  %p6 = getelementptr inbounds <4 x float>, ptr addrspace(2) %in, i64 %w6
  %v6 = load <4 x float>, ptr addrspace(2) %p6, align 16
  %a7 = add i32 %gid, 21
  %w7 = zext i32 %a7 to i64
  %p7 = getelementptr inbounds <4 x float>, ptr addrspace(2) %in, i64 %w7
  %v7 = load <4 x float>, ptr addrspace(2) %p7, align 16
  %a8 = add i32 %gid, 24
  %w8 = zext i32 %a8 to i64
  %p8 = getelementptr inbounds <4 x float>, ptr addrspace(2) %in, i64 %w8
  %v8 = load <4 x float>, ptr addrspace(2) %p8, align 16
  %a9 = add i32 %gid, 27
  %w9 = zext i32 %a9 to i64
  %p9 = getelementptr inbounds <4 x float>, ptr addrspace(2) %in, i64 %w9
  %v9 = load <4 x float>, ptr addrspace(2) %p9, align 16
  %a10 = add i32 %gid, 30
  %w10 = zext i32 %a10 to i64
  %p10 = getelementptr inbounds <4 x float>, ptr addrspace(2) %in, i64 %w10
  %v10 = load <4 x float>, ptr addrspace(2) %p10, align 16
  %a11 = add i32 %gid, 33
  %w11 = zext i32 %a11 to i64
  %p11 = getelementptr inbounds <4 x float>, ptr addrspace(2) %in, i64 %w11
  %v11 = load <4 x float>, ptr addrspace(2) %p11, align 16
  %a12 = add i32 %gid, 36
  %w12 = zext i32 %a12 to i64
  %p12 = getelementptr inbounds <4 x float>, ptr addrspace(2) %in, i64 %w12
  %v12 = load <4 x float>, ptr addrspace(2) %p12, align 16
  %a13 = add i32 %gid, 39
  %w13 = zext i32 %a13 to i64
  %p13 = getelementptr inbounds <4 x float>, ptr addrspace(2) %in, i64 %w13
  %v13 = load <4 x float>, ptr addrspace(2) %p13, align 16
  %a14 = add i32 %gid, 42
  %w14 = zext i32 %a14 to i64
  %p14 = getelementptr inbounds <4 x float>, ptr addrspace(2) %in, i64 %w14
  %v14 = load <4 x float>, ptr addrspace(2) %p14, align 16
  %a15 = add i32 %gid, 45
  %w15 = zext i32 %a15 to i64
  %p15 = getelementptr inbounds <4 x float>, ptr addrspace(2) %in, i64 %w15
  %v15 = load <4 x float>, ptr addrspace(2) %p15, align 16
  tail call void @air.wg.barrier(i32 1, i32 5, i32 1) #0
  %r1 = shufflevector <4 x float> %v1, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %m1 = fmul <4 x float> %v0, %v1
  %s1 = fadd <4 x float> %m1, %r1
  %r2 = shufflevector <4 x float> %v2, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %m2 = fmul <4 x float> %s1, %v2
  %s2 = fadd <4 x float> %m2, %r2
  %r3 = shufflevector <4 x float> %v3, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %m3 = fmul <4 x float> %s2, %v3
  %s3 = fadd <4 x float> %m3, %r3
  %r4 = shufflevector <4 x float> %v4, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %m4 = fmul <4 x float> %s3, %v4
  %s4 = fadd <4 x float> %m4, %r4
  %r5 = shufflevector <4 x float> %v5, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %m5 = fmul <4 x float> %s4, %v5
  %s5 = fadd <4 x float> %m5, %r5
  %r6 = shufflevector <4 x float> %v6, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %m6 = fmul <4 x float> %s5, %v6
  %s6 = fadd <4 x float> %m6, %r6
  %r7 = shufflevector <4 x float> %v7, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %m7 = fmul <4 x float> %s6, %v7
  %s7 = fadd <4 x float> %m7, %r7
  %r8 = shufflevector <4 x float> %v8, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %m8 = fmul <4 x float> %s7, %v8
  %s8 = fadd <4 x float> %m8, %r8
  %r9 = shufflevector <4 x float> %v9, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %m9 = fmul <4 x float> %s8, %v9
  %s9 = fadd <4 x float> %m9, %r9
  %r10 = shufflevector <4 x float> %v10, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %m10 = fmul <4 x float> %s9, %v10
  %s10 = fadd <4 x float> %m10, %r10
  %r11 = shufflevector <4 x float> %v11, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %m11 = fmul <4 x float> %s10, %v11
  %s11 = fadd <4 x float> %m11, %r11
  %r12 = shufflevector <4 x float> %v12, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %m12 = fmul <4 x float> %s11, %v12
  %s12 = fadd <4 x float> %m12, %r12
  %r13 = shufflevector <4 x float> %v13, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %m13 = fmul <4 x float> %s12, %v13
  %s13 = fadd <4 x float> %m13, %r13
  %r14 = shufflevector <4 x float> %v14, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %m14 = fmul <4 x float> %s13, %v14
  %s14 = fadd <4 x float> %m14, %r14
  %r15 = shufflevector <4 x float> %v15, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %m15 = fmul <4 x float> %s14, %v15
  %s15 = fadd <4 x float> %m15, %r15
  %q0 = shufflevector <4 x float> %v0, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %n0 = fmul <4 x float> %s15, %v0
  %t0 = fadd <4 x float> %n0, %q0
  %q1 = shufflevector <4 x float> %v1, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %n1 = fmul <4 x float> %t0, %v1
  %t1 = fadd <4 x float> %n1, %q1
  %q2 = shufflevector <4 x float> %v2, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %n2 = fmul <4 x float> %t1, %v2
  %t2 = fadd <4 x float> %n2, %q2
  %q3 = shufflevector <4 x float> %v3, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %n3 = fmul <4 x float> %t2, %v3
  %t3 = fadd <4 x float> %n3, %q3
  %q4 = shufflevector <4 x float> %v4, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %n4 = fmul <4 x float> %t3, %v4
  %t4 = fadd <4 x float> %n4, %q4
  %q5 = shufflevector <4 x float> %v5, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %n5 = fmul <4 x float> %t4, %v5
  %t5 = fadd <4 x float> %n5, %q5
  %q6 = shufflevector <4 x float> %v6, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %n6 = fmul <4 x float> %t5, %v6
  %t6 = fadd <4 x float> %n6, %q6
  %q7 = shufflevector <4 x float> %v7, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %n7 = fmul <4 x float> %t6, %v7
  %t7 = fadd <4 x float> %n7, %q7
  %q8 = shufflevector <4 x float> %v8, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %n8 = fmul <4 x float> %t7, %v8
  %t8 = fadd <4 x float> %n8, %q8
  %q9 = shufflevector <4 x float> %v9, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %n9 = fmul <4 x float> %t8, %v9
  %t9 = fadd <4 x float> %n9, %q9
  %q10 = shufflevector <4 x float> %v10, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %n10 = fmul <4 x float> %t9, %v10
  %t10 = fadd <4 x float> %n10, %q10
  %q11 = shufflevector <4 x float> %v11, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %n11 = fmul <4 x float> %t10, %v11
  %t11 = fadd <4 x float> %n11, %q11
  %q12 = shufflevector <4 x float> %v12, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %n12 = fmul <4 x float> %t11, %v12
  %t12 = fadd <4 x float> %n12, %q12
  %q13 = shufflevector <4 x float> %v13, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %n13 = fmul <4 x float> %t12, %v13
  %t13 = fadd <4 x float> %n13, %q13
  %q14 = shufflevector <4 x float> %v14, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %n14 = fmul <4 x float> %t13, %v14
  %t14 = fadd <4 x float> %n14, %q14
  %q15 = shufflevector <4 x float> %v15, <4 x float> undef, <4 x i32> <i32 3, i32 2, i32 1, i32 0>
  %n15 = fmul <4 x float> %t14, %v15
  %t15 = fadd <4 x float> %n15, %q15
  %at = zext i32 %gid to i64
  %po = getelementptr inbounds <4 x float>, ptr addrspace(1) %out, i64 %at
  store <4 x float> %t15, ptr addrspace(1) %po, align 16
  ret void
}

declare void @air.wg.barrier(i32, i32, i32) local_unnamed_addr #0

attributes #0 = { convergent nounwind }

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @crowded, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"out"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"float4", !"air.arg_name", !"in"}
!7 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
