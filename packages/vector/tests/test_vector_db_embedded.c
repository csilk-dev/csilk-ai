#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "test_port.h"

#include "csilk/drivers/vector.h"

static void
test_vector_db_embedded_factory(void)
{
    size_t             dim = 128;
    csilk_vector_db_t* db = csilk_vector_db_new_embedded(dim, 0);
    assert(db != nullptr);
    assert(csilk_simd_has_avx2() == 0 || csilk_simd_has_avx2() == 1);

    float* vec = calloc(dim, sizeof(float));
    for (size_t i = 0; i < dim; i++) {
        vec[i] = 1.0f;
    }

    csilk_vector_point_t pt;
    pt.id = "doc_embedded_1";
    pt.vector = vec;
    pt.dimension = dim;
    pt.payload = nullptr;

    assert(csilk_vector_db_upsert(db, "default", &pt, 1) == 0);

    csilk_vector_search_response_t res;
    memset(&res, 0, sizeof(res));

    assert(csilk_vector_db_search(db, "default", vec, dim, 1, &res) == 0);
    assert(res.count == 1);
    assert(res.results != nullptr);
    assert(strcmp(res.results[0].id, "doc_embedded_1") == 0);
    csilk_vector_search_response_free(&res);

    /* Regression: the embedded HNSW index is fixed-dimensionality; a query
     * vector whose length differs from the index dimension must be rejected
     * (fail-fast) rather than silently misread by the distance kernels.
     * Use a fresh response for the mismatched-dimension call so the prior
     * result is released before we overwrite the struct. */
    csilk_vector_search_response_t res2;
    memset(&res2, 0, sizeof(res2));
    assert(csilk_vector_db_search(db, "default", vec, dim / 2, 1, &res2) == -1);
    assert(res2.count == 0);
    csilk_vector_search_response_free(&res2);
    free(vec);
    csilk_vector_db_free(db);
    printf("test_vector_db_embedded_factory passed\n");
}

static void
test_vector_db_embedded_cfg(void)
{
    size_t dim = 64;

    csilk_hnsw_config_t cfg;
    cfg.M = 8;
    cfg.ef_construction = 32;
    cfg.ef_search = 16;

    csilk_vector_db_t* db = csilk_vector_db_new_embedded_cfg(dim, 0, &cfg);
    assert(db != nullptr);

    float* vec = calloc(dim, sizeof(float));
    for (size_t i = 0; i < dim; i++) {
        vec[i] = (float)i;
    }

    csilk_vector_point_t pt;
    pt.id = "doc_cfg_1";
    pt.vector = vec;
    pt.dimension = dim;
    pt.payload = nullptr;
    assert(csilk_vector_db_upsert(db, "default", &pt, 1) == 0);

    csilk_vector_search_response_t res;
    memset(&res, 0, sizeof(res));
    assert(csilk_vector_db_search(db, "default", vec, dim, 1, &res) == 0);
    assert(res.count == 1);
    assert(res.results != nullptr);
    assert(strcmp(res.results[0].id, "doc_cfg_1") == 0);
    csilk_vector_search_response_free(&res);

    /* ef_search tuning is only valid on heap-allocated embedded indexes. */
    assert(csilk_vector_db_set_ef_search(db, 32) == 0);
    assert(csilk_vector_db_set_ef_search(db, 0) == -1);

    free(vec);
    csilk_vector_db_free(db);

    /* NULL cfg selects the built-in defaults. */
    csilk_vector_db_t* db2 = csilk_vector_db_new_embedded_cfg(dim, 0, NULL);
    assert(db2 != nullptr);
    assert(csilk_vector_db_set_ef_search(db2, 128) == 0);
    csilk_vector_db_free(db2);

    /* mmap snapshots are read-only, so tuning must fail closed. */
    csilk_vector_db_t* dbm = csilk_vector_db_new_embedded_cfg(dim, 0, &cfg);
    assert(dbm != nullptr);
    float*               v2 = calloc(dim, sizeof(float));
    csilk_vector_point_t p2;
    p2.id = "doc_mmap_1";
    p2.vector = v2;
    p2.dimension = dim;
    p2.payload = nullptr;
    assert(csilk_vector_db_upsert(dbm, "default", &p2, 1) == 0);
    free(v2);

    const char* snap = "csilk_vector_cfg_test.snap";
    assert(csilk_vector_db_save_embedded(dbm, snap) == 0);
    csilk_vector_db_free(dbm);

    csilk_vector_db_t* dbmm = csilk_vector_db_new_embedded_mmap(snap);
    assert(dbmm != nullptr);
    assert(csilk_vector_db_set_ef_search(dbmm, 32) == -1);
    csilk_vector_db_free(dbmm);
    csilk_test_unlink(snap);

    printf("test_vector_db_embedded_cfg passed\n");
}

static void
test_vector_db_embedded_upsert_validation(void)
{
    /* Regression: upsert used to memcpy index->dim floats from every point
     * regardless of points[i].dimension (heap/stack OOB read). A batch with a
     * mismatched or NULL point must be rejected as a whole, without
     * inserting the valid points that precede it. */
    size_t             dim = 16;
    csilk_vector_db_t* db = csilk_vector_db_new_embedded(dim, 0);
    assert(db != nullptr);

    float good[16];
    float small[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    for (size_t i = 0; i < dim; i++) {
        good[i] = (float)(i + 1);
    }

    csilk_vector_point_t pts[2];
    memset(pts, 0, sizeof(pts));
    pts[0].id = "ok";
    pts[0].vector = good;
    pts[0].dimension = dim;
    pts[1].id = "short";
    pts[1].vector = small;
    pts[1].dimension = 4;
    assert(csilk_vector_db_upsert(db, "default", pts, 2) == -1);

    pts[1].vector = nullptr;
    pts[1].dimension = dim;
    assert(csilk_vector_db_upsert(db, "default", pts, 2) == -1);

    pts[1].vector = good;
    pts[1].id = nullptr;
    assert(csilk_vector_db_upsert(db, "default", pts, 2) == -1);

    /* Nothing from the rejected batches may have been inserted. */
    csilk_vector_search_response_t res;
    memset(&res, 0, sizeof(res));
    assert(csilk_vector_db_search(db, "default", good, dim, 5, &res) == 0);
    assert(res.count == 0);
    csilk_vector_search_response_free(&res);

    assert(csilk_vector_db_upsert(db, "default", pts, 1) == 0);
    memset(&res, 0, sizeof(res));
    assert(csilk_vector_db_search(db, "default", good, dim, 5, &res) == 0);
    assert(res.count == 1);
    csilk_vector_search_response_free(&res);

    csilk_vector_db_free(db);

    /* Dimensions beyond the persistable maximum are refused at creation. */
    assert(csilk_vector_db_new_embedded((size_t)65536 + 1, 0) == nullptr);
    printf("test_vector_db_embedded_upsert_validation passed\n");
}

int
main(void)
{
    test_vector_db_embedded_factory();
    test_vector_db_embedded_cfg();
    test_vector_db_embedded_upsert_validation();
    printf("All test_vector_db_embedded tests passed successfully!\n");
    return 0;
}
