; two_rounds: an array filled by a loop of two rounds that ends by a truth, not by a count (phi true, false), as Apple's
; compiler writes such a loop in MPS's convolution; and a buffer that is only read beside one that is read and written.
;
;     kernel void two_rounds(device const uint* in [[buffer(0)]], device uint* out [[buffer(1)]], uint gid [[thread_position_in_grid]])
;     {
;       uint a[128], sum = 0;
;       for (uint row = 0; row < 4; row++) {
;         bool first = true;
;         for (uint at = 0;; at = 2) {
;           a[32 * row + at] = in[gid + 8 * row + at];
;           a[32 * row + at + 1] = in[gid + 8 * row + at + 1];
;           if (!first) break;
;           first = false;
;         }
;       }
;       for (uint row = 0; row < 4; row++)
;         for (uint k = 0; k < 4; k++) sum = 3 * sum + a[32 * row + k];
;       out[gid] += sum;
;     }
;
; Hand-written, ours, MIT: only the SHAPE of the metadata is Apple's convention.
;
; Every index is known once the loops are unrolled, so the array is sixteen values in registers. With the loop of two
; rounds left as it was, it was 512 bytes in every thread's private memory.
source_filename = "two_rounds"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define void @two_rounds(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %gid) local_unnamed_addr {
entry:
  %a = alloca [128 x i32], align 4
  br label %rows

rows:
  %row = phi i32 [ 0, %entry ], [ %rownext, %rowend ]
  %line = shl i32 %row, 5
  %inrow = shl i32 %row, 3
  %inline = add i32 %gid, %inrow
  br label %fill

fill:
  %first = phi i1 [ true, %rows ], [ false, %again ]
  %at = phi i32 [ 0, %rows ], [ 2, %again ]
  %from = add i32 %inline, %at
  %from1 = add i32 %from, 1
  %ip = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %from
  %ip1 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %from1
  %v = load i32, ptr addrspace(1) %ip, align 4
  %v1 = load i32, ptr addrspace(1) %ip1, align 4
  %to = or i32 %line, %at
  %to1 = or i32 %to, 1
  %ap = getelementptr inbounds [128 x i32], ptr %a, i32 0, i32 %to
  %ap1 = getelementptr inbounds [128 x i32], ptr %a, i32 0, i32 %to1
  store i32 %v, ptr %ap, align 4
  store i32 %v1, ptr %ap1, align 4
  br i1 %first, label %again, label %rowend

again:
  br label %fill

rowend:
  %rownext = add i32 %row, 1
  %rowlast = icmp eq i32 %rownext, 4
  br i1 %rowlast, label %sumrows, label %rows

sumrows:
  %srow = phi i32 [ 0, %rowend ], [ %srownext, %srowend ]
  %sum0 = phi i32 [ 0, %rowend ], [ %sum2, %srowend ]
  %sline = shl i32 %srow, 5
  br label %sum

sum:
  %k = phi i32 [ 0, %sumrows ], [ %knext, %sum ]
  %sum1 = phi i32 [ %sum0, %sumrows ], [ %sum2, %sum ]
  %sat = or i32 %sline, %k
  %sp = getelementptr inbounds [128 x i32], ptr %a, i32 0, i32 %sat
  %w = load i32, ptr %sp, align 4
  %m = mul i32 %sum1, 3
  %sum2 = add i32 %m, %w
  %knext = add i32 %k, 1
  %klast = icmp eq i32 %knext, 4
  br i1 %klast, label %srowend, label %sum

srowend:
  %srownext = add i32 %srow, 1
  %srowlast = icmp eq i32 %srownext, 4
  br i1 %srowlast, label %done, label %sumrows

done:
  %o = getelementptr inbounds i32, ptr addrspace(1) %out, i32 %gid
  %old = load i32, ptr addrspace(1) %o, align 4
  %new = add i32 %old, %sum2
  store i32 %new, ptr addrspace(1) %o, align 4
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @two_rounds, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"in"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!7 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
