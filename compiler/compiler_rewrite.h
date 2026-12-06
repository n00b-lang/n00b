#ifndef N00BB_COMPILER_REWRITE_H
#define N00BB_COMPILER_REWRITE_H

#include "compiler_link.h"
#include "compiler_types.h"

bool n00bb_rewrite_typed_ir(n00bb_link_analysis_t *analysis,
                            parse_grammar_t *grammar, n00bb_typing_t *typing);

bool n00bb_rewrite_function(n00bb_link_analysis_t *analysis, ir_func_t *function, n00bb_typing_t *typing);

bool n00bb_rewrite_bound_fields(n00bb_link_analysis_t *analysis, ir_func_t *function);

#endif
