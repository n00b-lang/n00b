#include "lower/lower_internal.h"
#include "compiler_wrap.h"
#include "ir/doms.h"

static uint8_t *
initialization_entries(ir_func_t *function)
{
    uint8_t *entries = core_alloc_array(uint8_t, function->n_blocks);
    if (!entries || !function->n_blocks) return entries;
    entries[0] = 1;
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t b = 0; b < function->n_blocks; b++) {
            uint8_t state = entries[b];
            if (!state) continue;
            ir_block_t *block = function->blocks[b];
            for (uint32_t i = 0; i < block->n_instrs; i++)
                if (block->instrs[i]->op == IR_OP_CALL && ir_annot_get(&block->instrs[i]->annots, N00BB_WRAP_CHAIN_KEY)) state = 2;
            ir_instr_t *terminator = ir_block_terminator(block);
            for (uint32_t e = 0; terminator && e < ir_succ_count(terminator); e++) {
                ir_block_t *next = ir_succ_at(terminator, e);
                if (!next || (entries[next->index] | state) == entries[next->index]) continue;
                entries[next->index] |= state;
                changed = true;
            }
        }
    }
    return entries;
}

static bool
validate_hook_initialization(n00bb_link_analysis_t *analysis,
                             core_translation_unit_t *unit, ir_func_t *function)
{
    bool arguments = ir_annot_bool(&function->annots, N00BB_WRAP_ARGUMENTS_FUNCTION_KEY);
    ir_annot_t *kind = ir_annot_get(&function->annots, N00BB_WRAP_STORAGE_KIND_KEY);
    bool initializing = kind && kind->i.mag == N00BB_STORAGE_INITIALIZE
        && ir_annot_get(&function->annots, N00BB_WRAP_HANDLER_TYPE_KEY);
    if (!arguments && !initializing && (!core_string_starts_with(function->name, CORE_STRING_STATIC("$wrap_"))
        || ir_annot_get(&function->annots, N00BB_WRAP_HANDLER_TYPE_KEY)
        || ir_annot_get(&function->annots, N00BB_WRAP_OPERATION_TYPE_KEY)
        || ir_annot_bool(&function->annots, N00BB_WRAP_DEFAULT_FACTORY_KEY))) return true;
    th_type *signature = th_resolve(function->type);
    if (th_kind_of(signature) != TH_FUNCTION) return true;
    if ((arguments || initializing) && !th_is_closed(ir_module_types(function->owner), signature)) return true;
    if (arguments) {
        bool active = false;
        for (size_t i = 0; !active && i < analysis->emitted_functions.len; i++)
            active = analysis->emitted_functions.data[i] == function;
        for (size_t i = 0; !active && i < analysis->cached_functions.len; i++)
            active = analysis->cached_functions.data[i] == function;
        if (!active) return true;
    }
    uint8_t *entries = initializing ? initialization_entries(function) : nullptr;
    if (initializing && !entries) return false;
    bool ok = true;
    for (uint32_t p = 0; p < th_func_nparams(signature); p++) {
        const th_param *parameter = th_func_param(signature, p);
        ir_annot_t *argument = p < function->n_params
            ? ir_annot_get(&function->params[p]->annots, N00BB_WRAP_HANDLER_ARGUMENT_KEY) : nullptr;
        bool receiver = initializing && !ir_annot_bool(&function->annots, N00BB_WRAPPED_CONSTRUCTOR_KEY)
            && argument && argument->i.mag == 0;
        if (!parameter || (parameter->mode != TH_OUT && !receiver)) continue;
        ir_splace_t target = {.kind = IR_SPLACE_PARAM, .param = p, .type = parameter->type};
        ir_summary_state_query_t *query = receiver ? nullptr : ir_summary_state_query(analysis->summaries,
            function, &target, IR_PATH_UNPASSED);
        size_t scope = ir_analysis_scope_begin();
        ir_places_t *places = ir_func_places(function);
        ir_summary_facts_t *facts = group_facts(analysis, function, false);
        for (uint32_t b = 0; b < function->n_blocks; b++) {
            ir_block_t *block = function->blocks[b];
            uint8_t phase = receiver ? entries[b] : 0;
            for (uint32_t i = 0; i < block->n_instrs; i++) {
                ir_instr_t *instruction = block->instrs[i];
                if (receiver && instruction->op == IR_OP_CALL && ir_annot_get(&instruction->annots, N00BB_WRAP_CHAIN_KEY)) phase = 2;
                if (receiver && !(phase & 1)) continue;
                bool returns = !receiver && instruction->op == IR_OP_RETURN;
                bool reads = instruction->op == IR_OP_CALL
                    && ((arguments || receiver)
                        ? ir_summary_call_reads_entry(analysis->summaries, function, instruction, &target)
                        : facts && ir_summary_facts_call_reads_entry(facts, instruction, &target));
                uint32_t first = 0;
                uint32_t count = ir_places_accesses_of(places, instruction, &first);
                for (uint32_t a = 0; !reads && a < count; a++) {
                    const ir_access_t *access = ir_places_access_at(places, first + a);
                    if (access->kind != IR_ACCESS_LOAD) continue;
                    const uint32_t *ids = ir_places_access_places(places, access);
                    for (uint32_t n = 0; !reads && n < access->count; n++) {
                        ir_splace_t source;
                        reads = ir_summary_place_of(function, ir_place_at(places, ids[n]), &source)
                            && source.kind == IR_SPLACE_PARAM && source.param == p;
                    }
                }
                if (!(reads || returns) || (!receiver && !(ir_summary_state_query_at(query, instruction)
                        & IR_PATH_UNPASSED))) continue;
                n00bb_report(core_translation_unit_diagnostics(unit), unit,
                    N00B_DIAG_WRAPPER_DECLARATION, n00bb_span_location(instruction->span),
                    N00B_TEXT_WRAPPER_DETAIL, N00BB_ARGS(ARG_TEXT(receiver
                        ? CORE_STRING_STATIC("a constructor receiver may be read only after forwarding initialization")
                        : arguments ? returns ? CORE_STRING_STATIC("a wrapper handler does not initialize its out argument on every return")
                                  : CORE_STRING_STATIC("a wrapper out argument may be read before initialization")
                        : returns ? CORE_STRING_STATIC("a wrapper initialization hook does not initialize its field on every return")
                                  : CORE_STRING_STATIC("a wrapper field may be read before initialization"))));
                ok = false;
            }
        }
        ir_analysis_scope_end(scope);
        ir_summary_state_query_free(query);
    }
    core_free(entries);
    return ok;
}

static bool
validate_wrapper_type(n00bb_link_analysis_t *analysis, core_translation_unit_t *unit,
                      parse_tree_t *site, th_type *type, core_dict_t *checked)
{
    type = type ? th_resolve(type) : nullptr;
    void *key = type;
    if (!type || core_dict_contains(checked, key)) return true;
    core_dict_put(checked, key, type);
    th_kind kind = th_kind_of(type);
    bool ok = true;
    if (kind == TH_NAMED) {
        for (size_t a = 0; a < th_named_nargs(type); a++) {
            const th_arg *argument = th_named_arg(type, a);
            if (argument && argument->kind == TH_ARG_TYPE
                && !validate_wrapper_type(analysis, unit, site, argument->type, checked)) ok = false;
        }
        parse_sym_entry_t *symbol = n00bb_nominal_symbol(analysis, type, nullptr);
        if (n00bb_wrap_declaration(symbol) && th_named_nargs(type) == 1) {
            const th_arg *argument = th_named_arg(type, 0);
            if (argument && argument->kind == TH_ARG_TYPE
                && (!n00bb_wrap_validate_inner(unit, site, symbol, argument->type)
                    || !n00bb_wrap_validate_bounds(unit, site, symbol, argument->type))) ok = false;
        }
    } else if (kind == TH_INDIRECTION) {
        ok = validate_wrapper_type(analysis, unit, site, th_ind_referent(type), checked);
    } else if (kind == TH_SEQUENCE) {
        ok = validate_wrapper_type(analysis, unit, site, th_seq_elem(type), checked);
    } else if (kind == TH_RECORD) {
        for (size_t f = 0; f < th_record_len(type); f++)
            if (!validate_wrapper_type(analysis, unit, site, th_record_member(type, f)->type, checked)) ok = false;
    } else if (kind == TH_SUM) {
        for (size_t a = 0; a < th_sum_len(type); a++)
            if (!validate_wrapper_type(analysis, unit, site, th_sum_arm(type, a), checked)) ok = false;
    } else if (kind == TH_FUNCTION) {
        if (!validate_wrapper_type(analysis, unit, site, th_func_ret(type), checked)) ok = false;
        if (!validate_wrapper_type(analysis, unit, site, th_func_error(type), checked)) ok = false;
        for (size_t p = 0; p < th_func_nparams(type); p++)
            if (!validate_wrapper_type(analysis, unit, site, th_func_param(type, p)->type, checked)) ok = false;
        const th_param *rest = th_func_rest(type);
        if (rest && !validate_wrapper_type(analysis, unit, site, rest->type, checked)) ok = false;
        for (size_t k = 0; k < th_func_nkw(type); k++)
            if (!validate_wrapper_type(analysis, unit, site, th_func_kw(type, k)->type, checked)) ok = false;
    }
    return ok;
}

static bool
validate_wrapper_type_sites(n00bb_link_analysis_t *analysis, core_translation_unit_t *unit,
                            parse_tree_t *node, core_dict_t *checked)
{
    if (!node || core_tree_is_leaf(node)) return true;
    bool ok = validate_wrapper_type(analysis, unit, node, parse_tree_type(node), checked);
    for (size_t i = 0; i < core_tree_num_children(node); i++)
        if (!validate_wrapper_type_sites(analysis, unit, core_tree_child(node, i), checked)) ok = false;
    return ok;
}

static th_type *
wrapper_call_type(n00bb_link_analysis_t *analysis, const ir_instr_t *call,
                   const ir_func_t *callee, th_type *type)
{
    th_ctx *types = ir_ctx_types(analysis->ir_context);
    if (!type || th_is_closed(types, type)) return type;
    th_type *actual = ir_instr_call_signature(call);
    th_type **variables = nullptr;
    size_t count = actual ? th_free_vars(types, callee->type, &variables) : 0;
    if (!count) return type;
    th_type **arguments = core_alloc_array(th_type *, count);
    if (!arguments) return type;
    for (size_t v = 0; v < count; v++) arguments[v] = th_var(types);
    th_type *signature = th_type_clone_replacing(types, callee->type,
        (const th_type *const *)variables, arguments, count);
    th_type *result = signature && th_match(signature, actual) ? th_type_clone_replacing(types, type,
        (const th_type *const *)variables, arguments, count) : type;
    core_free(arguments);
    return result;
}

static bool
wrapper_copied_value(n00bb_link_analysis_t *analysis, const ir_instr_t *call,
                       const ir_func_t *callee, uint32_t parameter, th_type *type)
{
    th_ctx *types = ir_ctx_types(analysis->ir_context);
    type = wrapper_call_type(analysis, call, callee, type);
    if (!type || n00bb_type_reaches_shared_state(types, type)) return false;
    th_type *root = wrapper_call_type(analysis, call, callee,
        th_func_param(th_resolve(callee->type), parameter)->type);
    while (root && n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, root, nullptr))) {
        const th_arg *inner = th_named_nargs(th_resolve(root)) == 1 ? th_named_arg(th_resolve(root), 0) : nullptr;
        if (!inner || inner->kind != TH_ARG_TYPE) return false;
        root = inner->type;
    }
    return root && !th_same_type(root, type);
}

static bool
wrapper_immutable_child(n00bb_link_analysis_t *analysis, const ir_instr_t *call,
                          const ir_func_t *callee, const ir_spath_t *source)
{
    return source->depth > 1 && !(source->flags & IR_SPATH_ROOT)
        && wrapper_copied_value(analysis, call, callee, source->param,
        ir_summary_path_type(callee, source, source->depth));
}

static bool
wrapper_owned_child(n00bb_link_analysis_t *analysis, const ir_instr_t *call,
                     const ir_func_t *callee, const ir_spath_t *source)
{
    if (!ir_annot_bool(&callee->annots, N00BB_WRAP_OWNED_PARAMETERS_KEY) || source->depth < 2
        || !core_string_eq(source->steps[1], CORE_STRING_STATIC("__value"))) return false;
    const th_param *parameter = th_func_param(th_resolve(callee->type), source->param);
    if (!parameter || parameter->mode != TH_CONSUME) return false;
    th_type *type = wrapper_call_type(analysis, call, callee, parameter->type);
    th_type *signature = n00bb_wrapper_arguments_signature(type);
    th_type *representation = signature ? th_type_definition(ir_ctx_types(analysis->ir_context), type) : nullptr;
    for (size_t s = 0; representation && s < th_func_nparams(signature); s++)
        if (th_func_param(signature, s)->mode == TH_CONSUME
            && core_string_eq(source->steps[0], th_record_member(representation, s)->name)) return true;
    return false;
}

static bool wrapper_heap_confined(const ir_summary_t *summary, uint32_t origin, uint32_t parameter);

static bool
wrapper_stable_prefixes(const ir_summary_t *summary, const ir_spath_t *path)
{
    for (uint32_t f = 0; f < ir_summary_flow_count(summary, IR_SFLOW_STORES); f++) {
        const ir_spath_t *to = ir_summary_flow_to(summary, IR_SFLOW_STORES, f);
        if (to->root != path->root || to->param != path->param || to->global != path->global
            || to->depth >= path->depth) continue;
        bool prefix = true;
        for (uint32_t d = 0; prefix && d < to->depth; d++) prefix = core_string_eq(to->steps[d], path->steps[d]);
        if (!prefix) continue;
        for (uint32_t s = 0; s < ir_summary_flow_source_count(summary, IR_SFLOW_STORES); s++) {
            if (!ir_summary_flow_has(summary, IR_SFLOW_STORES, f, s, IR_SFLOW_ALIAS)) continue;
            const ir_spath_t *from = ir_summary_flow_source(summary, IR_SFLOW_STORES, s);
            if (!(from->flags & (IR_SPATH_ROOT | IR_SPATH_DEEP)) && !ir_spath_compare(from, to)) continue;
            if (from->root == IR_SPLACE_HEAP && from->param
                && wrapper_heap_confined(summary, from->param, path->param)) continue;
            return false;
        }
    }
    return true;
}

static bool
wrapper_preserves_place(const ir_summary_t *summary, ir_sflow_table_t table,
                          uint32_t flow, const ir_spath_t *source)
{
    const ir_spath_t *to = ir_summary_flow_to(summary, table, flow);
    if (table != IR_SFLOW_STORES || !source->depth
        || ((source->flags | to->flags) & (IR_SPATH_DEEP | IR_SPATH_ROOT))
        || ir_spath_compare(source, to)) return false;
    for (uint32_t d = 0; d < source->depth; d++)
        if (core_string_eq(source->steps[d], CORE_STRING_STATIC("[]"))) return false;
    return wrapper_stable_prefixes(summary, source);
}

static bool
wrapper_owned_slot(const ir_spath_t *path, uint32_t parameter)
{
    if (path->root != IR_SPLACE_PARAM || path->param != parameter || path->depth < 2
        || (path->flags & (IR_SPATH_DEEP | IR_SPATH_ROOT))
        || !core_string_eq(path->steps[0], CORE_STRING_STATIC("__value"))) return false;
    for (uint32_t d = 1; d < path->depth; d++)
        if (core_string_eq(path->steps[d], CORE_STRING_STATIC("[]"))
            || core_string_eq(path->steps[d], CORE_STRING_STATIC("__value"))) return false;
    return true;
}

static bool
wrapper_heap_confined(const ir_summary_t *summary, uint32_t origin, uint32_t parameter)
{
    core_list_t(uint32_t) pending = core_list_new(uint32_t);
    core_dict_t seen;
    core_dict_init(&seen, nullptr, nullptr);
    core_list_push(pending, origin);
    bool owned = true;
    bool anchored = false;
    for (size_t h = 0; owned && h < pending.len; h++) {
        uint32_t origin = pending.data[h];
        if (!ir_summary_heap_for(summary, origin)) { owned = false; break; }
        if (!core_dict_add(&seen, (void *)(uintptr_t)origin, (void *)(uintptr_t)1)) continue;
        ir_sflow_table_t tables[] = {IR_SFLOW_RESULTS, IR_SFLOW_STORES};
        for (size_t t = 0; owned && t < 2; t++)
            for (uint32_t s = 0; owned && s < ir_summary_flow_source_count(summary, tables[t]); s++) {
                const ir_spath_t *from = ir_summary_flow_source(summary, tables[t], s);
                if (from->root != IR_SPLACE_HEAP || from->param != origin) continue;
                for (uint32_t f = 0; owned && f < ir_summary_flow_count(summary, tables[t]); f++) {
                    if (!ir_summary_flow_has(summary, tables[t], f, s, IR_SFLOW_ALIAS)) continue;
                    const ir_spath_t *dest = ir_summary_flow_to(summary, tables[t], f);
                    if (tables[t] == IR_SFLOW_STORES && wrapper_owned_slot(dest, parameter)) anchored = true;
                    else if (tables[t] == IR_SFLOW_STORES && dest->root == IR_SPLACE_HEAP
                        && dest->param && !(dest->flags & (IR_SPATH_ROOT | IR_SPATH_DEEP)))
                        core_list_push(pending, dest->param);
                    else owned = false;
                }
            }
    }
    core_dict_free(&seen);
    core_list_free(pending);
    return owned && anchored;
}

static bool
wrapper_retains_owned_heap(const ir_summary_t *summary, ir_sflow_table_t table,
                            uint32_t flow, const ir_spath_t *source)
{
    const ir_spath_t *to = ir_summary_flow_to(summary, table, flow);
    return table == IR_SFLOW_STORES && to->root == IR_SPLACE_HEAP && to->param
        && source->depth >= 2 && !(source->flags & (IR_SPATH_ROOT | IR_SPATH_DEEP))
        && wrapper_stable_prefixes(summary, source)
        && wrapper_heap_confined(summary, to->param, source->param);
}

static bool
wrapper_config_source(n00bb_link_analysis_t *analysis, const ir_instr_t *call,
                       const ir_func_t *callee, const ir_spath_t *source)
{
    const th_param *parameter = th_func_param(th_resolve(callee->type), source->param);
    th_type *type = parameter ? wrapper_call_type(analysis, call, callee, parameter->type) : nullptr;
    uint32_t d = 0;
    if (d < source->depth && core_string_eq(source->steps[d], CORE_STRING_STATIC("__value"))) d++;
    while (type && d < source->depth) {
        if (!n00bb_wrap_declaration(n00bb_nominal_symbol(analysis, type, nullptr))) return false;
        if (core_string_eq(source->steps[d], CORE_STRING_STATIC("__wrap_config"))) return true;
        if (!core_string_eq(source->steps[d++], CORE_STRING_STATIC("__wrap_inner"))) return false;
        const th_arg *inner = th_named_arg(th_resolve(type), 0);
        type = inner ? inner->type : nullptr;
        if (d < source->depth && core_string_eq(source->steps[d], CORE_STRING_STATIC("__value"))) d++;
    }
    return false;
}

static bool
wrapper_lends_protected(n00bb_link_analysis_t *analysis, const ir_instr_t *call,
                          const ir_func_t *callee, const ir_summary_t *summary, uint32_t parameter)
{
    if (!callee || !summary || (ir_summary_param_escape(summary, parameter) & IR_SESCAPE_ADDRESS)) return true;
    th_type *signature = th_resolve(callee->type);
    th_type *error = th_func_error(signature);
    bool copied_result = wrapper_copied_value(analysis, call, callee, parameter, th_func_ret(signature))
        && (!error || wrapper_copied_value(analysis, call, callee, parameter, error));
    ir_sflow_table_t tables[] = {IR_SFLOW_RESULTS, IR_SFLOW_STORES};
    for (size_t t = 0; t < sizeof(tables) / sizeof(*tables); t++)
        for (uint32_t s = 0; s < ir_summary_flow_source_count(summary, tables[t]); s++) {
            const ir_spath_t *source = ir_summary_flow_source(summary, tables[t], s);
            if (source->root != IR_SPLACE_PARAM || source->param != parameter
                || wrapper_config_source(analysis, call, callee, source)) continue;
            for (uint32_t f = 0; f < ir_summary_flow_count(summary, tables[t]); f++)
                if (ir_summary_flow_has(summary, tables[t], f, s, IR_SFLOW_ALIAS)
                    && !(tables[t] == IR_SFLOW_RESULTS && copied_result)
                    && !wrapper_preserves_place(summary, tables[t], f, source)
                    && !wrapper_retains_owned_heap(summary, tables[t], f, source)
                    && !wrapper_immutable_child(analysis, call, callee, source)
                    && !wrapper_owned_child(analysis, call, callee, source)) return true;
        }
    return false;
}

bool
n00bb_validate_wrapped_constructors(n00bb_link_analysis_t *analysis)
{
    if (!analysis->has_wrappers) return true;
    core_list_t(n00bb_ir_func_ptr_t) functions = core_list_new(n00bb_ir_func_ptr_t);
    n00bb_unit_bodies(analysis, &functions);
    for (size_t i = 0; i < analysis->emitted_functions.len; i++)
        core_list_push(functions, n00bb_cached_body(analysis->emitted_functions.data[i]));
    for (size_t i = 0; i < analysis->cached_functions.len; i++)
        core_list_push(functions, n00bb_cached_body(analysis->cached_functions.data[i]));
    core_dict_t visited;
    core_dict_init(&visited, nullptr, nullptr);
    bool ok = true;
    for (size_t u = 0; u < analysis->units.len; u++) {
        core_translation_unit_t *unit = analysis->units.data[u];
        n00bb_tu_state_t *state = tu_state(unit);
        if (!state || state->interface_module) continue;
        core_dict_t checked;
        core_dict_init(&checked, nullptr, nullptr);
        if (!validate_wrapper_type_sites(analysis, unit, n00bb_tu_parsed_tree(state), &checked)) ok = false;
        core_dict_free(&checked);
    }
    for (size_t f = 0; f < functions.len; f++) {
        ir_func_t *function = functions.data[f];
        if (!function || !core_dict_add(&visited, function, function)) continue;
        core_translation_unit_t *unit = n00bb_unit_for_function(analysis, function);
        if (ir_annot_get(&function->annots, N00BB_WRAP_OPERATION_TYPE_KEY)
            && !th_is_closed(ir_module_types(function->owner), function->type)) continue;
        if (unit && !validate_hook_initialization(analysis, unit, function)) ok = false;
        for (uint32_t b = 0; unit && b < function->n_blocks; b++) {
            ir_block_t *block = function->blocks[b];
            for (uint32_t i = 0; i < block->n_instrs; i++) {
                ir_instr_t *call = block->instrs[i];
                if (call->op == IR_OP_CALL) {
                    ir_func_t *target = n00bb_direct_call_target(call);
                    bool concrete = !target || th_is_closed(ir_module_types(target->owner), target->type);
                    for (uint32_t p = 0; concrete && p < ir_call_argument_count(call); p++) {
                        const ir_value_t *value = ir_call_argument(call, p).value;
                        if (!value || !n00bb_wrapper_arguments_signature(value->type)) continue;
                        ir_summary_t *summary = target ? ir_summary_for(analysis->summaries, target) : nullptr;
                        if (!wrapper_lends_protected(analysis, call, target, summary, p)) continue;
                        n00bb_report(core_translation_unit_diagnostics(unit), unit,
                            N00B_DIAG_WRAPPER_DECLARATION, n00bb_span_location(call->span),
                            N00B_TEXT_WRAPPER_DETAIL, N00BB_ARGS(ARG_TEXT(
                                CORE_STRING_STATIC("a wrapper argument view may escape its handler lifetime"))));
                        ok = false;
                    }
                }
                ir_annot_t *protection = ir_annot_get(&call->annots, N00BB_WRAPPED_CONSTRUCTOR_KEY);
                bool operation = ir_annot_bool(&call->annots, N00BB_WRAP_OPERATION_GUARD_KEY);
                if ((!protection && !operation) || call->op != IR_OP_CALL) continue;
                uint32_t parameter = protection && protection->kind == IR_ANNOT_INT ? protection->i.mag : 0;
                ir_func_t *callee = n00bb_direct_call_target(call);
                th_type *site = ir_instr_call_signature(call);
                if (site && !th_is_closed(ir_module_types(function->owner), site)
                    && !th_is_closed(ir_module_types(function->owner), function->type)) {
                    ok = ir_annot_set_bool(analysis->ir_context, &function->annots,
                        N00BB_WRAP_SPECIALIZE_KEY, true) && ok;
                    continue;
                }
                if (operation && (ir_annot_bool(&function->annots, N00BB_WRAP_FIELD_OPERATION_KEY)
                    || (callee && ir_annot_bool(&callee->annots, N00BB_WRAP_FIELD_OPERATION_KEY)))) continue;
                ir_summary_t *summary = callee
                    ? ir_summary_for(analysis->summaries, callee) : nullptr;
                if (!wrapper_lends_protected(analysis, call, callee, summary, parameter)) continue;
                n00bb_report(core_translation_unit_diagnostics(unit), unit,
                    N00B_DIAG_WRAPPER_DECLARATION, n00bb_span_location(call->span),
                    N00B_TEXT_WRAPPER_DETAIL, N00BB_ARGS(ARG_TEXT(operation
                        ? CORE_STRING_STATIC("a wrapped operation may expose an unwrapped alias")
                        : CORE_STRING_STATIC("wrapper construction may retain an unwrapped alias"))));
                ok = false;
            }
        }
    }
    core_dict_free(&visited);
    core_list_free(functions);
    return ok;
}
