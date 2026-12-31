; forms: the number formats and the small operations MPS's kernels compute in, each on the same word W = in[g], 24 results a
; thread at out[24 g]: bfloat (the upper half of a float, rounded to the nearest, a half to even), the 8-bit floats
; e4m3 (with infinities, and FN without), e5m2, the integer intrinsics, asinh, acosh, atanh, the four-bit packings.
; W is function constant 0 where the pipeline gives one: the compiler then works all of it out by itself.
; Which result is which: validation/values_check.py, which computes every one its own way and compares. Hand-written, MIT.
source_filename = "forms"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

@word.MTL_FC_INIT_0_j = internal addrspace(2) externally_initialized constant i32 undef, section "air.fc_initializer", align 4

declare i1 @air.is_function_constant_defined(ptr addrspace(2) nocapture) local_unnamed_addr
declare <4 x float> @air.unpack.sint4x4.v4f32(i16)
declare <4 x float> @air.unpack.uint4x4.v4f32(i16)
declare bfloat @air.convert.f.bf16.f.f32(float)
declare bfloat @air.convert.f.bf16.s.i32(i32)
declare float @air.acosh.f32(float)
declare float @air.asinh.f32(float)
declare float @air.atanh.f32(float)
declare float @air.convert.f.f32.f.bf16(bfloat)
declare float @air.convert.f.f32.f.f8e4m3(i8)
declare float @air.convert.f.f32.f.f8e4m3fn(i8)
declare float @air.convert.f.f32.f.f8e5m2(i8)
declare float @air.fabs.f32(float)
declare float @llvm.maxnum.f32(float, float)
declare i16 @air.pack.sint2x8.v2f32(<2 x float>)
declare i16 @llvm.ctpop.i16(i16)
declare i16 @llvm.fshr.i16(i16, i16, i16)
declare i32 @air.convert.s.i32.f.bf16(bfloat)
declare i32 @llvm.abs.i32(i32, i1)
declare i32 @llvm.fshl.i32(i32, i32, i32)
declare i8 @air.convert.f.f8e4m3.f.f32(float)
declare i8 @air.convert.f.f8e4m3fn.f.f32(float)
declare i8 @air.convert.f.f8e5m2.f.f32(float)

define void @forms(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %g) local_unnamed_addr {
entry:
  %g64 = zext i32 %g to i64
  %ip = getelementptr inbounds i32, ptr addrspace(1) %in, i64 %g64
  %w.in = load i32, ptr addrspace(1) %ip, align 4
  %given = call i1 @air.is_function_constant_defined(ptr addrspace(2) @word.MTL_FC_INIT_0_j)
  br i1 %given, label %constant, label %same

constant:
  %w.fc = load i32, ptr addrspace(2) @word.MTL_FC_INIT_0_j, align 4
  br label %same

same:
  %w = phi i32 [ %w.in, %entry ], [ %w.fc, %constant ]
  %r = mul i64 %g64, 24
  %row = getelementptr inbounds i32, ptr addrspace(1) %out, i64 %r
  %f = bitcast i32 %w to float
  %w.lo = trunc i32 %w to i16
  %w.up = lshr i32 %w, 16
  %w.hi = trunc i32 %w.up to i16
  %byte = trunc i32 %w to i8
  %lo = bitcast i16 %w.lo to bfloat
  %hi = bitcast i16 %w.hi to bfloat
  %sm.a = and i16 %w.lo, -31873
  %sm.b = or i16 %sm.a, 16512
  %small = bitcast i16 %sm.b to bfloat

  %t1 = call bfloat @air.convert.f.bf16.f.f32(float %f)
  %t2 = bitcast bfloat %t1 to i16
  %t3 = zext i16 %t2 to i32
  %t4 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 0
  store i32 %t3, ptr addrspace(1) %t4, align 4

  %t5 = call i8 @air.convert.f.f8e4m3fn.f.f32(float %f)
  %t6 = zext i8 %t5 to i32
  %t7 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 1
  store i32 %t6, ptr addrspace(1) %t7, align 4

  %t8 = call i8 @air.convert.f.f8e4m3.f.f32(float %f)
  %t9 = zext i8 %t8 to i32
  %t10 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 2
  store i32 %t9, ptr addrspace(1) %t10, align 4

  %t11 = call i8 @air.convert.f.f8e5m2.f.f32(float %f)
  %t12 = zext i8 %t11 to i32
  %t13 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 3
  store i32 %t12, ptr addrspace(1) %t13, align 4

  %t14 = call float @air.convert.f.f32.f.f8e4m3fn(i8 %byte)
  %t15 = bitcast float %t14 to i32
  %t16 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 4
  store i32 %t15, ptr addrspace(1) %t16, align 4

  %t17 = call float @air.convert.f.f32.f.f8e4m3(i8 %byte)
  %t18 = bitcast float %t17 to i32
  %t19 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 5
  store i32 %t18, ptr addrspace(1) %t19, align 4

  %t20 = call float @air.convert.f.f32.f.f8e5m2(i8 %byte)
  %t21 = bitcast float %t20 to i32
  %t22 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 6
  store i32 %t21, ptr addrspace(1) %t22, align 4

  %t23 = fmul bfloat %lo, %hi
  %t24 = bitcast bfloat %t23 to i16
  %t25 = zext i16 %t24 to i32
  %t26 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 7
  store i32 %t25, ptr addrspace(1) %t26, align 4

  %t27 = fadd bfloat %lo, %hi
  %t28 = bitcast bfloat %t27 to i16
  %t29 = zext i16 %t28 to i32
  %t30 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 8
  store i32 %t29, ptr addrspace(1) %t30, align 4

  %t31 = fcmp olt bfloat %lo, %hi
  %t32 = zext i1 %t31 to i32
  %t33 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 9
  store i32 %t32, ptr addrspace(1) %t33, align 4

  %t34 = call i32 @llvm.fshl.i32(i32 %w, i32 %w, i32 7)
  %t35 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 10
  store i32 %t34, ptr addrspace(1) %t35, align 4

  %t36 = call i16 @llvm.fshr.i16(i16 %w.lo, i16 %w.hi, i16 5)
  %t37 = zext i16 %t36 to i32
  %t38 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 11
  store i32 %t37, ptr addrspace(1) %t38, align 4

  %t39 = call i32 @llvm.abs.i32(i32 %w, i1 false)
  %t40 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 12
  store i32 %t39, ptr addrspace(1) %t40, align 4

  %t41 = call i16 @llvm.ctpop.i16(i16 %w.lo)
  %t42 = zext i16 %t41 to i32
  %t43 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 13
  store i32 %t42, ptr addrspace(1) %t43, align 4

  %t44 = call float @air.convert.f.f32.f.bf16(bfloat %lo)
  %t45 = bitcast float %t44 to i32
  %t46 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 14
  store i32 %t45, ptr addrspace(1) %t46, align 4

  %t47 = call float @air.asinh.f32(float %f)
  %t48 = bitcast float %t47 to i32
  %t49 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 15
  store i32 %t48, ptr addrspace(1) %t49, align 4

  %t50 = call float @air.fabs.f32(float %f)
  %t51 = fadd float %t50, 1.0
  %t52 = call float @air.acosh.f32(float %t51)
  %t53 = bitcast float %t52 to i32
  %t54 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 16
  store i32 %t53, ptr addrspace(1) %t54, align 4

  %t55 = fdiv float %f, %t51
  %t56 = call float @air.atanh.f32(float %t55)
  %t57 = bitcast float %t56 to i32
  %t58 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 17
  store i32 %t57, ptr addrspace(1) %t58, align 4

  %t59 = call <4 x float> @air.unpack.sint4x4.v4f32(i16 %w.lo)
  %t60 = extractelement <4 x float> %t59, i32 0
  %t61 = fmul float %t60, 1.0
  %t62 = extractelement <4 x float> %t59, i32 1
  %t63 = fmul float %t62, 32.0
  %t64 = fadd float %t61, %t63
  %t65 = extractelement <4 x float> %t59, i32 2
  %t66 = fmul float %t65, 1024.0
  %t67 = fadd float %t64, %t66
  %t68 = extractelement <4 x float> %t59, i32 3
  %t69 = fmul float %t68, 32768.0
  %t70 = fadd float %t67, %t69
  %t71 = bitcast float %t70 to i32
  %t72 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 18
  store i32 %t71, ptr addrspace(1) %t72, align 4

  %t73 = call <4 x float> @air.unpack.uint4x4.v4f32(i16 %w.lo)
  %t74 = extractelement <4 x float> %t73, i32 0
  %t75 = fmul float %t74, 1.0
  %t76 = extractelement <4 x float> %t73, i32 1
  %t77 = fmul float %t76, 32.0
  %t78 = fadd float %t75, %t77
  %t79 = extractelement <4 x float> %t73, i32 2
  %t80 = fmul float %t79, 1024.0
  %t81 = fadd float %t78, %t80
  %t82 = extractelement <4 x float> %t73, i32 3
  %t83 = fmul float %t82, 32768.0
  %t84 = fadd float %t81, %t83
  %t85 = bitcast float %t84 to i32
  %t86 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 19
  store i32 %t85, ptr addrspace(1) %t86, align 4

  %t87 = insertelement <2 x float> undef, float %f, i32 0
  %t88 = insertelement <2 x float> %t87, float %t55, i32 1
  %t89 = call i16 @air.pack.sint2x8.v2f32(<2 x float> %t88)
  %t90 = zext i16 %t89 to i32
  %t91 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 20
  store i32 %t90, ptr addrspace(1) %t91, align 4

  %t92 = call i32 @air.convert.s.i32.f.bf16(bfloat %small)
  %t93 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 21
  store i32 %t92, ptr addrspace(1) %t93, align 4

  %t94 = call bfloat @air.convert.f.bf16.s.i32(i32 %w)
  %t95 = bitcast bfloat %t94 to i16
  %t96 = zext i16 %t95 to i32
  %t97 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 22
  store i32 %t96, ptr addrspace(1) %t97, align 4

  %t98 = call float @llvm.maxnum.f32(float %f, float 0.25)
  %t99 = bitcast float %t98 to i32
  %t100 = getelementptr inbounds i32, ptr addrspace(1) %row, i64 23
  store i32 %t99, ptr addrspace(1) %t100, align 4
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}
!air.function_constants = !{!8}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @forms, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"in"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!7 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"g"}
!8 = !{ptr addrspace(2) @word.MTL_FC_INIT_0_j, !"uint", !"word", i32 0, i1 false}
