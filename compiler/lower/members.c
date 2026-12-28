#include "lower_internal.h"

static ir_lower_result_t
n00bb_lower_referent_read(ir_lower_context_t *context, parse_visit_t *visit,
                          th_type *result_type, ir_span_t span);
static ir_lower_result_t
n00bb_lower_tuple_field(ir_lower_context_t *context, parse_visit_t *visit,
                        th_type *result_type, ir_span_t span);

static ir_lower_result_t
n00bb_lower_referent_read(ir_lower_context_t *context, parse_visit_t *visit,
                          th_type *result_type, ir_span_t span)
{
    n00bb_lower_context_t *lower = context->user;
    ir_value_t *address = lower ? n00bb_referent_address(context,
        visit->grammar, visit->node, span) : nullptr;
    if (!address)
        return lower_report(context, N00B_DIAG_VALUE_NEEDS_REFERENCE, span,
            N00B_TEXT_VALUE_READS_THROUGH_A_REFERENCE,
            N00BB_NO_ARGS);
    ir_instr_t *load = ir_lower_emit_instruction(context, IR_OP_LOAD, span);
    if (!load || !ir_lower_set_temp_dest(context, load,
            CORE_STRING_STATIC("__n00bb_"), result_type)
        || !ir_instr_operand_value(load, address)
        || !n00bb_set_reference_access(lower->ir_context, load->dest,
                                       result_type))
        return lower_internal(context, span,
                           "could not load through a reference");
    return (ir_lower_result_t){IR_LOWER_VALUE, load->dest};
}

static th_type *
n00bb_callback_binding_type(n00bb_lower_context_t *lower,
                            parse_sym_entry_t *symbol, size_t depth)
{
    if (!lower || !symbol || depth > 16) return nullptr;
    th_type *type = symbol->type ? th_resolve(symbol->type) : nullptr;
    if (type && th_kind_of(type) != TH_VAR) return type;
    parse_tree_t *initializer = parse_sym_binding(symbol,
        CORE_STRING_STATIC("n00bb.initializer-expression"));
    if (!initializer) return nullptr;
    if (nt_is(lower->grammar, initializer,
              CORE_STRING_STATIC("callback-expr"))) {
        parse_tree_t *spec = child_nt(lower->grammar, initializer,
                                      CORE_STRING_STATIC("type-spec"));
        return spec ? parse_tree_type(spec) : nullptr;
    }
    for (size_t wrappers = 0; initializer && wrappers < 16; wrappers++) {
        type = parse_tree_type(initializer);
        type = type ? th_resolve(type) : nullptr;
        if (type && th_kind_of(type) != TH_VAR) return type;
        parse_node_facts_t *facts = parse_tree_call_facts(initializer);
        parse_sym_entry_t *function = facts
            ? canonical_symbol(facts->call_function) : nullptr;
        if (function && function->kind == PARSE_SYM_FUNCTION) {
            th_type *signature = constructor_signature_instance(
                tu_state(lower->unit)->types, function);
            signature = signature ? th_resolve(signature) : nullptr;
            return signature && th_kind_of(signature) == TH_FUNCTION
                ? th_func_ret(signature) : nullptr;
        }
        parse_sym_entry_t *target = attached_symbol(lower->grammar,
                                                    lower->unit, initializer);
        if (target && target->kind == PARSE_SYM_VARIABLE)
            return n00bb_callback_binding_type(lower, target, depth + 1);
        if (core_tree_num_children(initializer) != 1) break;
        initializer = core_tree_child(initializer, 0);
    }
    return nullptr;
}

static th_type *
n00bb_infer_callback_receiver(ir_lower_context_t *context,
                               ir_value_t *value, size_t depth)
{
    if (!value || depth > 16) return nullptr;
    th_type *type = value->type ? th_resolve(value->type) : nullptr;
    if (type && th_kind_of(type) != TH_VAR) return type;
    ir_instr_t *def = value->def;
    if (!def) return nullptr;
    if (def->op == IR_OP_CALL || def->op == IR_OP_CALLBACK_INVOKE) {
        th_type *signature = ir_instr_call_signature(def);
        th_type *returned = signature
            && th_kind_of(th_resolve(signature)) == TH_FUNCTION
            ? th_func_ret(th_resolve(signature)) : nullptr;
        if (returned && th_kind_of(th_resolve(returned)) != TH_VAR)
            return returned;
    }
    if ((def->op == IR_OP_COPY || def->op == IR_OP_NOMINAL_CAST)
        && def->n_operands) {
        ir_value_t *source = ir_operand_value(&def->operands[0]);
        if (source) return n00bb_infer_callback_receiver(context, source,
                                                          depth + 1);
    }
    return nullptr;
}

static ir_lower_result_t
n00bb_lower_tuple_field(ir_lower_context_t *context, parse_visit_t *visit,
                        th_type *result_type, ir_span_t span)
{
    if (parse_tree_names_called(visit->node))
        return (ir_lower_result_t){IR_LOWER_NO_VALUE, nullptr};
    parse_tree_t *base_node = core_tree_child(visit->node, 0);
    ir_value_t *base = ir_lower_node_value(context, base_node);
    th_type *record = base ? th_resolve(base->type) : nullptr;
    core_string_t name = parse_tree_leaf_text(core_tree_child(visit->node, 2));
    n00bb_lower_context_t *lower = context->user;
    n00bb_tu_state_t *state = lower ? tu_state(lower->unit) : nullptr;
    th_type *declared = parse_tree_type(base_node);
    if (record && th_kind_of(record) == TH_VAR
        && (!declared || th_kind_of(th_resolve(declared)) == TH_VAR)) {
        parse_sym_entry_t *binding = ir_lower_read_variable(context, base);
        th_type *inferred = n00bb_callback_binding_type(lower, binding, 0);
        if (!inferred)
            inferred = n00bb_infer_callback_receiver(context, base, 0);
        th_type *resolved = inferred ? th_resolve(inferred) : nullptr;
        th_type *receiver = resolved && th_kind_of(resolved) == TH_INDIRECTION
            ? th_resolve(th_ind_referent(resolved)) : resolved;
        n00bb_callback_contract_t *candidate = receiver
            ? n00bb_callback_contract_for_type(state, receiver) : nullptr;
        declared = candidate && candidate->capture_type ? inferred : declared;
    }
    if (record && th_kind_of(record) == TH_VAR && declared
        && th_kind_of(th_resolve(declared)) != TH_VAR) {
        ir_instr_t *typed = ir_lower_emit_instruction(context, IR_OP_COPY,
                                                       span);
        if (!typed || !ir_lower_set_temp_dest(context, typed,
                CORE_STRING_STATIC("__n00bb_callback_typed_"), declared)
            || !ir_instr_operand_value(typed, base))
            return lower_internal(context, span,
                "could not constrain a callback field receiver");
        base = typed->dest;
        record = declared;
    }
    th_type *callback_receiver = record
        && th_kind_of(record) == TH_INDIRECTION
        ? th_resolve(th_ind_referent(record)) : record;
    n00bb_callback_contract_t *callback = callback_receiver
        ? n00bb_callback_contract_for_type(state, callback_receiver) : nullptr;
    if (callback && callback->capture_type) {
        ir_value_t *address = n00bb_field_storage(context, base, nullptr,
                                                  name, result_type, span);
        ir_instr_t *load = address
            ? ir_lower_emit_instruction(context, IR_OP_LOAD, span) : nullptr;
        if (!load || !ir_lower_set_temp_dest(context, load,
                CORE_STRING_STATIC("__n00bb_"), result_type)
            || !ir_instr_operand_value(load, address))
            return lower_internal(context, span,
                "could not load a callback capture field");
        if (state)
            n00bb_note_lowered_field_use(state->link_analysis, visit->node,
                                         base, name);
        n00bb_note_field_read(context, load->dest, visit->node);
        return (ir_lower_result_t){IR_LOWER_VALUE, load->dest};
    }
    if (!record || (th_kind_of(record) == TH_RECORD
                    && !record_lookup_text(nullptr, record, name)))
        return (ir_lower_result_t){IR_LOWER_NO_VALUE, nullptr};
    ir_value_t *field = n00bb_extract_step(context, base,
        (n00bb_projection_step_t){.name = name}, result_type, span);
    if (field && state)
        n00bb_note_lowered_field_use(state->link_analysis, visit->node,
                                     base, name);
    if (field) n00bb_note_field_read(context, field, visit->node);
    return field ? (ir_lower_result_t){IR_LOWER_VALUE, field}
                 : lower_internal(context, span,
                                  "could not emit a tuple field read");
}

ir_lower_result_t
n00bb_lower_module_member(ir_lower_context_t *context, parse_visit_t *visit,
                          ir_value_t *const *operands, size_t operand_count,
                          th_type *result_type, ir_span_t span, void *state)
{
    (void)operands;
    (void)state;
    if (operand_count || !result_type)
        return lower_internal(context, span,
                              "module member has no type");
    if (referent_access_node(visit->grammar, visit->node))
        return n00bb_lower_referent_read(context, visit, result_type, span);
    parse_node_resolution_t resolution = parse_tree_resolution(visit->node);
    parse_sym_entry_t *named = resolution.kind == PARSE_NODE_RESOLUTION_SYMBOL
            && resolution.target.symbol
        ? canonical_symbol(resolution.target.symbol) : nullptr;
    if (named && named->kind == PARSE_SYM_FUNCTION
        && !parse_tree_names_called(visit->node)) {
        lower_report(context, N00B_DIAG_FUNCTION_NAME_AS_VALUE, span,
                     N00B_TEXT_FUNCTION_NAME_AS_VALUE,
                     N00BB_ARGS(ARG_TEXT(named->name)));
        lower_help(context, N00B_TEXT_WRITE_REF_FUNCTION,
                   N00BB_ARGS(ARG_TEXT(named->name)));
        return (ir_lower_result_t){.status = IR_LOWER_FAILED};
    }
    if (named && named->kind == PARSE_SYM_TYPEDEF && named->type)
        return n00bb_emit_type_literal(context, named->type, span);
    __int128 folded = 0;
    if (resolution.kind == PARSE_NODE_RESOLUTION_SYMBOL
        && n00bb_untyped_integer_const(visit->grammar,
                                       resolution.target.symbol, &folded))
        return n00bb_emit_untyped_const(context, folded, span);
    if (resolution.kind == PARSE_NODE_RESOLUTION_SYMBOL
        && resolution.target.symbol
        && resolution.target.symbol->kind == PARSE_SYM_ENUM_CONST) {
        parse_sym_entry_t *member = resolution.target.symbol;
        n00bb_lower_context_t *lower = context->user;
        if (lower && n00bb_flagset_instance_access(visit->grammar,
                lower->unit, visit->node, member)) {
            parse_tree_t *base_node = core_tree_child(visit->node, 0);
            ir_value_t *base = ir_lower_node_value(context, base_node);
            n00bb_flagset_value_t *value = member->has_static_value
                ? member->static_value : nullptr;
            ir_instr_t *mask = value
                ? ir_lower_emit_instruction(context, IR_OP_BITSET_CONST, span)
                : nullptr;
            ir_instr_t *slice = mask
                ? ir_lower_emit_instruction(context,
                                            IR_OP_BITSET_INTERSECTION, span)
                : nullptr;
            if (!base || !value || !mask || !slice
                || !ir_lower_set_temp_dest(context, mask, CORE_STRING_STATIC("__n00bb_"),
                    member->type)
                || !ir_instr_operand_name(mask, member->name)
                || !ir_instr_operand_uint(mask, value->mask)
                || !ir_lower_set_temp_dest(context, slice,
                    CORE_STRING_STATIC("__n00bb_"), member->type)
                || !ir_instr_operand_value(slice, base)
                || !ir_instr_operand_value(slice, mask->dest))
                return lower_internal(context, span,
                                   "could not emit a flagset slice");
            return (ir_lower_result_t){IR_LOWER_VALUE, slice->dest};
        }
        ir_value_t *constant = n00bb_emit_enum_member(context, member, span);
        if (!constant)
            return lower_internal(context, span,
                "could not emit the enum or flagset constant");
        return (ir_lower_result_t){IR_LOWER_VALUE, constant};
    }
    if (resolution.kind == PARSE_NODE_RESOLUTION_NONE
        && core_tree_num_children(visit->node) == 3)
        return n00bb_lower_tuple_field(context, visit, result_type, span);
    if (resolution.kind != PARSE_NODE_RESOLUTION_SYMBOL
        || !resolution.target.symbol
        || resolution.target.symbol->kind != PARSE_SYM_VARIABLE)
        return (ir_lower_result_t){.status = IR_LOWER_NO_VALUE};
    if (core_tree_num_children(visit->node) != 3)
        return (ir_lower_result_t){.status = IR_LOWER_NO_VALUE};
    if (th_option_item(resolution.target.symbol->type)
        && th_kind_of(th_resolve(result_type)) == TH_FUNCTION)
        return (ir_lower_result_t){.status = IR_LOWER_NO_VALUE};
    n00bb_lower_context_t *lower = context->user;
    parse_sym_entry_t *member = resolution.target.symbol;
    if (member->is_field) {
        parse_tree_t *base_node = core_tree_num_children(visit->node)
            ? core_tree_child(visit->node, 0) : nullptr;
        ir_value_t *base = base_node
            ? ir_lower_node_value(context, base_node) : nullptr;
        if (!base) return (ir_lower_result_t){IR_LOWER_FAILED, nullptr};
        bool arm = n00bb_variant_arm_symbol(member);
        ir_value_t *address = arm ? nullptr
            : n00bb_field_storage(context, base, member, member->name,
                                  result_type, span);
        ir_shape_t *shape = parse_sym_binding(member,
            CORE_STRING_STATIC("ir.array-shape"));
        if (shape && !ir_value_set_shape(address, shape))
            return lower_internal(context, span,
                "could not attach a field's array shape");
        if (address) {
            ir_instr_t *load = ir_lower_emit_instruction(context, IR_OP_LOAD,
                                                         span);
            if (!load || !ir_lower_set_temp_dest(context, load,
                CORE_STRING_STATIC("__n00bb_"), result_type)
                || !ir_instr_operand_value(load, address)
                || !n00bb_set_reference_access(lower->ir_context,
                                               load->dest, result_type))
                return lower_internal(context, span,
                    "could not load a field from its storage");
            n00bb_note_field_read(context, load->dest, visit->node);
            return (ir_lower_result_t){IR_LOWER_VALUE, load->dest};
        }
        ir_instr_t *extract = ir_lower_emit_instruction(context, IR_OP_EXTRACT,
                                                        span);
        if (!extract || !ir_lower_set_temp_dest(context, extract,
            CORE_STRING_STATIC("__n00bb_"), result_type)
            || !ir_instr_operand_value(extract, base)
            || !ir_instr_operand_name(extract, member->name)
            || !n00bb_set_reference_access(lower->ir_context,
                                           extract->dest, result_type)
            || (shape && !ir_value_set_shape(extract->dest, shape))
            || (arm && !ir_annot_set(lower->ir_context, &extract->annots,
                    (ir_annot_t){.key = N00BB_VARIANT_ARM_KEY,
                                 .kind = IR_ANNOT_BOOL, .b = true})))
            return lower_internal(context, span,
                               "could not emit a record field read");
        n00bb_note_field_read(context, extract->dest, visit->node);
        return (ir_lower_result_t){IR_LOWER_VALUE, extract->dest};
    }
    ir_value_t *binding = ir_lower_bound_value(context,
                                               resolution.target.symbol);
    if (!binding) {
        th_ctx *types = ir_ctx_types(lower->ir_context);
        core_buffer_t message = {0};
        core_string_t node_text = n00bb_print_type(types, result_type);
        core_string_t binding_text = binding
            ? n00bb_print_type(types, binding->type)
            : CORE_STRING_STATIC("<missing>");
        core_buffer_printf(&message,
            "module variable has no matching canonical storage (use: %.*s, storage: %.*s)",
            (int)node_text.u8_bytes, node_text.data,
            (int)binding_text.u8_bytes, binding_text.data);
        ir_lower_result_t failed = lower_internal_string(context, span,
            core_buffer_string(&message));
        core_buffer_release(&message);
        return failed;
    }

    ir_instr_t *copy = ir_lower_emit_instruction(context, IR_OP_COPY, span);
    if (!copy || !ir_lower_set_temp_dest(context, copy, CORE_STRING_STATIC("__n00bb_"),
                                         result_type)
        || !ir_instr_operand_value(copy, binding))
        return lower_internal(context, span,
                           "could not emit a module variable read");
    return (ir_lower_result_t){IR_LOWER_VALUE, copy->dest};
}

ir_func_t *
n00bb_record_field_method(ir_lower_context_t *context,
                          const th_env_method_t *selected,
                          ir_module_t **owner_module)
{
    n00bb_lower_context_t *lower = context ? context->user : nullptr;
    n00bb_tu_state_t *state = lower ? tu_state(lower->unit) : nullptr;
    n00bb_link_analysis_t *analysis = state ? state->link_analysis : nullptr;
    core_link_declaration_t *declaration = state && state->link
        ? linked_method_declaration(state->link, selected) : nullptr;
    parse_sym_entry_t *symbol = initializer_declaration_symbol(declaration);
    core_translation_unit_t *owner = symbol && analysis
        ? unit_for_symbol(analysis->grammar, &analysis->units, symbol)
        : nullptr;
    n00bb_tu_state_t *owner_state = owner ? tu_state(owner) : nullptr;
    if (owner_module) *owner_module = owner_state
        ? unit_module(owner_state) : nullptr;
    ir_func_t *function = symbol && analysis
        ? link_ir_function_for_symbol(analysis, symbol) : nullptr;
    return function;
}

ir_value_t *
n00bb_record_field_call(ir_lower_context_t *context, ir_block_t *block,
                        const th_env_method_t *selected,
                        ir_value_t *left, ir_value_t *right,
                        th_type *result_type, core_string_t name)
{
    ir_module_t *owner = nullptr;
    ir_func_t *function = n00bb_record_field_method(context, selected,
                                                     &owner);
    ir_value_t *callee = owner && function
        ? ir_func_address(owner, function) : nullptr;
    th_type *signature = callee ? selected->signature : nullptr;
    ir_instr_t *call = signature ? ir_instr_add(block, IR_OP_CALL) : nullptr;
    bool ok = call && ir_instr_set_dest(call, name, result_type)
        && ir_instr_operand_value(call, callee)
        && ir_instr_operand_value(call, left)
        && (!right || ir_instr_operand_value(call, right))
        && ir_instr_set_call_signature(call, signature);
    return ok ? call->dest : nullptr;
}
