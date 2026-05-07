//
// Created by thiagorigonatti on 29/04/26.
//

#include "dataset.h"
#ifdef __linux__
#include <sys/mman.h>
#endif

#define HUGE_ALIGN (2u * 1024u * 1024u)
#define PACK_LABEL_BIT 0x80000000u
#define PACK_ID_MASK   0x7fffffffu
#define AOSOA_BLOCK    16u

dataset_t g_dataset;
static volatile uint64_t g_prefault_sink = 0;

static int read_exact(FILE *f, void *ptr, size_t len) {
    return fread(ptr, 1, len, f) == len ? 0 : -1;
}

static void *xaligned_alloc_raw(size_t alignment, size_t size) {
    void *ptr = NULL;
    if (posix_memalign(&ptr, alignment, size) != 0) return NULL;
    return ptr;
}

static inline uint32_t round_up16_u32(uint32_t x) {
    return (x + 15u) & ~15u;
}

static inline void advise_hot_pages(void *ptr, size_t len) {
#ifdef __linux__
    if (ptr && len) {
#ifdef MADV_HUGEPAGE
        (void)madvise(ptr, len, MADV_HUGEPAGE);
#endif
#ifdef MADV_WILLNEED
        (void)madvise(ptr, len, MADV_WILLNEED);
#endif
    }
#else
    (void)ptr; (void)len;
#endif
}

static void prefault_read_pages(const void *ptr, size_t len) {
    if (!ptr || !len) return;
    const unsigned char *p = (const unsigned char *)ptr;
    uint64_t s = g_prefault_sink;
    for (size_t off = 0; off < len; off += 4096) s += p[off];
    s += p[len - 1];
    g_prefault_sink = s;
}

static inline size_t aosoa_index(int padded_base, int local, int dim) {
    const int block = local >> 4;
    const int lane = local & 15;
    return (((size_t)(padded_base >> 4) + (size_t)block) * (size_t)DIM * 16u + (size_t)dim * 16u + (size_t)lane);
}

int dataset_load_index(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        perror(path);
        return -1;
    }

    char magic[4];
    uint32_t n = 0, k = 0, d = 0, stride = 0;
    float scale = 0.0f;
    if (read_exact(f, magic, 4) != 0 || memcmp(magic, "IVF6", 4) != 0 ||
        read_exact(f, &n, sizeof(n)) != 0 ||
        read_exact(f, &k, sizeof(k)) != 0 ||
        read_exact(f, &d, sizeof(d)) != 0 ||
        read_exact(f, &stride, sizeof(stride)) != 0 ||
        read_exact(f, &scale, sizeof(scale)) != 0) {
        fprintf(stderr, "index invalido ou magic diferente de IVF6: %s\n", path);
        fclose(f);
        return -1;
    }

    if (k != IVF_CLUSTERS || d != DIM || stride != DIM) {
        fprintf(stderr, "index incompatível: k=%u d=%u stride=%u esperado k=%d d=%d stride=%d\n", k, d, stride, IVF_CLUSTERS, DIM, DIM);
        fclose(f);
        return -1;
    }
    if (fabsf(scale - FIX_SCALE) > 0.01f) {
        fprintf(stderr, "index incompatível: scale=%.1f esperado=%.1f\n", scale, FIX_SCALE);
        fclose(f);
        return -1;
    }

    memset(&g_dataset, 0, sizeof(g_dataset));
    g_dataset.n = (int)n;

    float *centroids = (float *)malloc((size_t)IVF_CLUSTERS * DIM * sizeof(float));
    g_dataset.centroids16 = (float *)xaligned_alloc_raw(CACHELINE, (size_t)IVF_CLUSTERS * DIM_PAD * sizeof(float));
    if (!centroids || !g_dataset.centroids16) { free(centroids); fclose(f); return -1; }

    if (read_exact(f, centroids, (size_t)IVF_CLUSTERS * DIM * sizeof(float)) != 0) {
        free(centroids); fclose(f); return -1;
    }
    for (int c = 0; c < IVF_CLUSTERS; c++) {
        float *dst = g_dataset.centroids16 + (size_t)c * DIM_PAD;
        const float *src = centroids + (size_t)c * DIM;
        for (int j = 0; j < DIM; j++) dst[j] = src[j];
        dst[14] = 0.0f;
        dst[15] = 0.0f;
    }
    free(centroids);

    g_dataset.bbox_min = (int16_t *)xaligned_alloc_raw(CACHELINE, (size_t)IVF_CLUSTERS * DIM * sizeof(int16_t));
    g_dataset.bbox_max = (int16_t *)xaligned_alloc_raw(CACHELINE, (size_t)IVF_CLUSTERS * DIM * sizeof(int16_t));
    if (!g_dataset.bbox_min || !g_dataset.bbox_max) { fclose(f); return -1; }
    if (read_exact(f, g_dataset.bbox_min, (size_t)IVF_CLUSTERS * DIM * sizeof(int16_t)) != 0 ||
        read_exact(f, g_dataset.bbox_max, (size_t)IVF_CLUSTERS * DIM * sizeof(int16_t)) != 0) {
        fclose(f); return -1;
    }

    uint32_t *offsets = (uint32_t *)malloc((size_t)(IVF_CLUSTERS + 1) * sizeof(uint32_t));
    if (!offsets) { fclose(f); return -1; }
    if (read_exact(f, offsets, (size_t)(IVF_CLUSTERS + 1) * sizeof(uint32_t)) != 0) {
        free(offsets); fclose(f); return -1;
    }

    uint32_t padded_total = 0;
    for (int c = 0; c < IVF_CLUSTERS; c++) {
        const uint32_t start = offsets[c];
        const uint32_t end = offsets[c + 1];
        const uint32_t cnt = end - start;
        g_dataset.cluster_start[c] = (int)start;
        g_dataset.cluster_end[c] = (int)end;
        g_dataset.cluster_count[c] = (int)cnt;
        g_dataset.padded_start[c] = (int)padded_total;
        padded_total += round_up16_u32(cnt);
    }
    g_dataset.padded_n = (int)padded_total;

    const size_t aosoa_bytes = (size_t)padded_total * DIM * sizeof(int16_t);
    const size_t ids_bytes = (size_t)padded_total * sizeof(uint32_t);
    g_dataset.aosoa_block = (int16_t *)xaligned_alloc_raw(HUGE_ALIGN, aosoa_bytes);
    g_dataset.orig_ids = (uint32_t *)xaligned_alloc_raw(HUGE_ALIGN, ids_bytes);
    if (!g_dataset.aosoa_block || !g_dataset.orig_ids) { free(offsets); fclose(f); return -1; }
    memset(g_dataset.aosoa_block, 0, aosoa_bytes);
    memset(g_dataset.orig_ids, 0xff, ids_bytes); /* padding nunca deve vencer desempate */

    /* O IVF6 no disco vem row-major e já ordenado por cluster. Convertemos uma vez,
       no startup, para AoSoA padded por cluster. O hot path passa a escanear blocos
       de 16 pontos com todas as dimensões próximas em cache. */
    int16_t tmp[16 * DIM];
    for (int c = 0; c < IVF_CLUSTERS; c++) {
        const int cnt = g_dataset.cluster_count[c];
        const int padded_base = g_dataset.padded_start[c];
        for (int local = 0; local < cnt; ) {
            const int take = (cnt - local) >= 16 ? 16 : (cnt - local);
            if (read_exact(f, tmp, (size_t)take * DIM * sizeof(int16_t)) != 0) {
                free(offsets); fclose(f); return -1;
            }
            for (int lane = 0; lane < take; lane++) {
                for (int j = 0; j < DIM; j++) {
                    g_dataset.aosoa_block[aosoa_index(padded_base, local + lane, j)] = tmp[lane * DIM + j];
                }
            }
            local += take;
        }
    }

    uint8_t *labels = (uint8_t *)malloc((size_t)n);
    if (!labels) { free(offsets); fclose(f); return -1; }
    if (read_exact(f, labels, (size_t)n) != 0) { free(labels); free(offsets); fclose(f); return -1; }

    const size_t ID_CHUNK = 65536;
    uint32_t *ids_tmp = (uint32_t *)malloc(ID_CHUNK * sizeof(uint32_t));
    if (!ids_tmp) { free(labels); free(offsets); fclose(f); return -1; }

    uint32_t pos = 0;
    int c = 0;
    while (pos < n) {
        uint32_t take = n - pos;
        if (take > ID_CHUNK) take = (uint32_t)ID_CHUNK;
        if (read_exact(f, ids_tmp, (size_t)take * sizeof(uint32_t)) != 0) {
            free(ids_tmp); free(labels); free(offsets); fclose(f); return -1;
        }
        for (uint32_t t = 0; t < take; t++, pos++) {
            while (c + 1 < IVF_CLUSTERS && pos >= offsets[c + 1]) c++;
            const uint32_t local = pos - offsets[c];
            const uint32_t dst = (uint32_t)g_dataset.padded_start[c] + local;
            const uint32_t id = ids_tmp[t] & PACK_ID_MASK;
            g_dataset.orig_ids[dst] = id | ((uint32_t)(labels[pos] != 0) << 31);
        }
    }
    free(ids_tmp);
    free(labels);
    free(offsets);

    advise_hot_pages(g_dataset.aosoa_block, aosoa_bytes);
    advise_hot_pages(g_dataset.orig_ids, ids_bytes);
    advise_hot_pages(g_dataset.centroids16, (size_t)IVF_CLUSTERS * DIM_PAD * sizeof(float));
    advise_hot_pages(g_dataset.bbox_min, (size_t)IVF_CLUSTERS * DIM * sizeof(int16_t));
    advise_hot_pages(g_dataset.bbox_max, (size_t)IVF_CLUSTERS * DIM * sizeof(int16_t));

    prefault_read_pages(g_dataset.aosoa_block, aosoa_bytes);
    prefault_read_pages(g_dataset.orig_ids, ids_bytes);
    prefault_read_pages(g_dataset.centroids16, (size_t)IVF_CLUSTERS * DIM_PAD * sizeof(float));
    prefault_read_pages(g_dataset.bbox_min, (size_t)IVF_CLUSTERS * DIM * sizeof(int16_t));
    prefault_read_pages(g_dataset.bbox_max, (size_t)IVF_CLUSTERS * DIM * sizeof(int16_t));

    fclose(f);

    double mb = ((double)aosoa_bytes + (double)ids_bytes +
                 (double)IVF_CLUSTERS * DIM_PAD * sizeof(float) +
                 2.0 * (double)IVF_CLUSTERS * DIM * sizeof(int16_t)) / (1024.0 * 1024.0);
    fprintf(stderr, "index IVF6 carregado: N=%u padded=%u K=%u scale=%.1f memoria_runtime=%.2f MB layout=AoSoA16 packed_labels=1 bbox=1\n",
            n, padded_total, k, scale, mb);
    return 0;
}

void dataset_free(void) {
    free(g_dataset.aosoa_block);
    free(g_dataset.orig_ids);
    free(g_dataset.centroids16);
    free(g_dataset.bbox_min);
    free(g_dataset.bbox_max);
    memset(&g_dataset, 0, sizeof(g_dataset));
}
