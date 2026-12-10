#include "lower_internal.h"

#include "compiler_wrap.h"

static ir_func_t *
cached_clause_function(n00bb_tu_state_t *state, th_type *layer,
                       uint32_t ordinal)
{
    if (!state->wrap_clause_functions.buckets) return nullptr;
    uintptr_t key = (uintptr_t)layer ^ ((uintptr_t)ordinal << 1);
    return core_dict_get(&state->wrap_clause_functions, (void *)key, nullptr);
}

static bool
cache_clause_function(n00bb_tu_state_t *state, th_type *layer,
                      uint32_t ordinal, ir_func_t *function)
{
    if (!state->wrap_clause_functions.buckets)
        core_dict_init(&state->wrap_clause_functions, nullptr, nullptr);
    uintptr_t key = (uintptr_t)layer ^ ((uintptr_t)ordinal << 1);
    core_dict_put(&state->wrap_clause_functions, (void *)key, function);
    return true;
}

static const n00bb_wrap_clause_t *
find_init_clause(const n00bb_wrap_declaration_t *wrapper)
{
    if (!wrapper) return nullptr;
    for (size_t c = 0; c < wrapper->clause_count; c++) {
        const n00bb_wrap_clause_t *clause = &wrapper->clauses[c];
        if (clause->attachment != N00BB_WRAP_ATTACHMENT_FUNCTION
            || !clause->target) continue;
        core_string_t target = first_token_text(clause->target);
        if (core_string_eq(target, CORE_STRING_STATIC("__init")))
            return clause;
    }
    return nullptr;
}

static parse_sym_entry_t *
binding_symbol(parse_grammar_t *grammar, parse_tree_t *binding)
{
    if (!binding) return nullptr;
    parse_sym_entry_t *symbol = parse_tree_sym(binding);
    if (symbol) return symbol;
    if (core_tree_is_leaf(binding)) return nullptr;
    for (size_t i = 0; i < core_tree_num_children(binding); i++) {
        symbol = binding_symbol(grammar, core_tree_child(binding, i));
        if (symbol) return symbol;
    }
    return nullptr;
}

static bool
collect_clause_parameters(parse_grammar_t *grammar, parse_tree_t *node,
                          core_list_t(parse_sym_entry_ptr_t) *parameters)
{
    if (!node || core_tree_is_leaf(node)) return true;
    if (nt_is(grammar, node, CORE_STRING_STATIC("wrapper-pos-binding"))
        || nt_is(grammar, node, CORE_STRING_STATIC("wrapper-key-binding"))) {
        parse_sym_entry_t *symbol = binding_symbol(grammar, node);
        if (symbol) core_list_push(*parameters, symbol);
        return true;
    }
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (!collect_clause_parameters(grammar, core_tree_child(node, i),
                parameters)) return false;
    return true;
}

ir_func_t *
n00bb_wrap_lower_init_clause(ir_lowerer_t *lowerer, parse_grammar_t *grammar,
                              core_translation_unit_t *unit,
                              core_list_t(core_translation_unit_ptr_t) *units,
                              ir_ctx_t *ir_context,
                              const n00bb_wrap_declaration_t *wrapper,
                              const n00bb_wrap_clause_t *clause, th_type *layer)
{
    n00bb_tu_state_t *state = tu_state(unit);
    ir_module_t *module = unit_module(state);
    if (!state || !module || !clause->body || !layer) return nullptr;

    ir_func_t *cached = cached_clause_function(state, layer, clause->ordinal);
    if (cached) return cached;

    core_list_t(parse_sym_entry_ptr_t) parameters =
        core_list_new(parse_sym_entry_ptr_t);
    bool ok = collect_clause_parameters(grammar, clause->signature,
                                        &parameters);
    if (!ok || !parameters.len) {
        core_list_free(parameters);
        return nullptr;
    }

    th_type *nil_type = n00bb_ir_builtin_type(module, CORE_STRING_STATIC("nil"));
    size_t count = parameters.len;
    parameters.data[0]->type = layer;
    th_param *params = core_alloc_array(th_param, count);
    for (size_t i = 0; ok && i < count; i++) {
        parse_sym_entry_t *symbol = parameters.data[i];
        th_type *type = i == 0 ? layer : symbol->type;
        if (!type) ok = false;
        else params[i] = (th_param){.mode = symbol->has_mode
                ? symbol->mode : TH_IN, .type = type};
    }
    th_type *signature = ok && nil_type
        ? th_func_with_error(state->types, nil_type, nil_type, params, count,
                             nullptr, nullptr, 0)
        : nullptr;
    core_free(params);
    if (!signature) {
        core_list_free(parameters);
        return nullptr;
    }

    core_buffer_t name = {0};
    core_buffer_printf(&name, "$wrap_%.*s_init_%u",
        (int)wrapper->symbol->name.u8_bytes, wrapper->symbol->name.data,
        clause->ordinal);
    ir_func_t *function = ir_func_add(module, core_buffer_string(&name),
                                      signature, IR_LINK_INTERNAL);
    core_buffer_release(&name);
    if (!function) {
        core_list_free(parameters);
        return nullptr;
    }

    parse_sym_entry_t symbol = {
        .name = function->name,
        .kind = PARSE_SYM_FUNCTION,
        .type = function->type,
    };
    ok = lower_ir_body(lowerer, grammar, unit, &symbol, clause->body,
        function, &parameters, nullptr, nullptr, false, ir_context, units,
        nullptr, nullptr);
    core_list_free(parameters);
    if (!ok) return nullptr;
    cache_clause_function(state, layer, clause->ordinal, function);
    return function;
}

ir_lower_result_t
n00bb_wrap_construct_layer(ir_lower_context_t *context, parse_visit_t *visit,
                           th_type *layer, ir_span_t span)
{
    n00bb_lower_context_t *lower = context ? context->user : nullptr;
    core_translation_unit_t *unit = lower ? lower->unit : nullptr;
    n00bb_tu_state_t *state = unit ? tu_state(unit) : nullptr;
    const n00bb_wrap_declaration_t *wrapper = unit
        ? n00bb_wrap_layer_declaration(unit, layer) : nullptr;
    if (!lower || !state || !wrapper)
        return (ir_lower_result_t){.status = IR_LOWER_FAILED};

    ir_value_t *object = n00bb_object_allocate(context, layer, nullptr, span);
    if (!object)
        return lower_internal(context, span,
            "could not allocate the wrapped object");

    const n00bb_wrap_clause_t *clause = find_init_clause(wrapper);
    if (!clause)
        return (ir_lower_result_t){IR_LOWER_VALUE, object};

    ir_func_t *init = n00bb_wrap_lower_init_clause(lower->lowerer,
        visit->grammar, unit, lower->units, lower->ir_context, wrapper,
        clause, layer);
    if (!init)
        return lower_internal(context, span,
            "could not lower the wrapper constructor");

    ir_value_t *callee = ir_func_address(context->module, init);
    ir_instr_t *call = callee
        ? ir_lower_emit_instruction(context, IR_OP_CALL, span) : nullptr;
    parse_tree_t *args = child_nt(visit->grammar, visit->node,
        CORE_STRING_STATIC("call-args"));
    core_list_t(n00bb_tree_ptr_t) positional = core_list_new(n00bb_tree_ptr_t);
    collect_positional_nodes(visit->grammar,
        child_nt(visit->grammar, args, CORE_STRING_STATIC("positional-args")),
        &positional);
    core_list_t(n00bb_tree_ptr_t) keywords = core_list_new(n00bb_tree_ptr_t);
    collect_keyword_nodes(visit->grammar,
        child_nt(visit->grammar, args, CORE_STRING_STATIC("keyword-args")),
        &keywords);
    bool ok = call
        && ir_lower_set_temp_dest(context, call,
               CORE_STRING_STATIC("__wrap_init_"),
               n00bb_ir_builtin_type(context->module,
                   CORE_STRING_STATIC("nil")))
        && ir_instr_operand_value(call, callee)
        && ir_instr_operand_value(call, object);
    for (size_t i = 0; ok && i < positional.len; i++) {
        ir_value_t *value = ir_lower_node_value(context, positional.data[i]);
        ok = value && ir_instr_operand_value(call, value);
    }
    for (size_t i = 0; ok && i < keywords.len; i++) {
        parse_tree_t *expression = child_nt(visit->grammar, keywords.data[i],
            CORE_STRING_STATIC("expression"));
        ir_value_t *value = expression
            ? ir_lower_node_value(context, expression) : nullptr;
        ok = value && ir_instr_operand_named(call,
            call_keyword_name(keywords.data[i]), value);
    }
    core_list_free(keywords);
    core_list_free(positional);
    ok = ok && ir_instr_set_call_signature(call, init->type);
    if (!ok)
        return lower_internal(context, span,
            "could not emit the wrapper constructor call");
    return (ir_lower_result_t){IR_LOWER_VALUE, object};
}

bool
n00bb_wrap_clause_body(parse_grammar_t *grammar, parse_tree_t *body)
{
    parse_tree_t *parent = body ? parse_tree_parent(body) : nullptr;
    return parent && nt_is(grammar, parent, CORE_STRING_STATIC("wrapper-clause"));
}

static th_type *
layer_inner_type(th_type *layer)
{
    layer = layer ? th_resolve(layer) : nullptr;
    if (!layer || th_kind_of(layer) != TH_NAMED
        || th_named_nargs(layer) != 1)
        return nullptr;
    const th_arg *arg = th_named_arg(layer, 0);
    return arg && arg->kind == TH_ARG_TYPE ? arg->type : nullptr;
}

ir_lower_result_t
n00bb_wrap_lower_proceed(ir_lower_context_t *context, parse_visit_t *visit,
                         ir_span_t span)
{
    n00bb_lower_context_t *lower = context ? context->user : nullptr;
    core_translation_unit_t *unit = lower ? lower->unit : nullptr;
    if (!lower || !unit || !context->function || !context->function->n_params)
        return lower_internal(context, span,
            "proceed outside a wrapper clause");
    ir_value_t *self = ir_func_param_value(context->function, 0);
    th_type *layer = self ? self->type : nullptr;
    th_type *inner = layer_inner_type(layer);
    if (!self || !inner)
        return lower_internal(context, span,
            "proceed has no inner layer to initialize");

    th_ctx *types = ir_module_types(context->module);
    ir_value_t *self_ref = n00bb_reference_view(context, self, span);
    th_type *inner_ref = self_ref ? n00bb_indirect_type(types, inner)
                                  : nullptr;
    ir_instr_t *cast = self_ref && inner_ref
        ? ir_lower_emit_instruction(context, IR_OP_BITCAST, span) : nullptr;
    bool ok = cast
        && ir_lower_set_temp_dest(context, cast,
               CORE_STRING_STATIC("__wrap_inner_"), inner_ref)
        && ir_instr_operand_value(cast, self_ref);
    if (!ok)
        return lower_internal(context, span,
            "could not reinterpret the inner storage for proceed");

    ir_value_t *inner_obj = n00bb_emit_indirect_read(context, cast->dest,
        inner, span);
    if (!inner_obj)
        return lower_internal(context, span,
            "could not read the inner object for proceed");
    th_type *nil = n00bb_ir_builtin_type(context->module,
        CORE_STRING_STATIC("nil"));
    th_type *outcome = nil
        ? ir_call_outcome_type(context->module,
            th_func_with_error(types, nil, th_var(types), nullptr, 0,
                               nullptr, nullptr, 0))
        : nullptr;
    th_type *result_type = outcome && th_is_closed(types, outcome)
        ? outcome : nil;
    ir_value_t *proceed_result = result_type
        ? n00bb_dispatch(context, CORE_STRING_STATIC("__init"), &inner_obj, 1,
                         result_type, span)
        : nullptr;
    if (!proceed_result)
        return lower_internal(context, span,
            "could not lower proceed to the next layer");
    if (proceed_result->kind == IR_VAL_INSTR && proceed_result->def)
        ir_annot_set(ir_module_ctx(context->module),
            &proceed_result->def->annots,
            (ir_annot_t){.key = CORE_STRING_STATIC("ir.result_discarded"),
                         .kind = IR_ANNOT_BOOL, .b = true});
    ir_lower_set_node_value(context, visit->node, proceed_result);
    return (ir_lower_result_t){IR_LOWER_VALUE, proceed_result};
}
