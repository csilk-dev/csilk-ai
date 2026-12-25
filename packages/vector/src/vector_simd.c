/**
 * @file vector_simd.c
 * @brief SIMD-aware vector distance kernels and aligned allocators.
 *
 * Implements cosine, L2 (squared Euclidean) and dot-product distance kernels
 * used by the HNSW index, plus a portable aligned memory allocator.  AVX2
 * kernels are compiled in when __AVX2__ is defined (no runtime dispatch);
 * csilk_simd_has_avx2() reports whether they are in use.
 *
 * @copyright MIT License
 */

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "vector_internal.h"

#if defined(__AVX2__)
#include <immintrin.h>
#endif
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#endif

/**
 * @brief Report whether the distance kernels use AVX2.
 *
 * The AVX2 kernels are selected at compile time (__AVX2__, e.g. via
 * -mavx2 / -march=native); there is no runtime dispatch. Reporting the raw
 * CPU capability would claim AVX2 while the scalar loops actually run, so the
 * probe reflects what the build really executes.
 *
 * @return 1 if the kernels were compiled with AVX2, 0 otherwise. */
int
csilk_simd_has_avx2(void)
{
#if defined(__AVX2__)
    return 1;
#else
    return 0;
#endif
}

/**
 * @brief Report whether the build targets NEON.
 *
 * On AArch64 the NEON (ASIMD) unit is mandatory, so a build on Apple Silicon
 * or any 64-bit ARM host answers 1 at compile time; on 32-bit ARM it is 1
 * only when the toolchain was configured for NEON (-mfpu=neon / -march).
 * The distance kernels automatically use their NEON loops when available
 * (4-wide float32), matching the AVX2 (8-wide) and scalar (1-wide) tiers.
 *
 * @return 1 if the kernels can use NEON instructions, 0 otherwise. */
int
csilk_simd_has_neon(void)
{
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    return 1;
#else
    return 0;
#endif
}

/**
 * @brief Allocate @p size bytes aligned to @p alignment.
 *
 * On POSIX systems with _POSIX_C_SOURCE >= 200112L this uses posix_memalign.
 * Otherwise it overallocates and stores the original pointer immediately
 * before the returned region so _csilk_aligned_free() can recover it.
 *
 * @param alignment Required alignment, a power of two (must be >= 1).
 * @param size      Number of usable bytes to allocate.
 * @return Aligned pointer, or NULL on allocation failure. */
void*
_csilk_aligned_alloc(size_t alignment, size_t size)
{
#if defined(_POSIX_C_SOURCE) && _POSIX_C_SOURCE >= 200112L
    void* ptr = NULL;
    if (posix_memalign(&ptr, alignment, size) != 0) {
        return NULL;
    }
    return ptr;
#else
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
        return NULL;
    }
    /* raw[-1] stores a void*, so the block must be at least pointer aligned. */
    if (alignment < sizeof(void*)) {
        alignment = sizeof(void*);
    }
    if (size > SIZE_MAX - alignment - sizeof(void*)) {
        return NULL;
    }
    void* ptr = malloc(size + alignment + sizeof(void*));
    if (!ptr) {
        return NULL;
    }
    void** raw = (void**)(((uintptr_t)ptr + alignment + sizeof(void*)) & ~(alignment - 1));
    raw[-1] = ptr;
    return raw;
#endif
}

/**
 * @brief Free a pointer returned by _csilk_aligned_alloc().
 *
 * Safe to call with NULL. Mirrors the allocation strategy used by
 * _csilk_aligned_alloc() (a plain free() under posix_memalign, or freeing the
 * stored original pointer otherwise).
 *
 * @param ptr Pointer to release (may be NULL). */
void
_csilk_aligned_free(void* ptr)
{
    if (!ptr) {
        return;
    }
#if defined(_POSIX_C_SOURCE) && _POSIX_C_SOURCE >= 200112L
    free(ptr);
#else
    free(((void**)ptr)[-1]);
#endif
}

#if defined(__AVX2__)
static inline float
avx2_hsum256_ps(__m256 v)
{
    __m128 lo = _mm256_castps256_ps128(v);
    __m128 hi = _mm256_extractf128_ps(v, 1);
    lo = _mm_add_ps(lo, hi);
    __m128 shuf = _mm_movehdup_ps(lo);
    __m128 sums = _mm_add_ps(lo, shuf);
    shuf = _mm_movehl_ps(shuf, sums);
    sums = _mm_add_ss(sums, shuf);
    return _mm_cvtss_f32(sums);
}
#endif

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
/** @brief Horizontal sum of a 4-lane float32 NEON vector.
 *
 * AArch64 has the vaddvq_f32 across-lanes reduction. 32-bit ARM NEON does
 * not, so fold the high/low halves and pairwise-add instead. */
static inline float
neon_hsum128_f32(float32x4_t v)
{
#if defined(__aarch64__)
    return (float)vaddvq_f32(v);
#else
    float32x2_t sum = vadd_f32(vget_low_f32(v), vget_high_f32(v));
    sum = vpadd_f32(sum, sum);
    return (float)vget_lane_f32(sum, 0);
#endif
}
#endif

/**
 * @brief Compute 1 - cosine similarity as a distance in [0, 2].
 *
 * Returns 1.0f for degenerate inputs (NULL pointers or zero dimension, or a
 * zero-magnitude vector). Values are clamped to the valid cosine range before
 * the subtraction.
 *
 * @param a   First vector (must contain @p dim floats if non-NULL).
 * @param b   Second vector (must contain @p dim floats if non-NULL).
 * @param dim Number of components per vector.
 * @return Cosine distance (0 = identical, 2 = opposite). */
float
_csilk_simd_cosine_distance(const float* a, const float* b, size_t dim)
{
    if (!a || !b || dim == 0) {
        return 1.0f;
    }

    size_t i = 0;
    double dot = 0.0;
    double norm_a = 0.0;
    double norm_b = 0.0;

#if defined(__AVX2__)
    __m256 v_dot = _mm256_setzero_ps();
    __m256 v_na = _mm256_setzero_ps();
    __m256 v_nb = _mm256_setzero_ps();
    for (; i + 8 <= dim; i += 8) {
        __m256 va = _mm256_loadu_ps(a + i);
        __m256 vb = _mm256_loadu_ps(b + i);
        v_dot = _mm256_add_ps(v_dot, _mm256_mul_ps(va, vb));
        v_na = _mm256_add_ps(v_na, _mm256_mul_ps(va, va));
        v_nb = _mm256_add_ps(v_nb, _mm256_mul_ps(vb, vb));
    }
    dot = (double)avx2_hsum256_ps(v_dot);
    norm_a = (double)avx2_hsum256_ps(v_na);
    norm_b = (double)avx2_hsum256_ps(v_nb);
#endif
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    float32x4_t v_dot = vdupq_n_f32(0.0f);
    float32x4_t v_na = vdupq_n_f32(0.0f);
    float32x4_t v_nb = vdupq_n_f32(0.0f);
    for (; i + 4 <= dim; i += 4) {
        float32x4_t va = vld1q_f32(a + i);
        float32x4_t vb = vld1q_f32(b + i);
        v_dot = vaddq_f32(v_dot, vmulq_f32(va, vb));
        v_na = vaddq_f32(v_na, vmulq_f32(va, va));
        v_nb = vaddq_f32(v_nb, vmulq_f32(vb, vb));
    }
    dot = (double)neon_hsum128_f32(v_dot);
    norm_a = (double)neon_hsum128_f32(v_na);
    norm_b = (double)neon_hsum128_f32(v_nb);
#endif

    for (; i < dim; i++) {
        dot += (double)a[i] * (double)b[i];
        norm_a += (double)a[i] * (double)a[i];
        norm_b += (double)b[i] * (double)b[i];
    }

    if (norm_a <= 0.0 || norm_b <= 0.0) {
        return 1.0f;
    }

    double cos_sim = dot / (sqrt(norm_a) * sqrt(norm_b));
    if (cos_sim > 1.0) {
        cos_sim = 1.0;
    }
    if (cos_sim < -1.0) {
        cos_sim = -1.0;
    }
    return (float)(1.0 - cos_sim);
}

/**
 * @brief Compute the squared L2 (Euclidean) distance between two vectors.
 *
 * Returns 0.0f for degenerate inputs (NULL pointers or zero dimension).
 * Note this is the un-squared sum of squared differences, not the Euclidean
 * norm.
 *
 * @param a   First vector (must contain @p dim floats if non-NULL).
 * @param b   Second vector (must contain @p dim floats if non-NULL).
 * @param dim Number of components per vector.
 * @return Squared Euclidean distance. */
float
_csilk_simd_l2_distance(const float* a, const float* b, size_t dim)
{
    if (!a || !b || dim == 0) {
        return 0.0f;
    }

    size_t i = 0;
    double dist = 0.0;

#if defined(__AVX2__)
    __m256 v_dist = _mm256_setzero_ps();
    for (; i + 8 <= dim; i += 8) {
        __m256 va = _mm256_loadu_ps(a + i);
        __m256 vb = _mm256_loadu_ps(b + i);
        __m256 diff = _mm256_sub_ps(va, vb);
        v_dist = _mm256_add_ps(v_dist, _mm256_mul_ps(diff, diff));
    }
    dist = (double)avx2_hsum256_ps(v_dist);
#endif
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    float32x4_t v_dist = vdupq_n_f32(0.0f);
    for (; i + 4 <= dim; i += 4) {
        float32x4_t va = vld1q_f32(a + i);
        float32x4_t vb = vld1q_f32(b + i);
        float32x4_t diff = vsubq_f32(va, vb);
        v_dist = vaddq_f32(v_dist, vmulq_f32(diff, diff));
    }
    dist = (double)neon_hsum128_f32(v_dist);
#endif

    for (; i < dim; i++) {
        double diff = (double)a[i] - (double)b[i];
        dist += diff * diff;
    }
    return (float)dist;
}

/**
 * @brief Compute the negative dot product, used as a similarity score.
 *
 * Returns 0.0f for degenerate inputs (NULL pointers or zero dimension). The
 * result is negated so that smaller values correspond to "more similar"
 * vectors, matching the minimising convention of _csilk_hnsw_search().
 *
 * @param a   First vector (must contain @p dim floats if non-NULL).
 * @param b   Second vector (must contain @p dim floats if non-NULL).
 * @param dim Number of components per vector.
 * @return Negated dot product. */
float
_csilk_simd_dot_product(const float* a, const float* b, size_t dim)
{
    if (!a || !b || dim == 0) {
        return 0.0f;
    }

    size_t i = 0;
    double dot = 0.0;

#if defined(__AVX2__)
    __m256 v_dot = _mm256_setzero_ps();
    for (; i + 8 <= dim; i += 8) {
        __m256 va = _mm256_loadu_ps(a + i);
        __m256 vb = _mm256_loadu_ps(b + i);
        v_dot = _mm256_add_ps(v_dot, _mm256_mul_ps(va, vb));
    }
    dot = (double)avx2_hsum256_ps(v_dot);
#endif
#if defined(__ARM_NEON) || defined(__ARM_NEON__)
    float32x4_t v_dot = vdupq_n_f32(0.0f);
    for (; i + 4 <= dim; i += 4) {
        float32x4_t va = vld1q_f32(a + i);
        float32x4_t vb = vld1q_f32(b + i);
        v_dot = vaddq_f32(v_dot, vmulq_f32(va, vb));
    }
    dot = (double)neon_hsum128_f32(v_dot);
#endif

    for (; i < dim; i++) {
        dot += (double)a[i] * (double)b[i];
    }
    return (float)(-dot);
}
