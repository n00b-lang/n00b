#include "lower_internal.h"

ir_value_t *
n00bb_emit_iteration_call(ir_lower_context_t *context, core_string_t method,
                          ir_value_t *receiver, bool write_back,
                          th_type *return_type, parse_tree_t *source)
{
    ir_span_t span = lower_span_for_tree(context, source);
    n00bb_lower_context_t *lower = context->user;
    ir_value_t *result = receiver && return_type
        ? n00bb_dispatch(context, method, &receiver, 1, return_type, span)
        : nullptr;
    return result && (!write_back || ir_annot_set(lower->ir_context,
            &result->def->annots, (ir_annot_t){.key = N00BB_WRITE_BACK_KEY,
                                               .kind = IR_ANNOT_BOOL,
                                               .b = true}))
        ? result : nullptr;
}

bool
n00bb_emit_iteration_cleanup(ir_lower_context_t *context,
                             n00bb_loop_frame_t *frame,
                             parse_tree_t *source)
{
    if (!frame || !frame->iteration_plan || !frame->iteration_cursor)
        return true;
    ir_span_t span = lower_span_for_tree(context, source);
    th_type *nil_type = th_name(ir_module_types(context->module), CORE_STRING_STATIC("nil"));
    ir_value_t *cursor = n00bb_emit_local_read(context,
                                               frame->iteration_cursor, span);
    return nil_type && cursor
        && n00bb_emit_iteration_call(context, CORE_STRING_STATIC("__cleanup"),
            cursor, false, nil_type, source) != nullptr;
}

ir_value_t *
n00bb_emit_consume_value(ir_lower_context_t *context, ir_value_t *value,
                         ir_value_t *binding, ir_span_t span)
{
    if (!context || !value) return nullptr;
    ir_instr_t *consume = ir_lower_emit_instruction(context, IR_OP_CONSUME,
                                                    span);
    if (!consume || !ir_lower_set_temp_dest(context, consume,
        CORE_STRING_STATIC("__n00bb_consumed_"), value->type)
        || !ir_instr_operand_value(consume, value)
        || (binding && binding != value
            && !ir_instr_operand_value(consume, binding))) {
        lower_internal(context, span,
            "could not emit the semantic ownership transfer");
        return nullptr;
    }
    return consume->dest;
}

static ir_value_t *
wrapper_carrier_address_root(ir_value_t *address)
{
    core_dict_t seen;
    core_dict_init(&seen, nullptr, nullptr);
    while (address && address->def && core_dict_add(&seen, address, address)) {
        ir_instr_t *in = address->def;
        if ((in->op != IR_OP_COPY && in->op != IR_OP_CAST && in->op != IR_OP_NOMINAL_CAST)
            || in->n_operands != 1) break;
        ir_value_t *source = ir_operand_value(&in->operands[0]);
        if (!source || !th_same_type(source->type, address->type)) break;
        address = source;
    }
    core_dict_free(&seen);
    return address;
}

static bool
wrapper_carrier_address_safe(ir_func_t *function, ir_value_t *address, bool stores)
{
    core_list_t(n00bb_ir_value_ptr_t) pending = core_list_new(n00bb_ir_value_ptr_t);
    core_dict_t seen;
    core_dict_init(&seen, nullptr, nullptr);
    core_list_push(pending, address);
    bool ok = true;
    while (ok && pending.len) {
        ir_value_t *at = pending.data[--pending.len];
        if (!core_dict_add(&seen, at, at)) continue;
        for (uint32_t b = 0; ok && b < function->n_blocks; b++)
            for (uint32_t i = 0; ok && i < function->blocks[b]->n_instrs; i++) {
                ir_instr_t *use = function->blocks[b]->instrs[i];
                for (uint32_t o = 0; ok && o < use->n_operands; o++) {
                    if (ir_operand_value(&use->operands[o]) != at) continue;
                    if (o == 0 && use->dest && use->n_operands == 1
                        && (use->op == IR_OP_COPY || use->op == IR_OP_CAST || use->op == IR_OP_NOMINAL_CAST)
                        && th_same_type(use->dest->type, at->type)) {
                        core_list_push(pending, use->dest);
                        continue;
                    }
                    ok = (use->op == IR_OP_LOAD && o == 0) || (stores && use->op == IR_OP_STORE && o == 0)
                        || (use->op == IR_OP_CONSUME && o == 1);
                }
            }
    }
    core_dict_free(&seen);
    core_list_free(pending);
    return ok;
}

ir_value_t *
n00bb_wrapper_argument_owner(ir_lower_context_t *context, ir_value_t *container, size_t position)
{
    if (!container) return nullptr;
    core_list_t(n00bb_ir_value_ptr_t) pending = core_list_new(n00bb_ir_value_ptr_t);
    core_dict_t seen;
    core_dict_init(&seen, nullptr, nullptr);
    core_list_push(pending, container);
    ir_local_t *owner = nullptr;
    bool valid = true;
    while (valid && pending.len) {
        ir_value_t *value = pending.data[--pending.len];
        if (!value) { valid = false; break; }
        if (!core_dict_add(&seen, value, value)) continue;
        ir_local_t *local = value->kind == IR_VAL_LOCAL ? value->local : nullptr;
        if (local) {
            bool assigned = false;
            for (uint32_t b = 0; valid && b < context->function->n_blocks; b++)
                for (uint32_t i = 0; valid && i < context->function->blocks[b]->n_instrs; i++) {
                    ir_instr_t *write = context->function->blocks[b]->instrs[i];
                    if (local->mutability == IR_MUT_MUTABLE)
                        for (uint32_t o = 0; valid && o < write->n_operands; o++)
                            if (ir_operand_local(&write->operands[o]) == local
                                && write->op != IR_OP_COPY && write->op != IR_OP_CONSUME
                                && !(write->op == IR_OP_ADDRESS_OF && write->dest
                                    && wrapper_carrier_address_safe(context->function, write->dest, false)))
                                valid = false;
                    if (!valid || write->dest_kind != IR_DEST_LOCAL || write->dest_local != local) continue;
                    valid = write->op == IR_OP_COPY && write->n_operands == 1;
                    if (valid) core_list_push(pending, ir_operand_value(&write->operands[0]));
                    assigned = true;
                }
            valid = valid && assigned;
            continue;
        }
        ir_instr_t *in = value->kind == IR_VAL_INSTR ? value->def : nullptr;
        if (!in) { valid = false; break; }
        th_type *signature = n00bb_wrapper_arguments_signature(value->type);
        if (in->op == IR_OP_AGGREGATE && signature && position < in->n_operands) {
            if (position >= th_func_nparams(signature)
                || th_func_param(signature, position)->mode != TH_CONSUME) { valid = false; break; }
            ir_value_t *slot = ir_operand_value(&in->operands[position]);
            ir_instr_t *take = slot && slot->kind == IR_VAL_INSTR ? slot->def : nullptr;
            ir_local_t *binding = take && take->op == IR_OP_ADDRESS_OF && take->n_operands == 1
                ? ir_operand_local(&take->operands[0]) : nullptr;
            ir_annot_t *mode = binding ? ir_annot_get(&binding->annots, N00BB_BINDING_MODE_KEY) : nullptr;
            valid = mode && mode->kind == IR_ANNOT_INT && mode->i.mag == TH_CONSUME
                && (!owner || owner == binding);
            if (valid) owner = binding;
            continue;
        }
        if (in->op == IR_OP_LOAD && signature && in->n_operands == 1) {
            ir_value_t *address = wrapper_carrier_address_root(ir_operand_value(&in->operands[0]));
            ir_instr_t *storage = address && address->kind == IR_VAL_INSTR ? address->def : nullptr;
            if (!storage || !wrapper_carrier_address_safe(context->function, address, storage->op == IR_OP_ALLOC)) {
                valid = false;
                break;
            }
            if (storage->op == IR_OP_ADDRESS_OF && storage->n_operands == 1) {
                ir_local_t *binding = ir_operand_local(&storage->operands[0]);
                core_list_push(pending, binding ? ir_local_value(context->function, binding)
                    : ir_operand_value(&storage->operands[0]));
            } else if (storage->op == IR_OP_ALLOC) {
                bool assigned = false;
                for (uint32_t b = 0; b < context->function->n_blocks; b++)
                    for (uint32_t i = 0; i < context->function->blocks[b]->n_instrs; i++) {
                        ir_instr_t *write = context->function->blocks[b]->instrs[i];
                        if (write->op != IR_OP_STORE || write->n_operands != 2
                            || wrapper_carrier_address_root(ir_operand_value(&write->operands[0])) != address) continue;
                        core_list_push(pending, ir_operand_value(&write->operands[1]));
                        assigned = true;
                    }
                valid = assigned;
            } else valid = false;
            continue;
        }
        if ((in->op != IR_OP_COPY && in->op != IR_OP_NOMINAL_CAST && in->op != IR_OP_CAST
            && in->op != IR_OP_CONSUME && in->op != IR_OP_PHI) || !in->n_operands) { valid = false; break; }
        for (uint32_t o = 0; o < (in->op == IR_OP_CONSUME ? 1 : in->n_operands); o++) {
            ir_local_t *source = ir_operand_local(&in->operands[o]);
            core_list_push(pending, source ? ir_local_value(context->function, source)
                : ir_operand_value(&in->operands[o]));
        }
    }
    core_dict_free(&seen);
    core_list_free(pending);
    return valid && owner ? ir_local_value(context->function, owner) : nullptr;
}

bool
n00bb_transfer_owned_argument_views(ir_func_t *function, core_buffer_t *failure)
{
    th_ctx *types = ir_module_types(function->owner);
    if (!th_is_closed(types, function->type)) return true;
    for (uint32_t b = 0; b < function->n_blocks; b++) {
        ir_block_t *block = function->blocks[b];
        for (uint32_t i = 0; i < block->n_instrs; i++) {
            ir_instr_t *call = block->instrs[i];
            th_type *signature = call->op == IR_OP_CALL ? ir_instr_call_signature(call) : nullptr;
            if (!signature || ir_annot_bool(&call->annots, N00BB_WRAP_OWNED_TRANSFER_KEY)) continue;
            signature = th_resolve(signature);
            core_list_t(n00bb_ir_value_ptr_t) owners = core_list_new(n00bb_ir_value_ptr_t);
            ir_lower_context_t context = {.module = function->owner, .function = function, .block = block, .reachable = true};
            bool ok = true;
            bool view = false;
            for (size_t p = 0; ok && p < th_func_nparams(signature); p++) {
                const th_param *parameter = th_func_param(signature, p);
                const ir_value_t *actual = ir_call_argument(call, p).value;
                th_type *arguments = parameter->mode == TH_CONSUME && actual
                    ? n00bb_wrapper_arguments_signature(actual->type) : nullptr;
                if (!arguments) continue;
                view = true;
                for (size_t s = 0; ok && s < th_func_nparams(arguments); s++) {
                    if (th_func_param(arguments, s)->mode != TH_CONSUME) continue;
                    ir_value_t *owner = n00bb_wrapper_argument_owner(&context, (ir_value_t *)actual, s);
                    if (!owner) {
                        if (failure) core_buffer_printf(failure,
                            "consuming argument view parameter %zu requires ownership of argument slot %zu", p + 1, s);
                        ok = false;
                        break;
                    }
                    for (size_t o = 0; ok && o < owners.len; o++) {
                        if (owners.data[o] != owner) continue;
                        if (failure) core_buffer_puts(failure, "an owning argument-view slot cannot be transferred more than once in one call");
                        ok = false;
                    }
                    if (ok) core_list_push(owners, owner);
                }
            }
            ir_block_t *scratch = ok && owners.len
                ? ir_block_add(function, CORE_STRING_STATIC("__wrap_owned_transfer")) : nullptr;
            if (ok && owners.len && !scratch) ok = false;
            context.block = scratch;
            for (size_t o = 0; ok && o < owners.len; o++) {
                ir_value_t *value = n00bb_emit_consume_value(&context, owners.data[o], owners.data[o], call->span);
                core_string_t name = owners.data[o]->local ? owners.data[o]->local->source_name : owners.data[o]->name;
                ok = value && ir_annot_set(ir_module_ctx(function->owner), &value->def->annots,
                    (ir_annot_t){.key = N00BB_CONSUME_NAME_KEY, .kind = IR_ANNOT_STR, .s = ir_strdup(ir_module_ctx(function->owner), name)});
            }
            uint32_t at = call->index + 1;
            while (ok && scratch && scratch->n_instrs) ok = ir_instr_move(scratch->instrs[0], block, at++);
            if (scratch && ok) ok = ir_block_erase(scratch);
            if (ok && view) ok = ir_annot_set_bool(ir_module_ctx(function->owner), &call->annots, N00BB_WRAP_OWNED_TRANSFER_KEY, true);
            core_list_free(owners);
            if (!ok) return false;
        }
    }
    return true;
}

static ir_value_t *
consumed_n00bb_wrapper_argument_owner(ir_lower_context_t *context, ir_value_t *value)
{
    ir_value_t *container = nullptr, *index = nullptr;
    if (n00bb_accessed_element(value, &container, &index)) {
        ir_instr_t *literal = index && index->kind == IR_VAL_INSTR ? index->def : nullptr;
        if (!literal || literal->op != IR_OP_CONST || literal->n_operands != 1
            || literal->operands[0].kind != IR_OPD_CONST || literal->operands[0].lit.is_float
            || literal->operands[0].lit.text.data || literal->operands[0].lit.i.neg
            || literal->operands[0].lit.i.mag > SIZE_MAX) return nullptr;
        return n00bb_wrapper_argument_owner(context, container, literal->operands[0].lit.i.mag);
    }
    ir_instr_t *read = value && value->kind == IR_VAL_INSTR ? value->def : nullptr;
    ir_value_t *address = read && read->op == IR_OP_LOAD && read->n_operands == 1
        ? ir_operand_value(&read->operands[0]) : nullptr;
    ir_instr_t *extract = address && address->kind == IR_VAL_INSTR ? address->def : nullptr;
    if (!extract || extract->op != IR_OP_EXTRACT || extract->n_operands != 2
        || !ir_annot_bool(&extract->annots, N00BB_WRAP_SLOT_ACCESS_KEY)
        || extract->operands[1].kind != IR_OPD_NAME) return nullptr;
    ir_annot_t *source = ir_annot_get(&address->annots, N00BB_SOURCE_LOCAL_KEY);
    ir_local_t *binding = source && source->kind == IR_ANNOT_VALUE && source->v
        && source->v->kind == IR_VAL_LOCAL ? source->v->local : nullptr;
    ir_annot_t *mode = binding ? ir_annot_get(&binding->annots, N00BB_BINDING_MODE_KEY) : nullptr;
    if (mode && mode->kind == IR_ANNOT_INT && mode->i.mag == TH_CONSUME
        && source->v->owner == context->function && th_same_type(source->v->type, value->type)) return source->v;
    ir_value_t *record = ir_operand_value(&extract->operands[0]);
    ir_instr_t *cast = record && record->kind == IR_VAL_INSTR ? record->def : nullptr;
    container = cast && cast->op == IR_OP_NOMINAL_CAST && cast->n_operands == 1
        ? ir_operand_value(&cast->operands[0]) : nullptr;
    th_type *signature = container ? n00bb_wrapper_arguments_signature(container->type) : nullptr;
    th_type *fields = record ? th_resolve(record->type) : nullptr;
    if (!signature || !fields || th_kind_of(fields) != TH_RECORD) return nullptr;
    for (size_t p = 0; p < th_record_len(fields); p++)
        if (core_string_eq(th_record_member(fields, p)->name, extract->operands[1].name))
            return n00bb_wrapper_argument_owner(context, container, p);
    return nullptr;
}

static ir_value_t *
prepare_consume(ir_lower_context_t *context, parse_grammar_t *grammar,
                core_translation_unit_t *unit, parse_tree_t *argument,
                ir_value_t *value, bool deferred)
{
    if (!context || (!argument && !deferred) || !value) return nullptr;
    (void)grammar;
    ir_instr_t *read = value->kind == IR_VAL_INSTR ? value->def : nullptr;
    ir_value_t *address = read && read->op == IR_OP_LOAD
            && read->n_operands == 1
        ? ir_operand_value(&read->operands[0]) : nullptr;
    ir_instr_t *step = address && address->kind == IR_VAL_INSTR
        ? address->def : nullptr;
    ir_value_t *container = nullptr, *at = nullptr;
    bool element = (read && read->op == IR_OP_SEQUENCE_GET)
        || n00bb_accessed_element(value, &container, &at)
        || (step && step->op == IR_OP_INDEX);
    bool field = (read && read->op == IR_OP_EXTRACT)
        || (step && step->op == IR_OP_FIELD);
    ir_value_t *slot_owner = (element || field) ? consumed_n00bb_wrapper_argument_owner(context, value) : nullptr;
    if (slot_owner) element = field = false;
    if (!container && read && read->op == IR_OP_SEQUENCE_GET && read->n_operands)
        container = ir_operand_value(&read->operands[0]);
    bool generic_partial = !deferred && element
        && !th_is_closed(ir_module_types(context->module), context->function->type)
        && (!container || th_kind_of(th_resolve(container->type)) == TH_VAR
            || n00bb_wrapper_arguments_signature(container->type));
    if (generic_partial) {
        deferred = true;
        if (!ir_annot_set_bool(ir_module_ctx(context->module), &context->function->annots, N00BB_WRAP_SPECIALIZE_KEY, true)
            || !ir_annot_set_bool(ir_module_ctx(context->module), &context->function->annots, N00BB_WRAP_PARTIAL_TRANSFER_KEY, true)) return nullptr;
    }
    if (!deferred && (element || field)) {
        core_string_t text = source_text_of(unit, argument);
        lower_report(context, N00B_DIAG_CONSUME_PART,
            lower_span_for_tree(context, argument),
            element ? N00B_TEXT_CONSUME_ELEMENT : N00B_TEXT_CONSUME_FIELD,
            N00BB_ARGS(ARG_TEXT(text)));
        lower_help(context, N00B_TEXT_CONSUME_THE_WHOLE_VALUE_OR,
            N00BB_NO_ARGS);
        return nullptr;
    }
    ir_local_t *local = slot_owner ? slot_owner->local
        : read && read->op == IR_OP_COPY && read->n_operands == 1
        ? ir_operand_local(&read->operands[0]) : nullptr;
    ir_value_t *copied = read && read->op == IR_OP_COPY && !local
            && read->n_operands == 1
        ? ir_operand_value(&read->operands[0]) : value;
    ir_value_t *binding = local ? ir_local_value(context->function, local)
        : step && step->op == IR_OP_ALLOC ? address
        : copied && (copied->kind == IR_VAL_PARAM
                     || copied->kind == IR_VAL_GLOBAL) ? copied
        : nullptr;
    parse_sym_entry_t *symbol = binding
        ? ir_lower_binding_symbol(context, local, local ? nullptr : binding)
        : nullptr;
    if (symbol && symbol->kind != PARSE_SYM_VARIABLE
        && symbol->kind != PARSE_SYM_PARAM) {
        symbol = nullptr;
        binding = nullptr;
    }

    ir_span_t span = argument ? lower_span_for_tree(context, argument)
        : value->def ? value->def->span : IR_SPAN_UNKNOWN;
    th_mode mode = symbol && symbol->kind == PARSE_SYM_PARAM
        && symbol->has_mode ? symbol->mode : TH_IN;
    if (!deferred && symbol && symbol->kind == PARSE_SYM_PARAM && mode != TH_CONSUME
        && mode != TH_OUT) {
        lower_report(context, N00B_DIAG_CONSUME_UNOWNED_PARAMETER, span,
            N00B_TEXT_CONSUME_NOT_OWNED,
            N00BB_ARGS(ARG_TEXT(symbol->name),
                       ARG_TEXT(n00bb_text_form(mode == TH_VIEW
                           ? N00B_TEXT_VIEW_PARAMETER
                           : mode == TH_INOUT ? N00B_TEXT_MODIFY_PARAMETER
                                              : N00B_TEXT_IN_PARAMETER))));
        n00bb_report_label(lower_diagnostics(context),
                           N00B_TEXT_THE_CALLER_STILL_OWNS_IT, N00BB_NO_ARGS);
        lower_declared_secondary(context, symbol, N00B_TEXT_IS_DECLARED_HERE,
            N00BB_ARGS(ARG_TEXT(symbol->name)));
        lower_help(context, N00B_TEXT_PASS_A_COPY_OR_DECLARE,
            N00BB_ARGS(ARG_TEXT(symbol->name)));
        return nullptr;
    }
    ir_value_t *consumed = n00bb_emit_consume_value(context, value, binding, span);
    if (!consumed || !deferred) return consumed;
    n00bb_lower_context_t *lower = context->user;
    bool ok = ir_annot_set(lower->ir_context, &consumed->def->annots,
        (ir_annot_t){.key = N00BB_DEFERRED_CONSUME_KEY, .kind = IR_ANNOT_BOOL, .b = true});
    core_string_t name = symbol ? symbol->name : argument ? source_text_of(unit, argument) : (core_string_t){0};
    ir_annot_t *source_local = binding ? ir_annot_get(&binding->annots, N00BB_SOURCE_LOCAL_KEY) : nullptr;
    ir_value_t *origin_value = source_local && source_local->kind == IR_ANNOT_VALUE ? source_local->v : binding;
    if (!name.u8_bytes && origin_value) name = origin_value->kind == IR_VAL_LOCAL && origin_value->local
        && origin_value->local->source_name.data ? origin_value->local->source_name : origin_value->name;
    if (!name.u8_bytes) name = CORE_STRING_STATIC("argument");
    if (ok) ok = ir_annot_set(lower->ir_context, &consumed->def->annots,
        (ir_annot_t){.key = N00BB_CONSUME_NAME_KEY, .kind = IR_ANNOT_STR,
                     .s = ir_strdup(lower->ir_context, name)});
    if (ok && binding && binding->kind == IR_VAL_GLOBAL) ok = ir_annot_set(lower->ir_context,
        &consumed->def->annots, (ir_annot_t){.key = N00BB_CONSUME_GLOBAL_KEY, .kind = IR_ANNOT_BOOL, .b = true});
    if (ok && generic_partial) ok = ir_annot_set_bool(lower->ir_context, &consumed->def->annots, N00BB_WRAP_PARTIAL_TRANSFER_KEY, true);
    if (ok && (element || field)) ok = ir_annot_set(lower->ir_context, &consumed->def->annots,
        (ir_annot_t){.key = N00BB_CONSUME_PART_KEY, .kind = IR_ANNOT_BOOL, .b = element});
    ir_annot_t *binding_mode = origin_value && origin_value->kind == IR_VAL_LOCAL && origin_value->local
        ? ir_annot_get(&origin_value->local->annots, N00BB_BINDING_MODE_KEY)
        : origin_value ? ir_annot_get(&origin_value->annots, N00BB_BINDING_MODE_KEY) : nullptr;
    if (!symbol && binding_mode && binding_mode->kind == IR_ANNOT_INT) mode = (th_mode)binding_mode->i.mag;
    if (ok && ((symbol && symbol->kind == PARSE_SYM_PARAM) || binding_mode)) ok = ir_annot_set(lower->ir_context,
        &consumed->def->annots, (ir_annot_t){.key = N00BB_CONSUME_MODE_KEY,
            .kind = IR_ANNOT_INT, .i = {.mag = mode}});
    return ok ? consumed : nullptr;
}

ir_value_t *
n00bb_emit_consume(ir_lower_context_t *context, parse_grammar_t *grammar,
                    core_translation_unit_t *unit, parse_tree_t *argument, ir_value_t *value)
{
    return prepare_consume(context, grammar, unit, argument, value, false);
}

ir_value_t *
n00bb_emit_deferred_consume(ir_lower_context_t *context, parse_grammar_t *grammar,
                             core_translation_unit_t *unit, parse_tree_t *argument, ir_value_t *value)
{
    return prepare_consume(context, grammar, unit, argument, value, true);
}

ir_value_t *
n00bb_resolve_deferred_consume(ir_lower_context_t *context, ir_value_t *value, th_mode mode)
{
    ir_instr_t *consume = value ? value->def : nullptr;
    ir_annot_t *deferred = consume && consume->op == IR_OP_CONSUME
        ? ir_annot_get(&consume->annots, N00BB_DEFERRED_CONSUME_KEY) : nullptr;
    if (!deferred || !deferred->b) return value;
    if (mode != TH_CONSUME) return ir_operand_value(&consume->operands[0]);
    ir_annot_t *name = ir_annot_get(&consume->annots, N00BB_CONSUME_NAME_KEY);
    if (ir_annot_get(&consume->annots, N00BB_CONSUME_GLOBAL_KEY)) {
        lower_report(context, N00B_DIAG_CONSUME_ESCAPED, consume->span,
            N00B_TEXT_CANNOT_BE_CONSUMED_HERE_A,
            N00BB_ARGS(ARG_TEXT(name ? name->s : CORE_STRING_STATIC("argument"))));
        lower_help(context, N00B_TEXT_PASS_A_COPY_INSTEAD_OR, N00BB_NO_ARGS);
        return nullptr;
    }
    ir_annot_t *part = ir_annot_get(&consume->annots, N00BB_CONSUME_PART_KEY);
    ir_value_t *slot_owner = part
        ? consumed_n00bb_wrapper_argument_owner(context, ir_operand_value(&consume->operands[0])) : nullptr;
    if (part && part->b && !slot_owner && !th_is_closed(ir_module_types(context->module), context->function->type)) {
        ir_value_t *container = nullptr, *index = nullptr;
        ir_value_t *source = ir_operand_value(&consume->operands[0]);
        (void)n00bb_accessed_element(source, &container, &index);
        if (!container && source && source->def && source->def->op == IR_OP_SEQUENCE_GET && source->def->n_operands)
            container = ir_operand_value(&source->def->operands[0]);
        if (!container || th_kind_of(th_resolve(container->type)) == TH_VAR
            || n00bb_wrapper_arguments_signature(container->type)) {
            ir_ctx_t *ir = ir_module_ctx(context->module);
            if (!ir_annot_set_bool(ir, &context->function->annots, N00BB_WRAP_SPECIALIZE_KEY, true)
                || !ir_annot_set_bool(ir, &context->function->annots, N00BB_WRAP_PARTIAL_TRANSFER_KEY, true)
                || !ir_annot_set_bool(ir, &consume->annots, N00BB_WRAP_PARTIAL_TRANSFER_KEY, true)) return nullptr;
            return value;
        }
    }
    if (part && !slot_owner) {
        lower_report(context, N00B_DIAG_CONSUME_PART, consume->span,
            part->b ? N00B_TEXT_CONSUME_ELEMENT : N00B_TEXT_CONSUME_FIELD,
            N00BB_ARGS(ARG_TEXT(name ? name->s : CORE_STRING_STATIC("argument"))));
        lower_help(context, N00B_TEXT_CONSUME_THE_WHOLE_VALUE_OR, N00BB_NO_ARGS);
        return nullptr;
    }
    ir_annot_t *origin = ir_annot_get(&consume->annots, N00BB_CONSUME_MODE_KEY);
    th_mode from = origin ? (th_mode)origin->i.mag : TH_CONSUME;
    if (from != TH_CONSUME && from != TH_OUT) {
        lower_report(context, N00B_DIAG_CONSUME_UNOWNED_PARAMETER, consume->span,
            N00B_TEXT_CONSUME_NOT_OWNED, N00BB_ARGS(
                ARG_TEXT(name ? name->s : CORE_STRING_STATIC("argument")),
                ARG_TEXT(n00bb_text_form(from == TH_VIEW ? N00B_TEXT_VIEW_PARAMETER
                    : from == TH_INOUT ? N00B_TEXT_MODIFY_PARAMETER : N00B_TEXT_IN_PARAMETER))));
        lower_help(context, N00B_TEXT_PASS_A_COPY_OR_DECLARE,
            N00BB_ARGS(ARG_TEXT(name ? name->s : CORE_STRING_STATIC("argument"))));
        return nullptr;
    }
    if (slot_owner) {
        if (consume->n_operands < 2) {
            if (!ir_instr_operand_value(consume, slot_owner)) return nullptr;
        } else {
            consume->operands[1] = (ir_operand_t){.kind = IR_OPD_VALUE, .value = slot_owner};
            ir_instr_uses_changed(consume);
        }
    }
    deferred->b = false;
    return value;
}
