// The engine core, built natively for the catalog packer (plan 8): every
// catalog pattern is loaded with the same parser and rule checks as the app,
// so the catalog holds exactly what the core accepts.
#include "../../core/rules.c"
#include "../../core/arena.c"
#include "../../core/hashlife.c"
#include "../../core/sched.c"
#include "../../core/render.c"
#include "../../core/step.c"
#include "../../core/formats.c"
#include "../../core/edit.c"
#include "../../core/raster.c"
#include <string.h>
#include <sys/mman.h>

uint8_t *gol_native_base;

int catalog_core_init(void) {
    gol_native_base = (uint8_t *)(uintptr_t)4096;  // layout_bytes needs a base; offsets are relative
    uint64_t bytes = layout_bytes(22, 1);
    void *mapped = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (mapped == MAP_FAILED) return -1;
    gol_native_base = mapped;
    return arena_init(22, 1, false);
}

// Loads one pattern file. Returns GOL_OK and the population, or the error
// code (GOL_ERROR_RULE with the rule error in *detail).
int catalog_core_load(const char *text, size_t length, uint64_t *population, int *detail) {
    int status = load_begin(FORMAT_AUTO);
    for (size_t at = 0; !status && at < length; at += TRANSFER_BYTES) {
        size_t n = length - at < TRANSFER_BYTES ? length - at : TRANSFER_BYTES;
        memcpy(transfer(), text + at, n);
        status = load_feed((uint32_t)n);
    }
    if (!status) status = load_end();
    *detail = engine()->last_rule_error;
    if (status) { load_cancel(); return status; }
    *population = hl_population(load_root(), load_root_level());
    load_cancel();
    return GOL_OK;
}
