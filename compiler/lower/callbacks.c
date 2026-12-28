#include "lower_internal.h"
#include "compiler_wrap.h"
#include "ir/doms.h"

static ir_value_t *
n00bb_emit_retained_reference(ir_lower_context_t *context,
                              ir_value_t *reference, ir_span_t span);
static th_type *
n00bb_open_contract_arguments(th_ctx *types,
                              n00bb_callback_contract_t *contract,
                              th_type *type);

static parse_sym_entry_t *
n00bb_callback_direct_function(ir_lower_context_t *context,
                                parse_visit_t *visit, parse_tree_t *node)
{
    n00bb_lower_context_t *lower = context ? context->user : nullptr;
    while (lower && node && !core_tree_is_leaf(node)) {
        parse_sym_entry_t *symbol = canonical_symbol(n00bb_named_function(
            visit->grammar, lower->unit, node));
        if (symbol) return symbol;
        if (core_tree_num_children(node) != 1) break;
        node = core_tree_child(node, 0);
    }
    return nullptr;
}

static ir_value_t *
n00bb_callback_handler_value(ir_lower_context_t *context,
                             parse_visit_t *visit, parse_tree_t *node,
                             ir_span_t span)
{
    n00bb_lower_context_t *lower = context ? context->user : nullptr;
    parse_sym_entry_t *symbol = n00bb_callback_direct_function(context, visit,
                                                                node);
    if (!symbol || symbol->kind != PARSE_SYM_FUNCTION)
        return ir_lower_node_value(context, node);
    n00bb_link_analysis_t *analysis = lower && tu_state(lower->unit)
        ? tu_state(lower->unit)->link_analysis : nullptr;
    core_translation_unit_t *owner = lower
        ? unit_for_symbol(visit->grammar, lower->units, symbol) : nullptr;
    n00bb_tu_state_t *owner_state = owner ? tu_state(owner) : nullptr;
    ir_func_t *function = analysis
        ? link_ir_function_for_symbol(analysis, symbol) : nullptr;
    ir_module_t *module = owner_state ? unit_module(owner_state) : nullptr;
    if (function && ir_func_is_always_inline(function)) {
        lower_report(context, N00B_DIAG_INLINE_FUNCTION_REFERENCE, span,
            N00B_TEXT_INLINE_FUNCTION_REFERENCE,
            N00BB_ARGS(ARG_TEXT(symbol->name)));
        lower_help(context, N00B_TEXT_REMOVE_INLINE_OR_CALL,
            N00BB_ARGS(ARG_TEXT(symbol->name)));
        return nullptr;
    }
    ir_value_t *reference = module && function
        ? ir_func_reference(module, function) : nullptr;
    if (!reference)
        lower_internal(context, span, "could not reference callback handler");
    return reference;
}

static ir_value_t *
n00bb_allocate_callback_capture(ir_lower_context_t *context,
                                th_type *capture, bool zero, ir_span_t span)
{
    th_ctx *types = ir_module_types(context->module);
    th_type *address_type = th_ind(types, 0, capture);
    ir_instr_t *allocation = address_type
        ? ir_lower_emit_instruction(context, IR_OP_ALLOC, span) : nullptr;
    bool ok = allocation && ir_lower_set_temp_dest(context, allocation,
            CORE_STRING_STATIC("__n00bb_callback_capture_"), address_type)
        && ir_instr_operand_type(allocation, capture)
        && ir_annot_set(ir_module_ctx(context->module), &allocation->annots,
            (ir_annot_t){.key = CORE_STRING_STATIC("n00bb.callback-capture"),
                         .kind = IR_ANNOT_BOOL, .b = true});
    th_type *nil = zero ? th_name(types, CORE_STRING_STATIC("nil")) : nullptr;
    ir_instr_t *init = ok && zero && nil
        ? ir_lower_emit_instruction(context, IR_OP_DISPATCH, span) : nullptr;
    ok = ok && (!zero || (init && ir_lower_set_temp_dest(context, init,
            CORE_STRING_STATIC("__n00bb_callback_capture_init_"), nil)
        && ir_instr_operand_name(init, CORE_STRING_STATIC("__init"))
        && ir_instr_operand_fresh(init, allocation->dest)));
    if (ok && zero) n00bb_rewrite_later(context, init);
    return ok ? allocation->dest : nullptr;
}

static bool
n00bb_callback_explicit_function_ref(parse_tree_t *node)
{
    while (node && !core_tree_is_leaf(node)) {
        parse_node_facts_t *facts = parse_tree_call_facts(node);
        if (facts && facts->call_function
            && core_string_eq(first_token_text(node), CORE_STRING_STATIC("ref")))
            return true;
        if (core_tree_num_children(node) != 1) return false;
        node = core_tree_child(node, 0);
    }
    return false;
}

static th_type *
n00bb_callback_handler_source_type(ir_lower_context_t *context,
                                   parse_visit_t *visit, parse_tree_t *node,
                                   ir_value_t *handler)
{
    parse_sym_entry_t *direct = n00bb_callback_direct_function(context,
                                                                visit, node);
    th_type *actual = direct
        ? n00bb_symbol_signature(direct)
        : handler && handler->type ? th_resolve(handler->type) : nullptr;
    actual = actual ? th_resolve(actual) : nullptr;
    if (actual && th_kind_of(actual) == TH_INDIRECTION)
        actual = th_resolve(th_ind_referent(actual));
    if (actual && th_kind_of(actual) == TH_BINDER)
        actual = th_instantiate(ir_module_types(context->module), actual);
    return actual;
}

static bool
n00bb_callback_wrapper_init(core_translation_unit_t *unit, th_type *type)
{
    n00bb_tu_state_t *state = unit ? tu_state(unit) : nullptr;
    th_type *current = type ? th_resolve(type) : nullptr;
    for (size_t depth = 0; state && current && depth < 64; depth++) {
        const n00bb_wrap_declaration_t *wrapper =
            n00bb_wrap_layer_declaration(unit, current);
        if (!wrapper) return false;
        th_type *inner = n00bb_wrap_layer_inner(state->types, current);
        if (inner && n00bb_wrap_find_clause_for_inner(unit, wrapper, inner,
                CORE_STRING_STATIC("__init"))) return true;
        current = inner ? th_resolve(inner) : nullptr;
    }
    return false;
}

static bool
n00bb_callback_handler_matches(ir_lower_context_t *context,
                               parse_visit_t *visit, parse_tree_t *node,
                               ir_value_t *handler, th_type *expected)
{
    th_type *actual = n00bb_callback_handler_source_type(context, visit, node,
                                                          handler);
    expected = expected ? th_resolve(expected) : nullptr;
    return actual && expected && th_kind_of(actual) == TH_FUNCTION
        && th_kind_of(expected) == TH_FUNCTION
        && (th_env_type_pattern_subsumes(actual, expected)
            || th_env_type_pattern_subsumes(expected, actual));
}

static ir_value_t *
n00bb_emit_retained_reference(ir_lower_context_t *context,
                              ir_value_t *reference, ir_span_t span)
{
    if (!context || !reference
        || (!n00bb_open_type(context, reference->type)
            && th_kind_of(th_resolve(reference->type)) != TH_INDIRECTION))
        return nullptr;
    ir_instr_t *retain = ir_lower_emit_instruction(context, IR_OP_RETAIN_REF,
                                                   span);
    if (!retain || !ir_lower_set_temp_dest(context, retain,
                                           CORE_STRING_STATIC("__n00bb_retained_ref_"),
                                           reference->type)
        || !ir_instr_operand_value(retain, reference))
        return nullptr;
    return retain->dest;
}

static th_type *
n00bb_open_contract_arguments(th_ctx *types,
                              n00bb_callback_contract_t *contract,
                              th_type *type)
{
    core_string_t name = {0};
    th_type *resolved = th_resolve(type);
    if (th_kind_of(resolved) != TH_NAMED || th_named_nargs(resolved)
        || !th_named_info(resolved, &name, nullptr, nullptr))
        return type;
    th_type **variables = nullptr;
    size_t arity = th_free_vars(types, contract->handler_type, &variables);
    if (!arity) return type;
    th_arg *arguments = core_alloc_array(th_arg, arity);
    for (size_t i = 0; i < arity; i++)
        arguments[i] = (th_arg){.kind = TH_ARG_TYPE, .type = th_var(types)};
    th_type *applied = th_apply(types, name, arguments, arity);
    core_free(arguments);
    return applied ? applied : type;
}

bool
n00bb_lower_callback_annotation(ir_lower_context_t *context,
                                parse_visit_t *visit, bool entering,
                                void *opaque)
{
    (void)opaque;
    if (!entering) return true;
    parse_tree_t *args = child_nt(visit->grammar, visit->node,
        CORE_STRING_STATIC("call-args"));
    core_list_t(n00bb_tree_ptr_t) positional =
        core_list_new(n00bb_tree_ptr_t);
    collect_positional_nodes(visit->grammar,
        child_nt(visit->grammar, args, CORE_STRING_STATIC("positional-args")),
        &positional);
    parse_tree_t *handler = positional.len ? positional.data[0] : nullptr;
    parse_sym_entry_t *symbol = n00bb_callback_direct_function(context, visit,
                                                                handler);
    bool ok = true;
    if (symbol && symbol->kind == PARSE_SYM_FUNCTION) {
        n00bb_mark_names_called(handler);
        ok = ir_lower_skip_value(context, visit->node, handler);
    }
    core_list_free(positional);
    return ok;
}

bool
validate_callback_dispatch(n00bb_link_analysis_t *analysis)
{
    if (!analysis) return false;
    bool ok = true;
    for (size_t u = 0; u < analysis->units.len; u++) {
        core_translation_unit_t *unit = analysis->units.data[u];
        n00bb_tu_state_t *state = tu_state(unit);
        ir_module_t *module = state ? state->ir_module : nullptr;
        for (size_t f = 0; module && f < ir_func_count(module); f++) {
            ir_func_t *function = ir_func_at(module, f);
            if (!function || !function->n_blocks
                || !core_string_eq(function->name,
                                   CORE_STRING_STATIC("__call"))) continue;
            th_type *signature = th_resolve(function->type);
            const th_param *self = th_kind_of(signature) == TH_FUNCTION
                && th_func_nparams(signature)
                ? th_func_param(signature, 0) : nullptr;
            n00bb_callback_contract_t *contract = self
                ? n00bb_callback_contract_for_type(state, self->type) : nullptr;
            if (!contract || !contract->custom_call || !contract->call_hook)
                continue;
            ir_doms_t *doms = ir_doms_of(function);
            if (!doms) return false;
            bool dispatches = false;
            for (uint32_t b = 0; !dispatches && b < function->n_blocks; b++) {
                ir_block_t *block = function->blocks[b];
                if (!ir_block_reachable(doms, block)) continue;
                for (uint32_t i = 0; !dispatches && i < block->n_instrs; i++)
                    dispatches = ir_annot_get(&block->instrs[i]->annots,
                        CORE_STRING_STATIC("n00bb.callback-dispatch")) != nullptr;
            }
            ir_doms_free(doms);
            if (!dispatches) {
                n00bb_report(core_translation_unit_diagnostics(unit), unit,
                    N00B_DIAG_CALLBACK_DISPATCH_REQUIRED,
                    link_source_location(contract->call_hook->decl_node),
                    N00B_TEXT_CALLBACK_DISPATCH_REQUIRED, N00BB_NO_ARGS);
                ok = false;
            }
        }
    }
    return ok;
}

static n00bb_written_call_t *
n00bb_callback_init_written(parse_visit_t *visit, parse_tree_t *args,
    const core_list_t(n00bb_tree_ptr_t) *positional,
    const core_list_t(n00bb_tree_ptr_t) *keywords)
{
    n00bb_written_call_t *written = n00bb_written_call_record(
        visit->grammar, visit->node, args);
    if (!written || !written->positional.len) return written;
    for (size_t i = 1; i < written->positional.len; i++)
        written->positional.data[i - 1] = written->positional.data[i];
    written->positional.len--;
    for (size_t i = 0; i < written->positional.len; i++)
        written->positional.data[i].expression = positional->data[i + 1];
    for (size_t i = 0; i < written->keywords.len; i++)
        written->keywords.data[i].expression = child_nt(visit->grammar,
            keywords->data[i], CORE_STRING_STATIC("expression"));
    return written;
}

ir_lower_result_t
n00bb_lower_callback_create(ir_lower_context_t *context,
                            parse_visit_t *visit,
                            ir_value_t *const *operands,
                            size_t operand_count,
                            th_type *result_type, ir_span_t span,
                            void *opaque)
{
    (void)operands;
    (void)operand_count;
    n00bb_deferred_callback_t *deferred = opaque;
    n00bb_lower_context_t *lower = context ? context->user : nullptr;
    n00bb_tu_state_t *state = lower ? tu_state(lower->unit) : nullptr;
    th_type *declared = parse_tree_type(child_nt(visit->grammar, visit->node,
        CORE_STRING_STATIC("type-spec")));
    if (declared) result_type = declared;
    th_type *resolved_result = result_type ? th_resolve(result_type) : nullptr;
    if (!declared && (!resolved_result
            || th_kind_of(resolved_result) == TH_VAR)) {
        parse_tree_t *args = child_nt(visit->grammar, visit->node,
            CORE_STRING_STATIC("call-args"));
        core_list_t(n00bb_tree_ptr_t) positional =
            core_list_new(n00bb_tree_ptr_t);
        core_list_t(n00bb_tree_ptr_t) keywords =
            core_list_new(n00bb_tree_ptr_t);
        collect_positional_nodes(visit->grammar,
            child_nt(visit->grammar, args,
                CORE_STRING_STATIC("positional-args")), &positional);
        collect_keyword_nodes(visit->grammar,
            child_nt(visit->grammar, args,
                CORE_STRING_STATIC("keyword-args")), &keywords);
        n00bb_deferred_callback_t *pending =
            core_alloc(n00bb_deferred_callback_t);
        pending->node = visit->node;
        pending->argument_count = positional.len > 0
            ? positional.len - 1 + keywords.len : 0;
        pending->arguments = pending->argument_count
            ? core_alloc_array(ir_value_t *, pending->argument_count) : nullptr;
        pending->handler = positional.len > 0
            ? n00bb_callback_handler_value(context, visit,
                positional.data[0], span) : nullptr;
        bool lowered = pending->handler != nullptr
            && (!pending->argument_count || pending->arguments);
        for (size_t i = 1; lowered && i < positional.len; i++) {
            pending->arguments[i - 1] =
                ir_lower_node_value(context, positional.data[i]);
            lowered = pending->arguments[i - 1] != nullptr;
        }
        for (size_t i = 0; lowered && i < keywords.len; i++) {
            parse_tree_t *expression = child_nt(visit->grammar,
                keywords.data[i], CORE_STRING_STATIC("expression"));
            size_t at = positional.len - 1 + i;
            pending->arguments[at] = expression
                ? ir_lower_node_value(context, expression) : nullptr;
            lowered = pending->arguments[at] != nullptr;
        }
        core_list_free(positional);
        core_list_free(keywords);
        if (!lowered) {
            core_free(pending->arguments);
            core_free(pending);
            return (ir_lower_result_t){.status = IR_LOWER_FAILED};
        }
        if (!result_type) result_type = th_var(state->types);
        ir_instr_t *placeholder = ir_lower_emit_instruction(context,
            IR_OP_CALLBACK_CREATE, span);
        if (!placeholder || !ir_lower_set_temp_dest(context, placeholder,
                CORE_STRING_STATIC("__n00bb_callback_inferred_"), result_type)) {
            core_free(pending->arguments);
            core_free(pending);
            return lower_internal(context, span,
                "could not emit inferred callback construction");
        }
        core_dict_put(&state->deferred_callbacks, placeholder, pending);
        n00bb_rewrite_later(context, placeholder);
        return (ir_lower_result_t){IR_LOWER_VALUE, placeholder->dest};
    }
    if (n00bb_callback_rejected(state, result_type))
        return (ir_lower_result_t){.status = IR_LOWER_FAILED};
    th_type *callback_type = n00bb_callback_construction_type(lower->unit,
                                                               result_type);
    n00bb_callback_contract_t *contract = callback_type
        ? n00bb_callback_contract_for_type(state, callback_type) : nullptr;
    if (!contract || !contract->call_type || !contract->handler_type) {
        parse_tree_t *type_node = child_nt(visit->grammar, visit->node,
            CORE_STRING_STATIC("type-spec"));
        core_string_t type = lower_type_node_text(lower->unit, type_node);
        ir_lower_result_t failed = lower_report(context,
            N00B_DIAG_CALLBACK_CONSTRUCTOR_TARGET, span,
            N00B_TEXT_CALLBACK_CONSTRUCTOR_TARGET, N00BB_ARGS(ARG_TEXT(type)));
        core_free(type.data);
        return failed;
    }
    bool wrapped = n00bb_wrap_layer_declaration(lower->unit,
                                                 result_type) != nullptr;
    if (!wrapped) {
        result_type = n00bb_open_contract_arguments(
            ir_module_types(context->module), contract, result_type);
        callback_type = result_type;
    }
    parse_tree_t *child = visit->node;
    for (parse_tree_t *at = parse_tree_parent(child); at;
         child = at, at = parse_tree_parent(at)) {
        if (nt_is(visit->grammar, at, CORE_STRING_STATIC("sym-decl"))) {
            parse_tree_t *initializer = child_nt(visit->grammar, at,
                CORE_STRING_STATIC("expression"));
            parse_sym_entry_t *binding = parse_tree_sym(at);
            if (child == initializer && binding
                && binding->kind == PARSE_SYM_VARIABLE
                && binding->decl_node == at && binding->type
                && th_kind_of(th_resolve(binding->type)) == TH_VAR) {
                th_type *bound = th_fill(binding->type, result_type);
                if (bound) {
                    binding->type = bound;
                    parse_tree_set_type(at, bound);
                }
            }
            break;
        }
        if (core_tree_num_children(at) != 1) break;
    }
    if (!n00bb_register_callback_representation(context->module, callback_type))
        return lower_internal(context, span,
            "callback construction has no registered value representation");

    parse_tree_t *args = child_nt(visit->grammar, visit->node, CORE_STRING_STATIC("call-args"));
    core_list_t(n00bb_tree_ptr_t) positional =
        core_list_new(n00bb_tree_ptr_t);
    core_list_t(n00bb_tree_ptr_t) keywords =
        core_list_new(n00bb_tree_ptr_t);
    collect_positional_nodes(visit->grammar,
        child_nt(visit->grammar, args, CORE_STRING_STATIC("positional-args")), &positional);
    collect_keyword_nodes(visit->grammar,
        child_nt(visit->grammar, args, CORE_STRING_STATIC("keyword-args")), &keywords);
    const size_t hidden = 1;
    bool custom_init = n00bb_type_has_constructor(lower->unit, callback_type);
    bool wrapper_init = wrapped
        && n00bb_callback_wrapper_init(lower->unit, result_type);
    bool emitted = positional.len >= hidden
        && (custom_init || wrapper_init
            || (positional.len == hidden && keywords.len == 0));
    if (!custom_init && !wrapper_init
        && (positional.len > hidden || keywords.len)) {
        core_string_t type = lower_type_text(context, result_type);
        (void)lower_report(context, N00B_DIAG_CALLBACK_INIT_ARGUMENTS, span,
            N00B_TEXT_CALLBACK_INIT_ARGUMENTS, N00BB_ARGS(ARG_TEXT(type)));
        lower_help(context, N00B_TEXT_DECLARE_CALLBACK_INIT, N00BB_NO_ARGS);
        core_free(type.data);
        emitted = false;
    }
    if (positional.len
        && n00bb_callback_explicit_function_ref(positional.data[0])) {
        ir_span_t handler_span = lower_span_for_tree(context,
            positional.data[0]);
        (void)lower_report(context, N00B_DIAG_CALLBACK_EXPLICIT_FUNCTION_REF,
            handler_span, N00B_TEXT_CALLBACK_EXPLICIT_FUNCTION_REF,
            N00BB_NO_ARGS);
        lower_help(context, N00B_TEXT_REMOVE_CALLBACK_HANDLER_REF,
            N00BB_NO_ARGS);
    }
    ir_value_t *handler = emitted
        ? deferred ? deferred->handler
                   : n00bb_callback_handler_value(context, visit,
                        positional.data[0],
                        lower_span_for_tree(context, positional.data[0]))
        : nullptr;
    handler = handler
        ? n00bb_emit_retained_reference(context, handler,
                                        lower_span_for_tree(context,
                                            positional.data[0]))
        : nullptr;
    ir_value_t *state_reference = nullptr;
    if (emitted && contract->capture_type) {
        ir_value_t *capture = n00bb_allocate_callback_capture(context,
            contract->capture_type, !custom_init, span);
        state_reference = capture
            ? n00bb_emit_retained_reference(context, capture, span) : nullptr;
    }
    emitted = emitted && handler
        && (!contract->capture_type || state_reference);

    th_type *call_contract = n00bb_specialize_callback_signature(state->types,
        contract, callback_type, contract->call_type);
    th_type *handler_contract = n00bb_specialize_callback_signature(
        state->types,
        contract, callback_type, contract->handler_type);
    if (emitted && handler
        && !n00bb_callback_handler_matches(context, visit,
            positional.data[0], handler, handler_contract)) {
        th_type *actual = n00bb_callback_handler_source_type(context, visit,
            positional.data[0], handler);
        core_string_t callback_text = lower_type_text(context, result_type);
        core_string_t actual_text = lower_type_text(context, actual);
        core_string_t expected_text = lower_type_text(context,
                                                      handler_contract);
        (void)lower_report(context, N00B_DIAG_CALLBACK_HANDLER_SIGNATURE,
            lower_span_for_tree(context, positional.data[0]),
            N00B_TEXT_CALLBACK_HANDLER_SIGNATURE,
            N00BB_ARGS(ARG_TEXT(callback_text), ARG_TEXT(actual_text),
                       ARG_TEXT(expected_text)));
        core_free(callback_text.data);
        core_free(actual_text.data);
        core_free(expected_text.data);
        emitted = false;
    }
    core_list_t(n00bb_ir_value_ptr_t) arguments =
        core_list_new(n00bb_ir_value_ptr_t);
    for (size_t i = hidden; emitted && !wrapped && i < positional.len; i++) {
        ir_value_t *value = deferred
            ? deferred->arguments[i - hidden]
            : ir_lower_node_value(context, positional.data[i]);
        emitted = value != nullptr;
        if (emitted) core_list_push(arguments, value);
    }
    for (size_t i = 0; emitted && !wrapped && i < keywords.len; i++) {
        parse_tree_t *expression = child_nt(visit->grammar,
            keywords.data[i], CORE_STRING_STATIC("expression"));
        core_string_t keyword = call_keyword_name(keywords.data[i]);
        ir_value_t *value = deferred
            ? deferred->arguments[positional.len - hidden + i]
            : expression ? ir_lower_node_value(context, expression) : nullptr;
        emitted = keyword.data && value != nullptr;
        if (emitted) core_list_push(arguments, value);
    }
    ir_instr_t *instruction = emitted
        ? ir_lower_emit_instruction(context, IR_OP_CALLBACK_CREATE, span)
        : nullptr;
    emitted = instruction && ir_lower_set_temp_dest(context, instruction,
        CORE_STRING_STATIC("__n00bb_callback_"), callback_type)
        && call_contract && handler_contract
        && ir_instr_set_callback_contract(instruction, call_contract,
                                          handler_contract);
    if (emitted) emitted = ir_instr_operand_value(instruction, handler);
    if (emitted && state_reference)
        emitted = ir_instr_operand_value(instruction, state_reference);
    size_t extra = positional.len > hidden ? positional.len - hidden : 0;
    for (size_t i = 0; emitted && !wrapped && !custom_init
         && i < arguments.len; i++)
        emitted = i < extra
            ? ir_instr_operand_value(instruction, arguments.data[i])
            : ir_instr_operand_named(instruction,
                  call_keyword_name(keywords.data[i - extra]),
                  arguments.data[i]);
    ir_value_t *constructed = emitted ? instruction->dest : nullptr;
    if (emitted && custom_init && !wrapped) {
        th_type *address_type = n00bb_indirect_type(state->types, result_type);
        ir_instr_t *storage = address_type
            ? ir_lower_emit_instruction(context, IR_OP_ALLOC, span) : nullptr;
        emitted = storage && ir_lower_set_temp_dest(context, storage,
                CORE_STRING_STATIC("__n00bb_callback_init_storage_"),
                address_type)
            && ir_instr_operand_type(storage, result_type)
            && n00bb_emit_indirect_write(context, storage->dest,
                                         instruction->dest, span);
        ir_instr_t *init = emitted
            ? ir_lower_emit_instruction(context, IR_OP_DISPATCH, span)
            : nullptr;
        emitted = init && ir_lower_set_temp_dest(context, init,
                CORE_STRING_STATIC("__n00bb_callback_init_"),
                th_name(state->types, CORE_STRING_STATIC("nil")))
            && ir_instr_operand_name(init, CORE_STRING_STATIC("__init"))
            && ir_instr_operand_fresh(init, storage->dest);
        for (size_t i = 0; emitted && i < arguments.len; i++)
            emitted = i < extra
                ? ir_instr_operand_value(init, arguments.data[i])
                : ir_instr_operand_named(init,
                      call_keyword_name(keywords.data[i - extra]),
                      arguments.data[i]);
        n00bb_written_call_t *written = emitted
            ? n00bb_callback_init_written(visit, args, &positional, &keywords)
            : nullptr;
        n00bb_written_call_t *inference = emitted
            ? n00bb_callback_init_written(visit, args, &positional, &keywords)
            : nullptr;
        emitted = written && inference;
        if (emitted) {
            core_dict_put(&tu_state(lower->unit)->callback_call_sites, init,
                          written);
            core_dict_put(&tu_state(lower->unit)->dispatch_calls, init,
                          inference);
            n00bb_rewrite_later(context, init);
        }
        else {
            if (written) n00bb_written_call_free(written);
            if (inference) n00bb_written_call_free(inference);
        }
        constructed = emitted
            ? n00bb_emit_indirect_read(context, storage->dest, result_type,
                                       span) : nullptr;
        emitted = constructed != nullptr;
    }
    core_list_free(arguments);
    core_list_free(positional);
    core_list_free(keywords);
    if (!emitted)
        return lower_failed_after(context, span,
            CORE_STRING_STATIC("could not emit semantic callback construction"));
    if (wrapped)
        return n00bb_wrap_construct_callback_layer(context, visit, result_type,
                                                   constructed, deferred, span);
    return (ir_lower_result_t){IR_LOWER_VALUE, constructed};
}
