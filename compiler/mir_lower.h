#pragma once

#ifdef N00BB_HAVE_JIT

#include "diag/diagnostics.h"
#include "ir/ir.h"
#include "ir/layout.h"
#include "lib/string.h"

#include <mir.h>

#include <stdbool.h>

enum {
    N00BB_MIR_NATIVE_UNKNOWN,
    N00BB_MIR_NATIVE_C,
    N00BB_MIR_NATIVE_FUNCTION,
};

typedef struct {
    void *context;
    ir_func_t *(*definition)(void *context, ir_func_t *function);
    MIR_item_t (*global)(void *context, ir_global_t *global);
    bool (*type_index)(void *context, ir_module_t *module, th_type *type,
                       uint32_t *index);
    ir_func_t *(*function_named)(void *context, core_string_t qualified);
    ir_global_t *(*global_named)(void *context, core_string_t qualified);
    int (*native)(void *context, core_string_t name, ir_func_t **function);
    bool (*thread_offset)(void *context, ir_global_t *global,
                          uint64_t *offset);
    const ir_final_layout_t *(*layout)(void *context, th_type *type);
    bool (*runtime_constants)(void *context, ir_module_t *module);
    bool (*linked)(void *context, core_string_t symbol);
} n00bb_mir_hooks_t;

typedef struct n00bb_mir_lower_t n00bb_mir_lower_t;

n00bb_mir_lower_t *n00bb_mir_lower_new(MIR_context_t context,
                                       const n00bb_mir_hooks_t *hooks);
void n00bb_mir_lower_free(n00bb_mir_lower_t *lower);
bool n00bb_mir_lower_check(n00bb_mir_lower_t *lower, ir_func_t *function,
                           core_string_t *reason);
MIR_item_t n00bb_mir_lower_function(n00bb_mir_lower_t *lower,
                                    ir_func_t *function,
                                    core_string_t *reason);
bool n00bb_mir_lower_dispatcher(n00bb_mir_lower_t *lower, const char *name,
                                bool finalizer, const uint32_t *type_indices,
                                ir_func_t *const *functions, size_t count,
                                core_string_t *reason);
bool n00bb_mir_guard(void (*body)(void *context), void *context,
                     core_string_t *reason);
MIR_item_t n00bb_mir_lower_item(n00bb_mir_lower_t *lower,
                                const ir_func_t *function);
core_string_t n00bb_mir_function_symbol(n00bb_mir_lower_t *lower,
                                        const ir_func_t *function);

#endif
