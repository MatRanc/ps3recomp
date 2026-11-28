/*
 * c690 Edge screen-space projection + triangle cull kernel (0xD080), written
 * from the algorithm.
 *
 * Included once per float variant by c690_native_soa.c with K(), FA, FS, FM,
 * FMA, FMS, FNMS, FREST, FI defined. Covers the non-MSAA, non-remap path
 * ((vp_hdr.b0 | 4) != 5, r9 <= 0), which is the dominant pitch-meter and
 * mound-visit cull path; other modes return 0 so the lifted body runs.
 *
 * Local store side effects reproduced byte-for-byte:
 *   - r8[0 .. ((num_verts+3)&~3)*16) : projected [sx, sy, lt_near, gt_far]
 *   - r3[0 .. out_tris*8)            : compacted surviving 8-byte triangles
 *     (plus the trailing aligned 16-byte word written by the lifted pipeline)
 *   - *(be32*)(r4 + 8)               : out_tris
 */

static int K(cull_d080)(uint8_t* ls, uint32_t r3, uint32_t r4, uint32_t r5,
                        uint32_t r6, uint32_t r7, uint32_t r8, uint32_t r9,
                        uint32_t r10)
{
    /* Layout guards: 16-byte aligned pointers, non-MSAA. */
    if ((r3 | r4 | r5 | r8 | r10) & 0xFu) return -1;
    if ((int32_t)r9 > 0 && (r9 & 0xFu)) return -2;
    if ((int32_t)r6 > 0 && (r6 & 0xFu)) return -1;
    if ((int32_t)r7 > 0 && (r7 & 0xFu)) return -1;
    if (r4 + 16u > SPU_LS_SIZE || r5 + 0x60u > SPU_LS_SIZE) return -1;
    if ((int32_t)r6 > 0 && r6 + 0x40u > SPU_LS_SIZE) return -1;
    if ((int32_t)r7 > 0 && r7 + 16u > SPU_LS_SIZE) return -1;

    const u128 cnt_q = soa_ld(ls, r4);
    const uint32_t num_tris = cnt_q._u32[0];
    if (num_tris == 0) return 2;
    const uint32_t num_verts = cnt_q._u32[1];
    const uint32_t aligned_verts = (num_verts + 3u) & ~3u;
    const uint32_t aligned_tris = (num_tris + 3u) & ~3u;
    if (aligned_verts == 0 || aligned_verts > 4096u) return -3;
    if (r8 + aligned_verts * 16u > SPU_LS_SIZE) return -1;
    if (r10 + aligned_verts * 16u > SPU_LS_SIZE) return -1;
    if (r3 + aligned_tris * 8u > SPU_LS_SIZE) return -1;
    if ((int32_t)r9 > 0 && r9 + aligned_verts * 2u + 16u > SPU_LS_SIZE) return -2;

    const u128 vp0 = soa_ld(ls, r5);
    const uint8_t b0 = (uint8_t)(vp0._u32[0] >> 24);
    const int8_t b1 = (int8_t)((vp0._u32[0] >> 16) & 0xFFu);
    const int8_t b2 = (int8_t)((vp0._u32[0] >> 8) & 0xFFu);
    /* (b0 | 4) == 5 selects the MSAA sample-mask loop at 0xD790. */
    if ((b0 | 4u) == 5u) return -4;

    /* Viewport rectangle (xMin, xMax, yMin, yMax) -> exact float32. */
    const float fx0 = (float)(vp0._u32[2] >> 16);
    const float fx1 = (float)(vp0._u32[2] & 0xFFFFu);
    const float fy0 = (float)(vp0._u32[3] >> 16);
    const float fy1 = (float)(vp0._u32[3] & 0xFFFFu);
    const u128 rect = soa_fu(_mm_setr_ps(fx0, fx1, fy0, fy1));
    const u128 rect_sh = soa_fu(_mm_setr_ps(fx1, fy0, fy1, 0.0f));
    const u128 vp_diff = FS(rect_sh, rect);
    const u128 vp_w = soa_sh(vp_diff, 0);
    const u128 vp_h = soa_sh(vp_diff, 2);

    /* Viewport scale/offset with Edge subpixel bias (0xBE80BE80 + 0x3F000000). */
    const u128 bias_a = soa_bc(b0 > 0 ? 0xBE80BE80u : 0u);
    const u128 bias_v = FA(bias_a, soa_bc(0x3F000000u));
    const u128 off_xy = soa_fu(_mm_setr_ps(0.0f, fx0, 0.0f, fy0));
    const u128 bias_xy = soa_u(_mm_and_si128(soa_m(bias_v), _mm_setr_epi32(0, -1, 0, -1)));
    const u128 vp_so = FA(FS(soa_ld(ls, r5 + 0x50u), off_xy), bias_xy);

    /* Combine 4x4 VP matrix (r5+0x10..0x40) with optional L2W matrix (r6). */
    const u128 vp_r0 = soa_ld(ls, r5 + 0x10u);
    const u128 vp_r1 = soa_ld(ls, r5 + 0x20u);
    const u128 vp_r2 = soa_ld(ls, r5 + 0x30u);
    const u128 vp_r3 = soa_ld(ls, r5 + 0x40u);
    u128 l0, l1, l2, l3;
    if ((int32_t)r6 > 0) {
        l0 = soa_ld(ls, r6 + 0x00u);
        l1 = soa_ld(ls, r6 + 0x10u);
        l2 = soa_ld(ls, r6 + 0x20u);
        l3 = soa_ld(ls, r6 + 0x30u);
    } else {
        l0 = soa_fu(_mm_setr_ps(1.0f, 0.0f, 0.0f, 0.0f));
        l1 = soa_fu(_mm_setr_ps(0.0f, 1.0f, 0.0f, 0.0f));
        l2 = soa_fu(_mm_setr_ps(0.0f, 0.0f, 1.0f, 0.0f));
        l3 = soa_fu(_mm_setr_ps(0.0f, 0.0f, 0.0f, 1.0f));
    }

    const u128 m0 = FMA(l3, soa_sh(vp_r0, 3), FMA(soa_sh(vp_r0, 2), l2, FMA(soa_sh(vp_r0, 1), l1, FM(l0, soa_sh(vp_r0, 0)))));
    const u128 m1 = FMA(soa_sh(vp_r1, 3), l3, FMA(l2, soa_sh(vp_r1, 2), FMA(soa_sh(vp_r1, 1), l1, FM(soa_sh(vp_r1, 0), l0))));
    const u128 mz = FMA(soa_sh(vp_r2, 3), l3, FMA(soa_sh(vp_r2, 2), l2, FMA(soa_sh(vp_r2, 1), l1, FM(soa_sh(vp_r2, 0), l0))));
    const u128 mw = FMA(l3, soa_sh(vp_r3, 3), FMA(soa_sh(vp_r3, 2), l2, FMA(soa_sh(vp_r3, 1), l1, FM(l0, soa_sh(vp_r3, 0)))));

    const u128 mx = FMA(mw, soa_sh(vp_so, 1), FM(m0, soa_sh(vp_so, 0)));
    const u128 my = FMA(mw, soa_sh(vp_so, 3), FM(m1, soa_sh(vp_so, 2)));

    const u128 mx0 = soa_sh(mx, 0), mx1 = soa_sh(mx, 1), mx2 = soa_sh(mx, 2), mx3 = soa_sh(mx, 3);
    const u128 my0 = soa_sh(my, 0), my1 = soa_sh(my, 1), my2 = soa_sh(my, 2), my3 = soa_sh(my, 3);
    const u128 mz0 = soa_sh(mz, 0), mz1 = soa_sh(mz, 1), mz2 = soa_sh(mz, 2), mz3 = soa_sh(mz, 3);
    const u128 mw0 = soa_sh(mw, 0), mw1 = soa_sh(mw, 1), mw2 = soa_sh(mw, 2), mw3 = soa_sh(mw, 3);

    const u128 one = soa_bc(0x3F800000u);
    const u128 c_1_64 = soa_bc(0x3C800000u);
    const __m128i sign_bit = _mm_set1_epi32((int)0x80000000u);
    const __m128i one_i = _mm_set1_epi32(0x3F800000);
    const __m128i bswap = soa_bswap();

    /* Host-endian projected vertex cache to avoid re-swapping on every triangle lookup. */
    static SPU_THREAD_LOCAL __m128i t_proj[4096];
    const __m128i exp_mask = _mm_set1_epi32(0x7F800000);
    __m128i any_huge = _mm_or_si128(
        _mm_cmpeq_epi32(_mm_and_si128(soa_m(vp_w), exp_mask), exp_mask),
        _mm_cmpeq_epi32(_mm_and_si128(soa_m(vp_h), exp_mask), exp_mask));

    /* Phase 1: Project all vertices (8-wide AVX2 on approx, 4-wide tail/exact). */
    uint32_t vi = 0;
#if CULL_IS_APPROX && defined(__AVX2__)
    {
        const __m256 mx0_8 = _mm256_broadcast_ss((const float*)&mx0._u32[0]);
        const __m256 mx1_8 = _mm256_broadcast_ss((const float*)&mx1._u32[0]);
        const __m256 mx2_8 = _mm256_broadcast_ss((const float*)&mx2._u32[0]);
        const __m256 mx3_8 = _mm256_broadcast_ss((const float*)&mx3._u32[0]);
        const __m256 my0_8 = _mm256_broadcast_ss((const float*)&my0._u32[0]);
        const __m256 my1_8 = _mm256_broadcast_ss((const float*)&my1._u32[0]);
        const __m256 my2_8 = _mm256_broadcast_ss((const float*)&my2._u32[0]);
        const __m256 my3_8 = _mm256_broadcast_ss((const float*)&my3._u32[0]);
        const __m256 mz0_8 = _mm256_broadcast_ss((const float*)&mz0._u32[0]);
        const __m256 mz1_8 = _mm256_broadcast_ss((const float*)&mz1._u32[0]);
        const __m256 mz2_8 = _mm256_broadcast_ss((const float*)&mz2._u32[0]);
        const __m256 mz3_8 = _mm256_broadcast_ss((const float*)&mz3._u32[0]);
        const __m256 mw0_8 = _mm256_broadcast_ss((const float*)&mw0._u32[0]);
        const __m256 mw1_8 = _mm256_broadcast_ss((const float*)&mw1._u32[0]);
        const __m256 mw2_8 = _mm256_broadcast_ss((const float*)&mw2._u32[0]);
        const __m256 mw3_8 = _mm256_broadcast_ss((const float*)&mw3._u32[0]);
        const __m256 vp_w8 = _mm256_broadcast_ss((const float*)&vp_w._u32[0]);
        const __m256 vp_h8 = _mm256_broadcast_ss((const float*)&vp_h._u32[0]);
        const __m256 one8 = _mm256_set1_ps(1.0f);
        const __m256 c_1_64_8 = _mm256_set1_ps(1.0f / 64.0f);
        const __m256 zero8 = _mm256_setzero_ps();
        const __m256i sign8 = _mm256_set1_epi32((int)0x80000000u);
        const __m256i one_i8 = _mm256_set1_epi32(0x3F800000);
        const __m256i exp8 = _mm256_set1_epi32(0x7F800000);
        const __m256i bswap8 = _mm256_broadcastsi128_si256(bswap);
        const __m256 frest_zero8 = _mm256_castsi256_ps(
            _mm256_set1_epi32((int)(0x7F800000u | (spu_frest_fraction_lut[0] & 0x7FFFFFu))));
        const __m256i fi_mask8 = _mm256_set1_epi32(0x3FF);
        __m256i any_huge8 = _mm256_setzero_si256();

        for (; vi + 8u <= aligned_verts; vi += 8u) {
            const uint32_t pa = r10 + (vi << 4);
            const __m256 r0 = _mm256_castsi256_ps(_mm256_shuffle_epi8(
                _mm256_set_m128i(_mm_loadu_si128((const __m128i*)(ls + pa + 64u)),
                                 _mm_loadu_si128((const __m128i*)(ls + pa + 0u))), bswap8));
            const __m256 r1 = _mm256_castsi256_ps(_mm256_shuffle_epi8(
                _mm256_set_m128i(_mm_loadu_si128((const __m128i*)(ls + pa + 80u)),
                                 _mm_loadu_si128((const __m128i*)(ls + pa + 16u))), bswap8));
            const __m256 r2 = _mm256_castsi256_ps(_mm256_shuffle_epi8(
                _mm256_set_m128i(_mm_loadu_si128((const __m128i*)(ls + pa + 96u)),
                                 _mm_loadu_si128((const __m128i*)(ls + pa + 32u))), bswap8));
            const __m256 r3 = _mm256_castsi256_ps(_mm256_shuffle_epi8(
                _mm256_set_m128i(_mm_loadu_si128((const __m128i*)(ls + pa + 112u)),
                                 _mm_loadu_si128((const __m128i*)(ls + pa + 48u))), bswap8));

            const __m256 t0 = _mm256_unpacklo_ps(r0, r1);
            const __m256 t1 = _mm256_unpacklo_ps(r2, r3);
            const __m256 t2 = _mm256_unpackhi_ps(r0, r1);
            const __m256 t3 = _mm256_unpackhi_ps(r2, r3);
            const __m256 vx = _mm256_shuffle_ps(t0, t1, _MM_SHUFFLE(1, 0, 1, 0));
            const __m256 vy = _mm256_shuffle_ps(t0, t1, _MM_SHUFFLE(3, 2, 3, 2));
            const __m256 vz = _mm256_shuffle_ps(t2, t3, _MM_SHUFFLE(1, 0, 1, 0));

            const __m256 px = _mm256_fmadd_ps(vz, mx2_8, _mm256_fmadd_ps(mx1_8, vy, _mm256_fmadd_ps(vx, mx0_8, mx3_8)));
            const __m256 py = _mm256_fmadd_ps(vz, my2_8, _mm256_fmadd_ps(vy, my1_8, _mm256_fmadd_ps(vx, my0_8, my3_8)));
            const __m256 pz = _mm256_fmadd_ps(vz, mz2_8, _mm256_fmadd_ps(vy, mz1_8, _mm256_fmadd_ps(vx, mz0_8, mz3_8)));
            const __m256 pw = _mm256_fmadd_ps(vz, mw2_8, _mm256_fmadd_ps(vy, mw1_8, _mm256_fmadd_ps(vx, mw0_8, mw3_8)));

            const __m256i pwi = _mm256_castps_si256(pw);
            const __m256i abswi = _mm256_andnot_si256(sign8, pwi);
            const __m256 absw = _mm256_castsi256_ps(abswi);
            const __m256 negw = _mm256_castsi256_ps(_mm256_or_si256(pwi, sign8));

            const __m256i pzhuge = _mm256_or_si256(
                _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_castps_si256(pz), exp8), exp8),
                _mm256_cmpeq_epi32(_mm256_and_si256(abswi, exp8), exp8));
            __m256 gt_far, lt_near;
            if (__builtin_expect(_mm256_movemask_epi8(pzhuge) == 0, 1)) {
                gt_far = _mm256_cmp_ps(pz, absw, _CMP_GT_OQ);
                lt_near = _mm256_cmp_ps(negw, pz, _CMP_GT_OQ);
            } else {
                const u128 gt_lo = spu_fcgt(soa_fu(_mm256_castps256_ps128(pz)), soa_fu(_mm256_castps256_ps128(absw)));
                const u128 gt_hi = spu_fcgt(soa_fu(_mm256_extractf128_ps(pz, 1)), soa_fu(_mm256_extractf128_ps(absw, 1)));
                const u128 lt_lo = spu_fcgt(soa_fu(_mm256_castps256_ps128(negw)), soa_fu(_mm256_castps256_ps128(pz)));
                const u128 lt_hi = spu_fcgt(soa_fu(_mm256_extractf128_ps(negw, 1)), soa_fu(_mm256_extractf128_ps(pz, 1)));
                gt_far = _mm256_set_m128(soa_ps(gt_hi), soa_ps(gt_lo));
                lt_near = _mm256_set_m128(soa_ps(lt_hi), soa_ps(lt_lo));
            }

            /* ap_frest + ap_fi + Newton step (exact match to approx twin). */
            const __m256 rcp = _mm256_blendv_ps(_mm256_div_ps(one8, absw), frest_zero8,
                                                _mm256_cmp_ps(absw, zero8, _CMP_EQ_OQ));
            const __m256i rcpi = _mm256_castps_si256(rcp);
            const __m256i rcp_huge = _mm256_cmpeq_epi32(_mm256_and_si256(rcpi, exp8), exp8);
            const __m256 est = _mm256_castsi256_ps(_mm256_andnot_si256(_mm256_and_si256(rcp_huge, fi_mask8), rcpi));
            const __m256 invw = _mm256_fmadd_ps(est, _mm256_fnmadd_ps(absw, est, one8), est);
            const __m256 sign_w = _mm256_castsi256_ps(_mm256_and_si256(_mm256_srai_epi32(pwi, 31), one_i8));

            const __m256 sx = _mm256_fmadd_ps(sign_w, vp_w8, _mm256_fmsub_ps(px, invw, c_1_64_8));
            const __m256 sy = _mm256_fmadd_ps(sign_w, vp_h8, _mm256_fmsub_ps(invw, py, c_1_64_8));

            any_huge8 = _mm256_or_si256(any_huge8,
                _mm256_or_si256(_mm256_cmpeq_epi32(_mm256_and_si256(_mm256_castps_si256(sx), exp8), exp8),
                                _mm256_cmpeq_epi32(_mm256_and_si256(_mm256_castps_si256(sy), exp8), exp8)));

            const __m256 a0 = _mm256_unpacklo_ps(sx, sy);
            const __m256 a1 = _mm256_unpackhi_ps(sx, sy);
            const __m256 b0v = _mm256_unpacklo_ps(lt_near, gt_far);
            const __m256 b1v = _mm256_unpackhi_ps(lt_near, gt_far);
            const __m256i o04 = _mm256_castps_si256(_mm256_shuffle_ps(a0, b0v, _MM_SHUFFLE(1, 0, 1, 0)));
            const __m256i o15 = _mm256_castps_si256(_mm256_shuffle_ps(a0, b0v, _MM_SHUFFLE(3, 2, 3, 2)));
            const __m256i o26 = _mm256_castps_si256(_mm256_shuffle_ps(a1, b1v, _MM_SHUFFLE(1, 0, 1, 0)));
            const __m256i o37 = _mm256_castps_si256(_mm256_shuffle_ps(a1, b1v, _MM_SHUFFLE(3, 2, 3, 2)));

            t_proj[vi + 0u] = _mm256_castsi256_si128(o04);
            t_proj[vi + 1u] = _mm256_castsi256_si128(o15);
            t_proj[vi + 2u] = _mm256_castsi256_si128(o26);
            t_proj[vi + 3u] = _mm256_castsi256_si128(o37);
            t_proj[vi + 4u] = _mm256_extracti128_si256(o04, 1);
            t_proj[vi + 5u] = _mm256_extracti128_si256(o15, 1);
            t_proj[vi + 6u] = _mm256_extracti128_si256(o26, 1);
            t_proj[vi + 7u] = _mm256_extracti128_si256(o37, 1);

            const __m256i s04 = _mm256_shuffle_epi8(o04, bswap8);
            const __m256i s15 = _mm256_shuffle_epi8(o15, bswap8);
            const __m256i s26 = _mm256_shuffle_epi8(o26, bswap8);
            const __m256i s37 = _mm256_shuffle_epi8(o37, bswap8);
            const uint32_t oa = r8 + (vi << 4);
            _mm_storeu_si128((__m128i*)(ls + oa + 0u),  _mm256_castsi256_si128(s04));
            _mm_storeu_si128((__m128i*)(ls + oa + 16u), _mm256_castsi256_si128(s15));
            _mm_storeu_si128((__m128i*)(ls + oa + 32u), _mm256_castsi256_si128(s26));
            _mm_storeu_si128((__m128i*)(ls + oa + 48u), _mm256_castsi256_si128(s37));
            _mm_storeu_si128((__m128i*)(ls + oa + 64u), _mm256_extracti128_si256(s04, 1));
            _mm_storeu_si128((__m128i*)(ls + oa + 80u), _mm256_extracti128_si256(s15, 1));
            _mm_storeu_si128((__m128i*)(ls + oa + 96u), _mm256_extracti128_si256(s26, 1));
            _mm_storeu_si128((__m128i*)(ls + oa + 112u), _mm256_extracti128_si256(s37, 1));
        }
        any_huge = _mm_or_si128(any_huge,
            _mm_or_si128(_mm256_castsi256_si128(any_huge8), _mm256_extracti128_si256(any_huge8, 1)));
    }
#endif
    for (; vi < aligned_verts; vi += 4u) {
        const uint32_t pa = r10 + (vi << 4);
        const __m128 v0 = _mm_castsi128_ps(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(ls + pa)), bswap));
        const __m128 v1 = _mm_castsi128_ps(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(ls + pa + 16u)), bswap));
        const __m128 v2 = _mm_castsi128_ps(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(ls + pa + 32u)), bswap));
        const __m128 v3 = _mm_castsi128_ps(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(ls + pa + 48u)), bswap));

        const __m128 t0 = _mm_unpacklo_ps(v0, v1); /* x0 x1 y0 y1 */
        const __m128 t1 = _mm_unpacklo_ps(v2, v3); /* x2 x3 y2 y3 */
        const __m128 t2 = _mm_unpackhi_ps(v0, v1); /* z0 z1 w0 w1 */
        const __m128 t3 = _mm_unpackhi_ps(v2, v3); /* z2 z3 w2 w3 */
        const u128 vx = soa_fu(_mm_movelh_ps(t0, t1));
        const u128 vy = soa_fu(_mm_movehl_ps(t1, t0));
        const u128 vz = soa_fu(_mm_movelh_ps(t2, t3));

        const u128 px = FMA(vz, mx2, FMA(mx1, vy, FMA(vx, mx0, mx3)));
        const u128 py = FMA(vz, my2, FMA(vy, my1, FMA(vx, my0, my3)));
        const u128 pz = FMA(vz, mz2, FMA(vy, mz1, FMA(vx, mz0, mz3)));
        const u128 pw = FMA(vz, mw2, FMA(vy, mw1, FMA(vx, mw0, mw3)));

        const __m128i pwi = soa_m(pw);
        const u128 absw = soa_u(_mm_andnot_si128(sign_bit, pwi));
        const u128 negw = soa_u(_mm_or_si128(pwi, sign_bit));
        const u128 gt_far = CULL_FCGT(pz, absw);
        const u128 lt_near = CULL_FCGT(negw, pz);

        const u128 est = FI(absw, FREST(absw));
        const u128 invw = FMA(est, FNMS(absw, est, one), est);
        const u128 sign_w = soa_u(_mm_and_si128(_mm_srai_epi32(pwi, 31), one_i));

        const u128 sx = FMA(sign_w, vp_w, FMS(px, invw, c_1_64));
        const u128 sy = FMA(sign_w, vp_h, FMS(invw, py, c_1_64));

        /* Track whether any projected coordinate has exponent 255 (SPU extended
         * range / IEEE Inf/NaN), so Phase 2 can use single-op _mm_cmpgt_ps when
         * all projected coordinates are finite normal/zero floats. */
        any_huge = _mm_or_si128(any_huge,
            _mm_or_si128(_mm_cmpeq_epi32(_mm_and_si128(soa_m(sx), exp_mask), exp_mask),
                         _mm_cmpeq_epi32(_mm_and_si128(soa_m(sy), exp_mask), exp_mask)));

        /* Transpose (sx, sy, lt_near, gt_far) -> 4 vertices [sx, sy, lt, gt]. */
        const __m128 a0 = _mm_unpacklo_ps(soa_ps(sx), soa_ps(sy));
        const __m128 a1 = _mm_unpackhi_ps(soa_ps(sx), soa_ps(sy));
        const __m128 b0v = _mm_unpacklo_ps(soa_ps(lt_near), soa_ps(gt_far));
        const __m128 b1v = _mm_unpackhi_ps(soa_ps(lt_near), soa_ps(gt_far));
        const __m128i o0 = _mm_castps_si128(_mm_movelh_ps(a0, b0v));
        const __m128i o1 = _mm_castps_si128(_mm_movehl_ps(b0v, a0));
        const __m128i o2 = _mm_castps_si128(_mm_movelh_ps(a1, b1v));
        const __m128i o3 = _mm_castps_si128(_mm_movehl_ps(b1v, a1));

        t_proj[vi + 0u] = o0;
        t_proj[vi + 1u] = o1;
        t_proj[vi + 2u] = o2;
        t_proj[vi + 3u] = o3;

        const uint32_t oa = r8 + (vi << 4);
        _mm_storeu_si128((__m128i*)(ls + oa), _mm_shuffle_epi8(o0, bswap));
        _mm_storeu_si128((__m128i*)(ls + oa + 16u), _mm_shuffle_epi8(o1, bswap));
        _mm_storeu_si128((__m128i*)(ls + oa + 32u), _mm_shuffle_epi8(o2, bswap));
        _mm_storeu_si128((__m128i*)(ls + oa + 48u), _mm_shuffle_epi8(o3, bswap));
    }

    /* Under MXCSR FTZ|DAZ (variants 1 and 2), _mm_cmpgt_ps is bit-identical to
     * spu_fcgt whenever neither operand has exponent 255. */
    const int fast_cmp = CULL_HAS_DAZ && (_mm_movemask_epi8(any_huge) == 0);

    /* Phase 2: Cull & compact triangles (4 at a time, matching 0xD4A8/0xD540). */
    const int no_subpix = c690_no_subpixel_cull();
    const __m128i cull_flip_v = _mm_set1_epi32(b1 > 0 ? (int)0x80000000u : 0);
    const __m128i disable_near_v = _mm_set1_epi32(b2 > 0 ? -1 : 0);
    const int disable_bf = ((int32_t)r7 > 0) && ((int8_t)ls[r7] > 0);
    const int subpix_mask_i = (b0 > 0 || no_subpix >= 1) ? -1 : -2;
    const __m128i subpix_mask_v = _mm_set1_epi32(subpix_mask_i);
    const u128 c_1_32 = soa_bc(0x3D000000u);
    const u128 c_2m23 = soa_bc(0x34000000u);
    const u128 c_2m46 = soa_bc(0x28800000u);

    uint32_t out_bytes = 0;
    /* Track the last 16-byte aligned store's low 64-bit word (exact tail bytes). */
    uint64_t tail_prev_lo = 0;
    memcpy(&tail_prev_lo, ls + r3, 8);
    uint64_t last_q_lo = tail_prev_lo, last_q_hi = 0;
    memcpy(&last_q_hi, ls + r3 + 8u, 8);

    uint32_t ti = 0;
#if CULL_IS_APPROX && defined(__AVX2__)
    if (__builtin_expect(fast_cmp && aligned_tris >= 12u, 1)) {
        const __m256 vp_w8 = _mm256_broadcast_ss((const float*)&vp_w._u32[0]);
        const __m256 vp_h8 = _mm256_broadcast_ss((const float*)&vp_h._u32[0]);
        const __m256 c_1_32_8 = _mm256_set1_ps(1.0f / 32.0f);
        const __m256 c_2m23_8 = _mm256_castsi256_ps(_mm256_set1_epi32(0x34000000));
        const __m256 c_2m46_8 = _mm256_castsi256_ps(_mm256_set1_epi32(0x28800000));
        const __m256 sign8_f = _mm256_castsi256_ps(_mm256_set1_epi32((int)0x80000000u));
        const __m256i subpix_mask8 = _mm256_set1_epi32(subpix_mask_i);
        const __m256i cull_flip8 = _mm256_set1_epi32(b1 > 0 ? (int)0x80000000u : 0);
        const __m256i disable_near8 = _mm256_set1_epi32(b2 > 0 ? -1 : 0);
        const __m256i all_ones8 = _mm256_set1_epi32(-1);

        for (; ti + 8u < aligned_tris; ti += 8u) {
            const uint8_t* tp = ls + r3 + ti * 8u;
            uint64_t raw_tri[8];
            memcpy(raw_tri, tp, 64);

            uint32_t idx0[8], idx1[8], idx2[8];
            uint32_t max_i = 0;
            for (int k = 0; k < 8; k++) {
                const uint8_t* q = (const uint8_t*)&raw_tri[k];
                const uint32_t a = ((uint32_t)q[0] << 8) | q[1];
                const uint32_t b = ((uint32_t)q[2] << 8) | q[3];
                const uint32_t c = ((uint32_t)q[4] << 8) | q[5];
                idx0[k] = a; idx1[k] = b; idx2[k] = c;
                max_i |= a | b | c;
            }
            if (__builtin_expect(max_i >= aligned_verts, 0)) break;

#define TRANSPOSE8(arr, X, Y, LT, GT) do { \
            const __m256 g04 = _mm256_castsi256_ps(_mm256_set_m128i(t_proj[arr[4]], t_proj[arr[0]])); \
            const __m256 g15 = _mm256_castsi256_ps(_mm256_set_m128i(t_proj[arr[5]], t_proj[arr[1]])); \
            const __m256 g26 = _mm256_castsi256_ps(_mm256_set_m128i(t_proj[arr[6]], t_proj[arr[2]])); \
            const __m256 g37 = _mm256_castsi256_ps(_mm256_set_m128i(t_proj[arr[7]], t_proj[arr[3]])); \
            const __m256 u0 = _mm256_unpacklo_ps(g04, g15); \
            const __m256 u1 = _mm256_unpacklo_ps(g26, g37); \
            const __m256 u2 = _mm256_unpackhi_ps(g04, g15); \
            const __m256 u3 = _mm256_unpackhi_ps(g26, g37); \
            X  = _mm256_shuffle_ps(u0, u1, _MM_SHUFFLE(1, 0, 1, 0)); \
            Y  = _mm256_shuffle_ps(u0, u1, _MM_SHUFFLE(3, 2, 3, 2)); \
            LT = _mm256_castps_si256(_mm256_shuffle_ps(u2, u3, _MM_SHUFFLE(1, 0, 1, 0))); \
            GT = _mm256_castps_si256(_mm256_shuffle_ps(u2, u3, _MM_SHUFFLE(3, 2, 3, 2))); \
        } while (0)
            __m256 x0, y0, x1, y1, x2, y2;
            __m256i lt0, gt0, lt1, gt1, lt2, gt2;
            TRANSPOSE8(idx0, x0, y0, lt0, gt0);
            TRANSPOSE8(idx1, x1, y1, lt1, gt1);
            TRANSPOSE8(idx2, x2, y2, lt2, gt2);
#undef TRANSPOSE8

            const __m256 m01x = _mm256_cmp_ps(x0, x1, _CMP_GT_OQ);
            const __m256 xmin01 = _mm256_blendv_ps(x0, x1, m01x);
            const __m256 xmax01 = _mm256_blendv_ps(x1, x0, m01x);
            const __m256 xmin = _mm256_blendv_ps(x2, xmin01, _mm256_cmp_ps(x2, xmin01, _CMP_GT_OQ));
            const __m256 xmax = _mm256_blendv_ps(xmax01, x2, _mm256_cmp_ps(x2, xmax01, _CMP_GT_OQ));

            const __m256 m01y = _mm256_cmp_ps(y0, y1, _CMP_GT_OQ);
            const __m256 ymin01 = _mm256_blendv_ps(y0, y1, m01y);
            const __m256 ymax01 = _mm256_blendv_ps(y1, y0, m01y);
            const __m256 ymin = _mm256_blendv_ps(y2, ymin01, _mm256_cmp_ps(y2, ymin01, _CMP_GT_OQ));
            const __m256 ymax = _mm256_blendv_ps(ymax01, y2, _mm256_cmp_ps(y2, ymax01, _CMP_GT_OQ));

            const __m256i gt_w = _mm256_castps_si256(_mm256_cmp_ps(xmin, vp_w8, _CMP_GT_OQ));
            const __m256i gt_h = _mm256_castps_si256(_mm256_cmp_ps(ymin, vp_h8, _CMP_GT_OQ));
            const __m256 xmax_p = _mm256_add_ps(xmax, c_1_32_8);
            const __m256 ymax_p = _mm256_add_ps(ymax, c_1_32_8);

            const __m256 dx10 = _mm256_sub_ps(x1, x0);
            const __m256 dx20 = _mm256_sub_ps(x2, x0);
            const __m256 dy10 = _mm256_sub_ps(y1, y0);
            const __m256 dy20 = _mm256_sub_ps(y2, y0);
            const __m256 perim = _mm256_add_ps(
                _mm256_add_ps(_mm256_andnot_ps(sign8_f, dx10), _mm256_andnot_ps(sign8_f, dx20)),
                _mm256_add_ps(_mm256_andnot_ps(sign8_f, dy10), _mm256_andnot_ps(sign8_f, dy20)));
            const __m256 eps = _mm256_fmadd_ps(perim, c_2m23_8, c_2m46_8);
            const __m256 det = _mm256_fmadd_ps(dx20, dy10, _mm256_fnmadd_ps(dy20, dx10, eps));

            const __m256i degen = _mm256_cmpeq_epi32(_mm256_castps_si256(det), _mm256_castps_si256(eps));
            __m256i degen_sub = degen;
            if (no_subpix < 2) {
                const __m256i q_xmin = soa_cflts256_172(xmin);
                const __m256i q_xmax = _mm256_and_si256(soa_cflts256_172(xmax_p), subpix_mask8);
                const __m256i q_ymin = soa_cflts256_172(ymin);
                const __m256i q_ymax = _mm256_and_si256(soa_cflts256_172(ymax_p), subpix_mask8);
                const __m256i sub_ok = _mm256_and_si256(_mm256_sub_epi32(q_xmin, q_xmax),
                                                        _mm256_sub_epi32(q_ymin, q_ymax));
                degen_sub = _mm256_or_si256(degen, _mm256_andnot_si256(sub_ok, all_ones8));
            }
            __m256i bf = disable_bf ? _mm256_setzero_si256() : _mm256_xor_si256(_mm256_castps_si256(det), cull_flip8);

            const __m256i all_gt = _mm256_and_si256(_mm256_and_si256(gt0, gt1), gt2);
            const __m256i lt0_m = _mm256_andnot_si256(disable_near8, lt0);
            const __m256i lt1_m = _mm256_andnot_si256(disable_near8, lt1);
            const __m256i lt2_m = _mm256_andnot_si256(disable_near8, lt2);
            const __m256i all_lt = _mm256_and_si256(_mm256_and_si256(lt0_m, lt1_m), lt2_m);
            const __m256i any_lt = _mm256_or_si256(_mm256_or_si256(lt0_m, lt1_m), lt2_m);
            bf = _mm256_andnot_si256(_mm256_andnot_si256(all_lt, any_lt), bf);

            const __m256i culled = _mm256_or_si256(
                _mm256_or_si256(_mm256_or_si256(_mm256_castps_si256(xmax_p), _mm256_castps_si256(ymax_p)),
                                _mm256_or_si256(gt_w, gt_h)),
                _mm256_or_si256(_mm256_or_si256(degen_sub, bf),
                                _mm256_or_si256(all_lt, all_gt)));

            uint32_t keep = (uint32_t)(~_mm256_movemask_ps(_mm256_castsi256_ps(culled))) & 0xFFu;
            while (keep) {
                const int k = __builtin_ctz(keep);
                keep &= keep - 1u;
                memcpy(ls + r3 + out_bytes, &raw_tri[k], 8);
                if ((out_bytes & 8u) == 0) tail_prev_lo = raw_tri[k];
                out_bytes += 8u;
            }
        }
    }
#endif
    for (; ti < aligned_tris; ti += 4u) {
        const uint8_t* tp = ls + r3 + ti * 8u;
        uint64_t raw_tri[4];
        memcpy(raw_tri, tp, 32);

        uint32_t idx0[4], idx1[4], idx2[4];
        uint32_t max_i = 0;
        for (int k = 0; k < 4; k++) {
            const uint8_t* q = (const uint8_t*)&raw_tri[k];
            const uint32_t a = ((uint32_t)q[0] << 8) | q[1];
            const uint32_t b = ((uint32_t)q[2] << 8) | q[3];
            const uint32_t c = ((uint32_t)q[4] << 8) | q[5];
            idx0[k] = a; idx1[k] = b; idx2[k] = c;
            max_i |= a | b | c;
        }

        /* Fast path when all 12 indices are within t_proj[0..aligned_verts). */
        const int in_bounds = (max_i < aligned_verts) ||
            (idx0[0] < aligned_verts && idx0[1] < aligned_verts && idx0[2] < aligned_verts && idx0[3] < aligned_verts &&
             idx1[0] < aligned_verts && idx1[1] < aligned_verts && idx1[2] < aligned_verts && idx1[3] < aligned_verts &&
             idx2[0] < aligned_verts && idx2[1] < aligned_verts && idx2[2] < aligned_verts && idx2[3] < aligned_verts);

        u128 x0, y0, x1, y1, x2, y2;
        __m128i lt0, gt0, lt1, gt1, lt2, gt2;
#define TRANSPOSE4(g0, g1, g2, g3, X, Y, LT, GT) do { \
        const __m128 u0 = _mm_unpacklo_ps(_mm_castsi128_ps(g0), _mm_castsi128_ps(g1)); \
        const __m128 u1 = _mm_unpacklo_ps(_mm_castsi128_ps(g2), _mm_castsi128_ps(g3)); \
        const __m128 u2 = _mm_unpackhi_ps(_mm_castsi128_ps(g0), _mm_castsi128_ps(g1)); \
        const __m128 u3 = _mm_unpackhi_ps(_mm_castsi128_ps(g2), _mm_castsi128_ps(g3)); \
        X  = soa_fu(_mm_movelh_ps(u0, u1)); \
        Y  = soa_fu(_mm_movehl_ps(u1, u0)); \
        LT = _mm_castps_si128(_mm_movelh_ps(u2, u3)); \
        GT = _mm_castps_si128(_mm_movehl_ps(u3, u2)); \
    } while (0)
        if (__builtin_expect(in_bounds, 1)) {
            TRANSPOSE4(t_proj[idx0[0]], t_proj[idx0[1]], t_proj[idx0[2]], t_proj[idx0[3]], x0, y0, lt0, gt0);
            TRANSPOSE4(t_proj[idx1[0]], t_proj[idx1[1]], t_proj[idx1[2]], t_proj[idx1[3]], x1, y1, lt1, gt1);
            TRANSPOSE4(t_proj[idx2[0]], t_proj[idx2[1]], t_proj[idx2[2]], t_proj[idx2[3]], x2, y2, lt2, gt2);
        } else {
#define GATHER_SAFE(arr, X, Y, LT, GT) do { \
            const __m128i g0 = (arr[0] < aligned_verts) ? t_proj[arr[0]] : _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(ls + ((r8 + (arr[0] << 4)) & (SPU_LS_MASK & ~0xFu)))), bswap); \
            const __m128i g1 = (arr[1] < aligned_verts) ? t_proj[arr[1]] : _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(ls + ((r8 + (arr[1] << 4)) & (SPU_LS_MASK & ~0xFu)))), bswap); \
            const __m128i g2 = (arr[2] < aligned_verts) ? t_proj[arr[2]] : _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(ls + ((r8 + (arr[2] << 4)) & (SPU_LS_MASK & ~0xFu)))), bswap); \
            const __m128i g3 = (arr[3] < aligned_verts) ? t_proj[arr[3]] : _mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(ls + ((r8 + (arr[3] << 4)) & (SPU_LS_MASK & ~0xFu)))), bswap); \
            TRANSPOSE4(g0, g1, g2, g3, X, Y, LT, GT); \
        } while (0)
            GATHER_SAFE(idx0, x0, y0, lt0, gt0);
            GATHER_SAFE(idx1, x1, y1, lt1, gt1);
            GATHER_SAFE(idx2, x2, y2, lt2, gt2);
#undef GATHER_SAFE
        }
#undef TRANSPOSE4

        /* Min/Max X and Y (matching exact fcgt/selb order of 0xD540: sr51=v1, sr54=v0, sr52=v2). */
        u128 xmin, xmax, ymin, ymax, gt_w, gt_h;
        if (__builtin_expect(fast_cmp && in_bounds, 1)) {
            const __m128 fx0v = soa_ps(x0), fx1v = soa_ps(x1), fx2v = soa_ps(x2);
            const __m128 m01x = _mm_cmpgt_ps(fx0v, fx1v);
            const __m128 xmin01 = _mm_blendv_ps(fx0v, fx1v, m01x);
            const __m128 xmax01 = _mm_blendv_ps(fx1v, fx0v, m01x);
            xmin = soa_fu(_mm_blendv_ps(fx2v, xmin01, _mm_cmpgt_ps(fx2v, xmin01)));
            xmax = soa_fu(_mm_blendv_ps(xmax01, fx2v, _mm_cmpgt_ps(fx2v, xmax01)));

            const __m128 fy0v = soa_ps(y0), fy1v = soa_ps(y1), fy2v = soa_ps(y2);
            const __m128 m01y = _mm_cmpgt_ps(fy0v, fy1v);
            const __m128 ymin01 = _mm_blendv_ps(fy0v, fy1v, m01y);
            const __m128 ymax01 = _mm_blendv_ps(fy1v, fy0v, m01y);
            ymin = soa_fu(_mm_blendv_ps(fy2v, ymin01, _mm_cmpgt_ps(fy2v, ymin01)));
            ymax = soa_fu(_mm_blendv_ps(ymax01, fy2v, _mm_cmpgt_ps(fy2v, ymax01)));

            gt_w = soa_fu(_mm_cmpgt_ps(soa_ps(xmin), soa_ps(vp_w)));
            gt_h = soa_fu(_mm_cmpgt_ps(soa_ps(ymin), soa_ps(vp_h)));
        } else {
            const u128 m01x = spu_fcgt(x0, x1);
            const u128 xmin01 = soa_sel(x0, x1, m01x);
            const u128 xmax01 = soa_sel(x1, x0, m01x);
            xmin = soa_sel(x2, xmin01, spu_fcgt(x2, xmin01));
            xmax = soa_sel(xmax01, x2, spu_fcgt(x2, xmax01));

            const u128 m01y = spu_fcgt(y0, y1);
            const u128 ymin01 = soa_sel(y0, y1, m01y);
            const u128 ymax01 = soa_sel(y1, y0, m01y);
            ymin = soa_sel(y2, ymin01, spu_fcgt(y2, ymin01));
            ymax = soa_sel(ymax01, y2, spu_fcgt(y2, ymax01));

            gt_w = spu_fcgt(xmin, vp_w);
            gt_h = spu_fcgt(ymin, vp_h);
        }

        const u128 xmax_p = FA(xmax, c_1_32);
        const u128 ymax_p = FA(ymax, c_1_32);

        /* Signed area / backface / zero-area epsilon (pivoted at v0: sr51=v1, sr54=v0, sr52=v2). */
        const u128 dx10 = FS(x1, x0);
        const u128 dx20 = FS(x2, x0);
        const u128 dy10 = FS(y1, y0);
        const u128 dy20 = FS(y2, y0);
        const u128 abs_dx10 = soa_u(_mm_andnot_si128(sign_bit, soa_m(dx10)));
        const u128 abs_dx20 = soa_u(_mm_andnot_si128(sign_bit, soa_m(dx20)));
        const u128 abs_dy10 = soa_u(_mm_andnot_si128(sign_bit, soa_m(dy10)));
        const u128 abs_dy20 = soa_u(_mm_andnot_si128(sign_bit, soa_m(dy20)));
        const u128 perim = FA(FA(abs_dx10, abs_dx20), FA(abs_dy10, abs_dy20));
        const u128 eps = FMA(perim, c_2m23, c_2m46);
        const u128 det = FMA(dx20, dy10, FNMS(dy20, dx10, eps));

        const __m128i degen = _mm_cmpeq_epi32(soa_m(det), soa_m(eps));
        __m128i degen_sub = degen;
        if (no_subpix < 2) {
            /* Subpixel cull via paired AVX2 cflts(..., 172). */
            const __m256i q_x = soa_cflts256_172(_mm256_set_m128(soa_ps(xmax_p), soa_ps(xmin)));
            const __m256i q_y = soa_cflts256_172(_mm256_set_m128(soa_ps(ymax_p), soa_ps(ymin)));
            const __m128i q_xmin = _mm256_castsi256_si128(q_x);
            const __m128i q_xmax = _mm_and_si128(_mm256_extracti128_si256(q_x, 1), subpix_mask_v);
            const __m128i q_ymin = _mm256_castsi256_si128(q_y);
            const __m128i q_ymax = _mm_and_si128(_mm256_extracti128_si256(q_y, 1), subpix_mask_v);
            const __m128i sub_ok = _mm_and_si128(_mm_sub_epi32(q_xmin, q_xmax),
                                                 _mm_sub_epi32(q_ymin, q_ymax));
            degen_sub = _mm_or_si128(degen, _mm_andnot_si128(sub_ok, _mm_set1_epi32(-1)));
        }
        __m128i bf = disable_bf ? _mm_setzero_si128() : _mm_xor_si128(soa_m(det), cull_flip_v);

        /* Near/far frustum + partial-near guard (suppresses backface only). */
        const __m128i all_gt = _mm_and_si128(_mm_and_si128(gt0, gt1), gt2);
        const __m128i lt0_m = _mm_andnot_si128(disable_near_v, lt0);
        const __m128i lt1_m = _mm_andnot_si128(disable_near_v, lt1);
        const __m128i lt2_m = _mm_andnot_si128(disable_near_v, lt2);
        const __m128i all_lt = _mm_and_si128(_mm_and_si128(lt0_m, lt1_m), lt2_m);
        const __m128i any_lt = _mm_or_si128(_mm_or_si128(lt0_m, lt1_m), lt2_m);
        const __m128i partial_near = _mm_andnot_si128(all_lt, any_lt);
        bf = _mm_andnot_si128(partial_near, bf);

        const __m128i culled = _mm_or_si128(
            _mm_or_si128(_mm_or_si128(soa_m(xmax_p), soa_m(ymax_p)),
                         _mm_or_si128(soa_m(gt_w), soa_m(gt_h))),
            _mm_or_si128(_mm_or_si128(degen_sub, bf),
                         _mm_or_si128(all_lt, all_gt)));

        int valid = 0xF;
        if (ti + 4u > num_tris) valid = (1 << (num_tris - ti)) - 1;
        const int keep = (~_mm_movemask_ps(_mm_castsi128_ps(culled))) & valid;

        /* Compact surviving triangles; also track the exact 16-byte word written
         * by the lifted pipeline on the final batch so even dead bytes past
         * out_tris*8 match 100% byte-for-byte. */
        if (ti + 4u < aligned_tris) {
            for (int k = 0; k < 4; k++) {
                if (keep & (1 << k)) {
                    memcpy(ls + r3 + out_bytes, &raw_tri[k], 8);
                    if ((out_bytes & 8u) == 0) tail_prev_lo = raw_tri[k];
                    out_bytes += 8u;
                }
            }
        } else {
            /* Final batch: reproduce exact 16-byte aligned store behavior. */
            for (int k = 0; k < 4; k++) {
                const uint32_t a16 = r3 + (out_bytes & ~15u);
                if ((out_bytes & 8u) == 0) {
                    last_q_lo = raw_tri[k];
                    last_q_hi = tail_prev_lo;
                } else {
                    last_q_lo = tail_prev_lo;
                    last_q_hi = raw_tri[k];
                }
                memcpy(ls + a16, &last_q_lo, 8);
                memcpy(ls + a16 + 8u, &last_q_hi, 8);
                tail_prev_lo = last_q_lo;
                if (keep & (1 << k)) out_bytes += 8u;
            }
        }
    }

    /* Phase 3: Write surviving triangle count to *(be32*)(r4 + 8) (0xDA60). */
    const uint32_t out_tris = out_bytes >> 3;
    ls[r4 + 8u]  = (uint8_t)(out_tris >> 24);
    ls[r4 + 9u]  = (uint8_t)(out_tris >> 16);
    ls[r4 + 10u] = (uint8_t)(out_tris >> 8);
    ls[r4 + 11u] = (uint8_t)(out_tris);

    /* Phase 4 (0xDB58): Optional vertex compaction & index remap when r9 > 0 and out_tris > 0. */
    if ((int32_t)r9 > 0 && out_tris > 0) {
        /* Pass 1 (0xDB88): zero r8[0 .. aligned_verts*16). */
        uint8_t used[4096];
        memset(used, 0, aligned_verts);
        memset(ls + r8, 0, aligned_verts * 16u);

        /* Pass 2 (0xDC48): mark vertices referenced by surviving triangles. */
        for (uint32_t t = 0; t < out_tris; t++) {
            const uint8_t* p = ls + r3 + t * 8u;
            const uint32_t a = ((uint32_t)p[0] << 8) | p[1];
            const uint32_t b = ((uint32_t)p[2] << 8) | p[3];
            const uint32_t c = ((uint32_t)p[4] << 8) | p[5];
            if (a < aligned_verts) used[a] = 1;
            else memset(ls + ((r8 + ((a << 4) & 0xFFFFu)) & (SPU_LS_MASK & ~0xFu)), 0xFF, 16);
            if (b < aligned_verts) used[b] = 1;
            else memset(ls + ((r8 + ((b << 4) & 0xFFFFu)) & (SPU_LS_MASK & ~0xFu)), 0xFF, 16);
            if (c < aligned_verts) used[c] = 1;
            else memset(ls + ((r8 + ((c << 4) & 0xFFFFu)) & (SPU_LS_MASK & ~0xFu)), 0xFF, 16);
        }

        /* Pass 3 (0xDD48): reverse-4-block scan building r9[(v<<4)] & r8 remap. */
        uint16_t remap[4096];
        uint8_t win[16];
        /* On iter 0 of 0xDD48, sr40=splat(32) selects byte 0 of sr35 = hi byte of (aligned_verts-1)<<4. */
        memset(win, (uint8_t)(((aligned_verts - 1u) << 4) >> 8), sizeof(win));
        uint32_t out_v_bytes = 0;
        for (int32_t blk = (int32_t)aligned_verts - 4; blk >= 0; blk -= 4) {
            for (int j = 0; j < 4; j++) {
                const uint32_t v = (uint32_t)(blk + j);
                const uint32_t out_v = out_v_bytes >> 1;
                remap[v] = (uint16_t)out_v;
                /* Write 4x splatted be32(out_v) into r8[v*16]. */
                const __m128i rv = _mm_shuffle_epi8(_mm_set1_epi32((int)out_v), bswap);
                _mm_storeu_si128((__m128i*)(ls + r8 + (v << 4)), rv);
                if (used[v]) {
                    const uint16_t v16 = (uint16_t)(v << 4);
                    memmove(win, win + 2, 14);
                    win[14] = (uint8_t)(v16 >> 8);
                    win[15] = (uint8_t)(v16);
                    memcpy(ls + r9 + (out_v_bytes & ~15u), win, 16);
                    out_v_bytes += 2u;
                } else {
                    memcpy(ls + r9 + (out_v_bytes & ~15u), win, 16);
                }
            }
        }
        /* Final partial-quadword left-rotate on r9 (lines 18895-18914). */
        const uint32_t tail_q = r9 + (out_v_bytes & ~15u);
        const uint32_t rot = (16u - (out_v_bytes & 15u)) & 15u;
        if (rot) {
            uint8_t tmp[16];
            for (uint32_t i = 0; i < 16u; i++) tmp[i] = ls[tail_q + ((i + rot) & 15u)];
            memcpy(ls + tail_q, tmp, 16);
        }
        const uint32_t out_verts = out_v_bytes >> 1;
        ls[r4 + 12u] = (uint8_t)(out_verts >> 24);
        ls[r4 + 13u] = (uint8_t)(out_verts >> 16);
        ls[r4 + 14u] = (uint8_t)(out_verts >> 8);
        ls[r4 + 15u] = (uint8_t)(out_verts);

        /* Pass 4 (0xDE30): rewrite triangle indices in r3[0 .. aligned_out*8). */
        const uint32_t aligned_out = (out_tris + 3u) & ~3u;
        for (uint32_t t = 0; t < aligned_out; t++) {
            uint8_t* p = ls + r3 + t * 8u;
            const uint32_t a = ((uint32_t)p[0] << 8) | p[1];
            const uint32_t b = ((uint32_t)p[2] << 8) | p[3];
            const uint32_t c = ((uint32_t)p[4] << 8) | p[5];
            const uint32_t oa = (r8 + ((a << 4) & 0xFFFFu)) & (SPU_LS_MASK & ~0xFu);
            const uint32_t ob = (r8 + ((b << 4) & 0xFFFFu)) & (SPU_LS_MASK & ~0xFu);
            const uint32_t oc = (r8 + ((c << 4) & 0xFFFFu)) & (SPU_LS_MASK & ~0xFu);
            const uint16_t ra = (a < aligned_verts) ? remap[a] : (uint16_t)(((uint32_t)ls[oa + 2] << 8) | ls[oa + 3]);
            const uint16_t rb = (b < aligned_verts) ? remap[b] : (uint16_t)(((uint32_t)ls[ob + 2] << 8) | ls[ob + 3]);
            const uint16_t rc = (c < aligned_verts) ? remap[c] : (uint16_t)(((uint32_t)ls[oc + 2] << 8) | ls[oc + 3]);
            p[0] = (uint8_t)(ra >> 8); p[1] = (uint8_t)ra;
            p[2] = (uint8_t)(rb >> 8); p[3] = (uint8_t)rb;
            p[4] = (uint8_t)(rc >> 8); p[5] = (uint8_t)rc;
            p[6] = 0; p[7] = 0;
        }
    }
    return 1;
}
