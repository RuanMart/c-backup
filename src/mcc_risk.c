//
// Created by thiagorigonatti on 29/04/26.
//

#include "mcc_risk.h"

#define MCC_CODE_COUNT 10000
#define MCC_DEFAULT_RISK 0.50f
#define MCC_MAX_ENTRIES 4096

static float g_mcc_risk_by_code[MCC_CODE_COUNT];
static uint8_t g_mcc_present[MCC_CODE_COUNT];
static int g_mcc_count = 0;

static int mcc_code4(const char *mcc) {
    if (!mcc || strlen(mcc) < 4) return -1;
    if (mcc[0] < '0' || mcc[0] > '9' || mcc[1] < '0' || mcc[1] > '9' || mcc[2] < '0' || mcc[2] > '9' || mcc[3] < '0' || mcc[3] > '9') return -1;
    return (mcc[0]-'0')*1000 + (mcc[1]-'0')*100 + (mcc[2]-'0')*10 + (mcc[3]-'0');
}

static void set_mcc_risk(int code, float risk) {
    if ((unsigned)code >= MCC_CODE_COUNT) return;
    if (!g_mcc_present[code]) {
        if (g_mcc_count >= MCC_MAX_ENTRIES) return;
        g_mcc_present[code] = 1;
        g_mcc_count++;
    }
    g_mcc_risk_by_code[code] = risk;
}

static void reset_table(void) {
    for (int i = 0; i < MCC_CODE_COUNT; i++) {
        g_mcc_risk_by_code[i] = MCC_DEFAULT_RISK;
        g_mcc_present[i] = 0;
    }
    g_mcc_count = 0;
}

static void load_defaults(void) {
    reset_table();
    set_mcc_risk(5411, 0.15f); set_mcc_risk(5812, 0.30f); set_mcc_risk(5912, 0.20f);
    set_mcc_risk(5944, 0.45f); set_mcc_risk(7801, 0.80f); set_mcc_risk(7802, 0.75f);
    set_mcc_risk(7995, 0.85f); set_mcc_risk(4511, 0.35f); set_mcc_risk(5311, 0.25f);
    set_mcc_risk(5999, 0.50f);
}

int mcc_risk_load(const char *path) {
    load_defaults();
    FILE *f = fopen(path, "rb");
    if (!f) {
        fprintf(stderr, "mcc_risk: usando tabela default; nao abriu %s\n", path);
        return -1;
    }
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return -1; }
    long sz = ftell(f);
    if (sz <= 0 || sz > 1024 * 1024) { fclose(f); return -1; }
    rewind(f);
    char *buf = (char *)malloc((size_t)sz + 1);
    if (!buf) { fclose(f); return -1; }
    fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[sz] = 0;

    int loaded = 0;
    char *p = buf;
    while ((p = strchr(p, '"')) != NULL) {
        p++;
        if (!(p[0] >= '0' && p[0] <= '9' && p[1] >= '0' && p[1] <= '9' && p[2] >= '0' && p[2] <= '9' && p[3] >= '0' && p[3] <= '9' && p[4] == '"')) continue;
        int code = (p[0]-'0')*1000 + (p[1]-'0')*100 + (p[2]-'0')*10 + (p[3]-'0');
        char *colon = strchr(p + 4, ':');
        if (!colon) break;
        float risk = strtof(colon + 1, NULL);
        set_mcc_risk(code, risk);
        loaded++;
        p = colon + 1;
    }
    free(buf);
    fprintf(stderr, "mcc_risk: carregados/atualizados=%d total=%d arquivo=%s\n", loaded, g_mcc_count, path);
    return 0;
}

float mcc_risk_get_code(int code) {
    if ((unsigned)code >= MCC_CODE_COUNT) return MCC_DEFAULT_RISK;
    return g_mcc_risk_by_code[code];
}

float mcc_risk_get(const char *mcc) {
    return mcc_risk_get_code(mcc_code4(mcc));
}
