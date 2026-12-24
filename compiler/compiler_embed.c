#include "compiler_embed.h"
#include "compiler_embed_internal.h"
#include "diagnostics.h"

n00bb_embed_input_t *
n00bb_embed_input_for_node(n00bb_tu_state_t *state, parse_tree_t *node)
{
    for (size_t i = 0; state && i < state->embed_inputs.len; i++)
        if (state->embed_inputs.data[i].node == node)
            return &state->embed_inputs.data[i];
    return nullptr;
}

n00bb_embed_input_t *
n00bb_embed_input_for_initializer(parse_grammar_t *grammar,
    n00bb_tu_state_t *state, parse_tree_t *node)
{
    while (node && !core_tree_is_leaf(node)
           && core_tree_num_children(node) == 1)
        node = core_tree_child(node, 0);
    (void)grammar;
    return n00bb_embed_input_for_node(state, node);
}

n00bb_embed_input_t *
n00bb_embed_input_add(core_translation_unit_t *unit, parse_tree_t *node,
    core_string_t path, uint8_t *bytes, size_t size, bool raw)
{
    n00bb_tu_state_t *state = tu_state(unit);
    if (!state || !node || !path.data || (!bytes && size)) return nullptr;
    if (n00bb_embed_input_for_node(state, node)) return nullptr;
    n00bb_embed_input_t input = {
        .node = node, .path = core_string_dup(path), .bytes = bytes,
        .size = size, .raw = raw,
    };
    parse_token_info_t *token = parse_tree_find_first_terminal(node);
    core_buffer_t identifier = {0};
    core_buffer_printf(&identifier, "%.*s:__n00bb_embed_%s_%llu_%llu",
        (int)unit->module.identifier.u8_bytes, unit->module.identifier.data,
        raw ? "raw" : "typed",
        (unsigned long long)(token ? parse_token_start_byte(token) : 0),
        (unsigned long long)state->embed_inputs.len);
    input.identifier = core_string_dup(core_buffer_string(&identifier));
    core_buffer_release(&identifier);
    if (!input.path.data || !input.identifier.data
        || !core_list_try_push(state->embed_inputs, input)) {
        core_free(input.path.data);
        core_free(input.identifier.data);
        core_free(input.bytes);
        return nullptr;
    }
    return &state->embed_inputs.data[state->embed_inputs.len - 1];
}

bool
n00bb_embed_type_valid(n00bb_tu_state_t *state,
    const n00bb_embed_input_t *input, th_type *type)
{
    if (!state || !input || !type) return false;
    type = th_resolve(type);
    if (!th_is_closed(state->types, type)) return false;
    if (!input->raw) return true;
    th_type *array = th_resolve(type);
    th_type *element = th_kind_of(array) == TH_SEQUENCE
        ? th_seq_elem(array) : nullptr;
    const th_arg *argument = !element
        && th_builtin_kind_of(array) == TH_BUILTIN_ARRAY
        ? th_named_arg(array, 0) : nullptr;
    if (!element && argument && argument->kind == TH_ARG_TYPE)
        element = argument->type;
    element = element ? th_resolve(element) : nullptr;
    while (element && th_kind_of(element) == TH_NAMED) {
        th_type *definition = th_type_definition(state->types, element);
        definition = definition ? th_resolve(definition) : nullptr;
        if (!definition || definition == element) break;
        element = definition;
    }
    if (!element) return false;
    const th_builtin_type_t *builtin = th_builtin_of(element);
    const ir_scalar_t *scalar = builtin ? builtin->scalar : nullptr;
    if (scalar && scalar->class == IR_CLASS_UINT && scalar->width == 8
        && scalar->role == IR_ROLE_BYTE) return true;
    uint64_t width = 0;
    bool is_signed = true;
    return n00bb_integer_representation(element, &width, &is_signed)
        && width == 8 && !is_signed;
}

bool
n00bb_embed_initialize_global(parse_grammar_t *grammar,
    core_translation_unit_t *unit, parse_tree_t *initializer,
    ir_global_t *global, bool *embedded)
{
    n00bb_tu_state_t *state = tu_state(unit);
    n00bb_embed_input_t *input = n00bb_embed_input_for_initializer(grammar,
        state, initializer);
    *embedded = input != nullptr;
    if (!input) return true;
    if (!global || !global->type
        || !n00bb_embed_type_valid(state, input, global->type)) {
        n00bb_report(core_translation_unit_diagnostics(unit), unit,
            N00B_DIAG_EMBED_EXPECTED_TYPE, link_source_location(input->node),
            N00B_TEXT_EMBED_EXPECTED_TYPE, N00BB_NO_ARGS);
        return false;
    }
    ir_global_init_value_t value = {
        .kind = IR_GLOBAL_INIT_PHASE_RESULT,
        .phase_result.identifier = input->identifier,
    };
    if (!ir_global_set_static_initializer(state->ir_module, global, &value))
        return false;
    input->expected = global->type;
    input->global = global;
    return true;
}

void
n00bb_embed_inputs_release(n00bb_tu_state_t *state)
{
    n00bb_embed_graph_release(state);
    for (size_t i = 0; state && i < state->embed_inputs.len; i++) {
        core_free(state->embed_inputs.data[i].path.data);
        core_free(state->embed_inputs.data[i].identifier.data);
        core_free(state->embed_inputs.data[i].bytes);
    }
    if (state) core_list_free(state->embed_inputs);
}
