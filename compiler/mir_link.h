#pragma once

#ifdef N00BB_HAVE_JIT

#include "compiler_abi_driver.h"
#include "compiler_jit.h"
#include "jit_image.h"
#include "mir_lower.h"

#include "jit_bridge.h"

typedef struct {
    MIR_context_t ctx;
    n00bb_mir_lower_t *lower;
    n00bb_jit_t *jit;
    n00bb_jit_image_t *image;
    const n00bb_linked_program_t *linked;
    const core_string_t *initializers;
    size_t initializer_count;
    ir_func_t *(*function_named)(void *context, core_string_t qualified);
    ir_func_t *(*native_root)(void *context, const char *alias);
    void *context;
    const char *const *root_aliases;
    ir_func_t *const *root_functions;
    size_t root_count;
    const n00b_jit_tls_key_t *thread_keys;
    size_t thread_key_count;
    uint64_t thread_size;
} n00bb_mir_link_t;

bool n00bb_mir_link_glue(const n00bb_mir_link_t *link,
                         core_diagnostics_t *diagnostics);
bool n00bb_mir_link(const n00bb_mir_link_t *link,
                    core_diagnostics_t *diagnostics);

#endif
