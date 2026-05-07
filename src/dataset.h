//
// Created by thiagorigonatti on 29/04/26.
//

#ifndef RINHA_DATASET_H
#define RINHA_DATASET_H
#include "common.h"

typedef struct {
    int n;

    /* Layout quente do runtime: AoSoA por cluster em blocos de 16 pontos.
       Para cada cluster:
         bloco0: dim0[16], dim1[16], ..., dim13[16]
         bloco1: ...
       Isso deixa as 14 dimensões dos 16 pontos atualmente escaneados próximas
       em L1/L2 e alinhadas para AVX2. */
    int16_t *aosoa_block;
    uint32_t *orig_ids;             /* packed e padded: bit31=label, bits0..30=orig_id */
    int cluster_start[IVF_CLUSTERS];/* offset original, só metadado/debug */
    int cluster_end[IVF_CLUSTERS];
    int padded_start[IVF_CLUSTERS]; /* offset em pontos padded/AoSoA */
    int cluster_count[IVF_CLUSTERS];/* quantidade real de pontos */
    int padded_n;

    float *centroids16;             /* IVF_CLUSTERS * DIM_PAD, padded para ranking AVX2 */
    int16_t *bbox_min;              /* IVF_CLUSTERS * DIM */
    int16_t *bbox_max;              /* IVF_CLUSTERS * DIM */
} dataset_t;

extern dataset_t g_dataset;
int dataset_load_index(const char *path);
void dataset_free(void);

#endif
