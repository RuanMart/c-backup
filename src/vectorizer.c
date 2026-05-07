//
// Created by thiagorigonatti on 29/04/26.
//

#include "vectorizer.h"
#include "config.h"
#include "mcc_risk.h"

typedef struct {
    char *ptr;
    size_t len;
} str_view_t;

#define LIT(x) x, sizeof(x) - 1

static inline char *skip_ws(char *p, char *end) {
    while (p < end && (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t')) p++;
    return p;
}

static inline char *find_char_range(char *start, char *end, char ch) {
    for (char *p = start; p < end && *p; p++) if (*p == ch) return p;
    return NULL;
}

static inline char *find_lit_range(char *start, char *end, const char *lit, size_t lit_len) {
    if (unlikely(!start || !end || start >= end || lit_len == 0)) return NULL;
#if defined(_GNU_SOURCE)
    return (char *)memmem(start, (size_t)(end - start), lit, lit_len);
#else
    size_t n = (size_t)(end - start);
    if (n < lit_len) return NULL;
    for (size_t i = 0; i + lit_len <= n; i++) {
        if (memcmp(start + i, lit, lit_len) == 0) return start + i;
    }
    return NULL;
#endif
}

static char *matching_brace(char *open, char *end) {
    if (!open || open >= end || *open != '{') return NULL;
    int depth = 0;
    bool in_str = false, esc = false;
    for (char *p = open; p < end && *p; p++) {
        char c = *p;
        if (in_str) {
            if (esc) esc = false;
            else if (c == '\\') esc = true;
            else if (c == '"') in_str = false;
            continue;
        }
        if (c == '"') in_str = true;
        else if (c == '{') depth++;
        else if (c == '}') { depth--; if (depth == 0) return p + 1; }
    }
    return NULL;
}

static bool object_range_lit(char *start, char *end, const char *key_lit, size_t key_len, char **obj_start, char **obj_end) {
    char *k = find_lit_range(start, end, key_lit, key_len);
    if (!k) return false;
    char *colon = find_char_range(k + (ptrdiff_t)key_len, end, ':');
    if (!colon) return false;
    char *p = skip_ws(colon + 1, end);
    if (p >= end || *p != '{') return false;
    char *close = matching_brace(p, end);
    if (!close) return false;
    *obj_start = p;
    *obj_end = close;
    return true;
}

static bool json_number_lit(char *start, char *end, const char *key_lit, size_t key_len, float *out) {
    char *k = find_lit_range(start, end, key_lit, key_len);
    if (!k) return false;
    char *colon = find_char_range(k + (ptrdiff_t)key_len, end, ':');
    if (!colon) return false;
    char *p = skip_ws(colon + 1, end);
    if (p >= end) return false;
    char *endptr = p;
    float v = strtof(p, &endptr);
    if (endptr == p) return false;
    *out = v;
    return true;
}

static bool json_bool_lit(char *start, char *end, const char *key_lit, size_t key_len, int *out) {
    char *k = find_lit_range(start, end, key_lit, key_len);
    if (!k) return false;
    char *colon = find_char_range(k + (ptrdiff_t)key_len, end, ':');
    if (!colon) return false;
    char *p = skip_ws(colon + 1, end);
    if (p + 4 <= end && memcmp(p, "true", 4) == 0) { *out = 1; return true; }
    if (p + 5 <= end && memcmp(p, "false", 5) == 0) { *out = 0; return true; }
    return false;
}

static bool json_string_view_lit(char *start, char *end, const char *key_lit, size_t key_len, str_view_t *out) {
    char *k = find_lit_range(start, end, key_lit, key_len);
    if (!k) return false;
    char *colon = find_char_range(k + (ptrdiff_t)key_len, end, ':');
    if (!colon) return false;
    char *p = skip_ws(colon + 1, end);
    if (p >= end || *p != '"') return false;
    p++;
    char *s = p;
    while (p < end && *p && *p != '"') p++;
    if (p >= end || *p != '"') return false;
    out->ptr = s;
    out->len = (size_t)(p - s);
    return true;
}

static bool array_contains_string_view_lit(char *start, char *end, const char *key_lit, size_t key_len, str_view_t needle) {
    char *k = find_lit_range(start, end, key_lit, key_len);
    if (!k) return false;
    char *colon = find_char_range(k + (ptrdiff_t)key_len, end, ':');
    if (!colon) return false;
    char *lb = find_char_range(colon, end, '[');
    if (!lb) return false;
    char *p = lb + 1;
    while (p < end && *p) {
        p = skip_ws(p, end);
        if (p >= end || *p == ']') break;
        if (*p == '"') {
            p++;
            char *s = p;
            while (p < end && *p && *p != '"') p++;
            size_t len = (size_t)(p - s);
            if (len == needle.len && memcmp(s, needle.ptr, len) == 0) return true;
            if (p < end && *p == '"') p++;
        } else {
            p++;
        }
    }
    return false;
}

static inline int digit2(const char *s) {
    return (s[0] - '0') * 10 + (s[1] - '0');
}

static inline int iso_year(const char *s) { return (s[0]-'0')*1000 + (s[1]-'0')*100 + (s[2]-'0')*10 + (s[3]-'0'); }
static inline int iso_month(const char *s) { return digit2(s + 5); }
static inline int iso_day(const char *s) { return digit2(s + 8); }
static inline int iso_hour_utc(const char *s) { int h = digit2(s + 11); if (h < 0) return 0; if (h > 23) return 23; return h; }
static inline int iso_minute(const char *s) { return digit2(s + 14); }
static inline int iso_second(const char *s) { return digit2(s + 17); }

static int64_t days_from_civil(int y, unsigned m, unsigned d) {
    y -= m <= 2;
    const int era = (y >= 0 ? y : y - 399) / 400;
    const unsigned yoe = (unsigned)(y - era * 400);
    const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    return (int64_t)era * 146097 + (int64_t)doe - 719468;
}

typedef struct {
    int hour;
    int weekday;
    int64_t epoch;
} parsed_iso_t;

static inline parsed_iso_t parse_iso_fast(const char *s) {
    int y = iso_year(s);
    unsigned m = (unsigned)iso_month(s);
    unsigned d = (unsigned)iso_day(s);
    int64_t days = days_from_civil(y, m, d);
    int hour = iso_hour_utc(s);
    int w = (int)((days + 3) % 7);
    if (w < 0) w += 7;
    parsed_iso_t out;
    out.hour = hour;
    out.weekday = w;
    out.epoch = days * 86400 + hour * 3600 + iso_minute(s) * 60 + iso_second(s);
    return out;
}

static inline long minutes_between_abs_epoch(int64_t a, int64_t b) {
    int64_t diff = a - b;
    if (diff < 0) diff = -diff;
    return (long)(diff / 60);
}

static inline int mcc_code4_view(str_view_t mcc) {
    const char *p = mcc.ptr;
    if (!p || mcc.len < 4) return -1;
    if (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9' ||
        p[2] < '0' || p[2] > '9' || p[3] < '0' || p[3] > '9') return -1;
    return (p[0]-'0')*1000 + (p[1]-'0')*100 + (p[2]-'0')*10 + (p[3]-'0');
}

int vectorizer_build(char *body, size_t body_len, float q[DIM]) {
    char *end = body + body_len;
    char *transaction = NULL, *transaction_end = NULL;
    char *customer = NULL, *customer_end = NULL;
    char *merchant = NULL, *merchant_end = NULL;
    char *terminal = NULL, *terminal_end = NULL;

    if (unlikely(!object_range_lit(body, end, LIT("\"transaction\""), &transaction, &transaction_end))) return -1;
    if (unlikely(!object_range_lit(body, end, LIT("\"customer\""), &customer, &customer_end))) return -1;
    if (unlikely(!object_range_lit(body, end, LIT("\"merchant\""), &merchant, &merchant_end))) return -1;
    if (unlikely(!object_range_lit(body, end, LIT("\"terminal\""), &terminal, &terminal_end))) return -1;

    float amount = 0.0f, installments = 0.0f, customer_avg_amount = 0.0f, tx_count_24h = 0.0f;
    float merchant_avg_amount = 0.0f, km_from_home = 0.0f;
    int is_online = 0, card_present = 0;
    str_view_t requested_at = {0}, merchant_id = {0}, mcc = {0};

    if (unlikely(!json_number_lit(transaction, transaction_end, LIT("\"amount\""), &amount))) return -1;
    if (unlikely(!json_number_lit(transaction, transaction_end, LIT("\"installments\""), &installments))) return -1;
    if (unlikely(!json_string_view_lit(transaction, transaction_end, LIT("\"requested_at\""), &requested_at))) return -1;
    if (unlikely(!json_number_lit(customer, customer_end, LIT("\"avg_amount\""), &customer_avg_amount))) return -1;
    if (unlikely(!json_number_lit(customer, customer_end, LIT("\"tx_count_24h\""), &tx_count_24h))) return -1;
    if (unlikely(!json_string_view_lit(merchant, merchant_end, LIT("\"id\""), &merchant_id))) return -1;
    if (unlikely(!json_string_view_lit(merchant, merchant_end, LIT("\"mcc\""), &mcc))) return -1;
    if (unlikely(!json_number_lit(merchant, merchant_end, LIT("\"avg_amount\""), &merchant_avg_amount))) return -1;
    if (unlikely(!json_bool_lit(terminal, terminal_end, LIT("\"is_online\""), &is_online))) return -1;
    if (unlikely(!json_bool_lit(terminal, terminal_end, LIT("\"card_present\""), &card_present))) return -1;
    if (unlikely(!json_number_lit(terminal, terminal_end, LIT("\"km_from_home\""), &km_from_home))) return -1;

    parsed_iso_t requested_time = parse_iso_fast(requested_at.ptr);

    float minutes_since_last_tx = -1.0f;
    float km_from_last_tx = -1.0f;
    char *lt_key = find_lit_range(body, end, LIT("\"last_transaction\""));
    if (lt_key) {
        char *colon = find_char_range(lt_key + (ptrdiff_t)(sizeof("\"last_transaction\"") - 1), end, ':');
        if (colon) {
            char *p = skip_ws(colon + 1, end);
            if (p < end && *p == '{') {
                char *lt_end = matching_brace(p, end);
                if (unlikely(!lt_end)) return -1;
                str_view_t last_ts = {0};
                float km_from_current = 0.0f;
                if (unlikely(!json_string_view_lit(p, lt_end, LIT("\"timestamp\""), &last_ts))) return -1;
                if (unlikely(!json_number_lit(p, lt_end, LIT("\"km_from_current\""), &km_from_current))) return -1;
                parsed_iso_t last_time = parse_iso_fast(last_ts.ptr);
                long mins = minutes_between_abs_epoch(requested_time.epoch, last_time.epoch);
                minutes_since_last_tx = clamp01((float)mins / 1440.0f);
                km_from_last_tx = clamp01(km_from_current / g_cfg.km_divisor);
            }
        }
    }

    /* Mantem o comportamento anterior do buffer merchant_id[64]: ids maiores
       eram truncados para 63 bytes antes da comparacao em known_merchants. */
    str_view_t merchant_id_cmp = merchant_id;
    if (merchant_id_cmp.len > 63) merchant_id_cmp.len = 63;
    bool known_merchant = array_contains_string_view_lit(customer, customer_end, LIT("\"known_merchants\""), merchant_id_cmp);
    float unknown_merchant = known_merchant ? 0.0f : 1.0f;
    float amount_vs_avg = 1.0f;
    if (likely(customer_avg_amount > 0.0f)) amount_vs_avg = clamp01((amount / customer_avg_amount) / 10.0f);

    q[0]  = clamp01(amount / g_cfg.amount_divisor);
    q[1]  = clamp01(installments / g_cfg.installments_divisor);
    q[2]  = amount_vs_avg;
    q[3]  = clamp01((float)requested_time.hour / 23.0f);
    q[4]  = clamp01((float)requested_time.weekday / 6.0f);
    q[5]  = minutes_since_last_tx;
    q[6]  = km_from_last_tx;
    q[7]  = clamp01(km_from_home / g_cfg.km_divisor);
    q[8]  = clamp01(tx_count_24h / g_cfg.tx24h_divisor);
    q[9]  = is_online ? 1.0f : 0.0f;
    q[10] = card_present ? 1.0f : 0.0f;
    q[11] = unknown_merchant;
    q[12] = mcc_risk_get_code(mcc_code4_view(mcc));
    q[13] = clamp01(merchant_avg_amount / g_cfg.merchant_amount_divisor);
    return 0;
}
