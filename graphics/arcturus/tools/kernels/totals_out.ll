; totals_out: running totals in an array, written out by a loop of six rounds with a large body, as MPS's convolution does.
;
;     kernel void totals_out(device const uint* in [[buffer(0)]], device uint* out [[buffer(1)]], uint gid [[thread_position_in_grid]])
;     {
;       uint t[96];
;       for (uint i = 0; i < 96; i++) t[i] = in[gid + i] * (i + 1);        // (here written as 96 stores)
;       for (uint row = 0; row < 6; row++) {
;         if (row + gid >= 12) continue;                                   // (so that the rounds differ)
;         uint v = row;
;         for (uint k = 0; k < 16; k++) v = (v ^ t[16 * row + k]) * 33 + (v >> 5) + k;   // (here written out, twice over)
;         out[6 * gid + row] = v;
;       }
;     }
;
; Hand-written (by a script), ours, MIT: only the SHAPE of the metadata is Apple's convention.
;
; ir3 knows the six rounds and left the loop for its size, so the 384 bytes went to every thread's private memory.
source_filename = "totals_out"
target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64-apple-ios16.5.0"

define void @totals_out(ptr addrspace(1) %in, ptr addrspace(1) %out, i32 %gid) local_unnamed_addr {
entry:
  %t = alloca [96 x i32], align 4
  %f0 = add i32 %gid, 0
  %ip0 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f0
  %v0 = load i32, ptr addrspace(1) %ip0, align 4
  %m0 = mul i32 %v0, 1
  %tp0 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 0
  store i32 %m0, ptr %tp0, align 4
  %f1 = add i32 %gid, 1
  %ip1 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f1
  %v1 = load i32, ptr addrspace(1) %ip1, align 4
  %m1 = mul i32 %v1, 2
  %tp1 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 1
  store i32 %m1, ptr %tp1, align 4
  %f2 = add i32 %gid, 2
  %ip2 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f2
  %v2 = load i32, ptr addrspace(1) %ip2, align 4
  %m2 = mul i32 %v2, 3
  %tp2 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 2
  store i32 %m2, ptr %tp2, align 4
  %f3 = add i32 %gid, 3
  %ip3 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f3
  %v3 = load i32, ptr addrspace(1) %ip3, align 4
  %m3 = mul i32 %v3, 4
  %tp3 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 3
  store i32 %m3, ptr %tp3, align 4
  %f4 = add i32 %gid, 4
  %ip4 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f4
  %v4 = load i32, ptr addrspace(1) %ip4, align 4
  %m4 = mul i32 %v4, 5
  %tp4 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 4
  store i32 %m4, ptr %tp4, align 4
  %f5 = add i32 %gid, 5
  %ip5 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f5
  %v5 = load i32, ptr addrspace(1) %ip5, align 4
  %m5 = mul i32 %v5, 6
  %tp5 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 5
  store i32 %m5, ptr %tp5, align 4
  %f6 = add i32 %gid, 6
  %ip6 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f6
  %v6 = load i32, ptr addrspace(1) %ip6, align 4
  %m6 = mul i32 %v6, 7
  %tp6 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 6
  store i32 %m6, ptr %tp6, align 4
  %f7 = add i32 %gid, 7
  %ip7 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f7
  %v7 = load i32, ptr addrspace(1) %ip7, align 4
  %m7 = mul i32 %v7, 8
  %tp7 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 7
  store i32 %m7, ptr %tp7, align 4
  %f8 = add i32 %gid, 8
  %ip8 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f8
  %v8 = load i32, ptr addrspace(1) %ip8, align 4
  %m8 = mul i32 %v8, 9
  %tp8 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 8
  store i32 %m8, ptr %tp8, align 4
  %f9 = add i32 %gid, 9
  %ip9 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f9
  %v9 = load i32, ptr addrspace(1) %ip9, align 4
  %m9 = mul i32 %v9, 10
  %tp9 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 9
  store i32 %m9, ptr %tp9, align 4
  %f10 = add i32 %gid, 10
  %ip10 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f10
  %v10 = load i32, ptr addrspace(1) %ip10, align 4
  %m10 = mul i32 %v10, 11
  %tp10 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 10
  store i32 %m10, ptr %tp10, align 4
  %f11 = add i32 %gid, 11
  %ip11 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f11
  %v11 = load i32, ptr addrspace(1) %ip11, align 4
  %m11 = mul i32 %v11, 12
  %tp11 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 11
  store i32 %m11, ptr %tp11, align 4
  %f12 = add i32 %gid, 12
  %ip12 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f12
  %v12 = load i32, ptr addrspace(1) %ip12, align 4
  %m12 = mul i32 %v12, 13
  %tp12 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 12
  store i32 %m12, ptr %tp12, align 4
  %f13 = add i32 %gid, 13
  %ip13 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f13
  %v13 = load i32, ptr addrspace(1) %ip13, align 4
  %m13 = mul i32 %v13, 14
  %tp13 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 13
  store i32 %m13, ptr %tp13, align 4
  %f14 = add i32 %gid, 14
  %ip14 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f14
  %v14 = load i32, ptr addrspace(1) %ip14, align 4
  %m14 = mul i32 %v14, 15
  %tp14 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 14
  store i32 %m14, ptr %tp14, align 4
  %f15 = add i32 %gid, 15
  %ip15 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f15
  %v15 = load i32, ptr addrspace(1) %ip15, align 4
  %m15 = mul i32 %v15, 16
  %tp15 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 15
  store i32 %m15, ptr %tp15, align 4
  %f16 = add i32 %gid, 16
  %ip16 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f16
  %v16 = load i32, ptr addrspace(1) %ip16, align 4
  %m16 = mul i32 %v16, 17
  %tp16 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 16
  store i32 %m16, ptr %tp16, align 4
  %f17 = add i32 %gid, 17
  %ip17 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f17
  %v17 = load i32, ptr addrspace(1) %ip17, align 4
  %m17 = mul i32 %v17, 18
  %tp17 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 17
  store i32 %m17, ptr %tp17, align 4
  %f18 = add i32 %gid, 18
  %ip18 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f18
  %v18 = load i32, ptr addrspace(1) %ip18, align 4
  %m18 = mul i32 %v18, 19
  %tp18 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 18
  store i32 %m18, ptr %tp18, align 4
  %f19 = add i32 %gid, 19
  %ip19 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f19
  %v19 = load i32, ptr addrspace(1) %ip19, align 4
  %m19 = mul i32 %v19, 20
  %tp19 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 19
  store i32 %m19, ptr %tp19, align 4
  %f20 = add i32 %gid, 20
  %ip20 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f20
  %v20 = load i32, ptr addrspace(1) %ip20, align 4
  %m20 = mul i32 %v20, 21
  %tp20 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 20
  store i32 %m20, ptr %tp20, align 4
  %f21 = add i32 %gid, 21
  %ip21 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f21
  %v21 = load i32, ptr addrspace(1) %ip21, align 4
  %m21 = mul i32 %v21, 22
  %tp21 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 21
  store i32 %m21, ptr %tp21, align 4
  %f22 = add i32 %gid, 22
  %ip22 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f22
  %v22 = load i32, ptr addrspace(1) %ip22, align 4
  %m22 = mul i32 %v22, 23
  %tp22 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 22
  store i32 %m22, ptr %tp22, align 4
  %f23 = add i32 %gid, 23
  %ip23 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f23
  %v23 = load i32, ptr addrspace(1) %ip23, align 4
  %m23 = mul i32 %v23, 24
  %tp23 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 23
  store i32 %m23, ptr %tp23, align 4
  %f24 = add i32 %gid, 24
  %ip24 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f24
  %v24 = load i32, ptr addrspace(1) %ip24, align 4
  %m24 = mul i32 %v24, 25
  %tp24 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 24
  store i32 %m24, ptr %tp24, align 4
  %f25 = add i32 %gid, 25
  %ip25 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f25
  %v25 = load i32, ptr addrspace(1) %ip25, align 4
  %m25 = mul i32 %v25, 26
  %tp25 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 25
  store i32 %m25, ptr %tp25, align 4
  %f26 = add i32 %gid, 26
  %ip26 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f26
  %v26 = load i32, ptr addrspace(1) %ip26, align 4
  %m26 = mul i32 %v26, 27
  %tp26 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 26
  store i32 %m26, ptr %tp26, align 4
  %f27 = add i32 %gid, 27
  %ip27 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f27
  %v27 = load i32, ptr addrspace(1) %ip27, align 4
  %m27 = mul i32 %v27, 28
  %tp27 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 27
  store i32 %m27, ptr %tp27, align 4
  %f28 = add i32 %gid, 28
  %ip28 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f28
  %v28 = load i32, ptr addrspace(1) %ip28, align 4
  %m28 = mul i32 %v28, 29
  %tp28 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 28
  store i32 %m28, ptr %tp28, align 4
  %f29 = add i32 %gid, 29
  %ip29 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f29
  %v29 = load i32, ptr addrspace(1) %ip29, align 4
  %m29 = mul i32 %v29, 30
  %tp29 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 29
  store i32 %m29, ptr %tp29, align 4
  %f30 = add i32 %gid, 30
  %ip30 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f30
  %v30 = load i32, ptr addrspace(1) %ip30, align 4
  %m30 = mul i32 %v30, 31
  %tp30 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 30
  store i32 %m30, ptr %tp30, align 4
  %f31 = add i32 %gid, 31
  %ip31 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f31
  %v31 = load i32, ptr addrspace(1) %ip31, align 4
  %m31 = mul i32 %v31, 32
  %tp31 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 31
  store i32 %m31, ptr %tp31, align 4
  %f32 = add i32 %gid, 32
  %ip32 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f32
  %v32 = load i32, ptr addrspace(1) %ip32, align 4
  %m32 = mul i32 %v32, 33
  %tp32 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 32
  store i32 %m32, ptr %tp32, align 4
  %f33 = add i32 %gid, 33
  %ip33 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f33
  %v33 = load i32, ptr addrspace(1) %ip33, align 4
  %m33 = mul i32 %v33, 34
  %tp33 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 33
  store i32 %m33, ptr %tp33, align 4
  %f34 = add i32 %gid, 34
  %ip34 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f34
  %v34 = load i32, ptr addrspace(1) %ip34, align 4
  %m34 = mul i32 %v34, 35
  %tp34 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 34
  store i32 %m34, ptr %tp34, align 4
  %f35 = add i32 %gid, 35
  %ip35 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f35
  %v35 = load i32, ptr addrspace(1) %ip35, align 4
  %m35 = mul i32 %v35, 36
  %tp35 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 35
  store i32 %m35, ptr %tp35, align 4
  %f36 = add i32 %gid, 36
  %ip36 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f36
  %v36 = load i32, ptr addrspace(1) %ip36, align 4
  %m36 = mul i32 %v36, 37
  %tp36 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 36
  store i32 %m36, ptr %tp36, align 4
  %f37 = add i32 %gid, 37
  %ip37 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f37
  %v37 = load i32, ptr addrspace(1) %ip37, align 4
  %m37 = mul i32 %v37, 38
  %tp37 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 37
  store i32 %m37, ptr %tp37, align 4
  %f38 = add i32 %gid, 38
  %ip38 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f38
  %v38 = load i32, ptr addrspace(1) %ip38, align 4
  %m38 = mul i32 %v38, 39
  %tp38 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 38
  store i32 %m38, ptr %tp38, align 4
  %f39 = add i32 %gid, 39
  %ip39 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f39
  %v39 = load i32, ptr addrspace(1) %ip39, align 4
  %m39 = mul i32 %v39, 40
  %tp39 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 39
  store i32 %m39, ptr %tp39, align 4
  %f40 = add i32 %gid, 40
  %ip40 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f40
  %v40 = load i32, ptr addrspace(1) %ip40, align 4
  %m40 = mul i32 %v40, 41
  %tp40 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 40
  store i32 %m40, ptr %tp40, align 4
  %f41 = add i32 %gid, 41
  %ip41 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f41
  %v41 = load i32, ptr addrspace(1) %ip41, align 4
  %m41 = mul i32 %v41, 42
  %tp41 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 41
  store i32 %m41, ptr %tp41, align 4
  %f42 = add i32 %gid, 42
  %ip42 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f42
  %v42 = load i32, ptr addrspace(1) %ip42, align 4
  %m42 = mul i32 %v42, 43
  %tp42 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 42
  store i32 %m42, ptr %tp42, align 4
  %f43 = add i32 %gid, 43
  %ip43 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f43
  %v43 = load i32, ptr addrspace(1) %ip43, align 4
  %m43 = mul i32 %v43, 44
  %tp43 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 43
  store i32 %m43, ptr %tp43, align 4
  %f44 = add i32 %gid, 44
  %ip44 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f44
  %v44 = load i32, ptr addrspace(1) %ip44, align 4
  %m44 = mul i32 %v44, 45
  %tp44 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 44
  store i32 %m44, ptr %tp44, align 4
  %f45 = add i32 %gid, 45
  %ip45 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f45
  %v45 = load i32, ptr addrspace(1) %ip45, align 4
  %m45 = mul i32 %v45, 46
  %tp45 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 45
  store i32 %m45, ptr %tp45, align 4
  %f46 = add i32 %gid, 46
  %ip46 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f46
  %v46 = load i32, ptr addrspace(1) %ip46, align 4
  %m46 = mul i32 %v46, 47
  %tp46 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 46
  store i32 %m46, ptr %tp46, align 4
  %f47 = add i32 %gid, 47
  %ip47 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f47
  %v47 = load i32, ptr addrspace(1) %ip47, align 4
  %m47 = mul i32 %v47, 48
  %tp47 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 47
  store i32 %m47, ptr %tp47, align 4
  %f48 = add i32 %gid, 48
  %ip48 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f48
  %v48 = load i32, ptr addrspace(1) %ip48, align 4
  %m48 = mul i32 %v48, 49
  %tp48 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 48
  store i32 %m48, ptr %tp48, align 4
  %f49 = add i32 %gid, 49
  %ip49 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f49
  %v49 = load i32, ptr addrspace(1) %ip49, align 4
  %m49 = mul i32 %v49, 50
  %tp49 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 49
  store i32 %m49, ptr %tp49, align 4
  %f50 = add i32 %gid, 50
  %ip50 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f50
  %v50 = load i32, ptr addrspace(1) %ip50, align 4
  %m50 = mul i32 %v50, 51
  %tp50 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 50
  store i32 %m50, ptr %tp50, align 4
  %f51 = add i32 %gid, 51
  %ip51 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f51
  %v51 = load i32, ptr addrspace(1) %ip51, align 4
  %m51 = mul i32 %v51, 52
  %tp51 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 51
  store i32 %m51, ptr %tp51, align 4
  %f52 = add i32 %gid, 52
  %ip52 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f52
  %v52 = load i32, ptr addrspace(1) %ip52, align 4
  %m52 = mul i32 %v52, 53
  %tp52 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 52
  store i32 %m52, ptr %tp52, align 4
  %f53 = add i32 %gid, 53
  %ip53 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f53
  %v53 = load i32, ptr addrspace(1) %ip53, align 4
  %m53 = mul i32 %v53, 54
  %tp53 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 53
  store i32 %m53, ptr %tp53, align 4
  %f54 = add i32 %gid, 54
  %ip54 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f54
  %v54 = load i32, ptr addrspace(1) %ip54, align 4
  %m54 = mul i32 %v54, 55
  %tp54 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 54
  store i32 %m54, ptr %tp54, align 4
  %f55 = add i32 %gid, 55
  %ip55 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f55
  %v55 = load i32, ptr addrspace(1) %ip55, align 4
  %m55 = mul i32 %v55, 56
  %tp55 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 55
  store i32 %m55, ptr %tp55, align 4
  %f56 = add i32 %gid, 56
  %ip56 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f56
  %v56 = load i32, ptr addrspace(1) %ip56, align 4
  %m56 = mul i32 %v56, 57
  %tp56 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 56
  store i32 %m56, ptr %tp56, align 4
  %f57 = add i32 %gid, 57
  %ip57 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f57
  %v57 = load i32, ptr addrspace(1) %ip57, align 4
  %m57 = mul i32 %v57, 58
  %tp57 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 57
  store i32 %m57, ptr %tp57, align 4
  %f58 = add i32 %gid, 58
  %ip58 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f58
  %v58 = load i32, ptr addrspace(1) %ip58, align 4
  %m58 = mul i32 %v58, 59
  %tp58 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 58
  store i32 %m58, ptr %tp58, align 4
  %f59 = add i32 %gid, 59
  %ip59 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f59
  %v59 = load i32, ptr addrspace(1) %ip59, align 4
  %m59 = mul i32 %v59, 60
  %tp59 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 59
  store i32 %m59, ptr %tp59, align 4
  %f60 = add i32 %gid, 60
  %ip60 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f60
  %v60 = load i32, ptr addrspace(1) %ip60, align 4
  %m60 = mul i32 %v60, 61
  %tp60 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 60
  store i32 %m60, ptr %tp60, align 4
  %f61 = add i32 %gid, 61
  %ip61 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f61
  %v61 = load i32, ptr addrspace(1) %ip61, align 4
  %m61 = mul i32 %v61, 62
  %tp61 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 61
  store i32 %m61, ptr %tp61, align 4
  %f62 = add i32 %gid, 62
  %ip62 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f62
  %v62 = load i32, ptr addrspace(1) %ip62, align 4
  %m62 = mul i32 %v62, 63
  %tp62 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 62
  store i32 %m62, ptr %tp62, align 4
  %f63 = add i32 %gid, 63
  %ip63 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f63
  %v63 = load i32, ptr addrspace(1) %ip63, align 4
  %m63 = mul i32 %v63, 64
  %tp63 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 63
  store i32 %m63, ptr %tp63, align 4
  %f64 = add i32 %gid, 64
  %ip64 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f64
  %v64 = load i32, ptr addrspace(1) %ip64, align 4
  %m64 = mul i32 %v64, 65
  %tp64 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 64
  store i32 %m64, ptr %tp64, align 4
  %f65 = add i32 %gid, 65
  %ip65 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f65
  %v65 = load i32, ptr addrspace(1) %ip65, align 4
  %m65 = mul i32 %v65, 66
  %tp65 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 65
  store i32 %m65, ptr %tp65, align 4
  %f66 = add i32 %gid, 66
  %ip66 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f66
  %v66 = load i32, ptr addrspace(1) %ip66, align 4
  %m66 = mul i32 %v66, 67
  %tp66 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 66
  store i32 %m66, ptr %tp66, align 4
  %f67 = add i32 %gid, 67
  %ip67 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f67
  %v67 = load i32, ptr addrspace(1) %ip67, align 4
  %m67 = mul i32 %v67, 68
  %tp67 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 67
  store i32 %m67, ptr %tp67, align 4
  %f68 = add i32 %gid, 68
  %ip68 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f68
  %v68 = load i32, ptr addrspace(1) %ip68, align 4
  %m68 = mul i32 %v68, 69
  %tp68 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 68
  store i32 %m68, ptr %tp68, align 4
  %f69 = add i32 %gid, 69
  %ip69 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f69
  %v69 = load i32, ptr addrspace(1) %ip69, align 4
  %m69 = mul i32 %v69, 70
  %tp69 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 69
  store i32 %m69, ptr %tp69, align 4
  %f70 = add i32 %gid, 70
  %ip70 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f70
  %v70 = load i32, ptr addrspace(1) %ip70, align 4
  %m70 = mul i32 %v70, 71
  %tp70 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 70
  store i32 %m70, ptr %tp70, align 4
  %f71 = add i32 %gid, 71
  %ip71 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f71
  %v71 = load i32, ptr addrspace(1) %ip71, align 4
  %m71 = mul i32 %v71, 72
  %tp71 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 71
  store i32 %m71, ptr %tp71, align 4
  %f72 = add i32 %gid, 72
  %ip72 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f72
  %v72 = load i32, ptr addrspace(1) %ip72, align 4
  %m72 = mul i32 %v72, 73
  %tp72 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 72
  store i32 %m72, ptr %tp72, align 4
  %f73 = add i32 %gid, 73
  %ip73 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f73
  %v73 = load i32, ptr addrspace(1) %ip73, align 4
  %m73 = mul i32 %v73, 74
  %tp73 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 73
  store i32 %m73, ptr %tp73, align 4
  %f74 = add i32 %gid, 74
  %ip74 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f74
  %v74 = load i32, ptr addrspace(1) %ip74, align 4
  %m74 = mul i32 %v74, 75
  %tp74 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 74
  store i32 %m74, ptr %tp74, align 4
  %f75 = add i32 %gid, 75
  %ip75 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f75
  %v75 = load i32, ptr addrspace(1) %ip75, align 4
  %m75 = mul i32 %v75, 76
  %tp75 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 75
  store i32 %m75, ptr %tp75, align 4
  %f76 = add i32 %gid, 76
  %ip76 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f76
  %v76 = load i32, ptr addrspace(1) %ip76, align 4
  %m76 = mul i32 %v76, 77
  %tp76 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 76
  store i32 %m76, ptr %tp76, align 4
  %f77 = add i32 %gid, 77
  %ip77 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f77
  %v77 = load i32, ptr addrspace(1) %ip77, align 4
  %m77 = mul i32 %v77, 78
  %tp77 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 77
  store i32 %m77, ptr %tp77, align 4
  %f78 = add i32 %gid, 78
  %ip78 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f78
  %v78 = load i32, ptr addrspace(1) %ip78, align 4
  %m78 = mul i32 %v78, 79
  %tp78 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 78
  store i32 %m78, ptr %tp78, align 4
  %f79 = add i32 %gid, 79
  %ip79 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f79
  %v79 = load i32, ptr addrspace(1) %ip79, align 4
  %m79 = mul i32 %v79, 80
  %tp79 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 79
  store i32 %m79, ptr %tp79, align 4
  %f80 = add i32 %gid, 80
  %ip80 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f80
  %v80 = load i32, ptr addrspace(1) %ip80, align 4
  %m80 = mul i32 %v80, 81
  %tp80 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 80
  store i32 %m80, ptr %tp80, align 4
  %f81 = add i32 %gid, 81
  %ip81 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f81
  %v81 = load i32, ptr addrspace(1) %ip81, align 4
  %m81 = mul i32 %v81, 82
  %tp81 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 81
  store i32 %m81, ptr %tp81, align 4
  %f82 = add i32 %gid, 82
  %ip82 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f82
  %v82 = load i32, ptr addrspace(1) %ip82, align 4
  %m82 = mul i32 %v82, 83
  %tp82 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 82
  store i32 %m82, ptr %tp82, align 4
  %f83 = add i32 %gid, 83
  %ip83 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f83
  %v83 = load i32, ptr addrspace(1) %ip83, align 4
  %m83 = mul i32 %v83, 84
  %tp83 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 83
  store i32 %m83, ptr %tp83, align 4
  %f84 = add i32 %gid, 84
  %ip84 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f84
  %v84 = load i32, ptr addrspace(1) %ip84, align 4
  %m84 = mul i32 %v84, 85
  %tp84 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 84
  store i32 %m84, ptr %tp84, align 4
  %f85 = add i32 %gid, 85
  %ip85 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f85
  %v85 = load i32, ptr addrspace(1) %ip85, align 4
  %m85 = mul i32 %v85, 86
  %tp85 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 85
  store i32 %m85, ptr %tp85, align 4
  %f86 = add i32 %gid, 86
  %ip86 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f86
  %v86 = load i32, ptr addrspace(1) %ip86, align 4
  %m86 = mul i32 %v86, 87
  %tp86 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 86
  store i32 %m86, ptr %tp86, align 4
  %f87 = add i32 %gid, 87
  %ip87 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f87
  %v87 = load i32, ptr addrspace(1) %ip87, align 4
  %m87 = mul i32 %v87, 88
  %tp87 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 87
  store i32 %m87, ptr %tp87, align 4
  %f88 = add i32 %gid, 88
  %ip88 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f88
  %v88 = load i32, ptr addrspace(1) %ip88, align 4
  %m88 = mul i32 %v88, 89
  %tp88 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 88
  store i32 %m88, ptr %tp88, align 4
  %f89 = add i32 %gid, 89
  %ip89 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f89
  %v89 = load i32, ptr addrspace(1) %ip89, align 4
  %m89 = mul i32 %v89, 90
  %tp89 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 89
  store i32 %m89, ptr %tp89, align 4
  %f90 = add i32 %gid, 90
  %ip90 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f90
  %v90 = load i32, ptr addrspace(1) %ip90, align 4
  %m90 = mul i32 %v90, 91
  %tp90 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 90
  store i32 %m90, ptr %tp90, align 4
  %f91 = add i32 %gid, 91
  %ip91 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f91
  %v91 = load i32, ptr addrspace(1) %ip91, align 4
  %m91 = mul i32 %v91, 92
  %tp91 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 91
  store i32 %m91, ptr %tp91, align 4
  %f92 = add i32 %gid, 92
  %ip92 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f92
  %v92 = load i32, ptr addrspace(1) %ip92, align 4
  %m92 = mul i32 %v92, 93
  %tp92 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 92
  store i32 %m92, ptr %tp92, align 4
  %f93 = add i32 %gid, 93
  %ip93 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f93
  %v93 = load i32, ptr addrspace(1) %ip93, align 4
  %m93 = mul i32 %v93, 94
  %tp93 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 93
  store i32 %m93, ptr %tp93, align 4
  %f94 = add i32 %gid, 94
  %ip94 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f94
  %v94 = load i32, ptr addrspace(1) %ip94, align 4
  %m94 = mul i32 %v94, 95
  %tp94 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 94
  store i32 %m94, ptr %tp94, align 4
  %f95 = add i32 %gid, 95
  %ip95 = getelementptr inbounds i32, ptr addrspace(1) %in, i32 %f95
  %v95 = load i32, ptr addrspace(1) %ip95, align 4
  %m95 = mul i32 %v95, 96
  %tp95 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 95
  store i32 %m95, ptr %tp95, align 4
  br label %rows

rows:
  %row = phi i32 [ 0, %entry ], [ %next, %rowend ]
  %sum = add i32 %row, %gid
  %in6 = icmp ult i32 %sum, 12
  br i1 %in6, label %body, label %rowend

body:
  %line = shl i32 %row, 4
  %a0_0 = or i32 %line, 0
  %p0_0 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a0_0
  %l0_0 = load i32, ptr %p0_0, align 4
  %x0_0 = xor i32 %row, %l0_0
  %y0_0 = mul i32 %x0_0, 33
  %s0_0 = lshr i32 %row, 5
  %z0_0 = add i32 %y0_0, %s0_0
  %w0_0 = add i32 %z0_0, 0
  %a0_1 = or i32 %line, 1
  %p0_1 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a0_1
  %l0_1 = load i32, ptr %p0_1, align 4
  %x0_1 = xor i32 %w0_0, %l0_1
  %y0_1 = mul i32 %x0_1, 33
  %s0_1 = lshr i32 %w0_0, 5
  %z0_1 = add i32 %y0_1, %s0_1
  %w0_1 = add i32 %z0_1, 1
  %a0_2 = or i32 %line, 2
  %p0_2 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a0_2
  %l0_2 = load i32, ptr %p0_2, align 4
  %x0_2 = xor i32 %w0_1, %l0_2
  %y0_2 = mul i32 %x0_2, 33
  %s0_2 = lshr i32 %w0_1, 5
  %z0_2 = add i32 %y0_2, %s0_2
  %w0_2 = add i32 %z0_2, 2
  %a0_3 = or i32 %line, 3
  %p0_3 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a0_3
  %l0_3 = load i32, ptr %p0_3, align 4
  %x0_3 = xor i32 %w0_2, %l0_3
  %y0_3 = mul i32 %x0_3, 33
  %s0_3 = lshr i32 %w0_2, 5
  %z0_3 = add i32 %y0_3, %s0_3
  %w0_3 = add i32 %z0_3, 3
  %a0_4 = or i32 %line, 4
  %p0_4 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a0_4
  %l0_4 = load i32, ptr %p0_4, align 4
  %x0_4 = xor i32 %w0_3, %l0_4
  %y0_4 = mul i32 %x0_4, 33
  %s0_4 = lshr i32 %w0_3, 5
  %z0_4 = add i32 %y0_4, %s0_4
  %w0_4 = add i32 %z0_4, 4
  %a0_5 = or i32 %line, 5
  %p0_5 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a0_5
  %l0_5 = load i32, ptr %p0_5, align 4
  %x0_5 = xor i32 %w0_4, %l0_5
  %y0_5 = mul i32 %x0_5, 33
  %s0_5 = lshr i32 %w0_4, 5
  %z0_5 = add i32 %y0_5, %s0_5
  %w0_5 = add i32 %z0_5, 5
  %a0_6 = or i32 %line, 6
  %p0_6 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a0_6
  %l0_6 = load i32, ptr %p0_6, align 4
  %x0_6 = xor i32 %w0_5, %l0_6
  %y0_6 = mul i32 %x0_6, 33
  %s0_6 = lshr i32 %w0_5, 5
  %z0_6 = add i32 %y0_6, %s0_6
  %w0_6 = add i32 %z0_6, 6
  %a0_7 = or i32 %line, 7
  %p0_7 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a0_7
  %l0_7 = load i32, ptr %p0_7, align 4
  %x0_7 = xor i32 %w0_6, %l0_7
  %y0_7 = mul i32 %x0_7, 33
  %s0_7 = lshr i32 %w0_6, 5
  %z0_7 = add i32 %y0_7, %s0_7
  %w0_7 = add i32 %z0_7, 7
  %a0_8 = or i32 %line, 8
  %p0_8 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a0_8
  %l0_8 = load i32, ptr %p0_8, align 4
  %x0_8 = xor i32 %w0_7, %l0_8
  %y0_8 = mul i32 %x0_8, 33
  %s0_8 = lshr i32 %w0_7, 5
  %z0_8 = add i32 %y0_8, %s0_8
  %w0_8 = add i32 %z0_8, 8
  %a0_9 = or i32 %line, 9
  %p0_9 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a0_9
  %l0_9 = load i32, ptr %p0_9, align 4
  %x0_9 = xor i32 %w0_8, %l0_9
  %y0_9 = mul i32 %x0_9, 33
  %s0_9 = lshr i32 %w0_8, 5
  %z0_9 = add i32 %y0_9, %s0_9
  %w0_9 = add i32 %z0_9, 9
  %a0_10 = or i32 %line, 10
  %p0_10 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a0_10
  %l0_10 = load i32, ptr %p0_10, align 4
  %x0_10 = xor i32 %w0_9, %l0_10
  %y0_10 = mul i32 %x0_10, 33
  %s0_10 = lshr i32 %w0_9, 5
  %z0_10 = add i32 %y0_10, %s0_10
  %w0_10 = add i32 %z0_10, 10
  %a0_11 = or i32 %line, 11
  %p0_11 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a0_11
  %l0_11 = load i32, ptr %p0_11, align 4
  %x0_11 = xor i32 %w0_10, %l0_11
  %y0_11 = mul i32 %x0_11, 33
  %s0_11 = lshr i32 %w0_10, 5
  %z0_11 = add i32 %y0_11, %s0_11
  %w0_11 = add i32 %z0_11, 11
  %a0_12 = or i32 %line, 12
  %p0_12 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a0_12
  %l0_12 = load i32, ptr %p0_12, align 4
  %x0_12 = xor i32 %w0_11, %l0_12
  %y0_12 = mul i32 %x0_12, 33
  %s0_12 = lshr i32 %w0_11, 5
  %z0_12 = add i32 %y0_12, %s0_12
  %w0_12 = add i32 %z0_12, 12
  %a0_13 = or i32 %line, 13
  %p0_13 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a0_13
  %l0_13 = load i32, ptr %p0_13, align 4
  %x0_13 = xor i32 %w0_12, %l0_13
  %y0_13 = mul i32 %x0_13, 33
  %s0_13 = lshr i32 %w0_12, 5
  %z0_13 = add i32 %y0_13, %s0_13
  %w0_13 = add i32 %z0_13, 13
  %a0_14 = or i32 %line, 14
  %p0_14 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a0_14
  %l0_14 = load i32, ptr %p0_14, align 4
  %x0_14 = xor i32 %w0_13, %l0_14
  %y0_14 = mul i32 %x0_14, 33
  %s0_14 = lshr i32 %w0_13, 5
  %z0_14 = add i32 %y0_14, %s0_14
  %w0_14 = add i32 %z0_14, 14
  %a0_15 = or i32 %line, 15
  %p0_15 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a0_15
  %l0_15 = load i32, ptr %p0_15, align 4
  %x0_15 = xor i32 %w0_14, %l0_15
  %y0_15 = mul i32 %x0_15, 33
  %s0_15 = lshr i32 %w0_14, 5
  %z0_15 = add i32 %y0_15, %s0_15
  %w0_15 = add i32 %z0_15, 15
  %a1_0 = or i32 %line, 0
  %p1_0 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a1_0
  %l1_0 = load i32, ptr %p1_0, align 4
  %x1_0 = xor i32 %w0_15, %l1_0
  %y1_0 = mul i32 %x1_0, 33
  %s1_0 = lshr i32 %w0_15, 5
  %z1_0 = add i32 %y1_0, %s1_0
  %w1_0 = add i32 %z1_0, 0
  %a1_1 = or i32 %line, 1
  %p1_1 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a1_1
  %l1_1 = load i32, ptr %p1_1, align 4
  %x1_1 = xor i32 %w1_0, %l1_1
  %y1_1 = mul i32 %x1_1, 33
  %s1_1 = lshr i32 %w1_0, 5
  %z1_1 = add i32 %y1_1, %s1_1
  %w1_1 = add i32 %z1_1, 1
  %a1_2 = or i32 %line, 2
  %p1_2 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a1_2
  %l1_2 = load i32, ptr %p1_2, align 4
  %x1_2 = xor i32 %w1_1, %l1_2
  %y1_2 = mul i32 %x1_2, 33
  %s1_2 = lshr i32 %w1_1, 5
  %z1_2 = add i32 %y1_2, %s1_2
  %w1_2 = add i32 %z1_2, 2
  %a1_3 = or i32 %line, 3
  %p1_3 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a1_3
  %l1_3 = load i32, ptr %p1_3, align 4
  %x1_3 = xor i32 %w1_2, %l1_3
  %y1_3 = mul i32 %x1_3, 33
  %s1_3 = lshr i32 %w1_2, 5
  %z1_3 = add i32 %y1_3, %s1_3
  %w1_3 = add i32 %z1_3, 3
  %a1_4 = or i32 %line, 4
  %p1_4 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a1_4
  %l1_4 = load i32, ptr %p1_4, align 4
  %x1_4 = xor i32 %w1_3, %l1_4
  %y1_4 = mul i32 %x1_4, 33
  %s1_4 = lshr i32 %w1_3, 5
  %z1_4 = add i32 %y1_4, %s1_4
  %w1_4 = add i32 %z1_4, 4
  %a1_5 = or i32 %line, 5
  %p1_5 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a1_5
  %l1_5 = load i32, ptr %p1_5, align 4
  %x1_5 = xor i32 %w1_4, %l1_5
  %y1_5 = mul i32 %x1_5, 33
  %s1_5 = lshr i32 %w1_4, 5
  %z1_5 = add i32 %y1_5, %s1_5
  %w1_5 = add i32 %z1_5, 5
  %a1_6 = or i32 %line, 6
  %p1_6 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a1_6
  %l1_6 = load i32, ptr %p1_6, align 4
  %x1_6 = xor i32 %w1_5, %l1_6
  %y1_6 = mul i32 %x1_6, 33
  %s1_6 = lshr i32 %w1_5, 5
  %z1_6 = add i32 %y1_6, %s1_6
  %w1_6 = add i32 %z1_6, 6
  %a1_7 = or i32 %line, 7
  %p1_7 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a1_7
  %l1_7 = load i32, ptr %p1_7, align 4
  %x1_7 = xor i32 %w1_6, %l1_7
  %y1_7 = mul i32 %x1_7, 33
  %s1_7 = lshr i32 %w1_6, 5
  %z1_7 = add i32 %y1_7, %s1_7
  %w1_7 = add i32 %z1_7, 7
  %a1_8 = or i32 %line, 8
  %p1_8 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a1_8
  %l1_8 = load i32, ptr %p1_8, align 4
  %x1_8 = xor i32 %w1_7, %l1_8
  %y1_8 = mul i32 %x1_8, 33
  %s1_8 = lshr i32 %w1_7, 5
  %z1_8 = add i32 %y1_8, %s1_8
  %w1_8 = add i32 %z1_8, 8
  %a1_9 = or i32 %line, 9
  %p1_9 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a1_9
  %l1_9 = load i32, ptr %p1_9, align 4
  %x1_9 = xor i32 %w1_8, %l1_9
  %y1_9 = mul i32 %x1_9, 33
  %s1_9 = lshr i32 %w1_8, 5
  %z1_9 = add i32 %y1_9, %s1_9
  %w1_9 = add i32 %z1_9, 9
  %a1_10 = or i32 %line, 10
  %p1_10 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a1_10
  %l1_10 = load i32, ptr %p1_10, align 4
  %x1_10 = xor i32 %w1_9, %l1_10
  %y1_10 = mul i32 %x1_10, 33
  %s1_10 = lshr i32 %w1_9, 5
  %z1_10 = add i32 %y1_10, %s1_10
  %w1_10 = add i32 %z1_10, 10
  %a1_11 = or i32 %line, 11
  %p1_11 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a1_11
  %l1_11 = load i32, ptr %p1_11, align 4
  %x1_11 = xor i32 %w1_10, %l1_11
  %y1_11 = mul i32 %x1_11, 33
  %s1_11 = lshr i32 %w1_10, 5
  %z1_11 = add i32 %y1_11, %s1_11
  %w1_11 = add i32 %z1_11, 11
  %a1_12 = or i32 %line, 12
  %p1_12 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a1_12
  %l1_12 = load i32, ptr %p1_12, align 4
  %x1_12 = xor i32 %w1_11, %l1_12
  %y1_12 = mul i32 %x1_12, 33
  %s1_12 = lshr i32 %w1_11, 5
  %z1_12 = add i32 %y1_12, %s1_12
  %w1_12 = add i32 %z1_12, 12
  %a1_13 = or i32 %line, 13
  %p1_13 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a1_13
  %l1_13 = load i32, ptr %p1_13, align 4
  %x1_13 = xor i32 %w1_12, %l1_13
  %y1_13 = mul i32 %x1_13, 33
  %s1_13 = lshr i32 %w1_12, 5
  %z1_13 = add i32 %y1_13, %s1_13
  %w1_13 = add i32 %z1_13, 13
  %a1_14 = or i32 %line, 14
  %p1_14 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a1_14
  %l1_14 = load i32, ptr %p1_14, align 4
  %x1_14 = xor i32 %w1_13, %l1_14
  %y1_14 = mul i32 %x1_14, 33
  %s1_14 = lshr i32 %w1_13, 5
  %z1_14 = add i32 %y1_14, %s1_14
  %w1_14 = add i32 %z1_14, 14
  %a1_15 = or i32 %line, 15
  %p1_15 = getelementptr inbounds [96 x i32], ptr %t, i32 0, i32 %a1_15
  %l1_15 = load i32, ptr %p1_15, align 4
  %x1_15 = xor i32 %w1_14, %l1_15
  %y1_15 = mul i32 %x1_15, 33
  %s1_15 = lshr i32 %w1_14, 5
  %z1_15 = add i32 %y1_15, %s1_15
  %w1_15 = add i32 %z1_15, 15
  %g6 = mul i32 %gid, 6
  %oi = add i32 %g6, %row
  %op = getelementptr inbounds i32, ptr addrspace(1) %out, i32 %oi
  store i32 %w1_15, ptr addrspace(1) %op, align 4
  br label %rowend

rowend:
  %next = add i32 %row, 1
  %last = icmp eq i32 %next, 6
  br i1 %last, label %done, label %rows

done:
  ret void
}

!air.version = !{!0}
!air.language_version = !{!1}
!air.kernel = !{!2}

!0 = !{i32 2, i32 5, i32 0}
!1 = !{!"Metal", i32 3, i32 0, i32 0}
!2 = !{ptr @totals_out, !3, !4}
!3 = !{}
!4 = !{!5, !6, !7}
!5 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"in"}
!6 = !{i32 1, !"air.buffer", !"air.location_index", i32 1, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"out"}
!7 = !{i32 2, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint", !"air.arg_name", !"gid"}
