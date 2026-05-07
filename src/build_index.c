//
// build_index.c — IVF6 generator otimizado para qualidade de cluster offline.
// Mantém o formato de saída IVF6 original para o runtime continuar lendo sem alteração.
//
// Foco desta versão:
// - tempo de build pode ser alto;
// - melhorar centróides e balanceamento para reduzir NPROBE/retries no runtime;
// - preservar layout/ordem do index.bin esperado pelo backend atual.
//

#include <zlib.h>
#include <stdio.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <math.h>
#include <float.h>
#include <limits.h>
#include <errno.h>

#define DIM 14
#define IVF_K 2048
#define FIX_SCALE 10000.0f

typedef struct { FILE *plain; gzFile gz; int is_gz; } stream_file_t;

static float *vectors = NULL;
static uint8_t *labels = NULL;
static uint32_t N = 0, cap_n = 0;

static inline int has_suffix(const char *s, const char *suffix) {
    size_t ls = strlen(s), lf = strlen(suffix);
    return ls >= lf && strcmp(s + ls - lf, suffix) == 0;
}

static int stream_open(stream_file_t *sf, const char *path) {
    memset(sf, 0, sizeof(*sf));
    if (has_suffix(path, ".gz")) {
        sf->gz = gzopen(path, "rb");
        if (!sf->gz) return -1;
        sf->is_gz = 1;
        return 0;
    }
    sf->plain = fopen(path, "rb");
    return sf->plain ? 0 : -1;
}

static size_t stream_read(stream_file_t *sf, char *buf, size_t cap) {
    if (sf->is_gz) {
        int n = gzread(sf->gz, buf, (unsigned int)cap);
        return n > 0 ? (size_t)n : 0;
    }
    return fread(buf, 1, cap, sf->plain);
}

static void stream_close(stream_file_t *sf) {
    if (sf->is_gz && sf->gz) gzclose(sf->gz);
    if (!sf->is_gz && sf->plain) fclose(sf->plain);
}

static void *xmalloc(size_t sz) {
    void *p = malloc(sz);
    if (!p) { fprintf(stderr, "sem memoria malloc %zu\n", sz); exit(1); }
    return p;
}

static void *xcalloc(size_t n, size_t sz) {
    void *p = calloc(n, sz);
    if (!p) { fprintf(stderr, "sem memoria calloc %zu x %zu\n", n, sz); exit(1); }
    return p;
}

static void *xrealloc(void *p, size_t sz) {
    void *q = realloc(p, sz);
    if (!q) { fprintf(stderr, "sem memoria realloc %zu\n", sz); exit(1); }
    return q;
}

static void ensure_vectors(void) {
    if (N < cap_n) return;
    cap_n = cap_n ? cap_n * 2u : 1024u;
    vectors = (float *)xrealloc(vectors, (size_t)cap_n * DIM * sizeof(float));
    labels = (uint8_t *)xrealloc(labels, (size_t)cap_n);
}

static void add_vector(const float vals[DIM], uint8_t label) {
    ensure_vectors();
    memcpy(vectors + (size_t)N * DIM, vals, DIM * sizeof(float));
    labels[N] = label;
    N++;
}

static int parse_references_stream(const char *path) {
    stream_file_t sf;
    if (stream_open(&sf, path) != 0) { fprintf(stderr, "nao consegui abrir %s\n", path); return -1; }
    size_t cap = 2 * 1024 * 1024;
    const size_t chunk = 256 * 1024;
    char *buf = (char *)malloc(cap + 1);
    if (!buf) { stream_close(&sf); return -1; }
    size_t len = 0;
    int rc = 0;
    while (1) {
        if (len + chunk + 1 > cap) { cap *= 2; buf = (char *)xrealloc(buf, cap + 1); }
        size_t got = stream_read(&sf, buf + len, chunk);
        len += got; buf[len] = '\0';
        char *base = buf, *end = buf + len, *p = base, *keep_from = end;
        while (p < end) {
            char *vkey = strstr(p, "\"vector\"");
            if (!vkey || vkey >= end) { size_t tail = len < 64 ? len : 64; keep_from = end - tail; break; }
            char *lb = memchr(vkey, '[', (size_t)(end - vkey));
            if (!lb) { keep_from = vkey; break; }
            char *rb = memchr(lb, ']', (size_t)(end - lb));
            if (!rb) { keep_from = vkey; break; }
            float vals[DIM];
            char *cur = lb + 1;
            for (int j = 0; j < DIM; j++) {
                while (cur < rb && (*cur == ' ' || *cur == '\n' || *cur == '\r' || *cur == '\t' || *cur == ',')) cur++;
                char *endptr = cur;
                vals[j] = strtof(cur, &endptr);
                if (endptr == cur || endptr > rb) { fprintf(stderr, "erro lendo dimensao %d perto do vetor %u\n", j, N); rc = -1; goto done; }
                cur = endptr;
            }
            char *label_key = strstr(rb, "\"label\"");
            if (!label_key || label_key >= end) { keep_from = vkey; break; }
            char *colon = memchr(label_key, ':', (size_t)(end - label_key));
            if (!colon) { keep_from = vkey; break; }
            char *q = memchr(colon, '"', (size_t)(end - colon));
            if (!q) { keep_from = vkey; break; }
            q++;
            char *qend = memchr(q, '"', (size_t)(end - q));
            if (!qend) { keep_from = vkey; break; }
            uint8_t label = (qend - q >= 5 && strncmp(q, "fraud", 5) == 0) ? 1 : 0;
            add_vector(vals, label);
            if ((N % 500000u) == 0) fprintf(stderr, "parseados %u vetores\n", N);
            p = qend + 1; keep_from = p;
        }
        if (got == 0) break;
        if (keep_from < end) {
            size_t keep = (size_t)(end - keep_from);
            if (keep > cap / 2) { fprintf(stderr, "objeto JSON muito grande/incompleto: keep=%zu\n", keep); rc = -1; break; }
            memmove(buf, keep_from, keep); len = keep;
        } else len = 0;
    }
done:
    free(buf); stream_close(&sf); return rc;
}

static inline int16_t quantize_i16(float x) {
    if (x < -1.0f) x = -1.0f;
    if (x > 1.0f) x = 1.0f;

    float scaled = x * FIX_SCALE;
    scaled += scaled >= 0.0f ? 0.5f : -0.5f;

    if (scaled < -10000.0f) scaled = -10000.0f;
    if (scaled > 10000.0f) scaled = 10000.0f;

    return (int16_t)scaled;
}

static inline float dist2_vec_centroid(uint32_t idx, const float *centroid) {
    const float *v = vectors + (size_t)idx * DIM;
    float d = 0.0f;
    for (int j = 0; j < DIM; j++) { float diff = v[j] - centroid[j]; d += diff * diff; }
    return d;
}

static inline int nearest_centroid_with_dist(uint32_t idx, const float *centroids, uint32_t k, float *out_d) {
    int best = 0;
    float best_d = FLT_MAX;
    const float *v = vectors + (size_t)idx * DIM;
    for (uint32_t c = 0; c < k; c++) {
        const float *cc = centroids + (size_t)c * DIM;
        float d = 0.0f;
        for (int j = 0; j < DIM; j++) {
            float diff = v[j] - cc[j];
            d += diff * diff;
        }
        if (d < best_d) { best_d = d; best = (int)c; }
    }
    if (out_d) *out_d = best_d;
    return best;
}

typedef struct {
    uint32_t idx;
    uint32_t cluster;
    float dist;
} order_item_t;

static int cmp_order_item(const void *a, const void *b) {
    const order_item_t *x = (const order_item_t *)a;
    const order_item_t *y = (const order_item_t *)b;

    if (x->cluster != y->cluster) return x->cluster < y->cluster ? -1 : 1;
    if (x->dist < y->dist) return -1;
    if (x->dist > y->dist) return 1;
    if (x->idx != y->idx) return x->idx < y->idx ? -1 : 1;
    return 0;
}

static int cmp_u32_asc(const void *a, const void *b) {
    uint32_t x = *(const uint32_t *)a, y = *(const uint32_t *)b;
    return (x > y) - (x < y);
}

static uint32_t env_u32(const char *name, uint32_t def, uint32_t minv, uint32_t maxv) {
    const char *e = getenv(name);
    if (!e || !*e) return def;
    errno = 0;
    unsigned long v = strtoul(e, NULL, 10);
    if (errno != 0) return def;
    if (v < (unsigned long)minv) v = minv;
    if (v > (unsigned long)maxv) v = maxv;
    return (uint32_t)v;
}

static uint64_t env_u64(const char *name, uint64_t def) {
    const char *e = getenv(name);
    if (!e || !*e) return def;
    errno = 0;
    unsigned long long v = strtoull(e, NULL, 10);
    if (errno != 0) return def;
    return (uint64_t)v;
}

static inline uint64_t splitmix64_next(uint64_t *x) {
    uint64_t z = (*x += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

static inline double rand_unit53(uint64_t *seed) {
    return (double)(splitmix64_next(seed) >> 11) * (1.0 / 9007199254740992.0);
}

static uint32_t *make_sample(uint32_t sample_n, uint64_t seed0) {
    uint32_t *idx = (uint32_t *)xmalloc((size_t)N * sizeof(uint32_t));
    for (uint32_t i = 0; i < N; i++) idx[i] = i;

    /* Fisher-Yates parcial: sample sem reposicao e deterministico. */
    uint64_t seed = seed0;
    for (uint32_t i = 0; i < sample_n; i++) {
        uint32_t span = N - i;
        uint32_t j = i + (uint32_t)(splitmix64_next(&seed) % span);
        uint32_t tmp = idx[i]; idx[i] = idx[j]; idx[j] = tmp;
    }

    if (sample_n < N) {
        uint32_t *small = (uint32_t *)xmalloc((size_t)sample_n * sizeof(uint32_t));
        memcpy(small, idx, (size_t)sample_n * sizeof(uint32_t));
        free(idx);
        return small;
    }
    return idx;
}

static void copy_vec_to_centroid(float *centroids, uint32_t c, uint32_t idx) {
    memcpy(centroids + (size_t)c * DIM, vectors + (size_t)idx * DIM, DIM * sizeof(float));
}

static void init_centroids_random(float *centroids, uint32_t k, const uint32_t *sample, uint32_t sample_n, uint64_t seed0) {
    uint64_t seed = seed0;
    for (uint32_t c = 0; c < k; c++) {
        uint32_t si = (uint32_t)(splitmix64_next(&seed) % sample_n);
        copy_vec_to_centroid(centroids, c, sample[si]);
    }
}

static void init_centroids_kmeanspp(float *centroids, uint32_t k, const uint32_t *sample, uint32_t sample_n, uint64_t seed0) {
    float *nearest = (float *)xmalloc((size_t)sample_n * sizeof(float));
    uint64_t seed = seed0;

    uint32_t first = (uint32_t)(splitmix64_next(&seed) % sample_n);
    copy_vec_to_centroid(centroids, 0, sample[first]);

    double total = 0.0;
    const float *c0 = centroids;
    for (uint32_t s = 0; s < sample_n; s++) {
        float d = dist2_vec_centroid(sample[s], c0);
        nearest[s] = d;
        total += (double)d;
    }

    fprintf(stderr, "kmeans++ init: centroid 1/%u total=%.9g\n", k, total);

    for (uint32_t c = 1; c < k; c++) {
        uint32_t chosen = 0;
        if (total > 0.0) {
            double target = rand_unit53(&seed) * total;
            double acc = 0.0;
            for (uint32_t s = 0; s < sample_n; s++) {
                acc += (double)nearest[s];
                if (acc >= target) { chosen = s; break; }
            }
        } else {
            chosen = (uint32_t)(splitmix64_next(&seed) % sample_n);
        }

        copy_vec_to_centroid(centroids, c, sample[chosen]);

        const float *cc = centroids + (size_t)c * DIM;
        total = 0.0;
        for (uint32_t s = 0; s < sample_n; s++) {
            float d = dist2_vec_centroid(sample[s], cc);
            if (d < nearest[s]) nearest[s] = d;
            total += (double)nearest[s];
        }

        if (((c + 1) % 128u) == 0 || c + 1 == k) {
            fprintf(stderr, "kmeans++ init: centroid %u/%u total=%.9g\n", c + 1, k, total);
        }
    }

    free(nearest);
}

static double compute_inertia(const uint32_t *indices, uint32_t count, const float *centroids, uint32_t k,
                              uint32_t *counts_opt) {
    if (counts_opt) memset(counts_opt, 0, (size_t)k * sizeof(uint32_t));
    double inertia = 0.0;
    for (uint32_t a = 0; a < count; a++) {
        uint32_t idx = indices ? indices[a] : a;
        float d;
        int c = nearest_centroid_with_dist(idx, centroids, k, &d);
        inertia += (double)d;
        if (counts_opt) counts_opt[c]++;
    }
    return inertia;
}

static double lloyd_pass(const uint32_t *indices, uint32_t count, float *centroids, uint32_t k,
                         float *sums, uint32_t *counts, uint64_t *seed, const char *phase, uint32_t iter) {
    memset(sums, 0, (size_t)k * DIM * sizeof(float));
    memset(counts, 0, (size_t)k * sizeof(uint32_t));

    double inertia = 0.0;
    for (uint32_t a = 0; a < count; a++) {
        uint32_t idx = indices ? indices[a] : a;
        float d;
        int c = nearest_centroid_with_dist(idx, centroids, k, &d);
        inertia += (double)d;
        const float *v = vectors + (size_t)idx * DIM;
        float *sum = sums + (size_t)c * DIM;
        for (int j = 0; j < DIM; j++) sum[j] += v[j];
        counts[c]++;
    }

    uint32_t empty = 0;
    for (uint32_t c = 0; c < k; c++) {
        float *cc = centroids + (size_t)c * DIM;
        if (counts[c] == 0) {
            empty++;
            uint32_t pick_pos = (uint32_t)(splitmix64_next(seed) % count);
            uint32_t pick_idx = indices ? indices[pick_pos] : pick_pos;
            copy_vec_to_centroid(centroids, c, pick_idx);
            continue;
        }
        float inv = 1.0f / (float)counts[c];
        float *sum = sums + (size_t)c * DIM;
        for (int j = 0; j < DIM; j++) cc[j] = sum[j] * inv;
    }

    fprintf(stderr, "%s iter %u count=%u inertia=%.9g empty=%u\n", phase, iter, count, inertia, empty);
    return inertia;
}

static void print_cluster_stats_from_counts(const char *prefix, const uint32_t *counts, uint32_t k, uint32_t total_n) {
    uint32_t *sizes = (uint32_t *)xmalloc((size_t)k * sizeof(uint32_t));
    memcpy(sizes, counts, (size_t)k * sizeof(uint32_t));
    qsort(sizes, k, sizeof(uint32_t), cmp_u32_asc);
    uint32_t p50 = sizes[k / 2];
    uint32_t p90 = sizes[(uint32_t)((uint64_t)k * 90 / 100)];
    uint32_t p95 = sizes[(uint32_t)((uint64_t)k * 95 / 100)];
    uint32_t p99 = sizes[(uint32_t)((uint64_t)k * 99 / 100)];
    uint32_t empty = 0;
    for (uint32_t i = 0; i < k; i++) if (sizes[i] == 0) empty++;
    fprintf(stderr, "%s cluster sizes: avg=%.1f p50=%u p90=%u p95=%u p99=%u max=%u empty=%u\n",
            prefix, (double)total_n / (double)k, p50, p90, p95, p99, sizes[k - 1], empty);
    free(sizes);
}

static void train_kmeans_best(float *best_centroids, uint32_t k, uint32_t sample_n,
                              uint32_t iters, uint32_t full_refine_iters,
                              uint32_t restarts, uint64_t seed_base, int use_kmeanspp) {
    if (sample_n > N) sample_n = N;
    if (sample_n < k) sample_n = k;

    float *centroids = (float *)xmalloc((size_t)k * DIM * sizeof(float));
    float *sums = (float *)xcalloc((size_t)k * DIM, sizeof(float));
    uint32_t *counts = (uint32_t *)xcalloc(k, sizeof(uint32_t));
    uint32_t *final_counts = (uint32_t *)xcalloc(k, sizeof(uint32_t));

    double best_inertia = DBL_MAX;

    for (uint32_t r = 0; r < restarts; r++) {
        uint64_t seed = seed_base ^ (0x9e3779b97f4a7c15ULL * (uint64_t)(r + 1));
        fprintf(stderr, "\n=== restart %u/%u seed=%llu sample=%u iters=%u full_refine=%u init=%s ===\n",
                r + 1, restarts, (unsigned long long)seed, sample_n, iters, full_refine_iters,
                use_kmeanspp ? "kmeans++" : "random");

        uint32_t *sample = make_sample(sample_n, seed ^ 0xD1B54A32D192ED03ULL);

        if (use_kmeanspp) init_centroids_kmeanspp(centroids, k, sample, sample_n, seed ^ 0xA24BAED4963EE407ULL);
        else init_centroids_random(centroids, k, sample, sample_n, seed ^ 0xA24BAED4963EE407ULL);

        for (uint32_t it = 0; it < iters; it++) {
            (void)lloyd_pass(sample, sample_n, centroids, k, sums, counts, &seed, "kmeans-sample", it + 1);
        }

        for (uint32_t it = 0; it < full_refine_iters; it++) {
            (void)lloyd_pass(NULL, N, centroids, k, sums, counts, &seed, "kmeans-full", it + 1);
        }

        double inertia = compute_inertia(NULL, N, centroids, k, final_counts);
        print_cluster_stats_from_counts("restart", final_counts, k, N);
        fprintf(stderr, "restart %u/%u final inertia all=%.12g\n", r + 1, restarts, inertia);

        if (inertia < best_inertia) {
            best_inertia = inertia;
            memcpy(best_centroids, centroids, (size_t)k * DIM * sizeof(float));
            fprintf(stderr, "novo melhor restart=%u inertia=%.12g\n", r + 1, best_inertia);
        }

        free(sample);
    }

    double final_inertia = compute_inertia(NULL, N, best_centroids, k, final_counts);
    print_cluster_stats_from_counts("best", final_counts, k, N);
    fprintf(stderr, "melhor inertia final all=%.12g\n", final_inertia);

    free(centroids);
    free(sums);
    free(counts);
    free(final_counts);
}

static int write_exact(FILE *f, const void *ptr, size_t len) { return fwrite(ptr, 1, len, f) == len ? 0 : -1; }

static int write_index(const char *path, float *centroids, int16_t *bbox_min, int16_t *bbox_max,
                       uint32_t *offsets, int16_t *out_vectors, uint8_t *out_labels, uint32_t *out_ids) {
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); return -1; }
    char magic[4] = {'I','V','F','6'};
    uint32_t n = N, k = IVF_K, d = DIM, stride = DIM;
    float scale = FIX_SCALE;
    int rc = 0;
    if (write_exact(f, magic, 4) != 0 ||
        write_exact(f, &n, sizeof(n)) != 0 ||
        write_exact(f, &k, sizeof(k)) != 0 ||
        write_exact(f, &d, sizeof(d)) != 0 ||
        write_exact(f, &stride, sizeof(stride)) != 0 ||
        write_exact(f, &scale, sizeof(scale)) != 0 ||
        write_exact(f, centroids, (size_t)IVF_K * DIM * sizeof(float)) != 0 ||
        write_exact(f, bbox_min, (size_t)IVF_K * DIM * sizeof(int16_t)) != 0 ||
        write_exact(f, bbox_max, (size_t)IVF_K * DIM * sizeof(int16_t)) != 0 ||
        write_exact(f, offsets, (size_t)(IVF_K + 1) * sizeof(uint32_t)) != 0 ||
        write_exact(f, out_vectors, (size_t)N * DIM * sizeof(int16_t)) != 0 ||
        write_exact(f, out_labels, (size_t)N) != 0 ||
        write_exact(f, out_ids, (size_t)N * sizeof(uint32_t)) != 0) rc = -1;
    fclose(f);
    return rc;
}

int main(int argc, char **argv) {
    if (argc < 3) { fprintf(stderr, "uso: %s <references.json|references.json.gz> <index.bin>\n", argv[0]); return 1; }
    fprintf(stderr, "lendo references: %s\n", argv[1]);
    if (parse_references_stream(argv[1]) != 0 || N == 0) { fprintf(stderr, "falha lendo references\n"); return 1; }
    fprintf(stderr, "vetores carregados: %u, memoria float+labels=%.2f MB\n", N, ((double)N * DIM * sizeof(float) + (double)N) / (1024.0 * 1024.0));

    uint32_t k = IVF_K;

    /* Defaults agressivos: tempo de build alto em troca de melhor recall nos primeiros probes. */
    uint32_t sample_n = env_u32("IVF_TRAIN_SAMPLE", N, k, N);
    uint32_t iters = env_u32("IVF_TRAIN_ITERS", 60, 1, 512);
    uint32_t full_refine_iters = env_u32("IVF_FULL_REFINE_ITERS", 3, 0, 128);
    uint32_t restarts = env_u32("IVF_RESTARTS", 4, 1, 128);
    uint64_t seed = env_u64("IVF_SEED", 42ULL);
    uint32_t use_kmeanspp = env_u32("IVF_KMEANSPP", 1, 0, 1);

    fprintf(stderr,
            "treinando kmeans best-of: K=%u sample=%u iters=%u full_refine=%u restarts=%u seed=%llu kmeanspp=%u\n",
            k, sample_n, iters, full_refine_iters, restarts, (unsigned long long)seed, use_kmeanspp);

    float *centroids = (float *)xmalloc((size_t)k * DIM * sizeof(float));
    train_kmeans_best(centroids, k, sample_n, iters, full_refine_iters, restarts, seed, (int)use_kmeanspp);

    uint32_t *assign = (uint32_t *)xmalloc((size_t)N * sizeof(uint32_t));
    uint32_t *counts = (uint32_t *)xcalloc(k, sizeof(uint32_t));
    fprintf(stderr, "atribuindo %u referencias aos %u clusters finais...\n", N, k);
    double assign_inertia = 0.0;
    for (uint32_t i = 0; i < N; i++) {
        float d;
        int c = nearest_centroid_with_dist(i, centroids, k, &d);
        assign_inertia += (double)d;
        assign[i] = (uint32_t)c;
        counts[c]++;
        if ((i % 500000u) == 0 && i) fprintf(stderr, "atribuido %u/%u\n", i, N);
    }
    fprintf(stderr, "assign final inertia=%.12g\n", assign_inertia);
    print_cluster_stats_from_counts("final", counts, k, N);

    uint32_t *offsets = (uint32_t *)xmalloc((size_t)(k + 1) * sizeof(uint32_t));
    offsets[0] = 0;
    for (uint32_t c = 0; c < k; c++) offsets[c + 1] = offsets[c] + counts[c];

    int16_t *out_vectors = (int16_t *)xmalloc((size_t)N * DIM * sizeof(int16_t));
    uint8_t *out_labels = (uint8_t *)xmalloc((size_t)N);
    uint32_t *out_ids = (uint32_t *)xmalloc((size_t)N * sizeof(uint32_t));
    int16_t *bbox_min = (int16_t *)xmalloc((size_t)k * DIM * sizeof(int16_t));
    int16_t *bbox_max = (int16_t *)xmalloc((size_t)k * DIM * sizeof(int16_t));
    order_item_t *order = (order_item_t *)xmalloc((size_t)N * sizeof(order_item_t));

    fprintf(stderr, "ordenando pontos por cluster e distancia ao centroid...\n");
    for (uint32_t i = 0; i < N; i++) {
        uint32_t c = assign[i];
        order[i].idx = i;
        order[i].cluster = c;
        order[i].dist = dist2_vec_centroid(i, centroids + (size_t)c * DIM);
    }
    qsort(order, (size_t)N, sizeof(order_item_t), cmp_order_item);

    for (uint32_t c = 0; c < k; c++) {
        for (int j = 0; j < DIM; j++) {
            bbox_min[(size_t)c * DIM + j] = INT16_MAX;
            bbox_max[(size_t)c * DIM + j] = INT16_MIN;
        }
    }

    fprintf(stderr, "quantizando em ordem otimizada e calculando bounding boxes...\n");
    for (uint32_t pos = 0; pos < N; pos++) {
        uint32_t i = order[pos].idx;
        uint32_t c = order[pos].cluster;
        const float *v = vectors + (size_t)i * DIM;
        int16_t *dst = out_vectors + (size_t)pos * DIM;
        for (int j = 0; j < DIM; j++) {
            int16_t qv = quantize_i16(v[j]);
            dst[j] = qv;
            size_t bi = (size_t)c * DIM + j;
            if (qv < bbox_min[bi]) bbox_min[bi] = qv;
            if (qv > bbox_max[bi]) bbox_max[bi] = qv;
        }
        out_labels[pos] = labels[i];
        out_ids[pos] = i;
    }
    for (uint32_t c = 0; c < k; c++) {
        if (counts[c] == 0) {
            for (int j = 0; j < DIM; j++) {
                bbox_min[(size_t)c * DIM + j] = 0;
                bbox_max[(size_t)c * DIM + j] = 0;
            }
        }
    }

    free(order);
    free(assign);
    free(counts);

    fprintf(stderr, "gravando %s...\n", argv[2]);
    if (write_index(argv[2], centroids, bbox_min, bbox_max, offsets, out_vectors, out_labels, out_ids) != 0) {
        fprintf(stderr, "falha gravando index\n");
        return 1;
    }
    fprintf(stderr, "ok: %s (N=%u K=%u formato=IVF6 compativel)\n", argv[2], N, k);

    free(centroids);
    free(bbox_min);
    free(bbox_max);
    free(offsets);
    free(out_vectors);
    free(out_labels);
    free(out_ids);
    free(vectors);
    free(labels);
    return 0;
}
