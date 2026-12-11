#pragma once

#include "backend.h"
#include "compiler_jit.h"
#include "compiler_tu.h"
#include "parse/commander.h"

typedef struct n00bb_compile_t n00bb_compile_t;
struct n00bb_abi_generation_t;

typedef struct {
    core_string_t module;
    core_string_t path;
    core_string_t text;
    uint32_t quiet_lines;
} n00bb_compile_source_t;

n00bb_compile_t *n00bb_compile_open(parse_cmdr_result_t *args,
                                    core_string_t argv0,
                                    const n00bb_compile_source_t *sources,
                                    size_t source_count);
void n00bb_compile_set_backend(n00bb_compile_t *compile,
                               const n00bb_backend_t *backend,
                               n00bb_jit_t *jit);
void n00bb_compile_set_abi_generation(n00bb_compile_t *compile,
                                      struct n00bb_abi_generation_t *generation);
bool n00bb_compile_lower(n00bb_compile_t *compile);
bool n00bb_compile_analyze(n00bb_compile_t *compile);
bool n00bb_compile_emit(n00bb_compile_t *compile);
int n00bb_compile_close(n00bb_compile_t *compile);

typedef enum {
    N00BB_SOURCE_COMPLETE,
    N00BB_SOURCE_INCOMPLETE,
    N00BB_SOURCE_INDENTED,
} n00bb_source_status_t;

parse_grammar_t *n00bb_grammar_open(core_diagnostics_t *d);
n00bb_source_status_t n00bb_source_status(parse_grammar_t *grammar,
                                          core_string_t text);
bool n00bb_source_declarations(parse_grammar_t *grammar, core_string_t text,
                               core_list_t(core_string_t) *names);

n00bb_link_analysis_t *n00bb_compile_analysis(n00bb_compile_t *compile);
ir_ctx_t *n00bb_compile_ir_context(n00bb_compile_t *compile);
