; refs: an array of buffers taken as one value (Metal's array_ref<void>), and what a kernel does with it once it has it.
; Hand-written, ours, MIT: only the shape of the metadata is Apple's convention.
;
; MPS's MPSNDArray kernels keep the reference in a struct on the stack and hand that struct to functions of their own and to
; ones the pipeline links. The front end translates such a kernel a second way, pointers as they come (air_to_nir.c,
; in_place). Thread g writes six numbers at out[6 g], OUT being the third buffer of the array, A and B the first two:
;
;   0  (g odd ? B : A)[g + p.off]             the reference out of a struct that was copied, in a function of this module
;   1  that * p.scale + A[g]                  in a function the pipeline links (refs_prefix.ll), given the same struct
;   2  (g & 2 ? B : A)[g + p.off]             a pointer out of a local array, at an index known only at run time
;   3  A[g] + B[g] + A[g + 1] + B[g + 2]      a pointer round a loop whose back edge changes the buffer
;   4  g odd ? A[g + 5] : B[g + 7]            a phi of a struct that holds a pointer
;   5  g & 4 ? -g : 2 g + 1                   a call of one of two functions
;
; It also declares a buffer it may write and never touches, as those kernels do (`debug`): nothing need be bound there.
;
; validation/values_check.py runs it (softpipe) and compares each.
source_filename = "refs"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

%ref = type { ptr addrspace(8), i64 }
%io = type { %ref, i32 }
%params = type { i32, float }

declare void @llvm.memcpy.p0.p0.i64(ptr, ptr, i64, i1)
declare float @prefix.MTL_VISIBLE_FN_REF(ptr, ptr addrspace(2), float) section "air.externally_defined"

define internal float @take(ptr %io, ptr addrspace(2) %p) {
  %rp = getelementptr inbounds %io, ptr %io, i64 0, i32 0, i32 0
  %r = load ptr addrspace(8), ptr %rp, align 8
  %gp = getelementptr inbounds %io, ptr %io, i64 0, i32 1
  %g = load i32, ptr %gp, align 8
  %odd = and i32 %g, 1
  %e = zext i32 %odd to i64
  %bp = getelementptr inbounds ptr addrspace(1), ptr addrspace(8) %r, i64 %e
  %b = load ptr addrspace(1), ptr addrspace(8) %bp, align 8
  %op = getelementptr inbounds %params, ptr addrspace(2) %p, i64 0, i32 0
  %off = load i32, ptr addrspace(2) %op, align 4
  %at = add i32 %g, %off
  %at64 = zext i32 %at to i64
  %xp = getelementptr inbounds float, ptr addrspace(1) %b, i64 %at64
  %x = load float, ptr addrspace(1) %xp, align 4
  ret float %x
}

define internal float @less(i32 %g) {
  %n = sub i32 0, %g
  %f = sitofp i32 %n to float
  ret float %f
}

define internal float @more(i32 %g) {
  %t = shl i32 %g, 1
  %n = or i32 %t, 1
  %f = uitofp i32 %n to float
  ret float %f
}

define void @refs(ptr %refs, ptr addrspace(2) %p, i32 %g, ptr addrspace(1) %debug) local_unnamed_addr {
entry:
  %io = alloca %io, align 8
  %copy = alloca %io, align 8
  %bufs = alloca [2 x ptr addrspace(1)], align 8
  %r = addrspacecast ptr %refs to ptr addrspace(8)
  %rp = getelementptr inbounds %io, ptr %io, i64 0, i32 0, i32 0
  store ptr addrspace(8) %r, ptr %rp, align 8
  %np = getelementptr inbounds %io, ptr %io, i64 0, i32 0, i32 1
  store i64 3, ptr %np, align 8
  %gp = getelementptr inbounds %io, ptr %io, i64 0, i32 1
  store i32 %g, ptr %gp, align 8
  call void @llvm.memcpy.p0.p0.i64(ptr align 8 %copy, ptr align 8 %io, i64 24, i1 false)
  %g64 = zext i32 %g to i64
  %a = load ptr addrspace(1), ptr addrspace(8) %r, align 8
  %b.p = getelementptr inbounds ptr addrspace(1), ptr addrspace(8) %r, i64 1
  %b = load ptr addrspace(1), ptr addrspace(8) %b.p, align 8
  %out.p = getelementptr inbounds ptr addrspace(1), ptr addrspace(8) %r, i64 2
  %out = load ptr addrspace(1), ptr addrspace(8) %out.p, align 8
  %row = mul i32 %g, 6
  %row64 = zext i32 %row to i64
  %o0 = getelementptr inbounds float, ptr addrspace(1) %out, i64 %row64
  %o1 = getelementptr inbounds float, ptr addrspace(1) %o0, i64 1
  %o2 = getelementptr inbounds float, ptr addrspace(1) %o0, i64 2
  %o3 = getelementptr inbounds float, ptr addrspace(1) %o0, i64 3
  %o4 = getelementptr inbounds float, ptr addrspace(1) %o0, i64 4
  %o5 = getelementptr inbounds float, ptr addrspace(1) %o0, i64 5

  %v0 = call float @take(ptr %copy, ptr addrspace(2) %p)
  store float %v0, ptr addrspace(1) %o0, align 4

  %v1 = call float @prefix.MTL_VISIBLE_FN_REF(ptr %copy, ptr addrspace(2) %p, float %v0)
  store float %v1, ptr addrspace(1) %o1, align 4

  store ptr addrspace(1) %a, ptr %bufs, align 8
  %bufs1 = getelementptr inbounds [2 x ptr addrspace(1)], ptr %bufs, i64 0, i64 1
  store ptr addrspace(1) %b, ptr %bufs1, align 8
  %two = lshr i32 %g, 1
  %which = and i32 %two, 1
  %which64 = zext i32 %which to i64
  %cp = getelementptr inbounds [2 x ptr addrspace(1)], ptr %bufs, i64 0, i64 %which64
  %chosen = load ptr addrspace(1), ptr %cp, align 8
  %offp = getelementptr inbounds %params, ptr addrspace(2) %p, i64 0, i32 0
  %off = load i32, ptr addrspace(2) %offp, align 4
  %at = add i32 %g, %off
  %at64 = zext i32 %at to i64
  %v2p = getelementptr inbounds float, ptr addrspace(1) %chosen, i64 %at64
  %v2 = load float, ptr addrspace(1) %v2p, align 4
  store float %v2, ptr addrspace(1) %o2, align 4

  %first = getelementptr inbounds float, ptr addrspace(1) %a, i64 %g64
  br label %loop

loop:
  %q = phi ptr addrspace(1) [ %first, %entry ], [ %next, %loop ]
  %i = phi i32 [ 0, %entry ], [ %i1, %loop ]
  %s = phi float [ 0.0, %entry ], [ %s1, %loop ]
  %w = load float, ptr addrspace(1) %q, align 4
  %s1 = fadd float %s, %w
  %from.a = and i32 %i, 1
  %to.a = icmp ne i32 %from.a, 0
  %base = select i1 %to.a, ptr addrspace(1) %a, ptr addrspace(1) %b
  %gi = add i32 %g, %i
  %gi64 = zext i32 %gi to i64
  %next = getelementptr inbounds float, ptr addrspace(1) %base, i64 %gi64
  %i1 = add i32 %i, 1
  %again = icmp ult i32 %i1, 4
  br i1 %again, label %loop, label %after

after:
  store float %s1, ptr addrspace(1) %o3, align 4
  %odd = and i32 %g, 1
  %is.odd = icmp ne i32 %odd, 0
  br i1 %is.odd, label %left, label %right

left:
  %l0 = insertvalue { ptr addrspace(1), i32 } undef, ptr addrspace(1) %a, 0
  %l1 = insertvalue { ptr addrspace(1), i32 } %l0, i32 5, 1
  br label %join

right:
  %r0 = insertvalue { ptr addrspace(1), i32 } undef, ptr addrspace(1) %b, 0
  %r1 = insertvalue { ptr addrspace(1), i32 } %r0, i32 7, 1
  br label %join

join:
  %pair = phi { ptr addrspace(1), i32 } [ %l1, %left ], [ %r1, %right ]
  %pp = extractvalue { ptr addrspace(1), i32 } %pair, 0
  %pn = extractvalue { ptr addrspace(1), i32 } %pair, 1
  %pg = add i32 %pn, %g
  %pg64 = zext i32 %pg to i64
  %v4p = getelementptr inbounds float, ptr addrspace(1) %pp, i64 %pg64
  %v4 = load float, ptr addrspace(1) %v4p, align 4
  store float %v4, ptr addrspace(1) %o4, align 4

  %four = and i32 %g, 4
  %is.four = icmp ne i32 %four, 0
  %fn = select i1 %is.four, ptr @less, ptr @more
  %v5 = call float %fn(i32 %g)
  store float %v5, ptr addrspace(1) %o5, align 4
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}
!air.visible_function_references = !{!8}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @refs, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7, !9}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 3, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_name", !"array_ref<void>", !"air.arg_name", !"refs"}
!6 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 8, !"air.location_index", i32 3, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 8, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"Params", !"air.arg_name", !"p"}
!7 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"g"}
!9 = !{i32 3, !"air.buffer", !"air.location_index", i32 5, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"debug"}
!8 = !{!"air.visible_function_reference", ptr @prefix.MTL_VISIBLE_FN_REF, !"prefix"}
