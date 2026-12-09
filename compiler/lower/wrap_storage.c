#include "lower_internal.h"
#include "compiler_wrap.h"
#include "compiler_types.h"
#include "compiler_rewrite.h"
#include "compiler_effects.h"
#include "specialize.h"
#include "sequence_transfer.h"
#include "ir/analyses.h"
#include "ir/pass.h"
#include "ir/pdg_memory.h"

ir_func_t *
n00bb_storage_runtime(n00bb_link_analysis_t *analysis, core_string_t name)
{
    for (size_t u = 0; u < analysis->units.len; u++) {
        core_translation_unit_t *unit = analysis->units.data[u];
        if (!core_string_eq(unit->module.identifier,
                CORE_STRING_STATIC("sys.internal.storage_types"))) continue;
        parse_sym_entry_t *symbol = parse_symtab_lookup_in(module_scope(tu_state(unit)), name);
        ir_func_t *function = symbol ? n00bb_cached_body(link_ir_function_for_symbol(analysis, symbol)) : nullptr;
        return function;
    }
    return nullptr;
}

ir_value_t *
n00bb_storage_extract(ir_lower_context_t *context, ir_value_t *value,
                       core_string_t name, ir_span_t span)
{
    th_type *type = value ? th_record_lookup(th_resolve(value->type), name) : nullptr;
    ir_instr_t *extract = type ? ir_lower_emit_instruction(context, IR_OP_EXTRACT, span) : nullptr;
    return extract && ir_lower_set_temp_dest(context, extract, CORE_STRING_STATIC("__wrap_storage_"), type)
        && ir_instr_operand_value(extract, value) && ir_instr_operand_name(extract, name) ? extract->dest : nullptr;
}

static ir_value_t *
storage_nil(ir_lower_context_t *context, th_type *type, ir_span_t span)
{
    ir_instr_t *value = ir_lower_emit_instruction(context, th_option_item(th_resolve(type)) ? IR_OP_OPTION_NONE : IR_OP_NIL, span);
    return value && ir_lower_set_temp_dest(context, value, CORE_STRING_STATIC("__wrap_storage_nil_"), type)
        ? value->dest : nullptr;
}

static ir_value_t *
storage_number(ir_lower_context_t *context, th_type *type, uint64_t value, ir_span_t span)
{
    ir_instr_t *constant = ir_lower_emit_instruction(context, IR_OP_CONST, span);
    return constant && ir_lower_set_temp_dest(context, constant, CORE_STRING_STATIC("__wrap_storage_number_"), type)
        && ir_instr_operand_int(constant, value) ? constant->dest : nullptr;
}

static ir_value_t *
storage_call(ir_lower_context_t *context, ir_func_t *function, th_type *signature,
              ir_value_t *const *arguments, size_t count, ir_span_t span)
{
    ir_instr_t *call = function ? ir_lower_emit_instruction(context, IR_OP_CALL, span) : nullptr;
    bool ok = call && ir_lower_set_temp_dest(context, call, CORE_STRING_STATIC("__wrap_storage_call_"), th_func_ret(signature))
        && ir_instr_operand_value(call, ir_func_address(function->owner, function))
        && ir_instr_set_call_signature(call, signature);
    for (size_t i = 0; ok && i < count; i++) ok = arguments[i] && ir_instr_operand_value(call, arguments[i]);
    return ok ? call->dest : nullptr;
}

th_type *
n00bb_storage_binding(ir_value_t *policy)
{
    ir_annot_t *binding = policy ? ir_annot_get(&policy->annots, N00BB_WRAP_STORAGE_BINDING_KEY) : nullptr;
    if (binding && binding->kind == IR_ANNOT_TYPE) return binding->t;
    th_type *type = policy ? th_resolve(policy->type) : nullptr;
    return type && th_kind_of(type) == TH_RECORD && th_record_lookup(type, CORE_STRING_STATIC("wrapper")) ? type : nullptr;
}

const n00bb_wrap_declaration_t *
n00bb_storage_wrapper(n00bb_link_analysis_t *analysis, th_type *binding)
{
    th_type *witness = binding ? th_record_lookup(th_resolve(binding), CORE_STRING_STATIC("wrapper")) : nullptr;
    return witness ? n00bb_wrap_declaration(n00bb_nominal_symbol(
        analysis, th_ind_referent(th_option_item(witness)), nullptr)) : nullptr;
}

static bool
storage_bind_value(ir_lower_context_t *context, ir_value_t *value, th_type *binding)
{
    return value && binding && ir_annot_set(ir_module_ctx(context->module), &value->annots,
        (ir_annot_t){.key = N00BB_WRAP_STORAGE_BINDING_KEY, .kind = IR_ANNOT_TYPE, .t = binding});
}

static ir_value_t *
storage_pack(ir_lower_context_t *context, th_type *wrapped, ir_value_t *config,
             ir_value_t *outer, ir_value_t *domain, ir_value_t *receiver, ir_span_t span)
{
    th_ctx *types = ir_module_types(context->module);
    if (!outer) outer = storage_nil(context, th_nil(types), span);
    if (!config) config = storage_nil(context, th_nil(types), span);
    th_type *outer_binding = n00bb_storage_binding(outer);
    th_member members[] = {
        {.name = CORE_STRING_STATIC("inputs"), .type = config ? config->type : nullptr},
        {.name = CORE_STRING_STATIC("receiver"), .type = receiver ? receiver->type : nullptr},
        {.name = CORE_STRING_STATIC("domain"), .type = domain ? domain->type : nullptr},
        {.name = CORE_STRING_STATIC("outer"), .type = outer ? outer->type : nullptr},
    };
    th_member plan[] = {members[0], members[1], members[2],
        {.name = CORE_STRING_STATIC("outer"), .type = outer_binding ? outer_binding : outer ? outer->type : nullptr},
        {.name = CORE_STRING_STATIC("wrapper"), .type = th_option(types, th_ind(types, 0, wrapped))}};
    th_type *binding = config && receiver && domain && outer ? th_record(types, plan, 5) : nullptr;
    th_type *type = binding ? th_record(types, members, 4) : nullptr;
    ir_value_t *values[] = {config, receiver, domain, outer};
    ir_instr_t *aggregate = type ? ir_lower_emit_instruction(context, IR_OP_AGGREGATE, span) : nullptr;
    bool ok = aggregate && ir_lower_set_temp_dest(context, aggregate, CORE_STRING_STATIC("__wrap_storage_context_"), type);
    for (size_t i = 0; ok && i < th_record_len(type); i++) {
        const th_member *field = th_record_member(type, i);
        size_t p = 0;
        while (p < 4 && !core_string_eq(field->name, members[p].name)) p++;
        ok = p < 4 && ir_instr_operand_value(aggregate, values[p]);
    }
    return ok && storage_bind_value(context, aggregate->dest, binding) ? aggregate->dest : nullptr;
}

ir_value_t *
n00bb_storage_context(ir_lower_context_t *context, th_type *wrapped,
                       ir_value_t *config, ir_value_t *object, ir_span_t span)
{
    n00bb_lower_context_t *lower = context->user;
    n00bb_link_analysis_t *analysis = tu_state(lower->unit)->link_analysis;
    th_ctx *types = ir_module_types(context->module);
    th_type *nil = th_nil(types);
    ir_value_t *outer = lower->storage_context;
    if (!outer) outer = storage_nil(context, nil, span);
    if (!config) config = storage_nil(context, nil, span);
    ir_func_t *factory = n00bb_storage_runtime(analysis, CORE_STRING_STATIC("compiler_domain"));
    th_type *signature = th_func_with_error(types, th_name(types, CORE_STRING_STATIC("uint")), nil,
        nullptr, 0, nullptr, nullptr, 0);
    ir_value_t *domain = storage_call(context, factory, signature, nullptr, 0, span);
    return storage_pack(context, wrapped, config, outer, domain, object, span);
}

core_translation_unit_t *
n00bb_wrapper_root_unit(n00bb_link_analysis_t *analysis)
{
    for (size_t u = 0; u < analysis->units.len; u++) {
        n00bb_tu_state_t *state = tu_state(analysis->units.data[u]);
        core_translation_unit_t *root = state && state->link ? core_link_unit_root(state->link, 0) : nullptr;
        if (root && unit_module(tu_state(root))) return root;
    }
    return nullptr;
}

static th_type *
storage_type(th_ctx *types, const char *name, th_type *payload)
{
    core_buffer_t qualified = {0};
    core_buffer_printf(&qualified, "sys.internal.storage_types.%s", name);
    th_arg argument = {.kind = TH_ARG_TYPE, .type = payload};
    th_type *type = th_apply(types, core_buffer_string(&qualified), &argument, 1);
    core_buffer_release(&qualified);
    return type;
}

static th_type *
storage_signature(th_ctx *types, th_type *result, const th_param *parameters, size_t count)
{
    return th_func_with_error(types, result, th_nil(types), parameters, count, nullptr, nullptr, 0);
}

static ir_func_t *
storage_function(n00bb_link_analysis_t *analysis, ir_module_t *module,
                  core_string_t name, th_type *signature, th_type *wrapper, ir_span_t span)
{
    ir_func_t *function = ir_func_add(module, name, signature, IR_LINK_INTERNAL);
    if (!function || !ir_func_set_callable_contract(function, signature)
        || !ir_annot_set(analysis->ir_context, &function->annots,
            (ir_annot_t){.key = N00BB_WRAP_HANDLER_TYPE_KEY, .kind = IR_ANNOT_TYPE, .t = wrapper})) return nullptr;
    function->span = span;
    return n00bb_wrapper_parameters(function, signature, "arg") ? function : nullptr;
}

static bool
storage_finish(n00bb_link_analysis_t *analysis, ir_func_t *function,
                 ir_lower_context_t *context, ir_value_t *result)
{
    ir_instr_t *returned = result ? ir_instr_add(context->block, IR_OP_RETURN) : nullptr;
    if (!returned || !ir_instr_operand_value(returned, result)) return false;
    n00bb_typing_t typing = {0};
    bool ok = n00bb_infer_function(analysis, function, &typing)
        && n00bb_rewrite_function(analysis, function, &typing);
    n00bb_typing_free(&typing);
    return ok && n00bb_specialize_wrapper_helpers(analysis, function);
}

ir_lower_context_t
n00bb_wrapper_body(n00bb_link_analysis_t *analysis, core_translation_unit_t *unit,
               ir_func_t *function, n00bb_lower_context_t *lower)
{
    return (ir_lower_context_t){.module = function->owner, .function = function,
        .block = ir_block_add(function, CORE_STRING_STATIC("entry")), .user = lower,
        .diagnostics = attach_ir_diags(analysis->ir_context, nullptr, unit, nullptr), .reachable = true};
}

ir_func_t *
n00bb_storage_finalizer(ir_lower_context_t *context, th_type *type,
                        th_type **signature, ir_span_t span)
{
    n00bb_lower_context_t *lower = context->user;
    n00bb_link_analysis_t *analysis = tu_state(lower->unit)->link_analysis;
    th_env_method_t method = {0};
    ir_module_t *owner = nullptr;
    if (n00bb_type_finalizer(lower->unit, type, &method)) {
        *signature = method.signature;
        return n00bb_record_field_method(context, &method, &owner);
    }
    core_translation_unit_t *unit = n00bb_wrapper_root_unit(analysis);
    ir_module_t *module = unit ? unit_module(tu_state(unit)) : nullptr;
    if (!module) return nullptr;
    th_ctx *types = ir_module_types(module);
    th_param parameter = {.mode = TH_CONSUME, .type = th_ind(types, 0, type)};
    *signature = storage_signature(types, th_nil(types), &parameter, 1);
    core_buffer_t name = {0};
    core_buffer_printf(&name, "$storage_default_finalize_%016llx",
        (unsigned long long)th_hash(types, *signature));
    ir_func_t *function = ir_func_find(module, core_buffer_string(&name));
    if (!function) {
        function = storage_function(analysis, module,
            core_buffer_string(&name), *signature, type, span);
        n00bb_lower_context_t *helper = n00bb_solved_lower_new(analysis, analysis->grammar, unit);
        ir_lower_context_t body = function && helper
            ? n00bb_wrapper_body(analysis, unit, function, helper)
            : (ir_lower_context_t){0};
        ir_value_t *nil = body.block ? storage_nil(&body, th_nil(types), span) : nullptr;
        if (!nil || !storage_finish(analysis, function, &body, nil)) function = nullptr;
        core_free(helper);
    }
    core_buffer_release(&name);
    return function;
}

static ir_func_t *
storage_operation(n00bb_link_analysis_t *analysis, ir_module_t *module,
                  th_type *context_type, th_type *binding, th_type *public_signature,
                  ir_func_t *target, n00bb_storage_target_t kind, bool wrapped_constructor,
                  ir_span_t span)
{
    core_translation_unit_t *unit = unit_for_ir_module(analysis, module);
    if (!unit) unit = n00bb_wrapper_root_unit(analysis);
    th_ctx *types = ir_module_types(module);
    th_type *witness = th_record_lookup(th_resolve(binding), CORE_STRING_STATIC("wrapper"));
    th_type *wrapped = witness ? th_ind_referent(th_option_item(witness)) : nullptr;
    if (!unit || !wrapped || !target) return nullptr;
    th_type *base = wrapped;
    while (n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, base, nullptr)))
        base = th_named_arg(th_resolve(base), 0)->type;
    bool constructing = wrapped_constructor && kind == N00BB_STORAGE_INITIALIZE
        && th_same_type(th_func_param(th_resolve(public_signature), 0)->type, base);
    bool site = false;
    for (th_type *node = binding; node && th_kind_of(th_resolve(node)) == TH_RECORD;
            node = th_record_lookup(th_resolve(node), CORE_STRING_STATIC("outer"))) {
        const n00bb_wrap_declaration_t *policy = n00bb_storage_wrapper(analysis, node);
        for (size_t c = 0; policy && c < policy->clause_count; c++)
            site |= policy->clauses[c].storage == kind && (n00bb_wrap_mentions(policy->clauses[c].body, CORE_STRING_STATIC("site"))
                || n00bb_wrap_mentions(policy->clauses[c].guard, CORE_STRING_STATIC("site")));
    }
    uint64_t identity[] = {core_string_hash(ir_module_name(target->owner)), core_string_hash(target->name),
        th_hash(types, target->type), th_hash(types, binding), th_hash(types, public_signature),
        th_hash(types, context_type), constructing, site ? core_string_hash(ir_file_path(module, span.file)) : 0,
        site ? span.start_byte : 0, site ? span.end_byte : 0};
    uint64_t key = core_xxh3_64bits_raw(identity, sizeof(identity));
    size_t count = th_func_nparams(public_signature);
    core_list_t(th_param) parameters = core_list_new(th_param);
    for (size_t p = 0; p < count; p++) core_list_push(parameters, *th_func_param(public_signature, p));
    core_list_push(parameters, ((th_param){.mode = TH_IN, .type = context_type}));
    th_type *operation_signature = th_func_with_error(types, th_func_ret(public_signature),
        th_func_error(public_signature), parameters.data, parameters.len, nullptr, nullptr, 0);
    core_buffer_t name = {0};
    if (kind == N00BB_STORAGE_INITIALIZE) core_buffer_printf(&name, "$storage_operation_%016llx", (unsigned long long)key);
    else core_buffer_printf(&name, "$storage_operation_%zu", ir_func_count(module));
    ir_func_t *continuation = ir_func_find(module, core_buffer_string(&name));
    bool prepared = continuation != nullptr;
    if (!continuation) continuation = storage_function(analysis, module, core_buffer_string(&name), operation_signature, wrapped, span);
    core_buffer_release(&name);
    n00bb_lower_context_t *lower = n00bb_solved_lower_new(analysis, analysis->grammar, unit);
    ir_lower_context_t body = {0};
    ir_value_t *result = nullptr;
    bool ok = continuation && th_same_type(continuation->type, operation_signature);
    if (ok && !prepared) {
        body = n00bb_wrapper_body(analysis, unit, continuation, lower);
        bool target_context = ir_annot_get(&target->annots, N00BB_WRAP_STORAGE_CONTEXT_KEY) != nullptr;
        result = storage_call(&body, target, target_context ? target->type : public_signature,
            continuation->params, count + (target_context ? 1 : 0), span);
        ok = storage_finish(analysis, continuation, &body, result);
    }
    th_type *node = binding;
    for (size_t layer = 0; ok && th_kind_of(th_resolve(node)) == TH_RECORD; layer++) {
        th_type *owner_ref = th_record_lookup(th_resolve(node), CORE_STRING_STATIC("wrapper"));
        th_type *owner = owner_ref ? th_ind_referent(th_option_item(owner_ref)) : nullptr;
        parse_sym_entry_t *symbol = owner ? n00bb_nominal_symbol(analysis, owner, nullptr) : nullptr;
        const n00bb_wrap_declaration_t *wrapper = n00bb_wrap_declaration(symbol);
        if (!wrapper) { ok = false; break; }
        bool participates = false;
        for (size_t c = 0; c < wrapper->clause_count; c++)
            participates |= wrapper->clauses[c].storage == kind
                && (constructing || !n00bb_wrap_constructor(&wrapper->clauses[c]));
        if (!participates) {
            node = th_record_lookup(th_resolve(node), CORE_STRING_STATIC("outer"));
            continue;
        }
        th_type *forward_signature = public_signature;
        if (constructing) {
            parameters.data[0] = *th_func_param(th_resolve(continuation->type), 0);
            forward_signature = th_func_with_error(types, th_func_ret(public_signature), th_func_error(public_signature),
                parameters.data, count, nullptr, nullptr, 0);
            parameters.data[0].type = owner;
            operation_signature = th_func_with_error(types, th_func_ret(public_signature), th_func_error(public_signature),
                parameters.data, parameters.len, nullptr, nullptr, 0);
        }
        if (kind == N00BB_STORAGE_INITIALIZE) core_buffer_printf(&name, "$storage_layer_%016llx_%zu", (unsigned long long)key, layer);
        else core_buffer_printf(&name, "$storage_layer_%zu", ir_func_count(module));
        ir_func_t *operation = ir_func_find(module, core_buffer_string(&name));
        if (operation) {
            core_buffer_release(&name);
            ok = th_same_type(operation->type, operation_signature);
            if (ir_annot_get(&operation->annots, N00BB_WRAP_SELECTED_CLAUSE_KEY)) continuation = operation;
            node = th_record_lookup(th_resolve(node), CORE_STRING_STATIC("outer"));
            continue;
        }
        operation = storage_function(analysis, module, core_buffer_string(&name), operation_signature, owner, span);
        core_buffer_release(&name);
        ok = operation
            && ir_annot_set(analysis->ir_context, &operation->annots,
                (ir_annot_t){.key = N00BB_WRAP_OPERATION_TYPE_KEY, .kind = IR_ANNOT_TYPE, .t = owner})
            && ir_annot_set(analysis->ir_context, &operation->annots,
                (ir_annot_t){.key = N00BB_WRAP_STORAGE_KIND_KEY, .kind = IR_ANNOT_INT, .i = {.mag = kind}})
            && ir_annot_set(analysis->ir_context, &operation->annots,
                (ir_annot_t){.key = N00BB_WRAP_STORAGE_LAYER_KEY, .kind = IR_ANNOT_INT, .i = {.mag = layer}})
            && ir_annot_set(analysis->ir_context, &operation->annots,
                (ir_annot_t){.key = N00BB_WRAP_OPERATION_TARGET_KEY, .kind = IR_ANNOT_VALUE, .v = ir_func_address(target->owner, target)})
            && ir_annot_set(analysis->ir_context, &operation->annots,
                (ir_annot_t){.key = N00BB_WRAP_CALL_TARGET_KEY, .kind = IR_ANNOT_VALUE, .v = ir_func_address(target->owner, target)})
            && ir_annot_set(analysis->ir_context, &operation->annots,
                (ir_annot_t){.key = N00BB_WRAP_CALL_SIGNATURE_KEY, .kind = IR_ANNOT_TYPE, .t = forward_signature})
            && ir_annot_set(analysis->ir_context, &operation->annots,
                (ir_annot_t){.key = N00BB_WRAP_PARTICIPANT_KEY, .kind = IR_ANNOT_INT, .i = {.mag = count}})
            && ir_annot_set(analysis->ir_context, &operation->annots,
                (ir_annot_t){.key = N00BB_WRAP_BOUND_TARGET_KEY, .kind = IR_ANNOT_VALUE, .v = ir_func_address(continuation->owner, continuation)});
        body = n00bb_wrapper_body(analysis, unit, operation, lower);
        ir_value_t **arguments = core_alloc_array(ir_value_t *, count + 1);
        for (size_t p = 0; p <= count; p++) arguments[p] = operation->params[p];
        if (constructing)
            arguments[0] = n00bb_wrapper_receiver(&body, arguments[0], th_func_param(th_resolve(continuation->type), 0)->type, span);
        result = storage_call(&body, continuation, continuation->type, arguments, count + 1, span);
        core_free(arguments);
        ok = ok && storage_finish(analysis, operation, &body, result);
        bool needs_summary = false;
        for (size_t c = 0; c < wrapper->clause_count; c++)
            if (wrapper->clauses[c].storage == kind)
                for (n00bb_query_t q = N00BB_QUERY_MAY_EFFECT; q <= N00BB_QUERY_MAY_LEND; q++)
                    needs_summary |= n00bb_wrap_mentions(wrapper->clauses[c].predicate, n00bb_query_word(q));
        ir_summaries_t *summaries = ok && needs_summary ? n00bb_wrapper_stage_summaries(analysis, nullptr, operation) : nullptr;
        if (needs_summary && !summaries) ok = false;
        const n00bb_wrap_clause_t *selected = nullptr;
        for (size_t c = 0; ok && c < wrapper->clause_count; c++) {
            const n00bb_wrap_clause_t *clause = &wrapper->clauses[c];
            if (clause->storage != kind) continue;
            bool matches = false;
            ok = n00bb_call_clause_matches(analysis, wrapper, clause, operation, forward_signature,
                th_named_arg(th_resolve(owner), 0)->type, summaries, nullptr, &matches);
            if (!ok || !matches) continue;
            if (selected) {
                core_translation_unit_t *definition = unit_for_symbol(analysis->grammar, &analysis->units, wrapper->symbol);
                ok = n00bb_wrap_error(definition, clause->node, false,
                    CORE_STRING_STATIC("multiple wrapper clauses match this storage operation; clause order does not choose one"));
            }
            selected = clause;
        }
        ir_summaries_free(summaries);
        for (size_t c = 0; ok && constructing && !selected && c < wrapper->clause_count; c++)
            if (n00bb_wrap_constructor(&wrapper->clauses[c])) {
                core_translation_unit_t *definition = unit_for_symbol(analysis->grammar, &analysis->units, wrapper->symbol);
                ok = n00bb_wrap_error(definition, wrapper->clauses[c].node, false,
                    CORE_STRING_STATIC("wrapper constructor does not match the selected inner constructor"));
            }
        if (ok && selected) {
            ok = n00bb_emit_call_interceptor(analysis, operation, wrapper, selected, continuation);
            if (ok) continuation = operation;
        } else if (ok) {
            ok = ir_annot_set_bool(analysis->ir_context, &operation->annots,
                N00BB_WRAP_CALLS_WOVEN_KEY, true)
                && ir_annot_set(analysis->ir_context, &operation->annots,
                    (ir_annot_t){.key = N00BB_WRAP_EVIDENCE_KEY, .kind = IR_ANNOT_STR,
                        .s = CORE_STRING_STATIC("    storage operation: excluded\n")});
        }
        node = th_record_lookup(th_resolve(node), CORE_STRING_STATIC("outer"));
    }
    core_free(lower);
    core_list_free(parameters);
    return ok ? continuation : nullptr;
}

static bool
storage_has_target(n00bb_link_analysis_t *analysis, th_type *context, n00bb_storage_target_t kind)
{
    for (; context && th_kind_of(th_resolve(context)) == TH_RECORD;
            context = th_record_lookup(th_resolve(context), CORE_STRING_STATIC("outer"))) {
        const n00bb_wrap_declaration_t *wrapper = n00bb_storage_wrapper(analysis, context);
        for (size_t c = 0; wrapper && c < wrapper->clause_count; c++)
            if (wrapper->clauses[c].storage == kind) return true;
    }
    return false;
}

bool
n00bb_storage_allocation_handlers(n00bb_link_analysis_t *analysis, ir_value_t *policy)
{
    th_type *binding = n00bb_storage_binding(policy);
    return storage_has_target(analysis, binding, N00BB_STORAGE_ALLOCATE)
        || storage_has_target(analysis, binding, N00BB_STORAGE_RELEASE)
        || storage_has_target(analysis, binding, N00BB_STORAGE_FINALIZE);
}

static ir_value_t *
storage_callback(ir_lower_context_t *body, ir_func_t *bridge, th_type *handler_type,
                  th_type *signature, ir_span_t span)
{
    ir_value_t *reference = ir_func_reference(bridge->owner, bridge);
    ir_instr_t *retained = reference ? ir_lower_emit_instruction(body, IR_OP_RETAIN_REF, span) : nullptr;
    ir_instr_t *callback = nullptr;
    if (retained && ir_lower_set_temp_dest(body, retained, CORE_STRING_STATIC("__wrap_storage_reference_"), reference->type)
        && ir_instr_operand_value(retained, reference))
        callback = ir_lower_emit_instruction(body, IR_OP_CALLBACK_CREATE, span);
    return callback && ir_lower_set_temp_dest(body, callback, CORE_STRING_STATIC("__wrap_storage_callback_"), handler_type)
        && ir_instr_set_callback_contract(callback, signature, signature, nullptr)
        && ir_instr_operand_value(callback, retained->dest) ? callback->dest : nullptr;
}

static ir_func_t *
storage_finalizer_bridge(n00bb_link_analysis_t *analysis, ir_module_t *module,
                          th_type *payload, th_type *policy, th_type *binding, th_type *wrapped,
                          th_type *native_signature, ir_span_t span)
{
    core_translation_unit_t *unit = unit_for_ir_module(analysis, module);
    n00bb_lower_context_t *lower = n00bb_solved_lower_new(analysis, analysis->grammar, unit);
    core_buffer_t name = {0};
    core_buffer_printf(&name, "$storage_finalize_%zu", ir_func_count(module));
    ir_func_t *bridge = storage_function(analysis, module, core_buffer_string(&name), native_signature, wrapped, span);
    core_buffer_release(&name);
    bool ok = bridge && ir_annot_set_bool(analysis->ir_context, &bridge->annots, N00BB_WRAP_FINALIZE_HOOK_KEY, true)
        && ir_annot_set_bool(analysis->ir_context, &bridge->annots, N00BB_WRAP_CALLBACK_KEY, true);
    if (!ok) { core_free(lower); return nullptr; }
    ir_lower_context_t body = n00bb_wrapper_body(analysis, unit, bridge, lower);
    th_ctx *types = ir_module_types(module);
    th_type *payload_ref = th_ind(types, 0, payload);
    th_type *payload_witness = th_option(types, payload_ref);
    th_type *policy_witness = th_option(types, th_ind(types, 0, policy));
    th_param policy_parameters[] = {{.mode = TH_IN, .type = payload_witness},
        {.mode = TH_IN, .type = policy_witness}, *th_func_param(native_signature, 2)};
    ir_value_t *policy_arguments[] = {storage_nil(&body, payload_witness, span),
        storage_nil(&body, policy_witness, span), bridge->params[2]};
    ir_value_t *context = storage_call(&body, n00bb_storage_runtime(analysis, CORE_STRING_STATIC("compiler_finalizer_policy")),
        storage_signature(types, policy, policy_parameters, 3), policy_arguments, 3, span);
    th_type *target_signature = nullptr;
    ir_func_t *target = n00bb_storage_finalizer(&body, payload, &target_signature, span);
    target = target ? n00bb_cached_body(target) : nullptr;
    th_param receiver = {.mode = TH_CONSUME, .type = payload_ref};
    th_type *signature = storage_signature(types, th_nil(types), &receiver, 1);
    ir_func_t *operation = target ? storage_operation(analysis, module, policy, binding, signature,
        target, N00BB_STORAGE_FINALIZE, false, span) : nullptr;
    ir_instr_t *object = ir_lower_emit_instruction(&body, IR_OP_NOMINAL_CAST, span);
    ir_local_t *local = ir_local_add(bridge, CORE_STRING_STATIC("__wrap_finalized_object"), payload);
    ok = context && operation && object && local
        && ir_lower_set_temp_dest(&body, object, CORE_STRING_STATIC("__wrap_finalized_"), payload)
        && ir_instr_operand_value(object, bridge->params[0])
        && n00bb_emit_local_assign(&body, local, object->dest, true, span);
    ir_instr_t *address = ok ? ir_lower_emit_instruction(&body, IR_OP_ADDRESS_OF, span) : nullptr;
    ok = address && ir_lower_set_temp_dest(&body, address, CORE_STRING_STATIC("__wrap_finalizer_receiver_"), payload_ref)
        && ir_instr_operand_local(address, local);
    ir_value_t *arguments[] = {ok ? address->dest : nullptr, context};
    ir_value_t *result = ok ? storage_call(&body, operation, operation->type, arguments, 2, span) : nullptr;
    ok = result && storage_finish(analysis, bridge, &body, result);
    core_free(lower);
    return ok ? bridge : nullptr;
}

static ir_value_t *
storage_release_context(n00bb_link_analysis_t *analysis, ir_lower_context_t *body,
                        ir_value_t *policy, ir_span_t span)
{
    th_type *binding = n00bb_storage_binding(policy);
    const n00bb_wrap_declaration_t *wrapper = n00bb_storage_wrapper(analysis, binding);
    if (!wrapper) return policy;
    th_type *witness = th_record_lookup(th_resolve(binding), CORE_STRING_STATIC("wrapper"));
    th_type *wrapped = th_ind_referent(th_option_item(witness));
    th_ctx *types = ir_module_types(body->module);
    th_type *fields = th_fields_record(types, wrapped);
    ir_value_t *receiver = n00bb_storage_extract(body, policy, CORE_STRING_STATIC("receiver"), span);
    core_list_t(th_member) members = core_list_new(th_member);
    core_list_t(n00bb_ir_value_ptr_t) values = core_list_new(n00bb_ir_value_ptr_t);
    bool ok = fields && receiver;
    for (size_t f = 0; ok && f < th_record_len(th_resolve(fields)); f++) {
        const th_member *field = th_record_member(th_resolve(fields), f);
        if (core_string_starts_with(field->name, CORE_STRING_STATIC("__wrap_"))) continue;
        bool used = false;
        for (size_t c = 0; c < wrapper->clause_count; c++)
            if (wrapper->clauses[c].storage == N00BB_STORAGE_RELEASE
                || wrapper->clauses[c].storage == N00BB_STORAGE_FINALIZE)
                used |= n00bb_wrap_mentions(wrapper->clauses[c].body, field->name)
                    || n00bb_wrap_mentions(wrapper->clauses[c].guard, field->name);
        if (!used) continue;
        ir_value_t *place = n00bb_field_storage(body, receiver, field->name, field->type, span);
        ir_value_t *value = place ? n00bb_emit_indirect_read(body, place, field->type, span) : nullptr;
        ok = value != nullptr;
        core_list_push(members, ((th_member){.name = field->name, .type = field->type}));
        core_list_push(values, value);
    }
    th_type *record = ok ? th_record(types, members.data, members.len) : nullptr;
    ir_instr_t *capture = record ? ir_lower_emit_instruction(body, IR_OP_AGGREGATE, span) : nullptr;
    ok = capture && ir_lower_set_temp_dest(body, capture, CORE_STRING_STATIC("__wrap_release_fields_"), record);
    for (size_t i = 0; ok && i < th_record_len(record); i++)
        for (size_t f = 0; ok && f < members.len; f++)
            if (core_string_eq(th_record_member(record, i)->name, members.data[f].name))
                ok = ir_instr_operand_value(capture, values.data[f]);
    ir_value_t *outer = ok ? n00bb_storage_extract(body, policy, CORE_STRING_STATIC("outer"), span) : nullptr;
    if (outer) storage_bind_value(body, outer, th_record_lookup(th_resolve(binding), CORE_STRING_STATIC("outer")));
    outer = outer ? storage_release_context(analysis, body, outer, span) : nullptr;
    ir_value_t *domain = ok ? n00bb_storage_extract(body, policy, CORE_STRING_STATIC("domain"), span) : nullptr;
    ir_value_t *result = outer && domain
        ? storage_pack(body, wrapped, nullptr, outer, domain, capture->dest, span) : nullptr;
    core_list_free(members);
    core_list_free(values);
    return result;
}

static ir_value_t *
storage_capture_release(n00bb_link_analysis_t *analysis, ir_lower_context_t *insertion,
                        ir_module_t *module, th_type *payload, ir_value_t *request,
                        ir_value_t *block, ir_value_t *policy, bool capture_finalizer, ir_span_t span)
{
    th_ctx *types = ir_module_types(module);
    th_type *binding = n00bb_storage_binding(policy);
    bool finalizing = capture_finalizer && storage_has_target(analysis, binding, N00BB_STORAGE_FINALIZE)
        && n00bb_object_type(types, payload);
    if (!finalizing && !storage_has_target(analysis, binding, N00BB_STORAGE_RELEASE)) return block;
    policy = storage_release_context(analysis, insertion, policy, span);
    if (!policy) return nullptr;
    binding = n00bb_storage_binding(policy);
    th_type *nil = th_nil(types);
    th_type *number = th_name(types, CORE_STRING_STATIC("uint"));
    th_type *byte_ref = th_ind(types, 0, th_name(types, CORE_STRING_STATIC("byte")));
    th_type *context_ref = th_option(types, byte_ref);
    th_type *allocation = storage_type(types, "Allocation", payload);
    th_param release_parameter = {.mode = TH_CONSUME, .type = allocation};
    th_type *release_signature = storage_signature(types, nil, &release_parameter, 1);
    ir_func_t *release = storage_operation(analysis, module, policy->type, binding, release_signature,
        n00bb_storage_runtime(analysis, CORE_STRING_STATIC("release")), N00BB_STORAGE_RELEASE, false, span);
    if (!release) return nullptr;
    th_type *witness = th_record_lookup(th_resolve(binding), CORE_STRING_STATIC("wrapper"));
    th_type *wrapped = witness ? th_ind_referent(th_option_item(witness)) : nullptr;
    th_param native_parameters[] = {{.mode = TH_IN, .type = byte_ref},
        {.mode = TH_IN, .type = number}, {.mode = TH_IN, .type = context_ref}};
    th_type *native_signature = storage_signature(types, nil, native_parameters, 3);
    core_buffer_t name = {0};
    core_buffer_printf(&name, "$storage_release_%zu", ir_func_count(module));
    ir_func_t *bridge = storage_function(analysis, module, core_buffer_string(&name), native_signature, wrapped, span);
    core_buffer_release(&name);
    if (!bridge || !ir_annot_set_bool(analysis->ir_context, &bridge->annots, N00BB_WRAP_FINALIZE_HOOK_KEY, true)
        || !ir_annot_set_bool(analysis->ir_context, &bridge->annots, N00BB_WRAP_CALLBACK_KEY, true)) return nullptr;
    core_translation_unit_t *unit = unit_for_ir_module(analysis, module);
    n00bb_lower_context_t *lower = n00bb_solved_lower_new(analysis, analysis->grammar, unit);
    ir_lower_context_t body = n00bb_wrapper_body(analysis, unit, bridge, lower);
    th_type *payload_witness = th_option(types, th_ind(types, 0, payload));
    th_type *policy_witness = th_option(types, th_ind(types, 0, policy->type));
    th_arg boolean = {.kind = TH_ARG_TYPE, .type = th_name(types, CORE_STRING_STATIC("bool"))};
    th_type *claim_type = th_ind(types, 0, th_apply(types, CORE_STRING_STATIC("Atomic"), &boolean, 1));
    th_member members[] = {{.name = CORE_STRING_STATIC("allocation"), .type = allocation},
        {.name = CORE_STRING_STATIC("policy"), .type = policy->type},
        {.name = CORE_STRING_STATIC("claim"), .type = claim_type}};
    th_type *description_type = th_record_sorted(types, members, 3);
    th_param description_parameters[] = {{.mode = TH_IN, .type = payload_witness},
        {.mode = TH_IN, .type = policy_witness}, native_parameters[0], native_parameters[1], native_parameters[2]};
    ir_value_t *description_arguments[] = {storage_nil(&body, payload_witness, span),
        storage_nil(&body, policy_witness, span), bridge->params[0], bridge->params[1], bridge->params[2]};
    ir_value_t *description = storage_call(&body,
        n00bb_storage_runtime(analysis, CORE_STRING_STATIC("compiler_release_description")),
        storage_signature(types, description_type, description_parameters, 5), description_arguments, 5, span);
    ir_value_t *claim = n00bb_storage_extract(&body, description, CORE_STRING_STATIC("claim"), span);
    ir_value_t *release_arguments[] = {
        n00bb_storage_extract(&body, description, CORE_STRING_STATIC("allocation"), span),
        n00bb_storage_extract(&body, description, CORE_STRING_STATIC("policy"), span)};
    ir_value_t *released = storage_call(&body, release, release->type, release_arguments, 2, span);
    th_param claim_parameter = {.mode = TH_IN, .type = claim_type};
    ir_value_t *result = released ? storage_call(&body,
        n00bb_storage_runtime(analysis, CORE_STRING_STATIC("compiler_release_complete")),
        storage_signature(types, nil, &claim_parameter, 1), &claim, 1, span) : nullptr;
    bool ok = storage_finish(analysis, bridge, &body, result);
    core_free(lower);
    if (!ok) return nullptr;
    th_type *handler_type = th_name(types, CORE_STRING_STATIC("sys.internal.gc.core.Storage_Release"));
    ir_span_t call_span = insertion->function->span;
    ir_value_t *callback = storage_callback(insertion, bridge, handler_type, native_signature, call_span);
    th_type *finalizer_type = th_option(types, handler_type);
    ir_value_t *finalizer = nullptr;
    if (finalizing) {
        ir_func_t *finalizer_bridge = storage_finalizer_bridge(analysis, module, payload,
            policy->type, binding, wrapped, native_signature, span);
        ir_value_t *handler = finalizer_bridge ? storage_callback(insertion, finalizer_bridge,
            handler_type, native_signature, call_span) : nullptr;
        ir_instr_t *some = handler ? ir_lower_emit_instruction(insertion, IR_OP_OPTION_SOME, call_span) : nullptr;
        if (some && ir_lower_set_temp_dest(insertion, some, CORE_STRING_STATIC("__wrap_storage_finalizer_"), finalizer_type)
            && ir_instr_operand_value(some, handler)) finalizer = some->dest;
    } else finalizer = storage_nil(insertion, finalizer_type, call_span);
    th_param capture_parameters[] = {{.mode = TH_IN, .type = request->type},
        {.mode = TH_CONSUME, .type = block->type}, {.mode = TH_IN, .type = policy->type},
        {.mode = TH_IN, .type = handler_type}, {.mode = TH_IN, .type = finalizer_type}};
    ir_value_t *capture_arguments[] = {request, block, policy, callback, finalizer};
    return callback && finalizer ? storage_call(insertion,
        n00bb_storage_runtime(analysis, CORE_STRING_STATIC("compiler_capture_release")),
        storage_signature(types, block->type, capture_parameters, 5), capture_arguments, 5, call_span) : nullptr;
}

static bool
storage_lifecycle(n00bb_link_analysis_t *analysis, ir_instr_t *call, ir_value_t *policy,
                  n00bb_storage_target_t kind, th_type *signature)
{
    if (!policy || !storage_has_target(analysis, n00bb_storage_binding(policy), kind)) return true;
    ir_func_t *target = n00bb_direct_call_target(call);
    bool context = target && ir_annot_get(&target->annots, N00BB_WRAP_STORAGE_CONTEXT_KEY);
    core_translation_unit_t *unit = n00bb_wrapper_root_unit(analysis);
    ir_module_t *module = unit ? unit_module(tu_state(unit)) : nullptr;
    if (!module) return false;
    ir_span_t span = call->span;
    span.file = ir_file_add(module, ir_file_path(call->block->owner->owner, span.file));
    ir_func_t *operation = storage_operation(analysis, module,
        policy->type, n00bb_storage_binding(policy), signature, target, kind,
        ir_annot_get(&call->annots, N00BB_WRAPPED_CONSTRUCTOR_KEY) != nullptr, span);
    if (!operation) return false;
    if (kind == N00BB_STORAGE_INITIALIZE) {
        th_type *receiver_type = th_func_param(th_resolve(operation->type), 0)->type;
        if (th_mode_by_reference(th_func_param(th_resolve(operation->type), 0)->mode))
            receiver_type = th_ind(ir_module_types(module), 0, receiver_type);
        ir_value_t *receiver = ir_operand_value(&call->operands[1]);
        if (!th_same_type(receiver->type, receiver_type)) {
            ir_lower_context_t insertion = {.module = call->block->owner->owner, .function = call->block->owner, .block = call->block};
            ir_instr_t *cast = ir_instr_insert(call->block, IR_OP_NOMINAL_CAST, call->index);
            if (!cast || !ir_lower_set_temp_dest(&insertion, cast, CORE_STRING_STATIC("__wrap_constructing_"), receiver_type)
                || !ir_instr_operand_value(cast, receiver)) return false;
            call->operands[1] = (ir_operand_t){.kind = IR_OPD_VALUE, .value = cast->dest};
        }
    }
    call->operands[0] = (ir_operand_t){.kind = IR_OPD_VALUE,
        .value = ir_func_address(operation->owner, operation)};
    bool ok = (context || ir_instr_operand_value(call, policy))
        && ir_instr_set_call_signature(call, operation->type);
    ir_instr_uses_changed(call);
    return ok;
}

bool
n00bb_storage_finalize_call(ir_lower_context_t *body, ir_instr_t *call, ir_value_t *object)
{
    n00bb_lower_context_t *lower = body->user;
    n00bb_link_analysis_t *analysis = tu_state(lower->unit)->link_analysis;
    th_type *type = object ? th_resolve(object->type) : nullptr;
    bool selected = false;
    for (; type; ) {
        const n00bb_wrap_declaration_t *wrapper = n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, type, nullptr));
        if (!wrapper) break;
        for (size_t c = 0; c < wrapper->clause_count; c++)
            selected |= wrapper->clauses[c].storage == N00BB_STORAGE_FINALIZE;
        const th_arg *inner = th_named_arg(type, 0);
        type = inner ? th_resolve(inner->type) : nullptr;
    }
    if (!selected) return true;
    ir_value_t *policy = n00bb_storage_retained_at(analysis, body, object, call->span);
    if (!policy) return false;
    while (call->index + 1 < body->block->n_instrs)
        if (!ir_instr_move(body->block->instrs[call->index + 1], body->block, call->index)) return false;
    return storage_lifecycle(analysis, call, policy, N00BB_STORAGE_FINALIZE, ir_instr_call_signature(call));
}

static bool
storage_bind(n00bb_link_analysis_t *analysis, ir_instr_t *allocation)
{
    ir_annot_t *payload_annotation = ir_annot_get(&allocation->annots, N00BB_WRAP_STORAGE_PAYLOAD_KEY);
    bool copying = allocation->op == IR_OP_ARRAY_COPY_USING;
    bool array = copying || allocation->op == IR_OP_ARRAY_NEW_USING;
    bool capture_finalizer = ir_annot_bool(&allocation->annots, N00BB_WRAP_STORAGE_FINALIZER_KEY);
    uint32_t context_operand = array ? allocation->n_operands - 1 : 1;
    ir_value_t *policy = allocation->n_operands > context_operand
        ? ir_operand_value(&allocation->operands[context_operand]) : nullptr;
    th_ctx *types = ir_ctx_types(analysis->ir_context);
    th_type *payload = payload_annotation && payload_annotation->kind == IR_ANNOT_TYPE ? payload_annotation->t : nullptr;
    if (!payload || !policy || !th_is_closed(types, payload) || !th_is_closed(types, policy->type)) return true;
    core_translation_unit_t *unit = n00bb_wrapper_root_unit(analysis);
    ir_module_t *module = unit ? unit_module(tu_state(unit)) : nullptr;
    if (!module) return false;
    th_type *context_type = th_resolve(policy->type);
    th_type *binding = n00bb_storage_binding(policy);
    th_type *witness = binding ? th_record_lookup(th_resolve(binding), CORE_STRING_STATIC("wrapper")) : nullptr;
    th_type *wrapped = witness ? th_ind_referent(th_option_item(witness)) : nullptr;
    if (!wrapped) return false;
    ir_span_t span = allocation->span;
    span.file = ir_file_add(module, ir_file_path(allocation->block->owner->owner, span.file));
    th_type *request_type = storage_type(types, "Request", payload);
    th_type *block_type = storage_type(types, "Block", payload);
    th_type *number = th_name(types, CORE_STRING_STATIC("uint"));
    th_type *boolean = th_name(types, CORE_STRING_STATIC("bool"));
    th_param request_parameter = {.mode = TH_IN, .type = request_type};
    th_type *public_signature = storage_signature(types, block_type, &request_parameter, 1);
    ir_func_t *continuation = storage_operation(analysis, module, context_type, binding, public_signature,
        n00bb_storage_runtime(analysis, CORE_STRING_STATIC("allocate")), N00BB_STORAGE_ALLOCATE, false, span);
    ir_func_t *commit = n00bb_storage_runtime(analysis, CORE_STRING_STATIC("compiler_commit"));
    if (!continuation || !commit) return false;
    n00bb_lower_context_t *lower = n00bb_solved_lower_new(analysis, analysis->grammar, unit);
    ir_func_t *caller = allocation->block->owner;
    ir_block_t *scratch = ir_block_add(caller, CORE_STRING_STATIC("storage_prepare"));
    ir_lower_context_t insertion = {.module = caller->owner, .function = caller, .block = scratch,
        .user = lower, .diagnostics = attach_ir_diags(analysis->ir_context, nullptr, unit, nullptr),
        .reachable = true};
    ir_span_t call_span = allocation->span;
    th_type *payload_witness = th_option(types, th_ind(types, 0, payload));
    core_string_t file = ir_file_path(caller->owner, call_span.file);
    uint64_t site = core_xxh3_64bits_raw(file.data, file.u8_bytes) ^ call_span.start_byte;
    ir_value_t *request_arguments[] = {
        storage_nil(&insertion, payload_witness, call_span),
        n00bb_storage_extract(&insertion, policy, CORE_STRING_STATIC("domain"), call_span),
        storage_number(&insertion, number, site, call_span),
        storage_number(&insertion, boolean,
            !ir_annot_bool(&allocation->annots, N00BB_WRAP_INNER_ALLOCATION_KEY), call_span),
    };
    th_param request_parameters[] = {{.mode = TH_IN, .type = payload_witness},
        {.mode = TH_IN, .type = number}, {.mode = TH_IN, .type = number},
        {.mode = TH_IN, .type = boolean}};
    ir_value_t *request = nullptr;
    if (copying) {
        ir_value_t *copy_arguments[] = {request_arguments[0],
            ir_operand_value(&allocation->operands[0]), request_arguments[1], request_arguments[2]};
        th_param copy_parameters[] = {{.mode = TH_IN, .type = payload_witness},
            {.mode = TH_IN, .type = payload}, {.mode = TH_IN, .type = number},
            {.mode = TH_IN, .type = number}};
        request = storage_call(&insertion, n00bb_storage_runtime(analysis,
                CORE_STRING_STATIC("compiler_array_value_request")),
            storage_signature(types, request_type, copy_parameters, 4), copy_arguments, 4, call_span);
    } else if (array) {
        th_type *extents_type = th_array(types, number);
        ir_instr_t *extents = ir_lower_emit_instruction(&insertion, IR_OP_AGGREGATE, call_span);
        ir_shape_t *shape = ir_shape_new(analysis->ir_context, number, 1);
        bool ok = extents && ir_lower_set_temp_dest(&insertion, extents,
                CORE_STRING_STATIC("__wrap_storage_extents_"), extents_type)
            && ir_instr_set_aggregate_form(extents, IR_AGGREGATE_ELEMENTS)
            && shape && ir_shape_set_extent(shape, 0,
                (ir_shape_extent_t){.kind = IR_SHAPE_EXTENT_STATIC, .static_value = context_operand})
            && ir_value_set_shape(extents->dest, shape);
        for (uint32_t e = 0; ok && e < context_operand; e++)
            ok = ir_instr_operand_value(extents, ir_operand_value(&allocation->operands[e]));
        ir_value_t *array_arguments[] = {request_arguments[0], ok ? extents->dest : nullptr,
            storage_number(&insertion, number, ir_shape_rank(ir_value_shape(allocation->dest)), call_span),
            request_arguments[1], request_arguments[2]};
        th_param array_parameters[] = {{.mode = TH_IN, .type = payload_witness},
            {.mode = TH_IN, .type = extents_type}, {.mode = TH_IN, .type = number},
            {.mode = TH_IN, .type = number}, {.mode = TH_IN, .type = number}};
        request = ok ? storage_call(&insertion, n00bb_storage_runtime(analysis,
                CORE_STRING_STATIC("compiler_array_extents_request")),
            storage_signature(types, request_type, array_parameters, 5), array_arguments, 5, call_span) : nullptr;
    } else {
        request = storage_call(&insertion, n00bb_storage_runtime(analysis, CORE_STRING_STATIC("compiler_request")),
            storage_signature(types, request_type, request_parameters, 4), request_arguments, 4, call_span);
    }
    ir_func_t *descriptor_factory = array ? n00bb_storage_runtime(analysis,
        CORE_STRING_STATIC("compiler_array_descriptor")) : nullptr;
    th_type *descriptor_type = descriptor_factory ? th_func_ret(th_resolve(descriptor_factory->type)) : nullptr;
    ir_value_t *descriptor = array && request ? storage_call(&insertion, descriptor_factory,
        storage_signature(types, descriptor_type, &request_parameter, 1), &request, 1, call_span) : nullptr;
    ir_value_t *arguments[] = {request, policy};
    ir_value_t *block = request && (!array || descriptor)
        ? storage_call(&insertion, continuation, continuation->type, arguments, 2, allocation->span) : nullptr;
    if (block) block = storage_capture_release(analysis, &insertion, module, payload, request, block, policy, capture_finalizer, span);
    uint32_t position = 0;
    while (position < allocation->block->n_instrs && allocation->block->instrs[position] != allocation) position++;
    ir_origin_t *origin = ir_origin_new(analysis->ir_context, IR_ORIGIN_GENERATED_BY,
        call_span, CORE_STRING_STATIC("wrapper allocation protocol"), nullptr);
    while (block && scratch->n_instrs) {
        scratch->instrs[0]->origin = origin;
        if (!ir_instr_move(scratch->instrs[0], allocation->block, position++)) { block = nullptr; break; }
    }
    bool ok = block && origin && ir_block_erase(scratch);
    if (ok) {
        allocation->operands[context_operand] = (ir_operand_t){.kind = IR_OPD_VALUE, .value = block};
        ok = ir_annot_set(analysis->ir_context, &allocation->annots,
                (ir_annot_t){.key = N00BB_WRAP_STORAGE_CONTEXT_KEY, .kind = IR_ANNOT_VALUE, .v = policy})
            && ir_instr_operand_value(allocation, ir_func_address(commit->owner, commit))
            && ir_instr_operand_value(allocation, request)
            && (!array || ir_instr_operand_value(allocation, descriptor))
            && ir_annot_set_bool(analysis->ir_context, &allocation->annots, N00BB_WRAP_STORAGE_BOUND_KEY, true);
        ir_instr_uses_changed(allocation);
    }
    core_free(lower);
    return ok;
}

static ir_value_t *
storage_allocation_policy(ir_value_t *value, unsigned depth)
{
    ir_instr_t *source = value && depth < 32 ? value->def : nullptr;
    if (!source) return nullptr;
    if (source->op == IR_OP_ALLOC || source->op == IR_OP_ALLOC_USING) {
        ir_annot_t *policy = ir_annot_get(&source->annots, N00BB_WRAP_STORAGE_CONTEXT_KEY);
        if (policy && policy->kind == IR_ANNOT_VALUE) return policy->v;
        if (source->op == IR_OP_ALLOC_USING && source->n_operands == 2)
            return ir_operand_value(&source->operands[1]);
    }
    if ((source->op == IR_OP_NOMINAL_CAST || source->op == IR_OP_COPY
            || source->op == IR_OP_CAST) && source->n_operands)
        return storage_allocation_policy(ir_operand_value(&source->operands[0]), depth + 1);
    return nullptr;
}

bool
n00bb_storage_initialize_call(n00bb_link_analysis_t *analysis, ir_instr_t *call,
                              ir_value_t *policy, th_type *signature)
{
    return storage_lifecycle(analysis, call, policy, N00BB_STORAGE_INITIALIZE, signature);
}

bool
n00bb_storage_initialize_zeroed(n00bb_link_analysis_t *analysis, ir_lower_context_t *context,
                                ir_value_t *object, ir_value_t *policy, bool wrapped, ir_span_t span)
{
    if (!policy || !storage_has_target(analysis, n00bb_storage_binding(policy), N00BB_STORAGE_INITIALIZE)) return true;
    th_ctx *types = ir_module_types(context->module);
    th_param parameter = {.type = object->type, .mode = TH_IN};
    th_type *signature = storage_signature(types, th_nil(types), &parameter, 1);
    core_buffer_t name = {0};
    core_buffer_printf(&name, "$storage_zero_init_%016llx", (unsigned long long)th_hash(types, object->type));
    ir_func_t *target = ir_func_find(context->module, core_buffer_string(&name));
    if (!target) {
        target = ir_func_add(context->module, core_buffer_string(&name), signature, IR_LINK_INTERNAL);
        ir_block_t *entry = target ? ir_block_add(target, CORE_STRING_STATIC("entry")) : nullptr;
        ir_instr_t *ret = entry ? ir_instr_add(entry, IR_OP_RETURN) : nullptr;
        if (!ret || !ir_param_add(target, CORE_STRING_STATIC("self"), object->type)
            || !ir_annot_set(analysis->ir_context, &target->annots,
                (ir_annot_t){.key = N00BB_ZEROED_NEW_KEY, .kind = IR_ANNOT_TYPE, .t = object->type})) target = nullptr;
    }
    core_buffer_release(&name);
    ir_value_t *result = target ? storage_call(context, target, signature, &object, 1, span) : nullptr;
    return result && (!wrapped || ir_annot_set_bool(analysis->ir_context, &result->def->annots,
        N00BB_WRAPPED_CONSTRUCTOR_KEY, true)) && ir_annot_set(analysis->ir_context, &result->def->annots,
        (ir_annot_t){.key = N00BB_WRAP_STORAGE_CONTEXT_KEY, .kind = IR_ANNOT_VALUE, .v = policy});
}

static bool
storage_constructor(n00bb_link_analysis_t *analysis, ir_instr_t *call)
{
    ir_func_t *target = call->op == IR_OP_CALL ? n00bb_direct_call_target(call) : nullptr;
    if (!target || call->n_operands < 2
        || (!core_string_eq(n00bb_function_root(target->name), CORE_STRING_STATIC("__init"))
            && !ir_annot_get(&target->annots, N00BB_ZEROED_NEW_KEY))
        || ir_annot_get(&target->annots, N00BB_WRAP_STORAGE_CONTEXT_KEY)) return true;
    ir_annot_t *context = ir_annot_get(&call->annots, N00BB_WRAP_STORAGE_CONTEXT_KEY);
    ir_value_t *policy = context && context->kind == IR_ANNOT_VALUE ? context->v
        : storage_allocation_policy(ir_operand_value(&call->operands[1]), 0);
    th_ctx *types = ir_ctx_types(analysis->ir_context);
    th_type *signature = ir_instr_call_signature(call);
    if (!policy || !signature || !th_is_closed(types, signature) || !th_is_closed(types, policy->type)) return true;
    return n00bb_weave_storage_constructor(analysis, call, policy)
        && storage_lifecycle(analysis, call, policy, N00BB_STORAGE_INITIALIZE, signature);
}

ir_value_t *
n00bb_storage_retained_at(n00bb_link_analysis_t *analysis, ir_lower_context_t *body,
                          ir_value_t *value, ir_span_t span)
{
    ir_value_t *policy = nullptr;
    bool ok = true;
    th_ctx *types = ir_module_types(body->module);
    for (unsigned depth = 0; ok && value && depth < 64; depth++) {
        th_type *type = th_resolve(value->type);
        const n00bb_wrap_declaration_t *wrapper = n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, type, nullptr));
        if (!wrapper) break;
        bool storage = false;
        for (size_t c = 0; c < wrapper->clause_count; c++) storage |= wrapper->clauses[c].storage != N00BB_STORAGE_NONE;
        if (storage) {
            th_type *number = th_name(types, CORE_STRING_STATIC("uint"));
            ir_value_t *place = n00bb_field_storage(body, value, CORE_STRING_STATIC("__wrap_domain"), number, span);
            ir_value_t *domain = place ? n00bb_emit_indirect_read(body, place, number, span) : nullptr;
            policy = domain ? storage_pack(body, type, nullptr, policy, domain, value, span) : nullptr;
            ok = policy != nullptr;
        }
        const th_arg *inner = th_named_arg(type, 0);
        if (!inner || !n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, inner->type, nullptr))) break;
        ir_value_t *place = n00bb_field_storage(body, value, CORE_STRING_STATIC("__wrap_inner"), inner->type, span);
        value = place ? n00bb_emit_indirect_read(body, place, inner->type, span) : nullptr;
        ok = ok && value;
    }
    return ok ? policy : nullptr;
}

static ir_value_t *
storage_method_context(n00bb_link_analysis_t *analysis, ir_func_t *function,
                       ir_value_t *value, bool active)
{
    core_translation_unit_t *unit = n00bb_unit_for_function(analysis, function);
    n00bb_lower_context_t *lower = n00bb_solved_lower_new(analysis, analysis->grammar, unit);
    ir_block_t *scratch = ir_block_add(function, CORE_STRING_STATIC("storage_context"));
    ir_lower_context_t body = {.module = function->owner, .function = function, .block = scratch,
        .user = lower, .reachable = true};
    ir_span_t span = function->span;
    span.implied = true;
    th_ctx *types = ir_module_types(function->owner);
    th_type *record = th_resolve(value->type);
    ir_value_t *policy = th_kind_of(record) == TH_RECORD
        ? th_record_lookup(record, CORE_STRING_STATIC("policy"))
            ? n00bb_storage_extract(&body, value, CORE_STRING_STATIC("policy"), span) : value
        : n00bb_storage_retained_at(analysis, &body, value, span);
    th_type *binding = n00bb_storage_binding(value);
    if (policy && !binding) binding = n00bb_storage_binding(policy);
    bool ok = scratch && policy && storage_bind_value(&body, policy, binding);
    if (ok && active) {
        th_type *reference = th_ind(types, 0, th_name(types, CORE_STRING_STATIC("byte")));
        ir_instr_t *anchor = ir_lower_emit_instruction(&body, IR_OP_NOMINAL_CAST, span);
        th_member members[] = {{.name = CORE_STRING_STATIC("active"), .type = reference},
            {.name = CORE_STRING_STATIC("policy"), .type = policy->type}};
        th_type *context = th_record(types, members, 2);
        ok = anchor && context && ir_lower_set_temp_dest(&body, anchor,
            CORE_STRING_STATIC("__wrap_storage_active_"), reference) && ir_instr_operand_value(anchor, value);
        ir_instr_t *pack = ok ? ir_lower_emit_instruction(&body, IR_OP_AGGREGATE, span) : nullptr;
        ok = pack && ir_lower_set_temp_dest(&body, pack, CORE_STRING_STATIC("__wrap_storage_data_"), context)
            && ir_instr_operand_value(pack, anchor->dest) && ir_instr_operand_value(pack, policy);
        policy = ok && storage_bind_value(&body, pack->dest, binding) ? pack->dest : nullptr;
        ok = policy != nullptr;
    }
    uint32_t at = 0;
    while (ok && scratch->n_instrs) ok = ir_instr_move(scratch->instrs[0], function->blocks[0], at++);
    ok = ok && ir_block_erase(scratch);
    core_free(lower);
    return ok ? policy : nullptr;
}

ir_value_t *
n00bb_storage_method_context(n00bb_link_analysis_t *analysis, ir_func_t *function, ir_value_t *value)
{
    return storage_method_context(analysis, function, value, true);
}

static bool
storage_value_copy(n00bb_link_analysis_t *analysis, ir_instr_t *write,
                   ir_value_t *policy, ir_instr_t **allocation)
{
    uint32_t operand = write->op == IR_OP_STORE ? 1 : 0;
    bool returned = write->op == IR_OP_RETURN || write->op == IR_OP_FAIL;
    th_type *type = nullptr;
    if (write->op == IR_OP_STORE && write->n_operands == 2) {
        ir_value_t *address = ir_operand_value(&write->operands[0]);
        type = address ? th_ind_referent(address->type) : nullptr;
    } else if (write->op == IR_OP_COPY && write->n_operands == 1) {
        if (write->dest_kind == IR_DEST_LOCAL && write->dest_local)
            type = write->dest_local->type;
        else if (ir_annot_bool(&write->annots, CORE_STRING_STATIC("ir.promoted_local_write")) && write->dest)
            type = write->dest->type;
    } else if (returned && write->n_operands == 1) {
        type = write->op == IR_OP_RETURN ? th_func_ret(write->block->owner->type)
            : th_func_error(write->block->owner->type);
    }
    if (!type || th_kind_of(th_resolve(type)) != TH_SEQUENCE) return true;
    ir_value_t *source = ir_operand_value(&write->operands[operand]);
    if (!source || (returned ? n00bb_return_transfers_storage(write->block->owner, source)
        : n00bb_sequence_transfers_storage(source))) return true;
    ir_instr_t *copy = ir_instr_add(write->block, IR_OP_ARRAY_COPY_USING);
    if (!copy || !ir_instr_set_fresh_dest(copy, "__wrap_storage_copy_", type)
        || !ir_instr_operand_value(copy, source) || !ir_instr_operand_value(copy, policy)
        || !ir_annot_set(analysis->ir_context, &copy->annots,
            (ir_annot_t){.key = N00BB_WRAP_STORAGE_PAYLOAD_KEY, .kind = IR_ANNOT_TYPE, .t = type})
        || !ir_instr_move(copy, write->block, write->index)) return false;
    copy->span = write->span;
    write->operands[operand] = (ir_operand_t){.kind = IR_OPD_VALUE, .value = copy->dest};
    ir_instr_uses_changed(write);
    *allocation = copy;
    return true;
}

bool
n00bb_storage_method_body(n00bb_link_analysis_t *analysis, ir_func_t *function,
                          ir_value_t *carrier)
{
    th_ctx *types = ir_module_types(function->owner);
    bool bootstrap = ir_annot_get(&function->annots, N00BB_WRAP_STORAGE_CONTEXT_KEY) != nullptr;
    ir_value_t *policy = storage_method_context(analysis, function, carrier, false);
    if (!policy) return false;
    core_list_t(n00bb_ir_instr_ptr_t) allocations = core_list_new(n00bb_ir_instr_ptr_t);
    for (uint32_t b = 0; b < function->n_blocks; b++)
        for (uint32_t i = 0; i < function->blocks[b]->n_instrs; i++) {
            ir_instr_t *instruction = function->blocks[b]->instrs[i];
            if (n00bb_storage_protocol_instruction(instruction)) continue;
            th_type *payload = nullptr;
            if (instruction->op == IR_OP_ALLOC && instruction->dest) {
                th_type *storage = th_ind_referent(th_resolve(instruction->dest->type));
                payload = n00bb_shape_object(types, storage);
                if (!n00bb_object_type(types, payload) || th_same_type(storage, payload)) continue;
                instruction->op = IR_OP_ALLOC_USING;
            } else if (instruction->op == IR_OP_ARRAY_NEW && instruction->dest) {
                payload = instruction->dest->type;
                instruction->op = IR_OP_ARRAY_NEW_USING;
            } else if (instruction->op == IR_OP_AGGREGATE && instruction->dest
                && th_kind_of(th_resolve(instruction->dest->type)) == TH_SEQUENCE) {
                ir_instr_t *literal = instruction;
                payload = literal->dest->type;
                instruction = ir_instr_add(literal->block, IR_OP_ARRAY_COPY_USING);
                if (!instruction || !ir_instr_set_fresh_dest(instruction, "__wrap_storage_literal_", payload)) {
                    core_list_free(allocations);
                    return false;
                }
                ir_value_replace_uses(function, literal->dest, instruction->dest, nullptr, nullptr);
                if (!ir_instr_operand_value(instruction, literal->dest)
                    || !ir_instr_move(instruction, literal->block, literal->index + 1)) {
                    core_list_free(allocations);
                    return false;
                }
                instruction->span = literal->span;
                i++;
            } else {
                ir_instr_t *copy = nullptr;
                if (!storage_value_copy(analysis, instruction, policy, &copy)) {
                    core_list_free(allocations);
                    return false;
                }
                if (copy) {
                    core_list_push(allocations, copy);
                    i++;
                }
                continue;
            }
            if (!ir_instr_operand_value(instruction, policy)
                || !ir_annot_set(analysis->ir_context, &instruction->annots,
                    (ir_annot_t){.key = N00BB_WRAP_STORAGE_PAYLOAD_KEY, .kind = IR_ANNOT_TYPE, .t = payload})
                || !ir_annot_set(analysis->ir_context, &instruction->annots,
                    (ir_annot_t){.key = N00BB_WRAP_STORAGE_FINALIZER_KEY, .kind = IR_ANNOT_BOOL, .b = true})) {
                core_list_free(allocations);
                return false;
            }
            ir_instr_uses_changed(instruction);
            core_list_push(allocations, instruction);
        }
    bool ok = true;
    if (!bootstrap)
        for (uint32_t b = 0; ok && b < function->n_blocks; b++)
            for (uint32_t i = 0; ok && i < function->blocks[b]->n_instrs; i++)
                ok = storage_constructor(analysis, function->blocks[b]->instrs[i]);
    for (size_t i = 0; ok && i < allocations.len; i++) ok = storage_bind(analysis, allocations.data[i]);
    core_list_free(allocations);
    return ok;
}

static void
storage_module_bodies(ir_module_t *module, core_dict_t *seen,
                       core_list_t(n00bb_ir_func_ptr_t) *functions)
{
    for (size_t f = 0; module && f < ir_func_count(module); f++) {
        ir_func_t *function = n00bb_cached_body(ir_func_at(module, f));
        if (function && function->n_blocks && core_dict_add(seen, function, function))
            core_list_push(*functions, function);
    }
}

bool
n00bb_weave_storage(n00bb_link_analysis_t *analysis)
{
    core_list_t(n00bb_ir_func_ptr_t) functions = core_list_new(n00bb_ir_func_ptr_t);
    core_dict_t seen;
    core_dict_init(&seen, nullptr, nullptr);
    for (size_t u = 0; u < analysis->units.len; u++) {
        core_translation_unit_t *unit = analysis->units.data[u];
        storage_module_bodies(unit_module(tu_state(unit)), &seen, &functions);
        storage_module_bodies(interface_body_module(analysis, unit->module.identifier), &seen, &functions);
    }
    for (size_t s = 0; s < analysis->specializations.len; s++)
        storage_module_bodies(analysis->specializations.data[s].instance->owner, &seen, &functions);
    core_dict_free(&seen);
    bool ok = true;
    for (size_t f = 0; ok && f < functions.len; f++)
        for (uint32_t b = 0; ok && b < functions.data[f]->n_blocks; b++)
            for (uint32_t i = 0; ok && i < functions.data[f]->blocks[b]->n_instrs; i++)
                ok = storage_constructor(analysis, functions.data[f]->blocks[b]->instrs[i]);
    for (size_t f = 0; ok && f < functions.len; f++) {
        ir_func_t *function = functions.data[f];
        if (!th_is_closed(ir_module_types(function->owner), function->type)) continue;
        for (uint32_t b = 0; ok && b < function->n_blocks; b++)
            for (uint32_t i = 0; ok && i < function->blocks[b]->n_instrs; i++) {
                ir_instr_t *instruction = function->blocks[b]->instrs[i];
                if ((instruction->op != IR_OP_ALLOC_USING
                        && instruction->op != IR_OP_ARRAY_NEW_USING
                        && instruction->op != IR_OP_ARRAY_COPY_USING)
                    || ir_annot_bool(&instruction->annots, N00BB_WRAP_STORAGE_BOUND_KEY)) continue;
                ok = storage_bind(analysis, instruction);
            }
    }
    core_list_free(functions);
    return ok;
}

bool
n00bb_storage_protocol_instruction(const ir_instr_t *instruction)
{
    for (const ir_origin_t *origin = instruction ? instruction->origin : nullptr;
         origin; origin = origin->parent)
        if (origin->kind == IR_ORIGIN_GENERATED_BY
            && core_string_eq(origin->agent, CORE_STRING_STATIC("wrapper allocation protocol"))) return true;
    return false;
}
