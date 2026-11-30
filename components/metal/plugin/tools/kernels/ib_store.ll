; ib_store, the AIR side: an explicit imageblock filled by each thread and stored to a texture by one, as QuartzCore's
; compute blurs do (downsample_4_compute, blur_copy_compute, compute_clear), as the LLVM IR a Metal compiler emits for
;
;     struct D { half4 data [[raster_order_group(0)]]; };
;     kernel void ib_store(imageblock<D, imageblock_layout_explicit> block, texture2d<half, access::write> out [[texture(0)]],
;                          ushort2 tid [[thread_position_in_threadgroup]], ushort2 tg [[threadgroup_position_in_grid]])
;     {
;       threadgroup_imageblock D* d = block.data(tid);
;       d->data = half4(tid.x, tid.y, 1, 1);
;       threadgroup_barrier(mem_flags::mem_threadgroup_imageblock);
;       if (tid.x == 0 && tid.y == 0)
;         out.write(block.slice(block.data(ushort2(0))->data), tg * ushort2(4, 4));
;     }
;
; Hand-written, ours, MIT: only the SHAPE of the metadata and of the intrinsic signatures is Apple's convention
; (24B119's QuartzCore default.metallib). The block goes past the static arrays in threadgroup memory, rows the
; threadgroup's width; the slice store is a loop in the one thread that calls it.
source_filename = "ib_store"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

%"struct.metal::_imageblock_base" = type { ptr addrspace(4) }

declare ptr addrspace(4) @air.imageblock_data(<2 x i16>, i32, i16)
declare void @air.write_imageblock_slice_to_texture_2d.i16.v4f16(ptr addrspace(1) nocapture, ptr addrspace(4) nocapture, i1, <2 x i16>, <2 x i16>, <2 x i16>, i16, i1, i32)
declare void @air.wg.barrier(i32, i32, i32)

define void @ib_store(%"struct.metal::_imageblock_base" %block, ptr addrspace(1) %out, <2 x i16> %tid, <2 x i16> %tg) local_unnamed_addr {
entry:
  %x = extractelement <2 x i16> %tid, i64 0
  %y = extractelement <2 x i16> %tid, i64 1
  %xh = uitofp i16 %x to half
  %yh = uitofp i16 %y to half
  %v0 = insertelement <4 x half> <half 0xH0000, half 0xH0000, half 0xH3C00, half 0xH3C00>, half %xh, i64 0
  %v1 = insertelement <4 x half> %v0, half %yh, i64 1
  %d = tail call ptr addrspace(4) @air.imageblock_data(<2 x i16> %tid, i32 0, i16 0)
  store <4 x half> %v1, ptr addrspace(4) %d, align 8
  tail call void @air.wg.barrier(i32 8, i32 5, i32 1)
  %or = or i16 %x, %y
  %first = icmp eq i16 %or, 0
  br i1 %first, label %store, label %done

store:
  %at = mul <2 x i16> %tg, <i16 4, i16 4>
  %b = tail call ptr addrspace(4) @air.imageblock_data(<2 x i16> zeroinitializer, i32 0, i16 0)
  tail call void @air.write_imageblock_slice_to_texture_2d.i16.v4f16(ptr addrspace(1) nocapture %out, ptr addrspace(4) nocapture %b, i1 true, <2 x i16> zeroinitializer, <2 x i16> <i16 4, i16 4>, <2 x i16> %at, i16 0, i1 false, i32 2)
  br label %done

done:
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 9, i32 0}
!1 = !{!"Metal", i32 4, i32 1, i32 0}
!2 = !{ptr @ib_store, !3, !4}
!3 = !{}
!4 = !{!5, !7, !8, !9}
!5 = !{i32 0, !"air.imageblock", !"explicit", !"air.imageblock_data_size", i32 8, !"air.struct_type_info", !6, !"air.arg_type_align_size", i32 8, !"air.arg_type_name", !"imageblock<D, layout_explicit>", !"air.arg_name", !"block"}
!6 = !{i32 0, i32 8, i32 0, !"half4", !"data"}
!7 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<half, write>", !"air.arg_name", !"out"}
!8 = !{i32 2, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"ushort2", !"air.arg_name", !"tid"}
!9 = !{i32 3, !"air.threadgroup_position_in_grid", !"air.arg_type_name", !"ushort2", !"air.arg_name", !"tg"}
