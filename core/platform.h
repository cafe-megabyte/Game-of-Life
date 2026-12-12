// Platform layer shared by the WebAssembly build and the native test build.
//
// The core never calls libc malloc and keeps no thread-local or mutable
// initialized globals (plan 5.1): every piece of state lives in the engine
// block inside one shared memory. Atomics use the clang builtins, which map
// to wasm atomics (with -matomics) and to native atomics otherwise.
#ifndef GOL_PLATFORM_H
#define GOL_PLATFORM_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>

#if defined(__wasm__)
#define GOL_WASM 1
#define EXPORT(name) __attribute__((export_name(#name)))
#define IMPORT(name) __attribute__((import_module("env"), import_name(#name)))
#else
#define GOL_WASM 0
#define EXPORT(name)
#endif

#if defined(__wasm__) && !defined(__wasm_atomics__)
#define GOL_THREADS 0
#else
#define GOL_THREADS 1
#endif

#define GOL_INLINE static inline __attribute__((always_inline))
#define GOL_NOINLINE __attribute__((noinline))
#define GOL_LIKELY(x) __builtin_expect(!!(x), 1)
#define GOL_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define GOL_ALIGN_UP(x, a) (((x) + ((a) - 1)) & ~(uint64_t)((a) - 1))

// Relaxed and sequentially consistent helpers. In the single-threaded WASM
// variant, LLVM lowers these to plain loads and stores.
#define ATOMIC_LOAD(p) __atomic_load_n((p), __ATOMIC_ACQUIRE)
#define ATOMIC_LOAD_RELAXED(p) __atomic_load_n((p), __ATOMIC_RELAXED)
#define ATOMIC_STORE(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#define ATOMIC_STORE_RELAXED(p, v) __atomic_store_n((p), (v), __ATOMIC_RELAXED)
#define ATOMIC_ADD(p, v) __atomic_fetch_add((p), (v), __ATOMIC_SEQ_CST)
#define ATOMIC_SUB(p, v) __atomic_fetch_sub((p), (v), __ATOMIC_SEQ_CST)
#define ATOMIC_OR(p, v) __atomic_fetch_or((p), (v), __ATOMIC_SEQ_CST)
#define ATOMIC_EXCHANGE(p, v) __atomic_exchange_n((p), (v), __ATOMIC_SEQ_CST)
#define ATOMIC_CAS(p, expected, desired) \
    __atomic_compare_exchange_n((p), (expected), (desired), false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST)
#define ATOMIC_FENCE() __atomic_thread_fence(__ATOMIC_SEQ_CST)

#if !GOL_WASM
#include <os/os_sync_wait_on_address.h>
#endif

// Blocks while *word == expected, or until woken. Returns at once in the
// single-threaded variant (nothing else could change the word).
GOL_INLINE void gol_wait32(uint32_t *word, uint32_t expected) {
#if GOL_WASM && GOL_THREADS
    __builtin_wasm_memory_atomic_wait32((int32_t *)word, (int32_t)expected, -1);
#elif !GOL_WASM
    if (__atomic_load_n(word, __ATOMIC_SEQ_CST) == expected)
        os_sync_wait_on_address(word, expected, sizeof(uint32_t), OS_SYNC_WAIT_ON_ADDRESS_NONE);
#else
    (void)word; (void)expected;
#endif
}

GOL_INLINE void gol_notify_all(uint32_t *word) {
#if GOL_WASM && GOL_THREADS
    __builtin_wasm_memory_atomic_notify((int32_t *)word, 0xffffffffu);
#elif !GOL_WASM
    os_sync_wake_by_address_all(word, sizeof(uint32_t), OS_SYNC_WAKE_BY_ADDRESS_NONE);
#else
    (void)word;
#endif
}

GOL_INLINE void gol_pause(void) {
#if !GOL_WASM && defined(__aarch64__)
    __asm__ volatile("yield");
#endif
}

GOL_INLINE void gol_memset(void *dst, int value, size_t n) { __builtin_memset(dst, value, n); }
GOL_INLINE void gol_memcpy(void *dst, const void *src, size_t n) { __builtin_memcpy(dst, src, n); }

#endif
