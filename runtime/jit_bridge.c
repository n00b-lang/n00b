#include "jit_bridge.h"

#include <stddef.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t count;
    uint32_t root_count;
} jit_frame_table_t;

static const n00b_jit_section_bases_t no_sections = {0};

n00b_jit_bridge_t n00b_jit_bridge = {.section_bases = &no_sections};

const jit_frame_table_t __n00bb_gc_native_frames = {0};

const n00b_jit_section_bases_t *
n00b_jit_section_bases(void)
{
    return n00b_jit_bridge.section_bases;
}

void *
n00b_gc_allocate(uint32_t type_index, uint64_t byte_size, uint32_t alignment,
                 const void *instance_descriptor)
{
    return n00b_jit_bridge.gc_allocate(type_index, byte_size, alignment,
                                       instance_descriptor);
}

void
n00b_gc_enter_blocking_from(void *caller)
{
    n00b_jit_bridge.gc_enter_blocking_from(caller);
}

void
n00b_gc_finalize(uint64_t type_index, void *object)
{
    n00b_jit_bridge.gc_finalize(type_index, object);
}

void *
n00bb_ref_address_boxed(uint64_t type_index, void *reference)
{
    return n00b_jit_bridge.ref_address_boxed(type_index, reference);
}

void *
n00bb_ref_address_mut_boxed(uint64_t type_index, void *reference)
{
    return n00b_jit_bridge.ref_address_mut_boxed(type_index, reference);
}

static __thread uint8_t *thread_block;

uint8_t *
n00b_jit_tls_block(void)
{
    uint64_t size = n00b_jit_bridge.tls_size;
    if (thread_block || !size) return thread_block;
    thread_block = calloc(1, size);
    if (!thread_block) __builtin_trap();
    if (n00b_jit_bridge.tls_template)
        memcpy(thread_block, n00b_jit_bridge.tls_template, size);
    return thread_block;
}

const uint8_t *
n00bb_abi_tls_address_current_thread(uint64_t key)
{
    for (uint64_t i = 0; i < n00b_jit_bridge.tls_key_count; i++)
        if (n00b_jit_bridge.tls_keys[i].key == key)
            return n00b_jit_tls_block() + n00b_jit_bridge.tls_keys[i].offset;
    return NULL;
}

static unsigned __int128
bits_mask(uint32_t width)
{
    return width >= 128 ? ~(unsigned __int128)0
                        : ((unsigned __int128)1 << width) - 1;
}

uint64_t
n00b_jit_bits_load(const uint8_t *base, uint32_t start, uint32_t width)
{
    unsigned __int128 scratch = 0;
    memcpy(&scratch, base, (start + width + 7) >> 3);
    return (uint64_t)((scratch >> start) & bits_mask(width));
}

void
n00b_jit_bits_store(uint8_t *base, uint32_t start, uint32_t width,
                    uint64_t value)
{
    unsigned __int128 scratch = 0;
    size_t bytes = (start + width + 7) >> 3;
    memcpy(&scratch, base, bytes);
    unsigned __int128 mask = bits_mask(width) << start;
    scratch = (scratch & ~mask)
        | (((unsigned __int128)value << start) & mask);
    memcpy(base, &scratch, bytes);
}

#define ATOMIC_SIZES(X) X(1, uint8_t) X(2, uint16_t) X(4, uint32_t) \
    X(8, uint64_t)

uint64_t
n00b_jit_atomic_load(const void *address, uint32_t size, uint32_t order)
{
    switch (size) {
#define LOAD(bytes, type) \
    case bytes: return __atomic_load_n((const type *)address, (int)order);
    ATOMIC_SIZES(LOAD)
#undef LOAD
    default: __builtin_trap();
    }
}

void
n00b_jit_atomic_store(void *address, uint32_t size, uint64_t value,
                      uint32_t order)
{
    switch (size) {
#define STORE(bytes, type) \
    case bytes: \
        __atomic_store_n((type *)address, (type)value, (int)order); \
        return;
    ATOMIC_SIZES(STORE)
#undef STORE
    default: __builtin_trap();
    }
}

uint64_t
n00b_jit_atomic_rmw(void *address, uint32_t size, uint32_t operation,
                    uint64_t value, uint32_t order)
{
    switch (size) {
#define RMW(bytes, type) \
    case bytes: { \
        type *slot = address; \
        switch (operation) { \
        case 0: return __atomic_exchange_n(slot, (type)value, (int)order); \
        case 1: return __atomic_fetch_or(slot, (type)value, (int)order); \
        case 2: return __atomic_fetch_and(slot, (type)value, (int)order); \
        case 3: return __atomic_fetch_add(slot, (type)value, (int)order); \
        default: return __atomic_fetch_sub(slot, (type)value, (int)order); \
        } \
    }
    ATOMIC_SIZES(RMW)
#undef RMW
    default: __builtin_trap();
    }
}

uint32_t
n00b_jit_atomic_cas(void *address, uint32_t size, uint64_t expected,
                    uint64_t desired)
{
    switch (size) {
#define CAS(bytes, type) \
    case bytes: { \
        type wanted = (type)expected; \
        return __atomic_compare_exchange_n((type *)address, &wanted, \
            (type)desired, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST); \
    }
    ATOMIC_SIZES(CAS)
#undef CAS
    default: __builtin_trap();
    }
}

void
n00b_jit_fence(uint32_t signal_only)
{
    if (signal_only) __atomic_signal_fence(__ATOMIC_SEQ_CST);
    else __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

void
n00b_jit_cpu_relax(void)
{
#if defined(__x86_64__)
    __asm__ volatile("pause" ::: "memory");
#elif defined(__aarch64__)
    __asm__ volatile("yield" ::: "memory");
#endif
}

void *
n00b_jit_stack_pointer(void)
{
    return __builtin_frame_address(0);
}

typedef unsigned __int128 wide_t;
typedef __int128 signed_wide_t;

static wide_t
wide_canonical(wide_t value, uint32_t width, bool is_signed)
{
    if (width >= 128) return value;
    wide_t mask = ((wide_t)1 << width) - 1;
    value &= mask;
    if (is_signed && width && ((value >> (width - 1)) & 1)) value |= ~mask;
    return value;
}

uint32_t
n00b_jit_wide(uint32_t operation, void *result, const void *left,
              const void *right, uint32_t width, uint32_t is_signed,
              uint32_t checked)
{
    wide_t a = 0, b = 0, value = 0;
    memcpy(&a, left, sizeof a);
    if (right) memcpy(&b, right, sizeof b);
    signed_wide_t sa = (signed_wide_t)a, sb = (signed_wide_t)b, sv = 0;
    bool overflow = false;
    switch (operation) {
    case N00B_JIT_WIDE_ADD:
        overflow = is_signed ? __builtin_add_overflow(sa, sb, &sv)
                             : __builtin_add_overflow(a, b, &value);
        if (is_signed) value = (wide_t)sv;
        break;
    case N00B_JIT_WIDE_SUB:
    case N00B_JIT_WIDE_NEG:
        if (operation == N00B_JIT_WIDE_NEG) {
            b = a;
            sb = sa;
            a = 0;
            sa = 0;
        }
        overflow = is_signed ? __builtin_sub_overflow(sa, sb, &sv)
                             : __builtin_sub_overflow(a, b, &value);
        if (is_signed) value = (wide_t)sv;
        break;
    case N00B_JIT_WIDE_MUL:
        overflow = is_signed ? __builtin_mul_overflow(sa, sb, &sv)
                             : __builtin_mul_overflow(a, b, &value);
        if (is_signed) value = (wide_t)sv;
        break;
    case N00B_JIT_WIDE_DIV:
    case N00B_JIT_WIDE_REM:
        if (!b) return N00B_JIT_WIDE_ZERO;
        if (is_signed && sb == -1 && a == (wide_t)1 << 127)
            return N00B_JIT_WIDE_OVERFLOW;
        value = operation == N00B_JIT_WIDE_DIV
            ? is_signed ? (wide_t)(sa / sb) : a / b
            : is_signed ? (wide_t)(sa % sb) : a % b;
        break;
    case N00B_JIT_WIDE_AND: value = a & b; break;
    case N00B_JIT_WIDE_OR: value = a | b; break;
    case N00B_JIT_WIDE_XOR: value = a ^ b; break;
    case N00B_JIT_WIDE_NOT: value = ~a; break;
    case N00B_JIT_WIDE_SHL:
    case N00B_JIT_WIDE_SHR: {
        if (checked && (sb < 0 || b >= width)) return N00B_JIT_WIDE_SHIFT;
        uint32_t count = b < 128 ? (uint32_t)b : 127;
        if (operation == N00B_JIT_WIDE_SHR) {
            value = is_signed ? (wide_t)(sa >> count) : a >> count;
            break;
        }
        value = b < 128 ? a << count : 0;
        wide_t restored = is_signed ? (wide_t)((signed_wide_t)value >> count)
                                    : value >> count;
        overflow = restored != a;
        break;
    }
    default:
        __builtin_trap();
    }
    wide_t canonical = wide_canonical(value, width, is_signed);
    bool shift = operation == N00B_JIT_WIDE_SHL
        || operation == N00B_JIT_WIDE_SHR;
    bool trapping = shift ? operation == N00B_JIT_WIDE_SHL && (checked & 2)
                          : checked != 0;
    if (trapping && canonical != value) overflow = true;
    memcpy(result, &canonical, sizeof canonical);
    return trapping && overflow ? N00B_JIT_WIDE_OVERFLOW : N00B_JIT_WIDE_OK;
}

int32_t
n00b_jit_wide_compare(const void *left, const void *right, uint32_t is_signed)
{
    wide_t a = 0, b = 0;
    memcpy(&a, left, sizeof a);
    memcpy(&b, right, sizeof b);
    if (is_signed) {
        signed_wide_t sa = (signed_wide_t)a, sb = (signed_wide_t)b;
        return sa < sb ? -1 : sa > sb;
    }
    return a < b ? -1 : a > b;
}

uint32_t
n00b_jit_wide_cast(void *result, const void *source, uint32_t from_signed,
                   uint32_t to_width, uint32_t to_signed, uint32_t checked)
{
    wide_t value = 0;
    memcpy(&value, source, sizeof value);
    wide_t converted = wide_canonical(value, to_width, to_signed);
    memcpy(result, &converted, sizeof converted);
    if (!checked) return N00B_JIT_WIDE_OK;
    bool negative = from_signed && (signed_wide_t)value < 0;
    bool wrapped = to_signed && !from_signed
        && (signed_wide_t)converted < 0;
    return (negative && !to_signed) || wrapped || converted != value
        ? N00B_JIT_WIDE_OVERFLOW : N00B_JIT_WIDE_OK;
}

uint32_t
n00b_jit_count_bits(uint32_t trailing, uint64_t value, uint32_t width)
{
    if (width < 64) value &= (UINT64_C(1) << width) - 1;
    if (!value) return width;
    return trailing ? (uint32_t)__builtin_ctzll(value)
                    : (uint32_t)__builtin_clzll(value) - (64 - width);
}

int64_t
n00b_jit_syscall(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2,
                 uint64_t a3, uint64_t a4, uint64_t a5)
{
#if defined(__aarch64__)
    register uint64_t x8 __asm__("x8") = number;
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    register uint64_t x4 __asm__("x4") = a4;
    register uint64_t x5 __asm__("x5") = a5;
    __asm__ volatile("svc #0"
                     : "+r"(x0)
                     : "r"(x8), "r"(x1), "r"(x2), "r"(x3), "r"(x4), "r"(x5)
                     : "memory");
    return (int64_t)x0;
#elif defined(__x86_64__)
    register uint64_t r10 __asm__("r10") = a3;
    register uint64_t r8 __asm__("r8") = a4;
    register uint64_t r9 __asm__("r9") = a5;
    uint64_t result = number;
    __asm__ volatile("syscall"
                     : "+a"(result)
                     : "D"(a0), "S"(a1), "d"(a2), "r"(r10), "r"(r8), "r"(r9)
                     : "rcx", "r11", "memory");
    return (int64_t)result;
#else
    (void)number, (void)a0, (void)a1, (void)a2, (void)a3, (void)a4,
        (void)a5;
    __builtin_trap();
#endif
}

void
n00b_jit_atomic_load_bytes(const void *address, uint32_t size, void *out,
                           uint32_t order)
{
    if (size == 16) {
        unsigned __int128 value = __atomic_load_n(
            (const unsigned __int128 *)address, (int)order);
        memcpy(out, &value, sizeof value);
        return;
    }
    uint64_t value = n00b_jit_atomic_load(address, size, order);
    memcpy(out, &value, size);
}

void
n00b_jit_atomic_store_bytes(void *address, uint32_t size, const void *in,
                            uint32_t order)
{
    if (size == 16) {
        unsigned __int128 value;
        memcpy(&value, in, sizeof value);
        __atomic_store_n((unsigned __int128 *)address, value, (int)order);
        return;
    }
    uint64_t value = 0;
    memcpy(&value, in, size);
    n00b_jit_atomic_store(address, size, value, order);
}

uint32_t
n00b_jit_atomic_cas_bytes(void *address, uint32_t size, const void *expected,
                          const void *desired)
{
    if (size == 16) {
        unsigned __int128 wanted, value;
        memcpy(&wanted, expected, sizeof wanted);
        memcpy(&value, desired, sizeof value);
        return __atomic_compare_exchange_n((unsigned __int128 *)address,
            &wanted, value, false, __ATOMIC_SEQ_CST, __ATOMIC_SEQ_CST);
    }
    uint64_t wanted = 0, value = 0;
    memcpy(&wanted, expected, size);
    memcpy(&value, desired, size);
    return n00b_jit_atomic_cas(address, size, wanted, value);
}

void
n00b_comptime_freeze(uint64_t module)
{
    (void)module;
}

bool
n00b_comptime_frozen(uint64_t module)
{
    (void)module;
    return false;
}
