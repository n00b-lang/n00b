#pragma once

#include <stdint.h>

typedef struct {
    uint64_t count;
    const uint8_t *bases[];
} n00b_jit_section_bases_t;

typedef struct {
    uint64_t key;
    uint64_t offset;
} n00b_jit_tls_key_t;

typedef struct {
    const void *snapshot;
    const n00b_jit_section_bases_t *section_bases;
} n00b_jit_storage_generation_t;

typedef struct n00b_jit_bridge {
    void *(*gc_allocate)(uint32_t type_index, uint64_t byte_size,
                         uint32_t alignment,
                         const void *instance_descriptor);
    void (*gc_enter_blocking_from)(void *caller);
    void (*gc_finalize)(uint64_t type_index, void *object);
    void *(*ref_address_boxed)(uint64_t type_index, void *reference);
    void *(*ref_address_mut_boxed)(uint64_t type_index, void *reference);
    uint64_t tls_size;
    const uint8_t *tls_template;
    const n00b_jit_tls_key_t *tls_keys;
    uint64_t tls_key_count;
    const n00b_jit_section_bases_t *section_bases;
    const n00b_jit_storage_generation_t *storage_generations;
    uint64_t storage_generation_count;
} n00b_jit_bridge_t;

extern n00b_jit_bridge_t n00b_jit_bridge;

const n00b_jit_section_bases_t *n00b_jit_section_bases(void);
uint8_t *n00b_jit_tls_block(void);

uint64_t n00b_jit_bits_load(const uint8_t *base, uint32_t start,
                            uint32_t width);
void n00b_jit_bits_store(uint8_t *base, uint32_t start, uint32_t width,
                         uint64_t value);
uint64_t n00b_jit_atomic_load(const void *address, uint32_t size,
                              uint32_t order);
void n00b_jit_atomic_store(void *address, uint32_t size, uint64_t value,
                           uint32_t order);
uint64_t n00b_jit_atomic_rmw(void *address, uint32_t size, uint32_t operation,
                             uint64_t value, uint32_t order);
uint32_t n00b_jit_atomic_cas(void *address, uint32_t size, uint64_t expected,
                             uint64_t desired);
void n00b_jit_fence(uint32_t signal_only);
void n00b_jit_cpu_relax(void);
void *n00b_jit_stack_pointer(void);

enum {
    N00B_JIT_WIDE_ADD,
    N00B_JIT_WIDE_SUB,
    N00B_JIT_WIDE_MUL,
    N00B_JIT_WIDE_DIV,
    N00B_JIT_WIDE_REM,
    N00B_JIT_WIDE_NEG,
    N00B_JIT_WIDE_AND,
    N00B_JIT_WIDE_OR,
    N00B_JIT_WIDE_XOR,
    N00B_JIT_WIDE_NOT,
    N00B_JIT_WIDE_SHL,
    N00B_JIT_WIDE_SHR,
};

enum {
    N00B_JIT_WIDE_OK,
    N00B_JIT_WIDE_OVERFLOW,
    N00B_JIT_WIDE_ZERO,
    N00B_JIT_WIDE_SHIFT,
};

uint32_t n00b_jit_wide(uint32_t operation, void *result, const void *left,
                       const void *right, uint32_t width, uint32_t is_signed,
                       uint32_t checked);
int32_t n00b_jit_wide_compare(const void *left, const void *right,
                              uint32_t is_signed);
uint32_t n00b_jit_wide_cast(void *result, const void *source,
                            uint32_t from_signed, uint32_t to_width,
                            uint32_t to_signed, uint32_t checked);
uint32_t n00b_jit_count_bits(uint32_t trailing, uint64_t value,
                             uint32_t width);
int64_t n00b_jit_syscall(uint64_t number, uint64_t a0, uint64_t a1,
                         uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5);
void n00b_jit_atomic_load_bytes(const void *address, uint32_t size, void *out,
                                uint32_t order);
void n00b_jit_atomic_store_bytes(void *address, uint32_t size, const void *in,
                                 uint32_t order);
uint32_t n00b_jit_atomic_cas_bytes(void *address, uint32_t size,
                                   const void *expected, const void *desired);
