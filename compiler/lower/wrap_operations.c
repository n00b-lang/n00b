#include "lower_internal.h"
#include "compiler_wrap.h"
#include "compiler_types.h"


bool
n00bb_wrapper_clone_annotation(core_string_t key)
{
    return core_string_eq(key, N00BB_WRAP_OPERATION_TYPE_KEY)
        || core_string_eq(key, N00BB_WRAP_OPERATION_TARGET_KEY)
        || core_string_eq(key, N00BB_WRAP_BOUND_TARGET_KEY)
        || core_string_eq(key, N00BB_WRAP_ENTRY_BODY_KEY)
        || core_string_eq(key, N00BB_WRAP_RESOURCE_KEY);
}

ir_value_t *
n00bb_wrapper_receiver(ir_lower_context_t *context, ir_value_t *value, th_type *target, ir_span_t span)
{
    span.implied = true;
    n00bb_lower_context_t *lower = context->user;
    n00bb_link_analysis_t *analysis = tu_state(lower->unit)->link_analysis;
    th_type *source = value ? n00bb_wrapper_layer_source(value->type) : nullptr;
    if (source) value = n00bb_emit_temp(context, IR_OP_NOMINAL_CAST, source, value, span);
    th_type *layer = n00bb_wrapper_layer_source(target);
    th_type *wanted = layer ? layer : target;
    while (value && !th_same_type(value->type, wanted)) {
        if (!n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, value->type, nullptr))) return nullptr;
        th_type *inner = th_named_arg(th_resolve(value->type), 0)->type;
        ir_value_t *place = n00bb_field_storage(context, value, CORE_STRING_STATIC("__wrap_inner"), inner, span);
        value = place ? n00bb_emit_indirect_read(context, place, inner, span) : nullptr;
    }
    return value && layer ? n00bb_emit_temp(context, IR_OP_NOMINAL_CAST, target, value, span) : value;
}

ir_value_t *
n00bb_wrapper_cast_receiver(ir_lower_context_t *context, ir_value_t *value,
                             th_type *target, ir_span_t span)
{
    n00bb_lower_context_t *lower = context->user;
    n00bb_link_analysis_t *analysis = tu_state(lower->unit)->link_analysis;
    th_type *source = n00bb_wrapper_layer_source(value->type);
    parse_sym_entry_t *wanted = n00bb_nominal_symbol(analysis, target, nullptr);
    if (n00bb_wrap_declaration(wanted) && th_named_nargs(th_resolve(target)) == 0) {
        th_type *layer = source ? source : value->type;
        while (n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, layer, nullptr))) {
            if (n00bb_nominal_symbol(analysis, layer, nullptr) == wanted) {
                target = n00bb_wrapper_layer_type(ir_module_types(context->module), layer);
                return target ? n00bb_wrapper_receiver(context, value, target, span) : nullptr;
            }
            layer = th_named_arg(th_resolve(layer), 0)->type;
        }
        return nullptr;
    }
    return source ? n00bb_wrapper_receiver(context, value, target, span) : nullptr;
}

ir_func_t *
n00bb_wrapper_clone(ir_func_t *source, ir_module_t *module,
                     core_string_t name, th_type *binding)
{
    th_ctx *types = ir_module_types(module);
    th_type **variables = nullptr;
    size_t count = binding ? th_free_vars(types, source->type, &variables) : 0;
    th_type **fresh = count ? core_alloc_array(th_type *, count) : nullptr;
    for (size_t v = 0; fresh && v < count; v++) fresh[v] = th_var(types);
    ir_func_t *copy = (!count || fresh) ? ir_func_clone_into(source, module, name,
        (const th_type *const *)variables, fresh, count, nullptr) : nullptr;
    core_free(fresh);
    return copy && (!binding || th_match(copy->type, binding)) ? copy : nullptr;
}

bool
n00bb_wrapper_parameters(ir_func_t *function, th_type *signature, const char *prefix)
{
    if (!function) return false;
    th_ctx *types = ir_module_types(function->owner);
    for (size_t p = 0; p < th_func_nparams(signature); p++) {
        const th_param *parameter = th_func_param(th_resolve(signature), p);
        th_type *physical = th_mode_by_reference(parameter->mode)
            ? th_ind(types, 0, parameter->type) : parameter->type;
        char name[48];
        if (!ir_param_add(function, n00bb_format_name(name, sizeof(name), "%s%zu", prefix, p), physical))
            return false;
    }
    return true;
}

ir_value_t *
n00bb_wrapper_forward_result(ir_lower_context_t *context, ir_value_t *result,
                             th_type *signature, ir_span_t span)
{
    if (!result) return nullptr;
    th_type *error = th_func_error(signature);
    if (!error || th_is_nil(th_resolve(error))) return result;
    ir_block_t *success = ir_block_add(context->function, CORE_STRING_STATIC("wrapper_success"));
    ir_block_t *failure = ir_block_add(context->function, CORE_STRING_STATIC("wrapper_failure"));
    bool ok = success && failure && n00bb_branch_on_outcome(context, result, success, failure, span);
    context->block = failure;
    ir_value_t *payload = ok ? n00bb_emit_outcome_payload(context, result,
        CORE_STRING_STATIC("error"), error, span) : nullptr;
    ir_instr_t *fail = payload ? ir_instr_add(context->block, IR_OP_FAIL) : nullptr;
    ok = fail && ir_instr_operand_value(fail, payload);
    context->block = success;
    return ok ? n00bb_emit_outcome_payload(context, result,
        CORE_STRING_STATIC("ok"), th_func_ret(signature), span) : nullptr;
}

static th_type *
operation_requirements(th_ctx *types, th_type *signature,
                          const core_list_t(th_trait_requirement) *requirements)
{
    core_list_t(th_member) entries = core_list_new(th_member);
    core_list_push(entries, ((th_member){.name = CORE_STRING_STATIC("__wrap_requirement_signature"), .type = signature}));
    bool ok = true;
    for (size_t r = 0; ok && r < requirements->len; r++) {
        const th_trait_requirement *requirement = &requirements->data[r];
        th_member parts[3] = {{.name = CORE_STRING_STATIC("__wrap_requirement_subject"), .type = requirement->subject}};
        size_t count = 1;
        if (requirement->kind == TH_CON_IMPLEMENTS)
            parts[count++] = (th_member){.name = CORE_STRING_STATIC("__wrap_requirement_implements"), .type = th_name(types, requirement->iface)};
        else if (requirement->kind == TH_CON_EXCLUDES)
            parts[count++] = (th_member){.name = CORE_STRING_STATIC("__wrap_requirement_excludes"), .type = requirement->target};
        else if (requirement->kind == TH_CON_ONE_OF)
            parts[count++] = (th_member){.name = CORE_STRING_STATIC("__wrap_requirement_one_of"), .type = requirement->target};
        else if (requirement->kind == TH_CON_METHOD) {
            parts[count++] = (th_member){.name = CORE_STRING_STATIC("__wrap_requirement_method"), .type = requirement->target};
            parts[count++] = (th_member){.name = CORE_STRING_STATIC("__wrap_requirement_name"), .type = th_name(types, requirement->iface)};
        } else { ok = false; break; }
        core_buffer_t name = {0};
        core_buffer_printf(&name, "__wrap_requirement_%zu", r);
        th_type *entry = th_record(types, parts, count);
        core_list_push(entries, ((th_member){.name = core_string_dup(core_buffer_string(&name)), .type = entry}));
        core_buffer_release(&name);
    }
    th_type *carrier = ok ? th_record(types, entries.data, entries.len) : nullptr;
    for (size_t i = 1; i < entries.len; i++) core_free(entries.data[i].name.data);
    core_list_free(entries);
    return carrier;
}

static bool
read_operation_requirements(th_type *carrier, core_list_t(th_trait_requirement) *requirements)
{
    carrier = carrier ? th_resolve(carrier) : nullptr;
    if (!carrier || th_kind_of(carrier) != TH_RECORD || !th_record_len(carrier)) return false;
    for (size_t i = 1; i < th_record_len(carrier); i++) {
        th_type *entry = th_resolve(th_record_member(carrier, i)->type);
        th_trait_requirement requirement = {0};
        bool kind = false;
        for (size_t p = 0; p < th_record_len(entry); p++) {
            const th_member *part = th_record_member(entry, p);
            if (core_string_eq(part->name, CORE_STRING_STATIC("__wrap_requirement_subject"))) requirement.subject = part->type;
            else if (core_string_eq(part->name, CORE_STRING_STATIC("__wrap_requirement_implements"))) {
                requirement.kind = TH_CON_IMPLEMENTS;
                kind = th_named_info(th_resolve(part->type), &requirement.iface, nullptr, nullptr);
            } else if (core_string_eq(part->name, CORE_STRING_STATIC("__wrap_requirement_excludes"))) {
                requirement.kind = TH_CON_EXCLUDES; requirement.target = part->type; kind = true;
            } else if (core_string_eq(part->name, CORE_STRING_STATIC("__wrap_requirement_one_of"))) {
                requirement.kind = TH_CON_ONE_OF; requirement.target = part->type; kind = true;
            } else if (core_string_eq(part->name, CORE_STRING_STATIC("__wrap_requirement_method"))) {
                requirement.kind = TH_CON_METHOD; requirement.target = part->type; kind = true;
            } else if (core_string_eq(part->name, CORE_STRING_STATIC("__wrap_requirement_name")))
                th_named_info(th_resolve(part->type), &requirement.iface, nullptr, nullptr);
        }
        if (!kind || !requirement.subject) return false;
        core_list_push(*requirements, requirement);
    }
    return true;
}

bool
n00bb_wrapper_requirements(n00bb_link_analysis_t *analysis, ir_func_t *operation,
                            th_type *signature, core_list_t(th_trait_requirement) *requirements)
{
    ir_annot_t *bound = ir_annot_get(&operation->annots, N00BB_WRAP_REQUIREMENTS_KEY);
    if (!bound) return true;
    th_type *carrier = bound->kind == IR_ANNOT_TYPE ? th_type_clone_fresh(ir_ctx_types(analysis->ir_context), bound->t) : nullptr;
    th_type *source = carrier ? th_record_lookup(th_resolve(carrier), CORE_STRING_STATIC("__wrap_requirement_signature")) : nullptr;
    return source && th_match(source, signature) && read_operation_requirements(carrier, requirements);
}

bool
n00bb_validate_operation_requirements(n00bb_link_analysis_t *analysis, ir_func_t *operation)
{
    core_list_t(th_trait_requirement) requirements = core_list_new(th_trait_requirement);
    bool ok = n00bb_wrapper_requirements(analysis, operation, operation->type, &requirements);
    core_translation_unit_t *unit = n00bb_unit_for_function(analysis, operation);
    th_ctx *types = ir_ctx_types(analysis->ir_context);
    core_buffer_t message = {0};
    if (!ok) core_buffer_puts(&message, "could not instantiate the wrapped operation requirements");
    for (size_t i = 0; ok && i < requirements.len; i++) {
        th_trait_requirement *requirement = &requirements.data[i];
        if (requirement->kind == TH_CON_IMPLEMENTS)
            ok = th_env_implements(types, th_resolve(requirement->subject), requirement->iface);
        else if (requirement->kind == TH_CON_METHOD)
            ok = unit && n00bb_wrap_method_requirement(unit, requirement);
        else if (requirement->kind == TH_CON_EXCLUDES)
            ok = !th_same_type(requirement->subject, requirement->target);
        else if (requirement->kind == TH_CON_ONE_OF) {
            ok = false;
            th_type *members = th_resolve(requirement->target);
            for (size_t m = 0; m < th_sum_len(members); m++)
                ok |= th_same_type(requirement->subject, th_sum_arm(members, m));
        } else ok = false;
        if (!ok) {
            core_string_t subject = th_print(types, requirement->subject);
            core_buffer_printf(&message, "wrapped operation type %.*s does not satisfy its underlying %s requirement",
                (int)subject.u8_bytes, subject.data,
                requirement->kind == TH_CON_IMPLEMENTS ? "trait" : requirement->kind == TH_CON_METHOD ? "method"
                    : requirement->kind == TH_CON_EXCLUDES ? "exclusion" : "type alternative");
            if (requirement->iface.data) core_buffer_printf(&message, " `%.*s`", (int)requirement->iface.u8_bytes, requirement->iface.data);
        }
    }
    if (!ok && unit) n00bb_report(core_translation_unit_diagnostics(unit), unit,
        N00B_DIAG_WRAPPER_DECLARATION, n00bb_span_location(operation->span), N00B_TEXT_WRAPPER_DETAIL,
        N00BB_ARGS(ARG_TEXT(core_buffer_string(&message))));
    core_buffer_release(&message);
    core_list_free(requirements);
    return ok;
}

static th_type *
wrapper_operation_signature(th_ctx *types, th_type *original, th_type *receiver,
                            th_type *inner, uint32_t participant, th_type *requirements,
                            th_type **bound_requirements)
{
    th_type *source = requirements ? requirements : original;
    th_type **variables = nullptr;
    size_t count = th_free_vars(types, source, &variables);
    th_type **replacements = count ? core_alloc_array(th_type *, count) : nullptr;
    for (size_t i = 0; replacements && i < count; i++)
        replacements[i] = th_var_name(variables[i]).data ? th_var(types) : variables[i];
    th_type *signature = !count || replacements ? th_type_clone_replacing(types,
        source, (const th_type *const *)variables, replacements, count) : nullptr;
    core_free(replacements);
    th_type *carrier = requirements ? signature : nullptr;
    if (carrier) signature = th_record_lookup(th_resolve(carrier), CORE_STRING_STATIC("__wrap_requirement_signature"));
    if (!signature || th_kind_of(th_resolve(signature)) != TH_FUNCTION) return nullptr;
    signature = th_resolve(signature);
    if (participant >= th_func_nparams(signature) || !th_match(th_func_param(signature, participant)->type, inner)) return nullptr;
    core_list_t(th_param) parameters = core_list_new(th_param);
    core_list_t(th_kwparam) keywords = core_list_new(th_kwparam);
    for (size_t p = 0; p < th_func_nparams(signature); p++) {
        th_param parameter = *th_func_param(signature, p);
        if (p == participant) parameter.type = receiver;
        core_list_push(parameters, parameter);
    }
    for (size_t k = 0; k < th_func_nkw(signature); k++) core_list_push(keywords, *th_func_kw(signature, k));
    th_type *result = th_func_with_error(types, th_func_ret(signature), th_func_error(signature),
        parameters.data, parameters.len, th_func_rest(signature), keywords.data, keywords.len);
    core_list_free(parameters);
    core_list_free(keywords);
    if (carrier && result) {
        core_list_t(th_trait_requirement) bounds = core_list_new(th_trait_requirement);
        *bound_requirements = read_operation_requirements(carrier, &bounds)
            ? operation_requirements(types, result, &bounds) : nullptr;
        core_list_free(bounds);
        if (!*bound_requirements) return nullptr;
    }
    return result;
}

uint32_t
n00bb_wrapper_participant(const ir_func_t *function)
{
    ir_annot_t *participant = function ? ir_annot_get((ir_annots_t *)&function->annots, N00BB_WRAP_PARTICIPANT_KEY) : nullptr;
    return participant && participant->kind == IR_ANNOT_INT ? (uint32_t)participant->i.mag : 0;
}

th_type *
n00bb_wrapper_inner_signature(n00bb_link_analysis_t *analysis, const ir_func_t *operation)
{
    ir_annot_t *wrapped = ir_annot_get((ir_annots_t *)&operation->annots, N00BB_WRAP_OPERATION_TYPE_KEY);
    const th_arg *inner = wrapped ? th_named_arg(th_resolve(wrapped->t), 0) : nullptr;
    th_type *signature = th_resolve(operation->type);
    uint32_t participant = n00bb_wrapper_participant(operation);
    if (!inner || inner->kind != TH_ARG_TYPE || participant >= th_func_nparams(signature)) return nullptr;
    core_list_t(th_param) parameters = core_list_new(th_param);
    core_list_t(th_kwparam) keywords = core_list_new(th_kwparam);
    for (size_t p = 0; p < th_func_nparams(signature); p++) {
        th_param parameter = *th_func_param(signature, p);
        if (p == participant) parameter.type = inner->type;
        core_list_push(parameters, parameter);
    }
    for (size_t k = 0; k < th_func_nkw(signature); k++) core_list_push(keywords, *th_func_kw(signature, k));
    th_type *result = th_func_with_error(ir_ctx_types(analysis->ir_context), th_func_ret(signature),
        th_func_error(signature), parameters.data, parameters.len, th_func_rest(signature), keywords.data, keywords.len);
    core_list_free(parameters);
    core_list_free(keywords);
    return result;
}

static bool
wrapper_adapter_target(n00bb_link_analysis_t *analysis, th_type *receiver,
                        uint32_t participant, const n00bb_dispatch_target_t *inner,
                        n00bb_dispatch_target_t *target)
{
    const th_arg *argument = th_named_arg(th_resolve(receiver), 0);
    ir_func_t *implementation = inner->adapter ? inner->adapter : link_ir_function_for_symbol(analysis, inner->function);
    implementation = implementation ? n00bb_cached_body(implementation) : nullptr;
    core_translation_unit_t *unit = n00bb_wrapper_root_unit(analysis);
    ir_module_t *module = unit ? unit_module(tu_state(unit)) : nullptr;
    th_ctx *types = ir_ctx_types(analysis->ir_context);
    ir_annot_t *inherited = inner->adapter ? ir_annot_get(&inner->adapter->annots, N00BB_WRAP_REQUIREMENTS_KEY) : nullptr;
    core_list_t(th_trait_requirement) bounds = n00bb_declared_bounds(inner->function);
    th_type *requirements = inherited && inherited->kind == IR_ANNOT_TYPE ? inherited->t
        : bounds.len && implementation ? operation_requirements(types, n00bb_symbol_signature(inner->function), &bounds) : nullptr;
    bool constrained = inherited || bounds.len;
    core_list_free(bounds);
    th_type *bound_requirements = nullptr;
    th_type *signature = module && implementation && (!constrained || requirements) ? wrapper_operation_signature(types,
        implementation->type, receiver, argument->type, participant, requirements, &bound_requirements) : nullptr;
    if (!signature || implementation->n_params != th_func_nparams(signature)) return false;
    th_mode mode = th_func_param(signature, participant)->mode;
    if (mode == TH_OUT || mode == TH_INOUT) return false;
    ir_func_t *origin = inner->function ? link_ir_function_for_symbol(analysis, inner->function) : implementation;
    origin = origin ? n00bb_cached_body(origin) : nullptr;
    if (!origin) return false;
    core_buffer_t identity = {0};
    core_buffer_append_string(&identity, ir_module_name(origin->owner));
    core_buffer_putc(&identity, ':');
    core_buffer_append_string(&identity, origin->name);
    core_string_t source = core_buffer_string(&identity);
    uint64_t declaration = core_xxh3_64bits_raw(source.data, source.u8_bytes);
    core_buffer_release(&identity);
    core_buffer_t name = {0};
    core_buffer_printf(&name, "$wrap_forward_%016llx_%016llx_%u",
        (unsigned long long)th_hash(types, receiver), (unsigned long long)declaration, participant);
    if (inner->adapter)
        core_buffer_printf(&name, "_%016llx", (unsigned long long)core_xxh3_64bits_raw(
            inner->adapter->name.data, inner->adapter->name.u8_bytes));
    ir_func_t *adapter = ir_func_find(module, core_buffer_string(&name));
    if (!adapter) {
        adapter = ir_func_add(module, core_buffer_string(&name), signature, IR_LINK_INTERNAL);
        for (size_t p = 0; adapter && p < th_func_nparams(signature); p++) {
            const th_param *parameter = th_func_param(signature, p);
            th_type *type = th_mode_by_reference(parameter->mode) ? th_ind(types, 0, parameter->type) : parameter->type;
            if (!ir_param_add(adapter, implementation->params[p]->name, type)) { adapter = nullptr; break; }
            if (ir_func_parameter_is_optional(implementation, p)
                && (!ir_func_set_parameter_optional(adapter, p, true)
                    || !ir_param_set_optional(adapter->params[p], true))) { adapter = nullptr; break; }
        }
        if (adapter && (!ir_func_set_callable_contract(adapter, signature)
            || !ir_annot_set(analysis->ir_context, &adapter->annots,
                (ir_annot_t){.key = N00BB_WRAP_PARTICIPANT_KEY, .kind = IR_ANNOT_INT, .i = {.mag = participant}})
            || !ir_annot_set(analysis->ir_context, &adapter->annots,
                (ir_annot_t){.key = N00BB_WRAP_OPERATION_TYPE_KEY, .kind = IR_ANNOT_TYPE, .t = receiver})
            || !ir_annot_set(analysis->ir_context, &adapter->annots,
                (ir_annot_t){.key = N00BB_WRAP_OPERATION_TARGET_KEY, .kind = IR_ANNOT_VALUE,
                             .v = ir_func_address(implementation->owner, implementation)}))) adapter = nullptr;
    }
    core_buffer_release(&name);
    if (!adapter) return false;
    if (ir_annot_bool(&implementation->annots, N00BB_WRAP_FIELD_OPERATION_KEY)
        && !ir_annot_set_bool(analysis->ir_context, &adapter->annots, N00BB_WRAP_FIELD_OPERATION_KEY, true)) return false;
    if (bound_requirements && !ir_annot_set(analysis->ir_context, &adapter->annots,
        (ir_annot_t){.key = N00BB_WRAP_REQUIREMENTS_KEY, .kind = IR_ANNOT_TYPE, .t = bound_requirements})) return false;
    if (!th_is_closed(types, adapter->type)
        && !ir_annot_set_bool(analysis->ir_context, &adapter->annots, N00BB_WRAP_SPECIALIZE_KEY, true)) return false;
    *target = (n00bb_dispatch_target_t){.kind = N00BB_TARGET_WRAPPED,
        .signature = adapter->type, .function = inner->function, .rival = inner->rival, .adapter = adapter};
    return true;
}

static bool
field_operation_target(ir_lower_context_t *context, th_type *receiver,
                       core_string_t name, th_type *member, th_type *value,
                       core_string_t assignment, void *rewriting, n00bb_dispatch_target_t *target)
{
    n00bb_lower_context_t *lower = context->user;
    n00bb_link_analysis_t *analysis = tu_state(lower->unit)->link_analysis;
    th_ctx *types = ir_module_types(context->module);
    const n00bb_wrap_declaration_t *wrapper = n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, receiver, nullptr));
    th_type *reference = n00bb_reference_definition(types, receiver);
    th_type *fields = reference ? th_type_definition(types, th_ind_referent(reference)) : nullptr;
    if (wrapper && fields && !th_record_lookup(th_resolve(fields), name)) {
        const th_arg *inner = th_named_arg(th_resolve(receiver), 0);
        n00bb_dispatch_target_t operation = {0};
        return inner && field_operation_target(context, inner->type, name, member, value, assignment, rewriting, &operation)
            && wrapper_adapter_target(analysis, receiver, 0, &operation, target);
    }
    th_param parameters[] = {{.type = receiver, .mode = TH_IN}, {.type = value, .mode = TH_IN}};
    bool compound = value && !core_string_eq(assignment, CORE_STRING_STATIC("="));
    th_type *signature = th_func_with_error(types, value && !compound ? th_nil(types) : member,
        th_nil(types), parameters, value ? 2 : 1, nullptr, nullptr, 0);
    core_buffer_t identity = {0};
    core_buffer_printf(&identity, "$wrap_field_%016llx_%.*s_%.*s",
        (unsigned long long)th_hash(types, signature), (int)name.u8_bytes, name.data,
        (int)assignment.u8_bytes, assignment.data);
    ir_func_t *function = ir_func_find(context->module, core_buffer_string(&identity));
    if (!function) {
        function = ir_func_add(context->module, core_buffer_string(&identity), signature, IR_LINK_INTERNAL);
        bool ok = function && ir_annot_set_bool(analysis->ir_context, &function->annots, N00BB_WRAP_FIELD_OPERATION_KEY, true)
            && ir_param_add(function, CORE_STRING_STATIC("self"), receiver)
            && (!value || ir_param_add(function, CORE_STRING_STATIC("value"), value));
        ir_lower_context_t body = *context;
        body.function = function;
        body.block = ok ? ir_block_add(function, CORE_STRING_STATIC("entry")) : nullptr;
        ir_span_t span = context->function->span;
        span.implied = true;
        ir_value_t *place = body.block ? n00bb_field_storage(&body, function->params[0], name, member, span) : nullptr;
        ir_value_t *result = value ? function->params[1] : nullptr;
        if (!value || compound) {
            ir_value_t *read = place ? n00bb_emit_indirect_read(&body, place, member, span) : nullptr;
            if (compound) {
                const n00bb_binary_operator_t *operator = n00bb_binary_operator_assigned(assignment);
                result = read && operator ? n00bb_wrapper_field_operator(&body, operator->method, read, result, member, rewriting) : nullptr;
            } else result = read;
        }
        ok = place && result && (!value || n00bb_emit_indirect_write(&body, place, result, span));
        ir_instr_t *ret = ok ? ir_instr_add(body.block, IR_OP_RETURN) : nullptr;
        ok = ret && ((value && !compound) || ir_instr_operand_value(ret, result));
        if (!ok) function = nullptr;
    }
    core_buffer_release(&identity);
    if (!function) return false;
    *target = (n00bb_dispatch_target_t){.kind = N00BB_TARGET_FUNCTION, .adapter = function, .signature = signature};
    return true;
}

ir_value_t *
n00bb_wrapper_field_access(ir_lower_context_t *context, ir_value_t *base,
                           core_string_t name, th_type *member, ir_value_t *value,
                           core_string_t assignment, ir_span_t span, void *rewriting)
{
    n00bb_lower_context_t *lower = context->user;
    n00bb_link_analysis_t *analysis = tu_state(lower->unit)->link_analysis;
    ir_operand_t operands[] = {{.kind = IR_OPD_VALUE, .value = base}, {.kind = IR_OPD_NAME, .name = name}};
    ir_instr_t access = {.op = IR_OP_EXTRACT, .operands = operands, .n_operands = 2, .span = span};
    n00bb_dispatch_target_t target = {0};
    if (!n00bb_check_field_access(ir_module_types(context->module), analysis, lower->unit, &access)
        || !field_operation_target(context, base->type, name, member, value ? value->type : nullptr, assignment, rewriting, &target)) return nullptr;
    ir_instr_t *call = ir_lower_emit_instruction(context, IR_OP_CALL, span);
    bool ok = call && ir_lower_set_temp_dest(context, call, CORE_STRING_STATIC("__wrap_field_"),
        value && core_string_eq(assignment, CORE_STRING_STATIC("=")) ? th_nil(ir_module_types(context->module)) : member)
        && ir_instr_operand_value(call, ir_func_address(target.adapter->owner, target.adapter))
        && ir_instr_operand_value(call, base) && (!value || ir_instr_operand_value(call, value))
        && ir_instr_set_call_signature(call, target.signature);
    return ok ? call->dest : nullptr;
}

bool
n00bb_wrap_forward_target(n00bb_link_analysis_t *analysis,
                          const n00bb_dispatch_index_t *index, th_type *receiver,
                          core_string_t method, size_t arity, n00bb_dispatch_target_t *target)
{
    if (core_string_eq(method, CORE_STRING_STATIC("__init"))
        || core_string_eq(method, CORE_STRING_STATIC("__finalize"))) return false;
    parse_sym_entry_t *symbol = n00bb_nominal_symbol(analysis, receiver, nullptr);
    if (!n00bb_wrap_function_handlers(n00bb_wrap_declaration(symbol)) || th_named_nargs(receiver) != 1) return false;
    const th_arg *argument = th_named_arg(receiver, 0);
    if (!argument || argument->kind != TH_ARG_TYPE) return false;
    n00bb_dispatch_target_t inner = {0};
    if (!n00bb_dispatch_target_for(index, argument->type, method, arity, &inner)
        || (inner.kind != N00BB_TARGET_FUNCTION && inner.kind != N00BB_TARGET_WRAPPED)) return false;
    return wrapper_adapter_target(analysis, receiver, 0, &inner, target);
}

bool
n00bb_wrap_type_has_resources(n00bb_link_analysis_t *analysis, th_type *type)
{
    for (size_t depth = 0; depth < 64 && type; depth++) {
        type = th_resolve(type);
        const n00bb_wrap_declaration_t *wrapper = n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, type, nullptr));
        if (!wrapper) return false;
        for (size_t c = 0; c < wrapper->clause_count; c++)
            if (wrapper->clauses[c].guard || n00bb_wrap_body_with(analysis->grammar, wrapper->clauses[c].body)) return true;
        const th_arg *argument = th_named_nargs(type) == 1 ? th_named_arg(type, 0) : nullptr;
        type = argument && argument->kind == TH_ARG_TYPE ? argument->type : nullptr;
    }
    return false;
}

bool
n00bb_wrap_bind_target(n00bb_link_analysis_t *analysis, th_type *receiver, uint32_t participant,
                        const n00bb_dispatch_target_t *implementation, n00bb_dispatch_target_t *target)
{
    receiver = th_resolve(receiver);
    parse_sym_entry_t *symbol = n00bb_nominal_symbol(analysis, receiver, nullptr);
    if (!n00bb_wrap_function_handlers(n00bb_wrap_declaration(symbol)) || th_named_nargs(receiver) != 1) return false;
    const th_arg *argument = th_named_arg(receiver, 0);
    if (!argument || argument->kind != TH_ARG_TYPE) return false;
    n00bb_dispatch_target_t inner = *implementation;
    if (n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, argument->type, nullptr))
        && !n00bb_wrap_bind_target(analysis, argument->type, participant, implementation, &inner)) return false;
    return wrapper_adapter_target(analysis, receiver, participant, &inner, target);
}

bool
n00bb_wrap_bind_function(n00bb_link_analysis_t *analysis, th_type *receiver, uint32_t participant,
                         parse_sym_entry_t *function, n00bb_dispatch_target_t *target)
{
    receiver = th_resolve(receiver);
    parse_sym_entry_t *symbol = n00bb_nominal_symbol(analysis, receiver, nullptr);
    if (!n00bb_wrap_function_handlers(n00bb_wrap_declaration(symbol)) || th_named_nargs(receiver) != 1) return false;
    const th_arg *argument = th_named_arg(receiver, 0);
    if (!argument || argument->kind != TH_ARG_TYPE) return false;
    n00bb_dispatch_target_t inner = {0};
    if (n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, argument->type, nullptr))) {
        if (!n00bb_wrap_bind_function(analysis, argument->type, participant, function, &inner)) return false;
    } else {
        ir_func_t *implementation = link_ir_function_for_symbol(analysis, function);
        if (!implementation || core_string_eq(function->name, CORE_STRING_STATIC("__init"))
            || core_string_eq(function->name, CORE_STRING_STATIC("__finalize"))) return false;
        inner = (n00bb_dispatch_target_t){.kind = N00BB_TARGET_FUNCTION, .function = function, .signature = implementation->type};
    }
    return wrapper_adapter_target(analysis, receiver, participant, &inner, target);
}

ir_func_t *
n00bb_wrapper_adapter_for_module(n00bb_link_analysis_t *analysis,
                               core_translation_unit_t *unit, ir_module_t *module, ir_func_t *function, th_type *signature)
{
    if (!function || !module) return function;
    th_ctx *types = ir_module_types(module);
    bool concrete = signature && th_is_closed(types, signature) && !th_is_closed(types, function->type);
    if (!concrete && function->owner == module) return function;
    for (size_t i = 0; concrete && i < analysis->wrapper_adapters.len; i++) {
        n00bb_specialization_t *entry = &analysis->wrapper_adapters.data[i];
        if (ir_func_identity(entry->generic) == ir_func_identity(function)
            && entry->instance->owner == module && th_same_type(entry->signature, signature))
            return entry->instance;
    }
    core_buffer_t name = {0};
    if (concrete) core_buffer_printf(&name, "$wrap_bound_%zu", ir_func_count(module));
    else core_buffer_append_string(&name, function->name);
    ir_func_t *copy = concrete ? nullptr : ir_func_find(module, core_buffer_string(&name));
    if (copy) { core_buffer_release(&name); return copy; }
    copy = n00bb_wrapper_clone(function, module, core_buffer_string(&name), concrete ? signature : nullptr);
    core_buffer_release(&name);
    if (copy && concrete) core_list_push(analysis->wrapper_adapters,
        ((n00bb_specialization_t){.generic = function, .instance = copy, .signature = signature}));
    ir_annot_t *target = copy ? ir_annot_get(&copy->annots, N00BB_WRAP_OPERATION_TARGET_KEY) : nullptr;
    ir_func_t *inner = target && target->kind == IR_ANNOT_VALUE && target->v
        && target->v->kind == IR_VAL_FUNC ? target->v->owner : nullptr;
    if (inner && ir_annot_get(&inner->annots, N00BB_WRAP_OPERATION_TYPE_KEY)) {
        ir_func_t *local = n00bb_wrapper_adapter_for_module(analysis, unit, module, inner,
            concrete ? n00bb_wrapper_inner_signature(analysis, copy) : nullptr);
        if (!local) return nullptr;
        target->v = ir_func_address(module, local);
        for (uint32_t b = 0; b < copy->n_blocks; b++)
            for (uint32_t i = 0; i < copy->blocks[b]->n_instrs; i++) {
                ir_instr_t *call = copy->blocks[b]->instrs[i];
                if (call->op == IR_OP_CALL && n00bb_direct_call_target(call) == inner) {
                    call->operands[0] = (ir_operand_t){.kind = IR_OPD_VALUE, .value = target->v};
                    ir_instr_use_added(call, 0);
                }
            }
    }
    if (copy && !th_is_closed(types, copy->type)
        && !ir_annot_set_bool(analysis->ir_context, &copy->annots, N00BB_WRAP_SPECIALIZE_KEY, true)) return nullptr;
    return copy;
}

static bool
wrapper_adapter_body(n00bb_link_analysis_t *analysis, core_translation_unit_t *unit,
                      ir_func_t *function)
{
    ir_annot_t *type = ir_annot_get(&function->annots, N00BB_WRAP_OPERATION_TYPE_KEY);
    ir_annot_t *implementation = ir_annot_get(&function->annots, N00BB_WRAP_OPERATION_TARGET_KEY);
    if (!n00bb_generate_wrapper_finalizer(analysis, function)) return false;
    if (!type || !implementation || function->n_blocks) return true;
    th_type *wrapped = th_resolve(type->t);
    const th_arg *argument = th_named_arg(wrapped, 0);
    n00bb_lower_context_t *lower = n00bb_solved_lower_new(analysis, analysis->grammar, unit);
    ir_lower_context_t context = {.module = function->owner, .function = function,
        .block = ir_block_add(function, CORE_STRING_STATIC("entry")), .user = lower,
        .diagnostics = attach_ir_diags(analysis->ir_context, nullptr, unit, nullptr), .reachable = true};
    th_type *signature = th_resolve(function->type);
    uint32_t participant = n00bb_wrapper_participant(function);
    const th_param *self = th_func_param(signature, participant);
    ir_span_t span = function->span;
    span.implied = true;
    ir_value_t *object = th_mode_by_reference(self->mode)
        ? n00bb_emit_indirect_read(&context, function->params[participant], wrapped, span) : function->params[participant];
    if (!object || !n00bb_wrapper_check_active(&context, object, span)) {
        core_free(lower);
        return false;
    }
    ir_value_t *place = argument ? n00bb_field_storage(&context, object,
        CORE_STRING_STATIC("__wrap_inner"), argument->type, span) : nullptr;
    ir_value_t *inner = place && !th_mode_by_reference(self->mode)
        ? n00bb_emit_indirect_read(&context, place, argument->type, span) : place;
    core_list_t(th_param) parameters = core_list_new(th_param);
    for (size_t p = 0; p < th_func_nparams(signature); p++) {
        th_param parameter = *th_func_param(signature, p);
        if (p == participant) parameter.type = argument->type;
        core_list_push(parameters, parameter);
    }
    th_type *call_type = th_func_with_error(ir_ctx_types(analysis->ir_context),
        th_func_ret(signature), th_func_error(signature), parameters.data, parameters.len,
        nullptr, nullptr, 0);
    core_list_free(parameters);
    ir_instr_t *call = lower && context.block && inner && call_type
        ? ir_lower_emit_instruction(&context, IR_OP_CALL, span) : nullptr;
    bool ok = call && ir_lower_set_temp_dest(&context, call, CORE_STRING_STATIC("__wrap_forwarded_"),
            ir_call_outcome_type(context.module, call_type))
        && ir_instr_operand_value(call, implementation->v)
        && ir_instr_set_call_signature(call, call_type)
        && ir_annot_set(analysis->ir_context, &call->annots,
            (ir_annot_t){.key = N00BB_WRAP_CHAIN_KEY, .kind = IR_ANNOT_VALUE, .v = implementation->v})
        && ir_annot_set_bool(analysis->ir_context, &call->annots, N00BB_WRAP_FORWARD_OPTIONALS_KEY, true)
        && ir_annot_set_bool(analysis->ir_context, &call->annots, N00BB_WRAP_OPERATION_GUARD_KEY, true)
        && ir_annot_set(analysis->ir_context, &call->annots,
            (ir_annot_t){.key = N00BB_WRAPPED_CONSTRUCTOR_KEY, .kind = IR_ANNOT_INT, .i = {.mag = participant}});
    for (size_t p = 0; ok && p < function->n_params; p++) ok = ir_instr_operand_value(call, p == participant ? inner : function->params[p]);
    ir_value_t *result = ok ? call->dest : nullptr;
    result = n00bb_wrapper_forward_result(&context, result, signature, span);
    ok = result != nullptr;
    ir_instr_t *ret = ok ? ir_instr_add(context.block, IR_OP_RETURN) : nullptr;
    ok = ret && ir_instr_operand_value(ret, result);
    core_free(lower);
    return ok;
}

bool
n00bb_generate_wrapper_adapters(n00bb_link_analysis_t *analysis)
{
    if (!analysis->has_wrappers) return true;
    for (size_t u = 0; u < analysis->units.len; u++) {
        core_translation_unit_t *unit = analysis->units.data[u];
        ir_module_t *module = unit_module(tu_state(unit));
        for (size_t f = 0; module && f < ir_func_count(module); f++)
            if (!wrapper_adapter_body(analysis, unit, ir_func_at(module, f))) return false;
    }
    core_dict_t modules;
    core_dict_init(&modules, nullptr, nullptr);
    bool ok = true;
    for (size_t i = 0; ok && i < analysis->specializations.len; i++) {
        ir_func_t *function = analysis->specializations.data[i].instance;
        ir_module_t *module = function->owner;
        if (!core_dict_add(&modules, module, module)) continue;
        core_translation_unit_t *unit = n00bb_unit_for_function(analysis, function);
        for (size_t f = 0; ok && f < ir_func_count(module); f++)
            ok = unit && wrapper_adapter_body(analysis, unit, ir_func_at(module, f));
    }
    core_dict_free(&modules);
    return ok;
}

static void
wrapper_module_bodies(ir_module_t *module, core_dict_t *seen,
                        core_list_t(n00bb_ir_func_ptr_t) *functions)
{
    for (size_t f = 0; module && f < ir_func_count(module); f++) {
        ir_func_t *function = n00bb_cached_body(ir_func_at(module, f));
        if (function && function->n_blocks
            && (ir_annot_get(&function->annots, N00BB_WRAP_OPERATION_TYPE_KEY)
                || ir_annot_bool(&function->annots, N00BB_WRAP_RAW_BODY_KEY)
                || ir_annot_get(&function->annots, N00BB_WRAP_HANDLER_TYPE_KEY)
                || ir_annot_get(&function->annots, N00BB_WRAP_FINALIZER_KEY)
                || ir_annot_bool(&function->annots, N00BB_WRAP_FINALIZE_HOOK_KEY)
                || ir_annot_bool(&function->annots, N00BB_WRAP_ARGUMENTS_FUNCTION_KEY)
                || ir_annot_bool(&function->annots, N00BB_WRAP_OWNED_PARAMETERS_KEY))
            && core_dict_add(seen, function, function))
            core_list_push(*functions, function);
    }
}

void
n00bb_wrapper_bodies(n00bb_link_analysis_t *analysis,
                       core_list_t(n00bb_ir_func_ptr_t) *functions)
{
    core_dict_t seen;
    core_dict_init(&seen, nullptr, nullptr);
    for (size_t u = 0; u < analysis->units.len; u++) {
        core_translation_unit_t *unit = analysis->units.data[u];
        wrapper_module_bodies(unit_module(tu_state(unit)), &seen, functions);
        wrapper_module_bodies(interface_body_module(analysis, unit->module.identifier), &seen, functions);
    }
    for (size_t i = 0; i < analysis->specializations.len; i++)
        wrapper_module_bodies(analysis->specializations.data[i].instance->owner, &seen, functions);
    core_dict_free(&seen);
}

static bool
wrapper_allocates_using(ir_func_t *function)
{
    for (uint32_t b = 0; function && b < function->n_blocks; b++)
        for (uint32_t i = 0; i < function->blocks[b]->n_instrs; i++)
            if (function->blocks[b]->instrs[i]->op == IR_OP_ALLOC_USING) return true;
    return false;
}

ir_func_t *
n00bb_wrapper_instance(n00bb_link_analysis_t *analysis, ir_func_t *function, th_type *signature)
{
    function = function ? n00bb_cached_body(function) : nullptr;
    th_ctx *types = ir_ctx_types(analysis->ir_context);
    if (!function || (!ir_annot_get(&function->annots, N00BB_WRAP_OPERATION_TYPE_KEY)
            && !ir_annot_get(&function->annots, N00BB_WRAP_FINALIZER_KEY)
            && !ir_annot_bool(&function->annots, N00BB_WRAP_FINALIZE_HOOK_KEY)
            && !wrapper_allocates_using(function))
        || !signature || !th_is_closed(types, signature) || th_is_closed(types, function->type)) return function;
    for (size_t i = 0; i < analysis->specializations.len; i++) {
        n00bb_specialization_t *item = &analysis->specializations.data[i];
        if (item->generic == function && th_same_type(item->signature, signature)) return item->instance;
    }
    n00bb_specialization_t item = {0};
    core_buffer_t failure = {0};
    bool ok = n00bb_instantiate_function(analysis->ir_context, function, signature, &item, &failure);
    if (!ok) {
        core_translation_unit_t *unit = n00bb_unit_for_function(analysis, function);
        if (!failure.byte_len) {
            core_string_t source = th_print(types, function->type);
            core_string_t target = th_print(types, signature);
            core_buffer_printf(&failure, "could not bind wrapped operation signature %.*s to %.*s",
                (int)source.u8_bytes, source.data, (int)target.u8_bytes, target.data);
        }
        if (unit) n00bb_report(core_translation_unit_diagnostics(unit), unit,
            N00B_DIAG_WRAPPER_DECLARATION, n00bb_span_location(function->span),
            N00B_TEXT_WRAPPER_DETAIL, N00BB_ARGS(ARG_TEXT(core_buffer_string(&failure))));
    }
    core_buffer_release(&failure);
    if (!ok) return nullptr;
    core_list_push(analysis->specializations, item);
    core_list_push(analysis->specialization_requests,
        ((n00bb_specialization_request_t){function->owner, item.instance}));
    if (ir_annot_bool(&item.instance->annots, N00BB_WRAP_FINALIZE_HOOK_KEY)
        && !n00bb_specialize_wrapper_helpers(analysis, item.instance)) return nullptr;
    return item.instance;
}

bool
n00bb_wrapper_trait(void *context, th_ctx *types, th_type *receiver,
                    core_string_t trait, th_type *methods)
{
    n00bb_link_analysis_t *analysis = context;
    parse_sym_entry_t *symbol = n00bb_nominal_symbol(analysis, receiver, nullptr);
    const n00bb_wrap_declaration_t *wrapper = n00bb_wrap_declaration(symbol);
    if (!n00bb_wrap_function_handlers(wrapper) || th_named_nargs(th_resolve(receiver)) != 1) return false;
    const th_arg *argument = th_named_arg(th_resolve(receiver), 0);
    if (!argument || argument->kind != TH_ARG_TYPE) return false;
    methods = th_resolve(methods);
    bool nominal = th_kind_of(methods) == TH_TRAIT;
    size_t count = nominal ? th_trait_len(methods) : th_record_len(methods);
    if (!count || (nominal && th_trait_requirement_count(methods))
        || !th_env_implements(types, argument->type, trait)) return false;
    for (size_t i = 0; i < count; i++) {
        const th_member *method = nominal ? th_trait_method(methods, i) : th_record_member(methods, i);
        th_type *required = method ? th_resolve(method->type) : nullptr;
        if (!required || th_kind_of(required) != TH_FUNCTION || !th_func_nparams(required)
            || !th_match(th_func_param(required, 0)->type, receiver)) return false;
        ir_func_t *operation = n00bb_wrapper_operation(analysis, receiver, method->name, th_func_nparams(required));
        th_type *provided = operation ? th_type_clone_fresh(types, operation->type) : nullptr;
        if (!provided || !th_match(required, provided)) return false;
    }
    return true;
}
