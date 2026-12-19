#pragma once

#include "compiler_tu.h"
#include "parse/commander.h"

typedef struct n00bb_compile_t n00bb_compile_t;

typedef struct {
    core_string_t module;
    core_string_t path;
    core_string_t text;
    uint32_t quiet_lines;
} n00bb_compile_source_t;

n00bb_compile_t *n00bb_compile_open(parse_cmdr_result_t *args,
                                    core_string_t argv0,
                                    const n00bb_compile_source_t *source);
bool n00bb_compile_lower(n00bb_compile_t *compile);
bool n00bb_compile_analyze(n00bb_compile_t *compile);
bool n00bb_compile_emit(n00bb_compile_t *compile);
int n00bb_compile_close(n00bb_compile_t *compile);
int n00bb_compile_run(parse_cmdr_result_t *args, core_string_t argv0,
                      const n00bb_compile_source_t *source);

typedef enum {
    N00BB_SOURCE_COMPLETE,
    N00BB_SOURCE_INCOMPLETE,
    N00BB_SOURCE_INDENTED,
} n00bb_source_status_t;

parse_grammar_t *n00bb_grammar_open(core_diagnostics_t *d);
n00bb_source_status_t n00bb_source_status(parse_grammar_t *grammar,
                                          core_string_t text);

n00bb_link_analysis_t *n00bb_compile_analysis(n00bb_compile_t *compile);
ir_ctx_t *n00bb_compile_ir_context(n00bb_compile_t *compile);
