// Derives the megacell display deltas (plan 7, see core/mega.c) from the
// template: a soup megafied from the template runs one megatick of natural
// evolution under Life; the XOR of every natural boundary tile with its
// rebuild depends only on the tile's own state. Writes both deltas (OFF at
// tile (0, 0), ON at tile (1, 0)) as RLE, without the lookup table's eater
// boxes, which depend on the rule.
//
// Usage: megacell-display p1megacell.rle megacell-display.rle
#include "../../core/rules.c"
#include "../../core/arena.c"
#include "../../core/hashlife.c"
#include "../../core/sched.c"
#include "../../core/render.c"
#include "../../core/step.c"
#include "../../core/formats.c"
#include "../../core/edit.c"
#include "../../core/raster.c"
#include "../../core/mega.c"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>

uint8_t *gol_native_base;
static FILE *out;
static void write_out(const uint8_t *data, uint32_t length) { fwrite(data, 1, length, out); }

// A 16 x 16 soup (fixed): ON and OFF megacells in every neighbourhood.
static const char SOUP[] =
    "x = 16, y = 16, rule = B3/S23\n"
    "boboobbbbbbboobb$bobbbobobbbbbbbb$obbbbbbbbbbbbbbb$obobbbbbobbbbbbb$oobbbobbboooboob$"
    "bbobbbbbobbbbboo$bobbbbbbbbbbbbbb$bboobbbbbobobobb$bboobbbbobbbobbo$obbbbbbobbbbbbob$"
    "bbbbbobbbbbbbbbb$bbbooobobbbbbobb$bbbobbbbbbobbbbb$bbbbbbbbbobbbbbb$obbbbbobbbobbbbb$"
    "bbbbbbbbbbbbbobb!\n";

static int load_text(const char *text, size_t n, uint32_t *hold) {
    int s = load_begin(FORMAT_AUTO);
    for (size_t at = 0; !s && at < n; at += TRANSFER_BYTES) {
        size_t k = n - at < TRANSFER_BYTES ? n - at : TRANSFER_BYTES;
        memcpy(transfer(), text + at, k);
        s = load_feed((uint32_t)k);
    }
    if (!s) s = load_end();
    if (s) { load_cancel(); return s; }
    *hold = root_acquire_level(load_root(), load_root_level());
    load_cancel();
    return *hold ? 0 : GOL_ERROR_MEMORY;
}

static uint32_t tile_of(uint32_t root, uint32_t level, int64_t i, int64_t j) {
    return node_at_cell(root, level, i * MEGA_SIZE, j * MEGA_SIZE, MEGA_LEVEL);
}

static int fail(const char *message) { fprintf(stderr, "megacell-display: %s\n", message); return 1; }

int main(int argc, char **argv) {
    if (argc != 3) return fail("usage: megacell-display TEMPLATE.rle OUT.rle");
    gol_native_base = (uint8_t *)(uintptr_t)4096;  // layout_bytes needs a base; offsets are relative
    uint64_t bytes = layout_bytes(26, 1);
    void *mapped = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (mapped == MAP_FAILED) return fail("no memory");
    gol_native_base = mapped;
    if (arena_init(26, 1, false)) return fail("arena");

    FILE *f = fopen(argv[1], "rb");
    if (!f) return fail("template missing");
    fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
    char *text = malloc((size_t)n);
    if (!text || fread(text, 1, (size_t)n, f) != (size_t)n) return fail("template unreadable");
    fclose(f);
    uint32_t template, meta;
    if (load_text(text, (size_t)n, &template) || mega_set_template(template)) return fail("template rejected");
    if (load_text(SOUP, sizeof SOUP - 1, &meta)) return fail("soup rejected");

    Engine *e = engine();
    Universe *u = &e->universe;
    Worker *w = coordinator();
    Rule life = rule_life();
    int64_t x0, y0, x1, y1;
    hl_bounds(e->root_node[meta], e->root_level[meta], &x0, &y0, &x1, &y1);
    int64_t i0 = x0 - 2, j0 = y0 - 2, i1 = x1 + 2, j1 = y1 + 2;
    if (mega_build(meta, &life, i0, j0, i1, j1)) return fail("build");
    if (step_run_inline(24)) return fail("step");
    uint32_t natural = root_acquire_level(u->root, u->level);
    uint32_t next = mega_read(0);
    if (!next || mega_build(next, &life, i0, j0, i1, j1)) return fail("rebuild");

    // Interior tiles only: the outer ring misses neighbours.
    uint32_t delta[2] = {0, 0};
    int count[2] = {0, 0};
    for (int64_t j = j0 + 1; j < j1; ++j)
        for (int64_t i = i0 + 1; i < i1; ++i) {
            uint32_t x = combine(w, tile_of(e->root_node[natural], e->root_level[natural], i, j),
                                 tile_of(u->root, u->level, i, j), MEGA_LEVEL, COMBINE_XOR);
            int on = hl_get_cell(e->root_node[next], e->root_level[next], i, j);
            if (!delta[on]) delta[on] = x;
            else if (delta[on] != x) return fail("the deltas differ between tiles");
            ++count[on];
        }
    if (count[0] < 20 || count[1] < 20) return fail("too few tiles of a state");
    for (int s = 0; s < 2; ++s) {
        for (uint32_t k = 0; k < 512; ++k)
            for (int64_t y = mega_slot_y(k) - 2; y <= mega_slot_y(k) + 13; ++y)
                for (int64_t x = mega_slot_x(k) - 2; x <= mega_slot_x(k) + 13; ++x)
                    delta[s] = tile_set(w, delta[s], x, y, 0);
    }
    if (!tile_shows(delta[1])) return fail("the ON delta lacks the probe block");
    if (hl_memory_failed()) return fail("out of memory");

    // OFF at tile (0, 0), ON at tile (1, 0): the south-east quadrant of a
    // level-17 root centred on (0, 0).
    uint32_t e15 = hl_empty(MEGA_LEVEL), e16 = hl_empty(MEGA_LEVEL + 1);
    uint32_t pair = hl_node(w, delta[0], delta[1], e15, e15, MEGA_LEVEL + 1);
    uint32_t root = hl_node(w, e16, e16, e16, pair, MEGA_LEVEL + 2);
    out = fopen(argv[2], "wb");
    if (!out) return fail("cannot write");
    gol_native_write = write_out;
    if (save_pattern(FORMAT_RLE, root, MEGA_LEVEL + 2, 0)) return fail("save");
    if (fclose(out)) return fail("write");
    printf("megacell-display: %d OFF and %d ON tiles agree; deltas of %llu and %llu cells\n", count[0], count[1],
           (unsigned long long)hl_population(delta[0], MEGA_LEVEL), (unsigned long long)hl_population(delta[1], MEGA_LEVEL));
    return 0;
}
