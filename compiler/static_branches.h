#pragma once

#include "ir/ir.h"
#include "lib/list.h"

#define N00BB_EXIT_VERDICT_KEY "n00bb.exit-verdict"

th_type *n00bb_trait_contract_named(th_ctx *types, core_string_t name);
size_t n00bb_trait_method_ordinal(th_type *contract, core_string_t method);
th_type *n00bb_type_test_source(th_ctx *types, ir_value_t *value);
int n00bb_static_type_test(const ir_instr_t *test);
int n00bb_static_type_match(th_ctx *types, th_type *source, th_type *pattern,
                            bool (*index)(void *context, th_type *type,
                                          uint32_t *out),
                            void *context);
bool n00bb_fold_static_branches(ir_func_t *function,
                                core_list_t(uint32_t) *outcomes);
void n00bb_drop_unreachable_blocks(ir_func_t *function);
void n00bb_fold_exit_verdicts(ir_func_t *function);
