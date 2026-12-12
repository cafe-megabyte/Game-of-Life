// The hottest path (plan 6.1): advance a 32x32 block by 1..8 generations and
// return its centre 16x16. Hashlife's base case and the raster engine (6.3)
// both use this kernel.
//
// Layout: row r is one 32-bit word, bit x is column x (x grows to the right,
// r grows downwards). One v128 holds four consecutive rows.
//
//   - Horizontal neighbours come from bit shifts within a lane: (row << 1)
//     moves column x-1 to x, (row >> 1) moves column x+1 to x.
//   - Vertical neighbours come from adjacent rows: a shuffle across the lanes
//     of two neighbouring vectors.
//
// The count is bit-sliced: a 2-bit horizontal sum per row (three cells,
// including the cell itself), then a 4-bit vertical sum of three such rows,
// i.e. the 3x3 total c9 = neighbours + self. All 8 vectors stay in registers
// for up to 8 generations; the valid border shrinks by one cell per
// generation, so after n <= 8 generations the centre 16x16 is exact.
#ifndef GOL_KERNEL_SIMD_H
#define GOL_KERNEL_SIMD_H

#include "platform.h"
#include "rules.h"

typedef uint32_t v4u __attribute__((vector_size(16), aligned(16)));
typedef uint16_t v8h __attribute__((vector_size(16), aligned(16)));

// Rule masks for the generic path: for c9 in 0..9 a lane mask that is all
// ones when a dead cell with c9 neighbours is born (born[c9]) or a live cell
// with c9 - 1 neighbours survives (keep[c9]).
typedef struct KernelRule {
    uint32_t born[10];
    uint32_t keep[10];
    uint32_t is_life;
    uint32_t reserved[3];
} KernelRule;

GOL_INLINE void kernel_rule_init(KernelRule *k, const Rule *rule) {
    for (int c = 0; c < 10; ++c) {
        k->born[c] = (c <= 8 && (rule->birth >> c) & 1) ? 0xffffffffu : 0;
        k->keep[c] = (c >= 1 && (rule->survive >> (c - 1)) & 1) ? 0xffffffffu : 0;
    }
    k->is_life = rule_is_life(rule);
}

GOL_INLINE v4u k_up(v4u prev, v4u cur) { return __builtin_shufflevector(prev, cur, 3, 4, 5, 6); }
GOL_INLINE v4u k_down(v4u cur, v4u next) { return __builtin_shufflevector(cur, next, 1, 2, 3, 4); }

// One generation over `count` vectors (4 rows each). Rows outside the block
// read as zero; their results are garbage and lie in the shrinking border.
GOL_INLINE void kernel_generation(v4u *v, int count, const KernelRule *rule) {
    v4u h0[8], h1[8];
    for (int j = 0; j < count; ++j) {
        v4u a = v[j] << 1, b = v[j], c = v[j] >> 1;
        v4u ab = a ^ b;
        h0[j] = ab ^ c;
        h1[j] = (a & b) | (ab & c);
    }
    const v4u zero = {0, 0, 0, 0};
    v4u next[8];
    for (int j = 0; j < count; ++j) {
        v4u u0 = k_up(j ? h0[j - 1] : zero, h0[j]), u1 = k_up(j ? h1[j - 1] : zero, h1[j]);
        v4u d0 = k_down(h0[j], j + 1 < count ? h0[j + 1] : zero), d1 = k_down(h1[j], j + 1 < count ? h1[j + 1] : zero);
        v4u m0 = h0[j], m1 = h1[j];
        // bit 0: full adder of u0, m0, d0 -> s0, carry c0 (weight 2)
        v4u x0 = u0 ^ m0;
        v4u s0 = x0 ^ d0;
        v4u c0 = (u0 & m0) | (x0 & d0);
        // weight 2: u1 + m1 + d1 + c0
        v4u x1 = u1 ^ m1;
        v4u t = x1 ^ d1;
        v4u c1 = (u1 & m1) | (x1 & d1);  // weight 4
        v4u s1 = t ^ c0;
        v4u c2 = t & c0;                  // weight 4
        v4u s2 = c1 ^ c2;
        v4u s3 = c1 & c2;                 // weight 8
        v4u self = v[j];
        v4u out;
        if (rule->is_life) {
            // c9 == 3, or c9 == 4 and alive.
            out = ~s3 & ((s0 & s1 & ~s2) | (self & ~s0 & ~s1 & s2));
        } else {
            out = zero;
            for (int c = 0; c < 10; ++c) {
                uint32_t born = rule->born[c], keep = rule->keep[c];
                if (!(born | keep)) continue;
                v4u e0 = (c & 1) ? s0 : ~s0, e1 = (c & 2) ? s1 : ~s1;
                v4u e2 = (c & 4) ? s2 : ~s2, e3 = (c & 8) ? s3 : ~s3;
                v4u eq = e0 & e1 & e2 & e3;
                v4u bm = {born, born, born, born}, km = {keep, keep, keep, keep};
                out |= eq & ((~self & bm) | (self & km));
            }
        }
        next[j] = out;
    }
    for (int j = 0; j < count; ++j) v[j] = next[j];
}

// Advances the 32x32 block `rows` by `gens` (1..8) generations and writes
// the centre 16x16 (rows 8..23, columns 8..23) to `out`.
GOL_INLINE void kernel_step32(const uint32_t rows[32], uint16_t out[16], unsigned gens, const KernelRule *rule) {
    v4u v[8];
    __builtin_memcpy(v, rows, sizeof v);
    // The valid rows shrink by one per generation; the vectors that only hold
    // border rows still have to be computed because the centre reads them.
    for (unsigned g = 0; g < gens; ++g) kernel_generation(v, 8, rule);
    for (int j = 0; j < 4; ++j) {
        v4u centre = (v[2 + j] >> 8) & 0xffffu;
        out[4 * j + 0] = (uint16_t)centre[0];
        out[4 * j + 1] = (uint16_t)centre[1];
        out[4 * j + 2] = (uint16_t)centre[2];
        out[4 * j + 3] = (uint16_t)centre[3];
    }
}

// Assembles a 32x32 block from four 16x16 leaves (16 rows of 16 bits each).
GOL_INLINE void kernel_assemble(const uint16_t *nw, const uint16_t *ne, const uint16_t *sw, const uint16_t *se, uint32_t rows[32]) {
    for (int r = 0; r < 16; ++r) {
        rows[r] = (uint32_t)nw[r] | ((uint32_t)ne[r] << 16);
        rows[16 + r] = (uint32_t)sw[r] | ((uint32_t)se[r] << 16);
    }
}

#endif
