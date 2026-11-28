/*
 * c690 Edge compressed vertex-stream unpacker (0x06D68), written from the
 * algorithm.
 *
 * Included once per float variant by c690_native_soa.c with K(), FMA, and
 * CULL_IS_APPROX defined.
 *
 * Unpacks 8 fixed-point 4-lane attributes per iteration (128 bytes/iter) from
 * two unaligned input streams (r3, r30), applying per-lane byte gather, bit
 * rotate, exponent bit-insert (selb), integer bias add, and float FMA
 * scale+offset, storing 8 quadwords at (r4,r31,r25,r35,r37,r36,r27,r39)+r40.
 *
 * Reproduces all LS stores and all 23 modified GPRs bit-for-bit across all
 * three float twins (base, ftz, approx).
 */

static inline int K(prep_shuf_mask)(u128 m, const __m128i bswap, uint32_t* out_off, __m128i* out_shuf)
{
    /* Put SPU big-endian bytes into host order so each 32-bit lane's bytes are
     * reversed (converting big-endian LS bytes directly to host u32 lanes). */
    const __m128i v = _mm_shuffle_epi8(soa_m(m), bswap);
    /* Every byte must be in [0..31]. */
    if (_mm_movemask_epi8(_mm_cmpeq_epi8(_mm_and_si128(v, _mm_set1_epi8((char)0xE0)), _mm_setzero_si128())) != 0xFFFF)
        return 0;
    /* Horizontal min/max across 16 unsigned bytes. */
    __m128i mn = _mm_min_epu8(v, _mm_srli_si128(v, 8));
    __m128i mx = _mm_max_epu8(v, _mm_srli_si128(v, 8));
    mn = _mm_min_epu8(mn, _mm_srli_si128(mn, 4));
    mx = _mm_max_epu8(mx, _mm_srli_si128(mx, 4));
    mn = _mm_min_epu8(mn, _mm_srli_si128(mn, 2));
    mx = _mm_max_epu8(mx, _mm_srli_si128(mx, 2));
    mn = _mm_min_epu8(mn, _mm_srli_si128(mn, 1));
    mx = _mm_max_epu8(mx, _mm_srli_si128(mx, 1));
    uint32_t lo = (uint32_t)(_mm_cvtsi128_si32(mn) & 0xFF);
    const uint32_t hi = (uint32_t)(_mm_cvtsi128_si32(mx) & 0xFF);
    if (hi - lo > 15u) return 0;
    if (lo > 16u) lo = 16u;
    *out_off = lo;
    /* Reverse bytes inside each 32-bit word of v (i.e. soa_m(m) directly!) and subtract lo. */
    *out_shuf = _mm_sub_epi8(soa_m(m), _mm_set1_epi8((char)lo));
    return 1;
}

static int K(unpack_6d68)(spu_context* ctx, uint8_t* ls)
{
#if !defined(__AVX2__)
    (void)ctx; (void)ls;
    return 0;
#else
    const __m128i bswap = soa_bswap();
    const u128 sr2  = ctx->gpr[2];
    const u128 sr3_init = ctx->gpr[3];
    const u128 sr10 = ctx->gpr[10];
    const u128 sr11 = ctx->gpr[11];
    const u128 sr12 = ctx->gpr[12];
    const u128 sr13 = ctx->gpr[13];
    const u128 sr14 = ctx->gpr[14];
    const u128 sr16 = ctx->gpr[16];
    const u128 sr17 = ctx->gpr[17];
    const u128 sr26 = ctx->gpr[26];
    const u128 sr29_init = ctx->gpr[29];
    const u128 sr30_init = ctx->gpr[30];
    const u128 sr40_init = ctx->gpr[40];

    /* Guard loop-control invariants. */
    if (sr14._u32[0] != 0x04050607u || sr14._u32[1] != 0x10111213u ||
        sr14._u32[2] != 0x10111213u || sr14._u32[3] != 0x10111213u)
        return 0;
    if (sr16._u32[0] != 0x00010203u || sr16._u32[1] != 0x04050607u ||
        sr16._u32[2] != 0x08090A0Bu || sr16._u32[3] != 0x0C0D0E0Fu)
        return 0;
    if (sr26._u32[0] != 0x03030303u || sr26._u32[1] != 0x03030303u ||
        sr26._u32[2] != 0x03030303u || sr26._u32[3] != 0x03030303u)
        return 0;

    const uint32_t off0 = sr40_init._u32[1];
    if ((off0 & 127u) != 0 || (int32_t)off0 > 0) return 0;
    if (off0 + 128u != sr29_init._u32[0]) return 0;
    const uint32_t iters = ((0u - off0) >> 7) + 1u;
    if (iters == 0 || iters > 2048u) return 0;

    /* Guard input address ranges stay within LS without wrap-around. */
    const uint32_t stride = sr13._u32[0];
    if (stride > 0x1000u) return 0;
    const uint32_t r3_start = sr3_init._u32[0];
    const uint32_t r30_start = sr30_init._u32[0];
    if (r3_start >= SPU_LS_SIZE || r30_start >= SPU_LS_SIZE) return 0;
    if (r3_start + (iters - 1u) * stride + 48u > SPU_LS_SIZE) return 0;
    if (r30_start + (iters - 1u) * stride + 48u > SPU_LS_SIZE) return 0;

    /* Pre-check and convert all 8 shuffle masks with SSE. */
    uint32_t m_off[8];
    __m128i m_shuf[8];
    if (!K(prep_shuf_mask)(ctx->gpr[34], bswap, &m_off[0], &m_shuf[0]) ||
        !K(prep_shuf_mask)(ctx->gpr[23], bswap, &m_off[1], &m_shuf[1]) ||
        !K(prep_shuf_mask)(ctx->gpr[7],  bswap, &m_off[2], &m_shuf[2]) ||
        !K(prep_shuf_mask)(ctx->gpr[22], bswap, &m_off[3], &m_shuf[3]) ||
        !K(prep_shuf_mask)(ctx->gpr[32], bswap, &m_off[4], &m_shuf[4]) ||
        !K(prep_shuf_mask)(ctx->gpr[9],  bswap, &m_off[5], &m_shuf[5]) ||
        !K(prep_shuf_mask)(ctx->gpr[21], bswap, &m_off[6], &m_shuf[6]) ||
        !K(prep_shuf_mask)(ctx->gpr[33], bswap, &m_off[7], &m_shuf[7]))
        return 0;

    /* Check contiguous 128-byte output layout: d_4 + {0,16,32,48,64,80,96,112}. */
    const uint32_t d_4  = ctx->gpr[4]._u32[0];
    const uint32_t d_31 = ctx->gpr[31]._u32[0];
    const uint32_t d_25 = ctx->gpr[25]._u32[0];
    const uint32_t d_35 = ctx->gpr[35]._u32[0];
    const uint32_t d_37 = ctx->gpr[37]._u32[0];
    const uint32_t d_36 = ctx->gpr[36]._u32[0];
    const uint32_t d_27 = ctx->gpr[27]._u32[0];
    const uint32_t d_39 = ctx->gpr[39]._u32[0];
    const uint32_t dst_start = d_4 + off0;
    const int contig_dst = ((d_4 & 0xFu) == 0 &&
                            d_31 == d_4 + 0x10u && d_25 == d_4 + 0x20u && d_35 == d_4 + 0x30u &&
                            d_37 == d_4 + 0x40u && d_36 == d_4 + 0x50u && d_27 == d_4 + 0x60u &&
                            d_39 == d_4 + 0x70u &&
                            dst_start < SPU_LS_SIZE && d_4 + 0x80u <= SPU_LS_SIZE &&
                            dst_start <= d_4);

    /* Pack 256-bit shuffle masks and rotation counts. */
    const __m256i sh_a0 = _mm256_set_m128i(m_shuf[1], m_shuf[0]); /* (23, 34) */
    const __m256i sh_a1 = _mm256_set_m128i(m_shuf[3], m_shuf[2]); /* (22, 7)  */
    const __m256i sh_b0 = _mm256_set_m128i(m_shuf[5], m_shuf[4]); /* (9,  32) */
    const __m256i sh_b1 = _mm256_set_m128i(m_shuf[7], m_shuf[6]); /* (33, 21) -> (v_42, v_38) */

    const __m256i c31 = _mm256_set1_epi32(31);
    const __m256i c32 = _mm256_set1_epi32(32);
    const __m256i rl_a0 = _mm256_and_si256(_mm256_set_m128i(soa_m(ctx->gpr[20]), soa_m(ctx->gpr[15])), c31);
    const __m256i rr_a0 = _mm256_sub_epi32(c32, rl_a0);
    const __m256i rl_a1 = _mm256_and_si256(_mm256_set_m128i(soa_m(ctx->gpr[6]),  soa_m(ctx->gpr[19])), c31);
    const __m256i rr_a1 = _mm256_sub_epi32(c32, rl_a1);
    const __m256i rl_b0 = _mm256_and_si256(_mm256_set_m128i(soa_m(ctx->gpr[24]), soa_m(ctx->gpr[18])), c31);
    const __m256i rr_b0 = _mm256_sub_epi32(c32, rl_b0);
    const __m256i rl_b1 = _mm256_and_si256(_mm256_set_m128i(soa_m(ctx->gpr[8]),  soa_m(ctx->gpr[28])), c31);
    const __m256i rr_b1 = _mm256_sub_epi32(c32, rl_b1);

    const __m128i m17 = soa_m(sr17);
    const __m256i m17_8   = _mm256_broadcastsi128_si256(m17);
    const __m256i sr2_8   = _mm256_broadcastsi128_si256(_mm_and_si128(soa_m(sr2), m17));
    const __m256i m10_8   = _mm256_broadcastsi128_si256(soa_m(sr10));
    const __m256i bswap_8 = _mm256_broadcastsi128_si256(bswap);
#if CULL_IS_APPROX
    const __m256 sr11_8 = _mm256_set_m128(soa_ps(sr11), soa_ps(sr11));
    const __m256 sr12_8 = _mm256_set_m128(soa_ps(sr12), soa_ps(sr12));
#endif

    /* Initial Group A 32-byte window from ctx->gpr[41] || ctx->gpr[44] in BE. */
    uint8_t init_a[32];
    _mm_storeu_si128((__m128i*)(init_a + 0),  _mm_shuffle_epi8(soa_m(ctx->gpr[41]), bswap));
    _mm_storeu_si128((__m128i*)(init_a + 16), _mm_shuffle_epi8(soa_m(ctx->gpr[44]), bswap));

    __m256i pb0 = _mm256_set_m128i(soa_m(ctx->gpr[43]), soa_m(ctx->gpr[45])); /* (v_43, v_45) */
    __m256i pb1 = _mm256_set_m128i(soa_m(ctx->gpr[42]), soa_m(ctx->gpr[38])); /* (v_42, v_38) */

    const uint8_t* ptr_a = init_a;
    const uint8_t* ptr_b = ls + r3_start;
    const uint8_t* next_a = ls + r30_start;
    uint8_t* dst = ls + dst_start;
    uint32_t off = off0;

    const uint32_t o0 = m_off[0], o1 = m_off[1], o2 = m_off[2], o3 = m_off[3];
    const uint32_t o4 = m_off[4], o5 = m_off[5], o6 = m_off[6], o7 = m_off[7];

#if CULL_IS_APPROX
#define DO_FMA8(S) _mm256_castps_si256(_mm256_fmadd_ps(_mm256_castsi256_ps(S), sr11_8, sr12_8))
#else
#define DO_FMA8(S) _mm256_set_m128i( \
    soa_m(FMA(soa_u(_mm256_extracti128_si256((S), 1)), sr11, sr12)), \
    soa_m(FMA(soa_u(_mm256_castsi256_si128(S)), sr11, sr12)))
#endif

    /* Hot loop for all iterations except the final one (branch-free). */
    if (__builtin_expect(contig_dst, 1)) {
        for (uint32_t it = 0; it + 1u < iters; it++) {
            const __m256i pa0 = _mm256_shuffle_epi8(_mm256_set_m128i(
                _mm_loadu_si128((const __m128i*)(ptr_a + o1)),
                _mm_loadu_si128((const __m128i*)(ptr_a + o0))), sh_a0);
            const __m256i pa1 = _mm256_shuffle_epi8(_mm256_set_m128i(
                _mm_loadu_si128((const __m128i*)(ptr_a + o3)),
                _mm_loadu_si128((const __m128i*)(ptr_a + o2))), sh_a1);

            const __m256i ra0 = _mm256_or_si256(_mm256_sllv_epi32(pa0, rl_a0), _mm256_srlv_epi32(pa0, rr_a0));
            const __m256i ra1 = _mm256_or_si256(_mm256_sllv_epi32(pa1, rl_a1), _mm256_srlv_epi32(pa1, rr_a1));
            const __m256i sa0 = _mm256_add_epi32(_mm256_or_si256(_mm256_andnot_si256(m17_8, ra0), sr2_8), m10_8);
            const __m256i sa1 = _mm256_add_epi32(_mm256_or_si256(_mm256_andnot_si256(m17_8, ra1), sr2_8), m10_8);
            const __m256i sb0 = _mm256_add_epi32(_mm256_or_si256(_mm256_andnot_si256(m17_8, pb0), sr2_8), m10_8);
            const __m256i sb1 = _mm256_add_epi32(_mm256_or_si256(_mm256_andnot_si256(m17_8, pb1), sr2_8), m10_8);

            _mm256_storeu_si256((__m256i*)(dst + 0x00), _mm256_shuffle_epi8(DO_FMA8(sb0), bswap_8));
            _mm256_storeu_si256((__m256i*)(dst + 0x20), _mm256_shuffle_epi8(DO_FMA8(sb1), bswap_8));
            _mm256_storeu_si256((__m256i*)(dst + 0x40), _mm256_shuffle_epi8(DO_FMA8(sa0), bswap_8));
            _mm256_storeu_si256((__m256i*)(dst + 0x60), _mm256_shuffle_epi8(DO_FMA8(sa1), bswap_8));

            const __m256i nb0 = _mm256_shuffle_epi8(_mm256_set_m128i(
                _mm_loadu_si128((const __m128i*)(ptr_b + o5)),
                _mm_loadu_si128((const __m128i*)(ptr_b + o4))), sh_b0);
            const __m256i nb1 = _mm256_shuffle_epi8(_mm256_set_m128i(
                _mm_loadu_si128((const __m128i*)(ptr_b + o7)),
                _mm_loadu_si128((const __m128i*)(ptr_b + o6))), sh_b1);
            pb0 = _mm256_or_si256(_mm256_sllv_epi32(nb0, rl_b0), _mm256_srlv_epi32(nb0, rr_b0));
            pb1 = _mm256_or_si256(_mm256_sllv_epi32(nb1, rl_b1), _mm256_srlv_epi32(nb1, rr_b1));

            ptr_a = next_a;
            next_a += stride;
            ptr_b += stride;
            dst += 128;
        }
        off = 0u;
    } else {
        for (uint32_t it = 0; it + 1u < iters; it++) {
            const __m256i pa0 = _mm256_shuffle_epi8(_mm256_set_m128i(
                _mm_loadu_si128((const __m128i*)(ptr_a + o1)),
                _mm_loadu_si128((const __m128i*)(ptr_a + o0))), sh_a0);
            const __m256i pa1 = _mm256_shuffle_epi8(_mm256_set_m128i(
                _mm_loadu_si128((const __m128i*)(ptr_a + o3)),
                _mm_loadu_si128((const __m128i*)(ptr_a + o2))), sh_a1);

            const __m256i ra0 = _mm256_or_si256(_mm256_sllv_epi32(pa0, rl_a0), _mm256_srlv_epi32(pa0, rr_a0));
            const __m256i ra1 = _mm256_or_si256(_mm256_sllv_epi32(pa1, rl_a1), _mm256_srlv_epi32(pa1, rr_a1));
            const __m256i sa0 = _mm256_add_epi32(_mm256_or_si256(_mm256_andnot_si256(m17_8, ra0), sr2_8), m10_8);
            const __m256i sa1 = _mm256_add_epi32(_mm256_or_si256(_mm256_andnot_si256(m17_8, ra1), sr2_8), m10_8);
            const __m256i sb0 = _mm256_add_epi32(_mm256_or_si256(_mm256_andnot_si256(m17_8, pb0), sr2_8), m10_8);
            const __m256i sb1 = _mm256_add_epi32(_mm256_or_si256(_mm256_andnot_si256(m17_8, pb1), sr2_8), m10_8);

            const __m256i ba0 = _mm256_shuffle_epi8(DO_FMA8(sa0), bswap_8);
            const __m256i ba1 = _mm256_shuffle_epi8(DO_FMA8(sa1), bswap_8);
            const __m256i bb0 = _mm256_shuffle_epi8(DO_FMA8(sb0), bswap_8);
            const __m256i bb1 = _mm256_shuffle_epi8(DO_FMA8(sb1), bswap_8);

            _mm_storeu_si128((__m128i*)(ls + ((d_4  + off) & (SPU_LS_MASK & ~0xFu))), _mm256_castsi256_si128(bb0));
            _mm_storeu_si128((__m128i*)(ls + ((d_31 + off) & (SPU_LS_MASK & ~0xFu))), _mm256_extracti128_si256(bb0, 1));
            _mm_storeu_si128((__m128i*)(ls + ((d_25 + off) & (SPU_LS_MASK & ~0xFu))), _mm256_castsi256_si128(bb1));
            _mm_storeu_si128((__m128i*)(ls + ((d_35 + off) & (SPU_LS_MASK & ~0xFu))), _mm256_extracti128_si256(bb1, 1));
            _mm_storeu_si128((__m128i*)(ls + ((d_37 + off) & (SPU_LS_MASK & ~0xFu))), _mm256_castsi256_si128(ba0));
            _mm_storeu_si128((__m128i*)(ls + ((d_36 + off) & (SPU_LS_MASK & ~0xFu))), _mm256_extracti128_si256(ba0, 1));
            _mm_storeu_si128((__m128i*)(ls + ((d_27 + off) & (SPU_LS_MASK & ~0xFu))), _mm256_castsi256_si128(ba1));
            _mm_storeu_si128((__m128i*)(ls + ((d_39 + off) & (SPU_LS_MASK & ~0xFu))), _mm256_extracti128_si256(ba1, 1));

            const __m256i nb0 = _mm256_shuffle_epi8(_mm256_set_m128i(
                _mm_loadu_si128((const __m128i*)(ptr_b + o5)),
                _mm_loadu_si128((const __m128i*)(ptr_b + o4))), sh_b0);
            const __m256i nb1 = _mm256_shuffle_epi8(_mm256_set_m128i(
                _mm_loadu_si128((const __m128i*)(ptr_b + o7)),
                _mm_loadu_si128((const __m128i*)(ptr_b + o6))), sh_b1);
            pb0 = _mm256_or_si256(_mm256_sllv_epi32(nb0, rl_b0), _mm256_srlv_epi32(nb0, rr_b0));
            pb1 = _mm256_or_si256(_mm256_sllv_epi32(nb1, rl_b1), _mm256_srlv_epi32(nb1, rr_b1));

            ptr_a = next_a;
            next_a += stride;
            ptr_b += stride;
            off += 128u;
        }
    }

    /* Final iteration (off == 0) + exact 23-GPR writeback. */
    {
        const __m256i pa0 = _mm256_shuffle_epi8(_mm256_set_m128i(
            _mm_loadu_si128((const __m128i*)(ptr_a + o1)),
            _mm_loadu_si128((const __m128i*)(ptr_a + o0))), sh_a0);
        const __m256i pa1 = _mm256_shuffle_epi8(_mm256_set_m128i(
            _mm_loadu_si128((const __m128i*)(ptr_a + o3)),
            _mm_loadu_si128((const __m128i*)(ptr_a + o2))), sh_a1);

        const __m256i ra0 = _mm256_or_si256(_mm256_sllv_epi32(pa0, rl_a0), _mm256_srlv_epi32(pa0, rr_a0));
        const __m256i ra1 = _mm256_or_si256(_mm256_sllv_epi32(pa1, rl_a1), _mm256_srlv_epi32(pa1, rr_a1));
        const __m256i sa0 = _mm256_add_epi32(_mm256_or_si256(_mm256_andnot_si256(m17_8, ra0), sr2_8), m10_8);
        const __m256i sa1 = _mm256_add_epi32(_mm256_or_si256(_mm256_andnot_si256(m17_8, ra1), sr2_8), m10_8);
        const __m256i sb0 = _mm256_add_epi32(_mm256_or_si256(_mm256_andnot_si256(m17_8, pb0), sr2_8), m10_8);
        const __m256i sb1 = _mm256_add_epi32(_mm256_or_si256(_mm256_andnot_si256(m17_8, pb1), sr2_8), m10_8);

        const __m256i fa0 = DO_FMA8(sa0);
        const __m256i fa1 = DO_FMA8(sa1);
        const __m256i fb0 = DO_FMA8(sb0);
        const __m256i fb1 = DO_FMA8(sb1);

        const __m256i ba0 = _mm256_shuffle_epi8(fa0, bswap_8);
        const __m256i ba1 = _mm256_shuffle_epi8(fa1, bswap_8);
        const __m256i bb0 = _mm256_shuffle_epi8(fb0, bswap_8);
        const __m256i bb1 = _mm256_shuffle_epi8(fb1, bswap_8);

        if (__builtin_expect(contig_dst, 1)) {
            _mm256_storeu_si256((__m256i*)(dst + 0x00), bb0);
            _mm256_storeu_si256((__m256i*)(dst + 0x20), bb1);
            _mm256_storeu_si256((__m256i*)(dst + 0x40), ba0);
            _mm256_storeu_si256((__m256i*)(dst + 0x60), ba1);
        } else {
            _mm_storeu_si128((__m128i*)(ls + ((d_4  + off) & (SPU_LS_MASK & ~0xFu))), _mm256_castsi256_si128(bb0));
            _mm_storeu_si128((__m128i*)(ls + ((d_31 + off) & (SPU_LS_MASK & ~0xFu))), _mm256_extracti128_si256(bb0, 1));
            _mm_storeu_si128((__m128i*)(ls + ((d_25 + off) & (SPU_LS_MASK & ~0xFu))), _mm256_castsi256_si128(bb1));
            _mm_storeu_si128((__m128i*)(ls + ((d_35 + off) & (SPU_LS_MASK & ~0xFu))), _mm256_extracti128_si256(bb1, 1));
            _mm_storeu_si128((__m128i*)(ls + ((d_37 + off) & (SPU_LS_MASK & ~0xFu))), _mm256_castsi256_si128(ba0));
            _mm_storeu_si128((__m128i*)(ls + ((d_36 + off) & (SPU_LS_MASK & ~0xFu))), _mm256_extracti128_si256(ba0, 1));
            _mm_storeu_si128((__m128i*)(ls + ((d_27 + off) & (SPU_LS_MASK & ~0xFu))), _mm256_castsi256_si128(ba1));
            _mm_storeu_si128((__m128i*)(ls + ((d_39 + off) & (SPU_LS_MASK & ~0xFu))), _mm256_extracti128_si256(ba1, 1));
        }

        const __m256i nb0 = _mm256_shuffle_epi8(_mm256_set_m128i(
            _mm_loadu_si128((const __m128i*)(ptr_b + o5)),
            _mm_loadu_si128((const __m128i*)(ptr_b + o4))), sh_b0);
        const __m256i nb1 = _mm256_shuffle_epi8(_mm256_set_m128i(
            _mm_loadu_si128((const __m128i*)(ptr_b + o7)),
            _mm_loadu_si128((const __m128i*)(ptr_b + o6))), sh_b1);
        pb0 = _mm256_or_si256(_mm256_sllv_epi32(nb0, rl_b0), _mm256_srlv_epi32(nb0, rr_b0));
        pb1 = _mm256_or_si256(_mm256_sllv_epi32(nb1, rl_b1), _mm256_srlv_epi32(nb1, rr_b1));

        const __m128i v_iters = _mm_set1_epi32((int)iters);
        const __m128i step_tot = _mm_mullo_epi32(soa_m(sr13), v_iters);
        ctx->gpr[3]  = soa_u(_mm_add_epi32(soa_m(sr3_init),  step_tot));
        ctx->gpr[29] = soa_u(_mm_add_epi32(soa_m(sr29_init), _mm_set1_epi32((int)(iters * 128u))));
        ctx->gpr[30] = soa_u(_mm_add_epi32(soa_m(sr30_init), step_tot));
        ctx->gpr[38] = soa_u(_mm256_castsi256_si128(pb1));
        const uint32_t s29_prev = sr29_init._u32[0] + (iters - 1u) * 128u;
        ctx->gpr[40] = soa_u(_mm_setr_epi32(0, (int)s29_prev, (int)s29_prev, (int)s29_prev));
        const uint32_t last_r30 = (uint32_t)(next_a - ls);
        ctx->gpr[41] = soa_u(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(next_a + 0)),  bswap));
        ctx->gpr[42] = soa_u(_mm256_extracti128_si256(pb1, 1));
        ctx->gpr[43] = soa_u(_mm256_extracti128_si256(pb0, 1));
        ctx->gpr[44] = soa_u(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(next_a + 16)), bswap));
        ctx->gpr[45] = soa_u(_mm256_castsi256_si128(pb0));
        ctx->gpr[46] = soa_u(_mm256_castsi256_si128(nb1));
        ctx->gpr[47] = soa_u(_mm256_castsi256_si128(fb1));
        ctx->gpr[48] = soa_u(_mm256_castsi256_si128(fa1));
        ctx->gpr[49] = soa_u(_mm256_castsi256_si128(fa0));
        ctx->gpr[50] = soa_u(_mm256_extracti128_si256(fa0, 1));
        ctx->gpr[51] = soa_u(_mm256_extracti128_si256(fb0, 1));
        ctx->gpr[52] = soa_u(_mm256_extracti128_si256(fb1, 1));
        ctx->gpr[53] = soa_u(_mm_add_epi32(_mm_set1_epi8((char)(last_r30 & 15u)), soa_m(sr16)));
        ctx->gpr[54] = soa_u(_mm256_castsi256_si128(nb0));
        ctx->gpr[55] = soa_ld(ls, last_r30 & ~15u);
        ctx->gpr[56] = soa_u(_mm256_extracti128_si256(nb0, 1));
        ctx->gpr[57] = soa_u(_mm256_extracti128_si256(nb1, 1));
        ctx->gpr[58] = soa_u(_mm256_extracti128_si256(sa0, 1));
    }
#undef DO_FMA8
    return 1;
#endif
}
