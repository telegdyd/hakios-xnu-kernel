; refs_prefix: the visible function refs.ll's pipeline links as `prefix`: x * p.scale + the first of the referenced buffers at
; the thread's own place, both out of the struct it is given. Hand-written, ours, MIT.
source_filename = "refs_prefix"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

%ref = type { ptr addrspace(8), i64 }
%io = type { %ref, i32 }
%params = type { i32, float }

define float @prefix(ptr %io, ptr addrspace(2) %p, float %x) local_unnamed_addr {
  %rp = getelementptr inbounds %io, ptr %io, i64 0, i32 0, i32 0
  %r = load ptr addrspace(8), ptr %rp, align 8
  %gp = getelementptr inbounds %io, ptr %io, i64 0, i32 1
  %g = load i32, ptr %gp, align 8
  %g64 = zext i32 %g to i64
  %a = load ptr addrspace(1), ptr addrspace(8) %r, align 8
  %ap = getelementptr inbounds float, ptr addrspace(1) %a, i64 %g64
  %av = load float, ptr addrspace(1) %ap, align 4
  %sp = getelementptr inbounds %params, ptr addrspace(2) %p, i64 0, i32 1
  %s = load float, ptr addrspace(2) %sp, align 4
  %m = fmul float %x, %s
  %v = fadd float %m, %av
  ret float %v
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.visible = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @prefix, !3, !5}
!3 = !{!4}
!4 = !{!"air.visible_output", !"air.arg_type_name", !"float"}
!5 = !{!6, !7, !8}
!6 = !{i32 0, !"air.visible_input", !"air.arg_type_name", !"Io", !"air.arg_name", !"io"}
!7 = !{i32 1, !"air.visible_input", !"air.arg_type_name", !"Params", !"air.arg_name", !"p"}
!8 = !{i32 2, !"air.visible_input", !"air.arg_type_name", !"float", !"air.arg_name", !"x"}
