#include "rules.h"

static char lower(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }
static bool is_digit(char c) { return c >= '0' && c <= '9'; }
static bool is_space(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n'; }

// Reads a run of digits 0-8 into a bit set. Letters right after a digit mean
// an isotropic non-totalistic rule (B2a/S12...), which is not supported.
static int digits(const char *s, size_t n, size_t *i, uint16_t *set) {
    while (*i < n && is_digit(s[*i])) {
        int d = s[*i] - '0';
        if (d > 8) return RULE_ERROR_NEIGHBOURHOOD;
        *set |= (uint16_t)(1u << d);
        ++*i;
        if (*i < n) {
            char c = lower(s[*i]);
            if (c == '-' || (c >= 'a' && c <= 'z' && c != 'b' && c != 's' && c != 'h' && c != 'v'))
                return RULE_ERROR_NOT_TOTALISTIC;
        }
    }
    return RULE_OK;
}

static bool number(const char *s, size_t n, size_t *i, uint32_t *value) {
    if (*i >= n || !is_digit(s[*i])) return false;
    uint64_t v = 0;
    while (*i < n && is_digit(s[*i])) {
        v = v * 10 + (uint64_t)(s[*i] - '0');
        if (v > 0x7fffffff) return false;
        ++*i;
    }
    *value = (uint32_t)v;
    return true;
}

static int suffix(const char *s, size_t n, size_t i, Rule *rule) {
    if (i == n) return RULE_OK;
    if (s[i] != ':') return RULE_ERROR_SYNTAX;
    ++i;
    if (i >= n) return RULE_ERROR_SYNTAX;
    char kind = lower(s[i++]);
    if (kind != 't' && kind != 'p') return RULE_ERROR_TOPOLOGY;
    uint32_t w = 0, h = 0;
    if (!number(s, n, &i, &w)) return RULE_ERROR_TOPOLOGY;
    if (i < n && s[i] == ',') {
        ++i;
        // Golly's shifted/twisted tori ("T30+5,20" or "K...") are not supported.
        if (!number(s, n, &i, &h)) return RULE_ERROR_TOPOLOGY;
    } else h = w;
    // At most 4096 cells per side: the raster engine's limit (RASTER_MAX_SIDE).
    if (i != n || w == 0 || h == 0 || w > 4096 || h > 4096) return RULE_ERROR_TOPOLOGY;
    rule->topology = kind == 't' ? TOPOLOGY_TORUS : TOPOLOGY_PLANE;
    rule->width = w;
    rule->height = h;
    return RULE_OK;
}

int rule_parse(const char *text, size_t length, Rule *out) {
    // Trim whitespace.
    while (length && is_space(text[0])) { ++text; --length; }
    while (length && is_space(text[length - 1])) --length;
    if (!length || length > 128) return RULE_ERROR_SYNTAX;
    Rule rule = {0};
    size_t colon = length;
    for (size_t k = 0; k < length; ++k) if (text[k] == ':') { colon = k; break; }

    // Named rules.
    static const char life[] = "life", conway[] = "conway's life";
    bool named = false;
    for (int which = 0; which < 2 && !named; ++which) {
        const char *word = which ? conway : life;
        size_t len = which ? sizeof conway - 1 : sizeof life - 1;
        if (colon == len) {
            bool same = true;
            for (size_t k = 0; k < len; ++k) if (lower(text[k]) != word[k]) { same = false; break; }
            if (same) { rule = rule_life(); named = true; }
        }
    }
    if (!named) {
        const char *s = text; size_t n = colon, i = 0;
        // Reject other neighbourhoods and multi-state rules early.
        for (size_t k = 0; k < n; ++k) {
            char c = lower(s[k]);
            if (c == 'h' || c == 'v' || c == 'r' || c == 'n' || c == '#') return RULE_ERROR_NEIGHBOURHOOD;
            if (c == 'g' || c == 'c') return RULE_ERROR_STATES;
        }
        int slashes = 0;
        for (size_t k = 0; k < n; ++k) if (s[k] == '/') ++slashes;
        if (slashes > 1) return RULE_ERROR_STATES;
        char first = lower(s[0]);
        if (first == 'b' || first == 's') {
            // B.../S... in either order, with or without a slash.
            bool seenB = false, seenS = false;
            while (i < n) {
                char c = lower(s[i]);
                if (c == '/') { ++i; continue; }
                if (c == 'b' && !seenB) { seenB = true; ++i; int e = digits(s, n, &i, &rule.birth); if (e) return e; }
                else if (c == 's' && !seenS) { seenS = true; ++i; int e = digits(s, n, &i, &rule.survive); if (e) return e; }
                else return RULE_ERROR_SYNTAX;
            }
            if (!seenB || !seenS) return RULE_ERROR_SYNTAX;
        } else if (is_digit(first) || first == '/') {
            // Survival/birth, the Golly/MCell "23/3" notation.
            int e = digits(s, n, &i, &rule.survive);
            if (e) return e;
            if (i >= n || s[i] != '/') return RULE_ERROR_SYNTAX;
            ++i;
            e = digits(s, n, &i, &rule.birth);
            if (e) return e;
            if (i != n) return RULE_ERROR_SYNTAX;
        } else return RULE_ERROR_SYNTAX;
    }
    int e = suffix(text, length, colon, &rule);
    if (e) return e;
    if (rule.birth & 1u) return RULE_ERROR_B0;
    *out = rule;
    return RULE_OK;
}

static size_t put_uint(char *out, size_t at, uint32_t v) {
    char digits[12]; int n = 0;
    do { digits[n++] = (char)('0' + v % 10); v /= 10; } while (v);
    while (n) out[at++] = digits[--n];
    return at;
}

size_t rule_format(const Rule *rule, char *out, size_t capacity) {
    if (capacity < 48) return 0;
    size_t at = 0;
    out[at++] = 'B';
    for (int d = 0; d <= 8; ++d) if (rule->birth & (1u << d)) out[at++] = (char)('0' + d);
    out[at++] = '/';
    out[at++] = 'S';
    for (int d = 0; d <= 8; ++d) if (rule->survive & (1u << d)) out[at++] = (char)('0' + d);
    if (rule->topology != TOPOLOGY_INFINITE) {
        out[at++] = ':';
        out[at++] = rule->topology == TOPOLOGY_TORUS ? 'T' : 'P';
        at = put_uint(out, at, rule->width);
        out[at++] = ',';
        at = put_uint(out, at, rule->height);
    }
    return at;
}
