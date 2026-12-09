#include "lower_internal.h"
#include "compiler_wrap.h"
#include "ir/pass.h"

bool
n00bb_prepare_wrapper_defaults(ir_lower_context_t *context, parse_sym_entry_t *symbol,
                               const core_list_t(parse_sym_entry_ptr_t) *parameters)
{
    n00bb_lower_context_t *lower = context->user;
    if (!symbol || !lower->default_params.len) return true;
    bool constructor = core_string_eq(symbol->name, CORE_STRING_STATIC("__init"));
    ir_func_t *function = context->function;
    th_ctx *types = ir_module_types(context->module);
    th_type *signature = th_resolve(function->type);
    core_list_t(th_member) fields = core_list_new(th_member);
    core_list_t(th_param) params = core_list_new(th_param);
    core_list_t(n00bb_ir_value_ptr_t) values = core_list_new(n00bb_ir_value_ptr_t);
    ir_block_t *block = context->block;
    uint32_t first = block->n_instrs;
    bool ok = th_kind_of(signature) == TH_FUNCTION && function->n_params == th_func_nparams(signature);
    for (size_t p = 0; ok && p < function->n_params; p++) {
        th_param formal = *th_func_param(signature, p);
        if (th_mode_by_reference(formal.mode)) {
            formal.type = function->params[p]->type;
            formal.mode = TH_IN;
        }
        core_list_push(params, formal);
        if (constructor && !p) continue;
        parse_sym_entry_t *source = p < parameters->len ? parameters->data[p] : nullptr;
        ir_value_t *address = source ? ir_lower_bound_address(context, source) : nullptr;
        ir_value_t *value = address && !th_mode_by_reference(th_func_param(signature, p)->mode)
            ? n00bb_emit_indirect_read(context, address, th_func_param(signature, p)->type, function->span) : address;
        if (!value && source) {
            ir_local_t *local = ir_lower_bound_local(context, source);
            value = local ? n00bb_emit_local_read(context, local, function->span)
                          : ir_lower_bound_value(context, source);
        }
        if (!value) value = function->params[p];
        ok = value != nullptr;
        core_list_push(values, value);
        core_buffer_t field = {0};
        core_buffer_printf(&field, "__wrap_default_%zu", p);
        core_list_push(fields, ((th_member){.name = ir_strdup(lower->ir_context, core_buffer_string(&field)), .type = value->type}));
        core_buffer_release(&field);
    }
    th_type *result = ok ? th_record(types, fields.data, fields.len) : nullptr;
    ir_instr_t *pack = result ? ir_lower_emit_instruction(context, IR_OP_AGGREGATE, function->span) : nullptr;
    ok = pack && ir_lower_set_temp_dest(context, pack, CORE_STRING_STATIC("__wrap_defaults_"), result);
    for (size_t f = 0; ok && f < th_record_len(result); f++) {
        const th_member *field = th_record_member(result, f);
        ir_value_t *value = nullptr;
        for (size_t p = 0; p < fields.len; p++)
            if (core_string_eq(fields.data[p].name, field->name)) { value = values.data[p]; break; }
        ok = value && ir_instr_operand_value(pack, value);
    }
    ir_instr_t *ret = ok ? ir_instr_add(context->block, IR_OP_RETURN) : nullptr;
    ok = ret && ir_instr_operand_value(ret, pack->dest);
    core_buffer_t name = {0};
    core_buffer_printf(&name, "$wrap_defaults_%zu", ir_func_count(context->module));
    ir_func_t *factory = ok ? n00bb_wrapper_clone(function, context->module, core_buffer_string(&name), nullptr) : nullptr;
    core_buffer_release(&name);
    th_type *factory_type = factory ? th_func_with_error(types, result, th_func_error(signature),
        params.data, params.len, nullptr, nullptr, 0) : nullptr;
    ok = factory && factory_type;
    if (ok) {
        n00bb_tu_state_t *state = tu_state(lower->unit);
        size_t sites = state->rewrite_sites.len;
        for (size_t i = 0; i < sites; i++) {
            ir_instr_t *instruction = state->rewrite_sites.data[i];
            if (!instruction->block || instruction->block->owner != function) continue;
            ir_block_t *copy = factory->blocks[instruction->block->index];
            ir_instr_t *cloned = copy->instrs[instruction->index];
            core_list_push(state->rewrite_sites, cloned);
            n00bb_overload_site_t *overload = core_dict_get(&state->overload_sites, instruction, nullptr);
            if (overload) {
                n00bb_overload_site_t *site = core_alloc(n00bb_overload_site_t);
                *site = (n00bb_overload_site_t){.candidates = core_list_new(parse_sym_entry_ptr_t)};
                for (size_t c = 0; c < overload->candidates.len; c++) core_list_push(site->candidates, overload->candidates.data[c]);
                core_dict_put(&state->overload_sites, cloned, site);
            }
        }
        factory->type = factory_type;
        factory->linkage = IR_LINK_INTERNAL;
        ok = ir_func_set_callable_contract(factory, factory_type)
            && ir_annot_set_bool(lower->ir_context, &factory->annots, N00BB_WRAP_DEFAULT_FACTORY_KEY, true);
        for (size_t p = 0; constructor && ok && p < lower->default_params.len; p++) {
            n00bb_default_param_t *parameter = &lower->default_params.data[p];
            if (!parameters->len || !n00bb_default_references(parameter->expression, parameters->data[0])) continue;
            for (size_t i = 1; ok && i < parameters->len; i++)
                if (parameters->data[i] == parameter->symbol)
                    ok = ir_annot_set(lower->ir_context, &factory->params[i]->annots,
                        (ir_annot_t){.key = N00BB_WRAP_DEFAULT_SELF_KEY, .kind = IR_ANNOT_BOOL, .b = true});
        }
        if (ok) ok = ir_annot_set(lower->ir_context, &function->annots,
            (ir_annot_t){.key = N00BB_WRAP_DEFAULTS_KEY, .kind = IR_ANNOT_STR,
                         .s = factory->name});
    }
    while (block->n_instrs > first)
        if (!ir_instr_erase(block->instrs[block->n_instrs - 1])) { ok = false; break; }
    core_list_free(fields);
    core_list_free(params);
    core_list_free(values);
    if (!ok) lower_internal(context, function->span, "could not prepare normalized default context");
    return ok;
}

static bool
hoist_constructor_argument(ir_value_t *value, ir_instr_t *boundary)
{
    ir_instr_t *definition = value ? value->def : nullptr;
    if (!definition || definition->block != boundary->block || definition->index < boundary->index) return true;
    if (definition == boundary) return false;
    for (uint32_t o = 0; o < definition->n_operands; o++)
        if (!hoist_constructor_argument(ir_operand_value(&definition->operands[o]), boundary)) return false;
    return ir_instr_move(definition, boundary->block, boundary->index);
}

static bool
wrapper_default_dest(ir_instr_t *instruction, core_string_t prefix, th_type *type, size_t call, size_t argument)
{
    core_buffer_t name = {0};
    core_buffer_printf(&name, "%.*s_%zu_%zu", (int)prefix.u8_bytes, prefix.data, call, argument);
    bool ok = ir_instr_set_dest(instruction, core_buffer_string(&name), type);
    core_buffer_release(&name);
    return ok;
}

static bool
stage_wrapper_defaults(n00bb_link_analysis_t *analysis, ir_func_t *only)
{
    if (!analysis->has_wrappers) return true;
    core_list_t(n00bb_ir_func_ptr_t) functions = core_list_new(n00bb_ir_func_ptr_t);
    core_list_t(n00bb_ir_instr_ptr_t) calls = core_list_new(n00bb_ir_instr_ptr_t);
    if (only) core_list_push(functions, only);
    else n00bb_unit_bodies(analysis, &functions);
    for (size_t f = 0; f < functions.len; f++)
        for (uint32_t b = 0; b < functions.data[f]->n_blocks; b++)
            for (uint32_t i = 0; i < functions.data[f]->blocks[b]->n_instrs; i++) {
                ir_instr_t *call = functions.data[f]->blocks[b]->instrs[i];
                if (call->op != IR_OP_CALL) continue;
                ir_annot_t *context = ir_annot_get(&call->annots, N00BB_WRAP_CONTEXT_KEY);
                if (context && context->kind == IR_ANNOT_VALUE) core_list_push(calls, call);
            }
    bool ok = true;
    for (size_t c = 0; ok && c < calls.len; c++) {
        ir_instr_t *call = calls.data[c];
        ir_func_t *target = n00bb_direct_call_target(call);
        ir_annot_t *defaults = target ? ir_annot_get(&target->annots, N00BB_WRAP_DEFAULTS_KEY) : nullptr;
        if (!defaults || defaults->kind != IR_ANNOT_STR) {
            bool omitted = false;
            for (uint32_t p = 2; p < call->n_operands; p++) omitted |= call->operands[p].kind == IR_OPD_MISSING;
            if (omitted) {
                core_translation_unit_t *unit = unit_for_ir_module(analysis, call->block->owner->owner);
                n00bb_report(core_translation_unit_diagnostics(unit), unit, N00B_DIAG_WRAPPER_UNSUPPORTED,
                    n00bb_span_location(call->span), N00B_TEXT_WRAPPER_DETAIL,
                    N00BB_ARGS(ARG_TEXT(CORE_STRING_STATIC("wrapped constructor default metadata is unavailable; rebuild the defining module"))));
                ok = false;
            }
            continue;
        }
        ir_func_t *factory = ir_func_find(target->owner, defaults->s);
        factory = factory ? n00bb_cached_body(factory) : nullptr;
        ir_annot_t *context = ir_annot_get(&call->annots, N00BB_WRAP_CONTEXT_KEY);
        ir_instr_t *boundary = context && context->kind == IR_ANNOT_VALUE && context->v ? context->v->def : nullptr;
        core_translation_unit_t *unit = unit_for_ir_module(analysis, call->block->owner->owner);
        if (!factory || !boundary || factory->n_params + 1 != call->n_operands) { ok = false; break; }
        for (uint32_t p = 1; p < factory->n_params; p++) {
            if (call->operands[p + 1].kind != IR_OPD_MISSING
                || !ir_annot_get(&factory->params[p]->annots, N00BB_WRAP_DEFAULT_SELF_KEY)) continue;
            n00bb_report(core_translation_unit_diagnostics(unit), unit, N00B_DIAG_WRAPPER_UNSUPPORTED,
                n00bb_span_location(call->span), N00B_TEXT_WRAPPER_DETAIL,
                N00BB_ARGS(ARG_TEXT(CORE_STRING_STATIC("a wrapped constructor default cannot depend on the unallocated self"))));
            ok = false;
        }
        if (!ok) break;
        bool omitted = false;
        for (uint32_t p = 1; p < factory->n_params; p++)
            omitted |= call->operands[p + 1].kind == IR_OPD_MISSING;
        if (!omitted) continue;
        th_type *signature = th_type_clone_fresh(ir_ctx_types(analysis->ir_context), factory->type);
        th_type *original = th_resolve(ir_instr_call_signature(call));
        for (uint32_t p = 0; ok && p < factory->n_params; p++) {
            const th_param *formal = th_func_param(original, p);
            th_type *given = formal && th_mode_by_reference(formal->mode)
                ? th_ind(ir_ctx_types(analysis->ir_context), 0, formal->type) : formal ? formal->type : nullptr;
            ok = given && th_match(th_func_param(signature, p)->type, given);
        }
        if (!ok) break;
        th_type *result = th_resolve(th_func_ret(signature));
        ir_instr_t *self = ir_instr_insert(boundary->block, IR_OP_UNDEF, boundary->index);
        ok = self && wrapper_default_dest(self, CORE_STRING_STATIC("__wrap_default_self"), th_func_param(signature, 0)->type, c, 0);
        for (uint32_t p = 2; ok && p < call->n_operands; p++)
            ok = hoist_constructor_argument(ir_operand_value(&call->operands[p]), boundary);
        ir_instr_t *prepare = ok ? ir_instr_insert(boundary->block, IR_OP_CALL, boundary->index) : nullptr;
        ok = prepare && wrapper_default_dest(prepare, CORE_STRING_STATIC("__wrap_default_context"), result, c, 0)
            && ir_instr_operand_value(prepare, ir_func_address(factory->owner, factory))
            && ir_instr_operand_value(prepare, self->dest) && ir_instr_set_call_signature(prepare, signature);
        for (uint32_t p = 2; ok && p < call->n_operands; p++) {
            ir_value_t *value = ir_operand_value(&call->operands[p]);
            ok = value ? ir_instr_operand_value(prepare, value) : ir_instr_operand_missing(prepare);
        }
        if (prepare) prepare->span = call->span;
        for (uint32_t p = 1; ok && p < factory->n_params; p++) {
            if (th_mode_by_reference(th_func_param(original, p)->mode)) continue;
            core_buffer_t field_name = {0};
            core_buffer_printf(&field_name, "__wrap_default_%u", p);
            core_string_t name = core_buffer_string(&field_name);
            th_type *field_type = th_record_lookup(result, name);
            ir_instr_t *extract = field_type ? ir_instr_insert(call->block, IR_OP_EXTRACT, call->index) : nullptr;
            ok = extract && wrapper_default_dest(extract, CORE_STRING_STATIC("__wrap_default_argument"), field_type, c, p)
                && ir_instr_operand_value(extract, prepare->dest) && ir_instr_operand_name(extract, name);
            if (ok) { call->operands[p + 1] = (ir_operand_t){.kind = IR_OPD_VALUE, .value = extract->dest}; ir_instr_use_added(call, p + 1); }
            core_buffer_release(&field_name);
        }
        if (ok) ok = ir_annot_set(analysis->ir_context, &call->annots,
            (ir_annot_t){.key = N00BB_WRAP_CONTEXT_KEY, .kind = IR_ANNOT_BOOL, .b = false});
    }
    for (size_t f = 0; f < functions.len; f++)
        for (uint32_t b = 0; b < functions.data[f]->n_blocks; b++)
            for (uint32_t i = 0; i < functions.data[f]->blocks[b]->n_instrs; i++) {
                ir_instr_t *instruction = functions.data[f]->blocks[b]->instrs[i];
                if (ir_annot_get(&instruction->annots, N00BB_WRAP_CONTEXT_KEY))
                    ir_annot_set_bool(analysis->ir_context, &instruction->annots, N00BB_WRAP_CONTEXT_KEY, false);
            }
    core_list_free(functions);
    core_list_free(calls);
    return ok;
}

bool
n00bb_stage_wrapper_defaults(n00bb_link_analysis_t *analysis)
{
    return stage_wrapper_defaults(analysis, nullptr);
}

bool
n00bb_stage_wrapper_function_defaults(n00bb_link_analysis_t *analysis, ir_func_t *function)
{
    return function && stage_wrapper_defaults(analysis, function);
}

static ir_func_t *
handler_default_factory(n00bb_link_analysis_t *analysis, ir_func_t *source, ir_func_t *operation)
{
    if (ir_annot_get(&operation->annots, N00BB_WRAP_CALL_TARGET_KEY)) return source;
    bool *omitted = core_alloc_array(bool, source->n_params);
    if (!omitted) return nullptr;
    for (uint32_t p = 0; p < source->n_params; p++) omitted[p] = false;
    size_t count = 0;
    for (ir_func_t *layer = operation; layer;) {
        ir_annot_t *target = ir_annot_get(&layer->annots, N00BB_WRAP_OPERATION_TARGET_KEY);
        if (!target || !target->v) break;
        uint32_t p = n00bb_wrapper_participant(layer);
        if (p >= source->n_params) { core_free(omitted); return nullptr; }
        if (!omitted[p]) { omitted[p] = true; count++; }
        layer = n00bb_cached_body(target->v->owner);
    }
    core_buffer_t name = {0};
    core_string_t module_name = ir_module_name(source->owner);
    core_buffer_printf(&name, "$wrap_defaults_%016llx_%.*s_without",
        (unsigned long long)core_xxh3_64bits_raw(module_name.data, module_name.u8_bytes),
        (int)source->name.u8_bytes, source->name.data);
    for (uint32_t p = 0; p < source->n_params; p++)
        if (omitted[p]) core_buffer_printf(&name, "_%u", p);
    ir_func_t *factory = ir_func_find(operation->owner, core_buffer_string(&name));
    if (factory) { core_buffer_release(&name); core_free(omitted); return factory; }
    factory = n00bb_wrapper_clone(source, operation->owner, core_buffer_string(&name), nullptr);
    core_buffer_release(&name);
    if (!factory) { core_free(omitted); return nullptr; }
    th_ctx *types = ir_ctx_types(analysis->ir_context);
    th_type *original = th_resolve(factory->type);
    th_type *pack = th_resolve(th_func_ret(original));
    core_list_t(th_member) fields = core_list_new(th_member);
    core_list_t(uint32_t) retained = core_list_new(uint32_t);
    size_t removed = 0;
    for (size_t f = 0; f < th_record_len(pack); f++) {
        const th_member *field = th_record_member(pack, f);
        bool keep = true;
        for (uint32_t p = 0; keep && p < source->n_params; p++) {
            if (!omitted[p]) continue;
            core_buffer_t field_name = {0};
            core_buffer_printf(&field_name, "__wrap_default_%u", p);
            if (core_string_eq(field->name, core_buffer_string(&field_name))) keep = false;
            core_buffer_release(&field_name);
        }
        if (keep) { core_list_push(fields, *field); core_list_push(retained, (uint32_t)f); }
        else removed++;
    }
    th_type *result = th_record(types, fields.data, fields.len);
    core_list_free(fields);
    bool ok = result && removed == count;
    bool found = false;
    for (uint32_t b = 0; ok && b < factory->n_blocks; b++)
        for (uint32_t i = 0; ok && i < factory->blocks[b]->n_instrs; i++) {
            ir_instr_t *ret = factory->blocks[b]->instrs[i];
            if (ret->op != IR_OP_RETURN) continue;
            ir_value_t *returned = ret->n_operands ? ir_operand_value(&ret->operands[0]) : nullptr;
            ir_instr_t *aggregate = returned ? returned->def : nullptr;
            ok = aggregate && aggregate->op == IR_OP_AGGREGATE && aggregate->n_operands == th_record_len(pack);
            if (!ok) break;
            for (size_t o = 0; o < retained.len; o++) aggregate->operands[o] = aggregate->operands[retained.data[o]];
            aggregate->n_operands = retained.len;
            aggregate->dest->type = result;
            ir_instr_uses_changed(aggregate);
            found = true;
        }
    core_list_free(retained);
    core_list_t(th_param) parameters = core_list_new(th_param);
    for (size_t p = 0; p < th_func_nparams(original); p++) {
        th_param parameter = *th_func_param(original, p);
        if (omitted[p] && parameter.mode == TH_CONSUME) parameter.mode = TH_IN;
        core_list_push(parameters, parameter);
    }
    th_type *signature = th_func_with_error(types, result, th_func_error(original),
        parameters.data, parameters.len, nullptr, nullptr, 0);
    core_list_free(parameters);
    core_free(omitted);
    if (ok && found && signature) {
        factory->type = signature;
        ok = ir_func_set_callable_contract(factory, signature);
    } else ok = false;
    return ok ? factory : nullptr;
}

bool
n00bb_normalize_wrapper_arguments(n00bb_link_analysis_t *analysis, ir_lower_context_t *context,
                              ir_func_t *operation, ir_value_t *inner,
                              core_list_t(n00bb_ir_value_ptr_t) *arguments)
{
    bool call_clause = ir_annot_get(&operation->annots, N00BB_WRAP_CALL_TARGET_KEY) != nullptr;
    ir_annot_t *public = ir_annot_get(&operation->annots, N00BB_WRAP_CALL_SIGNATURE_KEY);
    uint32_t count = call_clause && public ? th_func_nparams(th_resolve(public->t)) : operation->n_params;
    uint32_t participant = n00bb_wrapper_participant(operation);
    for (uint32_t p = 0; p < operation->n_params; p++)
        core_list_push(*arguments, p == participant ? inner : operation->params[p]);
    ir_func_t *origin = operation;
    for (ir_annot_t *target = ir_annot_get(&origin->annots, N00BB_WRAP_OPERATION_TARGET_KEY);
         target && target->v; target = ir_annot_get(&origin->annots, N00BB_WRAP_OPERATION_TARGET_KEY))
        origin = n00bb_cached_body(target->v->owner);
    ir_annot_t *defaults = origin ? ir_annot_get(&origin->annots, N00BB_WRAP_DEFAULTS_KEY) : nullptr;
    bool optional = false;
    for (uint32_t p = 0; p < operation->n_params; p++) optional |= ir_func_parameter_is_optional(operation, p);
    if (!optional) return true;
    ir_func_t *factory = defaults && defaults->kind == IR_ANNOT_STR ? ir_func_find(origin->owner, defaults->s) : nullptr;
    factory = factory ? handler_default_factory(analysis, n00bb_cached_body(factory), operation) : nullptr;
    if (!factory || factory->n_params != count) return false;
    core_list_t(n00bb_ir_value_ptr_t) receivers = core_list_new(n00bb_ir_value_ptr_t);
    for (uint32_t p = 0; p < count; p++) core_list_push(receivers, operation->params[p]);
    bool projected = true;
    for (ir_func_t *layer = call_clause ? nullptr : operation; projected && layer;) {
        ir_annot_t *target = ir_annot_get(&layer->annots, N00BB_WRAP_OPERATION_TARGET_KEY);
        if (!target || !target->v) break;
        uint32_t p = n00bb_wrapper_participant(layer);
        ir_value_t *receiver = p < receivers.len ? receivers.data[p] : nullptr;
        const th_arg *argument = receiver ? th_named_arg(th_resolve(receiver->type), 0) : nullptr;
        ir_value_t *storage = argument ? n00bb_field_storage(context, receiver,
            CORE_STRING_STATIC("__wrap_inner"), argument->type, operation->span) : nullptr;
        receiver = storage ? n00bb_emit_indirect_read(context, storage, argument->type, operation->span) : nullptr;
        projected = receiver != nullptr;
        if (projected) receivers.data[p] = receiver;
        layer = n00bb_cached_body(target->v->owner);
    }
    th_ctx *types = ir_ctx_types(analysis->ir_context);
    th_type *signature = projected ? th_type_clone_fresh(types, factory->type) : nullptr;
    for (uint32_t p = 0; signature && p < count; p++)
        if (!th_match(th_func_param(signature, p)->type, receivers.data[p]->type)) signature = nullptr;
    if (!signature || !th_is_closed(types, signature)) { core_list_free(receivers); return false; }
    ir_instr_t *call = ir_lower_emit_instruction(context, IR_OP_CALL, operation->span);
    bool ok = call && ir_lower_set_temp_dest(context, call, CORE_STRING_STATIC("__wrap_normalized_"),
            ir_call_outcome_type(context->module, signature))
        && ir_instr_operand_value(call, ir_func_address(factory->owner, factory))
        && ir_instr_set_call_signature(call, signature)
        && ir_annot_set_bool(analysis->ir_context, &call->annots, N00BB_WRAP_FORWARD_OPTIONALS_KEY, true);
    if (ok && !call_clause) ok = ir_annot_set_bool(analysis->ir_context, &call->annots, N00BB_WRAP_OPERATION_GUARD_KEY, true)
        && ir_annot_set(analysis->ir_context, &call->annots,
            (ir_annot_t){.key = N00BB_WRAPPED_CONSTRUCTOR_KEY, .kind = IR_ANNOT_INT, .i = {.mag = participant}});
    for (uint32_t p = 0; ok && p < count; p++)
        ok = ir_instr_operand_value(call, receivers.data[p]);
    core_list_free(receivers);
    ir_value_t *result = ok ? call->dest : nullptr;
    th_type *error = th_func_error(signature);
    if (ok && error && !th_is_nil(th_resolve(error))) {
        ir_block_t *success = ir_block_add(operation, CORE_STRING_STATIC("defaults_success"));
        ir_block_t *failure = ir_block_add(operation, CORE_STRING_STATIC("defaults_failure"));
        ok = success && failure && n00bb_branch_on_outcome(context, result, success, failure, operation->span);
        context->block = failure;
        ir_value_t *payload = ok ? n00bb_emit_outcome_payload(context, result,
            CORE_STRING_STATIC("error"), error, operation->span) : nullptr;
        ir_instr_t *fail = payload ? ir_instr_add(context->block, IR_OP_FAIL) : nullptr;
        ok = fail && ir_instr_operand_value(fail, payload);
        context->block = success;
        result = ok ? n00bb_emit_outcome_payload(context, result,
            CORE_STRING_STATIC("ok"), th_func_ret(signature), operation->span) : nullptr;
        ok = result != nullptr;
    }
    th_type *record = th_resolve(th_func_ret(signature));
    for (uint32_t p = 0; ok && p < count; p++) {
        if (p == participant || th_mode_by_reference(th_func_param(th_resolve(operation->type), p)->mode)) continue;
        core_buffer_t field_name = {0};
        core_buffer_printf(&field_name, "__wrap_default_%u", p);
        core_string_t name = core_buffer_string(&field_name);
        th_type *field_type = th_record_lookup(record, name);
        if (!field_type) { core_buffer_release(&field_name); continue; }
        ir_instr_t *extract = field_type ? ir_lower_emit_instruction(context, IR_OP_EXTRACT, operation->span) : nullptr;
        ok = extract && ir_lower_set_temp_dest(context, extract, CORE_STRING_STATIC("__wrap_argument_"), field_type)
            && ir_instr_operand_value(extract, result) && ir_instr_operand_name(extract, name);
        if (ok) arguments->data[p] = extract->dest;
        core_buffer_release(&field_name);
    }
    return ok;
}


bool
n00bb_localize_wrapper_defaults(n00bb_link_analysis_t *analysis, ir_module_t *only)
{
    if (!analysis->has_wrappers) return true;
    bool ok = true;
    size_t count = only ? 1 : analysis->units.len;
    for (size_t u = 0; ok && u < count; u++) {
        ir_module_t *owner = only ? only : unit_module(tu_state(analysis->units.data[u]));
        if (!owner) continue;
        for (size_t f = 0; ok && f < ir_func_count(owner); f++) {
            ir_func_t *function = ir_func_at(owner, f);
            for (uint32_t b = 0; ok && b < function->n_blocks; b++)
                for (uint32_t i = 0; ok && i < function->blocks[b]->n_instrs; i++) {
                    ir_instr_t *call = function->blocks[b]->instrs[i];
                    ir_func_t *factory = call->op == IR_OP_CALL ? n00bb_direct_call_target(call) : nullptr;
                    if (!factory || factory->owner == owner
                        || !ir_annot_bool(&factory->annots, N00BB_WRAP_DEFAULT_FACTORY_KEY)) continue;
                    core_buffer_t name = {0};
                    core_string_t module_name = ir_module_name(factory->owner);
                    core_buffer_printf(&name, "$wrap_imported_defaults_%016llx_%.*s",
                        (unsigned long long)core_xxh3_64bits_raw(module_name.data, module_name.u8_bytes),
                        (int)factory->name.u8_bytes, factory->name.data);
                    ir_func_t *local = ir_func_find(owner, core_buffer_string(&name));
                    local = local ? local : n00bb_wrapper_clone(factory, owner,
                        core_buffer_string(&name), nullptr);
                    core_buffer_release(&name);
                    ok = local != nullptr;
                    if (ok) {
                        call->operands[0] = (ir_operand_t){.kind = IR_OPD_VALUE,
                            .value = ir_func_address(owner, local)};
                        ir_instr_use_added(call, 0);
                    }
                }
        }
    }
    return ok;
}
