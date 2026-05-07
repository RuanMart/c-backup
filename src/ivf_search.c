//
// Created by thiagorigonatti on 29/04/26.
//

#include "ivf_search.h"
#include "dataset.h"
#include "config.h"

#define TOP5_KEEP 5
#define TOP6_KEEP 6
#define PACK_LABEL_BIT 0x80000000u
#define PACK_ID_MASK   0x7fffffffu
#define AOSOA_BLOCK    16

static inline uint64_t sqdiff_i16(int16_t a, int16_t b) {
    int32_t d = (int32_t)a - (int32_t)b;
    return (uint64_t)((uint32_t)(d * d));
}

static inline size_t aosoa_block_elem(int padded_point_offset, int local_block) {
    return ((size_t)(padded_point_offset >> 4) + (size_t)local_block) * (size_t)DIM * 16u;
}

static inline int bbox_may_improve_i16(const int16_t q[DIM], int c, uint64_t worst_d) {
    const int16_t *mn = g_dataset.bbox_min + (size_t)c * DIM;
    const int16_t *mx = g_dataset.bbox_max + (size_t)c * DIM;
    uint64_t d = 0;
#define BBOX_ACC(J) do { \
        int32_t diff = 0; \
        const int16_t qv = q[(J)]; \
        if (qv < mn[(J)]) diff = (int32_t)mn[(J)] - (int32_t)qv; \
        else if (qv > mx[(J)]) diff = (int32_t)qv - (int32_t)mx[(J)]; \
        d += (uint64_t)((uint32_t)(diff * diff)); \
        if (d > worst_d) return 0; \
    } while (0)
    BBOX_ACC(5); BBOX_ACC(6); BBOX_ACC(2); BBOX_ACC(0);
    BBOX_ACC(7); BBOX_ACC(8); BBOX_ACC(11); BBOX_ACC(12);
    BBOX_ACC(9); BBOX_ACC(10); BBOX_ACC(1); BBOX_ACC(13);
    BBOX_ACC(3); BBOX_ACC(4);
#undef BBOX_ACC
    return 1;
}

static inline uint8_t packed_label(uint32_t packed) { return (uint8_t)(packed >> 31); }
static inline uint32_t packed_id(uint32_t packed) { return packed & PACK_ID_MASK; }

static inline int is_worse_pair(uint64_t da, uint32_t ia, uint64_t db, uint32_t ib) {
    return da > db || (da == db && ia > ib);
}

static inline int is_better_pair(uint64_t da, uint32_t ia, uint64_t db, uint32_t ib) {
    return da < db || (da == db && ia < ib);
}

static inline int worst_indexN(const uint64_t d[SEARCH_KEEP], const uint32_t id[SEARCH_KEEP], int keep) {
    int w = 0;
    for (int i = 1; i < keep; i++) if (is_worse_pair(d[i], id[i], d[w], id[w])) w = i;
    return w;
}

static inline void try_insert_topN(uint64_t d, uint8_t label, uint32_t orig_id,
                                   uint64_t best_d[SEARCH_KEEP], uint8_t best_l[SEARCH_KEEP], uint32_t best_id[SEARCH_KEEP],
                                   int keep, int *worst, uint64_t *worst_d, uint32_t *worst_id) {
    if (is_better_pair(d, orig_id, *worst_d, *worst_id)) {
        best_d[*worst] = d;
        best_l[*worst] = label;
        best_id[*worst] = orig_id;
        *worst = worst_indexN(best_d, best_id, keep);
        *worst_d = best_d[*worst];
        *worst_id = best_id[*worst];
    }
}

#ifdef __AVX2__
static inline float centroid_sqdist16(const float q16[DIM_PAD], int c) {
    const float *cent = g_dataset.centroids16 + (size_t)c * DIM_PAD;
    __m256 q0 = _mm256_load_ps(q16);
    __m256 q1 = _mm256_load_ps(q16 + 8);
    __m256 c0 = _mm256_load_ps(cent);
    __m256 c1 = _mm256_load_ps(cent + 8);
    __m256 d0 = _mm256_sub_ps(q0, c0);
    __m256 d1 = _mm256_sub_ps(q1, c1);
    __m256 s0 = _mm256_mul_ps(d0, d0);
    __m256 s1 = _mm256_mul_ps(d1, d1);
    __m256 sum = _mm256_add_ps(s0, s1);
    __m128 lo = _mm256_castps256_ps128(sum);
    __m128 hi = _mm256_extractf128_ps(sum, 1);
    __m128 s = _mm_add_ps(lo, hi);
    s = _mm_hadd_ps(s, s);
    s = _mm_hadd_ps(s, s);
    return _mm_cvtss_f32(s);
}
#else
static inline float centroid_sqdist16(const float q16[DIM_PAD], int c) {
    const float *cent = g_dataset.centroids16 + (size_t)c * DIM_PAD;
    float s = 0.0f;
    for (int j = 0; j < DIM; j++) { float d = q16[j] - cent[j]; s += d * d; }
    return s;
}
#endif

static inline void insert_probe_cluster(int cluster, float penalty, int *best_c, float *best_p, int nprobe) {
    if (penalty >= best_p[nprobe - 1]) return;
    int pos = nprobe - 1;
    while (pos > 0 && penalty < best_p[pos - 1]) pos--;
    for (int i = nprobe - 1; i > pos; i--) { best_p[i] = best_p[i - 1]; best_c[i] = best_c[i - 1]; }
    best_p[pos] = penalty;
    best_c[pos] = cluster;
}

static void select_probe_clusters(const float q16[DIM_PAD], int nprobe, int *best_c) {
    float best_p[IVF_MAX_NPROBE];
    for (int i = 0; i < nprobe; i++) { best_c[i] = -1; best_p[i] = FLT_MAX; }
    for (int c = 0; c < IVF_CLUSTERS; c++) insert_probe_cluster(c, centroid_sqdist16(q16, c), best_c, best_p, nprobe);
}

static void scan_cluster_scalar(int padded_base, int count, const int16_t q[DIM],
                                uint64_t best_d[SEARCH_KEEP], uint8_t best_l[SEARCH_KEEP], uint32_t best_id[SEARCH_KEEP],
                                int keep, int *worst, uint64_t *worst_d, uint32_t *worst_id) {
    const int16_t q0=q[0], q1=q[1], q2=q[2], q3=q[3], q4=q[4], q5=q[5], q6=q[6], q7=q[7];
    const int16_t q8=q[8], q9=q[9], q10=q[10], q11=q[11], q12=q[12], q13=q[13];
    const int16_t *base = g_dataset.aosoa_block;
    const uint32_t *ids = g_dataset.orig_ids;
    for (int local = 0; local < count; local++) {
        const size_t blk = aosoa_block_elem(padded_base, local >> 4);
        const int lane = local & 15;
        uint64_t dist = 0;
#define V(J) base[blk + (size_t)(J) * 16u + (size_t)lane]
        dist += sqdiff_i16(q5, V(5));   if (dist > *worst_d) continue;
        dist += sqdiff_i16(q6, V(6));   if (dist > *worst_d) continue;
        dist += sqdiff_i16(q2, V(2));   if (dist > *worst_d) continue;
        dist += sqdiff_i16(q0, V(0));   if (dist > *worst_d) continue;
        dist += sqdiff_i16(q7, V(7));   if (dist > *worst_d) continue;
        dist += sqdiff_i16(q8, V(8));   if (dist > *worst_d) continue;
        dist += sqdiff_i16(q11, V(11)); if (dist > *worst_d) continue;
        dist += sqdiff_i16(q12, V(12)); if (dist > *worst_d) continue;
        dist += sqdiff_i16(q9, V(9));   if (dist > *worst_d) continue;
        dist += sqdiff_i16(q10, V(10)); if (dist > *worst_d) continue;
        dist += sqdiff_i16(q1, V(1));   if (dist > *worst_d) continue;
        dist += sqdiff_i16(q13, V(13)); if (dist > *worst_d) continue;
        dist += sqdiff_i16(q3, V(3));   if (dist > *worst_d) continue;
        dist += sqdiff_i16(q4, V(4));
#undef V
        const uint32_t packed = ids[(size_t)padded_base + (size_t)local];
        const uint32_t oid = packed_id(packed);
        if (is_better_pair(dist, oid, *worst_d, *worst_id)) {
            try_insert_topN(dist, packed_label(packed), oid, best_d, best_l, best_id, keep, worst, worst_d, worst_id);
        }
    }
}

#ifdef __AVX2__
static inline __m256i acc_dim_i32_aligned(__m256i acc, __m256i q32, const int16_t *ptr8) {
    __m128i raw = _mm_load_si128((const __m128i *)ptr8);
    __m256i v32 = _mm256_cvtepi16_epi32(raw);
    __m256i diff = _mm256_sub_epi32(v32, q32);
    __m256i sq32 = _mm256_mullo_epi32(diff, diff);
    return _mm256_add_epi32(acc, sq32);
}

static inline int all_gt_worst_half_i32(__m256i v, uint64_t worst_d) {
    if (worst_d >= 2147483647ULL) return 0;
    const __m256i thr = _mm256_set1_epi32((int)worst_d);
    __m256i g = _mm256_cmpgt_epi32(v, thr);
    return _mm256_movemask_epi8(g) == -1;
}

static inline int all_gt_worst_i32(__m256i a, __m256i b, uint64_t worst_d) {
    return all_gt_worst_half_i32(a, worst_d) && all_gt_worst_half_i32(b, worst_d);
}

static inline void consume8_i32_limit(int packed_base, int lane_base, const uint32_t tmp[8], int valid,
                                      uint64_t best_d[SEARCH_KEEP], uint8_t best_l[SEARCH_KEEP], uint32_t best_id[SEARCH_KEEP],
                                      int keep, int *worst, uint64_t *worst_d, uint32_t *worst_id) {
    const uint32_t *ids = g_dataset.orig_ids + (size_t)packed_base + (size_t)lane_base;
    for (int lane = 0; lane < valid; lane++) {
        const uint64_t dd = (uint64_t)tmp[lane];
        if (dd > *worst_d) continue;
        const uint32_t packed = ids[lane];
        const uint32_t oid = packed_id(packed);
        if (is_better_pair(dd, oid, *worst_d, *worst_id)) {
            try_insert_topN(dd, packed_label(packed), oid, best_d, best_l, best_id, keep, worst, worst_d, worst_id);
        }
    }
}

static void scan_cluster_avx2(int padded_base, int count, const int16_t q[DIM],
                              uint64_t best_d[SEARCH_KEEP], uint8_t best_l[SEARCH_KEEP], uint32_t best_id[SEARCH_KEEP],
                              int keep, int *worst, uint64_t *worst_d, uint32_t *worst_id) {
    const int16_t *base = g_dataset.aosoa_block;
    const __m256i q0=_mm256_set1_epi32((int)q[0]), q1=_mm256_set1_epi32((int)q[1]);
    const __m256i q2=_mm256_set1_epi32((int)q[2]), q3=_mm256_set1_epi32((int)q[3]);
    const __m256i q4=_mm256_set1_epi32((int)q[4]), q5=_mm256_set1_epi32((int)q[5]);
    const __m256i q6=_mm256_set1_epi32((int)q[6]), q7=_mm256_set1_epi32((int)q[7]);
    const __m256i q8=_mm256_set1_epi32((int)q[8]), q9=_mm256_set1_epi32((int)q[9]);
    const __m256i q10=_mm256_set1_epi32((int)q[10]), q11=_mm256_set1_epi32((int)q[11]);
    const __m256i q12=_mm256_set1_epi32((int)q[12]), q13=_mm256_set1_epi32((int)q[13]);

    uint32_t tmp0[8] __attribute__((aligned(32)));
    uint32_t tmp1[8] __attribute__((aligned(32)));
    const int blocks = (count + 15) >> 4;
    const int start_block = padded_base >> 4;
    for (int b = 0; b < blocks; b++) {
        const int valid = count - (b << 4) >= 16 ? 16 : count - (b << 4);
        const size_t off = ((size_t)start_block + (size_t)b) * (size_t)DIM * 16u;
        const int16_t *blk = base + off;
        if (b + 1 < blocks) {
            const int16_t *nxt = blk + (size_t)DIM * 16u;
            _mm_prefetch((const char *)(nxt + 5 * 16), _MM_HINT_T0);
            _mm_prefetch((const char *)(nxt + 6 * 16), _MM_HINT_T0);
            _mm_prefetch((const char *)(nxt + 2 * 16), _MM_HINT_T0);
            _mm_prefetch((const char *)(g_dataset.orig_ids + (size_t)padded_base + (size_t)((b + 1) << 4)), _MM_HINT_T0);
        }
        __m256i a = _mm256_setzero_si256();
        __m256i z = _mm256_setzero_si256();
#define ACC_DIM(QV, D) do { \
            a = acc_dim_i32_aligned(a, (QV), blk + (D) * 16); \
            z = acc_dim_i32_aligned(z, (QV), blk + (D) * 16 + 8); \
        } while (0)
        ACC_DIM(q5, 5); ACC_DIM(q6, 6); ACC_DIM(q2, 2); ACC_DIM(q0, 0);
        if (all_gt_worst_i32(a, z, *worst_d)) continue;
        ACC_DIM(q7, 7); ACC_DIM(q8, 8); ACC_DIM(q11, 11); ACC_DIM(q12, 12);
        if (all_gt_worst_i32(a, z, *worst_d)) continue;
        ACC_DIM(q9, 9); ACC_DIM(q10, 10); ACC_DIM(q1, 1); ACC_DIM(q13, 13);
        if (all_gt_worst_i32(a, z, *worst_d)) continue;
        ACC_DIM(q3, 3); ACC_DIM(q4, 4);
#undef ACC_DIM
        const int valid0 = valid >= 8 ? 8 : valid;
        const int valid1 = valid > 8 ? valid - 8 : 0;
        if (valid0) {
            const int skip0 = all_gt_worst_half_i32(a, *worst_d);
            if (!skip0) {
                _mm256_store_si256((__m256i *)tmp0, a);
                consume8_i32_limit(padded_base + (b << 4), 0, tmp0, valid0, best_d, best_l, best_id, keep, worst, worst_d, worst_id);
            }
        }
        if (valid1) {
            const int skip1 = all_gt_worst_half_i32(z, *worst_d);
            if (!skip1) {
                _mm256_store_si256((__m256i *)tmp1, z);
                consume8_i32_limit(padded_base + (b << 4), 8, tmp1, valid1, best_d, best_l, best_id, keep, worst, worst_d, worst_id);
            }
        }
    }
}
#endif

static inline void scan_cluster_fast(int padded_base, int count, const int16_t q[DIM],
                                     uint64_t best_d[SEARCH_KEEP], uint8_t best_l[SEARCH_KEEP], uint32_t best_id[SEARCH_KEEP],
                                     int keep, int *worst, uint64_t *worst_d, uint32_t *worst_id) {
#ifdef __AVX2__
    scan_cluster_avx2(padded_base, count, q, best_d, best_l, best_id, keep, worst, worst_d, worst_id);
#else
    scan_cluster_scalar(padded_base, count, q, best_d, best_l, best_id, keep, worst, worst_d, worst_id);
#endif
}

typedef struct { uint64_t d; uint32_t id; uint8_t label; } cand_t;

static inline void sortN(cand_t a[SEARCH_KEEP], int keep) {
    for (int i = 1; i < keep; i++) {
        cand_t x = a[i];
        int j = i - 1;
        while (j >= 0 && is_better_pair(x.d, x.id, a[j].d, a[j].id)) { a[j + 1] = a[j]; j--; }
        a[j + 1] = x;
    }
}

static inline int summarize_topN(const uint64_t best_d[SEARCH_KEEP], const uint8_t best_l[SEARCH_KEEP],
                                 const uint32_t best_id[SEARCH_KEEP], int keep, uint64_t *gap_out) {
    if (keep == TOP5_KEEP) {
        int frauds = 0;
        for (int i = 0; i < TOP5_KEEP; i++) frauds += (best_l[i] == 1);
        *gap_out = UINT64_MAX;
        return frauds;
    }
    cand_t c[SEARCH_KEEP];
    for (int i = 0; i < keep; i++) { c[i].d = best_d[i]; c[i].id = best_id[i]; c[i].label = best_l[i]; }
    sortN(c, keep);
    int frauds = 0;
    for (int i = 0; i < K_NEIGHBORS; i++) frauds += (c[i].label == 1);
    if (c[5].d == UINT64_MAX || c[4].d == UINT64_MAX) *gap_out = UINT64_MAX;
    else *gap_out = c[5].d - c[4].d;
    return frauds;
}

static inline int is_boundary_votes(int frauds) { return frauds == 2 || frauds == 3; }

static inline void prefetch_cluster_start(int c) {
#ifdef __AVX2__
    if (unlikely(c < 0 || c >= IVF_CLUSTERS)) return;
    const int s = g_dataset.padded_start[c];
    const int cnt = g_dataset.cluster_count[c];
    if (unlikely(cnt <= 0 || s < 0 || s >= g_dataset.padded_n)) return;
    const int block = s >> 4;
    const int16_t *blk = g_dataset.aosoa_block + (size_t)block * DIM * 16u;
    _mm_prefetch((const char *)(blk + 5 * 16), _MM_HINT_T0);
    _mm_prefetch((const char *)(blk + 6 * 16), _MM_HINT_T0);
    _mm_prefetch((const char *)(blk + 2 * 16), _MM_HINT_T0);
    _mm_prefetch((const char *)(g_dataset.orig_ids + s), _MM_HINT_T0);
#else
    (void)c;
#endif
}

static void scan_probe_slice(const int *clusters, int from, int to, const int16_t q[DIM],
                             uint64_t best_d[SEARCH_KEEP], uint8_t best_l[SEARCH_KEEP], uint32_t best_id[SEARCH_KEEP],
                             int keep, int *worst, uint64_t *worst_d, uint32_t *worst_id) {
    for (int pi = from; pi < to; pi++) {
        const int c = clusters[pi];
        if (pi + 1 < to) prefetch_cluster_start(clusters[pi + 1]);
        if (unlikely(c < 0 || c >= IVF_CLUSTERS)) continue;
        const int count = g_dataset.cluster_count[c];
        if (count <= 0) continue;
        if (likely(*worst_d != UINT64_MAX) && likely(g_dataset.bbox_min != NULL) && !bbox_may_improve_i16(q, c, *worst_d)) continue;
        scan_cluster_fast(g_dataset.padded_start[c], count, q, best_d, best_l, best_id, keep, worst, worst_d, worst_id);
    }
}

int ivf_search_fraud_votes(const float q_float[DIM]) {
    int16_t q[DIM];
    float q16[DIM_PAD] __attribute__((aligned(32)));
    for (int j = 0; j < DIM; j++) { q[j] = quantize_fixed(q_float[j]); q16[j] = (float)q[j] / FIX_SCALE; }
    q16[14] = 0.0f; q16[15] = 0.0f;

    int nprobe = g_cfg.ivf_nprobe;
    if (nprobe < 1) nprobe = 1;
    if (nprobe > IVF_CLUSTERS) nprobe = IVF_CLUSTERS;

    const int need_gap = ((g_cfg.approve2_extra > 0 && g_cfg.approve2_gap > 0) || (g_cfg.deny3_extra > 0 && g_cfg.deny3_gap > 0));
    const int keep = need_gap ? TOP6_KEEP : TOP5_KEEP;

    uint64_t best_d[SEARCH_KEEP];
    uint8_t best_l[SEARCH_KEEP];
    uint32_t best_id[SEARCH_KEEP];
    for (int i = 0; i < SEARCH_KEEP; i++) { best_d[i] = UINT64_MAX; best_l[i] = 0; best_id[i] = UINT32_MAX; }
    int worst = 0;
    uint64_t worst_d = UINT64_MAX;
    uint32_t worst_id = UINT32_MAX;

    int clusters[IVF_MAX_NPROBE];
    select_probe_clusters(q16, nprobe, clusters);
    scan_probe_slice(clusters, 0, nprobe, q, best_d, best_l, best_id, keep, &worst, &worst_d, &worst_id);

    uint64_t gap = UINT64_MAX;
    int frauds = summarize_topN(best_d, best_l, best_id, keep, &gap);
    int scanned_total = nprobe;

    if (g_cfg.retry_on_boundary && is_boundary_votes(frauds) && g_cfg.ivf_retry_extra > 0) {
        int selected_total = nprobe + g_cfg.ivf_retry_extra;
        if (selected_total > IVF_CLUSTERS) selected_total = IVF_CLUSTERS;
        select_probe_clusters(q16, selected_total, clusters);
        scan_probe_slice(clusters, scanned_total, selected_total, q, best_d, best_l, best_id, keep, &worst, &worst_d, &worst_id);
        scanned_total = selected_total;
        frauds = summarize_topN(best_d, best_l, best_id, keep, &gap);
    }

    if (need_gap && frauds == 2 && gap <= g_cfg.approve2_gap && g_cfg.approve2_extra > 0) {
        int deep_total = nprobe + g_cfg.ivf_retry_extra + g_cfg.approve2_extra;
        if (deep_total > IVF_CLUSTERS) deep_total = IVF_CLUSTERS;
        if (deep_total > scanned_total) {
            select_probe_clusters(q16, deep_total, clusters);
            scan_probe_slice(clusters, scanned_total, deep_total, q, best_d, best_l, best_id, keep, &worst, &worst_d, &worst_id);
            scanned_total = deep_total;
            frauds = summarize_topN(best_d, best_l, best_id, keep, &gap);
        }
    }

    if (need_gap && frauds == 3 && gap <= g_cfg.deny3_gap && g_cfg.deny3_extra > 0) {
        int deep_total = nprobe + g_cfg.ivf_retry_extra + g_cfg.deny3_extra;
        if (deep_total > IVF_CLUSTERS) deep_total = IVF_CLUSTERS;
        if (deep_total > scanned_total) {
            select_probe_clusters(q16, deep_total, clusters);
            scan_probe_slice(clusters, scanned_total, deep_total, q, best_d, best_l, best_id, keep, &worst, &worst_d, &worst_id);
            frauds = summarize_topN(best_d, best_l, best_id, keep, &gap);
        }
    }

    return frauds;
}
