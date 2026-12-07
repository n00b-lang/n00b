#include "lower_internal.h"
#include "compiler_wrap.h"

static ir_lower_result_t
construction_error(ir_lower_context_t *context, parse_visit_t *visit,
                     core_string_t message)
{
    n00bb_lower_context_t *lower = context->user;
    n00bb_wrap_error(lower->unit, visit->node, true, message);
    return (ir_lower_result_t){.status = IR_LOWER_FAILED};
}

static ir_value_t *
wrapper_storage(ir_lower_context_t *context, ir_value_t *object,
                core_string_t name, th_type *type, ir_span_t span)
{
    span.implied = true;
    return n00bb_field_storage(context, object, name, type, span);
}

static ir_func_t *
wrapper_helper(ir_lower_context_t *context, const n00bb_wrap_declaration_t *wrapper,
               parse_tree_t *helper, core_string_t phase)
{
    n00bb_lower_context_t *lower = context->user;
    n00bb_link_analysis_t *analysis = tu_state(lower->unit)->link_analysis;
    ir_func_t *linked = helper ? link_ir_function_for_symbol(analysis, parse_tree_sym(helper)) : nullptr;
    linked = n00bb_cached_body(linked);
    if (linked && linked->n_blocks) return linked;
    core_translation_unit_t *owner = unit_for_symbol(lower->grammar, lower->units, wrapper->symbol);
    ir_module_t *module = owner ? interface_body_module(analysis, owner->module.identifier) : nullptr;
    core_buffer_t name = {0};
    core_buffer_printf(&name, "$wrap_%.*s_%.*s", (int)wrapper->symbol->name.u8_bytes,
        wrapper->symbol->name.data, (int)phase.u8_bytes, phase.data);
    ir_func_t *function = module ? ir_func_find(module, core_buffer_string(&name)) : nullptr;

    core_buffer_release(&name);
    return function ? n00bb_cached_body(function) : linked;
}

static bool
emit_hook(ir_lower_context_t *context, const n00bb_wrap_declaration_t *wrapper,
          unsigned phase, ir_value_t *object,
          ir_value_t *inner, ir_value_t *config, th_type *fields, ir_span_t span)
{
    if (!(phase == 2 ? wrapper->finalize : phase ? wrapper->after : wrapper->before)) return true;
    n00bb_lower_context_t *lower = context->user;
    ir_func_t *function = wrapper_helper(context, wrapper,
        phase == 2 ? wrapper->finalize_helper : phase ? wrapper->after_helper : wrapper->before_helper,
        phase == 2 ? CORE_STRING_STATIC("finalize") : phase ? CORE_STRING_STATIC("after") : CORE_STRING_STATIC("before"));
    ir_value_t *callee = function ? ir_func_address(function->owner, function) : nullptr;
    th_type *signature = function ? function->type : nullptr;
    if (!callee || !signature) return false;
    signature = th_resolve(signature);
    th_type *nil = th_name(ir_module_types(context->module), CORE_STRING_STATIC("nil"));
    core_list_t(n00bb_ir_value_ptr_t) values = core_list_new(n00bb_ir_value_ptr_t);
    size_t inner_parameter = SIZE_MAX;
    core_list_t(th_param) parameters = core_list_new(th_param);
    core_list_t(parse_sym_entry_ptr_t) formals = core_list_new(parse_sym_entry_ptr_t);
    parse_sym_entry_t *rest = nullptr;
    parse_tree_t *syntax = phase == 2 ? wrapper->finalize_helper : phase ? wrapper->after_helper : wrapper->before_helper;
    if (function->n_params != th_func_nparams(signature) && syntax)
        collect_ir_parameters(lower->grammar, child_nt(lower->grammar, syntax,
            CORE_STRING_STATIC("func-type-signature")), &formals, &rest);
    bool ok = function->n_params == th_func_nparams(signature) || formals.len == th_func_nparams(signature);
    for (size_t i = 0; ok && i < th_func_nparams(signature); i++) {
        const th_param *parameter = th_func_param(signature, i);
        core_string_t name = formals.len ? formals.data[i]->name : function->params[i]->name;
        ir_value_t *argument = nullptr;
        th_type *type = nullptr;
        if (core_string_eq(name, CORE_STRING_STATIC("config"))) {
            argument = config;
            type = config ? config->type : nullptr;
        } else if (core_string_eq(name, CORE_STRING_STATIC("self"))) {
            inner_parameter = i;
            argument = inner;
            type = inner ? inner->type : nullptr;
        } else {
            for (size_t f = 0; f < th_record_len(fields); f++) {
                const th_member *field = th_record_member(fields, f);
                if (core_string_eq(field->name, name)) type = field->type;
            }
            argument = type ? wrapper_storage(context, object, name, type, span) : nullptr;
        }
        th_param concrete = *parameter;
        concrete.type = type;
        core_list_push(parameters, concrete);
        ok = argument != nullptr;
        core_list_push(values, argument);
    }
    th_type *concrete = ok ? th_func_with_error(ir_module_types(context->module), nil,
        nil, parameters.data, parameters.len, nullptr, nullptr, 0) : nullptr;
    ir_instr_t *call = concrete ? ir_lower_emit_instruction(context, IR_OP_CALL, span) : nullptr;
    ok = call && ir_lower_set_temp_dest(context, call, CORE_STRING_STATIC("__wrap_hook_"), nil)
        && ir_instr_operand_value(call, callee) && ir_instr_set_call_signature(call, concrete);
    for (size_t i = 0; ok && i < values.len; i++)
        ok = ir_instr_operand_value(call, values.data[i]);
    if (ok && inner_parameter != SIZE_MAX)
        ok = ir_annot_set(lower->ir_context, &call->annots,
            (ir_annot_t){.key = N00BB_WRAPPED_CONSTRUCTOR_KEY, .kind = IR_ANNOT_INT,
                         .i = {.mag = inner_parameter}});
    core_list_free(values);
    core_list_free(parameters);
    core_list_free(formals);
    return ok;
}

static ir_value_t *
life_constant(ir_lower_context_t *context, unsigned value, ir_span_t span)
{
    th_type *type = th_name(ir_module_types(context->module), CORE_STRING_STATIC("uint"));
    ir_instr_t *in = ir_lower_emit_instruction(context, IR_OP_CONST, span);
    return in && ir_lower_set_temp_dest(context, in, CORE_STRING_STATIC("__wrap_life_"), type)
        && ir_instr_operand_int(in, value) ? in->dest : nullptr;
}

static bool
set_life(ir_lower_context_t *context, ir_value_t *object, unsigned value, ir_span_t span)
{
    ir_value_t *constant = life_constant(context, value, span);
    ir_value_t *place = constant ? wrapper_storage(context, object,
        CORE_STRING_STATIC("__wrap_life"), constant->type, span) : nullptr;
    if (!place || !n00bb_emit_store(context, place, constant, true, span)) return false;
    ir_instr_t *store = context->block->instrs[context->block->n_instrs - 1];
    return ir_annot_set_bool(ir_module_ctx(context->module), &store->annots,
        IR_SUMMARY_BOOKKEEPING_ACCESS_KEY, true);
}

static ir_value_t *
read_life(ir_lower_context_t *context, ir_value_t *object, ir_span_t span)
{
    th_type *type = th_name(ir_module_types(context->module), CORE_STRING_STATIC("uint"));
    ir_value_t *place = object ? wrapper_storage(context, object,
        CORE_STRING_STATIC("__wrap_life"), type, span) : nullptr;
    ir_value_t *value = place ? n00bb_emit_indirect_read(context, place, type, span) : nullptr;
    return value && value->def && ir_annot_set_bool(ir_module_ctx(context->module),
        &value->def->annots, IR_SUMMARY_BOOKKEEPING_ACCESS_KEY, true) ? value : nullptr;
}

bool
n00bb_wrapper_check_active(ir_lower_context_t *context, ir_value_t *object, ir_span_t span)
{
    th_ctx *types = ir_module_types(context->module);
    th_type *type = object ? th_resolve(object->type) : nullptr;
    if (type && th_kind_of(type) == TH_INDIRECTION)
        object = n00bb_emit_indirect_read(context, object, th_ind_referent(type), span);
    ir_value_t *life = read_life(context, object, span);
    ir_value_t *one = life_constant(context, 1, span);
    ir_value_t *ready = life && one ? n00bb_emit_binary_ir(context, IR_OP_EQ,
        th_name(types, CORE_STRING_STATIC("bool")), life, one, span) : nullptr;
    n00bb_lower_context_t *lower = context->user;
    ir_block_t *active = n00bb_branch_block(context, lower, "wrapper_active");
    ir_block_t *invalid = n00bb_branch_block(context, lower, "wrapper_inactive");
    bool ok = ready && active && invalid
        && n00bb_emit_branch(context, ready, active, invalid, span);
    ir_instr_t *trap = ok ? ir_instr_add(invalid, IR_OP_TRAP) : nullptr;
    ok = trap && n00bb_describe_failure(lower, trap, N00BB_FAILURE_PANIC,
        CORE_STRING_STATIC("ordinary operation on a wrapper during or after finalization"),
        (core_string_t){0});
    if (trap) trap->span = span;
    context->block = active;
    return ok;
}

static bool
own_inner(ir_lower_context_t *context, ir_value_t *object)
{
    ir_instr_t *cast = object && object->kind == IR_VAL_INSTR ? object->def : nullptr;
    ir_value_t *fields = cast && (cast->op == IR_OP_NOMINAL_CAST || cast->op == IR_OP_LOAD) && cast->n_operands
        ? ir_operand_value(&cast->operands[0]) : nullptr;
    ir_instr_t *allocation = fields && fields->kind == IR_VAL_INSTR ? fields->def : nullptr;
    return allocation && (allocation->op == IR_OP_ALLOC || allocation->op == IR_OP_ALLOC_USING)
        && ir_annot_set_bool(ir_module_ctx(context->module), &allocation->annots,
            N00BB_WRAP_INNER_ALLOCATION_KEY, true);
}

bool
n00bb_generate_wrapper_finalizer(n00bb_link_analysis_t *analysis, ir_func_t *function)
{
    ir_annot_t *type = ir_annot_get(&function->annots, N00BB_WRAP_FINALIZER_KEY);
    th_ctx *types = ir_module_types(function->owner);
    if (!type || type->kind != IR_ANNOT_TYPE || !th_is_closed(types, function->type)
        || ir_annot_bool(&function->annots, CORE_STRING_STATIC("n00bb.wrapper-finalizer-built"))) return true;
    const th_param *self = th_func_param(th_resolve(function->type), 0);
    th_type *self_type = self ? th_resolve(self->type) : nullptr;
    th_type *object_type = self_type && th_kind_of(self_type) == TH_INDIRECTION
        ? th_resolve(th_ind_referent(self_type)) : nullptr;
    if (!object_type || !th_is_closed(types, object_type)) return false;
    parse_sym_entry_t *symbol = n00bb_nominal_symbol(analysis, object_type, nullptr);
    const n00bb_wrap_declaration_t *wrapper = n00bb_wrap_declaration(symbol);
    core_translation_unit_t *unit = n00bb_unit_for_function(analysis, function);
    const th_arg *argument = th_named_arg(object_type, 0);
    th_type *reference = n00bb_reference_definition(types, object_type);
    th_type *fields = reference ? th_type_definition(types, th_ind_referent(reference)) : nullptr;
    if (!wrapper || !unit || !argument || !fields || function->n_params != 1) return false;
    ir_linkage_t linkage = function->linkage;
    if (!ir_func_discard_body(function)) return false;
    function->linkage = linkage;
    n00bb_lower_context_t *lower = n00bb_solved_lower_new(analysis, analysis->grammar, unit);
    ir_lower_context_t context = n00bb_wrapper_body(analysis, unit, function, lower);
    ir_span_t span = function->span;
    span.implied = true;
    ir_value_t *object = context.block ? n00bb_emit_indirect_read(&context,
        function->params[0], object_type, span) : nullptr;
    ir_value_t *life = read_life(&context, object, span);
    ir_value_t *active = life_constant(&context, 1, span);
    ir_value_t *ready = life && active ? n00bb_emit_binary_ir(&context, IR_OP_EQ,
        th_name(types, CORE_STRING_STATIC("bool")), life, active, span) : nullptr;
    ir_block_t *cleanup = ir_block_add(function, CORE_STRING_STATIC("cleanup"));
    ir_block_t *done = ir_block_add(function, CORE_STRING_STATIC("done"));
    bool ok = lower && ready && cleanup && done
        && n00bb_emit_branch(&context, ready, cleanup, done, span);
    context.block = cleanup;
    ok = ok && set_life(&context, object, 2, span);
    ir_value_t *inner_place = ok ? wrapper_storage(&context, object,
        CORE_STRING_STATIC("__wrap_inner"), argument->type, span) : nullptr;
    ir_value_t *inner = inner_place ? n00bb_emit_indirect_read(&context, inner_place, argument->type, span) : nullptr;
    th_type *config_type = th_record_lookup(th_resolve(fields), CORE_STRING_STATIC("__wrap_config"));
    ir_value_t *config_place = config_type ? wrapper_storage(&context, object,
        CORE_STRING_STATIC("__wrap_config"), config_type, span) : nullptr;
    ir_value_t *config = config_place ? n00bb_emit_indirect_read(&context, config_place, config_type, span) : nullptr;
    ok = ok && inner && (!config_type || config)
        && emit_hook(&context, wrapper, 2, object, inner, config, th_resolve(fields), span);
    th_env_method_t method = {0};
    if (ok && n00bb_type_finalizer(unit, argument->type, &method)) {
        ir_module_t *owner = nullptr;
        ir_func_t *target = n00bb_record_field_method(&context, &method, &owner);
        ir_value_t *callee = target && owner ? ir_func_address(owner, target) : nullptr;
        ir_value_t *consumed = callee ? n00bb_emit_consume_value(&context, inner_place, nullptr, span) : nullptr;
        ir_instr_t *call = consumed ? ir_lower_emit_instruction(&context, IR_OP_CALL, span) : nullptr;
        ok = call && ir_lower_set_temp_dest(&context, call, CORE_STRING_STATIC("__wrap_finalized_"),
                th_name(types, CORE_STRING_STATIC("nil")))
            && ir_instr_operand_value(call, callee)
            && ir_instr_operand_value(call, consumed)
            && ir_instr_set_call_signature(call, method.signature)
            && n00bb_storage_finalize_call(&context, call, object);
    }
    ok = ok && set_life(&context, object, 3, span)
        && n00bb_emit_jump(&context, done, span);
    context.block = done;
    ir_instr_t *nil = ok ? ir_lower_emit_instruction(&context, IR_OP_NIL, span) : nullptr;
    ok = nil && ir_lower_set_temp_dest(&context, nil, CORE_STRING_STATIC("__wrap_nil_"),
        th_name(types, CORE_STRING_STATIC("nil")));
    ir_instr_t *ret = ok ? ir_instr_add(context.block, IR_OP_RETURN) : nullptr;
    ok = ret && ir_instr_operand_value(ret, nil->dest)
        && ir_annot_set_bool(analysis->ir_context, &function->annots,
            CORE_STRING_STATIC("n00bb.wrapper-finalizer-built"), true);
    core_free(lower);
    return ok && n00bb_specialize_wrapper_helpers(analysis, function);
}

static ir_lower_result_t
construct_layer(ir_lower_context_t *, parse_visit_t *, th_type *, ir_span_t, ir_value_t **, size_t);

static ir_lower_result_t
construct_layer_body(ir_lower_context_t *context, parse_visit_t *visit,
                th_type *result_type, ir_span_t span, ir_value_t **configs, size_t depth)
{
    n00bb_lower_context_t *lower = context->user;
    n00bb_tu_state_t *state = lower ? tu_state(lower->unit) : nullptr;
    n00bb_link_analysis_t *analysis = state ? state->link_analysis : nullptr;
    th_ctx *types = ir_module_types(context->module);
    parse_sym_entry_t *symbol = analysis
        ? n00bb_nominal_symbol(analysis, result_type, nullptr) : nullptr;
    const n00bb_wrap_declaration_t *wrapper = n00bb_wrap_declaration(symbol);
    if (!wrapper) {
        ir_lower_result_t result = n00bb_lower_dispatch_new(context, visit, result_type, span, true);
        if (depth && result.status == IR_LOWER_VALUE && !own_inner(context, result.value))
            return lower_internal(context, span, "could not retain wrapper base finalization ownership");
        return result;
    }
    if (!n00bb_wrap_function_handlers(wrapper))
        return construction_error(context, visit,
            CORE_STRING_STATIC("wrapper construction and handler composition are not implemented yet"));
    if (wrapper->requirement_count && !wrapper->field_requirements)
        return construction_error(context, visit,
            CORE_STRING_STATIC("wrapper field requirements have not been resolved"));
    const th_arg *argument = th_named_nargs(th_resolve(result_type)) == 1
        ? th_named_arg(th_resolve(result_type), 0) : nullptr;
    if (!argument || argument->kind != TH_ARG_TYPE)
        return construction_error(context, visit,
            CORE_STRING_STATIC("a wrapped construction needs exactly one inner type"));
    th_type *inner_type = argument->type;
    if (!n00bb_wrap_validate_inner(lower->unit, visit->node, symbol, inner_type))
        return (ir_lower_result_t){.status = IR_LOWER_FAILED};
    th_type *reference = n00bb_reference_definition(types, result_type);
    th_type *fields = reference
        ? th_type_definition(types, th_ind_referent(reference)) : nullptr;
    if (!fields || th_kind_of(th_resolve(fields)) != TH_RECORD)
        return lower_internal(context, span, "wrapped construction has no field representation");
    fields = th_resolve(fields);
    for (size_t i = 0; i < th_record_len(fields); i++) {
        const th_member *field = th_record_member(fields, i);
        if (core_string_eq(field->name, CORE_STRING_STATIC("__wrap_inner"))
            || core_string_eq(field->name, CORE_STRING_STATIC("__wrap_config"))
            || core_string_eq(field->name, CORE_STRING_STATIC("__wrap_life"))) continue;
        if (!n00bb_wrap_mentions(wrapper->before, field->name)
            && !n00bb_wrap_mentions(wrapper->after, field->name)
            && !n00bb_wrap_zero_field(lower->unit, field->type, 0))
            return construction_error(context, visit,
                CORE_STRING_STATIC("a nonzero wrapper field needs an initialization hook"));
    }
    ir_value_t *config = configs ? configs[depth] : nullptr;
    bool storage = false;
    for (size_t c = 0; c < wrapper->clause_count; c++)
        storage |= wrapper->clauses[c].storage != N00BB_STORAGE_NONE;
    if (storage) {
        lower->storage_context = n00bb_storage_context(context, result_type, config, span);
        if (!lower->storage_context)
            return lower_internal(context, span, "could not bootstrap allocation context");
    }
    ir_value_t *object = n00bb_object_allocate(context, result_type, nullptr, span);
    if (!object) return lower_internal(context, span, "could not obtain wrapper storage");
    if (depth && !own_inner(context, object))
        return lower_internal(context, span, "could not retain wrapper layer finalization ownership");
    if (storage) {
        ir_value_t *domain = n00bb_storage_extract(context, lower->storage_context,
            CORE_STRING_STATIC("domain"), span);
        ir_value_t *place = wrapper_storage(context, object, CORE_STRING_STATIC("__wrap_domain"),
            th_name(types, CORE_STRING_STATIC("uint")), span);
        if (!domain || !place || !n00bb_emit_store(context, place, domain, true, span))
            return lower_internal(context, span, "could not retain allocation domain");
    }
    if (config) {
        ir_value_t *storage = wrapper_storage(context, object, CORE_STRING_STATIC("__wrap_config"), config->type, span);
        if (!storage || !n00bb_emit_store(context, storage, config, true, span))
            return lower_internal(context, span, "could not retain wrapper configuration");
    }
    if (!emit_hook(context, wrapper, false, object, nullptr, config, fields, span))
        return lower_internal(context, span, "could not invoke wrapper before hook");
    ir_lower_result_t inner = construct_layer(context, visit, inner_type, span, configs, depth + 1);
    if (inner.status != IR_LOWER_VALUE || !inner.value) return inner;
    ir_value_t *place = wrapper_storage(context, object,
        CORE_STRING_STATIC("__wrap_inner"), inner_type, span);
    if (!place || !n00bb_emit_store(context, place, inner.value, true, span))
        return lower_internal(context, span, "could not initialize wrapper inner storage");
    if (!emit_hook(context, wrapper, true, object, inner.value, config, fields, span))
        return lower_internal(context, span, "could not invoke wrapper after hook");
    if (!set_life(context, object, 1, span))
        return lower_internal(context, span, "could not publish wrapper lifecycle state");
    return (ir_lower_result_t){.status = IR_LOWER_VALUE, .value = object};
}

static ir_lower_result_t
construct_layer(ir_lower_context_t *context, parse_visit_t *visit,
                th_type *type, ir_span_t span, ir_value_t **configs, size_t depth)
{
    n00bb_lower_context_t *lower = context->user;
    ir_value_t *previous = lower->storage_context;
    ir_lower_result_t result = construct_layer_body(context, visit, type, span, configs, depth);
    lower->storage_context = previous;
    return result;
}


typedef struct {
    th_type *config_type;
    const n00bb_wrap_declaration_t *wrapper;
    core_list_t(n00bb_call_argument_t) arguments;
} constructor_layer_t;
core_list_decl(constructor_layer_t);

static bool
constructor_layer_accepts(const constructor_layer_t *layer, core_string_t name)
{
    th_type *config = layer->config_type ? th_resolve(layer->config_type) : nullptr;
    return config && th_kind_of(config) == TH_RECORD && th_record_lookup(config, name) != nullptr;
}

static bool
constructor_route(ir_lower_context_t *context, parse_visit_t *visit,
                   core_list_t(constructor_layer_t) *layers, th_type *base,
                   n00bb_call_plan_t *arguments, n00bb_written_call_t *inner)
{
    inner->positional = arguments->positional;
    inner->keywords = core_list_new(n00bb_call_argument_t);
    bool ok = true;
    for (size_t k = 0; ok && k < arguments->keywords.len; k++) {
        n00bb_call_argument_t argument = arguments->keywords.data[k];
        core_string_t full = argument.name;
        size_t dot = full.u8_bytes;
        while (dot && full.data[dot - 1] != '.') dot--;
        core_string_t prefix = dot ? core_string_slice(full, 0, dot - 1) : (core_string_t){0};
        if (dot) argument.name = core_string_slice(full, dot, full.u8_bytes - dot);
        size_t matches = 0, selected = layers->len;
        if (!prefix.u8_bytes && n00bb_constructor_argument(tu_state(((n00bb_lower_context_t *)context->user)->unit), base, argument.name)) matches++;
        bool path = core_string_eq(prefix, CORE_STRING_STATIC("outer"));
        size_t depth = 0, at = 0;
        while (at < prefix.u8_bytes && prefix.u8_bytes - at >= 5 && !memcmp(prefix.data + at, "inner", 5)) {
            depth++;
            at += 5;
            if (at < prefix.u8_bytes && prefix.data[at] == '.') at++;
            else break;
        }
        path |= at && at == prefix.u8_bytes;
        for (size_t l = 0; l < layers->len; l++) {
            constructor_layer_t *layer = &layers->data[l];
            bool qualified = !prefix.u8_bytes || (path ? depth == l
                : core_string_eq(prefix, layer->wrapper->symbol->name));
            if (qualified && constructor_layer_accepts(layer, argument.name)) {
                matches++;
                selected = l;
            }
        }
        if (path && depth == layers->len) { matches++; selected = layers->len; }
        if (matches > 1 || (prefix.u8_bytes && !matches)) {
            core_buffer_t message = {0};
            core_buffer_printf(&message, matches > 1
                ? "constructor argument `%.*s` is ambiguous; qualify it with a wrapper name or an outer/inner layer path"
                : "unknown qualified constructor argument `%.*s`", (int)full.u8_bytes, full.data);
            construction_error(context, visit, core_buffer_string(&message));
            core_buffer_release(&message);
            ok = false;
        } else if (matches && selected < layers->len) core_list_push(layers->data[selected].arguments, argument);
        else core_list_push(inner->keywords, argument);
    }
    return ok;
}

static ir_value_t *
emit_config(ir_lower_context_t *context, parse_visit_t *visit,
            const n00bb_wrap_declaration_t *wrapper, th_type *type,
            const core_list_t(n00bb_call_argument_t) *keywords, ir_span_t span)
{
    n00bb_lower_context_t *lower = context->user;
    ir_func_t *function = wrapper_helper(context, wrapper, wrapper->config_helper, CORE_STRING_STATIC("config"));
    ir_value_t *callee = function ? ir_func_address(function->owner, function) : nullptr;
    th_type *signature = function ? function->type : nullptr;
    if (!callee || !signature) {
        construction_error(context, visit, CORE_STRING_STATIC("cached wrapper configuration is not implemented yet"));
        return nullptr;
    }
    signature = th_resolve(signature);
    core_list_t(n00bb_ir_value_ptr_t) values = core_list_new(n00bb_ir_value_ptr_t);
    core_list_t(th_param) parameters = core_list_new(th_param);
    size_t count = th_func_nparams(signature);
    core_list_t(parse_sym_entry_ptr_t) formals = core_list_new(parse_sym_entry_ptr_t);
    parse_sym_entry_t *rest = nullptr;
    if (function->n_params != count && wrapper->config_helper)
        collect_ir_parameters(lower->grammar, child_nt(lower->grammar, wrapper->config_helper,
            CORE_STRING_STATIC("func-type-signature")), &formals, &rest);
    bool ok = (function->n_params == count || formals.len == count) && ((th_kind_of(th_resolve(type)) == TH_RECORD
        && th_record_len(th_resolve(type)) == count) || (!count && th_is_nil(th_resolve(type))));
    for (size_t k = 0; ok && k < keywords->len; k++) {
        core_string_t name = keywords->data[k].name;
        bool known = false;
        for (size_t p = 0; p < count; p++)
            if (core_string_eq(name, (formals.len ? formals.data[p]->name : function->params[p]->name))) known = true;
        if (!known) {
            construction_error(context, visit, CORE_STRING_STATIC("unknown wrapper configuration argument"));
            ok = false;
        }
    }
    size_t matched = 0;
    for (size_t p = 0; ok && p < count; p++) {
        core_string_t name = (formals.len ? formals.data[p]->name : function->params[p]->name);
        parse_tree_t *expression = nullptr;
        size_t matches = 0;
        for (size_t k = 0; k < keywords->len; k++)
            if (core_string_eq(keywords->data[k].name, name)) {
                expression = keywords->data[k].expression;
                matches++;
            }
        matched += matches;
        if (matches > 1 || (!matches && !ir_func_parameter_is_optional(function, (uint32_t)p))) {
            construction_error(context, visit, matches > 1
                ? CORE_STRING_STATIC("duplicate wrapper configuration argument")
                : CORE_STRING_STATIC("missing required wrapper configuration argument"));
            ok = false;
            break;
        }
        ir_value_t *value = expression ? ir_lower_node_value(context, expression) : nullptr;
        const th_member *member = nullptr;
        for (size_t f = 0; f < th_record_len(th_resolve(type)); f++) {
            const th_member *candidate = th_record_member(th_resolve(type), f);
            if (core_string_eq(candidate->name, name)) member = candidate;
        }
        const th_param *formal = th_func_param(signature, p);
        if (!member || !formal || (expression && !value)) { ok = false; break; }
        if (value && formal->mode == TH_CONSUME) {
            value = n00bb_emit_deferred_consume(context, visit->grammar, lower->unit, expression, value);
            value = value ? n00bb_resolve_deferred_consume(context, value, TH_CONSUME) : nullptr;
            if (!value) { ok = false; break; }
        }
        th_param concrete = *formal;
        concrete.type = member->type;
        core_list_push(parameters, concrete);
        core_list_push(values, value);
    }
    if (ok && matched != keywords->len) {
        construction_error(context, visit, CORE_STRING_STATIC("unknown wrapper configuration argument"));
        ok = false;
    }
    th_type *concrete = ok ? th_func_with_error(ir_module_types(context->module), type,
        nullptr, parameters.data, parameters.len, nullptr, nullptr, 0) : nullptr;
    ir_instr_t *call = concrete ? ir_lower_emit_instruction(context, IR_OP_CALL, span) : nullptr;
    ok = call && ir_lower_set_temp_dest(context, call, CORE_STRING_STATIC("__wrap_config_"), type)
        && ir_instr_operand_value(call, callee) && ir_instr_set_call_signature(call, concrete);
    for (size_t p = 0; ok && p < values.len; p++)
        ok = values.data[p] ? ir_instr_operand_value(call, values.data[p]) : ir_instr_operand_missing(call);
    core_list_free(values);
    core_list_free(parameters);
    core_list_free(formals);
    return ok ? call->dest : nullptr;
}

ir_lower_result_t
n00bb_lower_wrapper_new(ir_lower_context_t *context, parse_visit_t *visit,
                        th_type *result_type, ir_span_t span)
{
    n00bb_lower_context_t *lower = context->user;
    n00bb_tu_state_t *state = tu_state(lower->unit);
    th_ctx *types = ir_module_types(context->module);
    if (!th_is_closed(types, result_type)
        && !ir_annot_set_bool(ir_module_ctx(context->module), &context->function->annots,
            N00BB_WRAP_SPECIALIZE_KEY, true))
        return lower_internal(context, span, "could not retain generic wrapper construction requirements");
    ir_value_t *previous_context = lower->wrapper_context;
    ir_instr_t *boundary = ir_lower_emit_instruction(context, IR_OP_UNDEF, span);
    if (!boundary || !ir_lower_set_temp_dest(context, boundary,
        CORE_STRING_STATIC("__wrap_context_"), th_name(types, CORE_STRING_STATIC("nil"))))
        return lower_internal(context, span, "could not establish wrapper construction context");
    if (!ir_annot_set(ir_module_ctx(context->module), &boundary->annots,
        (ir_annot_t){.key = N00BB_WRAP_CONSTRUCTED_TYPE_KEY, .kind = IR_ANNOT_TYPE, .t = result_type}))
        return lower_internal(context, span, "could not retain wrapper application identity");
    lower->wrapper_context = boundary->dest;
    core_list_t(constructor_layer_t) layers = core_list_new(constructor_layer_t);
    n00bb_call_plan_t arguments = {.grammar = lower->grammar,
        .positional = core_list_new(n00bb_call_argument_t), .keywords = core_list_new(n00bb_call_argument_t)};
    n00bb_call_plan_collect(&arguments, child_nt(lower->grammar, visit->node, CORE_STRING_STATIC("call-args")));
    th_type *base = result_type;
    for (;;) {
        const n00bb_wrap_declaration_t *wrapper = n00bb_wrap_declaration(n00bb_nominal_symbol(state->link_analysis, base, nullptr));
        if (!wrapper) break;
        th_type *fields = wrapper->config ? th_fields_record(types, base) : nullptr;
        th_type *config_type = fields ? th_record_lookup(fields, CORE_STRING_STATIC("__wrap_config")) : nullptr;
        core_list_push(layers, ((constructor_layer_t){.config_type = config_type, .wrapper = wrapper,
            .arguments = core_list_new(n00bb_call_argument_t)}));
        const th_arg *inner = th_named_arg(th_resolve(base), 0);
        if (!inner) break;
        base = inner->type;
    }
    n00bb_written_call_t inner = {0};
    bool routed = constructor_route(context, visit, &layers, base, &arguments, &inner);
    core_list_t(n00bb_ir_value_ptr_t) configs = core_list_new(n00bb_ir_value_ptr_t);
    bool ok = routed;
    th_type *current = result_type;
    for (size_t depth = 0; ok; depth++) {
        parse_sym_entry_t *symbol = n00bb_nominal_symbol(state->link_analysis, current, nullptr);
        const n00bb_wrap_declaration_t *wrapper = n00bb_wrap_declaration(symbol);
        if (!wrapper) break;
        if (!n00bb_wrap_function_handlers(wrapper)) {
            construction_error(context, visit, CORE_STRING_STATIC("wrapper construction and handler composition are not implemented yet"));
            ok = false;
            break;
        }
        const th_arg *argument = th_named_nargs(th_resolve(current)) == 1
            ? th_named_arg(th_resolve(current), 0) : nullptr;
        if (!argument || argument->kind != TH_ARG_TYPE) { ok = false; break; }

        ir_value_t *config = nullptr;
        if (wrapper->config) {
            config = layers.data[depth].config_type ? emit_config(context, visit, wrapper,
                layers.data[depth].config_type, &layers.data[depth].arguments, span) : nullptr;
            ok = config != nullptr;
        }
        core_list_push(configs, config);
        current = argument->type;
    }
    const n00bb_written_call_t *previous_arguments = lower->constructor_arguments;
    lower->constructor_arguments = &inner;
    ir_lower_result_t result = ok
        ? construct_layer(context, visit, result_type, span, configs.data, 0)
        : (ir_lower_result_t){.status = IR_LOWER_FAILED};
    lower->wrapper_context = previous_context;
    lower->constructor_arguments = previous_arguments;
    for (size_t l = 0; l < layers.len; l++) core_list_free(layers.data[l].arguments);
    core_list_free(layers);
    core_list_free(inner.keywords);
    n00bb_call_plan_free(&arguments);
    core_list_free(configs);
    return result;
}

