#include <stdint.h>

#include "n00b-abi-v1.h"
#include "runtime_panic.h"

typedef void (*n00b_gc_seen_fn)(void *storage, uint64_t size,
                                uint64_t type_index, uint64_t count);
typedef void (*n00b_gc_finished_fn)(void);

void n00b_gc_allocator_seen(uint32_t handler_function_index, void *storage,
                            uint64_t size, uint64_t type_index,
                            uint64_t count)
{
    const void *address = n00b_abi_v1_runtime_function_address(
        handler_function_index);
    if (!address)
        n00bb_runtime_fail(N00BB_FAILURE_NULL_CALLBACK,
                           handler_function_index);
    ((n00b_gc_seen_fn)address)(storage, size, type_index, count);
}

void n00b_gc_allocator_finished(uint32_t handler_function_index)
{
    const void *address = n00b_abi_v1_runtime_function_address(
        handler_function_index);
    if (!address)
        n00bb_runtime_fail(N00BB_FAILURE_NULL_CALLBACK,
                           handler_function_index);
    ((n00b_gc_finished_fn)address)();
}
