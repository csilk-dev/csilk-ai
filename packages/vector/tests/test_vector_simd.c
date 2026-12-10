#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "csilk/drivers/vector.h"

void* _csilk_aligned_alloc(size_t alignment, size_t size);
void  _csilk_aligned_free(void* ptr);
float _csilk_simd_cosine_distance(const float* a, const float* b, size_t dim);
float _csilk_simd_l2_distance(const float* a, const float* b, size_t dim);
float _csilk_simd_dot_product(const float* a, const float* b, size_t dim);

static void
test_simd_aligned_alloc_and_distance(void)
{
    size_t dim = 128;
    float* v1 = (float*)_csilk_aligned_alloc(32, dim * sizeof(float));
    float* v2 = (float*)_csilk_aligned_alloc(32, dim * sizeof(float));

    assert(v1 != nullptr);
    assert(v2 != nullptr);
    assert(((uintptr_t)v1 % 32) == 0);
    assert(((uintptr_t)v2 % 32) == 0);

    for (size_t i = 0; i < dim; i++) {
        v1[i] = 1.0f;
        v2[i] = (i % 2 == 0) ? 1.0f : 0.0f;
    }

    float cos_dist = _csilk_simd_cosine_distance(v1, v2, dim);
    assert(cos_dist >= 0.0f && cos_dist <= 1.0f);

    float l2_dist = _csilk_simd_l2_distance(v1, v2, dim);
    assert(l2_dist > 0.0f);

    float dot_dist = _csilk_simd_dot_product(v1, v2, dim);
    assert(dot_dist < 0.0f);

    _csilk_aligned_free(v1);
    _csilk_aligned_free(v2);
    printf("test_simd_aligned_alloc_and_distance passed\n");
}

static void
test_simd_edge_and_tail_dimensions(void)
{
    float dummy[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    /* Guard cases */
    assert(_csilk_simd_cosine_distance(nullptr, dummy, 4) == 1.0f);
    assert(_csilk_simd_cosine_distance(dummy, nullptr, 4) == 1.0f);
    assert(_csilk_simd_cosine_distance(dummy, dummy, 0) == 1.0f);
    assert(_csilk_simd_l2_distance(nullptr, dummy, 4) == 0.0f);
    assert(_csilk_simd_l2_distance(dummy, dummy, 0) == 0.0f);
    assert(_csilk_simd_dot_product(nullptr, dummy, 4) == 0.0f);
    assert(_csilk_simd_dot_product(dummy, dummy, 0) == 0.0f);

    /* Zero-norm vector */
    float zeros[11] = {0};
    float ones[11];
    float neg[11];
    for (size_t i = 0; i < 11; i++) {
        ones[i] = 1.0f;
        neg[i] = -1.0f;
    }
    assert(_csilk_simd_cosine_distance(zeros, ones, 11) == 1.0f);
    assert(fabsf(_csilk_simd_cosine_distance(ones, ones, 11)) < 1e-5f);
    assert(fabsf(_csilk_simd_cosine_distance(ones, neg, 11) - 2.0f) < 1e-5f);

    /* Tail / non-AVX2-multiple dims */
    const size_t dims[] = {1, 3, 7, 15, 33};
    for (size_t k = 0; k < sizeof(dims) / sizeof(dims[0]); k++) {
        size_t d = dims[k];
        float* a = calloc(d, sizeof(float));
        float* b = calloc(d, sizeof(float));
        assert(a && b);
        for (size_t i = 0; i < d; i++) {
            a[i] = (float)(i + 1);
            b[i] = (float)(i + 2);
        }
        assert(_csilk_simd_cosine_distance(a, b, d) >= 0.0f);
        assert(_csilk_simd_l2_distance(a, b, d) > 0.0f);
        assert(_csilk_simd_dot_product(a, b, d) < 0.0f);
        free(a);
        free(b);
    }

    printf("test_simd_edge_and_tail_dimensions passed\n");
}

static void
fill_pseudo_random(float* v, size_t dim, uint32_t seed)
{
    uint32_t s = seed ? seed : 1u;
    for (size_t i = 0; i < dim; i++) {
        s = s * 1664525u + 1013904223u;
        v[i] = (float)((int32_t)(s >> 16) >> 8) / 32768.0f; /* [-1, 1) */
    }
}

static void
test_simd_matches_double_reference(void)
{
    const size_t dims[] = {1, 3, 4, 7, 15, 32, 64, 128, 1536};
    for (size_t k = 0; k < sizeof(dims) / sizeof(dims[0]); k++) {
        size_t d = dims[k];
        float* a = malloc(d * sizeof(float));
        float* b = malloc(d * sizeof(float));
        assert(a && b);
        fill_pseudo_random(a, d, 0xC0FFEEu + (uint32_t)d);
        fill_pseudo_random(b, d, 0xBAD5EEu + (uint32_t)d);

        double dot = 0.0, l2 = 0.0, na = 0.0, nb = 0.0;
        for (size_t i = 0; i < d; i++) {
            double da = (double)a[i], db = (double)b[i];
            dot += da * db;
            l2 += (da - db) * (da - db);
            na += da * da;
            nb += db * db;
        }
        double cos_ref = 1.0;
        if (na > 0.0 && nb > 0.0) {
            cos_ref = 1.0 - dot / (sqrt(na) * sqrt(nb));
        }

        /* SIMD lanes accumulate in float32 (4-wide NEON / 8-wide AVX2);
         * allow a tolerance that scales with the vector length. */
        float tol = 1e-4f * (float)d + 1e-5f;
        assert(fabsf(_csilk_simd_l2_distance(a, b, d) - (float)l2) <= tol);
        assert(fabsf(_csilk_simd_dot_product(a, b, d) - (float)(-dot)) <= tol);
        assert(fabsf(_csilk_simd_cosine_distance(a, b, d) - (float)cos_ref) <= tol);
        free(a);
        free(b);
    }

    /* The probes must be well-formed (0 or 1) on every platform. */
    assert(csilk_simd_has_avx2() == 0 || csilk_simd_has_avx2() == 1);
    assert(csilk_simd_has_neon() == 0 || csilk_simd_has_neon() == 1);

    printf("test_simd_matches_double_reference passed\n");
}

int
main(void)
{
    test_simd_aligned_alloc_and_distance();
    test_simd_edge_and_tail_dimensions();
    test_simd_matches_double_reference();
    printf("All test_vector_simd tests passed successfully!\n");
    return 0;
}
