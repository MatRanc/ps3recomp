/*
 * Native c690 normal/tangent regeneration (see c690_soa_kernels.inc).
 *
 * PS3RECOMP_C690_SOA (live key): 0 off, 1 native, 2 shadow (run the lifted
 * body, run the native kernel on a copy, compare the local store).
 *
 * The generated wrappers (tools/c690_ref/patch_native_soa.py) call
 * c690_soa_try(ctx, lsa, variant, body); variant is the float twin the wrapper
 * was compiled in (0 base, 1 ftz, 2 approx), so the kernel matches the lifted
 * code it replaces bit for bit in the local store. Registers r2..r79 and the
 * callee's dead stack frame are not reproduced: both are volatile in the SPU
 * ABI and the callers (0x10190) reload what they need.
 */
#include "c690_native_soa.h"
#include "spu_context.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if (defined(__FMA__) && defined(__SSSE3__)) || (defined(__aarch64__) && defined(__ARM_NEON))

#if defined(__FMA__) && defined(__SSSE3__)
#include <immintrin.h>

/* Same float path as the lifted module (see c690_native_cull.c). */
#ifndef SPU_FAST_FLOAT
#define SPU_FAST_FLOAT 1
#endif
#ifndef SPU_LIFTED_FAST_LS
#define SPU_LIFTED_FAST_LS 1
#endif
#include "spu_helpers.h"
#else
#include <arm_neon.h>
#ifndef SPU_LIFTED_FAST_LS
#define SPU_LIFTED_FAST_LS 1
#endif
#include "spu_helpers.h"
#endif

#if defined(__has_include)
#  if __has_include("ps3_live_ctl.h")
#    include "ps3_live_ctl.h"
#    define C690_SOA_HAVE_LIVE_CTL 1
#  endif
#endif

#define SOA_INL static inline __attribute__((always_inline))

#if defined(__FMA__) && defined(__SSSE3__)
SOA_INL __m128i soa_m(u128 a) { return _mm_loadu_si128((const __m128i*)a._u32); }
SOA_INL u128 soa_u(__m128i v) { u128 r; _mm_storeu_si128((__m128i*)r._u32, v); return r; }
SOA_INL u128 soa_bc(uint32_t w) { return soa_u(_mm_set1_epi32((int)w)); }
#define soa_sh(a, lane) soa_u(_mm_shuffle_epi32(soa_m(a), (lane) * 0x55))
SOA_INL u128 soa_yzx(u128 a) { return soa_u(_mm_shuffle_epi32(soa_m(a), _MM_SHUFFLE(3, 0, 2, 1))); }
SOA_INL u128 soa_zxy(u128 a) { return soa_u(_mm_shuffle_epi32(soa_m(a), _MM_SHUFFLE(3, 1, 0, 2))); }
SOA_INL u128 soa_xor(u128 a, u128 b) { return soa_u(_mm_xor_si128(soa_m(a), soa_m(b))); }
SOA_INL u128 soa_sel(u128 a, u128 b, u128 m) { return soa_u(_mm_blendv_epi8(soa_m(a), soa_m(b), soa_m(m))); }
/* xyz from v, word 3 from q. */
SOA_INL u128 soa_keep_w(u128 v, u128 q) { return soa_u(_mm_blend_epi16(soa_m(v), soa_m(q), 0xC0)); }

/* Aligned quadword in the local store, big-endian words <-> host lanes. */
SOA_INL __m128i soa_bswap(void) { return _mm_setr_epi8(3,2,1,0, 7,6,5,4, 11,10,9,8, 15,14,13,12); }
SOA_INL u128 soa_ld(const uint8_t* ls, uint32_t a)
{
    return soa_u(_mm_shuffle_epi8(_mm_loadu_si128((const __m128i*)(ls + (a & (SPU_LS_MASK & ~0xFu)))), soa_bswap()));
}
SOA_INL void soa_st(uint8_t* ls, uint32_t a, u128 v)
{
    _mm_storeu_si128((__m128i*)(ls + (a & (SPU_LS_MASK & ~0xFu))), _mm_shuffle_epi8(soa_m(v), soa_bswap()));
}
SOA_INL void soa_idx(const uint8_t* ls, uint32_t a, uint32_t ix[3])
{
    const uint8_t* p = ls + (a & (SPU_LS_MASK & ~7u));
    ix[0] = (uint32_t)p[0] << 8 | p[1];
    ix[1] = (uint32_t)p[2] << 8 | p[3];
    ix[2] = (uint32_t)p[4] << 8 | p[5];
}

SOA_INL __m256i soa_cflts256_172(__m256 x)
{
    const __m256i xi = _mm256_castps_si256(x);
    const __m256i v = _mm256_cvttps_epi32(_mm256_mul_ps(x, _mm256_set1_ps(2.0f)));
    const __m256i neg = _mm256_srai_epi32(xi, 31);
    const __m256i fix = _mm256_andnot_si256(neg, _mm256_cmpeq_epi32(v, _mm256_set1_epi32((int)0x80000000u)));
    return _mm256_xor_si256(v, fix);
}

/* The float twins' helpers, as tools/spu_ftz_twin.py emits them into the
 * generated modules (FTZ_PREAMBLE / APPROX_PREAMBLE). Keep in step with it:
 * shadow mode reports any drift. */
SOA_INL __m128 soa_ps(u128 a) { return _mm_loadu_ps((const float*)a._u32); }
SOA_INL u128 soa_fu(__m128 v) { u128 r; _mm_storeu_ps((float*)r._u32, v); return r; }
SOA_INL u128 soa_fcgt_daz(u128 a, u128 b)
{
    const __m128i exp_mask = _mm_set1_epi32(0x7F800000);
    const __m128i huge = _mm_or_si128(
        _mm_cmpeq_epi32(_mm_and_si128(soa_m(a), exp_mask), exp_mask),
        _mm_cmpeq_epi32(_mm_and_si128(soa_m(b), exp_mask), exp_mask));
    if (__builtin_expect(_mm_movemask_epi8(huge) == 0, 1))
        return soa_fu(_mm_cmpgt_ps(soa_ps(a), soa_ps(b)));
    return spu_fcgt(a, b);
}
SOA_INL u128 soa_hw(__m128 v) { return soa_fu(_mm_andnot_ps(_mm_cmpeq_ps(v, _mm_setzero_ps()), v)); }
SOA_INL u128 hw_fa(u128 a, u128 b) { return soa_hw(_mm_add_ps(soa_ps(a), soa_ps(b))); }
SOA_INL u128 hw_fs(u128 a, u128 b) { return soa_hw(_mm_sub_ps(soa_ps(a), soa_ps(b))); }
SOA_INL u128 hw_fm(u128 a, u128 b) { return soa_hw(_mm_mul_ps(soa_ps(a), soa_ps(b))); }
SOA_INL u128 hw_fma(u128 a, u128 b, u128 c)  { return soa_hw(_mm_fmadd_ps(soa_ps(a), soa_ps(b), soa_ps(c))); }
SOA_INL u128 hw_fms(u128 a, u128 b, u128 c)  { return soa_hw(_mm_fmsub_ps(soa_ps(a), soa_ps(b), soa_ps(c))); }
SOA_INL u128 hw_fnms(u128 a, u128 b, u128 c) { return soa_hw(_mm_fnmadd_ps(soa_ps(a), soa_ps(b), soa_ps(c))); }
SOA_INL u128 ap_fa(u128 a, u128 b) { return soa_fu(_mm_add_ps(soa_ps(a), soa_ps(b))); }
SOA_INL u128 ap_fs(u128 a, u128 b) { return soa_fu(_mm_sub_ps(soa_ps(a), soa_ps(b))); }
SOA_INL u128 ap_fm(u128 a, u128 b) { return soa_fu(_mm_mul_ps(soa_ps(a), soa_ps(b))); }
SOA_INL u128 ap_fma(u128 a, u128 b, u128 c)  { return soa_fu(_mm_fmadd_ps(soa_ps(a), soa_ps(b), soa_ps(c))); }
SOA_INL u128 ap_fms(u128 a, u128 b, u128 c)  { return soa_fu(_mm_fmsub_ps(soa_ps(a), soa_ps(b), soa_ps(c))); }
SOA_INL u128 ap_fnms(u128 a, u128 b, u128 c) { return soa_fu(_mm_fnmadd_ps(soa_ps(a), soa_ps(b), soa_ps(c))); }
SOA_INL __m128 ap_zsel(__m128 x, __m128 v, uint32_t bits, int keep_sign)
{
    const __m128 d = _mm_or_ps(_mm_castsi128_ps(_mm_set1_epi32((int)bits)),
                               keep_sign ? _mm_and_ps(x, _mm_set1_ps(-0.0f)) : _mm_setzero_ps());
    return _mm_blendv_ps(v, d, _mm_cmpeq_ps(x, _mm_setzero_ps()));
}
SOA_INL u128 ap_frest(u128 a)
{
    const __m128 x = soa_ps(a);
    return soa_fu(ap_zsel(x, _mm_div_ps(_mm_set1_ps(1.0f), x),
                          0x7F800000u | (spu_frest_fraction_lut[0] & 0x7FFFFFu), 1));
}
SOA_INL u128 ap_frsqest(u128 a)
{
    const __m128 x = soa_ps(a);
    const __m128 m = _mm_andnot_ps(_mm_set1_ps(-0.0f), x);
    return soa_fu(ap_zsel(x, _mm_div_ps(_mm_set1_ps(1.0f), _mm_sqrt_ps(m)),
                          0x7F800000u | (spu_frsqest_fraction_lut[0] & 0x7FFFFFu), 0));
}
SOA_INL u128 ap_fi(u128 a, u128 b)
{
    (void)a;
    const __m128i e = soa_m(b);
    const __m128i huge = _mm_cmpeq_epi32(_mm_and_si128(_mm_srli_epi32(e, 23), _mm_set1_epi32(0xFF)), _mm_set1_epi32(0xFF));
    return soa_u(_mm_andnot_si128(_mm_and_si128(huge, _mm_set1_epi32(0x3FF)), e));
}
#else /* __aarch64__ && __ARM_NEON */
SOA_INL uint32x4_t soa_m(u128 a) { return vld1q_u32(a._u32); }
SOA_INL u128 soa_u(uint32x4_t v) { u128 r; vst1q_u32(r._u32, v); return r; }
SOA_INL u128 soa_bc(uint32_t w) { return soa_u(vdupq_n_u32(w)); }
#define soa_sh(a, lane) soa_u(vdupq_laneq_u32(soa_m(a), (lane)))
SOA_INL u128 soa_yzx(u128 a)
{
    u128 r;
    r._u32[0] = a._u32[1]; r._u32[1] = a._u32[2];
    r._u32[2] = a._u32[0]; r._u32[3] = a._u32[3];
    return r;
}
SOA_INL u128 soa_zxy(u128 a)
{
    u128 r;
    r._u32[0] = a._u32[2]; r._u32[1] = a._u32[0];
    r._u32[2] = a._u32[1]; r._u32[3] = a._u32[3];
    return r;
}
SOA_INL u128 soa_xor(u128 a, u128 b) { return soa_u(veorq_u32(soa_m(a), soa_m(b))); }
SOA_INL u128 soa_sel(u128 a, u128 b, u128 m)
{
    const uint8x16_t mask = vcltzq_s8(vreinterpretq_s8_u32(soa_m(m)));
    return soa_u(vreinterpretq_u32_u8(vbslq_u8(mask, vreinterpretq_u8_u32(soa_m(b)),
                                               vreinterpretq_u8_u32(soa_m(a)))));
}
SOA_INL u128 soa_keep_w(u128 v, u128 q)
{
    return soa_u(vsetq_lane_u32(vgetq_lane_u32(soa_m(q), 3), soa_m(v), 3));
}
SOA_INL u128 soa_ld(const uint8_t* ls, uint32_t a)
{
    const uint8x16_t raw = vld1q_u8(ls + (a & (SPU_LS_MASK & ~0xFu)));
    return soa_u(vreinterpretq_u32_u8(vrev32q_u8(raw)));
}
SOA_INL void soa_st(uint8_t* ls, uint32_t a, u128 v)
{
    const uint8x16_t sw = vrev32q_u8(vreinterpretq_u8_u32(soa_m(v)));
    vst1q_u8(ls + (a & (SPU_LS_MASK & ~0xFu)), sw);
}
SOA_INL void soa_idx(const uint8_t* ls, uint32_t a, uint32_t ix[3])
{
    const uint8_t* p = ls + (a & (SPU_LS_MASK & ~7u));
    ix[0] = (uint32_t)p[0] << 8 | p[1];
    ix[1] = (uint32_t)p[2] << 8 | p[3];
    ix[2] = (uint32_t)p[4] << 8 | p[5];
}
SOA_INL float32x4_t soa_ps(u128 a) { return vld1q_f32((const float*)a._u32); }
SOA_INL u128 soa_fu(float32x4_t v) { u128 r; vst1q_f32((float*)r._u32, v); return r; }
SOA_INL u128 soa_hw(float32x4_t v) { return soa_fu(vbslq_f32(vceqzq_f32(v), vdupq_n_f32(0.0f), v)); }
SOA_INL u128 hw_fs(u128 a, u128 b) { return soa_hw(vsubq_f32(soa_ps(a), soa_ps(b))); }
SOA_INL u128 hw_fm(u128 a, u128 b) { return soa_hw(vmulq_f32(soa_ps(a), soa_ps(b))); }
SOA_INL u128 hw_fma(u128 a, u128 b, u128 c)  { return soa_hw(vfmaq_f32(soa_ps(c), soa_ps(a), soa_ps(b))); }
SOA_INL u128 hw_fms(u128 a, u128 b, u128 c)  { return soa_hw(vfmaq_f32(vnegq_f32(soa_ps(c)), soa_ps(a), soa_ps(b))); }
SOA_INL u128 hw_fnms(u128 a, u128 b, u128 c) { return soa_hw(vfmsq_f32(soa_ps(c), soa_ps(a), soa_ps(b))); }
SOA_INL u128 ap_fs(u128 a, u128 b) { return soa_fu(vsubq_f32(soa_ps(a), soa_ps(b))); }
SOA_INL u128 ap_fm(u128 a, u128 b) { return soa_fu(vmulq_f32(soa_ps(a), soa_ps(b))); }
SOA_INL u128 ap_fma(u128 a, u128 b, u128 c)  { return soa_fu(vfmaq_f32(soa_ps(c), soa_ps(a), soa_ps(b))); }
SOA_INL u128 ap_fms(u128 a, u128 b, u128 c)  { return soa_fu(vfmaq_f32(vnegq_f32(soa_ps(c)), soa_ps(a), soa_ps(b))); }
SOA_INL u128 ap_fnms(u128 a, u128 b, u128 c) { return soa_fu(vfmsq_f32(soa_ps(c), soa_ps(a), soa_ps(b))); }
SOA_INL float32x4_t ap_zsel(float32x4_t x, float32x4_t v, uint32_t bits, int keep_sign)
{
    uint32x4_t d = vdupq_n_u32(bits);
    if (keep_sign)
        d = vorrq_u32(d, vandq_u32(vreinterpretq_u32_f32(x), vdupq_n_u32(0x80000000u)));
    return vbslq_f32(vceqzq_f32(x), vreinterpretq_f32_u32(d), v);
}
SOA_INL u128 ap_frest(u128 a)
{
    const float32x4_t x = soa_ps(a);
    return soa_fu(ap_zsel(x, vdivq_f32(vdupq_n_f32(1.0f), x),
                          0x7F800000u | (spu_frest_fraction_lut[0] & 0x7FFFFFu), 1));
}
SOA_INL u128 ap_frsqest(u128 a)
{
    const float32x4_t x = soa_ps(a);
    const float32x4_t m = vabsq_f32(x);
    return soa_fu(ap_zsel(x, vdivq_f32(vdupq_n_f32(1.0f), vsqrtq_f32(m)),
                          0x7F800000u | (spu_frsqest_fraction_lut[0] & 0x7FFFFFu), 0));
}
SOA_INL u128 ap_fi(u128 a, u128 b)
{
    (void)a;
    const uint32x4_t e = soa_m(b);
    const uint32x4_t huge = vceqq_u32(vandq_u32(vshrq_n_u32(e, 23), vdupq_n_u32(0xFFu)), vdupq_n_u32(0xFFu));
    return soa_u(vbicq_u32(e, vandq_u32(huge, vdupq_n_u32(0x3FFu))));
}
#endif

/* PS3RECOMP_C690_NO_SUBPIXEL_CULL: adjust Edge's 720p pixel-center sample-grid
 * reject inside 0xD080 while keeping frustum, near/far, backface, and
 * zero-area culling intact. Eliminates pin-holes in player eyes, ears, faces,
 * and caps without the -7.6 fps cost of full cull bypass or occluder artifacts.
 *   0 = original 720p 1.0-px grid (subpix_mask = -2)
 *   1 = 2x (1440p) 0.5-px grid (subpix_mask = -1, zero extra instructions)
 *   2 = disable sub-pixel grid check entirely (for >=4K)
 * Default: 1 when PS3RECOMP_RES_SCALE > 100 (2 when >= 250), else 0. */
static int c690_no_subpixel_cull(void)
{
    static int cached = -1;
    if (__builtin_expect(cached < 0, 0)) {
        const char* e = getenv("PS3RECOMP_C690_NO_SUBPIXEL_CULL");
        if (e && *e) {
            int v = atoi(e);
            cached = (v < 0) ? 0 : (v > 2 ? 2 : v);
        } else {
            const char* rs = getenv("PS3RECOMP_RES_SCALE");
            int pct = (rs && *rs) ? atoi(rs) : 100;
            cached = (pct > 100) ? 2 : 0;
        }
    }
    return cached;
}

#define K(n) soa0_##n
#define FA spu_fa
#define FS spu_fs
#define FM spu_fm
#define FMA spu_fma
#define FMS spu_fms
#define FNMS spu_fnms
#define FRSQEST spu_frsqest
#define FREST spu_frest
#define FI spu_fi
#define CULL_HAS_DAZ 0
#define CULL_IS_APPROX 0
#define CULL_FCGT spu_fcgt
#include "c690_soa_kernels.inc"
#if defined(__FMA__) && defined(__SSSE3__)
#include "c690_cull_kernels.inc"
#include "c690_unpack_kernels.inc"
#endif
#undef K
#undef FA
#undef FS
#undef FM
#undef FMA
#undef FMS
#undef FNMS
#undef CULL_HAS_DAZ
#undef CULL_IS_APPROX
#undef CULL_FCGT

#define K(n) soa1_##n
#define FA hw_fa
#define FS hw_fs
#define FM hw_fm
#define FMA hw_fma
#define FMS hw_fms
#define FNMS hw_fnms
#define CULL_HAS_DAZ 1
#define CULL_IS_APPROX 0
#define CULL_FCGT soa_fcgt_daz
#include "c690_soa_kernels.inc"
#if defined(__FMA__) && defined(__SSSE3__)
#include "c690_cull_kernels.inc"
#include "c690_unpack_kernels.inc"
#endif
#undef K
#undef FA
#undef FS
#undef FM
#undef FMA
#undef FMS
#undef FNMS
#undef FRSQEST
#undef FREST
#undef FI
#undef CULL_HAS_DAZ
#undef CULL_IS_APPROX
#undef CULL_FCGT

#define K(n) soa2_##n
#define FA ap_fa
#define FS ap_fs
#define FM ap_fm
#define FMA ap_fma
#define FMS ap_fms
#define FNMS ap_fnms
#define FRSQEST ap_frsqest
#define FREST ap_frest
#define FI ap_fi
#define CULL_HAS_DAZ 1
#define CULL_IS_APPROX 1
#define CULL_FCGT soa_fcgt_daz
#include "c690_soa_kernels.inc"
#if defined(__FMA__) && defined(__SSSE3__)
#include "c690_cull_kernels.inc"
#include "c690_unpack_kernels.inc"
#endif
#include "c690_output_kernels.inc"

#define C690_IMAGE_ID 6

static unsigned long long s_native, s_fallback, s_shadow, s_mismatch;

int g_c690_soa_force = -1;   /* offline gates: >= 0 overrides the key */

static int soa_mode(void)
{
    static int s_env = -1;
    if (__builtin_expect(g_c690_soa_force >= 0, 0)) return g_c690_soa_force;
    if (s_env < 0) {
        const char* e = getenv("PS3RECOMP_C690_SOA");
        s_env = e ? atoi(e) : 0;
    }
#ifdef C690_SOA_HAVE_LIVE_CTL
    if (ps3_live_ctl_get) return ps3_live_ctl_get(PS3_LIVE_C690_SOA);
#endif
    return s_env;
}

static uint32_t soa_be32(const uint8_t* p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  | (uint32_t)p[3];
}
static void soa_put_be32(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);  p[3] = (uint8_t)v;
}

/* Native 0xF520 (index-run RLE expander + 0xE6B8 bump alloc): integer-only,
 * identical across all 3 float twins. */
static int soa_rle_f520(const spu_context* ctx, uint8_t* ls)
{
    const uint32_t r3 = ctx->gpr[3]._u32[0];
    if ((r3 & 3u) || r3 + 0x3B8u > SPU_LS_SIZE) return 0;
    const uint32_t old_ptr = soa_be32(ls + r3 + 0x3B0u);
    uint32_t cur = old_ptr ? old_ptr : soa_be32(ls + r3 + 0xA0u);
    const uint32_t lim = soa_be32(ls + r3 + 0xB0u);
    const uint32_t n100 = soa_be32(ls + r3 + 0x100u);
    const uint32_t alloc_sz = ((n100 << 1) + 15u) & ~15u;
    const uint32_t next_cur = cur + alloc_sz;
    /* Fall back to lifted if allocation overflows the bump limit (0xE734 trap). */
    if (next_cur < cur || next_cur > lim || cur + alloc_sz > SPU_LS_SIZE) return 0;

    const uint32_t offset = ctx->gpr[4]._u32[0] & 0xFFFFu;
    const uint32_t count = (ctx->gpr[4]._u32[1] >> 16) & 0xFFFFu;
    uint32_t src_base = 0;
    if (count) {
        src_base = (soa_be32(ls + r3 + 0x90u) + offset) & SPU_LS_MASK;
        if (src_base + count * 2u > SPU_LS_SIZE) return 0;
        /* Pre-check total output span before mutating LS so fallback is clean. */
        uint32_t check_tot = 0;
        for (uint32_t i = 0; i < count; i++)
            check_tot += ls[src_base + i * 2u + 1u] & 63u;
        if (cur + check_tot * 2u > SPU_LS_SIZE) return 0;
    }

    soa_put_be32(ls + r3 + 0xA0u, next_cur);
    soa_put_be32(ls + r3 + 0x3B0u, cur);

    uint32_t total = 0;
    if (count) {
        uint8_t* dp = ls + cur;
        for (uint32_t i = 0; i < count; i++) {
            const uint8_t* sp = ls + src_base + i * 2u;
            const uint32_t w = ((uint32_t)sp[0] << 8) | sp[1];
            const uint32_t run = w & 63u;
            total += run;
            if (!run) continue;
            uint32_t val = (w >> 2) & 16368u;
            for (uint32_t j = 0; j < run; j++) {
                dp[0] = (uint8_t)(val >> 8);
                dp[1] = (uint8_t)val;
                dp += 2;
                val = (val + 16u) & 0xFFFFu;
            }
        }
    }
    soa_put_be32(ls + r3 + 0x3B4u, total);
    const uint32_t sp = ctx->gpr[1]._u32[0] & SPU_LS_MASK;
    if (sp + 0x20u <= SPU_LS_SIZE) soa_st(ls, sp + 0x10u, ctx->gpr[0]);
    return 1;
}

/* Run the kernel for lsa on ls with ctx's argument registers. 0 = not a
 * layout the kernels cover (the caller runs the lifted body). */
static unsigned long long s_d080_nat, s_d080_fb, s_f520_nat, s_f520_fb, s_6d68_nat, s_6d68_fb;
static unsigned long long s_d080_fbr[5];

static int soa_run(const spu_context* ctx, uint8_t* ls, uint32_t lsa, int variant)
{
#define R(n) (ctx->gpr[n]._u32[0])
#define DISPATCH(call) do { switch (variant) { \
        case 0: soa0_##call; break; case 1: soa1_##call; break; \
        case 2: soa2_##call; break; default: return 0; } } while (0)
    switch (lsa) {
    case 0xFA20u:
        if (R(4) & 0xFu) return 0;
        DISPATCH(clear(ls, R(3), R(4)));
        return 1;
    case 0xFCB8u:
        if (R(4) & 0xFu) return 0;
        DISPATCH(normalize(ls, R(3), R(4)));
        return 1;
    case 0xFA58u:
        if (((R(3) | R(4)) & 0xFu) || (R(7) & 7u) || R(6) > R(5)) return 0;
        DISPATCH(normals(ls, R(3), R(4), R(5), R(6), R(7), soa_sh(ctx->gpr[8], 0)));
        return 1;
    case 0xFDA0u:
        if (((R(3) | R(4) | R(5)) & 0xFu) || (R(8) & 7u) || R(7) > R(6)) return 0;
        DISPATCH(tangents(ls, R(3), R(4), R(5), R(6), R(7), R(8), soa_sh(ctx->gpr[9], 0)));
        return 1;
#if defined(__FMA__) && defined(__SSSE3__)
    case 0xD080u: {
        int ok = 0;
        switch (variant) {
        case 0: ok = soa0_cull_d080(ls, R(3), R(4), R(5), R(6), R(7), R(8), R(9), R(10)); break;
        case 1: ok = soa1_cull_d080(ls, R(3), R(4), R(5), R(6), R(7), R(8), R(9), R(10)); break;
        case 2: ok = soa2_cull_d080(ls, R(3), R(4), R(5), R(6), R(7), R(8), R(9), R(10)); break;
        default: return 0;
        }
        if (ok < 0) {
            const int r = -ok;
            if (r >= 1 && r <= 4) __atomic_fetch_add(&s_d080_fbr[r], 1ull, __ATOMIC_RELAXED);
            return 0;
        }
        if (ok == 1) {
            const uint32_t sp = R(1) & SPU_LS_MASK;
            if (sp + 0x20u <= SPU_LS_SIZE) soa_st(ls, sp + 0x10u, ctx->gpr[0]);
        }
        return ok > 0;
    }
#endif
    case 0xF520u:
        return soa_rle_f520(ctx, ls);
    }
    return 0;
#undef DISPATCH
#undef R
}

extern void spu_drain_call(spu_context* ctx, uint32_t return_pc);

int c690_soa_run_ls(const struct spu_context* ctx, uint8_t* ls, uint32_t lsa, int variant)
{
    return soa_run(ctx, ls, lsa, variant);
}

static void soa_report(const char* tag)
{
    fprintf(stderr, "[c690-soa] %s native=%llu fallback=%llu shadow=%llu mismatch=%llu (d080=%llu/%llu[aln=%llu r9=%llu vtx=%llu msaa=%llu] f520=%llu/%llu u6d68=%llu/%llu)\n",
            tag, s_native, s_fallback, s_shadow, s_mismatch,
            s_d080_nat, s_d080_fb, s_d080_fbr[1], s_d080_fbr[2], s_d080_fbr[3], s_d080_fbr[4],
            s_f520_nat, s_f520_fb, s_6d68_nat, s_6d68_fb);
    fflush(stderr);
}

static int soa_is_out(uint32_t lsa)
{
    return lsa == 0x7998u || lsa == 0x8160u || lsa == 0x6D68u;
}

static int soa_out_run(spu_context* ctx, uint8_t* ls, uint32_t lsa, int variant, uint32_t* exit_pc)
{
    if (lsa == 0x7998u) { *exit_pc = soa_out_7998(ctx, ls); return 1; }
    if (lsa == 0x8160u) {
        switch (variant) {
        case 0: *exit_pc = soa_out_8160_v0(ctx, ls); return 1;
        case 1: *exit_pc = soa_out_8160_v1(ctx, ls); return 1;
        case 2: *exit_pc = soa_out_8160_v2(ctx, ls); return 1;
        }
    }
#if defined(__FMA__) && defined(__SSSE3__)
    if (lsa == 0x6D68u) {
        int ok = 0;
        switch (variant) {
        case 0: ok = soa0_unpack_6d68(ctx, ls); break;
        case 1: ok = soa1_unpack_6d68(ctx, ls); break;
        case 2: ok = soa2_unpack_6d68(ctx, ls); break;
        }
        if (ok) { *exit_pc = ctx->gpr[0]._u32[0]; return 1; }
    }
#endif
    return 0;
}

static void soa_shadow(spu_context* ctx, uint32_t lsa, int variant, void (*body)(spu_context*))
{
    static SPU_THREAD_LOCAL uint8_t* t_ls;
    static SPU_THREAD_LOCAL uint8_t* t_in_ls;
    if (!t_ls && !(t_ls = (uint8_t*)malloc(SPU_LS_SIZE))) { body(ctx); return; }
    if (!t_in_ls) t_in_ls = (uint8_t*)malloc(SPU_LS_SIZE);
    memcpy(t_ls, ctx->ls, SPU_LS_SIZE);
    if (t_in_ls) memcpy(t_in_ls, ctx->ls, SPU_LS_SIZE);
    u128 in_gpr[128];
    if (lsa == 0xD080u) memcpy(in_gpr, ctx->gpr, sizeof(in_gpr));
    const uint32_t sp = ctx->gpr[1]._u32[0] & SPU_LS_MASK;
    int ran = 0;
    uint32_t nat_pc = 0;
    spu_context nat_ctx;
    const int is_out = soa_is_out(lsa);
    if (is_out) {
        memcpy(nat_ctx.gpr, ctx->gpr, sizeof(nat_ctx.gpr));
        ran = soa_out_run(&nat_ctx, t_ls, lsa, variant, &nat_pc);
        /* Stop the lifted reference at the function's own exit, as the kernel does.
         * ctx->steps == 0 keeps every SPU_DIRECT of this context on the trampoline
         * path (the self-loop goto stays, like the kernel's continue). Not
         * g_spu_direct: it is process-wide, so saving and restoring it here raced
         * with the other SPU threads in shadow mode -- a lifted body could chain past
         * its exit (0x7998 -> 0x78C0 -> 0x7960: an exit-PC mismatch with identical
         * LS), and the flag could be left at 0 for the rest of the run. */
        const uint32_t saved_steps = ctx->steps;
        ctx->steps = 0;
        do { body(ctx); } while ((ctx->pc & SPU_LS_MASK) == lsa);
        ctx->steps = saved_steps;
    } else {
        const uint32_t ret_pc = ctx->gpr[0]._u32[0];
        ran = soa_run(ctx, t_ls, lsa, variant);
        body(ctx);
        if (lsa == 0xD080u || lsa == 0xF520u) spu_drain_call(ctx, ret_pc);
    }
    if (!ran) {
        __atomic_fetch_add(&s_fallback, 1ull, __ATOMIC_RELAXED);
        if (lsa == 0xD080u) __atomic_fetch_add(&s_d080_fb, 1ull, __ATOMIC_RELAXED);
        else if (lsa == 0xF520u) __atomic_fetch_add(&s_f520_fb, 1ull, __ATOMIC_RELAXED);
        else if (lsa == 0x6D68u) __atomic_fetch_add(&s_6d68_fb, 1ull, __ATOMIC_RELAXED);
        return;
    }
    if (lsa == 0xD080u) __atomic_fetch_add(&s_d080_nat, 1ull, __ATOMIC_RELAXED);
    else if (lsa == 0xF520u) __atomic_fetch_add(&s_f520_nat, 1ull, __ATOMIC_RELAXED);
    else if (lsa == 0x6D68u) __atomic_fetch_add(&s_6d68_nat, 1ull, __ATOMIC_RELAXED);
    /* The callee's frame below sp is dead and not reproduced. */
    const uint32_t frame_sz = (lsa == 0xD080u) ? 0x140u : (lsa == 0xF520u) ? 0xC0u : 0x60u;
    const uint32_t dead = sp >= frame_sz ? sp - frame_sz : 0;
    size_t bad = 0, first = 0;
    if (memcmp(t_ls, ctx->ls, dead) || memcmp(t_ls + sp, ctx->ls + sp, SPU_LS_SIZE - sp))
        for (size_t i = 0; i < SPU_LS_SIZE; i++)
            if ((i < dead || i >= sp) && t_ls[i] != ctx->ls[i]) { if (!bad++) first = i; }
    int gpr_bad = -1;
    if (is_out) {
        if ((nat_pc & SPU_LS_MASK) != (ctx->pc & SPU_LS_MASK)) gpr_bad = -2;
        else {
            for (int r = 0; r < 128; r++) {
                if (memcmp(&nat_ctx.gpr[r], &ctx->gpr[r], 16) != 0) { gpr_bad = r; break; }
            }
        }
    }
    const unsigned long long n = __atomic_fetch_add(&s_shadow, 1ull, __ATOMIC_RELAXED) + 1ull;
    if (bad || gpr_bad != -1) {
        const unsigned long long m = __atomic_fetch_add(&s_mismatch, 1ull, __ATOMIC_RELAXED);
        if (m < 8) {
            const size_t b = first & ~(size_t)15;
            fprintf(stderr, "[c690-soa] SHADOW MISMATCH lsa=0x%05X variant=%d bytes=%zu first=0x%05zX gpr=%d pc=0x%X/0x%X native ",
                    lsa, variant, bad, first, gpr_bad, nat_pc, ctx->pc);
            for (int i = 0; i < 16; i++) fprintf(stderr, "%02X", t_ls[b + i]);
            fprintf(stderr, " lifted ");
            for (int i = 0; i < 16; i++) fprintf(stderr, "%02X", ctx->ls[b + i]);
            if (lsa == 0xD080u && t_in_ls) {
                const uint32_t r4 = in_gpr[4]._u32[0] & SPU_LS_MASK;
                const uint32_t r5 = in_gpr[5]._u32[0] & SPU_LS_MASK;
                const uint32_t r7 = in_gpr[7]._u32[0] & SPU_LS_MASK;
                const u128 cq = soa_ld(t_in_ls, r4);
                const u128 vp = soa_ld(t_in_ls, r5);
                fprintf(stderr, " | r3=%X r4=%X r5=%X r6=%X r7=%X r8=%X r9=%X r10=%X tris=%u verts=%u vp0=%08X out_n=%u out_l=%u r7b=%02X",
                        in_gpr[3]._u32[0], r4, r5, in_gpr[6]._u32[0], in_gpr[7]._u32[0],
                        in_gpr[8]._u32[0], in_gpr[9]._u32[0], in_gpr[10]._u32[0],
                        cq._u32[0], cq._u32[1], vp._u32[0],
                        soa_be32(t_ls + r4 + 8u), soa_be32(ctx->ls + r4 + 8u),
                        ((int32_t)in_gpr[7]._u32[0] > 0 && r7 < SPU_LS_SIZE) ? t_in_ls[r7] : 0u);
            }
            fprintf(stderr, "\n");
        }
    }
    if (!(n & 0xFFFull)) soa_report("shadow");
}

int c690_soa_try(spu_context* ctx, uint32_t lsa, int variant, void (*body)(spu_context*))
{
    const int mode = soa_mode();
    if (__builtin_expect(!mode, 0)) return 0;
    if (!ctx || ctx->image_id != C690_IMAGE_ID || !ctx->ls) return 0;
    if (mode == 2) { soa_shadow(ctx, lsa, variant, body); return 1; }
    if (soa_is_out(lsa)) {
        uint32_t exit_pc = 0;
        if (!soa_out_run(ctx, ctx->ls, lsa, variant, &exit_pc)) {
            __atomic_fetch_add(&s_fallback, 1ull, __ATOMIC_RELAXED);
            if (lsa == 0x6D68u) __atomic_fetch_add(&s_6d68_fb, 1ull, __ATOMIC_RELAXED);
            return 0;
        }
        __atomic_fetch_add(&s_native, 1ull, __ATOMIC_RELAXED);
        if (lsa == 0x6D68u) __atomic_fetch_add(&s_6d68_nat, 1ull, __ATOMIC_RELAXED);
        ctx->pc = exit_pc;
        if (ctx->host_depth == 0 || lsa != 0x6D68u) g_spu_trampoline_fn = spu_indirect_branch;
        return 1;
    }
    if (!soa_run(ctx, ctx->ls, lsa, variant)) {
        __atomic_fetch_add(&s_fallback, 1ull, __ATOMIC_RELAXED);
        if (lsa == 0xD080u) __atomic_fetch_add(&s_d080_fb, 1ull, __ATOMIC_RELAXED);
        else if (lsa == 0xF520u) __atomic_fetch_add(&s_f520_fb, 1ull, __ATOMIC_RELAXED);
        return 0;
    }
    __atomic_fetch_add(&s_native, 1ull, __ATOMIC_RELAXED);
    if (lsa == 0xD080u) __atomic_fetch_add(&s_d080_nat, 1ull, __ATOMIC_RELAXED);
    else if (lsa == 0xF520u) __atomic_fetch_add(&s_f520_nat, 1ull, __ATOMIC_RELAXED);
    /* What the lifted body's terminal SPU_RET publishes. */
    ctx->pc = ctx->gpr[0]._u32[0];
    if (ctx->host_depth == 0) g_spu_trampoline_fn = spu_indirect_branch;
    return 1;
}

__attribute__((destructor)) static void soa_dtor(void)
{
    if (s_native || s_fallback || s_shadow) soa_report("exit");
}

#else  /* no FMA/SSSE3: the lifted body always runs */

int c690_soa_try(spu_context* ctx, uint32_t lsa, int variant, void (*body)(spu_context*))
{
    (void)ctx; (void)lsa; (void)variant; (void)body;
    return 0;
}
int c690_soa_run_ls(const struct spu_context* ctx, uint8_t* ls, uint32_t lsa, int variant)
{
    (void)ctx; (void)ls; (void)lsa; (void)variant;
    return 0;
}

#endif
