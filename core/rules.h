// Life-like B/S rules (plan 6.1): the single source of truth for which rules
// the engines support. The catalog build links this file natively (plan 8).
#ifndef GOL_RULES_H
#define GOL_RULES_H

#include "platform.h"

enum {
    RULE_OK = 0,
    RULE_ERROR_SYNTAX = 1,          // not a rule string at all
    RULE_ERROR_B0 = 2,              // B0 rules are out of scope for v1
    RULE_ERROR_NOT_TOTALISTIC = 3,  // isotropic non-totalistic (e.g. B2a)
    RULE_ERROR_NEIGHBOURHOOD = 4,   // hexagonal, von Neumann, LtL, ...
    RULE_ERROR_STATES = 5,          // Generations and other multi-state rules
    RULE_ERROR_TOPOLOGY = 6,        // unsupported bounded-grid suffix
};

enum { TOPOLOGY_INFINITE = 0, TOPOLOGY_TORUS = 1, TOPOLOGY_PLANE = 2 };

typedef struct Rule {
    uint16_t birth;    // bit n: a dead cell with n neighbours is born
    uint16_t survive;  // bit n: a live cell with n neighbours survives
    uint8_t topology;  // TOPOLOGY_*
    uint8_t reserved[3];
    uint32_t width, height;  // bounded grid size (0 = unbounded in that axis)
} Rule;

// Parses `text` (length `length`, not NUL-terminated). Accepted forms:
// "B3/S23", "b3s23", "S23/B3", "23/3" (survival/birth), "Life", plus an
// optional bounded-grid suffix ":T100,80" (torus) or ":P100,80" (plane).
int rule_parse(const char *text, size_t length, Rule *out);

// Writes the canonical form "B3/S23" (plus suffix) and returns its length.
// `capacity` must be at least 48.
size_t rule_format(const Rule *rule, char *out, size_t capacity);

GOL_INLINE Rule rule_life(void) { Rule r = {0}; r.birth = 1u << 3; r.survive = (1u << 2) | (1u << 3); return r; }
GOL_INLINE bool rule_is_life(const Rule *r) { return r->birth == (1u << 3) && r->survive == ((1u << 2) | (1u << 3)); }
GOL_INLINE bool rule_equal(const Rule *a, const Rule *b) {
    return a->birth == b->birth && a->survive == b->survive && a->topology == b->topology &&
        a->width == b->width && a->height == b->height;
}

#endif
