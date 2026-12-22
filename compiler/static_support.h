#pragma once

#include <stdbool.h>

#include "abi_storage.h"
#include "compiler_tu.h"
#include "specialize.h"

void n00bb_static_drop_declarations(n00bb_link_analysis_t *analysis);
th_type *n00bb_known_type_for_hash(n00bb_link_analysis_t *analysis,
                                   uint64_t typehash);
ir_func_t *n00bb_static_trait_method(n00bb_link_analysis_t *analysis,
    th_type *receiver, core_string_t trait, core_string_t method);
ir_func_t *n00bb_static_function_body(ir_func_t *function);
ir_func_t *n00bb_trait_method_function(n00bb_link_analysis_t *analysis,
    const th_env_method_t *chosen);
