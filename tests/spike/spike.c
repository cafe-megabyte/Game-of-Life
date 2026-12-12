// Milestone 0 thread spike: atomics, wait/notify, separate stacks, large memory.
// Built like the engine (one translation unit, no libc) and rewritten by
// wasm-threads. Exercised by tests/spike/index.html and tests/spike-check.js.
#include <stdint.h>

#define EXPORT(name) __attribute__((export_name(#name)))

static const uint32_t constant_table[4] = {0x01234567u, 0x89abcdefu, 0xdeadbeefu, 0x0badf00du};

EXPORT(abi_version) uint32_t abi_version(void) { return 1; }

// Checks that the passive data segment was copied into shared memory.
EXPORT(constant_checksum) uint32_t constant_checksum(uint32_t count) {
    uint32_t sum = 0;
    for (uint32_t i = 0; i < count && i < 4; ++i) sum ^= ((const volatile uint32_t *)constant_table)[i];
    return sum;
}

EXPORT(heap_base) uint32_t heap_base(void) {
    extern char __heap_base;
    return (uint32_t)(uintptr_t)&__heap_base;
}

// Each worker adds `count` times to *counter with atomic RMW.
EXPORT(atomic_add_loop) void atomic_add_loop(uint32_t counter, uint32_t count) {
    volatile uint32_t *p = (uint32_t *)(uintptr_t)counter;
    for (uint32_t i = 0; i < count; ++i) __atomic_fetch_add(p, 1, __ATOMIC_SEQ_CST);
}

// Wait until *word != expected (returns 0 ok, 1 not-equal, 2 timed out).
EXPORT(wait_word) uint32_t wait_word(uint32_t word, uint32_t expected, int64_t timeout_ns) {
#ifdef __wasm_atomics__
    return (uint32_t)__builtin_wasm_memory_atomic_wait32((int32_t *)(uintptr_t)word, (int32_t)expected, timeout_ns);
#else
    (void)word; (void)expected; (void)timeout_ns; return 3;
#endif
}

EXPORT(notify_word) uint32_t notify_word(uint32_t word, uint32_t count) {
    __atomic_fetch_add((uint32_t *)(uintptr_t)word, 1, __ATOMIC_SEQ_CST);
#ifdef __wasm_atomics__
    return __builtin_wasm_memory_atomic_notify((int32_t *)(uintptr_t)word, count);
#else
    (void)count; return 0;
#endif
}

// Recursion with a stack-allocated buffer; verifies the buffer after a wait,
// so overlapping stacks between workers would be detected.
static uint32_t __attribute__((noinline)) deep(uint32_t depth, uint32_t seed, uint32_t barrier, uint32_t parties) {
    volatile uint32_t local[64];
    for (int i = 0; i < 64; ++i) local[i] = seed * 2654435761u + (uint32_t)i + depth;
    uint32_t result;
    if (depth) result = deep(depth - 1, seed, barrier, parties);
    else {
        // Barrier: all workers are at maximum depth at the same time.
        uint32_t *arrived = (uint32_t *)(uintptr_t)barrier;
        __atomic_fetch_add(arrived, 1, __ATOMIC_SEQ_CST);
        while (__atomic_load_n(arrived, __ATOMIC_SEQ_CST) < parties) {
#ifdef __wasm_atomics__
            uint32_t seen = __atomic_load_n(arrived, __ATOMIC_SEQ_CST);
            if (seen < parties) __builtin_wasm_memory_atomic_wait32((int32_t *)arrived, (int32_t)seen, 1000000);
#endif
        }
#ifdef __wasm_atomics__
        __builtin_wasm_memory_atomic_notify((int32_t *)arrived, 0xffffffffu);
#endif
        result = 0;
    }
    for (int i = 0; i < 64; ++i) if (local[i] != seed * 2654435761u + (uint32_t)i + depth) return result + 1;
    return result;
}

EXPORT(stack_check) uint32_t stack_check(uint32_t depth, uint32_t seed, uint32_t barrier, uint32_t parties) {
    return deep(depth, seed, barrier, parties);
}

EXPORT(touch) uint32_t touch(uint32_t address) {
    volatile uint8_t *p = (uint8_t *)(uintptr_t)address;
    *p = 0x5a;
    return *p;
}

// SIMD smoke: popcount of 4 lanes.
EXPORT(simd_sum) uint32_t simd_sum(uint32_t a) {
    typedef uint32_t v4 __attribute__((vector_size(16)));
    v4 v = {a, a << 1, a << 2, a << 3};
    v = v + v;
    return v[0] + v[1] + v[2] + v[3];
}
