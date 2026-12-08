#include "lower_internal.h"
#include "compiler_wrap.h"
#include "compiler_effects.h"

static ir_func_t *
guard_inner(ir_func_t *operation)
{
    ir_annot_t *target = ir_annot_get(&operation->annots, N00BB_WRAP_BOUND_TARGET_KEY);
    if (!target && ir_annot_get(&operation->annots, N00BB_WRAP_CALL_TARGET_KEY)) return nullptr;
    if (!target) target = ir_annot_get(&operation->annots, N00BB_WRAP_OPERATION_TARGET_KEY);
    return target && target->kind == IR_ANNOT_VALUE && target->v
        ? n00bb_cached_body(target->v->owner) : nullptr;
}

bool
n00bb_validate_resource_recipe(n00bb_link_analysis_t *analysis,
                               core_translation_unit_t *unit,
                               const n00bb_wrap_clause_t *clause,
                               ir_func_t *helper, ir_func_t *operation)
{
    if (n00bb_wrap_mentions(clause->guard, CORE_STRING_STATIC("next")))
        return n00bb_wrap_error(unit, clause->guard, false,
            CORE_STRING_STATIC("a resource request cannot depend on next or handler execution"));
    ir_summaries_t *summaries = ir_summaries_recompute(&helper, 1,
        &analysis->summary_hooks, nullptr);
    ir_summary_t *summary = summaries ? ir_summary_for(summaries, helper) : nullptr;
    uint64_t forbidden = IR_SUMMARY_MAY_FAIL | IR_SUMMARY_MAY_ALLOCATE
        | IR_SUMMARY_MAY_BLOCK | IR_SUMMARY_CALLS_UNKNOWN | IR_SUMMARY_MAY_IO
        | IR_SUMMARY_MAY_COLLECT | IR_SUMMARY_DIVERGES | IR_SUMMARY_MAY_DIVERGE
        | IR_SUMMARY_STARTS_THREADS | IR_SUMMARY_CALLS_CALLBACKS
        | IR_SUMMARY_READS_ENV | IR_SUMMARY_READS_CLOCK | IR_SUMMARY_READS_RANDOM
        | IR_SUMMARY_SYNCS | IR_SEFFECT_WRITES_NONLOCAL | IR_SEFFECT_READS_NONLOCAL;
    bool pure = summary && !(ir_summary_effect_bits(summary) & forbidden);
    bool entry_arguments = true;
    for (uint32_t p = 0; pure && p < helper->n_params; p++) {
        uint8_t role = n00bb_parameter_role(helper, summary, p);
        pure = !(role & N00BB_ROLE_WRITES);
        ir_annot_t *argument = ir_annot_get(&helper->params[p]->annots, CORE_STRING_STATIC("n00bb.handler-argument"));
        if (!argument || !ir_value_has_uses(helper, helper->params[p])) continue;
        uint32_t slot = argument->i.mag;
        const th_param *parameter = th_func_param(th_resolve(operation->type), slot);
        if (ir_func_parameter_is_optional(operation, slot) || !parameter
            || parameter->mode == TH_CONSUME || th_mode_by_reference(parameter->mode)) entry_arguments = false;
    }
    ir_summaries_free(summaries);
    if (!entry_arguments) return n00bb_wrap_error(unit, clause->guard, true,
        CORE_STRING_STATIC("an automatic resource request cannot depend on an optional, consumed, out, or modify argument; use an explicit acquisition set"));
    if (!pure) return n00bb_wrap_error(unit, clause->guard, false,
        CORE_STRING_STATIC("an automatic resource request must be non-failing and cannot allocate, write state, perform I/O, block, synchronize, or call unknown code; use an explicit acquisition set"));
    th_type *request = th_resolve(th_func_ret(th_resolve(helper->type)));
    if (!th_env_implements(ir_ctx_types(analysis->ir_context), request,
            CORE_STRING_STATIC("sys.internal.guard_protocol.Resource_Request")))
        return n00bb_wrap_error(unit, clause->guard, false,
            CORE_STRING_STATIC("a coordinated with expression must produce a Resource_Request"));
    return true;
}

static ir_func_t *
guard_runtime(n00bb_link_analysis_t *analysis, core_string_t name)
{
    for (size_t u = 0; u < analysis->units.len; u++) {
        core_translation_unit_t *unit = analysis->units.data[u];
        if (!core_string_eq(unit->module.identifier, CORE_STRING_STATIC("sys.internal.guards"))) continue;
        ir_module_t *module = unit_module(tu_state(unit));
        ir_func_t *function = module ? ir_func_find(module, name) : nullptr;
        return function ? n00bb_cached_body(function) : nullptr;
    }
    return nullptr;
}

static ir_value_t *
guard_call(ir_lower_context_t *context, ir_func_t *function,
            ir_value_t **arguments, size_t count)
{
    th_ctx *types = ir_module_types(context->module);
    th_type *signature = function ? th_type_clone_fresh(types, function->type) : nullptr;
    if (!signature || th_func_nparams(signature) != count) return nullptr;
    for (size_t p = 0; p < count; p++) {
        const th_param *parameter = th_func_param(signature, p);
        th_type *type = th_mode_by_reference(parameter->mode)
            ? th_ind(types, 0, parameter->type) : parameter->type;
        if (!arguments[p] || !th_match(type, arguments[p]->type)) return nullptr;
    }
    ir_span_t span = context->function->span;
    ir_instr_t *call = ir_lower_emit_instruction(context, IR_OP_CALL, span);
    bool ok = call && ir_lower_set_temp_dest(context, call,
        CORE_STRING_STATIC("__wrap_resource_"), ir_call_outcome_type(context->module, signature))
        && ir_instr_operand_value(call, ir_func_address(function->owner, function))
        && ir_instr_set_call_signature(call, signature);
    for (size_t p = 0; ok && p < count; p++) ok = ir_instr_operand_value(call, arguments[p]);
    return ok ? call->dest : nullptr;
}

static ir_value_t *
guard_checked(ir_lower_context_t *context, ir_func_t *function,
               ir_value_t **arguments, size_t count)
{
    ir_value_t *result = guard_call(context, function, arguments, count);
    th_type *signature = result ? ir_instr_call_signature(result->def) : nullptr;
    th_type *error = signature ? th_func_error(signature) : nullptr;
    if (!result || !error) return nullptr;
    if (th_is_nil(th_resolve(error))) return result;
    n00bb_lower_context_t *lower = context->user;
    ir_span_t span = context->function->span;
    ir_block_t *success = n00bb_branch_block(context, lower, "guard_ready");
    ir_block_t *failure = n00bb_branch_block(context, lower, "guard_rejected");
    if (!success || !failure || !n00bb_branch_on_outcome(context, result, success, failure, span)) return nullptr;
    context->block = failure;
    ir_value_t *reason = n00bb_emit_outcome_payload(context, result, CORE_STRING_STATIC("error"), error, span);
    static const char *messages[] = {
        "resource plan has an invalid identity",
        "resource plan has incompatible modes",
        "resource acquisition failed after releasing the acquired prefix",
        "nested resource acquisition violates the resource ordering",
        "read-to-write resource upgrade is not supported",
        "resource plan exceeds the held-resource capacity",
        "resource plan has already been entered or is in an invalid state",
    };
    static const char *names[] = {"identity", "incompatible_mode", "acquisition", "order", "upgrade", "capacity", "state"};
    for (size_t e = 0; reason && e < sizeof(messages) / sizeof(*messages); e++) {
        ir_instr_t *constant = ir_lower_emit_instruction(context, IR_OP_ENUM_CONST, span);
        ir_block_t *matched = n00bb_branch_block(context, lower, "guard_error");
        ir_block_t *next = n00bb_branch_block(context, lower, "guard_other_error");
        bool ok = constant && matched && next && ir_lower_set_temp_dest(context, constant,
            CORE_STRING_STATIC("__guard_reason_"), error) && ir_instr_operand_name(constant, core_string_from_cstr(names[e]))
            && ir_instr_operand_int(constant, e);
        ir_value_t *same = ok ? n00bb_emit_binary_ir(context, IR_OP_EQ,
            th_name(ir_module_types(context->module), CORE_STRING_STATIC("bool")), reason, constant->dest, span) : nullptr;
        if (!same || !n00bb_emit_branch(context, same, matched, next, span)) return nullptr;
        ir_instr_t *trap = ir_instr_add(matched, IR_OP_TRAP);
        if (!trap || !n00bb_describe_failure(lower, trap, N00BB_FAILURE_PANIC,
                core_string_from_cstr(messages[e]), (core_string_t){0})) return nullptr;
        trap->span = span;
        context->block = next;
    }
    ir_instr_t *trap = reason ? ir_instr_add(context->block, IR_OP_TRAP) : nullptr;
    if (!trap || !n00bb_describe_failure(lower, trap, N00BB_FAILURE_PANIC,
            CORE_STRING_STATIC("resource plan was rejected"), (core_string_t){0})) return nullptr;
    trap->span = span;
    context->block = success;
    return n00bb_emit_outcome_payload(context, result, CORE_STRING_STATIC("ok"), th_func_ret(signature), span);
}

static bool
retarget_guard_chain(n00bb_link_analysis_t *analysis, ir_func_t *function, core_dict_t *seen)
{
    if (!function || !core_dict_add(seen, function, function)) return true;
    for (uint32_t b = 0; b < function->n_blocks; b++)
        for (uint32_t i = 0; i < function->blocks[b]->n_instrs; i++) {
            ir_instr_t *call = function->blocks[b]->instrs[i];
            if (call->op != IR_OP_CALL) continue;
            ir_annot_t *chain = ir_annot_get(&call->annots, N00BB_WRAP_CHAIN_KEY);
            ir_func_t *target = chain && chain->kind == IR_ANNOT_VALUE && chain->v ? chain->v->owner : nullptr;
            ir_func_t *direct = chain ? n00bb_direct_call_target(call) : nullptr;
            ir_annot_t *body = direct ? ir_annot_get(&direct->annots, N00BB_WRAP_ENTRY_BODY_KEY) : nullptr;
            if (!body) body = target ? ir_annot_get(&target->annots, N00BB_WRAP_ENTRY_BODY_KEY) : nullptr;
            if (body && body->kind == IR_ANNOT_VALUE && body->v) {
                call->operands[0] = (ir_operand_t){.kind = IR_OPD_VALUE, .value = body->v};
                ir_instr_use_added(call, 0);
            }
            ir_func_t *helper = n00bb_direct_call_target(call);
            if (helper && ir_annot_get(&helper->annots, N00BB_WRAP_HANDLER_TYPE_KEY)
                && !retarget_guard_chain(analysis, helper, seen)) return false;
        }
    return true;
}

static ir_func_t *
guard_body(n00bb_link_analysis_t *analysis, ir_func_t *operation)
{
    ir_annot_t *existing = ir_annot_get(&operation->annots, N00BB_WRAP_ENTRY_BODY_KEY);
    ir_func_t *raw = existing && existing->kind == IR_ANNOT_VALUE && existing->v ? existing->v->owner : nullptr;
    ir_annot_t *selected = ir_annot_get(&operation->annots, N00BB_WRAP_SELECTED_CLAUSE_KEY);
    ir_annot_t *previous = raw ? ir_annot_get(&raw->annots, N00BB_WRAP_SELECTED_CLAUSE_KEY) : nullptr;
    if (raw && ((!selected && !previous) || (selected && previous && selected->i.mag == previous->i.mag))) return raw;
    core_buffer_t name = {0};
    core_buffer_printf(&name, "%.*s$guard_body_%zu", (int)operation->name.u8_bytes,
        operation->name.data, ir_func_count(operation->owner));
    ir_func_t *copy = n00bb_wrapper_clone(operation, operation->owner,
        core_buffer_string(&name), nullptr);
    core_buffer_release(&name);
    if (!copy) return nullptr;
    ir_annots_t annots = {0};
    for (uint32_t a = 0; a < ir_annot_count(&copy->annots); a++) {
        ir_annot_t *value = ir_annot_at(&copy->annots, a);
        if (core_string_eq(value->key, N00BB_WRAP_REQUIREMENTS_KEY)
            || n00bb_wrapper_clone_annotation(value->key)) continue;
        if (!ir_annot_set(analysis->ir_context, &annots, *value)) return nullptr;
    }
    copy->annots = annots;
    copy->linkage = IR_LINK_INTERNAL;
    if (!ir_annot_set_bool(analysis->ir_context, &copy->annots, N00BB_WRAP_RAW_BODY_KEY, true)
        || !ir_annot_set(analysis->ir_context, &copy->annots,
            (ir_annot_t){.key = N00BB_WRAP_CALL_ORIGIN_KEY, .kind = IR_ANNOT_VALUE,
                .v = ir_func_address(operation->owner, operation)})
        || !ir_annot_set(analysis->ir_context, &operation->annots,
            (ir_annot_t){.key = N00BB_WRAP_ENTRY_BODY_KEY, .kind = IR_ANNOT_VALUE,
                .v = ir_func_address(copy->owner, copy)})) return nullptr;
    return copy;
}

static ir_value_t *
guard_request(ir_lower_context_t *context, ir_func_t *helper, ir_value_t *object,
               const core_list_t(n00bb_ir_value_ptr_t) *arguments, uint32_t participant)
{
    core_list_t(n00bb_ir_value_ptr_t) values = core_list_new(n00bb_ir_value_ptr_t);
    bool ok = true;
    th_type *signature = th_resolve(helper->type);
    for (uint32_t p = 0; ok && p < helper->n_params; p++) {
        ir_value_t *formal = helper->params[p];
        ir_annot_t *field = ir_annot_get(&formal->annots, N00BB_WRAP_HANDLER_FIELD_KEY);
        ir_annot_t *argument = ir_annot_get(&formal->annots, CORE_STRING_STATIC("n00bb.handler-argument"));
        ir_value_t *value = nullptr;
        th_type *type = th_func_param(signature, p)->type;
        if (field) value = n00bb_field_storage(context, object, field->s, type, context->function->span);
        else if (ir_annot_get(&formal->annots, CORE_STRING_STATIC("n00bb.handler-config"))) {
            ir_value_t *storage = n00bb_field_storage(context, object, CORE_STRING_STATIC("__wrap_config"), type, context->function->span);
            value = storage ? n00bb_emit_indirect_read(context, storage, type, context->function->span) : nullptr;
        } else if (ir_annot_get(&formal->annots, N00BB_WRAP_CALL_CONTEXT_KEY)) value = object;
        else if (ir_annot_get(&formal->annots, N00BB_WRAP_CALL_SELF_KEY))
            value = arguments->data[participant];
        else if (ir_annot_get(&formal->annots, N00BB_WRAP_CALL_CAPTURE_KEY))
            value = arguments->data[ir_annot_get(&formal->annots, N00BB_WRAP_CALL_CAPTURE_KEY)->i.mag];
        else if (argument && argument->i.mag < arguments->len) value = arguments->data[argument->i.mag];
        else {
            ir_instr_t *unused = ir_lower_emit_instruction(context, IR_OP_UNDEF, context->function->span);
            if (unused && ir_lower_set_temp_dest(context, unused, CORE_STRING_STATIC("__guard_unused_"), type)) value = unused->dest;
        }
        ok = value != nullptr;
        core_list_push(values, value);
    }
    ir_value_t *result = ok ? guard_call(context, helper, values.data, values.len) : nullptr;
    core_list_free(values);
    return result;
}

bool
n00bb_coordinate_wrapper_resources(n00bb_link_analysis_t *analysis, ir_func_t *operation)
{
    bool requested = false;
    size_t depth = 0;
    for (ir_func_t *layer = operation; layer && ir_annot_get(&layer->annots, N00BB_WRAP_OPERATION_TYPE_KEY); layer = guard_inner(layer)) {
        requested |= ir_annot_get(&layer->annots, N00BB_WRAP_RESOURCE_KEY) != nullptr;
        if (++depth > 64) {
            core_translation_unit_t *unit = n00bb_unit_for_function(analysis, operation);
            n00bb_report(core_translation_unit_diagnostics(unit), unit, N00B_DIAG_WRAPPER_UNSUPPORTED,
                n00bb_span_location(operation->span), N00B_TEXT_WRAPPER_DETAIL,
                N00BB_ARGS(ARG_TEXT(CORE_STRING_STATIC("automatic resource coordination supports at most 64 wrapper participants/layers; use an explicit acquisition set"))));
            return false;
        }
    }
    if (!requested) return true;
    ir_func_t *raw = guard_body(analysis, operation);
    core_translation_unit_t *unit = n00bb_unit_for_function(analysis, operation);
    if (!raw || !unit || !ir_func_discard_body(operation)) return false;
    n00bb_lower_context_t *lower = n00bb_solved_lower_new(analysis, analysis->grammar, unit);
    ir_lower_context_t context = n00bb_wrapper_body(analysis, unit, operation, lower);
    ir_span_t span = operation->span;
    span.implied = true;
    core_list_t(n00bb_ir_value_ptr_t) arguments = core_list_new(n00bb_ir_value_ptr_t);
    core_list_t(n00bb_ir_value_ptr_t) original = core_list_new(n00bb_ir_value_ptr_t);
    core_list_t(n00bb_ir_value_ptr_t) requests = core_list_new(n00bb_ir_value_ptr_t);
    for (uint32_t p = 0; p < operation->n_params; p++) {
        core_list_push(arguments, operation->params[p]);
        core_list_push(original, operation->params[p]);
    }
    bool ok = lower && context.block;
    for (ir_func_t *layer = operation; ok && layer && ir_annot_get(&layer->annots, N00BB_WRAP_OPERATION_TYPE_KEY); layer = guard_inner(layer)) {
        ir_annot_t *wrapped = ir_annot_get(&layer->annots, N00BB_WRAP_OPERATION_TYPE_KEY);
        const th_arg *inner_type = th_named_arg(th_resolve(wrapped->t), 0);
        uint32_t participant = n00bb_wrapper_participant(layer);
        ir_value_t *object = participant < arguments.len ? arguments.data[participant] : nullptr;
        ok = object && inner_type && n00bb_wrapper_check_active(&context, object, span);
        ir_value_t *storage = ok ? n00bb_field_storage(&context, object, CORE_STRING_STATIC("__wrap_inner"), inner_type->type, span) : nullptr;
        ir_value_t *inner = storage ? n00bb_emit_indirect_read(&context, storage, inner_type->type, span) : nullptr;
        ok = inner != nullptr;
        if (ok) arguments.data[participant] = inner;
        ir_annot_t *recipe = ir_annot_get(&layer->annots, N00BB_WRAP_RESOURCE_KEY);
        if (ok && recipe && recipe->kind == IR_ANNOT_VALUE && recipe->v) {
            ir_value_t *request = guard_request(&context, recipe->v->owner, object, &arguments, participant);
            ok = request != nullptr;
            if (ok && requests.len && !th_same_type(request->type, requests.data[0]->type)) {
                n00bb_report(core_translation_unit_diagnostics(unit), unit, N00B_DIAG_WRAPPER_UNSUPPORTED,
                    n00bb_span_location(span), N00B_TEXT_WRAPPER_DETAIL,
                    N00BB_ARGS(ARG_TEXT(CORE_STRING_STATIC("coordinated resources need a common typed request representation; use an explicit acquisition set or domain adapter"))));
                ok = false;
            }
            if (ok) core_list_push(requests, request);
        }
    }
    ir_value_t *array = ok && requests.len ? n00bb_pack_rest_values(&context, requests.data[0]->type, &requests, span) : nullptr;
    ir_func_t *prepare = guard_runtime(analysis, CORE_STRING_STATIC("guard_set"));
    ir_func_t *enter = guard_runtime(analysis, CORE_STRING_STATIC("__enter"));
    ir_func_t *leave = guard_runtime(analysis, CORE_STRING_STATIC("guard_leave"));
    ir_value_t *plan = array ? guard_checked(&context, prepare, &array, 1) : nullptr;
    ok = plan && enter && leave && guard_checked(&context, enter, &plan, 1);
    ir_value_t *result = ok ? guard_call(&context, raw, original.data, original.len) : nullptr;
    th_type *signature = th_resolve(operation->type);
    th_type *error = th_func_error(signature);
    ok = result && ir_annot_set_bool(analysis->ir_context, &result->def->annots,
        N00BB_WRAP_FORWARD_OPTIONALS_KEY, true);
    if (ok && error && !th_is_nil(th_resolve(error))) {
        ir_block_t *success = n00bb_branch_block(&context, lower, "protected_success");
        ir_block_t *failure = n00bb_branch_block(&context, lower, "protected_failure");
        ok = success && failure && n00bb_branch_on_outcome(&context, result, success, failure, span);
        context.block = failure;
        ir_value_t *payload = ok ? n00bb_emit_outcome_payload(&context, result, CORE_STRING_STATIC("error"), error, span) : nullptr;
        ir_instr_t *fail = payload && guard_call(&context, leave, &plan, 1) ? ir_instr_add(context.block, IR_OP_FAIL) : nullptr;
        ok = fail && ir_instr_operand_value(fail, payload);
        context.block = success;
        result = ok ? n00bb_emit_outcome_payload(&context, result, CORE_STRING_STATIC("ok"), th_func_ret(signature), span) : nullptr;
    }
    ir_instr_t *ret = ok && result && guard_call(&context, leave, &plan, 1) ? ir_instr_add(context.block, IR_OP_RETURN) : nullptr;
    ok = ret && ir_instr_operand_value(ret, result);
    core_dict_t seen;
    core_dict_init(&seen, nullptr, nullptr);
    ok = ok && retarget_guard_chain(analysis, raw, &seen);
    core_dict_free(&seen);
    core_list_free(arguments);
    core_list_free(original);
    core_list_free(requests);
    core_free(lower);
    return ok;
}
