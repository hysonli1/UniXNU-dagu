; SPDX-License-Identifier: MIT
; Rotation shadow conversion (NativeMetalRotation.rs): a framebuffer-only IOSurface texture whose
; descriptor asks for a quarter turn (Metal's `setRotation:` SPI) stores its plane turned, so the
; bridge gives it a logical, Private shadow texture and moves texels between the two here.
;
; Hand-written AIR in the form Metal's front end emits, as shaders/scanout_convert.ll and
; shaders/ycbcr_convert.ll are. The compute kernels move one texel a thread, dispatched so that
; every buffer access is coalesced: `rotate_in` scans the LOGICAL frame (`gid` is the shadow's
; (x, y)) and reads the physical plane with a per-rotation gather; `rotate_out` scans the
; PHYSICAL plane (`gid` is the plane's (sx, sy)) and samples the logical shadow, so its plane
; writes are contiguous along sx.
; `p0` and `p1` are two `uint4` words of parameters:
;
;   p0 = (logical width, logical height, plane width, plane height)
;   p1 = (plane row words, plane base word, rotation 1..4, flags)
;
; where the physical plane's row pitch is `row_words` 32-bit words (`IOSurfaceGetBytesPerRow`
; divided by four) and its first texel is word `base_word` of the surface buffer. The flags'
; bit 0 says the 4-byte texel is stored blue-green-red-alpha (Metal's BGRA8Unorm family) rather
; than red-green-blue-alpha.
;
; The two directions are NOT symmetrical, and the recordings of Apple's own Metal
; (metal2vulkan-conformance's `rotated-planes-*`, measured on an M3 Max and an M4 under macOS
; 27.0.1) are what fixes them. With the logical frame `W x H` and the plane `PW x PH`:
;
;   store (rotate_out)  rot 1: (sx, sy) = (H - 1 - y, x)
;                       rot 2: (sx, sy) = (W - 1 - x, H - 1 - y)
;                       rot 3: (sx, sy) = (y, W - 1 - x)
;                       rot 4: (sx, sy) = (H - 1 - y, x)      (as rot 1, measured)
;
;   `rotate_out` is dispatched over the physical plane (sx, sy); it inverts that forward map to
;   find the logical shadow texel (x, y) it samples:
;
;   store inverse        rot 1: x = sy,        y = H - 1 - sx
;                       rot 2: x = W - 1 - sx, y = H - 1 - sy
;                       rot 3: x = W - 1 - sy, y = sx
;                       rot 4: x = sy,         y = H - 1 - sx  (as rot 1)
;
;   load  (rotate_in)   rot 1: (sx, sy) = (H - 1 - y, x)
;                       rot 2: (sx, sy) = (W - 1 - x, H - 1 - y)
;                       rot 3: (sx, sy) = (y, W - 1 - x)
;                       rot 4: (sx, sy) = (y, x)              (the transpose, measured: a plane
;                                                              Metal loaded at rotation 4 comes
;                                                              back mirrored in the tile a pass
;                                                              reached)
;
; so rotations 1 to 3 load what they stored and rotation 4 does not, which is Apple's own
; behaviour and not a choice here (`rotated-planes-load-4-*`).
;
; Two texel paths. The `_f32` kernels move an 8-bit BGRA8/RGBA8 texel through a
; `texture2d<float>`: code `c` decodes to `c / 255` and the device's unorm8 conversion encodes
; `round(v * 255)` back to `c`, so the transfer is exact for those two formats. The `_u32` kernels
; move the whole 32-bit word through an `R32Uint` view of the same image (lanes 0..3 are the
; word, 0, 0 and 1), which is exact for EVERY 4-byte format, sRGB and 10-bit spellings included,
; because no format conversion happens at all.
;
; The common unorm F32 path is entirely graphics: `rotate_in_vertex` draws a full-screen triangle
; and both fragment functions sample a 2D `texture2d<float, read>` (TPL1) instead of touching the
; raw plane buffer. `rotate_in_fragment_f32` reads the physical plane texture at the rotated
; coordinate and writes the logical shadow render target (no `SHADER_WRITE`, which A650 Turnip
; needs to keep the shadow's UBWC compression); `rotate_out_fragment_f32` reads the logical shadow
; texture at the inverse-mapped coordinate and returns the texel to the physical plane render
; target, so the RB writes the linear IOSurface with no compute dispatch and no 3D<->compute drain.
; Both transforms are identical to `rotate_in_f32` / `rotate_out_f32`.

target datalayout = "e-p:64:64:64-i1:8:8-i8:8:8-i16:16:16-i32:32:32-i64:64:64-f32:32:32-f64:64:64-v16:16:16-v24:32:32-v32:32:32-v48:64:64-v64:64:64-v96:128:128-v128:128:128-v192:256:256-v256:256:256-v512:512:512-v1024:1024:1024-n8:16:32"
target triple = "air64_v28-apple-macosx26.0.0"

%struct._texture_2d_t = type opaque

; The words the plane's texel (sx, sy) is, and the per-rotation plane coordinate of logical (x, y).
; Shared by every kernel below as a macro-free chain of selects.
define void @rotate_in_f32(ptr addrspace(1) noundef readonly "air-buffer-no-alias" %plane, ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p0, ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p1, %struct._texture_2d_t addrspace(1)* nocapture %tex, <2 x i32> noundef %gid) local_unnamed_addr #0 {
entry:
  %w = load i32, ptr addrspace(2) %p0, align 4
  %h1 = getelementptr inbounds i32, ptr addrspace(2) %p0, i64 1
  %h = load i32, ptr addrspace(2) %h1, align 4
  %rw1 = load i32, ptr addrspace(2) %p1, align 4
  %bw1 = getelementptr inbounds i32, ptr addrspace(2) %p1, i64 1
  %bw = load i32, ptr addrspace(2) %bw1, align 4
  %ro1 = getelementptr inbounds i32, ptr addrspace(2) %p1, i64 2
  %rot = load i32, ptr addrspace(2) %ro1, align 4
  %fl1 = getelementptr inbounds i32, ptr addrspace(2) %p1, i64 3
  %flags = load i32, ptr addrspace(2) %fl1, align 4
  %x = extractelement <2 x i32> %gid, i64 0
  %y = extractelement <2 x i32> %gid, i64 1
  %inx = icmp ult i32 %x, %w
  %iny = icmp ult i32 %y, %h
  %in = and i1 %inx, %iny
  br i1 %in, label %body, label %done

body:
  %mxc = sub i32 %w, 1
  %mx = sub i32 %mxc, %x
  %myc = sub i32 %h, 1
  %my = sub i32 %myc, %y
  %is1 = icmp eq i32 %rot, 1
  %is2 = icmp eq i32 %rot, 2
  %is3 = icmp eq i32 %rot, 3
  %sx_3 = select i1 %is3, i32 %y, i32 %y
  %sx_2 = select i1 %is2, i32 %mx, i32 %sx_3
  %sx = select i1 %is1, i32 %my, i32 %sx_2
  %sy_3 = select i1 %is3, i32 %mx, i32 %x
  %sy_2 = select i1 %is2, i32 %my, i32 %sy_3
  %sy = select i1 %is1, i32 %x, i32 %sy_2
  %sx64 = zext i32 %sx to i64
  %sy64 = zext i32 %sy to i64
  %rw64 = zext i32 %rw1 to i64
  %bw64 = zext i32 %bw to i64
  %row = mul i64 %sy64, %rw64
  %i0 = add i64 %row, %sx64
  %i1 = add i64 %i0, %bw64
  %at = getelementptr inbounds i32, ptr addrspace(1) %plane, i64 %i1
  %pix = load i32, ptr addrspace(1) %at, align 4
  %lo = and i32 %pix, 255
  %gsh = lshr i32 %pix, 8
  %gr = and i32 %gsh, 255
  %hsh = lshr i32 %pix, 16
  %hi = and i32 %hsh, 255
  %ash = lshr i32 %pix, 24
  %bgra = and i32 %flags, 1
  %swap = icmp ne i32 %bgra, 0
  %red = select i1 %swap, i32 %hi, i32 %lo
  %blu = select i1 %swap, i32 %lo, i32 %hi
  %rf = uitofp i32 %red to float
  %gf = uitofp i32 %gr to float
  %bf = uitofp i32 %blu to float
  %af = uitofp i32 %ash to float
  %rs = fmul float %rf, 0.0039215688593685626983642578125
  %gs = fmul float %gf, 0.0039215688593685626983642578125
  %bs = fmul float %bf, 0.0039215688593685626983642578125
  %as = fmul float %af, 0.0039215688593685626983642578125
  %v0 = insertelement <4 x float> undef, float %rs, i64 0
  %v1 = insertelement <4 x float> %v0, float %gs, i64 1
  %v2 = insertelement <4 x float> %v1, float %bs, i64 2
  %v3 = insertelement <4 x float> %v2, float %as, i64 3
  tail call void @air.write_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)* nocapture %tex, <2 x i32> %gid, <4 x float> %v3, i32 0, i32 2) #3
  br label %done

done:
  ret void
}

define void @rotate_out_f32(ptr addrspace(1) noundef "air-buffer-no-alias" %plane, ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p0, ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p1, %struct._texture_2d_t addrspace(1)* nocapture %tex, <2 x i32> noundef %gid) local_unnamed_addr #0 {
entry:
  %w = load i32, ptr addrspace(2) %p0, align 4
  %h1 = getelementptr inbounds i32, ptr addrspace(2) %p0, i64 1
  %h = load i32, ptr addrspace(2) %h1, align 4
  %pw1 = getelementptr inbounds i32, ptr addrspace(2) %p0, i64 2
  %pw = load i32, ptr addrspace(2) %pw1, align 4
  %ph1 = getelementptr inbounds i32, ptr addrspace(2) %p0, i64 3
  %ph = load i32, ptr addrspace(2) %ph1, align 4
  %rw1 = load i32, ptr addrspace(2) %p1, align 4
  %bw1 = getelementptr inbounds i32, ptr addrspace(2) %p1, i64 1
  %bw = load i32, ptr addrspace(2) %bw1, align 4
  %ro1 = getelementptr inbounds i32, ptr addrspace(2) %p1, i64 2
  %rot = load i32, ptr addrspace(2) %ro1, align 4
  %fl1 = getelementptr inbounds i32, ptr addrspace(2) %p1, i64 3
  %flags = load i32, ptr addrspace(2) %fl1, align 4
  %sx = extractelement <2 x i32> %gid, i64 0
  %sy = extractelement <2 x i32> %gid, i64 1
  %inx = icmp ult i32 %sx, %pw
  %iny = icmp ult i32 %sy, %ph
  %in = and i1 %inx, %iny
  br i1 %in, label %body, label %done

body:
  %mxc = sub i32 %w, 1
  %mx = sub i32 %mxc, %sx
  %mxsy = sub i32 %mxc, %sy
  %myc = sub i32 %h, 1
  %mysx = sub i32 %myc, %sx
  %mysy = sub i32 %myc, %sy
  %is1 = icmp eq i32 %rot, 1
  %is2 = icmp eq i32 %rot, 2
  %is3 = icmp eq i32 %rot, 3
  %x_3 = select i1 %is3, i32 %mxsy, i32 %sy
  %x_2 = select i1 %is2, i32 %mx, i32 %x_3
  %x = select i1 %is1, i32 %sy, i32 %x_2
  %y_3 = select i1 %is3, i32 %sx, i32 %mysx
  %y_2 = select i1 %is2, i32 %mysy, i32 %y_3
  %y = select i1 %is1, i32 %mysx, i32 %y_2
  %c0 = insertelement <2 x i32> undef, i32 %x, i64 0
  %coord = insertelement <2 x i32> %c0, i32 %y, i64 1
  %smp = tail call ptr addrspace(2) @air.get_read_sampler()
  %rd = tail call { <4 x float>, i8 } @air.read_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)* nocapture %tex, ptr addrspace(2) %smp, <2 x i32> %coord, <2 x i32> zeroinitializer, i32 0, i32 1) #3
  %v = extractvalue { <4 x float>, i8 } %rd, 0
  %rf = extractelement <4 x float> %v, i64 0
  %gf = extractelement <4 x float> %v, i64 1
  %bf = extractelement <4 x float> %v, i64 2
  %af = extractelement <4 x float> %v, i64 3
  %rm = fmul float %rf, 2.5500000000000000e+02
  %gm = fmul float %gf, 2.5500000000000000e+02
  %bm = fmul float %bf, 2.5500000000000000e+02
  %am = fmul float %af, 2.5500000000000000e+02
  %rh = fadd float %rm, 5.0000000000000000e-01
  %gh = fadd float %gm, 5.0000000000000000e-01
  %bh = fadd float %bm, 5.0000000000000000e-01
  %ah = fadd float %am, 5.0000000000000000e-01
  %ru = fptoui float %rh to i32
  %gu = fptoui float %gh to i32
  %bu = fptoui float %bh to i32
  %au = fptoui float %ah to i32
  %rc = tail call i32 @llvm.umin.i32(i32 %ru, i32 255)
  %gc = tail call i32 @llvm.umin.i32(i32 %gu, i32 255)
  %bc = tail call i32 @llvm.umin.i32(i32 %bu, i32 255)
  %ac = tail call i32 @llvm.umin.i32(i32 %au, i32 255)
  %bgra = and i32 %flags, 1
  %swap = icmp ne i32 %bgra, 0
  %rsh = select i1 %swap, i32 16, i32 0
  %bsh = select i1 %swap, i32 0, i32 16
  %r16 = shl i32 %rc, %rsh
  %g8 = shl i32 %gc, 8
  %b16 = shl i32 %bc, %bsh
  %a24 = shl i32 %ac, 24
  %t0 = or i32 %a24, %r16
  %t1 = or i32 %t0, %g8
  %px = or i32 %t1, %b16
  %sx64 = zext i32 %sx to i64
  %sy64 = zext i32 %sy to i64
  %rw64 = zext i32 %rw1 to i64
  %bw64 = zext i32 %bw to i64
  %row = mul i64 %sy64, %rw64
  %i0 = add i64 %row, %sx64
  %i1 = add i64 %i0, %bw64
  %at = getelementptr inbounds i32, ptr addrspace(1) %plane, i64 %i1
  store i32 %px, ptr addrspace(1) %at, align 4
  br label %done

done:
  ret void
}

define void @rotate_in_u32(ptr addrspace(1) noundef readonly "air-buffer-no-alias" %plane, ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p0, ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p1, %struct._texture_2d_t addrspace(1)* nocapture %tex, <2 x i32> noundef %gid) local_unnamed_addr #0 {
entry:
  %w = load i32, ptr addrspace(2) %p0, align 4
  %h1 = getelementptr inbounds i32, ptr addrspace(2) %p0, i64 1
  %h = load i32, ptr addrspace(2) %h1, align 4
  %rw1 = load i32, ptr addrspace(2) %p1, align 4
  %bw1 = getelementptr inbounds i32, ptr addrspace(2) %p1, i64 1
  %bw = load i32, ptr addrspace(2) %bw1, align 4
  %ro1 = getelementptr inbounds i32, ptr addrspace(2) %p1, i64 2
  %rot = load i32, ptr addrspace(2) %ro1, align 4
  %x = extractelement <2 x i32> %gid, i64 0
  %y = extractelement <2 x i32> %gid, i64 1
  %inx = icmp ult i32 %x, %w
  %iny = icmp ult i32 %y, %h
  %in = and i1 %inx, %iny
  br i1 %in, label %body, label %done

body:
  %mxc = sub i32 %w, 1
  %mx = sub i32 %mxc, %x
  %myc = sub i32 %h, 1
  %my = sub i32 %myc, %y
  %is1 = icmp eq i32 %rot, 1
  %is2 = icmp eq i32 %rot, 2
  %is3 = icmp eq i32 %rot, 3
  %sx_3 = select i1 %is3, i32 %y, i32 %y
  %sx_2 = select i1 %is2, i32 %mx, i32 %sx_3
  %sx = select i1 %is1, i32 %my, i32 %sx_2
  %sy_3 = select i1 %is3, i32 %mx, i32 %x
  %sy_2 = select i1 %is2, i32 %my, i32 %sy_3
  %sy = select i1 %is1, i32 %x, i32 %sy_2
  %sx64 = zext i32 %sx to i64
  %sy64 = zext i32 %sy to i64
  %rw64 = zext i32 %rw1 to i64
  %bw64 = zext i32 %bw to i64
  %row = mul i64 %sy64, %rw64
  %i0 = add i64 %row, %sx64
  %i1 = add i64 %i0, %bw64
  %at = getelementptr inbounds i32, ptr addrspace(1) %plane, i64 %i1
  %pix = load i32, ptr addrspace(1) %at, align 4
  %v0 = insertelement <4 x i32> undef, i32 %pix, i64 0
  %v1 = insertelement <4 x i32> %v0, i32 0, i64 1
  %v2 = insertelement <4 x i32> %v1, i32 0, i64 2
  %v3 = insertelement <4 x i32> %v2, i32 1, i64 3
  tail call void @air.write_texture_2d.u.v4i32(%struct._texture_2d_t addrspace(1)* nocapture %tex, <2 x i32> %gid, <4 x i32> %v3, i32 0, i32 2) #3
  br label %done

done:
  ret void
}

define void @rotate_out_u32(ptr addrspace(1) noundef "air-buffer-no-alias" %plane, ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p0, ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p1, %struct._texture_2d_t addrspace(1)* nocapture %tex, <2 x i32> noundef %gid) local_unnamed_addr #0 {
entry:
  %w = load i32, ptr addrspace(2) %p0, align 4
  %h1 = getelementptr inbounds i32, ptr addrspace(2) %p0, i64 1
  %h = load i32, ptr addrspace(2) %h1, align 4
  %pw1 = getelementptr inbounds i32, ptr addrspace(2) %p0, i64 2
  %pw = load i32, ptr addrspace(2) %pw1, align 4
  %ph1 = getelementptr inbounds i32, ptr addrspace(2) %p0, i64 3
  %ph = load i32, ptr addrspace(2) %ph1, align 4
  %rw1 = load i32, ptr addrspace(2) %p1, align 4
  %bw1 = getelementptr inbounds i32, ptr addrspace(2) %p1, i64 1
  %bw = load i32, ptr addrspace(2) %bw1, align 4
  %ro1 = getelementptr inbounds i32, ptr addrspace(2) %p1, i64 2
  %rot = load i32, ptr addrspace(2) %ro1, align 4
  %sx = extractelement <2 x i32> %gid, i64 0
  %sy = extractelement <2 x i32> %gid, i64 1
  %inx = icmp ult i32 %sx, %pw
  %iny = icmp ult i32 %sy, %ph
  %in = and i1 %inx, %iny
  br i1 %in, label %body, label %done

body:
  %mxc = sub i32 %w, 1
  %mx = sub i32 %mxc, %sx
  %mxsy = sub i32 %mxc, %sy
  %myc = sub i32 %h, 1
  %mysx = sub i32 %myc, %sx
  %mysy = sub i32 %myc, %sy
  %is1 = icmp eq i32 %rot, 1
  %is2 = icmp eq i32 %rot, 2
  %is3 = icmp eq i32 %rot, 3
  %x_3 = select i1 %is3, i32 %mxsy, i32 %sy
  %x_2 = select i1 %is2, i32 %mx, i32 %x_3
  %x = select i1 %is1, i32 %sy, i32 %x_2
  %y_3 = select i1 %is3, i32 %sx, i32 %mysx
  %y_2 = select i1 %is2, i32 %mysy, i32 %y_3
  %y = select i1 %is1, i32 %mysx, i32 %y_2
  %c0 = insertelement <2 x i32> undef, i32 %x, i64 0
  %coord = insertelement <2 x i32> %c0, i32 %y, i64 1
  %smp = tail call ptr addrspace(2) @air.get_read_sampler()
  %rd = tail call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(%struct._texture_2d_t addrspace(1)* nocapture %tex, ptr addrspace(2) %smp, <2 x i32> %coord, <2 x i32> zeroinitializer, i32 0, i32 1) #3
  %v = extractvalue { <4 x i32>, i8 } %rd, 0
  %pix = extractelement <4 x i32> %v, i64 0
  %sx64 = zext i32 %sx to i64
  %sy64 = zext i32 %sy to i64
  %rw64 = zext i32 %rw1 to i64
  %bw64 = zext i32 %bw to i64
  %row = mul i64 %sy64, %rw64
  %i0 = add i64 %row, %sx64
  %i1 = add i64 %i0, %bw64
  %at = getelementptr inbounds i32, ptr addrspace(1) %plane, i64 %i1
  store i32 %pix, ptr addrspace(1) %at, align 4
  br label %done

done:
  ret void
}


; Tiled LDS transpose `rotate_out` (W4-T2): the store direction reads the logical shadow in
; coherent 16x16 tiles into a bank-conflict-free `[16 x [17 x i32]]` threadgroup array (1088 B
; of LDS, 16x16 threads per group), synchronizes with `air.wg.barrier`, and then each thread
; writes one packed 32-bit texel to the physical plane in sx order. Consecutive lx threads
; write consecutive sx words of the same plane row, so a warp's stores cover full 128 B cache
; lines (the old physical-scan kernel sampled the shadow at a transposed coordinate, whose
; 2D texture reads stride across rows and lose TPL1 locality). The shadow is only READ
; (`air.read_texture_2d`), so the unorm F32 shadow keeps its `RENDER_TARGET | SHADER_READ`
; usage and A650 Turnip keeps its UBWC compression.
;
; Each threadgroup covers physical tile (gx, gy) = gpos * 16; thread `lid` has physical
; (sx, sy) = (gx*16 + lx, gy*16 + ly). Rotations 1/4 and 3 transpose the shadow tile, rotation
; 2 keeps it upright; the three formula cases below are the exact inverses of the forward
; store map this file states (`store inverse` above), verified by `verify_rotation_oracle.py`.
; Out-of-bounds physical threads write nothing; out-of-bounds source threads put 0 in the tile
; (they never feed an in-bounds physical texel). The grid is dispatched with
; `dispatch_threadgroups` of ceil(plane_w/16) x ceil(plane_h/16), so every thread of every
; group runs and reaches the barrier (no partial threadgroup).

@rotate_out_lds_f32_tile = internal addrspace(3) global [16 x [17 x i32]] undef, align 4

define void @rotate_out_lds_f32(ptr addrspace(1) noundef "air-buffer-no-alias" %plane, ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p0, ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p1, %struct._texture_2d_t addrspace(1)* nocapture %tex, <2 x i32> noundef %lid, <2 x i32> noundef %gpos) local_unnamed_addr #0 {
entry:
  %w = load i32, ptr addrspace(2) %p0, align 4
  %h1 = getelementptr inbounds i32, ptr addrspace(2) %p0, i64 1
  %h = load i32, ptr addrspace(2) %h1, align 4
  %pw1 = getelementptr inbounds i32, ptr addrspace(2) %p0, i64 2
  %pw = load i32, ptr addrspace(2) %pw1, align 4
  %ph1 = getelementptr inbounds i32, ptr addrspace(2) %p0, i64 3
  %ph = load i32, ptr addrspace(2) %ph1, align 4
  %rw1 = load i32, ptr addrspace(2) %p1, align 4
  %bw1 = getelementptr inbounds i32, ptr addrspace(2) %p1, i64 1
  %bw = load i32, ptr addrspace(2) %bw1, align 4
  %ro1 = getelementptr inbounds i32, ptr addrspace(2) %p1, i64 2
  %rot = load i32, ptr addrspace(2) %ro1, align 4
  %fl1 = getelementptr inbounds i32, ptr addrspace(2) %p1, i64 3
  %flags = load i32, ptr addrspace(2) %fl1, align 4
  %lx = extractelement <2 x i32> %lid, i64 0
  %ly = extractelement <2 x i32> %lid, i64 1
  %gx = extractelement <2 x i32> %gpos, i64 0
  %gy = extractelement <2 x i32> %gpos, i64 1
  %gx16 = shl i32 %gx, 4
  %gy16 = shl i32 %gy, 4
  %sx = add i32 %gx16, %lx
  %sy = add i32 %gy16, %ly
  %is2 = icmp eq i32 %rot, 2
  %is3 = icmp eq i32 %rot, 3
  %w1 = sub i32 %w, 1
  %h1v = sub i32 %h, 1
  ; phase 1 load coordinate of the transposed source tile
  %x_r14 = add i32 %gy16, %lx
  %x_r2a = sub i32 %w1, %gx16
  %x_r2 = sub i32 %x_r2a, %lx
  %x_r3a = sub i32 %w1, %gy16
  %x_r3 = sub i32 %x_r3a, %lx
  %x_23 = select i1 %is3, i32 %x_r3, i32 %x_r14
  %src_x = select i1 %is2, i32 %x_r2, i32 %x_23
  %y_r14a = sub i32 %h1v, %gx16
  %y_r14 = sub i32 %y_r14a, %ly
  %y_r2a = sub i32 %h1v, %gy16
  %y_r2 = sub i32 %y_r2a, %ly
  %y_r3 = add i32 %gx16, %ly
  %y_23 = select i1 %is3, i32 %y_r3, i32 %y_r14
  %src_y = select i1 %is2, i32 %y_r2, i32 %y_23
  %psx = icmp ult i32 %sx, %pw
  %psy = icmp ult i32 %sy, %ph
  %pin = and i1 %psx, %psy
  ; rotation 2 loads exactly its own physical position; the transposed tiles validate the
  ; swapped pair (gx*16 + ly, gy*16 + lx)
  %ca = add i32 %gx16, %ly
  %cb = add i32 %gy16, %lx
  %caok = icmp ult i32 %ca, %pw
  %cbok = icmp ult i32 %cb, %ph
  %cok = and i1 %caok, %cbok
  %load_ok = select i1 %is2, i1 %pin, i1 %cok
  br i1 %load_ok, label %load, label %loaded

load:
  %c0 = insertelement <2 x i32> undef, i32 %src_x, i64 0
  %coord = insertelement <2 x i32> %c0, i32 %src_y, i64 1
  %smp = tail call ptr addrspace(2) @air.get_read_sampler()
  %rd = tail call { <4 x float>, i8 } @air.read_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)* nocapture %tex, ptr addrspace(2) %smp, <2 x i32> %coord, <2 x i32> zeroinitializer, i32 0, i32 1) #3
  %v = extractvalue { <4 x float>, i8 } %rd, 0
  %rf = extractelement <4 x float> %v, i64 0
  %gf = extractelement <4 x float> %v, i64 1
  %bf = extractelement <4 x float> %v, i64 2
  %af = extractelement <4 x float> %v, i64 3
  %rm = fmul float %rf, 2.5500000000000000e+02
  %gm = fmul float %gf, 2.5500000000000000e+02
  %bm = fmul float %bf, 2.5500000000000000e+02
  %am = fmul float %af, 2.5500000000000000e+02
  %rh = fadd float %rm, 5.0000000000000000e-01
  %gh = fadd float %gm, 5.0000000000000000e-01
  %bh = fadd float %bm, 5.0000000000000000e-01
  %ah = fadd float %am, 5.0000000000000000e-01
  %ru = fptoui float %rh to i32
  %gu = fptoui float %gh to i32
  %bu = fptoui float %bh to i32
  %au = fptoui float %ah to i32
  %rc = tail call i32 @llvm.umin.i32(i32 %ru, i32 255)
  %gc = tail call i32 @llvm.umin.i32(i32 %gu, i32 255)
  %bc = tail call i32 @llvm.umin.i32(i32 %bu, i32 255)
  %ac = tail call i32 @llvm.umin.i32(i32 %au, i32 255)
  %bgra = and i32 %flags, 1
  %swap = icmp ne i32 %bgra, 0
  %rsh = select i1 %swap, i32 16, i32 0
  %bsh = select i1 %swap, i32 0, i32 16
  %r16 = shl i32 %rc, %rsh
  %g8 = shl i32 %gc, 8
  %b16 = shl i32 %bc, %bsh
  %a24 = shl i32 %ac, 24
  %t0 = or i32 %a24, %r16
  %t1 = or i32 %t0, %g8
  %px = or i32 %t1, %b16
  br label %loaded

loaded:
  %packed = phi i32 [ %px, %load ], [ 0, %entry ]
  %lyi = zext i32 %ly to i64
  %lxi = zext i32 %lx to i64
  %tilep = getelementptr inbounds [16 x [17 x i32]], ptr addrspace(3) @rotate_out_lds_f32_tile, i64 0, i64 %lyi, i64 %lxi
  store i32 %packed, ptr addrspace(3) %tilep, align 4
  call void @air.wg.barrier(i32 2, i32 1) #4
  ; phase 3: read the transposed tile (rotation 2 stays upright) and store coalesced sx words
  %row = select i1 %is2, i32 %ly, i32 %lx
  %col = select i1 %is2, i32 %lx, i32 %ly
  %rowi = zext i32 %row to i64
  %coli = zext i32 %col to i64
  %srcp = getelementptr inbounds [16 x [17 x i32]], ptr addrspace(3) @rotate_out_lds_f32_tile, i64 0, i64 %rowi, i64 %coli
  %value = load i32, ptr addrspace(3) %srcp, align 4
  br i1 %pin, label %store, label %done

store:
  %sx64 = zext i32 %sx to i64
  %sy64 = zext i32 %sy to i64
  %rw64 = zext i32 %rw1 to i64
  %bw64 = zext i32 %bw to i64
  %rowp = mul i64 %sy64, %rw64
  %i0 = add i64 %rowp, %sx64
  %i1 = add i64 %i0, %bw64
  %at = getelementptr inbounds i32, ptr addrspace(1) %plane, i64 %i1
  store i32 %value, ptr addrspace(1) %at, align 4
  br label %done

done:
  ret void
}

@rotate_out_lds_u32_tile = internal addrspace(3) global [16 x [17 x i32]] undef, align 4

define void @rotate_out_lds_u32(ptr addrspace(1) noundef "air-buffer-no-alias" %plane, ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p0, ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p1, %struct._texture_2d_t addrspace(1)* nocapture %tex, <2 x i32> noundef %lid, <2 x i32> noundef %gpos) local_unnamed_addr #0 {
entry:
  %w = load i32, ptr addrspace(2) %p0, align 4
  %h1 = getelementptr inbounds i32, ptr addrspace(2) %p0, i64 1
  %h = load i32, ptr addrspace(2) %h1, align 4
  %pw1 = getelementptr inbounds i32, ptr addrspace(2) %p0, i64 2
  %pw = load i32, ptr addrspace(2) %pw1, align 4
  %ph1 = getelementptr inbounds i32, ptr addrspace(2) %p0, i64 3
  %ph = load i32, ptr addrspace(2) %ph1, align 4
  %rw1 = load i32, ptr addrspace(2) %p1, align 4
  %bw1 = getelementptr inbounds i32, ptr addrspace(2) %p1, i64 1
  %bw = load i32, ptr addrspace(2) %bw1, align 4
  %ro1 = getelementptr inbounds i32, ptr addrspace(2) %p1, i64 2
  %rot = load i32, ptr addrspace(2) %ro1, align 4
  %lx = extractelement <2 x i32> %lid, i64 0
  %ly = extractelement <2 x i32> %lid, i64 1
  %gx = extractelement <2 x i32> %gpos, i64 0
  %gy = extractelement <2 x i32> %gpos, i64 1
  %gx16 = shl i32 %gx, 4
  %gy16 = shl i32 %gy, 4
  %sx = add i32 %gx16, %lx
  %sy = add i32 %gy16, %ly
  %is2 = icmp eq i32 %rot, 2
  %is3 = icmp eq i32 %rot, 3
  %w1 = sub i32 %w, 1
  %h1v = sub i32 %h, 1
  %x_r14 = add i32 %gy16, %lx
  %x_r2a = sub i32 %w1, %gx16
  %x_r2 = sub i32 %x_r2a, %lx
  %x_r3a = sub i32 %w1, %gy16
  %x_r3 = sub i32 %x_r3a, %lx
  %x_23 = select i1 %is3, i32 %x_r3, i32 %x_r14
  %src_x = select i1 %is2, i32 %x_r2, i32 %x_23
  %y_r14a = sub i32 %h1v, %gx16
  %y_r14 = sub i32 %y_r14a, %ly
  %y_r2a = sub i32 %h1v, %gy16
  %y_r2 = sub i32 %y_r2a, %ly
  %y_r3 = add i32 %gx16, %ly
  %y_23 = select i1 %is3, i32 %y_r3, i32 %y_r14
  %src_y = select i1 %is2, i32 %y_r2, i32 %y_23
  %psx = icmp ult i32 %sx, %pw
  %psy = icmp ult i32 %sy, %ph
  %pin = and i1 %psx, %psy
  %ca = add i32 %gx16, %ly
  %cb = add i32 %gy16, %lx
  %caok = icmp ult i32 %ca, %pw
  %cbok = icmp ult i32 %cb, %ph
  %cok = and i1 %caok, %cbok
  %load_ok = select i1 %is2, i1 %pin, i1 %cok
  br i1 %load_ok, label %load, label %loaded

load:
  %c0 = insertelement <2 x i32> undef, i32 %src_x, i64 0
  %coord = insertelement <2 x i32> %c0, i32 %src_y, i64 1
  %smp = tail call ptr addrspace(2) @air.get_read_sampler()
  %rd = tail call { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(%struct._texture_2d_t addrspace(1)* nocapture %tex, ptr addrspace(2) %smp, <2 x i32> %coord, <2 x i32> zeroinitializer, i32 0, i32 1) #3
  %v = extractvalue { <4 x i32>, i8 } %rd, 0
  %px = extractelement <4 x i32> %v, i64 0
  br label %loaded

loaded:
  %packed = phi i32 [ %px, %load ], [ 0, %entry ]
  %lyi = zext i32 %ly to i64
  %lxi = zext i32 %lx to i64
  %tilep = getelementptr inbounds [16 x [17 x i32]], ptr addrspace(3) @rotate_out_lds_u32_tile, i64 0, i64 %lyi, i64 %lxi
  store i32 %packed, ptr addrspace(3) %tilep, align 4
  call void @air.wg.barrier(i32 2, i32 1) #4
  %row = select i1 %is2, i32 %ly, i32 %lx
  %col = select i1 %is2, i32 %lx, i32 %ly
  %rowi = zext i32 %row to i64
  %coli = zext i32 %col to i64
  %srcp = getelementptr inbounds [16 x [17 x i32]], ptr addrspace(3) @rotate_out_lds_u32_tile, i64 0, i64 %rowi, i64 %coli
  %value = load i32, ptr addrspace(3) %srcp, align 4
  br i1 %pin, label %store, label %done

store:
  %sx64 = zext i32 %sx to i64
  %sy64 = zext i32 %sy to i64
  %rw64 = zext i32 %rw1 to i64
  %bw64 = zext i32 %bw to i64
  %rowp = mul i64 %sy64, %rw64
  %i0 = add i64 %rowp, %sx64
  %i1 = add i64 %i0, %bw64
  %at = getelementptr inbounds i32, ptr addrspace(1) %plane, i64 %i1
  store i32 %value, ptr addrspace(1) %at, align 4
  br label %done

done:
  ret void
}

; Graphics `rotate_in` for the common unorm F32 path: instead of a compute kernel writing the
; shadow through a storage image (`SHADER_WRITE`, which disables A650 UBWC), a full-screen
; triangle rasterizes the shadow as a render target. The vertex function covers the whole
; attachment with three vertices; `rotate_in_fragment_f32` samples the physical plane texture at
; the same rotated coordinate as `rotate_in_f32` and returns the texel's unorm value. Its render
; target is the shadow itself (`BGRA8Unorm` or `RGBA8Unorm`), so the bit image the pass writes is
; the same one `rotate_in_f32` wrote, without `VK_IMAGE_USAGE_STORAGE_BIT`.
; `rotate_out_fragment_f32` is the other half of that pair: a full-screen triangle over the
; physical plane render target samples the logical shadow at the inverse-mapped coordinate and
; returns the texel, so the RB writes the linear IOSurface directly.
define <{ <4 x float> }> @rotate_in_vertex(i32 noundef %vid) local_unnamed_addr #0 {
entry:
  %is1 = icmp eq i32 %vid, 1
  %is2 = icmp eq i32 %vid, 2
  %x = select i1 %is1, float 3.000000e+00, float -1.000000e+00
  %y = select i1 %is2, float 3.000000e+00, float -1.000000e+00
  %v0 = insertelement <4 x float> undef, float %x, i64 0
  %v1 = insertelement <4 x float> %v0, float %y, i64 1
  %v2 = insertelement <4 x float> %v1, float 0.000000e+00, i64 2
  %v3 = insertelement <4 x float> %v2, float 1.000000e+00, i64 3
  %r = insertvalue <{ <4 x float> }> undef, <4 x float> %v3, 0
  ret <{ <4 x float> }> %r
}

define <4 x float> @rotate_in_fragment_f32(<4 x float> %position, %struct._texture_2d_t addrspace(1)* nocapture %phys_tex, ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p0, ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p1) local_unnamed_addr #0 {
entry:
  %w = load i32, ptr addrspace(2) %p0, align 4
  %h1 = getelementptr inbounds i32, ptr addrspace(2) %p0, i64 1
  %h = load i32, ptr addrspace(2) %h1, align 4
  %ro1 = getelementptr inbounds i32, ptr addrspace(2) %p1, i64 2
  %rot = load i32, ptr addrspace(2) %ro1, align 4
  %xpos = extractelement <4 x float> %position, i64 0
  %ypos = extractelement <4 x float> %position, i64 1
  %x = fptoui float %xpos to i32
  %y = fptoui float %ypos to i32
  %inx = icmp ult i32 %x, %w
  %iny = icmp ult i32 %y, %h
  %in = and i1 %inx, %iny
  br i1 %in, label %body, label %done

body:
  %mxc = sub i32 %w, 1
  %mx = sub i32 %mxc, %x
  %myc = sub i32 %h, 1
  %my = sub i32 %myc, %y
  %is1 = icmp eq i32 %rot, 1
  %is2 = icmp eq i32 %rot, 2
  %is3 = icmp eq i32 %rot, 3
  %sx_3 = select i1 %is3, i32 %y, i32 %y
  %sx_2 = select i1 %is2, i32 %mx, i32 %sx_3
  %sx = select i1 %is1, i32 %my, i32 %sx_2
  %sy_3 = select i1 %is3, i32 %mx, i32 %x
  %sy_2 = select i1 %is2, i32 %my, i32 %sy_3
  %sy = select i1 %is1, i32 %x, i32 %sy_2
  %c0 = insertelement <2 x i32> undef, i32 %sx, i64 0
  %coord = insertelement <2 x i32> %c0, i32 %sy, i64 1
  %smp = tail call ptr addrspace(2) @air.get_read_sampler()
  %rd = tail call { <4 x float>, i8 } @air.read_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)* nocapture %phys_tex, ptr addrspace(2) %smp, <2 x i32> %coord, <2 x i32> zeroinitializer, i32 0, i32 1) #3
  %v = extractvalue { <4 x float>, i8 } %rd, 0
  ret <4 x float> %v

done:
  ret <4 x float> zeroinitializer
}

define <4 x float> @rotate_out_fragment_f32(<4 x float> %position, %struct._texture_2d_t addrspace(1)* nocapture %shadow_tex, ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p0, ptr addrspace(2) noundef readonly align 16 dereferenceable(16) "air-buffer-no-alias" %p1) local_unnamed_addr #0 {
entry:
  %w = load i32, ptr addrspace(2) %p0, align 4
  %h1 = getelementptr inbounds i32, ptr addrspace(2) %p0, i64 1
  %h = load i32, ptr addrspace(2) %h1, align 4
  %pw1 = getelementptr inbounds i32, ptr addrspace(2) %p0, i64 2
  %pw = load i32, ptr addrspace(2) %pw1, align 4
  %ph1 = getelementptr inbounds i32, ptr addrspace(2) %p0, i64 3
  %ph = load i32, ptr addrspace(2) %ph1, align 4
  %ro1 = getelementptr inbounds i32, ptr addrspace(2) %p1, i64 2
  %rot = load i32, ptr addrspace(2) %ro1, align 4
  %sxpos = extractelement <4 x float> %position, i64 0
  %sypos = extractelement <4 x float> %position, i64 1
  %sx = fptoui float %sxpos to i32
  %sy = fptoui float %sypos to i32
  %inx = icmp ult i32 %sx, %pw
  %iny = icmp ult i32 %sy, %ph
  %in = and i1 %inx, %iny
  br i1 %in, label %body, label %done

body:
  %mxc = sub i32 %w, 1
  %mx = sub i32 %mxc, %sx
  %mxsy = sub i32 %mxc, %sy
  %myc = sub i32 %h, 1
  %mysx = sub i32 %myc, %sx
  %mysy = sub i32 %myc, %sy
  %is1 = icmp eq i32 %rot, 1
  %is2 = icmp eq i32 %rot, 2
  %is3 = icmp eq i32 %rot, 3
  %x_3 = select i1 %is3, i32 %mxsy, i32 %sy
  %x_2 = select i1 %is2, i32 %mx, i32 %x_3
  %x = select i1 %is1, i32 %sy, i32 %x_2
  %y_3 = select i1 %is3, i32 %sx, i32 %mysx
  %y_2 = select i1 %is2, i32 %mysy, i32 %y_3
  %y = select i1 %is1, i32 %mysx, i32 %y_2
  %c0 = insertelement <2 x i32> undef, i32 %x, i64 0
  %coord = insertelement <2 x i32> %c0, i32 %y, i64 1
  %smp = tail call ptr addrspace(2) @air.get_read_sampler()
  %rd = tail call { <4 x float>, i8 } @air.read_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)* nocapture %shadow_tex, ptr addrspace(2) %smp, <2 x i32> %coord, <2 x i32> zeroinitializer, i32 0, i32 1) #3
  %v = extractvalue { <4 x float>, i8 } %rd, 0
  ret <4 x float> %v

done:
  ret <4 x float> zeroinitializer
}

; Function Attrs: convergent nounwind willreturn
declare void @air.wg.barrier(i32, i32) local_unnamed_addr #5

declare ptr addrspace(2) @air.get_read_sampler() local_unnamed_addr #1

; Function Attrs: argmemonly mustprogress nounwind willreturn
declare void @air.write_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)* nocapture, <2 x i32>, <4 x float>, i32, i32) local_unnamed_addr #2

; Function Attrs: argmemonly mustprogress nounwind willreturn
declare void @air.write_texture_2d.u.v4i32(%struct._texture_2d_t addrspace(1)* nocapture, <2 x i32>, <4 x i32>, i32, i32) local_unnamed_addr #2

; Function Attrs: argmemonly mustprogress nounwind willreturn
declare { <4 x float>, i8 } @air.read_texture_2d.v4f32(%struct._texture_2d_t addrspace(1)* nocapture, ptr addrspace(2), <2 x i32>, <2 x i32>, i32, i32) local_unnamed_addr #2

; Function Attrs: argmemonly mustprogress nounwind willreturn
declare { <4 x i32>, i8 } @air.read_texture_2d.u.v4i32(%struct._texture_2d_t addrspace(1)* nocapture, ptr addrspace(2), <2 x i32>, <2 x i32>, i32, i32) local_unnamed_addr #2

; Function Attrs: mustprogress nofree nosync nounwind readnone willreturn
declare i32 @llvm.umin.i32(i32, i32) local_unnamed_addr #1

attributes #0 = { mustprogress nofree norecurse nosync nounwind willreturn "frame-pointer"="all" "min-legal-vector-width"="0" "no-builtins" "no-trapping-math"="true" "stack-protector-buffer-size"="8" }
attributes #1 = { mustprogress nofree nosync nounwind readnone willreturn }
attributes #2 = { argmemonly mustprogress nounwind willreturn }
attributes #3 = { argmemonly nounwind willreturn }
attributes #4 = { convergent nounwind willreturn }
attributes #5 = { convergent nounwind willreturn }

!llvm.module.flags = !{!0, !1, !2, !3, !4, !5, !6, !7, !8}
!air.kernel = !{!9, !19, !29, !39, !63, !65}
!air.vertex = !{!42}
!air.fragment = !{!50, !58}
!air.compile_options = !{!17, !18}
!llvm.ident = !{!16}
!air.version = !{!15}
!air.language_version = !{!14}

!0 = !{i32 2, !"SDK Version", [2 x i32] [i32 27, i32 0]}
!1 = !{i32 1, !"wchar_size", i32 4}
!2 = !{i32 7, !"frame-pointer", i32 2}
!3 = !{i32 7, !"air.max_device_buffers", i32 31}
!4 = !{i32 7, !"air.max_constant_buffers", i32 31}
!5 = !{i32 7, !"air.max_threadgroup_buffers", i32 31}
!6 = !{i32 7, !"air.max_textures", i32 128}
!7 = !{i32 7, !"air.max_read_write_textures", i32 8}
!8 = !{i32 7, !"air.max_samplers", i32 16}

!14 = !{!"Metal", i32 4, i32 0, i32 0}
!15 = !{i32 2, i32 8, i32 0}
!16 = !{!"Apple metal version 32023.921 (metalfe-32023.921.6)"}
!17 = !{!"air.compile.denorms_disable"}
!18 = !{!"air.compile.fast_math_enable"}

!9 = !{ptr @rotate_in_f32, !10, !11}
!10 = !{}
!11 = !{!12, !13, !20, !21, !22}
!12 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"plane"}
!67 = !{i32 0, !"air.buffer", !"air.location_index", i32 0, i32 1, !"air.read_write", !"air.address_space", i32 1, !"air.arg_type_size", i32 4, !"air.arg_type_align_size", i32 4, !"air.arg_type_name", !"uint", !"air.arg_name", !"plane"}
!13 = !{i32 1, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint4", !"air.arg_name", !"p0"}
!20 = !{i32 2, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 2, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint4", !"air.arg_name", !"p1"}
!21 = !{i32 3, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<float, write>", !"air.arg_name", !"tex"}
!22 = !{i32 4, !"air.thread_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gid"}

!19 = !{ptr @rotate_out_f32, !10, !23}
!23 = !{!12, !13, !20, !24, !22}
!24 = !{i32 3, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, read>", !"air.arg_name", !"tex"}

!29 = !{ptr @rotate_in_u32, !10, !30}
!30 = !{!12, !13, !20, !31, !22}
!31 = !{i32 3, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.write", !"air.arg_type_name", !"texture2d<uint, write>", !"air.arg_name", !"tex"}

!39 = !{ptr @rotate_out_u32, !10, !40}
!40 = !{!12, !13, !20, !41, !22}
!41 = !{i32 3, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<uint, read>", !"air.arg_name", !"tex"}
!42 = !{ptr @rotate_in_vertex, !43, !45}
!43 = !{!44}
!44 = !{!"air.position", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!45 = !{!46}
!46 = !{i32 0, !"air.vertex_id", !"air.arg_type_name", !"uint", !"air.arg_name", !"vid"}
!50 = !{ptr @rotate_in_fragment_f32, !51, !53}
!51 = !{!52}
!52 = !{!"air.render_target", i32 0, i32 0, !"air.arg_type_name", !"float4", !"air.arg_name", !"color"}
!53 = !{!54, !55, !56, !57}
!55 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, read>", !"air.arg_name", !"phys_tex"}
!56 = !{i32 2, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 0, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint4", !"air.arg_name", !"p0"}
!57 = !{i32 3, !"air.buffer", !"air.buffer_size", i32 16, !"air.location_index", i32 1, i32 1, !"air.read", !"air.address_space", i32 2, !"air.arg_type_size", i32 16, !"air.arg_type_align_size", i32 16, !"air.arg_type_name", !"uint4", !"air.arg_name", !"p1"}
!54 = !{i32 0, !"air.position", !"air.center", !"air.no_perspective", !"air.arg_type_name", !"float4", !"air.arg_name", !"position"}
!58 = !{ptr @rotate_out_fragment_f32, !51, !59}
!59 = !{!54, !60, !56, !57}
!60 = !{i32 1, !"air.texture", !"air.location_index", i32 0, i32 1, !"air.read", !"air.arg_type_name", !"texture2d<float, read>", !"air.arg_name", !"shadow_tex"}
!61 = !{i32 4, !"air.thread_position_in_threadgroup", !"air.arg_type_name", !"uint2", !"air.arg_name", !"lid"}
!62 = !{i32 5, !"air.threadgroup_position_in_grid", !"air.arg_type_name", !"uint2", !"air.arg_name", !"gpos"}
!63 = !{ptr @rotate_out_lds_f32, !10, !64}
!64 = !{!67, !13, !20, !24, !61, !62}
!65 = !{ptr @rotate_out_lds_u32, !10, !66}
!66 = !{!67, !13, !20, !41, !61, !62}
