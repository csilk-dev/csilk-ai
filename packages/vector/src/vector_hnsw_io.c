/**
 * @file vector_hnsw_io.c
 * @brief Binary snapshot persistence and zero-copy mmap loader for HNSW.
 *
 * Extracted from vector_hnsw.c so graph construction/search and binary
 * persistence stay cleanly separated.
 *
 * @copyright MIT License
 */

#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32)
#include <sys/mman.h>
#endif
#include <sys/stat.h>
#if !defined(_WIN32)
#include <unistd.h>
#endif

#if defined(_WIN32) && !defined(__CYGWIN__)
#include <windows.h>
#endif

#include "vector_internal.h"

/* ── Platform read-only file mapping helpers ──────────────────────────
 * _csilk_hnsw_map_readonly() maps @p filepath read-only into memory and
 * reports the mapping base/size.  On POSIX this is a single PROT_READ,
 * MAP_SHARED mmap; on Windows it is a CreateFileMapping + MapViewOfFile
 * pair whose mapping handle is retained in @p map_handle for teardown.
 * _csilk_hnsw_unmap_readonly() is the exact inverse.  Both are no-ops on
 * failure-safe paths so the shared validation logic below stays platform
 * agnostic.
 *
 * @param[out] map_handle  Opaque platform handle (POSIX: unused; Windows:
 *                         the CreateFileMapping HANDLE). */
CSILK_INTERNAL void
_csilk_hnsw_unmap_readonly(void* base, size_t size, void* map_handle);

#define CSILK_HNSW_MAGIC 0x57534E48U /* "HNSW" */
#define CSILK_HNSW_VERSION_1 1U
#define CSILK_HNSW_VERSION_2 2U

typedef struct {
    uint32_t magic;            /* CSILK_HNSW_MAGIC */
    uint32_t version;          /* CSILK_HNSW_VERSION_2 (2) */
    uint32_t dim;              /* vector dimensionality */
    int32_t  metric;           /* distance metric: 0=cosine, 1=l2, 2=dot */
    uint32_t M;                /* max outgoing connections per layer */
    uint32_t ef_construction;  /* efConstruction */
    uint32_t ef_search;        /* efSearch */
    uint32_t enter_id;         /* entry point node ID */
    int32_t  max_level;        /* maximum graph layer level */
    uint32_t node_count;       /* total number of nodes */
    uint32_t stride_bytes;     /* aligned byte stride per vector */
    uint32_t flags;            /* feature flags: bit 0 = 1 (mmap ready) */
    uint64_t node_meta_offset; /* file offset to node metadata table */
    uint64_t vector_offset;    /* file offset to contiguous vector array (32/64-byte aligned) */
    uint64_t string_offset;    /* file offset to string table (NUL-terminated doc_ids) */
    uint64_t graph_offset;     /* file offset to graph neighbor lists */
    uint64_t file_size;        /* expected total file size in bytes */
    uint8_t  reserved[40];     /* pad header struct to 128 bytes */
} csilk_hnsw_header_v2_t;

/* Platform read-only file-mapping helpers (see _csilk_hnsw_mmap_open()).
 * The type csilk_hnsw_header_v2_t above is required for the size checks. */
static int
_csilk_hnsw_map_readonly(const char* filepath, void** base, size_t* size, void** map_handle)
{
#if defined(_WIN32) && !defined(__CYGWIN__)
    HANDLE fh =
        CreateFileA(filepath, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL,
                    NULL);
    if (fh == INVALID_HANDLE_VALUE) {
        return -1;
    }
    LARGE_INTEGER li;
    if (!GetFileSizeEx(fh, &li)) {
        CloseHandle(fh);
        return -1;
    }
    size_t sz = (size_t)li.QuadPart;
    if (sz < sizeof(csilk_hnsw_header_v2_t)) {
        CloseHandle(fh);
        return -1;
    }
    HANDLE map = CreateFileMappingA(fh, NULL, PAGE_READONLY, 0, 0, NULL);
    void*  b = map ? MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0) : NULL;
    CloseHandle(fh);
    if (!map || !b) {
        if (map) {
            CloseHandle(map);
        }
        return -1;
    }
    *base = b;
    *size = sz;
    if (map_handle) {
        *map_handle = (void*)map;
    }
    return 0;
#else
    int fd = open(filepath, O_RDONLY);
    if (fd < 0) {
        return -1;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(csilk_hnsw_header_v2_t)) {
        close(fd);
        return -1;
    }
    void* b = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
    close(fd);
    if (b == MAP_FAILED) {
        return -1;
    }
    *base = b;
    *size = (size_t)st.st_size;
    if (map_handle) {
        *map_handle = NULL;
    }
    return 0;
#endif
}

void
_csilk_hnsw_unmap_readonly(void* base, size_t size, void* map_handle)
{
    if (!base) {
        return;
    }
#if defined(_WIN32) && !defined(__CYGWIN__)
    UnmapViewOfFile(base);
    if (map_handle) {
        CloseHandle((HANDLE)map_handle);
    }
#else
    (void)size;
    (void)map_handle;
    munmap(base, size);
#endif
}

typedef struct {
    uint32_t id;
    int32_t  level;
    uint32_t doc_id_offset;   /* byte offset into string table */
    uint32_t doc_id_len;      /* length of string without NUL terminator */
    uint64_t neighbor_offset; /* byte offset relative to graph_offset */
} csilk_hnsw_node_meta_v2_t;

/* Portable 64-bit seek / size helpers: `long` is 32-bit on Windows (LLP64)
 * and on 32-bit POSIX, so plain fseek()/fstat() break on snapshots > 2 GiB. */
static int
hnsw_fseek64(FILE* fp, uint64_t off)
{
#if defined(_WIN32) && !defined(__CYGWIN__)
    if (off > (uint64_t)INT64_MAX) {
        return -1;
    }
    return _fseeki64(fp, (__int64)off, SEEK_SET);
#else
    if ((off_t)off < 0 || (uint64_t)(off_t)off != off) {
        return -1;
    }
    return fseeko(fp, (off_t)off, SEEK_SET);
#endif
}

static int
hnsw_file_len(FILE* fp, uint64_t* out)
{
#if defined(_WIN32) && !defined(__CYGWIN__)
    struct _stat64 st;
    if (_fstat64(_fileno(fp), &st) != 0 || st.st_size < 0) {
        return -1;
    }
#else
    struct stat st;
    if (fstat(fileno(fp), &st) != 0 || st.st_size < 0) {
        return -1;
    }
#endif
    *out = (uint64_t)st.st_size;
    return 0;
}

/* Validate tuning parameters read from an untrusted snapshot header. M < 2
 * makes the level multiplier 1/ln(M) infinite, and unbounded ef values turn
 * into multi-GiB heap allocations at query/insert time. */
static bool
hnsw_params_valid(uint32_t m, uint32_t ef_c, uint32_t ef_s)
{
    return m >= 2 && m <= HNSW_MAX_M && ef_c >= 1 && ef_c <= HNSW_MAX_EF && ef_s >= 1 &&
           ef_s <= HNSW_MAX_EF;
}

/* A doc_id entry is valid only when its NUL terminator sits exactly at
 * offset + len (so strdup() reads at most HNSW_MAX_DOC_LEN bytes). */
static bool
hnsw_doc_id_valid(const char* table, size_t table_size, uint32_t off, uint32_t len)
{
    if (len > HNSW_MAX_DOC_LEN || (uint64_t)off >= table_size ||
        (uint64_t)len >= (uint64_t)table_size - off) {
        return false;
    }
    /* off + len < table_size is guaranteed by the checks above. */
    // NOLINTNEXTLINE(clang-analyzer-security.ArrayBound)
    return table[(size_t)off + len] == '\0' && memchr(table + off, '\0', len) == NULL;
}

int
_csilk_hnsw_save(const csilk_hnsw_index_t* index, const char* filepath)
{
    if (!index || !filepath) {
        return -1;
    }

    /* Hold the index lock for the whole serialization: a concurrent upsert
     * may realloc() index->nodes or mutate neighbour lists between the offset
     * computation pass and the write pass. */
    csilk_mutex_t* mtx = (csilk_mutex_t*)&index->mutex;
    csilk_mutex_lock(mtx);

    int       rc = -1;
    uint32_t* doc_offsets = NULL;
    uint32_t* doc_lens = NULL;
    uint64_t* neighbor_offsets = NULL;
    FILE*     fp = fopen(filepath, "wb");
    if (!fp) {
        goto out;
    }

    uint32_t node_count = (uint32_t)index->node_count;
    uint32_t dim = (uint32_t)index->dim;
    size_t   raw_vec_bytes = (size_t)dim * sizeof(float);
    size_t   stride_bytes = ((raw_vec_bytes + 31) / 32) * 32;

    /* Build string table and compute offsets */
    size_t total_string_bytes = 0;
    if (node_count > 0) {
        doc_offsets = calloc(node_count, sizeof(uint32_t));
        doc_lens = calloc(node_count, sizeof(uint32_t));
        neighbor_offsets = calloc(node_count, sizeof(uint64_t));
        if (!doc_offsets || !doc_lens || !neighbor_offsets) {
            goto out;
        }
        for (uint32_t i = 0; i < node_count; i++) {
            const char* did = index->nodes[i]->doc_id;
            size_t      slen = did ? strlen(did) : 0;
            doc_offsets[i] = (uint32_t)total_string_bytes;
            doc_lens[i] = (uint32_t)slen;
            total_string_bytes += slen + 1; /* include NUL terminator */
        }
    }

    /* Compute graph offsets */
    size_t total_graph_bytes = 0;
    for (uint32_t i = 0; i < node_count; i++) {
        neighbor_offsets[i] = total_graph_bytes;
        const csilk_hnsw_node_t* node = index->nodes[i];
        for (int l = 0; l <= node->level; l++) {
            total_graph_bytes += sizeof(uint16_t);
            total_graph_bytes += (size_t)node->neighbor_count[l] * sizeof(uint32_t);
        }
    }

    uint64_t header_size = sizeof(csilk_hnsw_header_v2_t); /* 128 bytes */
    uint64_t vector_offset = header_size;
    uint64_t total_vec_bytes = (uint64_t)node_count * stride_bytes;
    uint64_t node_meta_offset = vector_offset + total_vec_bytes;
    uint64_t total_meta_bytes = (uint64_t)node_count * sizeof(csilk_hnsw_node_meta_v2_t);
    uint64_t string_offset = node_meta_offset + total_meta_bytes;
    uint64_t graph_offset = string_offset + total_string_bytes;
    uint64_t file_size = graph_offset + total_graph_bytes;

    csilk_hnsw_header_v2_t hdr = {
        .magic = CSILK_HNSW_MAGIC,
        .version = CSILK_HNSW_VERSION_2,
        .dim = dim,
        .metric = (int32_t)index->metric,
        .M = (uint32_t)index->M,
        .ef_construction = (uint32_t)index->ef_construction,
        .ef_search = (uint32_t)index->ef_search,
        .enter_id = index->enter_node_id,
        .max_level = index->max_level,
        .node_count = node_count,
        .stride_bytes = (uint32_t)stride_bytes,
        .flags = 1,
        .node_meta_offset = node_meta_offset,
        .vector_offset = vector_offset,
        .string_offset = string_offset,
        .graph_offset = graph_offset,
        .file_size = file_size,
    };

    if (fwrite(&hdr, sizeof(hdr), 1, fp) != 1) {
        goto out;
    }

    /* Write vectors (32-byte stride zero-padded) */
    uint8_t zero_pad[64] = {0};
    size_t  pad_len = stride_bytes - raw_vec_bytes;
    for (uint32_t i = 0; i < node_count; i++) {
        if (fwrite(index->nodes[i]->vector, sizeof(float), dim, fp) != dim) {
            goto out;
        }
        if (pad_len > 0 && fwrite(zero_pad, 1, pad_len, fp) != pad_len) {
            goto out;
        }
    }

    /* Write node metadata table */
    for (uint32_t i = 0; i < node_count; i++) {
        csilk_hnsw_node_meta_v2_t meta = {
            .id = index->nodes[i]->id,
            .level = index->nodes[i]->level,
            .doc_id_offset = doc_offsets[i],
            .doc_id_len = doc_lens[i],
            .neighbor_offset = neighbor_offsets[i],
        };
        if (fwrite(&meta, sizeof(meta), 1, fp) != 1) {
            goto out;
        }
    }

    /* Write string table (NUL-terminated) */
    for (uint32_t i = 0; i < node_count; i++) {
        const char* did = index->nodes[i]->doc_id;
        size_t      slen = doc_lens[i];
        if (slen > 0 && fwrite(did, 1, slen, fp) != slen) {
            goto out;
        }
        if (fputc('\0', fp) == EOF) {
            goto out;
        }
    }

    /* Write graph neighbor lists */
    for (uint32_t i = 0; i < node_count; i++) {
        const csilk_hnsw_node_t* node = index->nodes[i];
        for (int l = 0; l <= node->level; l++) {
            uint16_t deg = node->neighbor_count[l];
            if (fwrite(&deg, sizeof(deg), 1, fp) != 1) {
                goto out;
            }
            if (deg > 0 && fwrite(node->neighbors[l], sizeof(uint32_t), deg, fp) != deg) {
                goto out;
            }
        }
    }

    rc = 0;

out:
    free(doc_offsets);
    free(doc_lens);
    free(neighbor_offsets);
    /* fclose() flushes buffered data: a late ENOSPC/EIO only surfaces here. */
    if (fp && fclose(fp) != 0) {
        rc = -1;
    }
    csilk_mutex_unlock(mtx);
    return rc;
}

csilk_hnsw_index_t*
_csilk_hnsw_load(const char* filepath)
{
    if (!filepath) {
        return NULL;
    }
    FILE* fp = fopen(filepath, "rb");
    if (!fp) {
        return NULL;
    }

    uint32_t magic = 0, version = 0;
    if (fread(&magic, sizeof(magic), 1, fp) != 1 || magic != CSILK_HNSW_MAGIC ||
        fread(&version, sizeof(version), 1, fp) != 1) {
        fclose(fp);
        return NULL;
    }

    /* Version 2: Load into mutable heap index */
    if (version == CSILK_HNSW_VERSION_2) {
        uint64_t file_len = 0;
        if (hnsw_file_len(fp, &file_len) != 0 || file_len < sizeof(csilk_hnsw_header_v2_t) ||
            hnsw_fseek64(fp, 0) != 0) {
            fclose(fp);
            return NULL;
        }

        csilk_hnsw_header_v2_t hdr;
        if (fread(&hdr, sizeof(hdr), 1, fp) != 1) {
            fclose(fp);
            return NULL;
        }

        uint32_t dim = hdr.dim;
        uint32_t node_count = hdr.node_count;
        uint32_t m = hdr.M;
        int32_t  max_level = hdr.max_level;
        uint32_t enter_id = hdr.enter_id;

        if (dim == 0 || dim > HNSW_MAX_DIM || !hnsw_params_valid(m, hdr.ef_construction, hdr.ef_search) ||
            node_count > HNSW_MAX_NODES || max_level < 0 || (uint32_t)max_level > HNSW_MAX_LEVEL ||
            (node_count > 0 && enter_id >= node_count)) {
            fclose(fp);
            return NULL;
        }

        uint64_t min_stride = (uint64_t)dim * sizeof(float);
        if (hdr.stride_bytes < min_stride || hdr.stride_bytes > min_stride + 64 ||
            hdr.node_meta_offset > file_len ||
            (uint64_t)node_count * sizeof(csilk_hnsw_node_meta_v2_t) >
                file_len - hdr.node_meta_offset ||
            hdr.vector_offset > file_len ||
            (uint64_t)node_count * (uint64_t)hdr.stride_bytes > file_len - hdr.vector_offset ||
            hdr.string_offset > hdr.graph_offset || hdr.graph_offset > file_len) {
            fclose(fp);
            return NULL;
        }

        /* Bound computed in 64 bits: the product overflows a 32-bit size_t. */
        uint64_t str_table_bytes = hdr.graph_offset - hdr.string_offset;
        if (str_table_bytes > (uint64_t)HNSW_MAX_NODES * (HNSW_MAX_DOC_LEN + 1) ||
            str_table_bytes > (uint64_t)SIZE_MAX) {
            fclose(fp);
            return NULL;
        }
        size_t str_table_size = (size_t)str_table_bytes;

        csilk_hnsw_index_t* index = _csilk_hnsw_index_new((size_t)dim, (int)hdr.metric);
        if (!index) {
            fclose(fp);
            return NULL;
        }
        index->M = m;
        index->ef_construction = hdr.ef_construction;
        index->ef_search = hdr.ef_search;
        index->enter_node_id = enter_id;
        index->max_level = max_level;

        if (node_count == 0) {
            fclose(fp);
            return index;
        }

        size_t n_count = (size_t)node_count;
        if (n_count > HNSW_MAX_NODES) {
            n_count = HNSW_MAX_NODES;
        }
        // NOLINTNEXTLINE(clang-analyzer-optin.taint.TaintedAlloc)
        csilk_hnsw_node_meta_v2_t* meta = calloc(n_count, sizeof(csilk_hnsw_node_meta_v2_t));
        if (!meta) {
            _csilk_hnsw_index_free(index);
            fclose(fp);
            return NULL;
        }
        if (hnsw_fseek64(fp, hdr.node_meta_offset) != 0 ||
            fread(meta, sizeof(csilk_hnsw_node_meta_v2_t), n_count, fp) != n_count) {
            free(meta);
            _csilk_hnsw_index_free(index);
            fclose(fp);
            return NULL;
        }

        if (n_count > index->node_capacity) {
            size_t              new_cap = n_count + 64;
            size_t              alloc_sz = new_cap * sizeof(csilk_hnsw_node_t*);
            csilk_hnsw_node_t** new_nodes;
            // NOLINTNEXTLINE(clang-analyzer-optin.taint.TaintedAlloc)
            new_nodes = realloc(index->nodes, alloc_sz);
            if (!new_nodes) {
                free(meta);
                _csilk_hnsw_index_free(index);
                fclose(fp);
                return NULL;
            }
            index->nodes = new_nodes;
            index->node_capacity = new_cap;
        }

        // NOLINTNEXTLINE(clang-analyzer-optin.taint.TaintedAlloc)
        char* str_table = malloc(str_table_size > 0 ? str_table_size : 1);
        if (!str_table ||
            (str_table_size > 0 && (hnsw_fseek64(fp, hdr.string_offset) != 0 ||
                                    fread(str_table, 1, str_table_size, fp) != str_table_size))) {
            free(str_table);
            free(meta);
            _csilk_hnsw_index_free(index);
            fclose(fp);
            return NULL;
        }

        for (uint32_t i = 0; i < node_count; i++) {
            if (meta[i].level < 0 || (uint32_t)meta[i].level > HNSW_MAX_LEVEL || meta[i].id != i ||
                !hnsw_doc_id_valid(
                    str_table, str_table_size, meta[i].doc_id_offset, meta[i].doc_id_len) ||
                meta[i].neighbor_offset > file_len - hdr.graph_offset) {
                free(str_table);
                free(meta);
                _csilk_hnsw_index_free(index);
                fclose(fp);
                return NULL;
            }

            csilk_hnsw_node_t* node = calloc(1, sizeof(csilk_hnsw_node_t));
            if (!node) {
                free(str_table);
                free(meta);
                _csilk_hnsw_index_free(index);
                fclose(fp);
                return NULL;
            }
            node->id = meta[i].id;
            node->level = meta[i].level;
            node->doc_id = strdup(str_table + meta[i].doc_id_offset);
            node->vector = (float*)_csilk_aligned_alloc(32, (size_t)dim * sizeof(float));

            uint64_t vec_pos = hdr.vector_offset + (uint64_t)i * hdr.stride_bytes;
            if (!node->doc_id || !node->vector || hnsw_fseek64(fp, vec_pos) != 0 ||
                fread(node->vector, sizeof(float), dim, fp) != dim) {
                _csilk_hnsw_free_node(node);
                free(str_table);
                free(meta);
                _csilk_hnsw_index_free(index);
                fclose(fp);
                return NULL;
            }

            int    lvl = node->level;
            size_t nb_arr_n = (size_t)lvl + 1;
            // NOLINTNEXTLINE(clang-analyzer-optin.taint.TaintedAlloc)
            node->neighbors = calloc(nb_arr_n, sizeof(uint32_t*));
            // NOLINTNEXTLINE(clang-analyzer-optin.taint.TaintedAlloc)
            node->neighbor_count = calloc(nb_arr_n, sizeof(uint16_t));
            if (!node->neighbors || !node->neighbor_count) {
                _csilk_hnsw_free_node(node);
                free(str_table);
                free(meta);
                _csilk_hnsw_index_free(index);
                fclose(fp);
                return NULL;
            }

            if (hnsw_fseek64(fp, hdr.graph_offset + meta[i].neighbor_offset) != 0) {
                _csilk_hnsw_free_node(node);
                free(str_table);
                free(meta);
                _csilk_hnsw_index_free(index);
                fclose(fp);
                return NULL;
            }

            for (int l = 0; l <= lvl; l++) {
                uint16_t deg = 0;
                if (fread(&deg, sizeof(deg), 1, fp) != 1) {
                    _csilk_hnsw_free_node(node);
                    free(str_table);
                    free(meta);
                    _csilk_hnsw_index_free(index);
                    fclose(fp);
                    return NULL;
                }
                size_t cap = _csilk_hnsw_layer_cap(index, l);
                if (deg > cap) {
                    _csilk_hnsw_free_node(node);
                    free(str_table);
                    free(meta);
                    _csilk_hnsw_index_free(index);
                    fclose(fp);
                    return NULL;
                }
                node->neighbor_count[l] = deg;
                // NOLINTNEXTLINE(clang-analyzer-optin.taint.TaintedAlloc)
                node->neighbors[l] = calloc(cap, sizeof(uint32_t));
                if (!node->neighbors[l] ||
                    (deg > 0 && fread(node->neighbors[l], sizeof(uint32_t), deg, fp) != deg)) {
                    _csilk_hnsw_free_node(node);
                    free(str_table);
                    free(meta);
                    _csilk_hnsw_index_free(index);
                    fclose(fp);
                    return NULL;
                }
                for (uint16_t k = 0; k < deg; k++) {
                    if (node->neighbors[l][k] >= node_count) {
                        _csilk_hnsw_free_node(node);
                        free(str_table);
                        free(meta);
                        _csilk_hnsw_index_free(index);
                        fclose(fp);
                        return NULL;
                    }
                }
            }
            index->nodes[index->node_count++] = node;
        }

        free(str_table);
        free(meta);
        fclose(fp);
        return index;
    }

    /* Version 1: Legacy loader */
    if (version != CSILK_HNSW_VERSION_1) {
        fclose(fp);
        return NULL;
    }

    uint32_t dim = 0, m = 0, ef_c = 0, ef_s = 0;
    uint32_t enter_id = 0, node_count = 0;
    int32_t  metric = 0, max_level = 0;

    if (fread(&dim, sizeof(dim), 1, fp) != 1 || fread(&metric, sizeof(metric), 1, fp) != 1 ||
        fread(&m, sizeof(m), 1, fp) != 1 || fread(&ef_c, sizeof(ef_c), 1, fp) != 1 ||
        fread(&ef_s, sizeof(ef_s), 1, fp) != 1 || fread(&enter_id, sizeof(enter_id), 1, fp) != 1 ||
        fread(&max_level, sizeof(max_level), 1, fp) != 1 ||
        fread(&node_count, sizeof(node_count), 1, fp) != 1) {
        fclose(fp);
        return NULL;
    }

    if (dim == 0 || dim > HNSW_MAX_DIM || !hnsw_params_valid(m, ef_c, ef_s) ||
        node_count > HNSW_MAX_NODES || max_level < 0 || (uint32_t)max_level > HNSW_MAX_LEVEL ||
        (node_count > 0 && enter_id >= node_count)) {
        fclose(fp);
        return NULL;
    }

    csilk_hnsw_index_t* index = _csilk_hnsw_index_new((size_t)dim, (int)metric);
    if (!index) {
        fclose(fp);
        return NULL;
    }

    index->M = m;
    index->ef_construction = ef_c;
    index->ef_search = ef_s;
    index->enter_node_id = enter_id;
    index->max_level = max_level;

    if (node_count > index->node_capacity) {
        size_t new_cap = node_count + 64;
        if (new_cap > HNSW_MAX_NODES + 64) {
            _csilk_hnsw_index_free(index);
            fclose(fp);
            return NULL;
        }
        // NOLINTNEXTLINE(clang-analyzer-optin.taint.TaintedAlloc)
        csilk_hnsw_node_t** new_nodes = realloc(index->nodes, new_cap * sizeof(csilk_hnsw_node_t*));
        if (!new_nodes) {
            _csilk_hnsw_index_free(index);
            fclose(fp);
            return NULL;
        }
        index->nodes = new_nodes;
        index->node_capacity = new_cap;
    }

    for (uint32_t i = 0; i < node_count; i++) {
        uint32_t id = 0, doc_len = 0;
        int32_t  level = 0;
        if (fread(&id, sizeof(id), 1, fp) != 1 || fread(&level, sizeof(level), 1, fp) != 1 ||
            fread(&doc_len, sizeof(doc_len), 1, fp) != 1) {
            _csilk_hnsw_index_free(index);
            fclose(fp);
            return NULL;
        }

        if (level < 0 || (uint32_t)level > HNSW_MAX_LEVEL || doc_len > HNSW_MAX_DOC_LEN ||
            id != i) {
            _csilk_hnsw_index_free(index);
            fclose(fp);
            return NULL;
        }

        csilk_hnsw_node_t* node = calloc(1, sizeof(csilk_hnsw_node_t));
        if (!node) {
            _csilk_hnsw_index_free(index);
            fclose(fp);
            return NULL;
        }

        size_t d_len = (size_t)doc_len;
        if (d_len > HNSW_MAX_DOC_LEN) {
            d_len = HNSW_MAX_DOC_LEN;
        }
        node->id = id;
        node->level = level;
        node->doc_id = malloc(d_len + 1);
        if (!node->doc_id || fread(node->doc_id, 1, d_len, fp) != d_len) {
            free(node->doc_id);
            free(node);
            _csilk_hnsw_index_free(index);
            fclose(fp);
            return NULL;
        }
        node->doc_id[d_len] = '\0'; // NOLINT(clang-analyzer-security.ArrayBound)

        node->vector = _csilk_aligned_alloc(32, (size_t)dim * sizeof(float));
        if (!node->vector || fread(node->vector, sizeof(float), dim, fp) != dim) {
            _csilk_aligned_free(node->vector);
            free(node->doc_id);
            free(node);
            _csilk_hnsw_index_free(index);
            fclose(fp);
            return NULL;
        }

        node->neighbors = calloc((size_t)level + 1, sizeof(uint32_t*));
        node->neighbor_count = calloc((size_t)level + 1, sizeof(uint16_t));
        if (!node->neighbors || !node->neighbor_count) {
            _csilk_hnsw_free_node(node);
            _csilk_hnsw_index_free(index);
            fclose(fp);
            return NULL;
        }

        for (int l = 0; l <= level; l++) {
            uint16_t deg = 0;
            if (fread(&deg, sizeof(deg), 1, fp) != 1) {
                _csilk_hnsw_free_node(node);
                _csilk_hnsw_index_free(index);
                fclose(fp);
                return NULL;
            }
            node->neighbor_count[l] = deg;
            size_t cap = _csilk_hnsw_layer_cap(index, l);
            if (deg > cap) {
                _csilk_hnsw_free_node(node);
                _csilk_hnsw_index_free(index);
                fclose(fp);
                return NULL;
            }
            node->neighbors[l] = malloc(cap * sizeof(uint32_t));
            if (!node->neighbors[l]) {
                _csilk_hnsw_free_node(node);
                _csilk_hnsw_index_free(index);
                fclose(fp);
                return NULL;
            }
            if (deg > 0) {
                if (fread(node->neighbors[l], sizeof(uint32_t), deg, fp) != deg) {
                    _csilk_hnsw_free_node(node);
                    _csilk_hnsw_index_free(index);
                    fclose(fp);
                    return NULL;
                }
            }
            /* Same invariant as the v2 loader: a dangling neighbour id would
             * later be dereferenced by insert-time neighbour pruning. */
            for (uint16_t k = 0; k < deg; k++) {
                if (node->neighbors[l][k] >= node_count) {
                    _csilk_hnsw_free_node(node);
                    _csilk_hnsw_index_free(index);
                    fclose(fp);
                    return NULL;
                }
            }
        }

        index->nodes[index->node_count++] = node;
    }

    fclose(fp);
    return index;
}

csilk_hnsw_index_t*
_csilk_hnsw_mmap_open(const char* filepath)
{
    if (!filepath) {
        return NULL;
    }

    void*  base = NULL;
    size_t file_size = 0;
    void*  map_handle = NULL;
    if (_csilk_hnsw_map_readonly(filepath, &base, &file_size, &map_handle) != 0) {
        return NULL;
    }

    /* Copy the header out of the mapping instead of dereferencing it in place. */
    csilk_hnsw_header_v2_t hdr;
    memcpy(&hdr, base, sizeof(hdr));
    if (hdr.magic != CSILK_HNSW_MAGIC || hdr.version != CSILK_HNSW_VERSION_2) {
        _csilk_hnsw_unmap_readonly(base, file_size, map_handle);
        return NULL;
    }

    uint32_t dim = hdr.dim;
    uint32_t node_count = hdr.node_count;
    uint32_t m = hdr.M;
    int32_t  max_level = hdr.max_level;
    uint32_t enter_id = hdr.enter_id;
    uint64_t file_len = (uint64_t)file_size;
    uint64_t min_stride = (uint64_t)dim * sizeof(float);

    if (dim == 0 || dim > HNSW_MAX_DIM || !hnsw_params_valid(m, hdr.ef_construction, hdr.ef_search) ||
        node_count > HNSW_MAX_NODES || max_level < 0 || (uint32_t)max_level > HNSW_MAX_LEVEL ||
        (node_count > 0 && enter_id >= node_count) || hdr.node_meta_offset > file_len ||
        (uint64_t)node_count * sizeof(csilk_hnsw_node_meta_v2_t) > file_len - hdr.node_meta_offset ||
        hdr.vector_offset > file_len || (hdr.vector_offset & 3u) != 0 ||
        hdr.stride_bytes < min_stride || hdr.stride_bytes > min_stride + 64 ||
        (hdr.stride_bytes & 3u) != 0 ||
        (uint64_t)node_count * (uint64_t)hdr.stride_bytes > file_len - hdr.vector_offset ||
        hdr.string_offset > hdr.graph_offset || hdr.graph_offset > file_len) {
        _csilk_hnsw_unmap_readonly(base, file_size, map_handle);
        return NULL;
    }

    csilk_hnsw_index_t* index = calloc(1, sizeof(csilk_hnsw_index_t));
    if (!index) {
        _csilk_hnsw_unmap_readonly(base, file_size, map_handle);
        return NULL;
    }

    index->dim = dim;
    index->metric = hdr.metric;
    index->M = m;
    index->ef_construction = hdr.ef_construction;
    index->ef_search = hdr.ef_search;
    index->enter_node_id = enter_id;
    index->max_level = max_level;
    /* node_count stays 0 until index->nodes exists, so an OOM teardown via
     * _csilk_hnsw_index_free() never walks a NULL node array. */
    index->node_count = 0;
    index->node_capacity = 0;
    index->mmap_base = base;
    index->mmap_size = file_size;
    index->is_mmap = 1;
#if defined(_WIN32) && !defined(__CYGWIN__)
    index->mmap_map = map_handle; /* so _csilk_hnsw_index_free() can release it */
#endif

    if (hdr.metric == 1) {
        index->dist_fn = _csilk_simd_l2_distance;
    } else if (hdr.metric == 2) {
        index->dist_fn = _csilk_simd_dot_product;
    } else {
        index->dist_fn = _csilk_simd_cosine_distance;
    }
    csilk_mutex_init(&index->mutex);

    if (node_count == 0) {
        return index;
    }

    index->nodes = calloc(node_count, sizeof(csilk_hnsw_node_t*));
    if (!index->nodes) {
        _csilk_hnsw_index_free(index);
        return NULL;
    }
    /* Unfilled slots are NULL (calloc), which the free path skips. */
    index->node_count = node_count;
    index->node_capacity = node_count;

    const uint8_t* bptr = (const uint8_t*)base;
    const uint8_t* end_ptr = bptr + file_size;
    const char*    str_ptr = (const char*)(bptr + hdr.string_offset);
    size_t         str_bytes = (size_t)(hdr.graph_offset - hdr.string_offset);
    size_t         graph_bytes = (size_t)(file_len - hdr.graph_offset);
    const uint8_t* meta_base = bptr + hdr.node_meta_offset;
    uint32_t       stride = hdr.stride_bytes;

    for (uint32_t i = 0; i < node_count; i++) {
        /* The meta table is only guaranteed 4-byte aligned on disk while the
         * struct needs 8 (uint64_t member): read it via memcpy. */
        csilk_hnsw_node_meta_v2_t meta;
        memcpy(&meta, meta_base + (size_t)i * sizeof(meta), sizeof(meta));
        if (meta.level < 0 || (uint32_t)meta.level > HNSW_MAX_LEVEL || meta.id != i ||
            !hnsw_doc_id_valid(str_ptr, str_bytes, meta.doc_id_offset, meta.doc_id_len) ||
            meta.neighbor_offset > graph_bytes) {
            _csilk_hnsw_index_free(index);
            return NULL;
        }

        csilk_hnsw_node_t* node = calloc(1, sizeof(csilk_hnsw_node_t));
        if (!node) {
            _csilk_hnsw_index_free(index);
            return NULL;
        }

        node->id = meta.id;
        node->level = meta.level;
        /* Zero-copy pointers to mmapped memory (string table bytes, and
         * vectors that are 4-byte aligned per the header checks above). */
        node->doc_id = (char*)(str_ptr + meta.doc_id_offset);
        node->vector = (float*)(bptr + hdr.vector_offset + (uint64_t)i * stride);

        int lvl = node->level;
        node->neighbor_count = calloc((size_t)lvl + 1, sizeof(uint16_t));
        node->neighbors = calloc((size_t)lvl + 1, sizeof(uint32_t*));
        if (!node->neighbor_count || !node->neighbors) {
            _csilk_hnsw_mmap_free_node(index, node);
            _csilk_hnsw_index_free(index);
            return NULL;
        }

        const uint8_t* gptr = bptr + hdr.graph_offset + meta.neighbor_offset;
        for (int l = 0; l <= lvl; l++) {
            if ((size_t)(end_ptr - gptr) < sizeof(uint16_t)) {
                _csilk_hnsw_mmap_free_node(index, node);
                _csilk_hnsw_index_free(index);
                return NULL;
            }
            uint16_t deg = 0;
            memcpy(&deg, gptr, sizeof(uint16_t));
            gptr += sizeof(uint16_t);
            size_t cap = _csilk_hnsw_layer_cap(index, l);
            size_t list_bytes = (size_t)deg * sizeof(uint32_t);
            if (deg > cap || (size_t)(end_ptr - gptr) < list_bytes) {
                _csilk_hnsw_mmap_free_node(index, node);
                _csilk_hnsw_index_free(index);
                return NULL;
            }
            for (uint16_t k = 0; k < deg; k++) {
                uint32_t nb_id = 0;
                memcpy(&nb_id, gptr + (size_t)k * sizeof(uint32_t), sizeof(uint32_t));
                if (nb_id >= node_count) {
                    _csilk_hnsw_mmap_free_node(index, node);
                    _csilk_hnsw_index_free(index);
                    return NULL;
                }
            }
            node->neighbor_count[l] = deg;
            if (deg == 0) {
                node->neighbors[l] = NULL;
            } else if (((uintptr_t)gptr & (sizeof(uint32_t) - 1u)) == 0) {
                /* Aligned on disk: zero-copy pointer directly into the mapping. */
                node->neighbors[l] = (uint32_t*)(uintptr_t)gptr;
            } else {
                /* The on-disk layout puts a 2-byte degree before each list, so
                 * lists are frequently misaligned. Forming/dereferencing a
                 * misaligned uint32_t* is UB (SIGBUS on strict-alignment
                 * targets): keep a small aligned private copy instead. */
                uint32_t* copy = malloc(list_bytes);
                if (!copy) {
                    _csilk_hnsw_mmap_free_node(index, node);
                    _csilk_hnsw_index_free(index);
                    return NULL;
                }
                memcpy(copy, gptr, list_bytes);
                node->neighbors[l] = copy;
            }
            gptr += list_bytes;
        }

        index->nodes[i] = node;
    }

    return index;
}
