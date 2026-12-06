#include "lower_internal.h"
#include "compiler_wrap.h"

static bool
matching_needs_evidence(n00bb_link_analysis_t *analysis, ir_func_t *function)
{
    ir_annot_t *wrapped = ir_annot_get(&function->annots, N00BB_WRAP_OPERATION_TYPE_KEY);
    parse_sym_entry_t *symbol = wrapped ? n00bb_nominal_symbol(analysis, wrapped->t, nullptr) : nullptr;
    const n00bb_wrap_declaration_t *wrapper = n00bb_wrap_declaration(symbol);
    return wrapper && wrapper->clause_count
        && th_is_closed(ir_ctx_types(analysis->ir_context), function->type)
        && !ir_annot_get(&function->annots, N00BB_WRAP_EVIDENCE_KEY);
}

#include "ir/pass.h"

typedef struct {
    ir_func_t *function;
    th_type *signature;
} wrapper_match_work_t;
core_list_decl(wrapper_match_work_t);

typedef struct {
    th_ctx *types;
    th_type **variables;
    th_type **arguments;
    size_t count;
} wrapper_match_types_t;

static void
matching_enqueue(n00bb_link_analysis_t *analysis,
                  core_list_t(wrapper_match_work_t) *pending,
                  ir_func_t *function, th_type *signature)
{
    function = function ? n00bb_cached_body(function) : nullptr;
    if (!function) return;
    th_ctx *types = ir_ctx_types(analysis->ir_context);
    if (!signature || !th_is_closed(types, signature)) signature = nullptr;
    for (size_t i = 0; i < pending->len; i++) {
        wrapper_match_work_t work = pending->data[i];
        if (work.function != function) continue;
        if ((!work.signature && !signature)
            || (work.signature && signature
                && th_hash(types, work.signature) == th_hash(types, signature))) return;
    }
    core_list_push(*pending, ((wrapper_match_work_t){function, signature}));
}

static th_type *
matching_type(const wrapper_match_types_t *context, th_type *type)
{
    return type && context->count ? th_type_clone_replacing(context->types, type,
        (const th_type *const *)context->variables, context->arguments, context->count) : type;
}

static wrapper_match_types_t
matching_types(n00bb_link_analysis_t *analysis, wrapper_match_work_t work)
{
    wrapper_match_types_t context = {.types = ir_ctx_types(analysis->ir_context)};
    if (!work.signature || th_is_closed(context.types, work.function->type)) return context;
    context.count = th_free_vars(context.types, work.function->type, &context.variables);
    context.arguments = core_alloc_array(th_type *, context.count);
    for (size_t i = 0; i < context.count; i++) context.arguments[i] = th_var(context.types);
    th_type *signature = matching_type(&context, work.function->type);
    if (!signature || !th_match(signature, work.signature)) context.count = 0;
    return context;
}

typedef struct {
    th_type *type;
    core_translation_unit_t *unit;
    ir_span_t span;
} wrapper_application_t;
core_list_decl(wrapper_application_t);

static bool
matching_constant_bool(ir_value_t *value, bool *out)
{
    for (size_t depth = 0; value && value->def && depth < 32; depth++) {
        ir_instr_t *instruction = value->def;
        if (instruction->op == IR_OP_CONST && instruction->n_operands == 1
            && instruction->operands[0].kind == IR_OPD_CONST
            && !instruction->operands[0].lit.is_float) {
            *out = instruction->operands[0].lit.i.mag != 0;
            return true;
        }
        if ((instruction->op != IR_OP_COPY && instruction->op != IR_OP_CAST)
            || instruction->n_operands != 1) return false;
        value = ir_operand_value(&instruction->operands[0]);
    }
    return false;
}

static void
matching_application(n00bb_link_analysis_t *analysis, th_type *type,
                     core_translation_unit_t *unit, ir_span_t span,
                     core_list_t(wrapper_application_t) *applications)
{
    if (!type || !th_is_closed(ir_ctx_types(analysis->ir_context), type)) return;
    while (type) {
        parse_sym_entry_t *symbol = n00bb_nominal_symbol(analysis, type, nullptr);
        if (!n00bb_wrap_declaration(symbol)) return;
        bool found = false;
        ir_module_t *module = unit_module(tu_state(unit));
        for (size_t a = 0; a < applications->len; a++)
            if (ir_type_eq(module, applications->data[a].type, type)) found = true;
        if (!found) core_list_push(*applications, ((wrapper_application_t){type, unit, span}));
        const th_arg *inner = th_named_nargs(th_resolve(type)) == 1
            ? th_named_arg(th_resolve(type), 0) : nullptr;
        type = inner && inner->kind == TH_ARG_TYPE ? inner->type : nullptr;
    }
}

static void
matching_operation(n00bb_link_analysis_t *analysis, ir_func_t *function,
                   core_translation_unit_t *unit, ir_span_t span,
                   core_list_t(n00bb_ir_func_ptr_t) *operations,
                   core_dict_t *seen, core_list_t(wrapper_application_t) *applications)
{
    while (function) {
        ir_annot_t *wrapped = ir_annot_get(&function->annots, N00BB_WRAP_OPERATION_TYPE_KEY);
        if (!wrapped || wrapped->kind != IR_ANNOT_TYPE) {
            ir_annot_t *origin = ir_annot_get(&function->annots, N00BB_WRAP_CALL_ORIGIN_KEY);
            if (!origin || origin->kind != IR_ANNOT_VALUE || !origin->v
                || !core_dict_add(seen, function, function)) return;
            function = n00bb_cached_body(origin->v->owner);
            continue;
        }
        matching_application(analysis, wrapped->t, unit, span, applications);
        if (!core_dict_add(seen, function, function)) return;
        core_list_push(*operations, function);
        ir_annot_t *target = ir_annot_get(&function->annots, N00BB_WRAP_CALL_TARGET_KEY)
            ? ir_annot_get(&function->annots, N00BB_WRAP_BOUND_TARGET_KEY) : nullptr;
        if (!target) target = ir_annot_get(&function->annots, N00BB_WRAP_OPERATION_TARGET_KEY);
        function = target && target->kind == IR_ANNOT_VALUE && target->v ? target->v->owner : nullptr;
        function = function ? n00bb_cached_body(function) : nullptr;
    }
}

typedef struct {
    core_buffer_t text;
} wrapper_report_t;
core_list_decl(wrapper_report_t);

static bool
matching_has_clause(const core_list_t(n00bb_ir_func_ptr_t) *operations, th_type *type, size_t clause)
{
    for (size_t f = 0; f < operations->len; f++) {
        ir_func_t *operation = operations->data[f];
        ir_annot_t *wrapped = ir_annot_get(&operation->annots, N00BB_WRAP_OPERATION_TYPE_KEY);
        ir_annot_t *selected = ir_annot_get(&operation->annots, N00BB_WRAP_SELECTED_CLAUSE_KEY);
        if (wrapped && selected && selected->kind == IR_ANNOT_INT && selected->i.mag == clause
            && ir_type_eq(operation->owner, type, wrapped->t)) return true;
    }
    return false;
}

static void
matching_effect_names(core_buffer_t *text, uint64_t bits)
{
    bool any = false;
    for (size_t e = 0; e < n00bb_effect_name_count(); e++) {
        const n00bb_effect_name_t *effect = n00bb_effect_name_at(e);
        if (effect->group || !(effect->bits & bits)) continue;
        if (any) core_buffer_printf(text, ", ");
        core_buffer_append_string(text, effect->name);
        any = true;
    }
    if (!any) core_buffer_printf(text, "none");
}

static void
matching_roles(core_buffer_t *text, uint8_t role)
{
    core_buffer_printf(text, "reads=%s writes=%s lends=%s", role & N00BB_ROLE_READS ? "true" : "false",
        role & N00BB_ROLE_WRITES ? "true" : "false", role & N00BB_ROLE_LENDS ? "true" : "false");
}

static int
matching_report_order(const void *left, const void *right)
{
    return core_string_cmp(core_buffer_string(&((const wrapper_report_t *)left)->text),
        core_buffer_string(&((const wrapper_report_t *)right)->text));
}

static bool
matching_explain(n00bb_link_analysis_t *analysis,
                 const core_list_t(wrapper_application_t) *applications,
                 const core_list_t(n00bb_ir_func_ptr_t) *operations)
{
    ir_summaries_t *summaries = n00bb_wrapper_stage_summaries(analysis, nullptr, nullptr);
    if (!summaries) return false;
    core_list_t(wrapper_report_t) reports = core_list_new(wrapper_report_t);
    for (size_t a = 0; a < applications->len; a++) {
        wrapper_application_t application = applications->data[a];
        wrapper_report_t report = {0};
        core_buffer_t *text = &report.text;
        core_string_t type = n00bb_print_type(ir_ctx_types(analysis->ir_context), application.type);
        core_buffer_printf(text, "wrapper %.*s\n", (int)type.u8_bytes, type.data);
        core_buffer_printf(text, "  application in %.*s:%u:%u\n", (int)application.unit->module.identifier.u8_bytes,
            application.unit->module.identifier.data, application.span.start_line, application.span.start_col);
        parse_sym_entry_t *symbol = n00bb_nominal_symbol(analysis, application.type, nullptr);
        const n00bb_wrap_declaration_t *wrapper = n00bb_wrap_declaration(symbol);
        for (size_t c = 0; wrapper && c < wrapper->clause_count; c++)
            if (wrapper->clauses[c].required)
                core_buffer_printf(text, "  required clause %zu: %s\n", c + 1,
                    matching_has_clause(operations, application.type, c) ? "matched" : "no reachable match");
        size_t bindings = 0;
        core_list_t(wrapper_report_t) bodies = core_list_new(wrapper_report_t);
        for (size_t f = 0; f < operations->len; f++) {
            ir_func_t *operation = operations->data[f];
            ir_annot_t *wrapped = ir_annot_get(&operation->annots, N00BB_WRAP_OPERATION_TYPE_KEY);
            if (!wrapped || !ir_type_eq(operation->owner, application.type, wrapped->t)) continue;
            bindings++;
            wrapper_report_t body = {0};
            core_buffer_t *out = &body.text;
            ir_func_t *base = operation;
            core_dict_t seen;
            core_dict_init(&seen, nullptr, nullptr);
            core_buffer_t order = {0};
            while (base && core_dict_add(&seen, base, base)) {
                ir_annot_t *layer = ir_annot_get(&base->annots, N00BB_WRAP_OPERATION_TYPE_KEY);
                if (!layer) break;
                core_string_t layer_name = n00bb_print_type(ir_ctx_types(analysis->ir_context), layer->t);
                core_buffer_printf(&order, "%.*s -> ", (int)layer_name.u8_bytes, layer_name.data);
                ir_annot_t *target = ir_annot_get(&base->annots, N00BB_WRAP_CALL_TARGET_KEY)
                    ? ir_annot_get(&base->annots, N00BB_WRAP_BOUND_TARGET_KEY) : nullptr;
                if (!target) target = ir_annot_get(&base->annots, N00BB_WRAP_OPERATION_TARGET_KEY);
                base = target && target->v ? n00bb_cached_body(target->v->owner) : nullptr;
            }
            core_dict_free(&seen);
            bool storage = ir_annot_get(&operation->annots, N00BB_WRAP_STORAGE_KIND_KEY) != nullptr;
            core_string_t owner = storage ? CORE_STRING_STATIC("storage")
                : base ? ir_module_name(base->owner) : CORE_STRING_STATIC("unknown");
            core_string_t name = storage ? n00bb_storage_target_name((n00bb_storage_target_t)ir_annot_get(&operation->annots, N00BB_WRAP_STORAGE_KIND_KEY)->i.mag)
                : base ? n00bb_function_root(base->name) : CORE_STRING_STATIC("unknown");
            core_buffer_printf(out, "  operation %.*s.%.*s\n", (int)owner.u8_bytes, owner.data, (int)name.u8_bytes, name.data);
            if (base && !storage) core_buffer_printf(out, "    definition at %.*s:%u:%u\n", (int)owner.u8_bytes, owner.data,
                base->span.start_line, base->span.start_col);
            ir_annot_t *call_signature = ir_annot_get(&operation->annots, N00BB_WRAP_CALL_SIGNATURE_KEY);
            core_string_t signature = n00bb_print_type(ir_ctx_types(analysis->ir_context),
                call_signature ? call_signature->t : operation->type);
            core_buffer_printf(out, "    signature: %.*s\n", (int)signature.u8_bytes, signature.data);
            uint32_t participant = n00bb_wrapper_participant(operation);
            core_string_t parameter = participant < operation->n_params ? operation->params[participant]->name : CORE_STRING_STATIC("unknown");
            if (!call_signature) core_buffer_printf(out, "    participant: %.*s (index %u)\n", (int)parameter.u8_bytes, parameter.data, participant);
            core_string_t binding = ir_module_name(operation->owner);
            if (call_signature) {
                ir_annot_t *selected = ir_annot_get(&operation->annots, N00BB_WRAP_SELECTED_CLAUSE_KEY);
                core_string_t scope = selected && selected->i.mag < wrapper->clause_count
                    ? wrapper->clauses[selected->i.mag].scope : CORE_STRING_STATIC("implementation");
                if (!scope.u8_bytes) scope = CORE_STRING_STATIC("implementation");
                core_buffer_printf(out, "    binding in %.*s; scope: call %.*s\n", (int)binding.u8_bytes, binding.data,
                    (int)scope.u8_bytes, scope.data);
                core_string_t file = ir_file_path(operation->owner, operation->span.file);
                core_buffer_printf(out, "    call site: %.*s:%u:%u\n", (int)file.u8_bytes, file.data,
                    operation->span.start_line, operation->span.start_col);
            } else core_buffer_printf(out, "    binding in %.*s; scope: function boundary\n", (int)binding.u8_bytes, binding.data);
            core_string_t order_text = core_buffer_string(&order);
            core_buffer_printf(out, "    entry order: %.*s%.*s.%.*s; exit order: reverse\n",
                (int)order_text.u8_bytes, order_text.data, (int)owner.u8_bytes, owner.data, (int)name.u8_bytes, name.data);
            core_buffer_release(&order);
            ir_annot_t *before_role = ir_annot_get(&operation->annots, N00BB_WRAP_INNER_ROLE_KEY);
            ir_annot_t *before_effects = ir_annot_get(&operation->annots, N00BB_WRAP_INNER_EFFECTS_KEY);
            ir_summary_t *composed = ir_summary_for(summaries, operation);
            uint8_t role = n00bb_parameter_role(operation, composed, n00bb_wrapper_participant(operation));
            uint64_t effects = composed ? ir_summary_effect_bits(composed) : 0;
            if (before_role && before_effects) {
                core_buffer_printf(out, "    self before: "); matching_roles(out, (uint8_t)before_role->i.mag); core_buffer_putc(out, '\n');
                core_buffer_printf(out, "    effects before: "); matching_effect_names(out, before_effects->i.mag); core_buffer_putc(out, '\n');
                core_buffer_printf(out, "    introduced self roles: "); matching_roles(out, role & ~(uint8_t)before_role->i.mag); core_buffer_putc(out, '\n');
                core_buffer_printf(out, "    introduced effects: "); matching_effect_names(out, effects & ~before_effects->i.mag); core_buffer_putc(out, '\n');
            }
            core_buffer_printf(out, storage ? "    request composed: " : "    self composed: ");
            matching_roles(out, storage ? n00bb_parameter_role(operation, composed, 0) : role);
            core_buffer_putc(out, '\n');
            core_buffer_printf(out, "    effects composed: "); matching_effect_names(out, effects); core_buffer_putc(out, '\n');
            ir_annot_t *evidence = ir_annot_get(&operation->annots, N00BB_WRAP_EVIDENCE_KEY);
            if (evidence && evidence->kind == IR_ANNOT_STR) core_buffer_append_string(out, evidence->s);
            else if (ir_annot_get(&operation->annots, N00BB_WRAP_SELECTED_CLAUSE_KEY))
                core_buffer_printf(out, "    selection evidence unavailable: rebuild the defining module\n");
            else core_buffer_printf(out, "    forwarding layer: no selected interception clauses\n");
            core_list_push(bodies, body);
        }
        qsort(bodies.data, bodies.len, sizeof(*bodies.data), matching_report_order);
        for (size_t b = 0; b < bodies.len; b++) {
            if (b + 1 == bodies.len || matching_report_order(&bodies.data[b], &bodies.data[b + 1]))
                core_buffer_append_string(text, core_buffer_string(&bodies.data[b].text));
            core_buffer_release(&bodies.data[b].text);
        }
        core_list_free(bodies);
        if (!bindings) core_buffer_printf(text, "  no reachable operation bindings\n");
        core_list_push(reports, report);
    }
    qsort(reports.data, reports.len, sizeof(*reports.data), matching_report_order);
    for (size_t r = 0; r < reports.len; r++) {
        core_string_t text = core_buffer_string(&reports.data[r].text);
        fwrite(text.data, 1, text.u8_bytes, stdout);
        core_buffer_release(&reports.data[r].text);
    }
    core_list_free(reports);
    ir_summaries_free(summaries);
    return true;
}

static bool
matching_finalizer(n00bb_link_analysis_t *analysis, core_translation_unit_t *unit,
                   ir_func_t *caller, th_type *type,
                   core_list_t(wrapper_match_work_t) *pending, bool *discovered)
{
    th_ctx *types = ir_ctx_types(analysis->ir_context);
    if (!type || !th_is_closed(types, type)) return true;
    th_env_method_t method = {0};
    if (!n00bb_type_finalizer(unit, type, &method)) return true;
    n00bb_lower_context_t *lower = n00bb_solved_lower_new(analysis, analysis->grammar, unit);
    ir_lower_context_t context = {.module = caller->owner, .function = caller, .user = lower};
    ir_module_t *owner = nullptr;
    ir_func_t *target = lower ? n00bb_record_field_method(&context, &method, &owner) : nullptr;
    target = target ? n00bb_cached_body(target) : nullptr;
    th_type *nil = th_name(types, CORE_STRING_STATIC("nil"));
    th_param parameter = {.mode = TH_CONSUME, .type = th_ind(types, 0, type)};
    th_type *signature = th_func_with_error(types, nil, nil, &parameter, 1, nullptr, nullptr, 0);
    ir_func_t *instance = target && signature ? n00bb_wrapper_instance(analysis, target, signature) : nullptr;
    bool built = instance && ir_annot_bool(&instance->annots, CORE_STRING_STATIC("n00bb.wrapper-finalizer-built"));
    bool ok = instance && n00bb_generate_wrapper_finalizer(analysis, instance);
    if (ok) {
        *discovered |= !built && ir_annot_bool(&instance->annots, CORE_STRING_STATIC("n00bb.wrapper-finalizer-built"));
        matching_enqueue(analysis, pending, instance, signature);
    }
    core_free(lower);
    return ok;
}

bool
n00bb_validate_wrapper_matches(n00bb_link_analysis_t *analysis,
                               core_list_t(core_translation_unit_ptr_t) *units,
                               core_diagnostics_t *diagnostics)
{
    if (!analysis->has_wrappers && !analysis->wrappers_explain) return true;
    core_list_t(n00bb_ir_func_ptr_t) roots = core_list_new(n00bb_ir_func_ptr_t);
    core_list_t(wrapper_match_work_t) pending = core_list_new(wrapper_match_work_t);
    core_list_t(n00bb_ir_func_ptr_t) operations = core_list_new(n00bb_ir_func_ptr_t);
    core_list_t(wrapper_application_t) applications = core_list_new(wrapper_application_t);
    core_dict_t operation_set;
    core_dict_init(&operation_set, nullptr, nullptr);
    bool ok = n00bb_collect_program_roots(analysis, units, diagnostics, &roots);
    for (size_t f = 0; f < roots.len; f++) matching_enqueue(analysis, &pending, roots.data[f], roots.data[f]->type);
    bool discovered = false;
    for (size_t f = 0; ok && f < pending.len; f++) {
        ir_func_t *function = pending.data[f].function;
        if (!function->n_blocks) continue;
        core_translation_unit_t *unit = n00bb_unit_for_function(analysis, function);
        if (!unit) continue;
        wrapper_match_types_t context = matching_types(analysis, pending.data[f]);
        core_list_t(n00bb_ir_block_ptr_t) blocks = core_list_new(n00bb_ir_block_ptr_t);
        core_dict_t visited;
        core_dict_init(&visited, nullptr, nullptr);
        core_list_push(blocks, function->blocks[0]);
        matching_operation(analysis, function, unit, function->span, &operations, &operation_set, &applications);
        for (size_t b = 0; b < blocks.len; b++) {
            ir_block_t *block = blocks.data[b];
            if (!core_dict_add(&visited, block, block)) continue;
            for (uint32_t i = 0; i < block->n_instrs; i++) {
                ir_instr_t *instruction = block->instrs[i];
                if (instruction->op == IR_OP_ALLOC_USING
                    && th_is_closed(context.types, function->type)
                    && !ir_annot_bool(&instruction->annots, N00BB_WRAP_STORAGE_BOUND_KEY))
                    discovered = true;
                ir_annot_t *constructed = ir_annot_get(&instruction->annots, N00BB_WRAP_CONSTRUCTED_TYPE_KEY);
                if (constructed && constructed->kind == IR_ANNOT_TYPE) {
                    th_type *type = matching_type(&context, constructed->t);
                    matching_application(analysis, type, unit, instruction->span, &applications);
                    if (!matching_finalizer(analysis, unit, function, type, &pending, &discovered)) {
                        ok = false;
                        break;
                    }
                }
                if (instruction->op == IR_OP_TRAIT_METHOD && instruction->n_operands == 4
                    && instruction->operands[1].kind == IR_OPD_NAME) {
                    ir_value_t *receiver = ir_operand_value(&instruction->operands[2]);
                    th_type *type = receiver ? matching_type(&context, receiver->type) : nullptr;
                    ir_func_t *operation = type && th_is_closed(context.types, type)
                        ? n00bb_wrapper_operation(analysis, type, instruction->operands[1].name, SIZE_MAX) : nullptr;
                    if (operation && instruction->dest)
                        operation = n00bb_wrapper_instance(analysis, operation,
                            matching_type(&context, instruction->dest->type));
                    if (operation) {
                        matching_operation(analysis, operation, unit, instruction->span, &operations, &operation_set, &applications);
                        matching_enqueue(analysis, &pending, operation, operation->type);
                        discovered |= matching_needs_evidence(analysis, operation);
                    }
                }
                for (uint32_t o = 0; o < instruction->n_operands; o++) {
                    ir_value_t *value = ir_operand_value(&instruction->operands[o]);
                    if (!value || value->kind != IR_VAL_FUNC || !value->owner) continue;
                    ir_func_t *target = n00bb_cached_body(value->owner);
                    if (!target) continue;
                    th_type *signature = instruction->op == IR_OP_CALL && o == 0
                        ? ir_instr_call_signature(instruction) : value->type;
                    signature = matching_type(&context, signature);
                    target = n00bb_wrapper_instance(analysis, target, signature);
                    if (!target) { ok = false; continue; }
                    matching_operation(analysis, target, unit, instruction->span, &operations, &operation_set, &applications);
                    matching_enqueue(analysis, &pending, target, signature);
                    discovered |= matching_needs_evidence(analysis, target);
                }
            }
            ir_instr_t *terminator = ir_block_terminator(block);
            bool condition = false;
            bool constant = terminator && terminator->op == IR_OP_BRANCH && terminator->n_operands
                && matching_constant_bool(ir_operand_value(&terminator->operands[0]), &condition);
            for (uint32_t s = 0; terminator && s < ir_succ_count(terminator); s++) {
                if (constant && s != (condition ? 0u : 1u)) continue;
                ir_block_t *successor = ir_succ_at(terminator, s);
                if (successor) core_list_push(blocks, successor);
            }
        }
        core_dict_free(&visited);
        core_list_free(blocks);
        core_free(context.arguments);
    }
    if (discovered) {
        core_dict_free(&operation_set);
        core_list_free(roots);
        core_list_free(pending);
        core_list_free(operations);
        core_list_free(applications);
        return n00bb_weave_function_wrappers(analysis)
            && n00bb_validate_wrapper_matches(analysis, units, diagnostics);
    }
    if (ok && analysis->wrappers_explain) ok = matching_explain(analysis, &applications, &operations);
    for (size_t a = 0; ok && a < applications.len; a++) {
        wrapper_application_t application = applications.data[a];
        parse_sym_entry_t *symbol = n00bb_nominal_symbol(analysis, application.type, nullptr);
        const n00bb_wrap_declaration_t *wrapper = n00bb_wrap_declaration(symbol);
        const th_arg *inner = th_named_nargs(th_resolve(application.type)) == 1
            ? th_named_arg(th_resolve(application.type), 0) : nullptr;
        if (!wrapper || !inner || inner->kind != TH_ARG_TYPE
            || !n00bb_wrap_validate_inner(application.unit, nullptr, symbol, inner->type)
            || !n00bb_wrap_validate_bounds(application.unit, nullptr, symbol, inner->type)) {
            ok = false;
            continue;
        }
        for (size_t c = 0; wrapper && c < wrapper->clause_count; c++) {
            if (!wrapper->clauses[c].required) continue;
            if (matching_has_clause(&operations, application.type, c)) continue;
            core_buffer_t message = {0};
            core_string_t type = n00bb_print_type(ir_ctx_types(analysis->ir_context), application.type);
            core_buffer_printf(&message, "required wrapper clause %zu has no reachable matching operation for %.*s",
                c + 1, (int)type.u8_bytes, type.data);
            n00bb_report(core_translation_unit_diagnostics(application.unit), application.unit,
                N00B_DIAG_WRAPPER_DECLARATION, n00bb_span_location(application.span), N00B_TEXT_WRAPPER_DETAIL,
                N00BB_ARGS(ARG_TEXT(core_buffer_string(&message))));
            core_buffer_release(&message);
            ok = false;
        }
    }
    core_dict_free(&operation_set);
    core_list_free(roots);
    core_list_free(pending);
    core_list_free(operations);
    core_list_free(applications);
    return ok;
}
