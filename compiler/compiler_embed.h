#pragma once

#include "compiler_tu.h"
#include "abi_storage.h"

n00bb_embed_input_t *n00bb_embed_input_for_node(n00bb_tu_state_t *state,
                                                parse_tree_t *node);
n00bb_embed_input_t *n00bb_embed_input_for_initializer(
    parse_grammar_t *grammar, n00bb_tu_state_t *state, parse_tree_t *node);
n00bb_embed_input_t *n00bb_embed_input_add(core_translation_unit_t *unit,
    parse_tree_t *node, core_string_t path, uint8_t *bytes, size_t size,
    bool raw);
bool n00bb_embed_type_valid(n00bb_tu_state_t *state,
    const n00bb_embed_input_t *input, th_type *type);
void n00bb_embed_inputs_release(n00bb_tu_state_t *state);
const n00bb_abi_graph_source_t *n00bb_embed_graph_source(
    core_translation_unit_t *unit, n00bb_link_analysis_t *analysis,
    const n00bb_abi_graph_source_t *legacy);

bool n00bb_embed_initialize_global(parse_grammar_t *grammar,
    core_translation_unit_t *unit, parse_tree_t *initializer,
    ir_global_t *global, bool *embedded);
